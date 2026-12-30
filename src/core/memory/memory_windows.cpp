/**
 * @file memory_windows.cpp
 * @brief Accurate Windows memory monitoring using Win32 + NtQuerySystemInformation.
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "memory_windows.h"

#include <psapi.h>

#include <algorithm>
#include <numeric>
#include <vector>

namespace {

constexpr ULONG kSysPerfInfoClass     = 2;  // SystemPerformanceInformation
constexpr ULONG kSysProcInfoClass     = 5;  // SystemProcessInformation
constexpr ULONG kSysPagefileInfoClass = 18; // SystemPagefileInformation
constexpr LONG  kStatusInfoLengthMismatch = static_cast<LONG>(0xC0000004L);

struct RmUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
};

struct RmSystemPagefileInfo {
    ULONG           NextEntryOffset;
    ULONG           TotalSize;    // pages
    ULONG           TotalInUse;   // pages
    ULONG           PeakUsage;    // pages
    RmUnicodeString PageFileName;
};

struct RmSystemPerformanceInfoMem {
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
    BYTE          Reserved[256];
};

struct RmSystemProcessInfoMem {
    ULONG           NextEntryOffset;
    ULONG           NumberOfThreads;
    LARGE_INTEGER   WorkingSetPrivateSize;
    ULONG           HardFaultCount;
    ULONG           NumberOfThreadsHighWatermark;
    ULONGLONG       CycleTime;
    LARGE_INTEGER   CreateTime;
    LARGE_INTEGER   UserTime;
    LARGE_INTEGER   KernelTime;
    RmUnicodeString ImageName;
    LONG            BasePriority;
    HANDLE          UniqueProcessId;
    HANDLE          InheritedFromUniqueProcessId;
    ULONG           HandleCount;
    ULONG           SessionId;
    ULONG_PTR       UniqueProcessKey;
    SIZE_T          PeakVirtualSize;
    SIZE_T          VirtualSize;
    ULONG           PageFaultCount;
    SIZE_T          PeakWorkingSetSize;
    SIZE_T          WorkingSetSize;
    SIZE_T          QuotaPeakPagedPoolUsage;
    SIZE_T          QuotaPagedPoolUsage;
    SIZE_T          QuotaPeakNonPagedPoolUsage;
    SIZE_T          QuotaNonPagedPoolUsage;
    SIZE_T          PagefileUsage;
    SIZE_T          PeakPagefileUsage;
    SIZE_T          PrivatePageCount;
};

} // namespace

WindowsMemory::WindowsMemory()
    : lastProcessScan_(std::chrono::steady_clock::now() - std::chrono::seconds(kProcessScanIntervalSec + 1))
    , prevTime_(std::chrono::steady_clock::now())
{
    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (hNtdll) {
        fnNtQuerySysInfo_ = reinterpret_cast<PfnNtQuerySystemInformation>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtQuerySystemInformation")));
    }
    usageHistory_.reserve(kMaxHistory);
}

void WindowsMemory::queryExactPagefile(uint64_t pageSize, uint64_t& outTotal, uint64_t& outUsed) const {
    outTotal = 0;
    outUsed  = 0;
    if (!fnNtQuerySysInfo_ || pageSize == 0) return;

    ULONG bufSize = 4096;
    std::vector<BYTE> buf;
    LONG status = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        buf.resize(bufSize);
        ULONG retLen = 0;
        status = fnNtQuerySysInfo_(kSysPagefileInfoClass, buf.data(), bufSize, &retLen);
        if (status == kStatusInfoLengthMismatch) {
            bufSize = (retLen > bufSize) ? (retLen + 1024) : (bufSize * 2);
            continue;
        }
        break;
    }

    if (status < 0 || buf.size() < sizeof(RmSystemPagefileInfo)) return;

    size_t offset = 0;
    while (offset + sizeof(RmSystemPagefileInfo) <= buf.size()) {
        auto* pf = reinterpret_cast<const RmSystemPagefileInfo*>(buf.data() + offset);
        outTotal += static_cast<uint64_t>(pf->TotalSize)  * pageSize;
        outUsed  += static_cast<uint64_t>(pf->TotalInUse) * pageSize;
        if (pf->NextEntryOffset == 0) break;
        offset += pf->NextEntryOffset;
    }
}

void WindowsMemory::scanTopProcesses(std::string& outName, uint64_t& outMem,
                                     std::vector<MemorySnapshot::TopProcess>& topProcs) const
{
    if (!fnNtQuerySysInfo_) return;

    ULONG bufSize = 256 * 1024;
    std::vector<BYTE> buf;
    LONG status = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        buf.resize(bufSize);
        ULONG retLen = 0;
        status = fnNtQuerySysInfo_(kSysProcInfoClass, buf.data(), bufSize, &retLen);
        if (status == kStatusInfoLengthMismatch) {
            bufSize = (retLen > bufSize) ? (retLen + 65536) : (bufSize * 2);
            continue;
        }
        break;
    }
    if (status < 0) return;

    std::vector<MemorySnapshot::TopProcess> entries;
    entries.reserve(256);

    size_t offset = 0;
    while (offset + sizeof(RmSystemProcessInfoMem) <= buf.size()) {
        auto* spi = reinterpret_cast<const RmSystemProcessInfoMem*>(buf.data() + offset);
        uintptr_t pid = reinterpret_cast<uintptr_t>(spi->UniqueProcessId);
        if (pid != 0 && spi->WorkingSetSize > 0) {
            MemorySnapshot::TopProcess tp;
            tp.pid         = static_cast<int>(pid);
            tp.memoryBytes = static_cast<uint64_t>(spi->WorkingSetSize);
            if (spi->ImageName.Buffer && spi->ImageName.Length > 0) {
                char utf8[260]{};
                int n = WideCharToMultiByte(
                    CP_UTF8, 0, spi->ImageName.Buffer,
                    static_cast<int>(spi->ImageName.Length / sizeof(WCHAR)),
                    utf8, sizeof(utf8) - 1, nullptr, nullptr);
                tp.name = (n > 0) ? std::string(utf8, static_cast<size_t>(n)) : "Unknown";
            } else {
                tp.name = "System";
            }
            entries.push_back(std::move(tp));
        }

        if (spi->NextEntryOffset == 0) break;
        offset += spi->NextEntryOffset;
    }

    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.memoryBytes > b.memoryBytes; });

    if (!entries.empty()) {
        outName = entries[0].name;
        outMem  = entries[0].memoryBytes;
    } else {
        outName = "Unknown";
        outMem  = 0;
    }

    topProcs.clear();
    size_t limit = std::min(entries.size(), static_cast<size_t>(5));
    topProcs.assign(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(limit));
}

void WindowsMemory::update() {
    MemorySnapshot snap;
    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    // 1. Physical RAM
    MEMORYSTATUSEX msx{};
    msx.dwLength = sizeof(msx);
    if (GlobalMemoryStatusEx(&msx)) {
        snap.totalBytes     = msx.ullTotalPhys;
        snap.availableBytes = msx.ullAvailPhys;
        snap.usedBytes      = (msx.ullTotalPhys >= msx.ullAvailPhys)
                              ? (msx.ullTotalPhys - msx.ullAvailPhys) : 0;
        snap.usagePercent   = (snap.totalBytes > 0)
            ? std::clamp(static_cast<float>(snap.usedBytes) * 100.0f / static_cast<float>(snap.totalBytes),
                         0.0f, 100.0f)
            : static_cast<float>(msx.dwMemoryLoad);
    }

    // 2. Kernel commit charge, pools, system cache, and page size
    uint64_t pageSize = 4096;
    PERFORMANCE_INFORMATION pi{};
    pi.cb = sizeof(pi);
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        pageSize               = static_cast<uint64_t>(pi.PageSize);
        snap.committedBytes    = static_cast<uint64_t>(pi.CommitTotal)    * pageSize;
        snap.commitLimitBytes  = static_cast<uint64_t>(pi.CommitLimit)    * pageSize;
        snap.pagedPoolBytes    = static_cast<uint64_t>(pi.KernelPaged)    * pageSize;
        snap.nonPagedPoolBytes = static_cast<uint64_t>(pi.KernelNonpaged) * pageSize;
        snap.cachedBytes       = static_cast<uint64_t>(pi.SystemCache)    * pageSize;
        snap.freeBytes         = static_cast<uint64_t>(pi.PhysicalAvailable) * pageSize;
    }

    // 3. Exact Pagefile / Swap usage via NtQuerySystemInformation(SystemPagefileInformation)
    uint64_t pfTotal = 0, pfUsed = 0;
    queryExactPagefile(pageSize, pfTotal, pfUsed);
    if (pfTotal > 0) {
        snap.swapTotal   = pfTotal;
        snap.swapUsed    = std::min(pfUsed, pfTotal);
        snap.swapFree    = snap.swapTotal - snap.swapUsed;
        snap.swapPercent = std::clamp(
            static_cast<float>(snap.swapUsed) * 100.0f / static_cast<float>(snap.swapTotal),
            0.0f, 100.0f);
    } else if (msx.ullTotalPageFile > msx.ullTotalPhys) {
        // Safe clamped fallback if pagefile query unavailable
        snap.swapTotal = msx.ullTotalPageFile - msx.ullTotalPhys;
        uint64_t commitUsed = (msx.ullTotalPageFile >= msx.ullAvailPageFile)
                              ? (msx.ullTotalPageFile - msx.ullAvailPageFile) : 0;
        uint64_t excess = (commitUsed > snap.usedBytes) ? (commitUsed - snap.usedBytes) : 0;
        snap.swapUsed    = std::min(excess, snap.swapTotal);
        snap.swapFree    = snap.swapTotal - snap.swapUsed;
        snap.swapPercent = (snap.swapTotal > 0)
            ? std::clamp(static_cast<float>(snap.swapUsed) * 100.0f / static_cast<float>(snap.swapTotal),
                         0.0f, 100.0f)
            : 0.0f;
    }

    // 4. Page faults & paging rates via SystemPerformanceInformation (zero PDH!)
    if (fnNtQuerySysInfo_) {
        RmSystemPerformanceInfoMem perf{};
        ULONG retLen = 0;
        if (fnNtQuerySysInfo_(kSysPerfInfoClass, &perf, sizeof(perf), &retLen) >= 0) {
            if (hasPrevPerf_) {
                uint32_t dFaults = perf.PageFaultCount       - prevPageFaults_;
                uint32_t dReads  = perf.PageReadCount        - prevPageReads_;
                uint32_t dWrites = perf.DirtyPagesWriteCount - prevPageWrites_;
                snap.pageFaultsPerSec = static_cast<float>(static_cast<double>(dFaults) / dtSec);
                snap.pageInsPerSec    = static_cast<float>(static_cast<double>(dReads)  / dtSec);
                snap.pageOutsPerSec   = static_cast<float>(static_cast<double>(dWrites) / dtSec);
            }
            prevPageFaults_ = perf.PageFaultCount;
            prevPageReads_  = perf.PageReadCount;
            prevPageWrites_ = perf.DirtyPagesWriteCount;
            hasPrevPerf_    = true;
        }
    }

    // 5. Memory pressure classification
    if (snap.usagePercent >= 90.0f || snap.swapPercent >= 85.0f)
        snap.pressure = "Critical";
    else if (snap.usagePercent >= 75.0f || snap.swapPercent >= 60.0f)
        snap.pressure = "Warning";
    else
        snap.pressure = "Normal";

    prevTime_ = now;

    // 6. Top 5 consumers (throttled to every 3s, 1 single kernel call)
    if (scanProcesses_ && std::chrono::duration_cast<std::chrono::seconds>(now - lastProcessScan_).count()
        >= kProcessScanIntervalSec) {
        scanTopProcesses(cachedTopName_, cachedTopMem_, cachedTopProcs_);
        lastProcessScan_ = now;
    }
    snap.topProcessName   = cachedTopName_;
    snap.topProcessMemory = cachedTopMem_;
    snap.topProcesses     = cachedTopProcs_;

    // 7. Rolling average
    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.usagePercent);
        if (usageHistory_.size() > kMaxHistory)
            usageHistory_.erase(usageHistory_.begin());

        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
        }
        current_ = std::move(snap);
    }
}

MemorySnapshot WindowsMemory::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // _WIN32
