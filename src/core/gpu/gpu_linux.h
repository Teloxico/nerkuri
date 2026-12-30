/**
 * @file gpu_linux.h
 * @brief Hardened Linux GPU monitor (NVML, amdgpu sysfs, Intel i915/xe sysfs).
 */

#pragma once

#ifdef __linux__

#include "gpu_common.h"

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

struct nvmlProcessInfo_v2_t {
    unsigned int       pid;
    unsigned long long usedGpuMemory;
    unsigned int       gpuInstanceId;
    unsigned int       computeInstanceId;
};

static constexpr nvmlReturn_t             NVML_SUCCESS         = 0;
static constexpr nvmlTemperatureSensors_t NVML_TEMPERATURE_GPU = 0;
static constexpr nvmlClockType_t          NVML_CLOCK_GRAPHICS  = 0;
static constexpr nvmlClockType_t          NVML_CLOCK_MEM       = 2;

using pfn_nvmlInit_v2                     = nvmlReturn_t (*)();
using pfn_nvmlShutdown                    = nvmlReturn_t (*)();
using pfn_nvmlDeviceGetCount_v2           = nvmlReturn_t (*)(unsigned int*);
using pfn_nvmlDeviceGetHandleByIndex_v2   = nvmlReturn_t (*)(unsigned int, nvmlDevice_t*);
using pfn_nvmlDeviceGetName               = nvmlReturn_t (*)(nvmlDevice_t, char*, unsigned int);
using pfn_nvmlDeviceGetTemperature        = nvmlReturn_t (*)(nvmlDevice_t, nvmlTemperatureSensors_t, unsigned int*);
using pfn_nvmlDeviceGetUtilizationRates   = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);
using pfn_nvmlDeviceGetMemoryInfo         = nvmlReturn_t (*)(nvmlDevice_t, nvmlMemory_t*);
using pfn_nvmlDeviceGetPowerUsage         = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetEnforcedPowerLimit = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetFanSpeed           = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*);
using pfn_nvmlDeviceGetClockInfo          = nvmlReturn_t (*)(nvmlDevice_t, nvmlClockType_t, unsigned int*);
using pfn_nvmlDeviceGetEncoderUtilization = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*, unsigned int*);
using pfn_nvmlDeviceGetDecoderUtilization = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*, unsigned int*);
using pfn_nvmlDeviceGetPciInfo_v3         = nvmlReturn_t (*)(nvmlDevice_t, nvmlPciInfo_t*);
using pfn_nvmlSystemGetDriverVersion      = nvmlReturn_t (*)(char*, unsigned int);
using pfn_nvmlDeviceGetRunningProcesses_v2 = nvmlReturn_t (*)(nvmlDevice_t, unsigned int*, nvmlProcessInfo_v2_t*);

class LinuxGPU : public GPU {
public:
    LinuxGPU();
    ~LinuxGPU() override;

    void        update()         override;
    GpuSnapshot snapshot() const override;
    std::unordered_map<int, ProcessGpuUsage> perProcessGpu() const override;

private:
    void loadNvml();
    void unloadNvml();
    void queryNvml(std::vector<GpuInfo>& out, std::unordered_map<int, ProcessGpuUsage>& outPerProc);
    void queryAmdgpu(std::vector<GpuInfo>& out);
    void queryIntel(std::vector<GpuInfo>& out, double dtSec);

    static int64_t     readSysfsInt(const std::string& path);
    static std::string readSysfsString(const std::string& path);
    static std::string findHwmonDir(const std::string& devicePath);
    static float       parseActiveDpmFreq(const std::string& path);

    void*        nvmlLib_         = nullptr;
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
    pfn_nvmlDeviceGetPciInfo_v3          fnGetPciInfo_      = nullptr;
    pfn_nvmlSystemGetDriverVersion       fnGetDriver_       = nullptr;
    pfn_nvmlDeviceGetRunningProcesses_v2 fnGetGfxProcs_     = nullptr;
    pfn_nvmlDeviceGetRunningProcesses_v2 fnGetComputeProcs_ = nullptr;

    // Delta tracking for Intel energy1_input (µJ -> real Watts!)
    std::unordered_map<std::string, int64_t> prevIntelEnergyUj_;
    std::chrono::steady_clock::time_point    prevTime_;

    mutable std::mutex                       mutex_;
    GpuSnapshot                              current_;
    std::unordered_map<int, ProcessGpuUsage> perProcGpu_;
};

#endif // __linux__
