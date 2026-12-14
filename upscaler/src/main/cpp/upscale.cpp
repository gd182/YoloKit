#include <android/asset_manager_jni.h>
#include <android/bitmap.h>
#include <jni.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include <cpu.h>
#include <gpu.h>
#include <net.h>

#include "jni_registration.h"
#include "qnn_context.h"

namespace
{

class VulkanLease
{
public:
    void acquire()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (users == 0)
        {
            if (ncnn::create_gpu_instance() != 0 || ncnn::get_gpu_count() == 0)
            {
                ncnn::destroy_gpu_instance();
                throw std::runtime_error("No usable Vulkan GPU");
            }
        }
        ++users;
        active = true;
    }

    ~VulkanLease()
    {
        if (!active) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (--users == 0) ncnn::destroy_gpu_instance();
    }

private:
    static std::mutex mutex;
    static int users;
    bool active = false;
};

std::mutex VulkanLease::mutex;
int VulkanLease::users = 0;

struct Model
{
    virtual ~Model() = default;
    virtual ncnn::Mat run(const ncnn::Mat& input) = 0;
    int width = 0;
    int height = 0;
};

struct NcnnUpscaler : Model
{
    // The net must be destroyed before its Vulkan device.
    VulkanLease vulkan;
    ncnn::Net net;
    std::string inputName;
    std::string outputName;

    ncnn::Mat run(const ncnn::Mat& input) override
    {
        ncnn::Mat output;
        auto extractor = net.create_extractor();
        if (extractor.input(inputName.c_str(), input) != 0 ||
            extractor.extract(outputName.c_str(), output) != 0)
            throw std::runtime_error("ncnn failed to upscale a tile");
        return output;
    }
};

#if defined(HAVE_QNN)
using namespace qnn_runtime;

struct ImageTensor
{
    bool nhwc;
    Qnn_DataType_t type;
    Quant quant;
    int width;
    int height;

    ImageTensor(const Qnn_Tensor_t& tensor, bool nhwc) :
        nhwc(nhwc), type(tensorType(tensor)), quant(quantOf(tensor))
    {
        const auto* dims = tensorDims(tensor);
        if (tensorRank(tensor) != 4 || dims[0] != 1 || dims[nhwc ? 3 : 1] != 3)
            throw std::runtime_error("QNN image tensors must be rank 4 with batch 1 and 3 channels");
        height = static_cast<int>(dims[nhwc ? 1 : 2]);
        width = static_cast<int>(dims[nhwc ? 2 : 3]);
        if (width <= 0 || height <= 0)
            throw std::runtime_error("QNN image tensors require positive fixed dimensions");

        switch (type)
        {
        case QNN_DATATYPE_FLOAT_32:
        case QNN_DATATYPE_FLOAT_16:
            break;
        case QNN_DATATYPE_UINT_8:
        case QNN_DATATYPE_INT_8:
            quant = {};
            break;
        case QNN_DATATYPE_UFIXED_POINT_8:
        case QNN_DATATYPE_SFIXED_POINT_8:
        case QNN_DATATYPE_UFIXED_POINT_16:
        case QNN_DATATYPE_SFIXED_POINT_16:
        {
            const auto encoding = tensorQuant(tensor).quantizationEncoding;
            if ((encoding != QNN_QUANTIZATION_ENCODING_SCALE_OFFSET &&
                 encoding != QNN_QUANTIZATION_ENCODING_BW_SCALE_OFFSET) ||
                !std::isfinite(quant.scale) || quant.scale <= 0.f)
                throw std::runtime_error("QNN upscaling requires per-tensor scale/offset quantization");
            break;
        }
        default:
            throw std::runtime_error("Unsupported QNN image tensor type");
        }
    }

    size_t index(int x, int y, int c) const
    {
        if (nhwc) return (static_cast<size_t>(y) * width + x) * 3 + c;
        return (static_cast<size_t>(c) * height + y) * width + x;
    }
};

struct QnnUpscaler : Model
{
    std::unique_ptr<QnnContext> context;
    ImageTensor inputSpec;
    ImageTensor outputSpec;

