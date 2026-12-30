#include "recording.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace rm::recorder {
int RetryPolicy::next(Status status) noexcept {
    if (retired_) return 0;
    failures_ = status == Status::Unavailable ? failures_ + 1 : 0;
    retired_ = status == Status::Denied || status == Status::Unsupported || failures_ >= 4;
    return retired_ ? 0 : 1 << failures_;
}

namespace {
using namespace std::chrono;
using Clock = steady_clock;
// Leave room for simultaneous deadlines and a temporarily busy writer.
constexpr size_t flushRows = maxBatch * 3 / 4;

void validate(const Plan& plan) {
    if (plan.durationMs < 0 || plan.durationMs > 31536000000LL ||
        plan.flushMs < 100 || plan.flushMs > 60000)
        throw std::invalid_argument("invalid duration or flush interval");
    plan.history.validate();
    int count = 0;
    for (size_t i=0; i<groups.size(); ++i) {
        int ms = plan.periodMs[i];
        if (ms == 0 && plan.detail[i])
            throw std::invalid_argument("detail requires an enabled group");
        if (ms == 0) continue;
        if (ms < (i == static_cast<size_t>(Group::Disk) ? 1000 : 250) || ms > 3600000)
            throw std::invalid_argument("invalid period (minimum 250 ms, disk 1000 ms, maximum 1 h)");
        ++count;
    }
    if (!count) throw std::invalid_argument("no metrics selected");
}

// At most one batch in transit and one being collected. No SQLite, signing,
// console or filesystem operations on the sampling threads.
struct Queue {
    std::mutex mutex;
    std::condition_variable_any ready, wake;
    std::vector<Observation> pending;
    std::vector<HistoryRow> history;
    bool empty() const { return pending.empty() && history.empty(); }
    bool full() const { return pending.size()>=flushRows || history.size()>=flushRows; }
    Clock::time_point flushAt{};
    std::exception_ptr failure;
    size_t active = 0;
    std::array<std::optional<Status>,4> retired{};

    void details(std::stop_token stop,HistoryPlan plan, Clock::time_point start,
                 Clock::time_point end, milliseconds flush) noexcept {
        try {
            DetailSampler source(plan);
            const milliseconds interval(plan.intervalMs);
            auto due=start;
            while (due<end) {
                std::unique_lock lock(mutex);
                wake.wait_until(lock,stop,due,[]{return false;});
                lock.unlock();
                const auto now=Clock::now();
                if (stop.stop_requested() || now>=end) break;
                const auto skipped=(now-due)/interval;
                due+=(1+skipped)*interval;
                auto rows=source.sample(skipped);
                lock.lock();
                if (rows.size()+history.size()>2048)
                    throw std::runtime_error("history exceeded bounded writer queue");
                if (empty()) flushAt=Clock::now()+flush;
                history.insert(history.end(),std::make_move_iterator(rows.begin()),
                                             std::make_move_iterator(rows.end()));
                ready.notify_one();
            }
        } catch (...) {
            std::lock_guard lock(mutex);
            if (!failure) failure=std::current_exception();
        }
        std::lock_guard lock(mutex);
        --active;
        ready.notify_one();
    }

    void sample(std::stop_token stop, Group group, milliseconds interval,
                Clock::time_point start, Clock::time_point end, milliseconds flush,
                bool detail, bool networkCache) noexcept {
        try {
            Totals source(detail,networkCache);
            auto due = start;
            RetryPolicy retry;
            int64_t lastOffset = 0;
            while (due < end) {
                std::unique_lock lock(mutex);
                wake.wait_until(lock,stop,due,[]{return false;});
                lock.unlock();
                const auto now = Clock::now();
                if (stop.stop_requested() || now >= end) break;
                const auto skipped = (now - due) / interval;
                const auto offset = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count()
                                  - duration_cast<milliseconds>(now.time_since_epoch()).count();
                if (skipped || (lastOffset && std::abs(offset-lastOffset) >= 1000))
                    source.reset(group);
                lastOffset = offset;
                auto value = source.read(group);
                const int delay = retry.next(value.status);
                due += (skipped + delay) * interval;
                lock.lock();
                if (pending.size() == maxBatch)
                    throw std::runtime_error("recording stopped because storage could not keep up");
                if (empty()) flushAt = Clock::now()+flush;
                pending.push_back({value,static_cast<uint32_t>(interval.count()),
                                   static_cast<uint64_t>(skipped)});
                if (pending.size()==1 || pending.size()==flushRows) ready.notify_one();
                if (!delay) {
                    retired[static_cast<size_t>(group)] = value.status;
                    break;
                }
            }
        } catch (...) {
            std::lock_guard lock(mutex);
            if (!failure) failure = std::current_exception();
        }
        std::lock_guard lock(mutex);
        --active;
        ready.notify_one();
    }
};
} // namespace

