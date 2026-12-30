/**
 * @file cpu_windows.cpp
 * @brief Zero-overhead Windows CPU monitoring via NtQuerySystemInformation
 *        (SystemProcessorPerformanceInformation + SystemPerformanceInformation),
 *        CallNtPowerInformation, GetPerformanceInfo, and locale-safe PDH.
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "cpu_windows.h"
#include "windows_ticks.h"

#include <psapi.h>
#include <powrprof.h>

#include <algorithm>
#include <cstring>
#include <numeric>
#include <set>

// NT information classes & minimal ABI-stable structs (MinGW & MSVC compatible)
namespace {

constexpr ULONG kSysPerfInfoClass          = 2; // SystemPerformanceInformation
constexpr ULONG kSysProcPerfInfoClass      = 8; // SystemProcessorPerformanceInformation

using RmSystemProcessorPerformanceInfo = rm::CpuTicks;

// Prefix of SYSTEM_PERFORMANCE_INFORMATION (exact layout on Win7/10/11 x86 & x64)
struct RmSystemPerformanceInfo {
    LARGE_INTEGER IdleProcessTime;
    LARGE_INTEGER IoReadTransferCount;
    LARGE_INTEGER IoWriteTransferCount;
    LARGE_INTEGER IoOtherTransferCount;
    ULONG         IoReadOperationCount;
    ULONG         IoWriteOperationCount;
    ULONG         IoOtherOperationCount;
    ULONG         AvailablePages;
    ULONG         CommittedPages;
    ULONG         CommitLimit;
    ULONG         PeakCommitment;
    ULONG         PageFaultCount;
    ULONG         CopyOnWriteCount;
    ULONG         TransitionCount;
    ULONG         CacheTransitionCount;
    ULONG         DemandZeroCount;
    ULONG         PageReadCount;
    ULONG         PageReadIoCount;
    ULONG         CacheReadCount;
    ULONG         CacheIoCount;
    ULONG         DirtyPagesWriteCount;
    ULONG         DirtyWriteIoCount;
    ULONG         MappedPagesWriteCount;
    ULONG         MappedWriteIoCount;
    ULONG         PagedPoolPages;
    ULONG         NonPagedPoolPages;
    ULONG         PagedPoolAllocs;
    ULONG         PagedPoolFrees;
    ULONG         NonPagedPoolAllocs;
    ULONG         NonPagedPoolFrees;
    ULONG         FreeSystemPtes;
    ULONG         ResidentSystemCodePage;
    ULONG         TotalSystemDriverPages;
    ULONG         TotalSystemCodePages;
    ULONG         NonPagedPoolLookasideHits;
    ULONG         PagedPoolLookasideHits;
    ULONG         AvailablePagedPoolPages;
    ULONG         ResidentSystemCachePage;
    ULONG         ResidentPagedPoolPage;
    ULONG         ResidentSystemDriverPage;
    ULONG         CcFastReadNoWait;
    ULONG         CcFastReadWait;
    ULONG         CcFastReadResourceMiss;
    ULONG         CcFastReadNotPossible;
    ULONG         CcFastMdlReadNoWait;
    ULONG         CcFastMdlReadWait;
    ULONG         CcFastMdlReadResourceMiss;
    ULONG         CcFastMdlReadNotPossible;
    ULONG         CcMapDataNoWait;
    ULONG         CcMapDataWait;
    ULONG         CcMapDataNoWaitMiss;
    ULONG         CcMapDataWaitMiss;
    ULONG         CcPinMappedDataCount;
    ULONG         CcPinReadNoWait;
    ULONG         CcPinReadWait;
    ULONG         CcPinReadNoWaitMiss;
    ULONG         CcPinReadWaitMiss;
    ULONG         CcCopyReadNoWait;
    ULONG         CcCopyReadWait;
    ULONG         CcCopyReadNoWaitMiss;
    ULONG         CcCopyReadWaitMiss;
    ULONG         CcMdlReadNoWait;
    ULONG         CcMdlReadWait;
    ULONG         CcMdlReadNoWaitMiss;
    ULONG         CcMdlReadWaitMiss;
    ULONG         CcReadAheadIos;
    ULONG         CcLazyWriteIos;
    ULONG         CcLazyWritePages;
    ULONG         CcDataFlushes;
    ULONG         CcDataPages;
    ULONG         ContextSwitches;
    ULONG         FirstLevelTbFills;
    ULONG         SecondLevelTbFills;
    ULONG         SystemCalls;
    BYTE          Reserved[128];
};

struct RmProcessorPowerInfo {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
};

} // namespace

WindowsCPU::WindowsCPU(CpuThermals thermals)
    : prevTime_(std::chrono::steady_clock::now())
{
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (hNtdll) {
        fnNtQuerySysInfo_ = reinterpret_cast<PfnNtQuerySystemInformation>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtQuerySystemInformation")));
    }

    detectTopology();
    initPdh(thermals);

    prevCores_.resize(static_cast<size_t>(logicalCores_));
    usageHistory_.reserve(kMaxHistory);

    // Prime NtQuerySystemInformation baselines so the very first update() has real deltas
    if (fnNtQuerySysInfo_) {
        std::vector<RmSystemProcessorPerformanceInfo> buf(static_cast<size_t>(logicalCores_));
        ULONG retLen = 0;
        if (GetActiveProcessorGroupCount() > 1 ? rm::readProcessorGroups(buf) :
            (fnNtQuerySysInfo_(kSysProcPerfInfoClass, buf.data(),
                               static_cast<ULONG>(buf.size() * sizeof(buf[0])), &retLen) >= 0 &&
             retLen == buf.size() * sizeof(buf[0]))) {
            size_t count = buf.size();
            for (size_t i = 0; i < count; ++i) {
                prevCores_[i].idle      = buf[i].IdleTime.QuadPart;
                prevCores_[i].kernel    = buf[i].KernelTime.QuadPart;
                prevCores_[i].user      = buf[i].UserTime.QuadPart;
                prevCores_[i].dpc       = buf[i].DpcTime.QuadPart;
                prevCores_[i].interrupt = buf[i].InterruptTime.QuadPart;
                prevCores_[i].intrCount = buf[i].InterruptCount;
            }
            hasPrevCores_ = true;
        }

        RmSystemPerformanceInfo perf{};
        ULONG perfRet = 0;
        if (fnNtQuerySysInfo_(kSysPerfInfoClass, &perf, sizeof(perf), &perfRet) >= 0) {
            prevCtx_      = perf.ContextSwitches;
            prevSysCalls_ = perf.SystemCalls;
            hasPrevPerf_  = true;
        }
    }
}

WindowsCPU::~WindowsCPU() {
    if (pdhQuery_) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
    }
}

void WindowsCPU::detectTopology() {
    logicalCores_ = std::max(1, static_cast<int>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
    coreTypes_.assign(static_cast<size_t>(logicalCores_), "");

    // Physical cores via GetLogicalProcessorInformationEx (supports >64 cores & EfficiencyClass!)
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len > 0) {
        std::vector<BYTE> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            int phys = 0;
            std::set<BYTE> effClasses;
            struct CoreSpan { BYTE effClass; KAFFINITY mask; WORD group; };
            std::vector<CoreSpan> spans;

            BYTE* ptr = buf.data();
            BYTE* end = buf.data() + len;
            while (ptr < end) {
                auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(ptr);
                if (info->Size == 0) break;
                if (info->Relationship == RelationProcessorCore) {
                    ++phys;
                    BYTE ec = info->Processor.EfficiencyClass;
                    effClasses.insert(ec);
                    KAFFINITY mask = (info->Processor.GroupCount > 0)
                                     ? info->Processor.GroupMask[0].Mask : 0;
                    if (mask) spans.push_back({ec, mask, info->Processor.GroupMask[0].Group});
                }
                ptr += info->Size;
            }
            physicalCores_ = (phys > 0) ? phys : logicalCores_;

            // Hybrid architecture detection (e.g. Intel 12th/13th/14th/Core Ultra P-Core vs E-Core)
            if (effClasses.size() >= 2) {
                BYTE maxEff = *effClasses.rbegin();
                for (const auto& sp : spans) {
                    bool isPerf = (sp.effClass == maxEff);
                    if (isPerf) ++perfCores_;
                    else        ++effCores_;

                    size_t base = 0;
                    for (WORD g=0; g<sp.group; ++g) base += GetActiveProcessorCount(g);
                    for (size_t bit=0; bit<sizeof(KAFFINITY)*8 && bit+base<coreTypes_.size(); ++bit) {
                        if (sp.mask & (static_cast<KAFFINITY>(1) << bit)) {
                            coreTypes_[base+bit] = isPerf ? "P-Core" : "E-Core";
                        }
                    }
                }
            }
        }
    }
    if (physicalCores_ <= 0) {
        physicalCores_ = (logicalCores_ > 1) ? logicalCores_ / 2 : 1;
    }
}

void WindowsCPU::initPdh(CpuThermals thermals) {
    if (PdhOpenQueryA(nullptr, 0, &pdhQuery_) != ERROR_SUCCESS) {
        pdhQuery_ = nullptr;
        return;
    }

    // Locale-independent English counters (works on all Windows display languages!)
    PdhAddEnglishCounterA(pdhQuery_,
                          "\\Processor Information(_Total)\\% Processor Performance",
                          0, &perfPctCnt_);
    PdhAddEnglishCounterA(pdhQuery_,
                          "\\Processor Information(_Total)\\Processor Frequency",
                          0, &freqCnt_);

    // PDH collects every counter attached to a query, even when the
    // caller only requests formatted values for CPU frequency.
    if (thermals == CpuThermals::Include) {
        DWORD cLen = 0, iLen = 0;
        PdhEnumObjectItemsA(nullptr, nullptr, "Thermal Zone Information",
                            nullptr, &cLen, nullptr, &iLen, PERF_DETAIL_WIZARD, 0);
        if (iLen > 0) {
            std::vector<char> cBuf(cLen), iBuf(iLen);
            if (PdhEnumObjectItemsA(nullptr, nullptr, "Thermal Zone Information",
                                    cBuf.data(), &cLen, iBuf.data(), &iLen,
                                    PERF_DETAIL_WIZARD, 0) == ERROR_SUCCESS && iBuf[0] != '\0') {
                std::string inst(iBuf.data());
                std::string path = "\\Thermal Zone Information(" + inst + ")\\Temperature";
                PdhAddEnglishCounterA(pdhQuery_, path.c_str(), 0, &thermalCnt_);
            }
        }
    }

    PdhCollectQueryData(pdhQuery_);
    pdhReady_ = true;
}

float WindowsCPU::queryAcpiTempPdh() const {
    if (!thermalCnt_) return -1.0f;
    PDH_FMT_COUNTERVALUE val{};
    if (PdhGetFormattedCounterValue(thermalCnt_, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS) {
        double k = val.doubleValue;
        if (k > 200.0 && k < 450.0) {
            return static_cast<float>(k - 273.15);
        }
    }
    return -1.0f;
}

void WindowsCPU::queryCoreFrequencies(std::vector<float>& curMhz, std::vector<float>& maxMhz) const {
    curMhz.assign(static_cast<size_t>(logicalCores_), 0.0f);
    maxMhz.assign(static_cast<size_t>(logicalCores_), 0.0f);

    using PfnCallNtPowerInfo = LONG (WINAPI*)(POWER_INFORMATION_LEVEL, PVOID, ULONG, PVOID, ULONG);
    static PfnCallNtPowerInfo fnPower = []() -> PfnCallNtPowerInfo {
        HMODULE h = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return h ? reinterpret_cast<PfnCallNtPowerInfo>(
                       reinterpret_cast<void*>(GetProcAddress(h, "CallNtPowerInformation")))
                 : nullptr;
    }();
    if (!fnPower) return;

    std::vector<RmProcessorPowerInfo> ppi(static_cast<size_t>(logicalCores_));
    if (fnPower(ProcessorInformation, nullptr, 0,
                ppi.data(), static_cast<ULONG>(ppi.size() * sizeof(RmProcessorPowerInfo))) == 0) {
        for (size_t i = 0; i < ppi.size(); ++i) {
            curMhz[i] = static_cast<float>(ppi[i].CurrentMhz);
            maxMhz[i] = static_cast<float>(ppi[i].MaxMhz);
        }
    }
}

void WindowsCPU::update() {
    CpuSnapshot snap;
    snap.physicalCores = physicalCores_;
    snap.logicalCores  = logicalCores_;
    snap.perfCores     = perfCores_;
    snap.effCores      = effCores_;
    snap.iowaitPercent = -1.0f;
    snap.stealPercent  = -1.0f;
    snap.loadAvg1      = -1.0f;
    snap.loadAvg5      = -1.0f;
    snap.loadAvg15     = -1.0f;

    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    // 1. Per-core & aggregate CPU ticks via single syscall (NtQuerySystemInformation)
    snap.cores.resize(static_cast<size_t>(logicalCores_));
    for (int i = 0; i < logicalCores_; ++i) {
        snap.cores[static_cast<size_t>(i)].id       = i;
        snap.cores[static_cast<size_t>(i)].coreType = coreTypes_[static_cast<size_t>(i)];
    }

    if (fnNtQuerySysInfo_) {
        std::vector<RmSystemProcessorPerformanceInfo> buf(static_cast<size_t>(logicalCores_));
        ULONG retLen = 0;
        if (GetActiveProcessorGroupCount() > 1 ? rm::readProcessorGroups(buf) :
            (fnNtQuerySysInfo_(kSysProcPerfInfoClass, buf.data(),
                               static_cast<ULONG>(buf.size() * sizeof(buf[0])), &retLen) >= 0 &&
             retLen == buf.size() * sizeof(buf[0]))) {
            size_t count = buf.size();

            int64_t sumIdle = 0, sumKernel = 0, sumUser = 0, sumDpc = 0, sumIntr = 0;
            uint64_t sumIntrCount = 0;

            for (size_t i = 0; i < count; ++i) {
                int64_t cIdle   = buf[i].IdleTime.QuadPart;
                int64_t cKernel = buf[i].KernelTime.QuadPart;
                int64_t cUser   = buf[i].UserTime.QuadPart;
                int64_t cDpc    = buf[i].DpcTime.QuadPart;
                int64_t cIntr   = buf[i].InterruptTime.QuadPart;
                uint32_t cICnt  = buf[i].InterruptCount;

                if (hasPrevCores_) {
                    int64_t dIdle   = std::max<int64_t>(0, cIdle   - prevCores_[i].idle);
                    int64_t dKernel = std::max<int64_t>(0, cKernel - prevCores_[i].kernel);
                    int64_t dUser   = std::max<int64_t>(0, cUser   - prevCores_[i].user);
                    int64_t dDpc    = std::max<int64_t>(0, cDpc    - prevCores_[i].dpc);
                    int64_t dIntr   = std::max<int64_t>(0, cIntr   - prevCores_[i].interrupt);
                    uint32_t dICnt  = cICnt - prevCores_[i].intrCount; // unsigned wrap-safe

                    int64_t dTotal = dKernel + dUser;
                    if (dTotal > 0) {
                        int64_t dActive = std::max<int64_t>(0, dTotal - dIdle);
                        snap.cores[i].usage = std::clamp(
                            static_cast<float>(dActive) * 100.0f / static_cast<float>(dTotal),
                            0.0f, 100.0f);
                    }

                    sumIdle      += dIdle;
                    sumKernel    += dKernel;
                    sumUser      += dUser;
                    sumDpc       += dDpc;
                    sumIntr      += dIntr;
                    sumIntrCount += dICnt;
                }

                prevCores_[i] = {cIdle, cKernel, cUser, cDpc, cIntr, cICnt};
            }

            if (hasPrevCores_) {
                int64_t totalAll = sumKernel + sumUser;
                if (totalAll > 0) {
                    auto pct = [&](int64_t v) {
                        return std::clamp(static_cast<float>(v) * 100.0f / static_cast<float>(totalAll),
                                          0.0f, 100.0f);
                    };
                    snap.totalUsage    = pct(std::max<int64_t>(0, totalAll - sumIdle));
                    snap.systemPercent = pct(std::max<int64_t>(0, sumKernel - sumIdle));
                    snap.userPercent   = pct(sumUser);
                    snap.idlePercent   = pct(sumIdle);
                    snap.dpcPercent    = pct(sumDpc);
                    snap.irqPercent    = pct(sumIntr);
                }
                snap.interruptsPerSec = static_cast<float>(static_cast<double>(sumIntrCount) / dtSec);
            }
            hasPrevCores_ = true;
        }

        // 2. Context switches & System calls via SystemPerformanceInformation (1 syscall)
        RmSystemPerformanceInfo perf{};
        ULONG perfRet = 0;
        if (fnNtQuerySysInfo_(kSysPerfInfoClass, &perf, sizeof(perf), &perfRet) >= 0) {
            if (hasPrevPerf_) {
                uint32_t dCtx = perf.ContextSwitches - prevCtx_;
                uint32_t dSys = perf.SystemCalls     - prevSysCalls_;
                snap.contextSwitchesPerSec = static_cast<float>(static_cast<double>(dCtx) / dtSec);
                snap.systemCallsPerSec     = static_cast<float>(static_cast<double>(dSys) / dtSec);
            }
            prevCtx_      = perf.ContextSwitches;
            prevSysCalls_ = perf.SystemCalls;
            hasPrevPerf_  = true;
        }
    }

    // 3. Per-core frequencies via CallNtPowerInformation + turbo scaling via PDH
    std::vector<float> curMhz, maxMhz;
    queryCoreFrequencies(curMhz, maxMhz);

    float baseMhz = 0.0f;
    float perfPct = 0.0f;
    if (pdhReady_ && pdhQuery_ && PdhCollectQueryData(pdhQuery_) == ERROR_SUCCESS) {
        PDH_FMT_COUNTERVALUE val{};
        if (freqCnt_ && PdhGetFormattedCounterValue(freqCnt_, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS) {
            baseMhz = static_cast<float>(val.doubleValue);
        }
        if (perfPctCnt_ && PdhGetFormattedCounterValue(perfPctCnt_, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS) {
            perfPct = static_cast<float>(val.doubleValue);
        }
        if (thermalCnt_) snap.temperature = queryAcpiTempPdh();
    }

    float sumFreq = 0.0f;
    float maxFreq = 0.0f;
    int freqCount = 0;
    for (int i = 0; i < logicalCores_; ++i) {
        size_t idx = static_cast<size_t>(i);
        float m = maxMhz[idx];
        float c = curMhz[idx];
        if (m > maxFreq) maxFreq = m;
        if (c > 0.0f) {
            snap.cores[idx].frequency    = c;
            snap.cores[idx].maxFrequency = m;
            sumFreq += c;
            ++freqCount;
        }
    }

    snap.baseFrequency = (baseMhz > 0.0f) ? baseMhz : maxFreq;
    snap.maxFrequency  = (maxFreq > 0.0f) ? maxFreq : snap.baseFrequency;
    if (baseMhz > 0.0f && perfPct > 1.0f) {
        // Real effective turbo frequency (matches Windows Task Manager!)
        snap.frequency = baseMhz * (perfPct / 100.0f);
        if (snap.frequency > snap.maxFrequency) snap.maxFrequency = snap.frequency;
        // Scale per-core frequencies if power API only reported nominal base
        for (auto& core : snap.cores) {
            if (core.frequency <= 0.0f) core.frequency = snap.frequency;
        }
    } else if (freqCount > 0) {
        snap.frequency = sumFreq / static_cast<float>(freqCount);
    } else {
        snap.frequency = snap.baseFrequency;
    }

    // 4. Total system thread count in O(1) via GetPerformanceInfo (no 6000-thread snapshot!)
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof(pi);
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        snap.totalThreads = static_cast<int>(pi.ThreadCount);
    }

    prevTime_ = now;

    // 5. Rolling average & peak
    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.totalUsage);
        if (usageHistory_.size() > kMaxHistory)
            usageHistory_.erase(usageHistory_.begin());

        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
            snap.highestUsage = *std::max_element(usageHistory_.begin(), usageHistory_.end());
        }
        current_ = std::move(snap);
    }
}

CpuSnapshot WindowsCPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // _WIN32