    QnnUpscaler(std::unique_ptr<QnnContext> loaded, bool inputNhwc, bool outputNhwc, int scale) :
        context(std::move(loaded)), inputSpec(context->inputs[0], inputNhwc),
        outputSpec(context->outputs[0], outputNhwc)
    {
        width = inputSpec.width;
        height = inputSpec.height;
        if (outputSpec.width != static_cast<int64_t>(width) * scale ||
            outputSpec.height != static_cast<int64_t>(height) * scale)
            throw std::runtime_error("QNN tensor dimensions do not match the specified scale");
    }

    ncnn::Mat run(const ncnn::Mat& input) override
    {
        auto& in = context->inputBufs[0];
        for (int c = 0; c < 3; ++c)
        {
            const ncnn::Mat plane = input.channel(c);
            for (int y = 0; y < input.h; ++y)
            {
                const float* row = plane.row(y);
                for (int x = 0; x < input.w; ++x)
                    writeElement(in.data(), inputSpec.index(x, y, c), inputSpec.type, inputSpec.quant, row[x]);
            }
        }
        const auto status = context->execute();
        if (status != QNN_SUCCESS)
            throw std::runtime_error("QNN graph execution failed (" + std::to_string(status) + ")");

        const auto& out = context->outputBufs[0];
        ncnn::Mat output(outputSpec.width, outputSpec.height, 3);
        if (output.empty()) throw std::bad_alloc();
        for (int c = 0; c < 3; ++c)
        {
            ncnn::Mat plane = output.channel(c);
            for (int y = 0; y < output.h; ++y)
            {
                float* row = plane.row(y);
                for (int x = 0; x < output.w; ++x)
                    row[x] = readElement(out.data(), outputSpec.index(x, y, c), outputSpec.type, outputSpec.quant);
            }
        }
        return output;
    }
};
#endif

class BitmapPixels
{
public:
    BitmapPixels(JNIEnv* env, jobject bitmap, bool opaque = false, bool premultiplied = false) :
        opaque(opaque), premultiplied(premultiplied), env(env), bitmap(bitmap)
    {
        if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
            info.format != ANDROID_BITMAP_FORMAT_RGBA_8888)
            throw std::runtime_error("Expected an RGBA_8888 bitmap");
        void* address = nullptr;
        if (AndroidBitmap_lockPixels(env, bitmap, &address) != ANDROID_BITMAP_RESULT_SUCCESS)
            throw std::runtime_error("Could not lock bitmap pixels");
        pixels = static_cast<uint8_t*>(address);
    }

    ~BitmapPixels() { AndroidBitmap_unlockPixels(env, bitmap); }

    uint8_t* row(int y) const { return pixels + static_cast<size_t>(y) * info.stride; }
    int width() const { return static_cast<int>(info.width); }
    int height() const { return static_cast<int>(info.height); }
    int alpha(const uint8_t* pixel) const { return opaque ? 255 : pixel[3]; }
    int alphaAt(int x, int y) const { return alpha(row(y) + x * 4); }

    const bool opaque;
    const bool premultiplied;

private:
    JNIEnv* env;
    jobject bitmap;
    AndroidBitmapInfo info{};
    uint8_t* pixels = nullptr;
};

struct PixelRange
{
    explicit PixelRange(int code)
    {
        if (code == 1) span = 255.f;
        if (code == 2)
        {
            span = 2.f;
            min = -1.f;
        }
    }

    float span = 1.f;
    float min = 0.f;
};

struct Tile
{
    int x;
    int y;
    int width;
    int height;
};

ncnn::Mat prepareInput(const BitmapPixels& image, const Tile& tile, PixelRange range, bool bgr)
{
    ncnn::Mat input(tile.width, tile.height, 3);
    if (input.empty()) throw std::bad_alloc();
    for (int y = 0; y < tile.height; ++y)
    {
        const auto* row = image.row(std::clamp(tile.y + y, 0, image.height() - 1));
        float* colors[] = {input.channel(bgr ? 2 : 0).row(y), input.channel(1).row(y),
                           input.channel(bgr ? 0 : 2).row(y)};
        for (int x = 0; x < tile.width; ++x)
        {
            const auto* pixel = row + std::clamp(tile.x + x, 0, image.width() - 1) * 4;
            const int divisor = image.premultiplied ? std::max(image.alpha(pixel), 1) : 255;
            for (int c = 0; c < 3; ++c)
                colors[c][x] = std::min(pixel[c] / static_cast<float>(divisor), 1.f) * range.span + range.min;
        }
    }
    return input;
}

