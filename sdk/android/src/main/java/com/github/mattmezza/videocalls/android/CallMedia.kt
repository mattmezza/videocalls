package com.github.mattmezza.videocalls.android

import android.content.Context
import android.content.Intent
import android.media.projection.MediaProjection
import org.webrtc.AudioSource
import org.webrtc.AudioTrack
import org.webrtc.Camera2Enumerator
import org.webrtc.CameraVideoCapturer
import org.webrtc.DefaultVideoDecoderFactory
import org.webrtc.DefaultVideoEncoderFactory
import org.webrtc.EglBase
import org.webrtc.MediaConstraints
import org.webrtc.PeerConnectionFactory
import org.webrtc.ScreenCapturerAndroid
import org.webrtc.SurfaceTextureHelper
import org.webrtc.VideoCapturer
import org.webrtc.VideoSource
import org.webrtc.VideoTrack

internal class CallMedia(private val context: Context) : AutoCloseable {
    private val egl = EglBase.create()
    val eglContext: EglBase.Context get() = egl.eglBaseContext
    val factory: PeerConnectionFactory
    private var audioSource: AudioSource? = null
    private var cameraCapture: Capture? = null
    private var screenCapture: Capture? = null
    val camera: VideoTrack? get() = cameraCapture?.track
    val screen: VideoTrack? get() = screenCapture?.track
    var microphone: AudioTrack? = null
        private set
    var frontCamera = true
        private set

    init {
        synchronized(CallMedia::class.java) {
            if (!initialized) {
                PeerConnectionFactory.initialize(PeerConnectionFactory.InitializationOptions.builder(context).createInitializationOptions())
                initialized = true
            }
        }
        factory = PeerConnectionFactory.builder()
            .setVideoEncoderFactory(DefaultVideoEncoderFactory(eglContext, true, false))
            .setVideoDecoderFactory(DefaultVideoDecoderFactory(eglContext))
            .createPeerConnectionFactory()
    }

    fun setMicrophone(enabled: Boolean) {
        if (enabled && microphone == null) {
            val source = factory.createAudioSource(MediaConstraints())
            try {
                microphone = factory.createAudioTrack("microphone", source)
                audioSource = source
            } catch (failure: Exception) {
                source.dispose()
                throw failure
            }
        } else if (!enabled) {
            microphone?.dispose()
            microphone = null
            audioSource?.dispose()
            audioSource = null
        }
    }

    fun setCamera(enabled: Boolean) {
        if (!enabled) {
            cameraCapture?.close()
            cameraCapture = null
            return
        }
        if (cameraCapture != null) return
        val devices = Camera2Enumerator(context)
        val name = devices.deviceNames.firstOrNull { devices.isFrontFacing(it) == frontCamera }
            ?: devices.deviceNames.firstOrNull() ?: error("No camera is available.")
        val capturer = devices.createCapturer(name, null) ?: error("Could not open the camera.")
        cameraCapture = capture(capturer, "camera", 960, 540, 30)
        frontCamera = devices.isFrontFacing(name)
    }

    fun switchCamera(result: (Boolean?, String?) -> Unit) {
        val capture = cameraCapture ?: return
        val capturer = capture.capturer as? CameraVideoCapturer ?: return
        capturer.switchCamera(object : CameraVideoCapturer.CameraSwitchHandler {
            override fun onCameraSwitchDone(isFrontCamera: Boolean) = result(isFrontCamera, null)
            override fun onCameraSwitchError(errorDescription: String) = result(null, errorDescription)
        })
    }

    fun setFacing(front: Boolean) { frontCamera = front }

    fun startScreen(permission: Intent, onStop: () -> Unit) {
        check(screenCapture == null)
        val capturer = ScreenCapturerAndroid(permission, object : MediaProjection.Callback() {
            override fun onStop() = onStop()
        })
        val metrics = context.resources.displayMetrics
        val largest = maxOf(metrics.widthPixels, metrics.heightPixels).coerceAtLeast(1)
        val factor = minOf(1.0, 1600.0 / largest)
        screenCapture = capture(capturer, "screen", (metrics.widthPixels * factor).toInt().coerceAtLeast(2),
            (metrics.heightPixels * factor).toInt().coerceAtLeast(2), 15)
    }

    fun stopScreen() {
        screenCapture?.close()
        screenCapture = null
    }

    private fun capture(capturer: VideoCapturer, id: String, width: Int, height: Int, fps: Int): Capture {
        val helper = SurfaceTextureHelper.create("Videocalls-$id", eglContext)
            ?: error("Could not initialize video capture.")
        val source = factory.createVideoSource(capturer.isScreencast)
        val track = factory.createVideoTrack(id, source)
        val capture = Capture(capturer, helper, source, track)
        try {
            capturer.initialize(helper, context, source.capturerObserver)
            capturer.startCapture(width, height, fps)
            return capture
        } catch (failure: Exception) {
            capture.close()
            throw failure
        }
    }

    override fun close() {
        stopScreen()
        setCamera(false)
        setMicrophone(false)
        factory.dispose()
        egl.release()
    }

    private class Capture(
        val capturer: VideoCapturer,
        val helper: SurfaceTextureHelper,
        val source: VideoSource,
        val track: VideoTrack,
    ) : AutoCloseable {
        override fun close() {
            runCatching { capturer.stopCapture() }
            capturer.dispose()
            track.dispose()
            source.dispose()
            helper.dispose()
        }
    }

    private companion object {
        var initialized = false
    }
}
