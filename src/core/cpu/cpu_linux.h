/**
 * @file cpu_linux.h
 * @brief Zero-overhead Linux CPU monitor using persistent FDs + pread() on
 *        /proc/stat, /proc/loadavg, /proc/pressure/cpu (PSI), sysfs cpufreq,
 *        hwmon, and optional RAPL power.
 */

#pragma once

#ifdef __linux__

#include "cpu_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class LinuxCPU : public CPU {
public:
    LinuxCPU();
    ~LinuxCPU() override;

    void        update()         override;
    CpuSnapshot snapshot() const override;

private:
    struct CoreTick {
        uint64_t user    = 0;
        uint64_t nice    = 0;
        uint64_t system  = 0;
        uint64_t idle    = 0;
        uint64_t iowait  = 0;
        uint64_t irq     = 0;
        uint64_t softirq = 0;
        uint64_t steal   = 0;

        uint64_t total() const {
            return user + nice + system + idle + iowait + irq + softirq + steal;
        }
        uint64_t activeTime() const { return total() - idle - iowait; }
    };

    static std::string preadAll(int fd);
    static float       computeUsage(const CoreTick& prev, const CoreTick& cur);
    void               detectPhysicalCores();
    float              readTemperature() const;
    float              readRaplPowerWatts(double dtSec);
    float              readPsiCpuSome10() const;

    int fdStat_    = -1;
    int fdLoadavg_ = -1;
    int fdPsiCpu_  = -1;

    CoreTick              prevAgg_;
    std::vector<CoreTick> prevCores_;
    uint64_t              prevCtx_        = 0;
    uint64_t              prevIntr_       = 0;
    uint64_t              prevRaplEnergy_ = 0;
    bool                  hasRapl_        = false;
    std::chrono::steady_clock::time_point prevTime_;

    int physicalCores_ = 1;
    int logicalCores_  = 1;
    std::vector<float> maxCoreFreqMhz_;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    CpuSnapshot        current_;
};

#endif // __linux__