struct RgbPixels
{
    explicit RgbPixels(int width, int height) : colors(width, height, 3)
    {
        if (colors.empty()) throw std::bad_alloc();
    }

    int width() const { return colors.w; }
    int height() const { return colors.h; }
    int alphaAt(int, int) const { return 255; }

    ncnn::Mat colors;
};

struct YuvPlane
{
    const uint8_t* data;
    int width;
    int height;
    int rowStride;
    int pixelStride;

    float sample(float x, float y) const
    {
        x = std::clamp(x, 0.f, static_cast<float>(width - 1));
        y = std::clamp(y, 0.f, static_cast<float>(height - 1));
        const int x0 = static_cast<int>(x);
        const int y0 = static_cast<int>(y);
        const int x1 = std::min(x0 + 1, width - 1);
        const int y1 = std::min(y0 + 1, height - 1);
        const auto* row0 = data + static_cast<size_t>(y0) * rowStride;
        const auto* row1 = data + static_cast<size_t>(y1) * rowStride;
        const auto col0 = static_cast<size_t>(x0) * pixelStride;
        const auto col1 = static_cast<size_t>(x1) * pixelStride;
        const float fx = x - x0;
        const float fy = y - y0;
        const float a = row0[col0] + fx * (row0[col1] - row0[col0]);
        const float b = row1[col0] + fx * (row1[col1] - row1[col0]);
        return a + fy * (b - a);
    }
};

YuvPlane readPlane(JNIEnv* env, jobjectArray buffers, int index, int width, int height,
                   int rowStride, int pixelStride)
{
    auto buffer = env->GetObjectArrayElement(buffers, index);
    if (!buffer) throw std::runtime_error("Missing direct YUV plane");
    const auto* data = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buffer));
    const auto capacity = env->GetDirectBufferCapacity(buffer);
    env->DeleteLocalRef(buffer);
    const int64_t rowBytes = static_cast<int64_t>(width - 1) * pixelStride + 1;
    const int64_t needed = static_cast<int64_t>(height - 1) * rowStride + rowBytes;
    if (!data || width <= 0 || height <= 0 || rowStride <= 0 || pixelStride <= 0 ||
        rowBytes > rowStride || needed > capacity)
        throw std::runtime_error("Invalid YUV plane or strides");
    return {data, width, height, rowStride, pixelStride};
}

void prepareYuv(const YuvPlane& yPlane, const YuvPlane& uPlane, const YuvPlane& vPlane,
                const Tile& crop, int rotation, int colorSpace, RgbPixels& output)
{
    const bool fullRange = colorSpace % 2 != 0;
    const bool bt709 = colorSpace >= 2;
    const float lumaOffset = fullRange ? 0.f : 16.f;
    const float lumaScale = fullRange ? 1.f / 255.f : 1.f / 219.f;
    const float chromaScale = fullRange ? 1.f / 255.f : 1.f / 224.f;
    const float red = bt709 ? 1.5748f : 1.402f;
    const float greenU = bt709 ? 0.187324f : 0.344136f;
    const float greenV = bt709 ? 0.468124f : 0.714136f;
    const float blue = bt709 ? 1.8556f : 1.772f;

    for (int y = 0; y < output.height(); ++y)
    {
        float* colors[] = {output.colors.channel(0).row(y), output.colors.channel(1).row(y),
                           output.colors.channel(2).row(y)};
        for (int x = 0; x < output.width(); ++x)
        {
            const float dx = (x + 0.5f) / output.width();
            const float dy = (y + 0.5f) / output.height();
            float u = dx, v = dy;
            switch (rotation)
            {
            case 90: u = dy; v = 1.f - dx; break;
            case 180: u = 1.f - dx; v = 1.f - dy; break;
            case 270: u = 1.f - dy; v = dx; break;
            }
            const float sx = crop.x + std::clamp(u * crop.width - 0.5f, 0.f, crop.width - 1.f);
            const float sy = crop.y + std::clamp(v * crop.height - 0.5f, 0.f, crop.height - 1.f);
            const float luma = (yPlane.sample(sx, sy) - lumaOffset) * lumaScale;
            const float cb = (uPlane.sample((sx - 0.5f) / 2.f, (sy - 0.5f) / 2.f) - 128.f) * chromaScale;
            const float cr = (vPlane.sample((sx - 0.5f) / 2.f, (sy - 0.5f) / 2.f) - 128.f) * chromaScale;
            colors[0][x] = std::clamp(luma + red * cr, 0.f, 1.f);
            colors[1][x] = std::clamp(luma - greenU * cb - greenV * cr, 0.f, 1.f);
            colors[2][x] = std::clamp(luma + blue * cb, 0.f, 1.f);
        }
    }
}

