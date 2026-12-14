package com.github.mattmezza.videocalls.android

import android.content.Context
import android.graphics.Matrix
import android.opengl.EGL14
import android.opengl.GLES20.*
import android.opengl.GLES30.GL_MAJOR_VERSION
import android.opengl.GLES30.GL_MINOR_VERSION
import android.opengl.GLES30.GL_RGBA8
import android.opengl.GLES30.glBindBufferBase
import android.opengl.GLES30.glTexStorage2D
import android.opengl.GLES31.*
import android.os.Handler
import org.webrtc.EglBase
import org.webrtc.EglBase14
import org.webrtc.GlRectDrawer
import org.webrtc.TextureBufferImpl
import org.webrtc.VideoFrame
import org.webrtc.VideoFrameDrawer

internal class CameraBackgroundBlur(
    context: Context,
    sharedContext: EglBase.Context,
    private val handler: Handler,
) : AutoCloseable {
    private val egl = EglBase.create(
        sharedContext as? EglBase14.Context ?: error("Camera blur requires EGL 1.4"),
        EglBase.configBuilder().setOpenGlesVersion(3).setSupportsPixelBuffer(true).createConfigAttributes(),
    )
    private val drawer = GlRectDrawer()
    private val frameDrawer = VideoFrameDrawer()
    private val textures = IntArray(5)
    private var framebuffer = 0
    private var preprocess = 0
    private var mask = 0
    private var blur = 0
    private var composite = 0
    private var model: GpuCameraSegmentation? = null
    private var width = 0
    private var height = 0
    private var outputInUse = false
    private var closed = false

    init {
        try {
            egl.createDummyPbufferSurface()
            onGlThread {
                val version = IntArray(2)
                glGetIntegerv(GL_MAJOR_VERSION, version, 0)
                glGetIntegerv(GL_MINOR_VERSION, version, 1)
                check(version[0] > 3 || version[0] == 3 && version[1] >= 1) {
                    "Camera blur requires OpenGL ES 3.1"
                }
                val renderer = glGetString(GL_RENDERER).orEmpty()
                check(renderer.isNotBlank() && SOFTWARE_RENDERERS.none { renderer.contains(it, ignoreCase = true) }) {
                    "Camera blur requires a hardware OpenGL renderer"
                }
                val names = IntArray(1)
                glGenFramebuffers(1, names, 0)
                framebuffer = names[0]
                glGenTextures(textures.size, textures, 0)
                textures.forEach { texture ->
                    glBindTexture(GL_TEXTURE_2D, texture)
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR)
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR)
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE)
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE)
                }
                glBindTexture(GL_TEXTURE_2D, textures[MASK])
                // OpenGL ES image load/store requires immutable texture storage.
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, MASK_SIZE, MASK_SIZE)
                preprocess = program(GL_COMPUTE_SHADER to PREPROCESS_SHADER)
                mask = program(GL_COMPUTE_SHADER to MASK_SHADER)
                blur = program(GL_VERTEX_SHADER to VERTEX_SHADER, GL_FRAGMENT_SHADER to BLUR_SHADER)
                composite = program(GL_VERTEX_SHADER to VERTEX_SHADER, GL_FRAGMENT_SHADER to COMPOSITE_SHADER)
                checkGl("Initialize camera blur shaders")
                model = GpuCameraSegmentation(context)
            }
        } catch (failure: Throwable) {
            runCatching { close() }
            throw failure
        }
    }

    /** Runs on the source texture's GL thread. The returned frame owns one reference. */
    fun process(frame: VideoFrame, mode: CameraBlur): VideoFrame {
        check(!closed && !outputInUse && mode != CameraBlur.OFF)
        val input = frame.buffer as? TextureBufferImpl ?: error("The camera did not supply a GPU texture")
        val frameWidth = frame.rotatedWidth
        val frameHeight = frame.rotatedHeight
        val backgroundWidth = (frameWidth + 3) / 4
        val backgroundHeight = (frameHeight + 3) / 4
        val aspectX = minOf(1f, frameWidth.toFloat() / frameHeight)
        val aspectY = minOf(1f, frameHeight.toFloat() / frameWidth)
        val radius = if (mode == CameraBlur.PORTRAIT) 1.2f else 3.0f
        // The input was produced in the capture context. Complete its commands before switching contexts.
        glFinish()
        onGlThread {
            if (width != frameWidth || height != frameHeight) {
                textureStorage(textures[SOURCE], frameWidth, frameHeight)
                textureStorage(textures[OUTPUT], frameWidth, frameHeight)
                textureStorage(textures[BLUR_X], backgroundWidth, backgroundHeight)
                textureStorage(textures[BLUR_Y], backgroundWidth, backgroundHeight)
                width = frameWidth
                height = frameHeight
            }
            target(textures[SOURCE], width, height)
            frameDrawer.drawFrame(frame, drawer, null, 0, 0, width, height)
            glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT or GL_TEXTURE_FETCH_BARRIER_BIT)

            val segmenter = checkNotNull(model)
            glUseProgram(preprocess)
            sampler(preprocess, "source", 0, textures[SOURCE])
            glUniform2f(glGetUniformLocation(preprocess, "fit"), aspectX, aspectY)
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, segmenter.inputBuffer)
            glDispatchCompute(MASK_SIZE / 8, MASK_SIZE / 8, 1)
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT)
            checkGl("Prepare GPU camera tensor")
            segmenter.segment()
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT)
            checkGl("Infer GPU camera mask")

            glUseProgram(mask)
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, segmenter.outputBuffer)
            glBindImageTexture(0, textures[MASK], 0, false, 0, GL_WRITE_ONLY, GL_RGBA8)
            glDispatchCompute(MASK_SIZE / 8, MASK_SIZE / 8, 1)
            glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT or GL_TEXTURE_FETCH_BARRIER_BIT)
            checkGl("Write camera mask texture")

            glUseProgram(blur)
            sampler(blur, "matte", 1, textures[MASK])
            glUniform2f(glGetUniformLocation(blur, "fit"), aspectX, aspectY)
            val delta = glGetUniformLocation(blur, "delta")
            val premultiply = glGetUniformLocation(blur, "premultiply")
            target(textures[BLUR_X], backgroundWidth, backgroundHeight)
            sampler(blur, "source", 0, textures[SOURCE])
            glUniform2f(delta, radius / backgroundWidth, 0f)
            glUniform1i(premultiply, 1)
            glDrawArrays(GL_TRIANGLES, 0, 3)
            checkGl("Blur camera background horizontally")

            target(textures[BLUR_Y], backgroundWidth, backgroundHeight)
            sampler(blur, "source", 0, textures[BLUR_X])
            glUniform2f(delta, 0f, radius / backgroundHeight)
            glUniform1i(premultiply, 0)
            glDrawArrays(GL_TRIANGLES, 0, 3)
            checkGl("Blur camera background vertically")

            target(textures[OUTPUT], width, height)
            glUseProgram(composite)
            sampler(composite, "source", 0, textures[SOURCE])
            sampler(composite, "matte", 1, textures[MASK])
            sampler(composite, "background", 2, textures[BLUR_Y])
            glUniform2f(glGetUniformLocation(composite, "fit"), aspectX, aspectY)
            glDrawArrays(GL_TRIANGLES, 0, 3)
            glBindFramebuffer(GL_FRAMEBUFFER, 0)
            checkGl("Render camera blur")
            // WebRTC shares the texture with independent renderer and encoder contexts.
            glFinish()
        }
        input.retain()
        outputInUse = true
        val output = TextureBufferImpl(width, height, VideoFrame.TextureBuffer.Type.RGB, textures[OUTPUT],
            Matrix(), input.toI420Handler, input.yuvConverter, Runnable {
                // Holding the source texture also keeps its helper and YUV converter alive during shutdown.
                handler.post {
                    try {
                        outputInUse = false
                        if (closed) releaseGl()
                    } finally {
                        input.release()
                    }
                }
            })
        return VideoFrame(output, 0, frame.timestampNs)
    }

    override fun close() {
        if (closed) return
        closed = true
        if (!outputInUse) releaseGl()
    }

    private fun releaseGl() {
        try {
            if (egl.hasSurface()) onGlThread {
                model?.close()
                drawer.release()
                frameDrawer.release()
                intArrayOf(preprocess, mask, blur, composite).forEach(::glDeleteProgram)
                glDeleteFramebuffers(1, intArrayOf(framebuffer), 0)
                glDeleteTextures(textures.size, textures, 0)
            }
        } finally {
            // EglBase.release detaches the current context before destroying its own objects.
            val previous = CurrentContext()
            try {
                egl.release()
            } finally {
                previous.restore()
            }
        }
    }

    private fun <T> onGlThread(block: () -> T): T {
        val previous = CurrentContext()
        try {
            egl.makeCurrent()
            return block()
        } finally {
            previous.restore()
        }
    }

    private class CurrentContext {
        private val display = EGL14.eglGetCurrentDisplay()
        private val context = EGL14.eglGetCurrentContext()
        private val draw = EGL14.eglGetCurrentSurface(EGL14.EGL_DRAW)
        private val read = EGL14.eglGetCurrentSurface(EGL14.EGL_READ)

        fun restore() {
            val targetDisplay = if (display == EGL14.EGL_NO_DISPLAY) EGL14.eglGetCurrentDisplay() else display
            if (targetDisplay != EGL14.EGL_NO_DISPLAY) synchronized(EglBase.lock) {
                check(EGL14.eglMakeCurrent(targetDisplay, draw, read, context)) { "Could not restore video capture EGL context" }
            }
        }
    }

    private fun textureStorage(texture: Int, width: Int, height: Int) {
        glBindTexture(GL_TEXTURE_2D, texture)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, null)
    }

    private fun target(texture: Int, width: Int, height: Int) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer)
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0)
        check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) { "Camera blur framebuffer is incomplete" }
        glViewport(0, 0, width, height)
    }

    private fun sampler(program: Int, name: String, unit: Int, texture: Int) {
        glActiveTexture(GL_TEXTURE0 + unit)
        glBindTexture(GL_TEXTURE_2D, texture)
        glUniform1i(glGetUniformLocation(program, name), unit)
    }

    private fun checkGl(operation: String) {
        val result = glGetError()
        check(result == GL_NO_ERROR) { "$operation failed (OpenGL error $result)" }
    }

    private fun program(vararg stages: Pair<Int, String>): Int {
        val program = glCreateProgram()
        try {
            for ((type, source) in stages) {
                val shader = glCreateShader(type)
                try {
                    glShaderSource(shader, source)
                    glCompileShader(shader)
                    val status = IntArray(1)
                    glGetShaderiv(shader, GL_COMPILE_STATUS, status, 0)
                    check(status[0] != GL_FALSE) { glGetShaderInfoLog(shader) }
                    glAttachShader(program, shader)
                } finally {
                    glDeleteShader(shader)
                }
            }
            glLinkProgram(program)
            val status = IntArray(1)
            glGetProgramiv(program, GL_LINK_STATUS, status, 0)
            check(status[0] != GL_FALSE) { glGetProgramInfoLog(program) }
            return program
        } catch (failure: Throwable) {
            glDeleteProgram(program)
            throw failure
        }
    }

    private companion object {
        const val SOURCE = 0
        const val MASK = 1
        const val BLUR_X = 2
        const val BLUR_Y = 3
        const val OUTPUT = 4
        const val MASK_SIZE = GpuCameraSegmentation.SIZE
        val SOFTWARE_RENDERERS = listOf("SwiftShader", "llvmpipe", "softpipe", "Software Rasterizer")

        const val PREPROCESS_SHADER = """#version 310 es
            layout(local_size_x = 8, local_size_y = 8) in;
            precision highp float;
            layout(std430, binding = 0) writeonly buffer Input { float pixels[]; };
            uniform sampler2D source;
            uniform vec2 fit;
            void main() {
                ivec2 p = ivec2(gl_GlobalInvocationID.xy);
                vec2 square = vec2(float(p.x) + 0.5, float($MASK_SIZE - p.y) - 0.5) / float($MASK_SIZE);
                vec2 uv = (square - 0.5) / fit + 0.5;
                vec3 rgb = vec3(0.5);
                if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
                    rgb = textureLod(source, uv, 0.0).rgb;
                }
                int offset = (p.y * $MASK_SIZE + p.x) * 3;
                pixels[offset] = rgb.r;
                pixels[offset + 1] = rgb.g;
                pixels[offset + 2] = rgb.b;
            }
        """
        const val MASK_SHADER = """#version 310 es
            layout(local_size_x = 8, local_size_y = 8) in;
            precision highp float;
            layout(std430, binding = 0) readonly buffer Output { float confidence[]; };
            layout(rgba8, binding = 0) writeonly uniform highp image2D matte;
            void main() {
                ivec2 p = ivec2(gl_GlobalInvocationID.xy);
                float person = confidence[p.y * $MASK_SIZE + p.x];
                imageStore(matte, ivec2(p.x, $MASK_SIZE - 1 - p.y), vec4(person, 0.0, 0.0, 1.0));
            }
        """
        const val VERTEX_SHADER = """#version 300 es
            out vec2 uv;
            void main() {
                uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
                gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
            }
        """
        const val BLUR_SHADER = """#version 300 es
            precision highp float;
            in vec2 uv;
            out vec4 color;
            uniform sampler2D source;
            uniform sampler2D matte;
            uniform vec2 fit;
            uniform vec2 delta;
            uniform bool premultiply;
            vec4 sampleBackground(vec2 point) {
                vec4 value = texture(source, point);
                if (!premultiply) return value;
                vec2 maskUv = (clamp(point, 0.0, 1.0) - 0.5) * fit + 0.5;
                float alpha = 1.0 - smoothstep(0.2, 0.8, texture(matte, maskUv).r);
                return vec4(value.rgb * alpha, alpha);
            }
            void main() {
                color = sampleBackground(uv) * 0.227027;
                color += (sampleBackground(uv + 1.384615 * delta) + sampleBackground(uv - 1.384615 * delta)) * 0.316216;
                color += (sampleBackground(uv + 3.230769 * delta) + sampleBackground(uv - 3.230769 * delta)) * 0.070270;
            }
        """
        const val COMPOSITE_SHADER = """#version 300 es
            precision highp float;
            in vec2 uv;
            out vec4 color;
            uniform sampler2D source;
            uniform sampler2D matte;
            uniform sampler2D background;
            uniform vec2 fit;
            void main() {
                vec3 person = texture(source, uv).rgb;
                float alpha = smoothstep(0.32, 0.70, texture(matte, (uv - 0.5) * fit + 0.5).r);
                vec4 blurred = texture(background, uv);
                vec3 backdrop = blurred.a > 0.015 ? blurred.rgb / blurred.a : person;
                color = vec4(mix(backdrop, person, alpha), 1.0);
            }
        """
    }
}
