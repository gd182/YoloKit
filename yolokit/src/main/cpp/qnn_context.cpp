#include "qnn_context.h"

#if defined(HAVE_QNN)

#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "logging.h"

namespace qnn_runtime
{

using GetProvidersFn = Qnn_ErrorHandle_t (*)(const QnnInterface_t***, uint32_t*);
using GetSystemProvidersFn = Qnn_ErrorHandle_t (*)(const QnnSystemInterface_t***, uint32_t*);

Qnn_DataType_t tensorType(const Qnn_Tensor_t& t) { return t.version == QNN_TENSOR_VERSION_2 ? t.v2.dataType : t.v1.dataType; }
uint32_t tensorRank(const Qnn_Tensor_t& t) { return t.version == QNN_TENSOR_VERSION_2 ? t.v2.rank : t.v1.rank; }
const uint32_t* tensorDims(const Qnn_Tensor_t& t) { return t.version == QNN_TENSOR_VERSION_2 ? t.v2.dimensions : t.v1.dimensions; }
const Qnn_QuantizeParams_t& tensorQuant(const Qnn_Tensor_t& t)
{
    return t.version == QNN_TENSOR_VERSION_2 ? t.v2.quantizeParams : t.v1.quantizeParams;
}

void setClientBuffer(Qnn_Tensor_t& t, void* data, uint32_t size)
{
    if (t.version == QNN_TENSOR_VERSION_2)
    {
        t.v2.memType = QNN_TENSORMEMTYPE_RAW;
        t.v2.clientBuf.data = data;
        t.v2.clientBuf.dataSize = size;
    }
    else
    {
        t.v1.memType = QNN_TENSORMEMTYPE_RAW;
        t.v1.clientBuf.data = data;
        t.v1.clientBuf.dataSize = size;
    }
}

size_t dtypeSize(Qnn_DataType_t t)
{
    switch (t)
    {
    case QNN_DATATYPE_FLOAT_32:
    case QNN_DATATYPE_INT_32:
    case QNN_DATATYPE_UINT_32:
        return 4;
    case QNN_DATATYPE_FLOAT_16:
    case QNN_DATATYPE_INT_16:
    case QNN_DATATYPE_UINT_16:
    case QNN_DATATYPE_UFIXED_POINT_16:
    case QNN_DATATYPE_SFIXED_POINT_16:
        return 2;
    case QNN_DATATYPE_INT_8:
    case QNN_DATATYPE_UINT_8:
    case QNN_DATATYPE_UFIXED_POINT_8:
    case QNN_DATATYPE_SFIXED_POINT_8:
        return 1;
    default:
        return 0;
    }
}

const char* dtypeName(Qnn_DataType_t t)
{
    switch (t)
    {
    case QNN_DATATYPE_FLOAT_32: return "fp32";
    case QNN_DATATYPE_FLOAT_16: return "fp16";
    case QNN_DATATYPE_UFIXED_POINT_8: return "u8q";
    case QNN_DATATYPE_UFIXED_POINT_16: return "u16q";
    case QNN_DATATYPE_SFIXED_POINT_8: return "i8q";
    case QNN_DATATYPE_SFIXED_POINT_16: return "i16q";
    case QNN_DATATYPE_UINT_8: return "u8";
    case QNN_DATATYPE_INT_8: return "i8";
    default: return "other";
    }
}

Quant quantOf(const Qnn_Tensor_t& t)
{
    Quant q;
    const Qnn_QuantizeParams_t& p = tensorQuant(t);
    if (p.quantizationEncoding == QNN_QUANTIZATION_ENCODING_SCALE_OFFSET)
    {
        q.scale = p.scaleOffsetEncoding.scale;
        q.offset = p.scaleOffsetEncoding.offset;
    }
    else if (p.quantizationEncoding == QNN_QUANTIZATION_ENCODING_BW_SCALE_OFFSET)
    {
        q.scale = p.bwScaleOffsetEncoding.scale;
        q.offset = p.bwScaleOffsetEncoding.offset;
    }
    return q;
}

float readElement(const uint8_t* base, size_t index, Qnn_DataType_t type, const Quant& q)
{
    switch (type)
    {
    case QNN_DATATYPE_FLOAT_32:
    {
        float v;
        std::memcpy(&v, base + index * 4, 4);
        return v;
    }
    case QNN_DATATYPE_FLOAT_16:
    {
        __fp16 v;
        std::memcpy(&v, base + index * 2, 2);
        return (float)v;
    }
    case QNN_DATATYPE_UFIXED_POINT_8:
        return (static_cast<int64_t>(base[index]) + q.offset) * q.scale;
    case QNN_DATATYPE_UFIXED_POINT_16:
    {
        uint16_t v;
        std::memcpy(&v, base + index * 2, 2);
        return (static_cast<int64_t>(v) + q.offset) * q.scale;
    }
    case QNN_DATATYPE_SFIXED_POINT_8:
        return (static_cast<int64_t>(static_cast<int8_t>(base[index])) + q.offset) * q.scale;
    case QNN_DATATYPE_SFIXED_POINT_16:
    {
        int16_t v;
        std::memcpy(&v, base + index * 2, 2);
        return (static_cast<int64_t>(v) + q.offset) * q.scale;
    }
    case QNN_DATATYPE_UINT_8:
        return (float)base[index];
    case QNN_DATATYPE_INT_8:
        return (float)(int8_t)base[index];
    default:
        return 0.f;
    }
}

int quantize(float value, const Quant& q, int min, int max)
{
    if (!std::isfinite(value) || !std::isfinite(q.scale) || q.scale <= 0.f) return 0;
    const double rounded = std::round(static_cast<double>(value / q.scale)) - q.offset;
    return static_cast<int>(std::clamp(rounded, static_cast<double>(min), static_cast<double>(max)));
}

void writeElement(uint8_t* base, size_t index, Qnn_DataType_t type, const Quant& q, float v)
{
    switch (type)
    {
    case QNN_DATATYPE_FLOAT_32:
        std::memcpy(base + index * 4, &v, 4);
        break;
    case QNN_DATATYPE_FLOAT_16:
    {
        __fp16 h = (__fp16)v;
        std::memcpy(base + index * 2, &h, 2);
        break;
    }
    case QNN_DATATYPE_UFIXED_POINT_8:
    case QNN_DATATYPE_UINT_8:
        base[index] = static_cast<uint8_t>(quantize(v, q, 0, 255));
        break;
    case QNN_DATATYPE_SFIXED_POINT_8:
    case QNN_DATATYPE_INT_8:
        base[index] = static_cast<uint8_t>(quantize(v, q, -128, 127));
        break;
    case QNN_DATATYPE_UFIXED_POINT_16:
    {
        const auto u = static_cast<uint16_t>(quantize(v, q, 0, 65535));
        std::memcpy(base + index * 2, &u, 2);
        break;
    }
    case QNN_DATATYPE_SFIXED_POINT_16:
    {
        const auto s = static_cast<int16_t>(quantize(v, q, -32768, 32767));
        std::memcpy(base + index * 2, &s, 2);
        break;
    }
    default:
        break;
    }
}

std::string allocateBuffers(std::vector<Qnn_Tensor_t>& tensors,
                            std::vector<std::vector<uint8_t>>& buffers)
{
    buffers.resize(tensors.size());
    for (size_t i = 0; i < tensors.size(); ++i)
    {
        auto& tensor = tensors[i];
        const auto type = tensorType(tensor);
        size_t bytes = dtypeSize(type);
        if (bytes == 0) return std::string("unsupported tensor type ") + dtypeName(type);
        const auto* dims = tensorDims(tensor);
        for (uint32_t d = 0; d < tensorRank(tensor); ++d)
        {
            if (!dims || dims[d] == 0 || bytes > std::numeric_limits<uint32_t>::max() / dims[d])
                return "invalid or oversized QNN tensor";
            bytes *= dims[d];
        }
        buffers[i].resize(bytes);
        setClientBuffer(tensor, buffers[i].data(), static_cast<uint32_t>(bytes));
    }
    return "";
}

std::string dimsToString(const uint32_t* d, uint32_t rank)
{
    std::string s = "[";
    for (uint32_t i = 0; i < rank; i++)
    {
        if (i) s += ",";
        s += std::to_string(d[i]);
    }
    return s + "]";
}

QnnContext::~QnnContext() { release(); }

void QnnContext::release()
{
    if (sysCtx && sys.systemContextFree) sys.systemContextFree(sysCtx);
    sysCtx = nullptr;
    if (context && qnn.contextFree) qnn.contextFree(context, nullptr);
    context = nullptr;
    if (device && qnn.deviceFree) qnn.deviceFree(device);
    device = nullptr;
    if (backend && qnn.backendFree) qnn.backendFree(backend);
    backend = nullptr;
    inputs.clear();
    outputs.clear();
    if (systemLib) dlclose(systemLib);
    systemLib = nullptr;
    if (backendLib) dlclose(backendLib);
    backendLib = nullptr;
}

std::string QnnContext::open(const std::string& nativeLibDir)
{
    std::string adsp = nativeLibDir + ";/vendor/lib/rfsa/adsp;/vendor/dsp/cdsp;/system/lib/rfsa/adsp";
    setenv("ADSP_LIBRARY_PATH", adsp.c_str(), 1);

    backendLib = dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
    if (!backendLib) return std::string("dlopen libQnnHtp.so failed: ") + dlerror();
    systemLib = dlopen("libQnnSystem.so", RTLD_NOW | RTLD_LOCAL);
    if (!systemLib) return std::string("dlopen libQnnSystem.so failed: ") + dlerror();

    auto getProviders = (GetProvidersFn)dlsym(backendLib, "QnnInterface_getProviders");
    if (!getProviders) return "QnnInterface_getProviders not found";
    const QnnInterface_t** providers = nullptr;
    uint32_t count = 0;
    if (getProviders(&providers, &count) != QNN_SUCCESS || count == 0) return "no QNN backend providers";
    bool found = false;
    for (uint32_t i = 0; i < count; i++)
    {
        const Qnn_Version_t& v = providers[i]->apiVersion.coreApiVersion;
        if (v.major == QNN_API_VERSION_MAJOR && v.minor >= QNN_API_VERSION_MINOR)
        {
            qnn = providers[i]->QNN_INTERFACE_VER_NAME;
            found = true;
            break;
        }
    }
    if (!found) return "no compatible QNN backend API version (SDK headers vs runtime libs mismatch)";

    auto getSysProviders = (GetSystemProvidersFn)dlsym(systemLib, "QnnSystemInterface_getProviders");
    if (!getSysProviders) return "QnnSystemInterface_getProviders not found";
    const QnnSystemInterface_t** sysProviders = nullptr;
    uint32_t sysCount = 0;
    if (getSysProviders(&sysProviders, &sysCount) != QNN_SUCCESS || sysCount == 0) return "no QNN system providers";
    found = false;
    for (uint32_t i = 0; i < sysCount; i++)
    {
        const Qnn_Version_t& v = sysProviders[i]->systemApiVersion;
        if (v.major == QNN_SYSTEM_API_VERSION_MAJOR && v.minor >= QNN_SYSTEM_API_VERSION_MINOR)
        {
            sys = sysProviders[i]->QNN_SYSTEM_INTERFACE_VER_NAME;
            found = true;
            break;
        }
    }
    if (!found) return "no compatible QNN system API version";
    return "";
}

std::string QnnContext::createContext(const std::vector<uint8_t>& binary)
{
    Qnn_ErrorHandle_t err = qnn.backendCreate(nullptr, nullptr, &backend);
    if (err != QNN_SUCCESS) return "backendCreate failed: " + std::to_string((long long)err);

    if (qnn.deviceCreate)
    {
        err = qnn.deviceCreate(nullptr, nullptr, &device);
        if (err != QNN_SUCCESS)
        {
            YOLOKIT_LOG_ERROR("QnnContext", "deviceCreate failed: %lld", (long long)err);
            device = nullptr;
        }
    }

    err = qnn.contextCreateFromBinary(backend, device, nullptr, binary.data(), binary.size(), &context, nullptr);
    if (err != QNN_SUCCESS)
        return "contextCreateFromBinary failed: " + std::to_string((long long)err) +
               " (context binary must be built for this SoC's HTP arch with the same QNN SDK version as the runtime libs)";

    err = sys.systemContextCreate(&sysCtx);
    if (err != QNN_SUCCESS) return "systemContextCreate failed: " + std::to_string((long long)err);

    const QnnSystemContext_BinaryInfo_t* binaryInfo = nullptr;
    Qnn_ContextBinarySize_t binaryInfoSize = 0;
    err = sys.systemContextGetBinaryInfo(sysCtx, (void*)binary.data(), binary.size(), &binaryInfo, &binaryInfoSize);
    if (err != QNN_SUCCESS || !binaryInfo) return "systemContextGetBinaryInfo failed: " + std::to_string((long long)err);

    const QnnSystemContext_GraphInfo_t* graphs = nullptr;
    uint32_t numGraphs = 0;
    if (binaryInfo->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1)
    {
        graphs = binaryInfo->contextBinaryInfoV1.graphs;
        numGraphs = binaryInfo->contextBinaryInfoV1.numGraphs;
    }
    else if (binaryInfo->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2)
    {
        graphs = binaryInfo->contextBinaryInfoV2.graphs;
        numGraphs = binaryInfo->contextBinaryInfoV2.numGraphs;
    }
    else if (binaryInfo->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3)
    {
        graphs = binaryInfo->contextBinaryInfoV3.graphs;
        numGraphs = binaryInfo->contextBinaryInfoV3.numGraphs;
    }
    else
    {
        return "unsupported context binary info version " + std::to_string((int)binaryInfo->version);
    }
    if (numGraphs == 0 || !graphs) return "context binary has no graphs";

    const char* graphName = nullptr;
    Qnn_Tensor_t* graphInputs = nullptr;
    Qnn_Tensor_t* graphOutputs = nullptr;
    uint32_t numIn = 0;
    uint32_t numOut = 0;
    if (graphs[0].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1)
    {
        const auto& g = graphs[0].graphInfoV1;
        graphName = g.graphName;
        graphInputs = g.graphInputs;
        numIn = g.numGraphInputs;
        graphOutputs = g.graphOutputs;
        numOut = g.numGraphOutputs;
    }
    else if (graphs[0].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2)
    {
        const auto& g = graphs[0].graphInfoV2;
        graphName = g.graphName;
        graphInputs = g.graphInputs;
        numIn = g.numGraphInputs;
        graphOutputs = g.graphOutputs;
        numOut = g.numGraphOutputs;
    }
    else if (graphs[0].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3)
    {
        const auto& g = graphs[0].graphInfoV3;
        graphName = g.graphName;
        graphInputs = g.graphInputs;
        numIn = g.numGraphInputs;
        graphOutputs = g.graphOutputs;
        numOut = g.numGraphOutputs;
    }
    else
    {
        return "unsupported graph info version " + std::to_string((int)graphs[0].version);
    }
    if (numIn == 0 || numOut == 0 || !graphInputs || !graphOutputs) return "graph has no inputs or outputs";

    err = qnn.graphRetrieve(context, graphName, &graph);
    if (err != QNN_SUCCESS) return "graphRetrieve failed: " + std::to_string((long long)err);

    inputs.assign(graphInputs, graphInputs + numIn);
    outputs.assign(graphOutputs, graphOutputs + numOut);
    const auto inputError = allocateBuffers(inputs, inputBufs);
    if (!inputError.empty()) return "input: " + inputError;
    const auto outputError = allocateBuffers(outputs, outputBufs);
    if (!outputError.empty()) return "output: " + outputError;
    return "";
}

Qnn_ErrorHandle_t QnnContext::execute()
{
    return qnn.graphExecute(graph, inputs.data(), static_cast<uint32_t>(inputs.size()),
                            outputs.data(), static_cast<uint32_t>(outputs.size()), nullptr, nullptr);
}

}

#endif
