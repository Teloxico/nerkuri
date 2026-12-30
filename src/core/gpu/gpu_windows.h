/**
 * @file gpu_windows.h
 * @brief NVML, cached DXGI inventory and optional WDDM performance counters.
 */

#pragma once

#ifdef _WIN32

#include "gpu_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi1_4.h>
#include <pdh.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using nvmlReturn_t             = unsigned int;
using nvmlDevice_t             = void*;
using nvmlTemperatureSensors_t = unsigned int;
using nvmlClockType_t          = unsigned int;

struct nvmlUtilization_t {
    unsigned int gpu;
    unsigned int memory;
};

struct nvmlMemory_t {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

struct nvmlPciInfo_t {
    char         busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char         busId[32];
};

static constexpr nvmlReturn_t             NVML_SUCCESS         = 0;
static constexpr nvmlTemperatureSensors_t NVML_TEMPERATURE_GPU = 0;
static constexpr nvmlClockType_t          NVML_CLOCK_GRAPHICS  = 0;
static constexpr nvmlClockType_t          NVML_CLOCK_MEM       = 2;

using pfn_nvmlInit_v2                   = nvmlReturn_t (*)();
using pfn_nvmlShutdown                  = nvmlReturn_t (*)();
using pfn_nvmlDeviceGetCount_v2         = nvmlReturn_t (*)(unsigned int*);
using pfn_nvmlDeviceGetHandleByIndex_v2 = nvmlReturn_t (*)(unsigned int, nvmlDevice_t*);
using pfn_nvmlDeviceGetName             = nvmlReturn_t (*)(nvmlDevice_t, char*, unsigned int);
using pfn_nvmlDeviceGetTemperature      = nvmlReturn_t (*)(nvmlDevice_t, nvmlTemperatureSensors_t, unsigned int*);
using pfn_nvmlDeviceGetUtilizationRates = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);
using pfn_nvmlDeviceGetMemoryInfo       = nvmlReturn_t (*)(nvmlDevice_t, nvmlMemory_t*);
using pfn_nvmlDeviceGetPowerUsage       = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetEnforcedPowerLimit = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetFanSpeed         = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetClockInfo        = nvmlReturn_t (*)(nvmlDevice_t, nvmlClockType_t, unsigned int*);
using pfn_nvmlDeviceGetEncoderUtilization = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*, unsigned int*);
using pfn_nvmlDeviceGetDecoderUtilization = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*, unsigned int*);
using pfn_nvmlDeviceGetPciInfo_v3       = nvmlReturn_t (*)(nvmlDevice_t, nvmlPciInfo_t*);
using pfn_nvmlSystemGetDriverVersion    = nvmlReturn_t (*)(char*, unsigned int);

namespace rm {
// Both engine and adapter memory counters encode the adapter in their name.
bool parseGpuLuid(const char* name, uint64_t& luid);

enum class GpuSource { Nvml, Wddm, Merge };

// A name alone cannot identify a member of a group of identical GPUs.
// Keep the more complete population and never merge an ambiguous pair.
constexpr GpuSource gpuSource(size_t nvml, size_t dxgi) {
    if (nvml == 1 && dxgi == 1) return GpuSource::Merge;
    return nvml < dxgi ? GpuSource::Wddm : GpuSource::Nvml;
}
}

class WindowsGPU : public GPU {
public:
    WindowsGPU();
    ~WindowsGPU() override;

    void        update()         override;
    GpuSnapshot snapshot() const override;
    std::unordered_map<int, ProcessGpuUsage> perProcessGpu() const override;

private:
    void loadNvml();
    void unloadNvml();
    void queryNvml(std::vector<GpuInfo>& out);

    void ensureDxgiFactory();
    void releaseDxgiFactory();
    void queryDxgiAndPdh(std::vector<GpuInfo>& out,
                         std::unordered_map<int, ProcessGpuUsage>& outPerProc);

    void initGpuEnginePdh();
    void closeGpuEnginePdh();
    struct AdapterSample {
        float load = -1.f;
        std::string engine;
        int64_t dedicated = -1, shared = -1;
    };
    std::unordered_map<uint64_t, AdapterSample> sampleAdapters(
        std::unordered_map<int, ProcessGpuUsage>& outPerProc);

    HMODULE      nvmlLib_         = nullptr;
    bool         nvmlInitialized_ = false;
    bool         nvmlSupported_   = false;
    unsigned int nvmlDeviceCount_ = 0;

    pfn_nvmlInit_v2                     fnInit_          = nullptr;
    pfn_nvmlShutdown                    fnShutdown_      = nullptr;
    pfn_nvmlDeviceGetCount_v2           fnGetCount_      = nullptr;
    pfn_nvmlDeviceGetHandleByIndex_v2   fnGetHandle_     = nullptr;
    pfn_nvmlDeviceGetName               fnGetName_       = nullptr;
    pfn_nvmlDeviceGetTemperature        fnGetTemp_       = nullptr;
    pfn_nvmlDeviceGetUtilizationRates   fnGetUtil_       = nullptr;
    pfn_nvmlDeviceGetMemoryInfo         fnGetMemInfo_    = nullptr;
    pfn_nvmlDeviceGetPowerUsage         fnGetPower_      = nullptr;
    pfn_nvmlDeviceGetEnforcedPowerLimit fnGetPowerLimit_ = nullptr;
    pfn_nvmlDeviceGetFanSpeed           fnGetFan_        = nullptr;
    pfn_nvmlDeviceGetClockInfo          fnGetClock_      = nullptr;
    pfn_nvmlDeviceGetEncoderUtilization fnGetEncUtil_    = nullptr;
    pfn_nvmlDeviceGetDecoderUtilization fnGetDecUtil_    = nullptr;
    pfn_nvmlDeviceGetPciInfo_v3         fnGetPciInfo_    = nullptr;
    pfn_nvmlSystemGetDriverVersion      fnGetDriver_     = nullptr;

    struct Adapter {
        DXGI_ADAPTER_DESC1 description;
        std::string name;
        size_t sameModel = 0;
    };
    IDXGIFactory1* dxgiFactory_ = nullptr;
    std::vector<Adapter> adapters_;

    // Universal WDDM GPU Engine + Process Memory PDH wildcard counters (AMD/Intel/NVIDIA non-admin!)
    PDH_HQUERY   pdhGpuQuery_   = nullptr;
    PDH_HCOUNTER pdhGpuEngCnt_  = nullptr;
    PDH_HCOUNTER pdhGpuMemCnt_  = nullptr;
    PDH_HCOUNTER dedicated_ = nullptr, shared_ = nullptr;
    std::vector<PDH_FMT_COUNTERVALUE_ITEM_A> scratch_;
    size_t counterItems(PDH_HCOUNTER counter, DWORD format);

    mutable std::mutex                       mutex_;
    GpuSnapshot                              current_;
    std::unordered_map<int, ProcessGpuUsage> perProcGpu_;
};

#endif // _WIN32
