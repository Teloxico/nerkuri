/**
 * @file process_automator.cpp
 * @brief Implementation of Cross-OS Smart Process Automation & ProBalance Anti-Freeze.
 */

#include "process_automator.h"
#include "../platform.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <unordered_set>

std::string ProcessAutomator::currentTimestamp() {
    auto now = std::chrono::system_clock::now();
    auto tt  = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

bool ProcessAutomator::matchesPattern(const std::string& procName, const std::string& pattern) {
    if (pattern.empty() || procName.size() < pattern.size()) return false;
    for (size_t i = 0; i + pattern.size() <= procName.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < pattern.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(procName[i + j])) !=
                std::tolower(static_cast<unsigned char>(pattern[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

void ProcessAutomator::computeHybridMasks(const CpuSnapshot& cpu,
                                          uint64_t& outPCoreMask,
                                          uint64_t& outECoreMask) {
    outPCoreMask = 0;
    outECoreMask = 0;
    // A 64-bit mask cannot represent a multi-group CPU topology.
    if (cpu.logicalCores > 64 || cpu.cores.size() > 64) return;
    for (const auto& c : cpu.cores) {
        if (c.id < 0 || c.id >= 64) continue;
        uint64_t bit = (uint64_t{1} << static_cast<unsigned>(c.id));
        if (c.coreType == "P-Core")      outPCoreMask |= bit;
        else if (c.coreType == "E-Core") outECoreMask |= bit;
    }
    // Homogeneous machines do not have meaningful P/E masks. Never invent them.
    if (!outPCoreMask || !outECoreMask) outPCoreMask = outECoreMask = 0;
}

void ProcessAutomator::forgetRule(int id) {
    for (auto& pair : states_) pair.second.appliedRules.erase(id);
}

int ProcessAutomator::addRule(const ProcessAutomationRule& rule) {
    std::lock_guard<std::mutex> lock(mtx_);
    ProcessAutomationRule r = rule;
    r.id = nextId_++;
    rules_.push_back(std::move(r));
    return rules_.back().id;
}

void ProcessAutomator::removeRule(int id) {
    std::lock_guard<std::mutex> lock(mtx_);
    forgetRule(id);
    rules_.erase(std::remove_if(rules_.begin(), rules_.end(),
                                [id](const auto& r) { return r.id == id; }),
                 rules_.end());
}

void ProcessAutomator::setRuleEnabled(int id, bool enabled) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& r : rules_) {
        if (r.id == id) {
            if (!enabled) forgetRule(id);
            r.enabled = enabled;
            return;
        }
    }
}

void ProcessAutomator::loadRules(const std::vector<ProcessAutomationRule>& rules) {
    std::lock_guard<std::mutex> lock(mtx_);
    rules_ = rules;
    int maxId = 0;
    for (const auto& r : rules_) if (r.id > maxId) maxId = r.id;
    nextId_ = maxId + 1;
    for (auto& pair : states_) pair.second.appliedRules.clear();
}

std::vector<ProcessAutomationRule> ProcessAutomator::getRules() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return rules_;
}

std::vector<AutomationActionLog> ProcessAutomator::getActionLogs() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return std::vector<AutomationActionLog>(logs_.begin(), logs_.end());
}

uint64_t ProcessAutomator::record(Action entry) {
    entry.actionId = nextActionId_++;
    entry.timestamp = currentTimestamp();
    logs_.push_front(std::move(entry));
    if (logs_.size() > kMaxLogs) logs_.pop_back();
    return logs_.front().actionId;
}

bool ProcessAutomator::restore(int pid, ProcessState& state, ProcessManager& pm) {
    if (!pm.setProcessPriority(pid, state.previousPriority, state.startTime)) return false;
    for (auto& entry : logs_)
        if (entry.actionId == state.restraint) entry.reverted = true;
    state.restraint = 0;
    state.hotSince.reset();

    Action entry;
    entry.reason = "ProBalance Restored";
    entry.processName = state.name;
    entry.pid = pid;
    entry.reverted = true;
    entry.action = "Restored priority -> " + std::to_string(state.previousPriority);
    record(std::move(entry));
    return true;
}

void ProcessAutomator::resetTiming() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& pair : states_) pair.second.hotSince.reset();
}

bool ProcessAutomator::restorePriorities(ProcessManager& pm) {
    std::lock_guard<std::mutex> lock(mtx_);
    bool ok = true;
    for (auto& [pid, state] : states_) {
        state.hotSince.reset();
        if (state.restraint && !restore(pid, state, pm)) ok = false;
    }
    return ok;
}

