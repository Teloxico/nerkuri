#pragma once
#include "private_files.h"
#include "totals.h"
#include "history.h"
#include <array>
#include <atomic>
#include <functional>
#include <limits>
#include <stop_token>
#include <string>
#include <vector>

namespace rm::recorder {
constexpr std::array<std::string_view, 4> groups{"cpu", "memory", "network", "disk"};
constexpr std::array<std::string_view, 6> states{"ok","warmup","reset","denied","unsupported","unavailable"};
constexpr size_t maxBatch = 256;
struct Plan {
    std::array<int,4> periodMs{1000,1000,1000,1000}; // zero disables a source
    std::array<bool,4> detail{}; // opt-in extension fields by selected group
    bool networkCache = false;
    HistoryPlan history;
    int flushMs = 5000;
    int64_t durationMs = 0;
    uint64_t maxBytes = 0; // optional soft logical database limit
};

// Number of base periods until the next attempt. Zero retires the source.
class RetryPolicy {
public:
    int next(Status status) noexcept;
private:
    int failures_ = 0;
    bool retired_ = false;
};
struct Observation {
    Sample sample;
    uint32_t periodMs;
    uint64_t missed;
};
struct Selection {
    std::array<bool,4> enabled{true,true,true,true};
    int64_t from = 0, until = INT64_MAX;
    bool json = false;
    bool basicColumns = true;
    std::optional<HistoryType> history;
};
struct Result {
    uint64_t rows = 0, missed = 0;
    std::string receipt;
    uint64_t historyRows = 0, historyMissed = 0;
    std::string trafficStatus;
    std::array<std::optional<Status>,4> retired{};
};
struct Vault {
    Path path;
    std::string pin;
    std::string checkpoint; // optional externally saved batch number and digest
    uint64_t rotateBytes{}; // automatically seal complete batches into immutable segments
};

std::string initialize(const Path& path, std::string_view password);
std::string verify(const Vault&);
// Authenticated and decrypted in memory only. The caller owns the returned view.
std::vector<HistoryRow> recentHistory(const Vault&, std::string_view password, size_t limit = 4096);
void requestStop(const Vault&);
Result exportArchive(const Vault&, std::string_view password, const Path& output, const Selection&);
Result record(const Vault&, const Plan&, std::stop_token, const std::function<bool()>& interrupted);

class Writer {
public:
    Writer(const Vault&, uint64_t maxBytes);
    ~Writer();
    void append(std::span<const Observation>);
    void appendHistory(std::span<const HistoryRow>, std::atomic<uint64_t>* committed=nullptr);
    std::string receipt() const;
    bool shouldStop() const;
private:
    void commit(std::span<const uint8_t> plaintext);
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace rm::recorder
