#pragma once

#include <cstdint>
#include <array>
#include <string_view>
#include <memory>
#include <optional>

namespace rm::recorder {

enum class Group { Cpu, Memory, Network, Disk };
enum class Status { Ok, Warmup, Reset, Denied, Unsupported, Unavailable };

// The wire order is append-only. One row holds at most one group's fields.
// Keep values as full-width integers or doubles, without a "missing = 0" sentinel.
enum class Metric : unsigned {
    User, System, Idle, Wait, Steal,
    Commit, Limit, Cache, Paged, Nonpaged, Processes, Threads, Handles,
    SwapUsed, Compressed, Wired,
    Links, RxPackets, TxPackets, RxErrors, TxErrors, RxDrops, TxDrops,
    Drives, Reads, Writes, ReadMs, WriteMs, Queue, CollectionUs, Count
};
struct Field {
    std::string_view name;
    std::optional<Group> group;
    bool floating = false;
};
inline constexpr Field details[] = {
    {"cpu_user_percent",Group::Cpu,true}, {"cpu_system_percent",Group::Cpu,true},
    {"cpu_idle_percent",Group::Cpu,true}, {"cpu_iowait_percent",Group::Cpu,true},
    {"cpu_steal_percent",Group::Cpu,true},
    {"commit_B",Group::Memory}, {"commit_limit_B",Group::Memory},
    {"cache_B",Group::Memory}, {"kernel_paged_B",Group::Memory},
    {"kernel_nonpaged_B",Group::Memory}, {"processes",Group::Memory},
    {"threads",Group::Memory}, {"handles",Group::Memory},
    {"swap_used_B",Group::Memory}, {"compressed_B",Group::Memory},
    {"wired_B",Group::Memory},
    {"interface_count",Group::Network}, {"rx_packets",Group::Network},
    {"tx_packets",Group::Network}, {"rx_errors",Group::Network},
    {"tx_errors",Group::Network}, {"rx_drops",Group::Network}, {"tx_drops",Group::Network},
    {"device_count",Group::Disk}, {"read_iops",Group::Disk,true},
    {"write_iops",Group::Disk,true}, {"read_mean_ms",Group::Disk,true},
    {"write_mean_ms",Group::Disk,true}, {"in_flight",Group::Disk},
    {"collection_us",std::nullopt}
};
static_assert(std::size(details) == static_cast<unsigned>(Metric::Count));
struct Breakdown {
    uint64_t present{};
    std::array<uint64_t,std::size(details)> values{};
    bool has(Metric key) const { return (present >> static_cast<unsigned>(key)) & 1; }
    void set(Metric key, uint64_t value);
    void rate(Metric key, double value);
};

struct Sample {
    Group group{};
    Status status{};
    std::int64_t utc_us{}, mono_us{}, span_us{};
    std::optional<double> cpu_percent;
    std::optional<std::uint64_t> memory_total, memory_available;
    std::optional<std::uint64_t> rx_bytes, tx_bytes, read_bytes, write_bytes;
    // Bytes per second over span_us. Warmup and Reset keep valid raw byte
    // counters but never report an inferred rate or CPU percentage.
    std::optional<double> rx_bps, tx_bps, read_bps, write_bps;
    Breakdown extra;
};

// One sampling thread. Only read() accesses the selected source.
class Totals {
public:
    explicit Totals(bool detail = false, bool networkCache = false);
    ~Totals();
    Sample read(Group group);
    // Drop an interval after a pause or missed deadline. A denied or
    // unsupported source stays disabled for this object's lifetime.
    void reset(Group group);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace rm::recorder
