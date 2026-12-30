/**
 * @file cpu_windows.h
 * @brief Zero-overhead Windows CPU monitor using NtQuerySystemInformation,
 *        CallNtPowerInformation, GetSystemCpuSetInformation, and English PDH.
 */

#pragma once

#ifdef _WIN32

#include "cpu_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <pdh.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class WindowsCPU : public CPU {
public:
    explicit WindowsCPU(CpuThermals thermals = CpuThermals::Include);
    ~WindowsCPU() override;

    void        update()         override;
    CpuSnapshot snapshot() const override;

private:
    struct CorePrev {
        int64_t  idle      = 0;
        int64_t  kernel    = 0;
        int64_t  user      = 0;
        int64_t  dpc       = 0;
        int64_t  interrupt = 0;
        uint32_t intrCount = 0;
    };

    void detectTopology();
    void initPdh(CpuThermals thermals);
    float queryAcpiTempPdh() const;
    void queryCoreFrequencies(std::vector<float>& curMhz, std::vector<float>& maxMhz) const;

    // Dynamically resolved NtQuerySystemInformation
    using PfnNtQuerySystemInformation = LONG (WINAPI*)(ULONG, PVOID, ULONG, PULONG);
    PfnNtQuerySystemInformation fnNtQuerySysInfo_ = nullptr;

    // PDH query strictly for turbo performance % and ACPI thermal zone (English, locale-safe)
    PDH_HQUERY   pdhQuery_    = nullptr;
    PDH_HCOUNTER perfPctCnt_  = nullptr;
    PDH_HCOUNTER freqCnt_     = nullptr;
    PDH_HCOUNTER thermalCnt_  = nullptr;
    bool         pdhReady_    = false;

    std::vector<CorePrev>    prevCores_;
    bool                     hasPrevCores_ = false;
    uint32_t                 prevCtx_      = 0;
    uint32_t                 prevSysCalls_ = 0;
    bool                     hasPrevPerf_  = false;
    std::chrono::steady_clock::time_point prevTime_;

    int physicalCores_ = 0;
    int logicalCores_  = 0;
    int perfCores_     = 0;
    int effCores_      = 0;
    std::vector<std::string> coreTypes_;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    CpuSnapshot        current_;
};

#endif // _WIN32
