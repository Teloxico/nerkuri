/**
 * @file process_automator.h
 * @brief Cross-OS smart process scheduling rules (auto-priority, hybrid P/E-core
 *        affinity pinning, EcoQoS efficiency mode), ProBalance anti-freeze, and Undo log.
 */

#pragma once

#include "../metrics.h"
#include "../process/process_common.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class ProcessAutomator {
public:
    ProcessAutomator() = default;

    // ---- Rule CRUD ----------------------------------------------------------
    int  addRule(const ProcessAutomationRule& rule);
    void removeRule(int id);
    void setRuleEnabled(int id, bool enabled);
    void loadRules(const std::vector<ProcessAutomationRule>& rules);
    std::vector<ProcessAutomationRule> getRules() const;

    // ---- ProBalance Anti-Freeze toggle --------------------------------------
    void setProBalanceEnabled(bool enabled) { proBalanceEnabled_.store(enabled); }
    bool isProBalanceEnabled() const        { return proBalanceEnabled_.load(); }

    // ---- Per-tick evaluation & Undo -----------------------------------------
    using Clock = std::chrono::steady_clock;
    void apply(MetricData& data, ProcessManager& pm, Clock::time_point now = Clock::now());
    void resetTiming();
    bool restorePriorities(ProcessManager& pm);
    bool undoActionById(uint64_t actionId, ProcessManager& pm);
    bool undoAction(size_t logIndex, ProcessManager& pm);
    std::vector<AutomationActionLog> getActionLogs() const;

    /// @brief Compute P-core and E-core affinity masks from CpuSnapshot.
    static void computeHybridMasks(const CpuSnapshot& cpu,
                                   uint64_t& outPCoreMask,
                                   uint64_t& outECoreMask);

private:
    struct ProcessState {
        uint64_t startTime = 0;
        std::string name;
        std::unordered_set<int> appliedRules;
        std::optional<Clock::time_point> hotSince;
        uint64_t restraint = 0;
        int previousPriority = 0;
    };

    struct Action : AutomationActionLog {
        uint64_t startTime = 0;
        bool priority = false;
        bool affinity = false;
        bool efficiency = false;
    };

    uint64_t record(Action entry);
    bool restore(int pid, ProcessState& state, ProcessManager& pm);
    bool undo(Action& entry, ProcessManager& pm);
    void forgetRule(int id);

    static bool matchesPattern(const std::string& procName, const std::string& pattern);
    static std::string currentTimestamp();

    mutable std::mutex mtx_;
    std::vector<ProcessAutomationRule>      rules_;
    int                                     nextId_ = 1;
    std::atomic<bool>                       proBalanceEnabled_{false};

    std::unordered_map<int, ProcessState> states_;
    std::deque<Action> logs_;
    uint64_t nextActionId_ = 1;
    static constexpr size_t kMaxLogs = 150;
};
