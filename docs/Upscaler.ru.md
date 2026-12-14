# Нейроапскейл на Android

[English](Upscaler.md) · **Русский**

Модуль `:upscaler` увеличивает изображения с помощью загруженных моделей. Его можно подключить к Android-приложению отдельно или вместе с `:yolokit`. Каждый экземпляр `Upscaler` хранит свою модель и ресурсы. Вызовы нейроапскейла выполняются последовательно на общем рабочем потоке. Приложение может запускать YOLO на своём потоке.

## Подключение

В этом Gradle-проекте добавьте `implementation(project(":upscaler"))` в зависимости приложения. Для другого проекта соберите AAR и подключите его через `implementation(files("libs/upscaler-release.aar"))`.

```bash
./gradlew :upscaler:assembleRelease
```

AAR находится по пути `upscaler/build/outputs/aar/upscaler-release.aar`. Экспорты моделей нужно предоставить приложению. Файлы можно положить в `src/main/assets` или передать с диска через `UpscaleSource.LocalFile(file)`. Сборка с QNN требует QAIRT 2.50.0. Для сборки только с ncnn передайте Gradle `-Pqnn.sdk.dir=`.

## Загрузка модели

```kotlin
import io.github.gd182.upscaler.*

val model = UpscaleModel(
    scale = 2,
    ncnn = NcnnModel(
        param = UpscaleSource.Asset("models/photo-x2.param"),
        weights = UpscaleSource.Asset("models/photo-x2.bin"),
        inputName = "in0",
        outputName = "out0",
    ),
    // Если есть QNN-экспорт, выберите бинарник под целевой Hexagon HTP.
    // qnn = QnnModel(UpscaleSource.Asset("models/photo-x2-v73.bin")),
)

val result = Upscaler.create(context, model).getOrThrow().use { upscaler ->
    upscaler.upscale(bitmap, UpscaleOptions(tileSize = 128, overlap = 16))
}
```

Используйте фактический масштаб, имена тензоров и формат пикселей своей модели. По умолчанию вход и выход используют RGB в диапазоне `[0, 1]`. `inputFormat` и `outputFormat` можно задать отдельно для каждого экспорта. Поддерживаются RGB/BGR и диапазоны `[0, 1]`, `[0, 255]`, `[-1, 1]`.

- **ncnn** принимает текстовый `.param` и веса `.bin`. Для модели с фиксированными размерами укажите `inputSize`. При динамическом входе размеры крайних тайлов могут отличаться.
- **QNN** принимает бинарник контекста HTP с одним входным и одним выходным тензором изображения. Поддерживаются фиксированные формы NHWC и NCHW с batch 1 и тремя цветами, FP16/FP32, INT8/UINT8 и 8- или 16-битная квантизация с общими scale/offset на тензор. Формат входного и выходного тензоров задаётся отдельно. Правила упаковки QNN runtime, его версия и настройка манифеста описаны в [инструкции по AAR](AAR.ru.md#подключение-к-приложению) и применяются к обоим модулям. Если нужны оба AAR, достаточно одной зависимости QNN runtime.

`AUTO` сначала пробует QNN на Qualcomm, если задан QNN-экспорт. Если открыть его не удалось, пробует ncnn на Vulkan, затем на CPU. Переключение происходит при загрузке модели. `QNN`, `VULKAN` и `CPU` позволяют требовать конкретный бэкенд. Фактически выбранный бэкенд доступен в `upscaler.backend`. Для каждой загруженной модели создайте отдельный экземпляр и закройте его после работы.

Для первого запуска на NPU используйте контекст ESPCN ×4 под ваше устройство. У контекста HTP v81 из YoloVulkanMobile вход и выход имеют формат NCHW RGB `[0, 1]`. Добавьте совместимый файл в assets приложения и выполните пример на рабочем потоке.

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

Явный выбор `QNN` возвращает ошибку, если контекст не загрузился. Для автоматического перехода на Vulkan или CPU добавьте в ту же модель соответствующий экспорт `ncnn` и передайте обновлённую конфигурацию в `Upscaler.create(context, espcn)`.

## Кадры камеры

Подключите CameraX и запросите разрешение камеры. Для примера нужны
`camera-camera2` и `camera-lifecycle` (в YoloVulkanMobile используется 1.4.1).
Один раз создайте `Upscaler` вне потока интерфейса и настройте анализатор.
`onFrame` получает результат и необязательное превью на том же рабочем
потоке. Для обновления интерфейса передайте результат на главный поток.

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

Добавьте в манифест `<uses-permission android:name="android.permission.CAMERA" />`.
После выдачи разрешения вызовите
`cameraProvider.bindToLifecycle(owner, CameraSelector.DEFAULT_BACK_CAMERA, analysis)`
на главном потоке. Вместе с `analysis` можно привязать `Preview`.
Отключив анализ, дождитесь завершения работы анализатора, затем закройте
`Upscaler` и остановите executor.

`InputSize` задаёт размер повёрнутого фрагмента на входе модели. На выходе
каждая сторона умножается на масштаб модели. Снимок для сравнения строится
из того же фрагмента. По умолчанию используется BT.601 с ограниченным
диапазоном. Если матрица или диапазон источника известны и отличаются, задайте
`colorSpace` явно.

## Изображения и YOLO

Загружайте модель и обрабатывайте изображения вне потока интерфейса. Передавайте программный `Bitmap` в формате `ARGB_8888`. Апскейл создаёт новый `Bitmap` размера `width × scale` на `height × scale`. Прозрачность масштабируется по ближайшему пикселю. Отступ тайла задаёт контекст для модели, а на итоговое изображение попадает внутренняя часть тайла. Для фиксированного входа ширина и высота должны быть больше удвоенного отступа.

Можно передать результат в `kit.detect(result)`. Детектор вернёт координаты в пикселях увеличенного изображения. Чтобы отрисовать рамки на исходном изображении, разделите каждую координату на `model.scale`.
