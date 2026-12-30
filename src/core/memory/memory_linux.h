/**
 * @file memory_linux.h
 * @brief Zero-overhead Linux memory monitor using persistent FDs + pread()
 *        on /proc/meminfo, /proc/vmstat, and /proc/pressure/memory (PSI).
 */

#pragma once

#ifdef __linux__

#include "memory_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class LinuxMemory : public Memory {
public:
    LinuxMemory();
    ~LinuxMemory() override;

    void           update()         override;
    MemorySnapshot snapshot() const override;

private:
    static std::string preadAll(int fd);
    void scanTopProcess(std::string& outName, uint64_t& outMem,
                        std::vector<MemorySnapshot::TopProcess>& topProcs) const;

    double pagesPerKiB_ = 0.25; // pgpgin/pgpgout are KiB, independent of page size
    int fdMeminfo_ = -1;
    int fdVmstat_  = -1;
    int fdPsiMem_  = -1;

    std::chrono::steady_clock::time_point lastProcessScan_;
    static constexpr int kProcessScanIntervalSec = 5;
    std::string cachedTopName_;
    uint64_t    cachedTopMem_ = 0;
    std::vector<MemorySnapshot::TopProcess> cachedTopProcs_;

    uint64_t prevPgFault_ = 0;
    uint64_t prevPgpgin_  = 0;
    uint64_t prevPgpgout_ = 0;
    std::chrono::steady_clock::time_point prevTime_;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    MemorySnapshot     current_;
};

#endif // __linux__
