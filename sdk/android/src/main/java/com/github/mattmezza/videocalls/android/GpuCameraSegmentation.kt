package com.github.mattmezza.videocalls.android

import android.content.Context
import java.nio.ByteBuffer

internal class GpuCameraSegmentation(context: Context) : AutoCloseable {
    // LiteRT uses this backing memory for the lifetime of the loaded model.
    private val model: ByteBuffer = context.assets.open("videocalls/selfie-segmenter.tflite").use { input ->
        val bytes = input.readBytes()
        ByteBuffer.allocateDirect(bytes.size).apply {
            put(bytes)
            rewind()
        }
    }
    private val buffers = IntArray(2)
    val inputBuffer: Int get() = buffers[0]
    val outputBuffer: Int get() = buffers[1]
    private val handle: Long = create(model, buffers)

    fun segment() = run(handle)
    override fun close() = destroy(handle)

    private external fun create(model: ByteBuffer, buffers: IntArray): Long
    private external fun run(handle: Long)
    private external fun destroy(handle: Long)

    companion object {
        const val SIZE = 256

        init {
            System.loadLibrary("videocalls_blur")
        }
    }
}
