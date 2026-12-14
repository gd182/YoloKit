#pragma once

#if defined(HAVE_QNN)

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "QnnInterface.h"
#include "System/QnnSystemInterface.h"

namespace qnn_runtime
{

struct Quant
{
    float scale = 1.f;
    int32_t offset = 0;
};

Qnn_DataType_t tensorType(const Qnn_Tensor_t& tensor);
uint32_t tensorRank(const Qnn_Tensor_t& tensor);
const uint32_t* tensorDims(const Qnn_Tensor_t& tensor);
const Qnn_QuantizeParams_t& tensorQuant(const Qnn_Tensor_t& tensor);
size_t dtypeSize(Qnn_DataType_t type);
const char* dtypeName(Qnn_DataType_t type);
Quant quantOf(const Qnn_Tensor_t& tensor);
float readElement(const uint8_t* base, size_t index, Qnn_DataType_t type, const Quant& quant);
void writeElement(uint8_t* base, size_t index, Qnn_DataType_t type, const Quant& quant, float value);
std::string dimsToString(const uint32_t* dimensions, uint32_t rank);

struct QnnContext
{
    QnnContext() = default;
    QnnContext(const QnnContext&) = delete;
    QnnContext& operator=(const QnnContext&) = delete;
    ~QnnContext();

    std::string open(const std::string& nativeLibDir);
    std::string createContext(const std::vector<uint8_t>& binary);
    Qnn_ErrorHandle_t execute();

    void* backendLib = nullptr;
    void* systemLib = nullptr;
    QNN_INTERFACE_VER_TYPE qnn{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    QnnSystemContext_Handle_t sysCtx = nullptr;

    std::vector<Qnn_Tensor_t> inputs;
    std::vector<Qnn_Tensor_t> outputs;
    std::vector<std::vector<uint8_t>> inputBufs;
    std::vector<std::vector<uint8_t>> outputBufs;

private:
    void release();
};

}

#endif
