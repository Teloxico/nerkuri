/**
 * @file memory_windows.h
 * @brief Accurate, zero-overhead Windows memory monitor.
 *
 * Uses GlobalMemoryStatusEx, GetPerformanceInfo, NtQuerySystemInformation
 * (SystemPagefileInformation for exact 0-100% swap, SystemPerformanceInformation
 * for page faults, and SystemProcessInformation for top-5 consumers without
 * OpenProcess privilege denials).
 */

#pragma once

#ifdef _WIN32

#include "memory_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class WindowsMemory : public Memory {
public:
    WindowsMemory();
    ~WindowsMemory() override = default;

    void           update()         override;
    MemorySnapshot snapshot() const override;

private:
    using PfnNtQuerySystemInformation = LONG (WINAPI*)(ULONG, PVOID, ULONG, PULONG);
    PfnNtQuerySystemInformation fnNtQuerySysInfo_ = nullptr;

    void queryExactPagefile(uint64_t pageSize, uint64_t& outTotal, uint64_t& outUsed) const;
    void scanTopProcesses(std::string& outName, uint64_t& outMem,
                          std::vector<MemorySnapshot::TopProcess>& topProcs) const;

    std::chrono::steady_clock::time_point lastProcessScan_;
    static constexpr int kProcessScanIntervalSec = 3;
    std::string cachedTopName_;
    uint64_t    cachedTopMem_ = 0;
    std::vector<MemorySnapshot::TopProcess> cachedTopProcs_;

    uint32_t prevPageFaults_ = 0;
    uint32_t prevPageReads_  = 0;
    uint32_t prevPageWrites_ = 0;
    bool     hasPrevPerf_    = false;
    std::chrono::steady_clock::time_point prevTime_;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    MemorySnapshot     current_;
};

#endif // _WIN32
