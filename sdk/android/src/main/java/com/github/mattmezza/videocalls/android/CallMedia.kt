package com.github.mattmezza.videocalls.android

import android.content.Context
import android.content.Intent
import android.media.AudioAttributes
import android.media.projection.MediaProjection
import org.webrtc.AudioSource
import org.webrtc.AudioTrack
import org.webrtc.Camera1Enumerator
import org.webrtc.Camera2Enumerator
import org.webrtc.CameraEnumerator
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
import org.webrtc.audio.JavaAudioDeviceModule

internal class CallMedia(
    private val context: Context,
    onMicrophoneFailure: () -> Unit,
    onOutputFailure: () -> Unit,
    onOutputStarted: () -> Unit,
) : AutoCloseable {
    private val egl = EglBase.create()
    val eglContext: EglBase.Context get() = egl.eglBaseContext
    val factory: PeerConnectionFactory
    private val audio: JavaAudioDeviceModule
    private var audioSource: AudioSource? = null
    private var cameraCapture: Capture? = null
    private var screenCapture: Capture? = null
    private var cameraBlur = CameraBlurRequest(CameraBlur.OFF) { _, _ -> }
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
        audio = JavaAudioDeviceModule.builder(context)
            .setAudioAttributes(AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                .build())
            .setAudioRecordErrorCallback(object : JavaAudioDeviceModule.AudioRecordErrorCallback {
                override fun onWebRtcAudioRecordInitError(message: String) = onMicrophoneFailure()
                override fun onWebRtcAudioRecordStartError(code: JavaAudioDeviceModule.AudioRecordStartErrorCode,
                    message: String) = onMicrophoneFailure()
                override fun onWebRtcAudioRecordError(message: String) = onMicrophoneFailure()
            })
            .setAudioTrackErrorCallback(object : JavaAudioDeviceModule.AudioTrackErrorCallback {
                override fun onWebRtcAudioTrackInitError(message: String) = onOutputFailure()
                override fun onWebRtcAudioTrackStartError(code: JavaAudioDeviceModule.AudioTrackStartErrorCode,
                    message: String) = onOutputFailure()
                override fun onWebRtcAudioTrackError(message: String) = onOutputFailure()
            })
            .setAudioTrackStateCallback(object : JavaAudioDeviceModule.AudioTrackStateCallback {
                override fun onWebRtcAudioTrackStart() = onOutputStarted()
                override fun onWebRtcAudioTrackStop() = Unit
            })
            .createAudioDeviceModule()
        // A send-only SDP slot can initialize WebRTC's recorder before it has a track.
        audio.setAudioRecordEnabled(false)
        try {
            factory = PeerConnectionFactory.builder()
                .setAudioDeviceModule(audio)
                .setVideoEncoderFactory(DefaultVideoEncoderFactory(eglContext, true, false))
                .setVideoDecoderFactory(DefaultVideoDecoderFactory(eglContext))
                .createPeerConnectionFactory()
        } catch (failure: Exception) {
            audio.release()
            egl.release()
            throw failure
        }
    }

    fun allowRecording(enabled: Boolean) = audio.setAudioRecordEnabled(enabled)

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

    fun setCamera(enabled: Boolean, onFailure: (String) -> Unit = {}) {
        if (!enabled) {
            cameraCapture?.close()
            cameraCapture = null
            return
        }
        if (cameraCapture != null) return
        val devices: CameraEnumerator = if (Camera2Enumerator.isSupported(context)) {
            Camera2Enumerator(context)
        } else {
            Camera1Enumerator(true)
        }
        val name = devices.deviceNames.firstOrNull { devices.isFrontFacing(it) == frontCamera }
            ?: devices.deviceNames.firstOrNull() ?: error("No camera is available.")
        val capturer = devices.createCapturer(name, object : CameraVideoCapturer.CameraEventsHandler {
            override fun onCameraError(description: String) = onFailure("The camera is unavailable.")
            override fun onCameraDisconnected() = onFailure("The camera disconnected.")
            override fun onCameraFreezed(description: String) = onFailure("The camera stopped responding.")
            override fun onCameraOpening(cameraName: String) = Unit
            override fun onFirstFrameAvailable() = Unit
            override fun onCameraClosed() = Unit
        }) ?: error("Could not open the camera.")
        cameraCapture = capture(capturer, "camera", 960, 540, 30, cameraBlur)
        frontCamera = devices.isFrontFacing(name)
    }

    fun setCameraBlur(request: CameraBlurRequest) {
        cameraBlur = request
        cameraCapture?.blur?.request = request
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

    fun startScreen(permission: Intent, onProjectionStopped: () -> Unit, onResize: (Int, Int) -> Unit) {
        check(screenCapture == null)
        val capturer = ScreenCapturerAndroid(permission, object : MediaProjection.Callback() {
            override fun onStop() = onProjectionStopped()
            override fun onCapturedContentResize(width: Int, height: Int) = onResize(width, height)
        })
        val metrics = context.resources.displayMetrics
        val (width, height) = screenSize(metrics.widthPixels, metrics.heightPixels)
        screenCapture = capture(capturer, "screen", width, height, 15)
    }

    fun resizeScreen(width: Int, height: Int) {
        val (scaledWidth, scaledHeight) = screenSize(width, height)
        screenCapture?.capturer?.changeCaptureFormat(scaledWidth, scaledHeight, 15)
    }

    private fun screenSize(width: Int, height: Int): Pair<Int, Int> {
        val largest = maxOf(width, height).coerceAtLeast(1)
        val factor = minOf(1.0, 1600.0 / largest)
        return (width * factor).toInt().coerceAtLeast(2) to (height * factor).toInt().coerceAtLeast(2)
    }

    fun stopScreen() {
        screenCapture?.close()
        screenCapture = null
    }

    private fun capture(capturer: VideoCapturer, id: String, width: Int, height: Int, fps: Int,
        blurRequest: CameraBlurRequest? = null): Capture {
        val helper = SurfaceTextureHelper.create("Videocalls-$id", eglContext)
            ?: error("Could not initialize video capture.")
        val source = factory.createVideoSource(capturer.isScreencast)
        val track = factory.createVideoTrack(id, source)
        val blur = blurRequest?.let { CameraBlurProcessor(context, eglContext, helper.handler, it) }
        val capture = Capture(capturer, helper, source, track, blur)
        try {
            if (blur != null) source.setVideoProcessor(blur)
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
        audio.release()
        egl.release()
    }

    private class Capture(
        val capturer: VideoCapturer,
        val helper: SurfaceTextureHelper,
        val source: VideoSource,
        val track: VideoTrack,
        val blur: CameraBlurProcessor?,
    ) : AutoCloseable {
        override fun close() {
            runCatching { capturer.stopCapture() }
            capturer.dispose()
            if (blur != null) {
                source.setVideoProcessor(null)
                blur.close()
            }
            track.dispose()
            source.dispose()
            helper.dispose()
        }
    }

    private companion object {
        var initialized = false
    }
}
