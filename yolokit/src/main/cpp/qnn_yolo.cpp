#include "qnn_yolo.h"

#include <android/log.h>

#include "logging.h"

#define QLOG_TAG "QnnYolo"
#define QLOGI(...) YOLOKIT_LOG_INFO(QLOG_TAG, __VA_ARGS__)
#define QLOGE(...) YOLOKIT_LOG_ERROR(QLOG_TAG, __VA_ARGS__)

#if defined(HAVE_QNN)

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <mat.h>

#include "qnn_context.h"

using namespace qnn_runtime;

namespace
{

float iouOf(const Object& a, const Object& b)
{
    float x0 = std::max(a.x, b.x);
    float y0 = std::max(a.y, b.y);
    float x1 = std::min(a.x + a.w, b.x + b.w);
    float y1 = std::min(a.y + a.h, b.y + b.h);
    float inter = std::max(0.f, x1 - x0) * std::max(0.f, y1 - y0);
    float uni = a.w * a.h + b.w * b.h - inter;
    return uni > 0.f ? inter / uni : 0.f;
}

}

struct QnnYolo::Impl : QnnContext
{    int inW = 0;
    int inH = 0;
    bool nhwc = true;
    int numClass = 0;
    bool boxesNormalized = false;
    bool channelFirst = true;
    bool splitOutput = false;
    bool boxChannelFirst = true;
    bool scoreChannelFirst = true;
    int channels = 0;
    int anchors = 0;
    std::string info;

    std::vector<uint8_t> lut;
    std::vector<float> outF;
    std::vector<Object> proposals;
    std::vector<Object> kept;
#if YOLOKIT_ENABLE_DIAGNOSTICS
    double accPre = 0;
    double accExec = 0;
    double accPost = 0;
    int accFrames = 0;
    bool inputRangeLogged = false;
    bool outputRangeLogged = false;
#endif

    std::string configure()
    {
        const Qnn_Tensor_t& in = inputs[0];
        uint32_t rank = tensorRank(in);
        const uint32_t* d = tensorDims(in);
        if (rank != 4) return "input rank " + std::to_string(rank) + " is not 4";
        if (d[3] == 3)
        {
            nhwc = true;
            inH = (int)d[1];
            inW = (int)d[2];
        }
        else if (d[1] == 3)
        {
            nhwc = false;
            inH = (int)d[2];
            inW = (int)d[3];
        }
        else
        {
            return "input dims " + dimsToString(d, rank) + " are neither NHWC nor NCHW with 3 channels";
        }

        const Qnn_Tensor_t& out = outputs[0];
        uint32_t orank = tensorRank(out);
        const uint32_t* od = tensorDims(out);
        if (orank != 3) return "output rank " + std::to_string(orank) + " is not 3, dims " + dimsToString(od, orank);
        uint32_t expected = 4 + (uint32_t)numClass;
        if (outputs.size() == 2)
        {
            const uint32_t* sd = tensorDims(outputs[1]);
            if (tensorRank(outputs[1]) != 3)
                return "score output rank is not 3";
            if (od[1] == 4) { boxChannelFirst = true; anchors = (int)od[2]; }
            else if (od[2] == 4) { boxChannelFirst = false; anchors = (int)od[1]; }
            else return "box output dims " + dimsToString(od, orank) + " do not contain 4 channels";
            if (sd[1] == (uint32_t)numClass) { scoreChannelFirst = true; }
            else if (sd[2] == (uint32_t)numClass) { scoreChannelFirst = false; }
            else return "score output dims " + dimsToString(sd, 3) + " do not match " + std::to_string(numClass) + " classes";
            const int scoreAnchors = scoreChannelFirst ? (int)sd[2] : (int)sd[1];
            if (scoreAnchors != anchors) return "box and score outputs have different anchor counts";
            splitOutput = true;
            channelFirst = true;
            channels = (int)expected;
        }
        else if (od[1] == expected)
        {
            channelFirst = true;
            channels = (int)od[1];
            anchors = (int)od[2];
        }
        else if (od[2] == expected)
        {
            channelFirst = false;
            channels = (int)od[2];
            anchors = (int)od[1];
        }
        else
        {
            return "output dims " + dimsToString(od, orank) + " do not match 4+" + std::to_string(numClass) + " classes";
        }
        outF.assign((size_t)channels * anchors, 0.f);

        Qnn_DataType_t t = tensorType(in);
        Quant q = quantOf(in);
        const size_t lutEsz = dtypeSize(t);
        lut.assign(256 * lutEsz, 0);
        for (int p = 0; p < 256; p++)
            writeElement(lut.data(), (size_t)p, t, q, p / 255.f);

        const Qnn_Tensor_t& scoreOut = splitOutput ? outputs[1] : out;
        const Quant oq = quantOf(scoreOut);
        const Qnn_DataType_t outType = tensorType(scoreOut);
        const bool quantizedOutput = outType == QNN_DATATYPE_UFIXED_POINT_8 ||
                                     outType == QNN_DATATYPE_SFIXED_POINT_8 ||
                                     outType == QNN_DATATYPE_UFIXED_POINT_16 ||
                                     outType == QNN_DATATYPE_SFIXED_POINT_16;
        if (quantizedOutput && oq.scale > 0.25f)
        {
            return "quantized output scale " + std::to_string(oq.scale) +
                   " is too coarse for YOLO class scores (0..1); rebuild INT8 model with a float output";
        }
        info = "in " + dimsToString(d, rank) + " " + dtypeName(t) +
               " q(enc=" + std::to_string((int)tensorQuant(in).quantizationEncoding) +
               ",scale=" + std::to_string(q.scale) + ",offset=" + std::to_string(q.offset) + ") | out " +
               (splitOutput ? "split " : "") + dimsToString(od, orank) + " " + dtypeName(outType) +
               " q(enc=" + std::to_string((int)tensorQuant(scoreOut).quantizationEncoding) +
               ",scale=" + std::to_string(oq.scale) + ",offset=" + std::to_string(oq.offset) + ")";
        return "";
    }
};

