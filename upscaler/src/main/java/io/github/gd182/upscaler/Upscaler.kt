package io.github.gd182.upscaler

import android.content.Context
import android.graphics.Bitmap
import android.os.Build
import io.github.gd182.upscaler.internal.UpscaleNative
import java.util.concurrent.CompletableFuture
import java.util.concurrent.CompletionException
import java.util.concurrent.Executors

/** Loads one model per instance. Calls on this instance are serialized with [close]. */
class Upscaler private constructor(
    private var handle: Long,
    val backend: UpscaleBackend,
    val scale: Int,
    private val inputFormat: PixelFormat,
    private val outputFormat: PixelFormat,
) : AutoCloseable {
    private val lock = Any()

    /** Runs synchronously. Call on a worker thread and keep [bitmap] valid for the duration. */
    fun upscale(bitmap: Bitmap, options: UpscaleOptions = UpscaleOptions()): Bitmap = synchronized(lock) {
        check(handle != 0L) { "Upscaler is closed" }
        require(!bitmap.isRecycled && bitmap.config == Bitmap.Config.ARGB_8888) {
            "Upscaler requires a software ARGB_8888 bitmap"
        }
        val (width, height) = scaledSize(bitmap.width, bitmap.height)

        val colorSpace = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) bitmap.colorSpace else null
        val output = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && colorSpace != null) {
            Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888, bitmap.hasAlpha(), colorSpace)
        } else {
            Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        }
        try {
            output.setHasAlpha(bitmap.hasAlpha())
            onInferenceThread {
                UpscaleNative.upscale(
                    handle, bitmap, output, scale, options.tileSize, options.overlap,
                    inputFormat.range.ordinal, outputFormat.range.ordinal,
                    inputFormat.order == ChannelOrder.BGR, outputFormat.order == ChannelOrder.BGR,
                    bitmap.isPremultiplied, !bitmap.hasAlpha(),
                )
            }
            output
        } catch (failure: Throwable) {
            output.recycle()
            throw failure
        }
    }

    /**
     * Upscales a cropped camera frame. [inputSize] is the upright size after crop and rotation.
     * Call on a worker and keep the original frame and its plane contents valid until return.
     */
    fun upscale(
        frame: Yuv420Frame,
        inputSize: InputSize,
        options: UpscaleOptions = UpscaleOptions(),
        includeInputPreview: Boolean = false,
    ): YuvUpscaleResult = synchronized(lock) {
        check(handle != 0L) { "Upscaler is closed" }
        val (width, height) = scaledSize(inputSize.width, inputSize.height)
        val output = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).apply { setHasAlpha(false) }
        var preview: Bitmap? = null
        try {
            if (includeInputPreview) {
                preview = Bitmap.createBitmap(inputSize.width, inputSize.height, Bitmap.Config.ARGB_8888)
                    .apply { setHasAlpha(false) }
            }
            onInferenceThread {
                UpscaleNative.upscaleYuv(
                    handle, frame.planes(), frame.geometry(), inputSize.width, inputSize.height,
                    preview, output, scale, options.tileSize, options.overlap,
                    inputFormat.range.ordinal, outputFormat.range.ordinal,
                    inputFormat.order == ChannelOrder.BGR, outputFormat.order == ChannelOrder.BGR,
                )
            }
            YuvUpscaleResult(output, preview)
        } catch (failure: Throwable) {
            preview?.recycle()
            output.recycle()
            throw failure
        }
    }

    private fun scaledSize(inputWidth: Int, inputHeight: Int): InputSize {
        val width = inputWidth.toLong() * scale
        val height = inputHeight.toLong() * scale
        require(width <= Int.MAX_VALUE / 4L && height <= Int.MAX_VALUE / (4L * width)) {
            "Scaled bitmap is too large"
        }
        return InputSize(width.toInt(), height.toInt())
    }

    override fun close() = synchronized(lock) {
        if (handle != 0L) {
            onInferenceThread { UpscaleNative.close(handle) }
            handle = 0L
        }
    }

    companion object {
        // Use a stable OpenMP root thread across models and short-lived caller threads.
        private val inferenceThread = Executors.newSingleThreadExecutor { task ->
            Thread(task, "YoloKit-Upscaler").apply { isDaemon = true }
        }

        private fun <T> onInferenceThread(work: () -> T): T = try {
            // A caller interrupt cannot let it recycle a bitmap while native code still holds it.
            CompletableFuture.supplyAsync(work, inferenceThread).join()
        } catch (failure: CompletionException) {
            throw failure.cause ?: failure
        }

        /**
         * AUTO tries a compatible QNN export on Qualcomm, then ncnn on Vulkan and CPU.
         * Select an explicit backend to require it. Load models on a worker thread.
         */
        fun create(
            context: Context,
            model: UpscaleModel,
            backend: UpscaleBackend = UpscaleBackend.AUTO,
        ): Result<Upscaler> {
            if (backend != UpscaleBackend.AUTO) return load(context, model, backend)
            val candidates = buildList {
                if (model.qnn != null && isQualcomm()) add(UpscaleBackend.QNN)
                if (model.ncnn != null) {
                    add(UpscaleBackend.VULKAN)
                    add(UpscaleBackend.CPU)
                }
            }

            val failure = IllegalStateException("Could not load an upscaler on any compatible backend")
            for (candidate in candidates) {
                val result = load(context, model, candidate)
                if (result.isSuccess) return result
                val cause = result.exceptionOrNull()!!
                failure.addSuppressed(IllegalStateException("$candidate: ${cause.message}", cause))
            }
            if (candidates.isEmpty()) {
                return Result.failure(UnsupportedOperationException("Provide an ncnn export for this device"))
            }
            return Result.failure(failure)
        }

        private fun load(context: Context, model: UpscaleModel, backend: UpscaleBackend): Result<Upscaler> =
            try {
                Result.success(
                    if (backend == UpscaleBackend.QNN) {
                        val spec = requireNotNull(model.qnn) { "A QNN context binary is required" }
                        check(isQualcomm() && onInferenceThread { UpscaleNative.isQnnBuilt() }) {
                            "QNN requires a Qualcomm arm64 device and a build with the QAIRT SDK"
                        }
                        val binary = when (val source = spec.contextBinary) {
                            is UpscaleSource.Asset -> context.assets.open(source.name).use { it.readBytes() }
                            is UpscaleSource.LocalFile -> source.file.readBytes()
                        }
                        val handle = onInferenceThread {
                            UpscaleNative.loadQnn(
                                binary, context.applicationInfo.nativeLibraryDir.utf8(),
                                spec.inputLayout == TensorLayout.NHWC, spec.outputLayout == TensorLayout.NHWC,
                                model.scale,
                            )
                        }
                        Upscaler(handle, backend, model.scale, spec.inputFormat, spec.outputFormat)
                    } else {
                        val spec = requireNotNull(model.ncnn) { "An ncnn model is required" }
                        val handle = onInferenceThread {
                            UpscaleNative.loadNcnn(
                                context.assets,
                                spec.param.pathBytes(), spec.param is UpscaleSource.Asset,
                                spec.weights.pathBytes(), spec.weights is UpscaleSource.Asset,
                                spec.inputName.utf8(), spec.outputName.utf8(),
                                spec.inputSize?.width ?: 0, spec.inputSize?.height ?: 0,
                                backend == UpscaleBackend.VULKAN,
                            )
                        }
                        Upscaler(handle, backend, model.scale, spec.inputFormat, spec.outputFormat)
                    }
                )
            } catch (failure: Exception) {
                Result.failure(failure)
            } catch (failure: LinkageError) {
                Result.failure(failure)
            }

        private fun isQualcomm(): Boolean {
            if ("arm64-v8a" !in Build.SUPPORTED_ABIS) return false
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
                Build.SOC_MANUFACTURER.contains("qualcomm", ignoreCase = true)
            ) return true
            val hardware = "${Build.HARDWARE} ${Build.BOARD} ${Build.DEVICE}".lowercase()
            return listOf("qcom", "qualcomm", "kona", "lahaina", "taro", "kalama", "pineapple")
                .any { it in hardware }
        }

        private fun UpscaleSource.pathBytes(): ByteArray = when (this) {
            is UpscaleSource.Asset -> name.utf8()
            is UpscaleSource.LocalFile -> file.absolutePath.utf8()
        }

        private fun String.utf8(): ByteArray {
            require('\u0000' !in this) { "Model names and paths cannot contain NUL" }
            return encodeToByteArray()
        }
    }
}
