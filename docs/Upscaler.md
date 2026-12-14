# Neural image upscaling on Android

**English** · [Русский](Upscaler.ru.md)

The `:upscaler` module runs image super-resolution models on Android. Use it on its own or alongside `:yolokit`. Each `Upscaler` instance owns one loaded model. Upscaling calls run on a shared worker thread, while the app can run YOLO on its own worker.

## Add the module

In this Gradle project, add `implementation(project(":upscaler"))` to the app. For a separate project, build the release AAR:

```bash
./gradlew :upscaler:assembleRelease
```

Copy `upscaler/build/outputs/aar/upscaler-release.aar` into `app/libs/` and add `implementation(files("libs/upscaler-release.aar"))`. For QNN, build with QAIRT 2.50.0 and follow the [QNN runtime and Android app setup](AAR.md#add-to-an-android-app). Apps using both AARs need one QNN runtime dependency. Pass `-Pqnn.sdk.dir=` to build with ncnn only.

Supply model exports in your app. Use `UpscaleSource.Asset` for files in `src/main/assets` or `UpscaleSource.LocalFile(file)` for local files.

## Load a model

```kotlin
import io.github.gd182.upscaler.NcnnModel
import io.github.gd182.upscaler.UpscaleModel
import io.github.gd182.upscaler.UpscaleOptions
import io.github.gd182.upscaler.UpscaleSource
import io.github.gd182.upscaler.Upscaler

val model = UpscaleModel(
    scale = 2,
    ncnn = NcnnModel(
        param = UpscaleSource.Asset("models/photo-x2.param"),
        weights = UpscaleSource.Asset("models/photo-x2.bin"),
        inputName = "in0",
        outputName = "out0",
    ),
)

val result = Upscaler.create(context, model).getOrThrow().use { upscaler ->
    upscaler.upscale(bitmap, UpscaleOptions(tileSize = 128, overlap = 16))
}
```

Set the scale, tensor names and pixel formats to match your export. Input and output default to RGB in `[0, 1]`. You can configure RGB or BGR independently for input and output and choose `[0, 1]`, `[0, 255]` or `[-1, 1]`.

- **ncnn** uses a text `.param` and binary `.bin` weights. Set `inputSize` for models with a fixed input shape. With dynamic shapes, edge tiles can vary in size.
- **QNN** uses a context binary built for the target Hexagon HTP. Pass it as `QnnModel` in the `qnn` argument. The context must have one image input and one image output, each with a fixed NHWC or NCHW shape, batch size 1 and three channels. Supported types include FP16, FP32, INT8 and UINT8, plus 8- and 16-bit fixed-point tensors with per-tensor scale and offset. Set `inputLayout` and `outputLayout` to match the export.

`AUTO` tries QNN on Qualcomm when a QNN export is supplied. If it cannot load QNN, it tries ncnn on Vulkan and then CPU. Backend selection happens when loading the model. Request `QNN`, `VULKAN` or `CPU` to require a specific backend, and read `upscaler.backend` to see which backend opened. Create and close a separate instance for each loaded model.

For a first NPU test, use an ESPCN ×4 context built for your device. The HTP v81 context in YoloVulkanMobile has NCHW input and output in RGB `[0, 1]`. Copy the matching context into the app’s assets and use this configuration. Run the example on a worker.

```kotlin
import io.github.gd182.upscaler.QnnModel
import io.github.gd182.upscaler.TensorLayout
import io.github.gd182.upscaler.UpscaleBackend
import io.github.gd182.upscaler.UpscaleModel
import io.github.gd182.upscaler.UpscaleSource
import io.github.gd182.upscaler.Upscaler

val espcn = UpscaleModel(
    scale = 4,
    qnn = QnnModel(
        contextBinary = UpscaleSource.Asset("upscale/htp-espcn-x4.bin"),
        inputLayout = TensorLayout.NCHW,
        outputLayout = TensorLayout.NCHW,
    ),
)
val upscaler = Upscaler.create(context, espcn, UpscaleBackend.QNN).getOrThrow()
```

Requesting `QNN` explicitly reports load errors. To allow fallback, supply matching `ncnn` assets in the same model and call `Upscaler.create(context, espcn)` with the updated model.

## Camera frames

Add CameraX to your app and request camera permission. The example uses
`camera-camera2` and `camera-lifecycle` (YoloVulkanMobile uses 1.4.1).
Create the `Upscaler` once off the UI thread, then configure an analyzer.
`onFrame` receives the output and optional preview on that worker. Post any
view updates to the main thread.

```kotlin
import androidx.camera.core.ImageAnalysis
import io.github.gd182.upscaler.InputSize
import io.github.gd182.upscaler.Upscaler
import io.github.gd182.upscaler.Yuv420Frame
import io.github.gd182.upscaler.YuvPlane
import io.github.gd182.upscaler.YuvUpscaleResult
import java.util.concurrent.Executor

fun yuvAnalysis(
    upscaler: Upscaler,
    worker: Executor,
    onFrame: (YuvUpscaleResult) -> Unit,
    onError: (Exception) -> Unit,
): ImageAnalysis {
    val analysis = ImageAnalysis.Builder()
        .setOutputImageFormat(ImageAnalysis.OUTPUT_IMAGE_FORMAT_YUV_420_888)
        .setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST)
        .build()

    analysis.setAnalyzer(worker) { image ->
        val result = try {
            val area = image.cropRect
            val side = minOf(area.width(), area.height())
            val (y, u, v) = image.planes.map { YuvPlane(it.buffer, it.rowStride, it.pixelStride) }
            val frame = Yuv420Frame(
                image.width, image.height, y, u, v,
                left = area.left + (area.width() - side) / 2,
                top = area.top + (area.height() - side) / 2,
                cropWidth = side,
                cropHeight = side,
                rotationDegrees = image.imageInfo.rotationDegrees,
            )
            upscaler.upscale(frame, InputSize(128, 128), includeInputPreview = true)
        } catch (failure: Exception) {
            onError(failure)
            return@setAnalyzer
        } finally {
            image.close()
        }
        onFrame(result)
    }
    return analysis
}
```

Declare `<uses-permission android:name="android.permission.CAMERA" />` in the
manifest. After permission is granted, call
`cameraProvider.bindToLifecycle(owner, CameraSelector.DEFAULT_BACK_CAMERA, analysis)`
on the main thread. You can bind a `Preview` use case alongside `analysis`.
When done, unbind the analysis use case, wait for the analyzer to finish on
its worker, then close the upscaler and shut down the executor.

`InputSize` is the upright size fed to the model. The output is that size
multiplied by the model scale. The library produces the optional comparison
bitmap from the same resized region. Set `colorSpace` if you know the source
uses a matrix or range other than limited-range BT.601.

## Process images and use YOLO

Load models and process frames off the UI thread. Pass a software `ARGB_8888` bitmap. The result is a new bitmap whose width and height are multiplied by the model scale. The alpha channel uses nearest-neighbor sampling. Tile overlap gives the model context at tile boundaries. The library copies the interior of each tile into the result. Fixed input dimensions must be larger than twice the overlap.

Pass the output to `kit.detect(result)` to run YOLO on the larger image. Detection boxes are in the output bitmap’s pixel coordinates. Divide each coordinate by `model.scale` to overlay the boxes on the original image.
