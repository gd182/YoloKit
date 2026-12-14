# YoloKit v0.3.0

## English

YoloKit adds a standalone Android library for neural image upscaling. Use it by itself or alongside YOLO detection.

- Load ncnn exports from app assets or local storage and run them on Vulkan or CPU. Compatible Qualcomm devices can also run a QAIRT context on the Hexagon NPU. Automatic selection tries QNN, then Vulkan, then CPU when opening a model.
- Use a separate `Upscaler` instance for each model. The Kotlin API supports tiled processing with configurable overlap and reports the active backend.
- Camera frames can be passed as YUV planes with crop and rotation, avoiding a full-frame bitmap.
- The YOLO detector keeps its existing public API. Both modules use the same QNN context-loading code.

The release consists of `yolokit-release.aar` for detection and `upscaler-release.aar` for upscaling. Both support Android 7.0 and later. Supply model exports in your application. QNN requires a compatible arm64 device, an HTP context for that device and the matching QNN runtime 2.50.0.

[Upscaler integration](Upscaler.md) · [AAR and QNN setup](AAR.md) · [Licenses](../NOTICE)

## Русский

В YoloKit появился отдельный Android-модуль для нейросетевого увеличения изображений. Его можно использовать самостоятельно или вместе с детектором YOLO.

- Модели ncnn можно загружать из assets приложения или локальных файлов и запускать через Vulkan или CPU. На совместимых устройствах Qualcomm контекст QAIRT можно запускать на NPU Hexagon. При загрузке модели автоматический режим пробует QNN, затем Vulkan и CPU.
- Для каждой модели создаётся свой экземпляр `Upscaler`. Kotlin API поддерживает обработку по тайлам с настраиваемым перекрытием и показывает активный бэкенд.
- Кадры камеры можно передавать как плоскости YUV с обрезкой и поворотом, без Bitmap полного кадра.
- Публичный API детектора YOLO сохранён. Оба модуля используют общий код загрузки контекстов QNN.

Релиз включает `yolokit-release.aar` для детекции и `upscaler-release.aar` для апскейла. Оба модуля работают на Android 7.0 и новее. Экспорты моделей добавляются в приложение отдельно. Для QNN нужны совместимое arm64-устройство, контекст под его HTP и соответствующий QNN runtime 2.50.0.

[Подключение апскейлера](Upscaler.ru.md) · [Настройка AAR и QNN](AAR.ru.md) · [Лицензии](../NOTICE)
