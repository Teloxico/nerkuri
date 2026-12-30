/**
 * @file cpu_macos.h
 * @brief Rootless macOS CPU monitor (Apple Silicon + Intel) via Mach host_processor_info & sysctl.
 */

#pragma once

#ifdef __APPLE__

#include "cpu_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

class MacOSCPU : public CPU {
public:
    MacOSCPU();
    ~MacOSCPU() override = default;

    void        update()         override;
    CpuSnapshot snapshot() const override;

private:
    struct CoreTick {
        uint64_t user   = 0;
        uint64_t system = 0;
        uint64_t idle   = 0;
        uint64_t nice   = 0;
    };

    bool readCoreTicks(std::vector<CoreTick>& out) const;

    std::vector<CoreTick> prevCores_;
    bool                  hasPrev_ = false;
    int                   physicalCores_ = 1;
    int                   logicalCores_  = 1;
    int                   perfCores_     = 0;
    int                   effCores_      = 0;
    float                 baseFreqMhz_   = 0.0f;
    float                 maxFreqMhz_    = 0.0f;

    static constexpr size_t kMaxHistory = 300;
    std::vector<float> usageHistory_;

    mutable std::mutex mutex_;
    CpuSnapshot        current_;
};

#endif // __APPLE__
