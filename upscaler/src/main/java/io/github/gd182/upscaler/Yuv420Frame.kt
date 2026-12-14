package io.github.gd182.upscaler

import android.graphics.Bitmap
import java.nio.ByteBuffer

enum class YuvColorSpace { BT601_LIMITED, BT601_FULL, BT709_LIMITED, BT709_FULL }

/** Plane data starts at the buffer's current position. The buffer must be direct. */
class YuvPlane(buffer: ByteBuffer, val rowStride: Int, val pixelStride: Int) {
    internal val bytes: ByteBuffer = buffer.slice()

    init {
        require(bytes.isDirect) { "YUV planes require direct buffers" }
        require(rowStride > 0 && pixelStride > 0) { "YUV strides must be positive" }
    }

    internal fun requireSize(width: Int, height: Int) {
        val rowBytes = (width - 1L) * pixelStride + 1
        require(rowBytes <= rowStride && (height - 1L) * rowStride + rowBytes <= bytes.capacity()) {
            "YUV plane is too small for the requested frame and strides"
        }
    }
}

/** A YUV_420_888 frame. The rectangular crop is specified before clockwise rotation. */
class Yuv420Frame(
    val width: Int,
    val height: Int,
    val y: YuvPlane,
    val u: YuvPlane,
    val v: YuvPlane,
    val left: Int = 0,
    val top: Int = 0,
    val cropWidth: Int = width,
    val cropHeight: Int = height,
    val rotationDegrees: Int = 0,
    val colorSpace: YuvColorSpace = YuvColorSpace.BT601_LIMITED,
) {
    init {
        require(width > 0 && height > 0)
        require(cropWidth > 0 && cropHeight > 0 && left in 0..(width - cropWidth) &&
            top in 0..(height - cropHeight)) { "YUV crop must fit inside the frame" }
        require(rotationDegrees in 0..270 && rotationDegrees % 90 == 0) {
            "YUV rotation must be 0, 90, 180 or 270 degrees"
        }
        y.requireSize(width, height)
        val chromaWidth = width / 2 + width % 2
        val chromaHeight = height / 2 + height % 2
        u.requireSize(chromaWidth, chromaHeight)
        v.requireSize(chromaWidth, chromaHeight)
    }

    internal fun planes() = arrayOf(y.bytes, u.bytes, v.bytes)

    internal fun geometry() = intArrayOf(
        width, height, left, top, cropWidth, cropHeight, rotationDegrees, colorSpace.ordinal,
        y.rowStride, y.pixelStride, u.rowStride, u.pixelStride, v.rowStride, v.pixelStride,
    )
}

data class YuvUpscaleResult(val output: Bitmap, val inputPreview: Bitmap?)