Result record(const Vault& vault, const Plan& plan, std::stop_token stop,
              const std::function<bool()>& interrupted) {
    validate(plan);
    Writer writer(vault,plan.maxBytes);
    Result result;
    Queue queue;
    std::vector<Observation> batch;
    queue.pending.reserve(maxBatch);
    batch.reserve(maxBatch);
    const auto start = Clock::now();
    const auto end = plan.durationMs ? start + milliseconds(plan.durationMs) : Clock::time_point::max();
    std::vector<std::jthread> sources;
    for (size_t i=0; i<groups.size() && !stop.stop_requested(); ++i) {
        if (!plan.periodMs[i]) continue;
        std::lock_guard guard(queue.mutex);
        ++queue.active;
        sources.emplace_back([&,i](std::stop_token token){
            queue.sample(token,static_cast<Group>(i),milliseconds(plan.periodMs[i]),
                         start,end,milliseconds(plan.flushMs),plan.detail[i],plan.networkCache);
        });
    }
    if (plan.history.enabled() && !stop.stop_requested()) {
        std::lock_guard guard(queue.mutex);
        ++queue.active;
        sources.emplace_back([&](std::stop_token token) {
            queue.details(token,plan.history,start,end,milliseconds(plan.flushMs));
        });
    }
    std::vector<HistoryRow> history;
    auto persist = [&] {
        if (!history.empty()) {
            writer.appendHistory(history);
            for (const auto& r:history) if (r.type==HistoryType::Timeline) {
                result.historyMissed+=static_cast<uint64_t>(r.values[14]);
                result.trafficStatus=r.status;
            }
            result.historyRows+=history.size();
            history.clear();
        }
        if (batch.empty()) return;
        writer.append(batch);
        for (auto& row : batch) result.missed += row.missed;
        result.rows += batch.size();
        batch.clear();
    };
    auto checkStop = start;
    auto done = [&] {
        // Honour the requested duration even between the final sample and
        // the next scheduled deadline. Exit early if all providers retired.
        if (queue.active || plan.history.enabled()) return false;
        for (size_t i=0;i<groups.size();++i)
            if (plan.periodMs[i] && !queue.retired[i]) return false;
        return true;
    };
    while (!stop.stop_requested() && Clock::now() < end) {
        if (Clock::now() >= checkStop) {
            if ((interrupted && interrupted()) || writer.shouldStop()) break;
            checkStop = Clock::now() + seconds(1);
        }
        std::unique_lock lock(queue.mutex);
        if (done() || queue.failure) break;
        const bool empty = queue.empty();
        if (queue.full() || (!empty && Clock::now() >= queue.flushAt)) {
            history.swap(queue.history);
            batch.swap(queue.pending);
            lock.unlock();
            persist();
        } else {
            auto deadline = std::min(checkStop,end);
            if (!empty) deadline = std::min(deadline,queue.flushAt);
            queue.ready.wait_until(lock,stop,deadline,[&] {
                return done() || queue.failure || queue.full() ||
                       (empty && !queue.empty());
            });
        }
    }
    for (auto& source : sources) source.request_stop();
    sources.clear(); // join all reads before committing the tail
    history.swap(queue.history);
    batch.swap(queue.pending);
    persist();
    if (queue.failure) std::rethrow_exception(queue.failure);
    result.retired = queue.retired;
    result.receipt = writer.receipt();
    return result;
}
} // namespace rm::recorder
