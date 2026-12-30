/**
 * @file gpu_macos.h
 * @brief Rootless macOS GPU monitor via IOKit IOAccelerator PerformanceStatistics
 *        (works on Apple Silicon M1-M4+ unified memory and Intel/AMD discrete GPUs).
 */

#pragma once

#ifdef __APPLE__

#include "gpu_common.h"
#include <mutex>

class MacOSGPU : public GPU {
public:
    MacOSGPU() = default;
    ~MacOSGPU() override = default;

    void        update()         override;
    GpuSnapshot snapshot() const override;

private:
    mutable std::mutex mutex_;
    GpuSnapshot        current_;
};

#endif // __APPLE__