ncnn::Mat prepareInput(const RgbPixels& image, const Tile& tile, PixelRange range, bool bgr)
{
    ncnn::Mat input(tile.width, tile.height, 3);
    if (input.empty()) throw std::bad_alloc();
    for (int c = 0; c < 3; ++c)
    {
        const ncnn::Mat source = image.colors.channel(bgr ? 2 - c : c);
        ncnn::Mat target = input.channel(c);
        for (int y = 0; y < tile.height; ++y)
        {
            const float* src = source.row(std::clamp(tile.y + y, 0, image.height() - 1));
            float* dst = target.row(y);
            for (int x = 0; x < tile.width; ++x)
                dst[x] = src[std::clamp(tile.x + x, 0, image.width() - 1)] * range.span + range.min;
        }
    }
    return input;
}

template<typename Source>
void writeOutput(const ncnn::Mat& output, const Source& source, const BitmapPixels& target,
                 const Tile& interior, const Tile& tile, int scale, PixelRange range, bool bgr)
{
    const int64_t expectedWidth = static_cast<int64_t>(tile.width) * scale;
    const int64_t expectedHeight = static_cast<int64_t>(tile.height) * scale;
    if (output.dims != 3 || output.c != 3 || output.elempack != 1 || output.elemsize != sizeof(float) ||
        output.w != expectedWidth || output.h != expectedHeight)
        throw std::runtime_error("Model output must be a 3-channel image matching the specified scale");

    const int cropX = (interior.x - tile.x) * scale;
    const int cropY = (interior.y - tile.y) * scale;
    for (int y = 0; y < interior.height * scale; ++y)
    {
        auto* dst = target.row(interior.y * scale + y) + interior.x * scale * 4;
        const float* colors[] = {output.channel(bgr ? 2 : 0).row(cropY + y) + cropX,
                                 output.channel(1).row(cropY + y) + cropX,
                                 output.channel(bgr ? 0 : 2).row(cropY + y) + cropX};
        for (int x = 0; x < interior.width * scale; ++x)
        {
            const int alpha = source.alphaAt(interior.x + x / scale, interior.y + y / scale);
            for (int c = 0; c < 3; ++c)
            {
                const float value = (colors[c][x] - range.min) / range.span;
                if (!std::isfinite(value))
                    throw std::runtime_error("Model returned a non-finite pixel");
                dst[c] = static_cast<uint8_t>(std::clamp(value, 0.f, 1.f) * alpha + 0.5f);
            }
            dst[3] = static_cast<uint8_t>(alpha);
            dst += 4;
        }
    }
}

template<typename Source>
void process(Model& model, const Source& source, const BitmapPixels& target,
             int scale, int tileSize, int overlap, PixelRange inputRange, PixelRange outputRange,
             bool inputBgr, bool outputBgr)
{
    const bool fixed = model.width > 0;
    const int stepX = fixed ? std::min(tileSize, model.width - 2 * overlap) : tileSize;
    const int stepY = fixed ? std::min(tileSize, model.height - 2 * overlap) : tileSize;
    if (stepX <= 0 || stepY <= 0)
        throw std::runtime_error("Fixed model input must be larger than twice the tile overlap");
    const int width = source.width();
    const int height = source.height();
    for (int y = 0; y < height;)
    {
        const int interiorHeight = std::min(stepY, height - y);
        for (int x = 0; x < width;)
        {
            const int interiorWidth = std::min(stepX, width - x);
            const Tile interior{x, y, interiorWidth, interiorHeight};
            Tile tile{x - overlap, y - overlap, model.width, model.height};
            if (!fixed)
            {
                tile.x = std::max(tile.x, 0);
                tile.y = std::max(tile.y, 0);
                const int right = x + interiorWidth;
                const int bottom = y + interiorHeight;
                tile.width = right + std::min(overlap, width - right) - tile.x;
                tile.height = bottom + std::min(overlap, height - bottom) - tile.y;
            }
            if (tile.width > std::numeric_limits<int>::max() / scale ||
                tile.height > std::numeric_limits<int>::max() / scale)
                throw std::runtime_error("Scaled model tile is too large");
            const auto input = prepareInput(source, tile, inputRange, inputBgr);
            const auto output = model.run(input);
            writeOutput(output, source, target, interior, tile, scale, outputRange, outputBgr);
            x += interiorWidth;
        }
        y += interiorHeight;
    }
}

