#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rm {

struct AcceleratorReading {
    std::string name, source, status;
    // A real idle interval can report 0%. A missing measurement stays -1.
    double utilization = -1, powerWatts = -1, temperature = -1, clockMHz = -1;
};

// Construct only after opt-in. Keep one sampler on the collecting thread.
// Discovery runs once. Recreate after device or permission changes.
class AcceleratorSampler {
public:
    AcceleratorSampler();
    ~AcceleratorSampler();
    std::vector<AcceleratorReading> sample();
#ifdef __linux__
    // Allows tests to supply an isolated sysfs tree.
    explicit AcceleratorSampler(const std::string& pciDrivers);
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace accelerator_detail {
// Per-engine cumulative counters have independent epochs and may reset.
class BusyCounter {
public:
    double update(std::uint64_t busyUs, std::uint64_t elapsedClockUs);
private:
    std::uint64_t busy_ = 0, clock_ = 0;
    bool initialized_ = false;
};
} // namespace accelerator_detail

} // namespace rm
