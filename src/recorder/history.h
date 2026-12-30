#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct MetricData;
namespace rm::recorder {
struct Vault;
enum class HistoryType : unsigned { Timeline, Traffic, Endpoints, Processes, Gpu, Npu };
inline constexpr std::array<std::string_view,6> historyNames{
    "timeline","traffic","endpoints","processes","gpu","npu"};
struct HistoryPlan {
    bool traffic{}, endpoints{}, processes{}, gpu{}, estats{}, npu{};
    int intervalMs = 5000;
    unsigned limit = 64;
    bool enabled() const { return traffic || processes || gpu || npu; }
    void validate() const;
};

// Fixed column order per type. Missing measurements are never exported as zero.
struct HistoryRow {
    HistoryType type = HistoryType::Timeline;
    int64_t utc{}, mono{};
    uint64_t start{};
    int pid{};
    std::string name, source, status, local, remote;
    std::array<double,16> values;
    HistoryRow() { values.fill(-1); }
};
std::span<const std::string_view> historyFields(HistoryType);
std::vector<HistoryRow> captureHistory(const MetricData&, const HistoryPlan&, bool dashboard,
                                       bool warmup=false, uint64_t missed=0);
class DetailSampler {
    struct State;
    std::unique_ptr<State> s_;
public:
    explicit DetailSampler(const HistoryPlan&);
    ~DetailSampler();
    std::vector<HistoryRow> sample(uint64_t missed);
};

// GUI collector hands off only selected fields. No full process or socket lists
// wait on disk, and the writer is joined on exit even after a storage error.
class HistorySink {
    struct State;
    std::unique_ptr<State> s_;
public:
    explicit HistorySink(const Vault&);
    ~HistorySink();
    void submit(std::vector<HistoryRow> rows);
    bool failed() const;
    bool stopped() const;
    uint64_t committed() const;
    void finish();
};
}