void throwJava(JNIEnv* env, const char* type, const char* message)
{
    if (env->ExceptionCheck()) return;
    if (auto cls = env->FindClass(type))
    {
        env->ThrowNew(cls, message);
        env->DeleteLocalRef(cls);
    }
}

template<typename Work>
jlong callNative(JNIEnv* env, Work work)
{
    try { return work(); }
    catch (const std::bad_alloc&)
    {
        throwJava(env, "java/lang/OutOfMemoryError", "Could not allocate upscaler memory");
    }
    catch (const std::exception& failure)
    {
        throwJava(env, "java/lang/IllegalStateException", failure.what());
    }
    return 0;
}

std::string utf8(JNIEnv* env, jbyteArray bytes)
{
    const auto size = env->GetArrayLength(bytes);
    std::string value(size, '\0');
    env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(value.data()));
    if (env->ExceptionCheck()) throw std::runtime_error("Could not read model path");
    return value;
}

jboolean JNICALL isQnnBuilt(JNIEnv*, jobject)
{
#if defined(HAVE_QNN)
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

jlong JNICALL loadNcnn(JNIEnv* env, jobject, jobject assets, jbyteArray param, jboolean paramAsset,
                      jbyteArray weights, jboolean weightsAsset, jbyteArray inputName, jbyteArray outputName,
                      jint width, jint height, jboolean useGpu)
{
    return callNative(env, [&]() {
        auto model = std::make_unique<NcnnUpscaler>();
        model->width = width;
        model->height = height;
        model->inputName = utf8(env, inputName);
        model->outputName = utf8(env, outputName);
        if (useGpu) model->vulkan.acquire();
        model->net.opt.use_vulkan_compute = useGpu;
        model->net.opt.num_threads = std::min(4, ncnn::get_big_cpu_count());
        model->net.opt.use_fp16_storage = false;

        auto* manager = AAssetManager_fromJava(env, assets);
        if (!manager && (paramAsset || weightsAsset))
            throw std::runtime_error("Could not access Android assets");
        const auto paramPath = utf8(env, param);
        const auto weightPath = utf8(env, weights);
        const auto paramResult = paramAsset ? model->net.load_param(manager, paramPath.c_str())
                                            : model->net.load_param(paramPath.c_str());
        if (paramResult != 0) throw std::runtime_error("ncnn could not load model parameters");
        const auto& inputs = model->net.input_names();
        if (inputs.size() != 1 || model->inputName != inputs.front())
            throw std::runtime_error("ncnn model must expose one input matching inputName");
        const auto& outputs = model->net.output_names();
        if (std::find(outputs.begin(), outputs.end(), model->outputName) == outputs.end())
            throw std::runtime_error("ncnn outputName does not match a model output");
        const auto weightResult = weightsAsset ? model->net.load_model(manager, weightPath.c_str())
                                               : model->net.load_model(weightPath.c_str());
        if (weightResult != 0) throw std::runtime_error("ncnn could not load model weights");
        return reinterpret_cast<jlong>(static_cast<Model*>(model.release()));
    });
}

jlong JNICALL loadQnn(JNIEnv* env, jobject, jbyteArray bytes, jbyteArray nativeLibDir,
                     jboolean inputNhwc, jboolean outputNhwc, jint scale)
{
    return callNative(env, [&]() -> jlong {
#if defined(HAVE_QNN)
        const auto size = env->GetArrayLength(bytes);
        if (size == 0) throw std::runtime_error("Empty QNN context binary");
        std::vector<uint8_t> binary(size);
        env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(binary.data()));
        if (env->ExceptionCheck()) return 0;
        auto context = std::make_unique<QnnContext>();
        auto error = context->open(utf8(env, nativeLibDir));
        if (error.empty()) error = context->createContext(binary);
        if (!error.empty()) throw std::runtime_error(error);
        if (context->inputs.size() != 1 || context->outputs.size() != 1)
            throw std::runtime_error("QNN image model must have one input and one output");
        auto model = std::make_unique<QnnUpscaler>(std::move(context), inputNhwc, outputNhwc, scale);
        return reinterpret_cast<jlong>(static_cast<Model*>(model.release()));
#else
        throw std::runtime_error("Upscaler was built without QNN");
#endif
    });
}

