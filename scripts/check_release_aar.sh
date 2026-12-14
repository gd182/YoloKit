#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
AAR="${1:-$ROOT/yolokit/build/outputs/aar/yolokit-release.aar}"
NDK="${2:-${ANDROID_NDK_HOME:-}}"
qnn_check="${3:-}"

if [[ ! -f "$AAR" || -z "$NDK" || ( -n "$qnn_check" && "$qnn_check" != --require-qnn ) ]]; then
    echo "Usage: bash scripts/check_release_aar.sh [release.aar] /path/to/android-ndk [--require-qnn]" >&2
    exit 1
fi

LLVM_BIN=""
for candidate in "$NDK"/toolchains/llvm/prebuilt/*/bin; do
    if [[ -x "$candidate/llvm-readelf" && -x "$candidate/llvm-strings" ]]; then
        LLVM_BIN="$candidate"
        break
    fi
done
if [[ -z "$LLVM_BIN" ]]; then
    echo "NDK LLVM tools not found: $NDK" >&2
    exit 1
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/yolokit-aar-check.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
unzip -Z1 "$AAR" > "$TMP/entries"
if grep -Fxq 'jni/arm64-v8a/libyolokit_upscaler.so' "$TMP/entries"; then
    package=io.github.gd182.upscaler
    native_lib=libyolokit_upscaler.so
    public_types=(Upscaler 'Upscaler$Companion' UpscaleModel UpscaleSource 'UpscaleSource$Asset'
        'UpscaleSource$LocalFile' NcnnModel QnnModel
        UpscaleOptions UpscaleBackend TensorLayout PixelFormat PixelRange ChannelOrder InputSize
        Yuv420Frame YuvPlane YuvColorSpace YuvUpscaleResult)
    EXPECTED_EXPORTS=JNI_OnLoad
else
    package=io.github.gd182.yolokit
    native_lib=libyolokit.so
    public_types=(Backend Detection ModelConfig 'ModelConfig$Builder' YoloKit 'YoloKit$Companion')
    EXPECTED_EXPORTS=$'JNI_OnLoad\nJNI_OnUnload'
fi
if grep -Eq '^assets/.*\.(bin|onnx|param|pt|tflite)$|(^|/)libQnn[^/]*\.so$' "$TMP/entries"; then
    echo "Unexpected model or Qualcomm runtime in the AAR" >&2
    exit 1
fi
unzip -q "$AAR" "jni/*/$native_lib" classes.jar -d "$TMP"

for abi in arm64-v8a armeabi-v7a x86_64; do
    library="$TMP/jni/$abi/$native_lib"
    [[ -f "$library" ]] || { echo "Missing ABI: $abi" >&2; exit 1; }
    exports="$("$LLVM_BIN/llvm-readelf" --dyn-syms --wide "$library" |
        awk '($5 == "GLOBAL" || $5 == "WEAK") && $6 == "DEFAULT" && $7 != "UND" { print $8 }' |
        LC_ALL=C sort)"
    if [[ "$exports" != "$EXPECTED_EXPORTS" ]]; then
        echo "Unexpected exports for $abi:" >&2
        printf '%s\n' "$exports" >&2
        exit 1
    fi
    "$LLVM_BIN/llvm-readelf" --sections --wide "$library" > "$TMP/sections"
    if grep -Eq '[.]debug_|[.]symtab|[.]gnu_debugdata' "$TMP/sections"; then
        echo "Debug symbols remain in $abi" >&2
        exit 1
    fi
    "$LLVM_BIN/llvm-strings" "$library" > "$TMP/strings"
    if [[ "$abi" == arm64-v8a && "$qnn_check" == --require-qnn ]]; then
        if ! grep -Fxq 'QnnInterface_getProviders' "$TMP/strings" ||
            ! grep -Fxq 'QnnSystemInterface_getProviders' "$TMP/strings"; then
            echo "QNN support missing from arm64-v8a. Build with QAIRT via -Pqnn.sdk.dir=..." >&2
            exit 1
        fi
        echo "$abi: QNN loader present"
    fi
    if grep -Eq 'first input RGB:|first output:|output channel %d:|best anchor %d|avg over 90 frames:|model loaded, gpu=' "$TMP/strings"; then
        echo "Diagnostic strings remain in $abi" >&2
        exit 1
    fi
    "$LLVM_BIN/llvm-readelf" --program-headers --wide "$library" > "$TMP/segments"
    grep -q GNU_RELRO "$TMP/segments" || { echo "Missing RELRO: $abi" >&2; exit 1; }
    "$LLVM_BIN/llvm-readelf" --dynamic --wide "$library" > "$TMP/dynamic"
    grep -q BIND_NOW "$TMP/dynamic" || { echo "Missing BIND_NOW: $abi" >&2; exit 1; }
    echo "$abi: exports, stripped symbols, diagnostics, and linker flags OK"
done

unzip -Z1 "$TMP/classes.jar" > "$TMP/classes"
package_path="$(printf '%s' "$package" | tr '.' '/')"
for type in "${public_types[@]}"; do
    grep -Fxq "$package_path/$type.class" "$TMP/classes" ||
        { echo "Missing public API class: $type" >&2; exit 1; }
done

check_jni_class() {
    local type="$1"
    local expected="$2"
    javap -s -p -classpath "$TMP/classes.jar" "$package.internal.$type" |
        awk '/ native / {
            name = $0
            sub(/[(].*/, "", name)
            sub(/.* /, "", name)
            next
        }
        /descriptor:/ && name != "" { print name " " $2; name = "" }' |
        LC_ALL=C sort > "$TMP/signatures"
    printf '%s\n' "$expected" | LC_ALL=C sort > "$TMP/expected"
    if ! diff -u "$TMP/expected" "$TMP/signatures"; then
        echo "JNI contract changed: $type" >&2
        exit 1
    fi
}

if [[ "$native_lib" == libyolokit_upscaler.so ]]; then
    check_jni_class UpscaleNative 'isQnnBuilt ()Z
loadNcnn (Landroid/content/res/AssetManager;[BZ[BZ[B[BIIZ)J
loadQnn ([B[BZZI)J
upscale (JLandroid/graphics/Bitmap;Landroid/graphics/Bitmap;IIIIIZZZZ)V
upscaleYuv (J[Ljava/nio/ByteBuffer;[IIILandroid/graphics/Bitmap;Landroid/graphics/Bitmap;IIIIIZZ)V
close (J)V'
    echo "Upscaler public API classes and JNI method signatures OK"
    exit 0
fi

check_jni_class NcnnNative 'nativeHasGpu ()Z
nativeInitAsset (Landroid/content/res/AssetManager;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;IIZZZ)Z
nativeInitBytes ([B[BLjava/lang/String;Ljava/lang/String;IIZZZ)Z
nativeDetect (Landroid/graphics/Bitmap;FF)[F
nativeRelease ()V
nativeReleaseGpu ()V
nativePrecision ()Ljava/lang/String;'

check_jni_class QnnNative 'nativeIsBuilt ()Z
nativeInitAsset (Landroid/content/res/AssetManager;Ljava/lang/String;Ljava/lang/String;IZ)Ljava/lang/String;
nativeInitBytes ([BLjava/lang/String;IZ)Ljava/lang/String;
nativeDescribe ()Ljava/lang/String;
nativeRelease ()V
nativeDetect (Landroid/graphics/Bitmap;FF)[F'

echo "YOLO public API classes and JNI method signatures OK"
