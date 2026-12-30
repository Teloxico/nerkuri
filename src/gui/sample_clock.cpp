#include "sample_clock.h"

#ifdef _WIN32
#include <windows.h>
#endif

SampleClock::SampleClock() {
#ifdef _WIN32
    constexpr DWORD highResolution = 0x2; // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803+
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (timer_) event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif
}

SampleClock::~SampleClock() {
#ifdef _WIN32
    if (event_) CloseHandle(event_);
    if (timer_) CloseHandle(timer_);
#endif
}

void SampleClock::interrupt() {
#ifdef _WIN32
    if (event_) {
        SetEvent(event_);
        return;
    }
#endif
    std::lock_guard lock(mutex_);
    signaled_ = true;
    cv_.notify_one();
}

void SampleClock::waitUntil(Clock::time_point deadline) {
    using namespace std::chrono;
#ifdef _WIN32
    if (event_) {
        const auto delay = deadline - Clock::now();
        if (delay <= Clock::duration::zero()) return;
        LARGE_INTEGER due;
        due.QuadPart = -ceil<duration<long long, std::ratio<1,10000000>>>(delay).count();
        const HANDLE handles[] = {event_, timer_};
        if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) &&
            WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_FAILED) return;
        WaitForSingleObject(event_, static_cast<DWORD>(ceil<milliseconds>(delay).count()));
        return;
    }
#endif
    std::unique_lock lock(mutex_);
    cv_.wait_until(lock, deadline, [&] { return signaled_; });
    signaled_ = false;
}