void JNICALL upscale(JNIEnv* env, jobject, jlong handle, jobject input, jobject output,
                    jint scale, jint tileSize, jint overlap, jint inputRange, jint outputRange,
                    jboolean inputBgr, jboolean outputBgr, jboolean inputPremultiplied, jboolean inputOpaque)
{
    callNative(env, [&]() -> jlong {
        BitmapPixels source(env, input, inputOpaque, inputPremultiplied);
        BitmapPixels target(env, output);
        process(*reinterpret_cast<Model*>(handle), source, target, scale, tileSize, overlap,
                PixelRange(inputRange), PixelRange(outputRange), inputBgr, outputBgr);
        return 0;
    });
}

void JNICALL upscaleYuv(JNIEnv* env, jobject, jlong handle, jobjectArray planes, jintArray geometry,
                        jint inputWidth, jint inputHeight, jobject preview, jobject output,
                        jint scale, jint tileSize, jint overlap, jint inputRange, jint outputRange,
                        jboolean inputBgr, jboolean outputBgr)
{
    callNative(env, [&]() -> jlong {
        jint data[14];
        if (env->GetArrayLength(geometry) != 14 || env->GetArrayLength(planes) != 3)
            throw std::runtime_error("Invalid YUV frame descriptor");
        env->GetIntArrayRegion(geometry, 0, 14, data);
        if (env->ExceptionCheck()) return 0;
        const int width = data[0];
        const int height = data[1];
        const int chromaWidth = width / 2 + width % 2;
        const int chromaHeight = height / 2 + height % 2;
        const auto y = readPlane(env, planes, 0, width, height, data[8], data[9]);
        const auto u = readPlane(env, planes, 1, chromaWidth, chromaHeight, data[10], data[11]);
        const auto v = readPlane(env, planes, 2, chromaWidth, chromaHeight, data[12], data[13]);
        const Tile crop{data[2], data[3], data[4], data[5]};
        RgbPixels source(inputWidth, inputHeight);
        prepareYuv(y, u, v, crop, data[6], data[7], source);
        const Tile whole{0, 0, inputWidth, inputHeight};
        if (preview)
        {
            BitmapPixels pixels(env, preview);
            writeOutput(source.colors, source, pixels, whole, whole, 1, PixelRange(0), false);
        }
        BitmapPixels target(env, output);
        process(*reinterpret_cast<Model*>(handle), source, target, scale, tileSize, overlap,
                PixelRange(inputRange), PixelRange(outputRange), inputBgr, outputBgr);
        return 0;
    });
}

void JNICALL closeModel(JNIEnv*, jobject, jlong handle)
{
    delete reinterpret_cast<Model*>(handle);
}

}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*)
{
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    const JNINativeMethod methods[] = {
        native_method("isQnnBuilt", "()Z", isQnnBuilt),
        native_method("loadNcnn", "(Landroid/content/res/AssetManager;[BZ[BZ[B[BIIZ)J", loadNcnn),
        native_method("loadQnn", "([B[BZZI)J", loadQnn),
        native_method("upscale", "(JLandroid/graphics/Bitmap;Landroid/graphics/Bitmap;IIIIIZZZZ)V", upscale),
        native_method("upscaleYuv", "(J[Ljava/nio/ByteBuffer;[IIILandroid/graphics/Bitmap;Landroid/graphics/Bitmap;IIIIIZZ)V", upscaleYuv),
        native_method("close", "(J)V", closeModel),
    };
    return register_native_methods(env, "io/github/gd182/upscaler/internal/UpscaleNative",
                                   methods, sizeof(methods) / sizeof(methods[0])) ? JNI_VERSION_1_6 : JNI_ERR;
}
