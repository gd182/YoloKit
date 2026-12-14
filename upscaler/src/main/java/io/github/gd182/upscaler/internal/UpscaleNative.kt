package io.github.gd182.upscaler.internal

import android.content.res.AssetManager
import android.graphics.Bitmap
import java.nio.ByteBuffer

internal object UpscaleNative {
    init {
        System.loadLibrary("yolokit_upscaler")
    }

    external fun isQnnBuilt(): Boolean

    external fun loadNcnn(
        assets: AssetManager,
        param: ByteArray,
        paramIsAsset: Boolean,
        weights: ByteArray,
        weightsAreAsset: Boolean,
        inputName: ByteArray,
        outputName: ByteArray,
        width: Int,
        height: Int,
        useGpu: Boolean,
    ): Long

    external fun loadQnn(
        binary: ByteArray,
        nativeLibDir: ByteArray,
        inputNhwc: Boolean,
        outputNhwc: Boolean,
        scale: Int,
    ): Long

    external fun upscale(
        handle: Long,
        input: Bitmap,
        output: Bitmap,
        scale: Int,
        tileSize: Int,
        overlap: Int,
        inputRange: Int,
        outputRange: Int,
        inputBgr: Boolean,
        outputBgr: Boolean,
        inputPremultiplied: Boolean,
        inputOpaque: Boolean,
    )

    external fun upscaleYuv(
        handle: Long,
        planes: Array<ByteBuffer>,
        geometry: IntArray,
        inputWidth: Int,
        inputHeight: Int,
        preview: Bitmap?,
        output: Bitmap,
        scale: Int,
        tileSize: Int,
        overlap: Int,
        inputRange: Int,
        outputRange: Int,
        inputBgr: Boolean,
        outputBgr: Boolean,
    )

    external fun close(handle: Long)
}
