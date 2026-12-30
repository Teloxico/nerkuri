#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

// A single reusable interruptible timer. No process-wide timer resolution
// change. Platforms without high-resolution timers use a condition variable.
class SampleClock {
    using Clock = std::chrono::steady_clock;
public:
    SampleClock();
    ~SampleClock();
    void interrupt();
    void waitUntil(Clock::time_point deadline);

    static Clock::time_point advance(Clock::time_point deadline,
                                     Clock::duration period, Clock::time_point now) {
        deadline += period;
        if (deadline <= now) deadline += period * ((now - deadline) / period + 1);
        return deadline;
    }

private:
#ifdef _WIN32
    void* event_ = nullptr;
    void* timer_ = nullptr;
#endif
    std::mutex mutex_;
    std::condition_variable cv_;
    bool signaled_ = false;
};