QnnYolo::QnnYolo() : impl_(new Impl) {}

QnnYolo::~QnnYolo() = default;

std::string QnnYolo::describe() const { return impl_->info; }

std::string QnnYolo::load(AAssetManager* mgr, const std::string& model_asset, const std::string& native_lib_dir,
                          int num_class, bool boxes_normalized)
{
    AAsset* asset = AAssetManager_open(mgr, model_asset.c_str(), AASSET_MODE_STREAMING);
    if (!asset) return "cannot open asset " + model_asset;
    off_t length = AAsset_getLength(asset);
    std::vector<uint8_t> binary((size_t)length);
    size_t got = 0;
    while (got < binary.size())
    {
        int n = AAsset_read(asset, binary.data() + got, binary.size() - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    AAsset_close(asset);
    if (got != binary.size()) return "short read of asset " + model_asset;
    return load(binary, native_lib_dir, num_class, boxes_normalized);
}

std::string QnnYolo::load(const std::vector<uint8_t>& binary, const std::string& native_lib_dir,
                          int num_class, bool boxes_normalized)
{
    if (binary.empty()) return "empty QNN model binary";

    impl_->numClass = num_class;
    impl_->boxesNormalized = boxes_normalized;

    std::string err = impl_->open(native_lib_dir);
    if (!err.empty()) return err;
    err = impl_->createContext(binary);
    if (!err.empty()) return err;
    err = impl_->configure();
    if (!err.empty()) return err;
    QLOGI("ready: %s", impl_->info.c_str());
    return "";
}

int QnnYolo::detect(const unsigned char* rgba, int width, int height, std::vector<Object>& objects,
                    float prob_threshold, float nms_threshold)
{
    Impl& s = *impl_;
    objects.clear();
    if (!s.graph) return -1;
#if YOLOKIT_ENABLE_DIAGNOSTICS
    const auto tStart = std::chrono::steady_clock::now();
#endif

    float scale = std::min((float)s.inW / width, (float)s.inH / height);
    int newW = (int)std::lround(width * scale);
    int newH = (int)std::lround(height * scale);
    int padX = (s.inW - newW) / 2;
    int padY = (s.inH - newH) / 2;

    ncnn::Mat resized = ncnn::Mat::from_pixels_resize(rgba, ncnn::Mat::PIXEL_RGBA2RGB, width, height, newW, newH);
    ncnn::Mat padded;
    ncnn::copy_make_border(resized, padded, padY, s.inH - newH - padY, padX, s.inW - newW - padX,
                           ncnn::BORDER_CONSTANT, 114.f);

    const Qnn_Tensor_t& in = s.inputs[0];
    Qnn_DataType_t itype = tensorType(in);
    uint8_t* dst = s.inputBufs[0].data();
    const size_t esz = dtypeSize(itype);

    const uint8_t* lut = s.lut.data();
    auto fill = [&](auto store) {
        for (int c = 0; c < 3; c++)
        {
            const float* plane = padded.channel(c);
            for (int y = 0; y < s.inH; y++)
            {
                const float* row = plane + (size_t)y * s.inW;
                for (int x = 0; x < s.inW; x++)
                {
                    int p = (int)(row[x] + 0.5f);
                    p = p < 0 ? 0 : (p > 255 ? 255 : p);
                    size_t idx = s.nhwc ? ((size_t)y * s.inW + x) * 3 + c : ((size_t)c * s.inH + y) * s.inW + x;
                    store(idx, p);
                }
            }
        }
    };
    if (esz == 1)
        fill([&](size_t i, int p) { dst[i] = lut[p]; });
    else if (esz == 2)
        fill([&](size_t i, int p) { std::memcpy(dst + i * 2, lut + (size_t)p * 2, 2); });
    else
        fill([&](size_t i, int p) { std::memcpy(dst + i * 4, lut + (size_t)p * 4, 4); });

#if YOLOKIT_ENABLE_DIAGNOSTICS
    if (!s.inputRangeLogged)
    {
        double sums[3] = {0.0, 0.0, 0.0};
        float mins[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
        float maxs[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
        const size_t pixels = (size_t)s.inW * s.inH;
        for (int c = 0; c < 3; c++)
        {
            const float* plane = padded.channel(c);
            for (size_t i = 0; i < pixels; i++)
            {
                const float v = plane[i] / 255.f;
                sums[c] += v;
                mins[c] = std::min(mins[c], v);
                maxs[c] = std::max(maxs[c], v);
            }
        }
        QLOGI("first input RGB: R=[%.4f,%.4f] mean=%.4f G=[%.4f,%.4f] mean=%.4f "
              "B=[%.4f,%.4f] mean=%.4f layout=%s",
              mins[0], maxs[0], sums[0] / pixels, mins[1], maxs[1], sums[1] / pixels,
              mins[2], maxs[2], sums[2] / pixels, s.nhwc ? "NHWC" : "NCHW");
        s.inputRangeLogged = true;
    }
#endif

#if YOLOKIT_ENABLE_DIAGNOSTICS
    const auto tPre = std::chrono::steady_clock::now();
#endif

    Qnn_ErrorHandle_t err = s.execute();
    if (err != QNN_SUCCESS)
    {
        QLOGE("graphExecute failed: %lld", (long long)err);
        return -1;
    }

#if YOLOKIT_ENABLE_DIAGNOSTICS
    const auto tExec = std::chrono::steady_clock::now();
#endif

    auto readOutput = [&](int outputIndex, int outputChannels, bool outputChannelFirst, int dstChannel) {
        const Qnn_Tensor_t& tensor = s.outputs[outputIndex];
        const Qnn_DataType_t type = tensorType(tensor);
        const Quant quant = quantOf(tensor);
        const uint8_t* src = s.outputBufs[outputIndex].data();
        for (int c = 0; c < outputChannels; c++)
            for (int a = 0; a < s.anchors; a++)
            {
                const size_t srcIndex = outputChannelFirst ? (size_t)c * s.anchors + a
                                                           : (size_t)a * outputChannels + c;
                s.outF[(size_t)(dstChannel + c) * s.anchors + a] = readElement(src, srcIndex, type, quant);
            }
    };
    if (s.splitOutput)
    {
        readOutput(0, 4, s.boxChannelFirst, 0);
        readOutput(1, s.numClass, s.scoreChannelFirst, 4);
    }
    else
    {
        readOutput(0, s.channels, s.channelFirst, 0);
    }

    const float xMul = s.boxesNormalized ? (float)s.inW : 1.f;
    const float yMul = s.boxesNormalized ? (float)s.inH : 1.f;
    auto at = [&](int ch, int a) -> float {
        return s.channelFirst ? s.outF[(size_t)ch * s.anchors + a] : s.outF[(size_t)a * s.channels + ch];
    };

    std::vector<Object>& proposals = s.proposals;
    proposals.clear();
    proposals.reserve(std::min(s.anchors, 300));
#if YOLOKIT_ENABLE_DIAGNOSTICS
    float frameMaxScore = -FLT_MAX;
#endif
    for (int a = 0; a < s.anchors; a++)
    {
        int label = 0;
        float score = at(4, a);
        for (int c = 1; c < s.numClass; c++)
        {
            float v = at(4 + c, a);
            if (v > score)
            {
                score = v;
                label = c;
            }
        }
#if YOLOKIT_ENABLE_DIAGNOSTICS
        frameMaxScore = std::max(frameMaxScore, score);
#endif
        if (score < prob_threshold) continue;
        float cx = at(0, a) * xMul;
        float cy = at(1, a) * yMul;
        float w = at(2, a) * xMul;
        float h = at(3, a) * yMul;
        Object o;
        o.x = cx - w * 0.5f;
        o.y = cy - h * 0.5f;
        o.w = w;
        o.h = h;
        o.label = label;
        o.prob = score;
        proposals.push_back(o);
    }

#if YOLOKIT_ENABLE_DIAGNOSTICS
    if (!s.outputRangeLogged)
    {
        const size_t total = (size_t)s.channels * s.anchors;
        float minValue = FLT_MAX;
        float maxValue = -FLT_MAX;
        float maxScore = -FLT_MAX;
        float maxBox = -FLT_MAX;
        int bestAnchor = -1;
        for (size_t i = 0; i < total; i++)
        {
            minValue = std::min(minValue, s.outF[i]);
            maxValue = std::max(maxValue, s.outF[i]);
        }
        for (int a = 0; a < s.anchors; a++)
        {
            for (int c = 0; c < 4; c++) maxBox = std::max(maxBox, at(c, a));
            for (int c = 0; c < s.numClass; c++)
            {
                const float score = at(4 + c, a);
                if (score > maxScore)
                {
                    maxScore = score;
                    bestAnchor = a;
                }
            }
        }
        QLOGI("first output: range=[%.6f, %.6f] maxBox=%.6f maxScore=%.6f proposals=%zu threshold=%.4f",
              minValue, maxValue, maxBox, maxScore, proposals.size(), prob_threshold);
        for (int c = 0; c < s.channels; c++)
        {
            float channelMin = FLT_MAX;
            float channelMax = -FLT_MAX;
            for (int a = 0; a < s.anchors; a++)
            {
                const float v = at(c, a);
                channelMin = std::min(channelMin, v);
                channelMax = std::max(channelMax, v);
            }
            QLOGI("output channel %d: range=[%.6f, %.6f]", c, channelMin, channelMax);
        }
        if (bestAnchor >= 0)
        {
            std::string values;
            for (int c = 0; c < s.channels; c++)
            {
                if (!values.empty()) values += ",";
                values += std::to_string(at(c, bestAnchor));
            }
            QLOGI("best anchor %d values=[%s]", bestAnchor, values.c_str());
        }
        s.outputRangeLogged = true;
    }
#endif

    std::sort(proposals.begin(), proposals.end(), [](const Object& a, const Object& b) { return a.prob > b.prob; });
    if (proposals.size() > 300) proposals.resize(300);

    std::vector<Object>& kept = s.kept;
    kept.clear();
    kept.reserve(proposals.size());
    for (const Object& p : proposals)
    {
        bool keep = true;
        for (const Object& k : kept)
        {
            if (iouOf(p, k) > nms_threshold)
            {
                keep = false;
                break;
            }
        }
        if (keep) kept.push_back(p);
    }

    for (Object o : kept)
    {
        float x0 = (o.x - padX) / scale;
        float y0 = (o.y - padY) / scale;
        float x1 = (o.x + o.w - padX) / scale;
        float y1 = (o.y + o.h - padY) / scale;
        x0 = std::max(0.f, std::min(x0, (float)(width - 1)));
        y0 = std::max(0.f, std::min(y0, (float)(height - 1)));
        x1 = std::max(0.f, std::min(x1, (float)(width - 1)));
        y1 = std::max(0.f, std::min(y1, (float)(height - 1)));
        o.x = x0;
        o.y = y0;
        o.w = x1 - x0;
        o.h = y1 - y0;
        if (o.w > 1.f && o.h > 1.f) objects.push_back(o);
    }

#if YOLOKIT_ENABLE_DIAGNOSTICS
    const auto tEnd = std::chrono::steady_clock::now();
    auto ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    s.accPre += ms(tStart, tPre);
    s.accExec += ms(tPre, tExec);
    s.accPost += ms(tExec, tEnd);
    if (++s.accFrames == 90)
    {
        QLOGI("avg over 90 frames: preprocess %.1f ms | NPU execute %.1f ms | postprocess %.1f ms | "
              "maxScore %.6f | proposals %zu | detections %zu | threshold %.4f",
              s.accPre / 90, s.accExec / 90, s.accPost / 90, frameMaxScore,
              proposals.size(), objects.size(), prob_threshold);
        s.accPre = s.accExec = s.accPost = 0;
        s.accFrames = 0;
    }
#endif
    return 0;
}

#else

struct QnnYolo::Impl
{
};

QnnYolo::QnnYolo() : impl_(new Impl) {}

QnnYolo::~QnnYolo() = default;

std::string QnnYolo::describe() const { return ""; }

std::string QnnYolo::load(AAssetManager*, const std::string&, const std::string&, int, bool)
{
    return "built without the QNN SDK: set qnn.sdk.dir in local.properties (or QNN_SDK_ROOT) and rebuild";
}

std::string QnnYolo::load(const std::vector<uint8_t>&, const std::string&, int, bool)
{
    return "built without the QNN SDK: set qnn.sdk.dir in local.properties (or QNN_SDK_ROOT) and rebuild";
}

int QnnYolo::detect(const unsigned char*, int, int, std::vector<Object>& objects, float, float)
{
    objects.clear();
    return -1;
}

#endif
