/**
 * @file memory_macos.h
 * @brief Rootless macOS memory monitor matching Activity Monitor's formula
 *        (host_statistics64 + vm.swapusage + ri_phys_footprint top consumers).
 */

#pragma once

#ifdef __APPLE__

#include "memory_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class MacOSMemory : public Memory {
public:
    MacOSMemory();
    ~MacOSMemory() override = default;

    void           update()         override;
    MemorySnapshot snapshot() const override;

private:
    void scanTopProcesses(std::string& outName, uint64_t& outMem,
                          std::vector<MemorySnapshot::TopProcess>& topProcs) const;

    uint64_t totalMemBytes_ = 0;
    uint64_t pageSize_      = 4096;

    uint64_t prevFaults_  = 0;
    uint64_t prevPageins_ = 0;
    uint64_t prevPageouts_= 0;
    bool     hasPrevVm_   = false;
    std::chrono::steady_clock::time_point prevTime_;

    std::chrono::steady_clock::time_point lastProcessScan_;
    static constexpr int kProcessScanIntervalSec = 5;
    std::string cachedTopName_;
    uint64_t    cachedTopMem_ = 0;
    std::vector<MemorySnapshot::TopProcess> cachedTopProcs_;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    MemorySnapshot     current_;
};

#endif // __APPLE__
