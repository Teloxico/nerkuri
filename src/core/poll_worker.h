#pragma once

#include "metrics.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace rm {

// Pending leaves a gap. A failed or over-age result must also reset any
// sustained alert, including when a driver never returns.
inline bool readyForSample(const SampleWindow& result, SampleWindow& target,
                           std::chrono::steady_clock::time_point oldest,
                           std::chrono::steady_clock::time_point& previous) {
    const auto started = result.sequence ? result.started : previous;
    if (result.failed || (started != std::chrono::steady_clock::time_point{} && started < oldest)) {
        previous = {};
        target.failed = true;
        return false;
    }
    if (!result.sequence) {
        target.pending = result.pending;
        return false;
    }
    previous = started;
    return true;
}

// One worker per enabled monitor. A tick takes the previous completion
// before requesting another. If there was none, it can also take a fast
// result later in the same tick. No backlog, overwritten slot or UI wake.
template<class Batch>
class PollWorker {
    using Provider = typename Batch::Provider;
    using Factory = std::unique_ptr<Provider>();

public:
    explicit PollWorker(Provider* provider) : provider_(provider) {
        if (provider_) worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    // The worker creates and releases any driver resources itself when
    // passed a factory. No driver discovery on the UI or collector thread.
    explicit PollWorker(Factory& make) : factory_(&make) {
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    void requestStop() { worker_.request_stop(); }

    using Clock = std::chrono::steady_clock;

    static Clock::time_point nextStart(Clock::time_point deadline, const SampleWindow& prior) {
        // Give the driver its last observed cost plus scheduling slack.
        // With a fixed short lead a 60 ms poll would miss alternate ticks.
        // Past deadlines cause immediate dispatch, never catch-up requests.
        const auto lead = prior.completed - prior.started + std::chrono::milliseconds(25);
        return deadline - std::max(lead, std::chrono::duration_cast<Clock::duration>(Batch::minimumLead));
    }

    Batch request(uint64_t epoch, Clock::time_point nextDeadline = {}) {
        if (!provider_ && !factory_) return {};
        std::lock_guard lock(mutex_);
        auto result = drain(epoch);
        if (state_ == Idle) {
            epoch_ = epoch;
            // If we just harvested a late result, this poll belongs to the
            // next tick. Place it close to that tick instead of introducing
            // a permanent full-period lag after a single slow query.
            requestedAt_ = result.window().sequence ? nextStart(nextDeadline, result.window())
                                                     : Clock::time_point{};
            state_ = Requested;
            wake_.notify_one();
        } else if (state_ == Requested && requestedAt_ > Clock::now()) {
            // The sampling period was shortened while the worker slept.
            requestedAt_ = {};
            wake_.notify_one();
        }
        return result;
    }

    Batch take(uint64_t epoch) {
        if (!provider_ && !factory_) return {};
        std::lock_guard lock(mutex_);
        return drain(epoch);
    }

    // On a period change, align the next read to the revised deadline.
    // The caller advances the epoch so an already busy poll cannot be
    // mistaken for a fresh result several seconds later.
    void retime(uint64_t epoch, Clock::time_point deadline) {
        if (!provider_ && !factory_) return;
        std::lock_guard lock(mutex_);
        if (state_ == Busy) return;
        requestedAt_ = nextStart(deadline, result_.window());
        epoch_ = epoch;
        result_ = {};
        state_ = Requested;
        wake_.notify_one();
    }

    void invalidate() {
        std::lock_guard lock(mutex_);
        if (state_ != Busy) state_ = Idle;
        result_ = {};
        wake_.notify_one();
    }

private:
    Batch drain(uint64_t epoch) {
        Batch batch;
        if (state_ == Ready) {
            state_ = Idle;
            if (epoch_ == epoch) batch = std::move(result_);
            result_ = {};
        }
        batch.window().pending = !batch.window().sequence;
        return batch;
    }

    void run(std::stop_token stop) {
        std::unique_ptr<Provider> owned;
        uint64_t sequence = 0;
        std::unique_lock lock(mutex_);
        while (wake_.wait(lock, stop, [&] { return state_ == Requested; })) {
            if (stop.stop_requested()) break;
            if (requestedAt_ > Clock::now()) {
                const auto at = requestedAt_;
                if (wake_.wait_until(lock, stop, at, [&] {
                        return state_ != Requested || requestedAt_ != at;
                    })) continue;
            }
            if (stop.stop_requested()) break;
            if (state_ != Requested) continue;
            state_ = Busy;
            lock.unlock();
            Batch next;
            ++sequence;
            try {
                if (!provider_ && !owned) owned = factory_();
                if (provider_ || owned) next = Batch::read(provider_ ? *provider_ : *owned, sequence);
            } catch (const std::exception&) {
                // Drop partial results. A failed read breaks sustained alerts.
                next = {};
            }
            if (!next.window().sequence) {
                auto& timing = next.window();
                timing.failed = true;
                timing.completed = timing.started = Clock::now();
                timing.sequence = sequence;
            }
            lock.lock();
            result_ = std::move(next);
            state_ = Ready;
        }
    }

    Provider* const provider_ = nullptr; // External owner must outlive worker.
    Factory* const factory_ = nullptr;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    enum { Idle, Requested, Busy, Ready } state_ = Idle;
    uint64_t epoch_ = 0;
    Clock::time_point requestedAt_{};
    Batch result_;
    std::jthread worker_; // joins before destruction of shared state
};

} // namespace rm
