package io.github.gd182.upscaler

import java.io.File

sealed interface UpscaleSource {
    data class Asset(val name: String) : UpscaleSource {
        init {
            require(name.isNotBlank()) { "Asset name is required" }
        }
    }

    data class LocalFile(val file: File) : UpscaleSource
}

enum class PixelRange { ZERO_TO_ONE, ZERO_TO_255, MINUS_ONE_TO_ONE }
enum class ChannelOrder { RGB, BGR }
enum class TensorLayout { NHWC, NCHW }

data class PixelFormat(
    val range: PixelRange = PixelRange.ZERO_TO_ONE,
    val order: ChannelOrder = ChannelOrder.RGB,
)

data class InputSize(val width: Int, val height: Int) {
    init {
        require(width > 0 && height > 0) { "Input dimensions must be positive" }
    }
}

data class NcnnModel(
    val param: UpscaleSource,
    val weights: UpscaleSource,
    val inputName: String,
    val outputName: String,
    val inputFormat: PixelFormat = PixelFormat(),
    val outputFormat: PixelFormat = PixelFormat(),
    /** Set for a model that only accepts one spatial input shape. */
    val inputSize: InputSize? = null,
) {
    init {
        require(inputName.isNotBlank() && outputName.isNotBlank()) { "Blob names are required" }
    }
}

data class QnnModel(
    val contextBinary: UpscaleSource,
    val inputLayout: TensorLayout = TensorLayout.NHWC,
    val outputLayout: TensorLayout = TensorLayout.NHWC,
    val inputFormat: PixelFormat = PixelFormat(),
    val outputFormat: PixelFormat = PixelFormat(),
)

/** Alternate exports of an image-to-image model at an integer magnification. */
data class UpscaleModel(
    val scale: Int,
    val ncnn: NcnnModel? = null,
    val qnn: QnnModel? = null,
) {
    init {
        require(scale >= 2) { "Scale must be at least 2" }
        require(ncnn != null || qnn != null) { "At least one model export is required" }
    }
}

/** [tileSize] is the maximum interior tile edge in input pixels. [overlap] is context on each side. */
data class UpscaleOptions(val tileSize: Int = 128, val overlap: Int = 16) {
    init {
        require(tileSize > 0 && overlap >= 0) { "Tile size must be positive and overlap non-negative" }
        require(tileSize.toLong() + 2L * overlap <= Int.MAX_VALUE) { "Tile plus overlap is too large" }
    }
}

enum class UpscaleBackend { AUTO, QNN, VULKAN, CPU }