void ProcessAutomator::apply(MetricData& data, ProcessManager& pm, Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mtx_);
    const bool balance = proBalanceEnabled_.load();
    const bool hasRules = std::any_of(rules_.begin(),rules_.end(),[](const auto& r){return r.enabled;});
    if (!balance && !hasRules && states_.empty()) return;
    uint64_t pMask = 0, eMask = 0;
    if (hasRules) computeHybridMasks(data.cpu, pMask, eMask);
    const int foreground = balance ? pm.foregroundPid() : 0;
    std::unordered_set<int> seen;

    for (auto& p : data.process.processes) {
        if (p.pid <= 4 || p.isProtected || !p.startTime) continue;
        if (!balance && !hasRules && !states_.contains(p.pid)) continue;
        seen.insert(p.pid);
        auto& state = states_[p.pid];
        if (state.startTime != p.startTime) {
            state = {};
            state.startTime = p.startTime;
        }
        // A rename is still the same process. Preserve any priority we owe it.
        if (state.name != p.name) {
            state.appliedRules.clear();
            state.hotSince.reset();
            state.name = p.name;
        }
#if RM_PLATFORM_WINDOWS
        int& priority = p.priority;
        if (priority < -2 || priority > 2) continue; // Cannot restore realtime.
#else
        int& priority = p.nice; // Kernel scheduler priority is not a nice value.
#endif
        const bool eligible = balance && foreground >= 0 && foreground != p.pid;
        if (state.restraint) {
            if (!eligible || data.cpu.totalUsage < 50.0f || p.cpuPercent < 25.0f) {
                if (restore(p.pid, state, pm)) priority = state.previousPriority;
            }
            if (state.restraint) continue;
        }

        for (const auto& r : rules_) {
            if (!r.enabled || state.appliedRules.count(r.id) ||
                !matchesPattern(p.name, r.processPattern)) continue;

            if (!pm.refreshScheduling(p)) continue;
            Action entry;
            entry.pid = p.pid;
            entry.processName = p.name;
            entry.startTime = p.startTime;
            entry.reason = "Rule: " + r.processPattern;
            entry.prevPriority = priority;
            entry.prevAffinity = p.affinityMask;

            bool reversible = pm.canRestorePriority(p.pid, priority);
            // Some platforms implement efficiency by changing nice. Apply
            // explicit priority last and remember it for an Eco-only undo.
            if (r.efficiencyMode && !p.efficiencyMode && reversible &&
                pm.setProcessEfficiencyMode(p.pid, true, p.startTime)) {
                entry.efficiency = true;
                p.efficiencyMode = true;
                entry.action += "Efficiency=ON ";
#if RM_PLATFORM_POSIX
                priority = 15;
#endif
            }

            bool allowPriority = r.targetPriority != -99;
#if RM_PLATFORM_POSIX
            if (r.targetPriority > priority && !reversible) allowPriority = false;
#endif
            if (allowPriority && (priority != r.targetPriority || entry.efficiency) &&
                pm.setProcessPriority(p.pid, r.targetPriority, p.startTime)) {
                entry.priority = true;
                entry.action += "Priority=" + std::to_string(r.targetPriority) + " ";
                priority = r.targetPriority;
            }

            uint64_t mask = r.pinMode == 1 ? pMask : r.pinMode == 2 ? eMask :
                            r.pinMode == 3 ? r.customAffinityMask : 0;
            if (mask && data.cpu.logicalCores <= 64 && p.affinityMask && mask != p.affinityMask &&
                pm.setProcessAffinity(p.pid, mask, p.startTime)) {
                entry.affinity = true;
                p.affinityMask = mask;
                entry.action += r.pinMode == 1 ? "Pin=P-Cores" :
                                r.pinMode == 2 ? "Pin=E-Cores" : "Pin=Custom";
            }
            state.appliedRules.insert(r.id);
            if (!entry.action.empty()) record(std::move(entry));
        }

        if (!eligible || !(data.cpu.totalUsage >= 82.0f && p.cpuPercent >= 55.0f)) {
            state.hotSince.reset();
            continue;
        }

        if (!state.hotSince) state.hotSince = now;
        if (now - *state.hotSince < std::chrono::seconds(3) || !pm.refreshScheduling(p)) continue;
#if RM_PLATFORM_WINDOWS
        int lower = std::max(-2, priority - 1);
#else
        int lower = std::min(19, priority + 5);
#endif
        if (priority == lower || !pm.canRestorePriority(p.pid, priority) ||
            !pm.setProcessPriority(p.pid, lower, p.startTime)) continue;

        Action entry;
        entry.reason = "ProBalance Anti-Freeze";
        entry.processName = p.name;
        entry.pid = p.pid;
        entry.startTime = p.startTime;
        entry.prevPriority = state.previousPriority = priority;
        entry.priority = true;
        entry.action = "Restrained priority -> " + std::to_string(lower);
        state.restraint = record(std::move(entry));
        priority = lower;
    }

    for (auto it = states_.begin(); it != states_.end();) {
        if (!seen.count(it->first)) it = states_.erase(it);
        else ++it;
    }

    data.diagnostics.automationLogs.assign(logs_.begin(), logs_.end());
}

bool ProcessAutomator::undo(Action& entry, ProcessManager& pm) {
    const auto it = states_.find(entry.pid);
    if (entry.reverted || it == states_.end() || it->second.startTime != entry.startTime ||
        it->second.name != entry.processName) return false;

    // Do not undo an older rule underneath a newer action on the same process.
    for (const auto& newer : logs_) {
        if (newer.actionId == entry.actionId) break;
        if (!newer.reverted && newer.pid == entry.pid && newer.startTime == entry.startTime)
            return false;
    }

    // Only clear each bit on success. Failed steps can be retried without
    // reapplying earlier changes or marking a partial rollback as complete.
    if (entry.efficiency) {
        if (!pm.setProcessEfficiencyMode(entry.pid, false, entry.startTime)) return false;
        entry.efficiency = false;
        entry.priority = true;
    }
    if (entry.priority) {
        if (!pm.setProcessPriority(entry.pid, entry.prevPriority, entry.startTime)) return false;
        entry.priority = false;
    }
    if (entry.affinity) {
        if (!pm.setProcessAffinity(entry.pid, entry.prevAffinity, entry.startTime)) return false;
        entry.affinity = false;
    }
    entry.reverted = true;
    if (entry.actionId == it->second.restraint) {
        it->second.restraint = 0;
        it->second.hotSince.reset();
    }
    return true;
}

bool ProcessAutomator::undoAction(size_t logIndex, ProcessManager& pm) {
    std::lock_guard<std::mutex> lock(mtx_);
    return logIndex < logs_.size() && undo(logs_[logIndex], pm);
}

bool ProcessAutomator::undoActionById(uint64_t actionId, ProcessManager& pm) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& entry : logs_)
        if (entry.actionId == actionId) return undo(entry, pm);
    return false;
}
