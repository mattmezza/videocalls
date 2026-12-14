package com.github.mattmezza.videocalls.android

import android.content.Context
import android.os.Handler
import android.util.Log
import org.webrtc.EglBase
import org.webrtc.ThreadUtils
import org.webrtc.VideoFrame
import org.webrtc.VideoProcessor
import org.webrtc.VideoSink

internal class CameraBlurProcessor(
    private val context: Context,
    private val eglContext: EglBase.Context,
    private val handler: Handler,
    initialRequest: CameraBlurRequest,
) : VideoProcessor, AutoCloseable {
    @Volatile var request = initialRequest
    private var handled: CameraBlurRequest? = null
    private var status = CameraBlurStatus.PENDING
    private var effect: CameraBackgroundBlur? = null
    private var sink: VideoSink? = null

    override fun onCapturerStarted(success: Boolean) = Unit
    override fun onCapturerStopped() = Unit
    override fun setSink(sink: VideoSink?) { this.sink = sink }

    override fun onFrameCaptured(frame: VideoFrame) {
        val selected = request
        if (handled !== selected) {
            handled = selected
            status = CameraBlurStatus.PENDING
        }
        if (selected.mode == CameraBlur.OFF) {
            releaseEffect()
            deliver(frame, selected)
            return
        }
        if (status == CameraBlurStatus.UNAVAILABLE) return
        val rendered = try {
            val renderer = effect ?: CameraBackgroundBlur(context, eglContext, handler).also { effect = it }
            renderer.process(frame, selected.mode)
        } catch (failure: Exception) {
            unavailable(selected, failure)
            return
        } catch (failure: LinkageError) {
            unavailable(selected, failure)
            return
        }
        try {
            if (!deliver(rendered, selected)) return
            if (status != CameraBlurStatus.ACTIVE) {
                status = CameraBlurStatus.ACTIVE
                selected.report(status, null)
            }
        } finally {
            rendered.release()
        }
    }

    private fun deliver(frame: VideoFrame, selected: CameraBlurRequest): Boolean {
        // A selection may have changed while this frame was in the GPU pipeline.
        if (request !== selected) return false
        val destination = sink ?: return false
        destination.onFrame(frame)
        return true
    }

    private fun unavailable(selected: CameraBlurRequest, failure: Throwable) {
        Log.w("Videocalls", "GPU camera blur is unavailable", failure)
        releaseEffect()
        status = CameraBlurStatus.UNAVAILABLE
        selected.report(status, "GPU camera blur is unavailable on this device.")
    }

    private fun releaseEffect() {
        runCatching { effect?.close() }.onFailure { Log.w("Videocalls", "Could not release camera blur", it) }
        effect = null
    }

    override fun close() {
        ThreadUtils.invokeAtFrontUninterruptibly(handler, Runnable(::releaseEffect))
    }
}

internal class CameraBlurRequest(
    val mode: CameraBlur,
    val report: (CameraBlurStatus, String?) -> Unit,
)
