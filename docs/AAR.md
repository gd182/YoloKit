# AAR builds and QNN integration

**English** · [Русский](AAR.ru.md)

YoloKit releases include AARs without model weights. Published builds
are listed in [Releases](https://github.com/gd182/YoloKit/releases).
You can also build the AAR from source as described below. For the API and
lifecycle methods, see [the library README](../README.md).

## Build

To build with QNN, pass the QAIRT 2.50.0 SDK directory. It must contain
`include/QNN/QnnInterface.h`. You can also configure `qnn.sdk.dir` in
`local.properties` or set the `QNN_SDK_ROOT` environment variable.

```bash
./gradlew "-Pqnn.sdk.dir=/path/to/QAIRT/2.50.0" \
  :yolokit:assembleRelease :upscaler:assembleRelease
```

For an ncnn-only build, set the property to an empty value:

```bash
./gradlew -Pqnn.sdk.dir= :yolokit:assembleRelease :upscaler:assembleRelease
```

Both variants use the same output paths. Copy the AARs to different
directories if you want to keep both variants.

- Detector — `yolokit/build/outputs/aar/yolokit-release.aar`
- Upscaler — `upscaler/build/outputs/aar/upscaler-release.aar`

The QNN-enabled AAR contains the native loader for `arm64-v8a`. The app adds
`qnn-runtime:2.50.0` and an HTP context asset built for its device.

## Verify the AARs

Run these checks with a JDK and Android NDK on macOS or Linux:

```bash
NDK=/path/to/android-ndk
bash scripts/check_release_aar.sh \
  yolokit/build/outputs/aar/yolokit-release.aar "$NDK" --require-qnn
bash scripts/check_release_aar.sh \
  upscaler/build/outputs/aar/upscaler-release.aar "$NDK" --require-qnn
```

For ncnn-only builds, omit `--require-qnn`. The flag checks the AAR for
the native QNN loader. In the app, verify the loaded model with
`Upscaler.backend`, or request `UpscaleBackend.QNN` to see errors directly.

## Add to an Android app

Place the AARs you use in `app/libs/`. Add the corresponding file dependencies
in `app/build.gradle.kts`. The example uses both modules. The app’s
repositories must include `google()` and `mavenCentral()`.

```kotlin
dependencies {
    implementation(files("libs/yolokit-release.aar"))
    implementation(files("libs/upscaler-release.aar"))
    implementation("com.qualcomm.qti:qnn-runtime:2.50.0")
}

android {
    packaging {
        jniLibs {
            useLegacyPackaging = true
            excludes += listOf(
                "**/libQnnDsp*.so",
                "**/libQnnGpu.so",
                "**/libQnnHtpPrepare.so",
            )
        }
    }
}
```

A local AAR has no Maven dependency metadata: QNN runtime must be declared
explicitly. For an ncnn-only app, omit that dependency. Kotlin apps normally
already depend on the Kotlin standard library; Java-only apps also need a
compatible Kotlin stdlib dependency.

`useLegacyPackaging = true` makes native libraries available as extracted
files in `applicationInfo.nativeLibraryDir`, which YoloKit includes in
`ADSP_LIBRARY_PATH` for QNN's DSP loader.

For QNN, declare the device's DSP transport library inside the consuming app's
`<application>` element:

```xml
<uses-native-library
    android:name="libcdsprpc.so"
    android:required="false" />
```

Applications targeting Android 12 or newer must explicitly request access to
vendor native libraries. The optional declaration allows installation on phones
without this library, where the app can use ncnn instead. Without it, QNN may
report `loadRemoteSymbols failed` or error `14001` even when the context file
is compatible. See [Android's manifest documentation](https://developer.android.com/guide/topics/manifest/uses-native-library-element).

After building the app, check that its APK contains the QNN runtime libraries:

```bash
unzip -l /path/to/app.apk 'lib/arm64-v8a/libQnnHtp*.so'
```

## Several Hexagon architectures

The cached QNN 2.50.0 runtime AAR contains HTP Stub/Skel pairs for V68, V69,
V73, V75, V79 and V81. It contains no V61 pair. Do not assume V61 support;
check the actual SoC against Qualcomm's supported-device documentation.

One YoloKit AAR can be used for these supported targets. Package the runtime
libraries for the targets you support and compatible context binaries in the
app's `src/main/assets/`, for example:

```text
models/device_v73.bin
models/device_v81.bin
```

The runtime selects its device backend. The app must select the model asset
prepared for the actual target SoC and runtime SDK version. YoloKit does not
detect the architecture or select a model automatically.

```kotlin
// Set this using the app's validated mapping of supported devices to models.
val modelAsset = "models/device_v81.bin"
val config = ModelConfig.Builder()
    .qnn(modelAsset)
    .labels(myClasses)
    .inputSize(640)
    .build()

// Load and run inference off the UI thread. Handle failure on unsupported devices.
val kit = YoloKit.create(context, config).getOrThrow()
try {
    val detections = kit.detect(bitmap)
} finally {
    kit.close()
}
```

`YoloKit.isQnnAvailable(context)` checks arm64 support, Qualcomm device hints,
and whether the native QNN code was compiled in. It does not validate the DSP
runtime or a particular context binary; model initialization can still fail.

For a V81-only app, optionally exclude the other HTP Stub/Skel pairs from
the APK in the same `jniLibs` block:

```kotlin
excludes += listOf(
    "**/libQnnHtpV68*.so",
    "**/libQnnHtpV69*.so",
    "**/libQnnHtpV73*.so",
    "**/libQnnHtpV75*.so",
    "**/libQnnHtpV79*.so",
)
```

Retain `libQnnHtp.so`, `libQnnSystem.so`, and the V81 Stub/Skel pair.
Do not apply these exclusions to an app intended to run QNN on older targets.

References: [Android library optimization](https://developer.android.com/topic/performance/app-optimization/library-optimization),
[Qualcomm supported devices](https://docs.qualcomm.com/nav/home/QNN_general_overview.html?product=924033590759186372).
