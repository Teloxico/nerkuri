/**
 * @file alert_manager.cpp
 * @brief Implementation of the hardened rule-based alert engine.
 */

#include "alert_manager.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>

// ---------------------------------------------------------------------------
// Construction & static metadata
// ---------------------------------------------------------------------------

AlertManager::AlertManager() = default;

const char* AlertManager::metricName(AlertMetric metric) {
    switch (metric) {
        case AlertMetric::CpuUsage:     return "CPU Usage";
        case AlertMetric::MemoryUsage:  return "Memory Usage";
        case AlertMetric::SwapUsage:    return "Swap Usage";
        case AlertMetric::DiskUsage:    return "Disk Usage";
        case AlertMetric::GpuUsage:     return "GPU Usage";
        case AlertMetric::CpuTemp:      return "CPU Temp";
        case AlertMetric::GpuTemp:      return "GPU Temp";
        case AlertMetric::NetUpload:    return "Net Upload";
        case AlertMetric::NetDownload:  return "Net Download";
        case AlertMetric::BatteryLevel: return "Battery Level";
        case AlertMetric::GpuMemUsage:  return "GPU VRAM";
        default:                        return "Unknown";
    }
}

const char* AlertManager::metricUnit(AlertMetric metric) {
    switch (metric) {
        case AlertMetric::CpuTemp:
        case AlertMetric::GpuTemp:
            return "C";
        case AlertMetric::NetUpload:
        case AlertMetric::NetDownload:
            return "B/s";
        default:
            return "%";
    }
}

std::string AlertManager::sanitizeName(const std::string& name) {
    constexpr size_t kMaxLen = 128;
    std::string out;
    out.reserve(std::min(name.size(), kMaxLen));
    size_t limit = std::min(name.size(), kMaxLen);
    for (size_t i = 0; i < limit; ++i) {
        unsigned char c = static_cast<unsigned char>(name[i]);
        if (c >= 0x20 && c != 0x7F) out.push_back(static_cast<char>(c));
    }
    if (out.empty()) out = "Unnamed Rule";
    return out;
}

// ---------------------------------------------------------------------------
// Rule CRUD
// ---------------------------------------------------------------------------

int AlertManager::addRule(const AlertRule& rule) {
    std::lock_guard<std::mutex> lock(mtx_);
    AlertRule r = rule;
    r.id             = nextId_++;
    r.name           = sanitizeName(r.name);
    if (r.sustainSeconds < 1) r.sustainSeconds = 1;
    if (!std::isfinite(r.threshold)) r.threshold = 0.0f;
    r.triggered      = false;
    r.currentValue   = 0.0f;
    r.sustainedCount = 0;
    r.lastTriggered.clear();
    rules_.push_back(std::move(r));
    return rules_.back().id;
}

void AlertManager::removeRule(int id) {
    std::lock_guard<std::mutex> lock(mtx_);
    breachStarted_.erase(id);
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(),
                       [id](const AlertRule& r) { return r.id == id; }),
        rules_.end());
}

void AlertManager::setRuleEnabled(int id, bool enabled) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& r : rules_) {
        if (r.id == id) {
            r.enabled = enabled;
            if (!enabled) {
                breachStarted_.erase(id);
                r.triggered      = false;
                r.sustainedCount = 0;
            }
            return;
        }
    }
}

void AlertManager::updateRule(const AlertRule& rule) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& r : rules_) {
        if (r.id == rule.id) {
            const bool preserve = rule.enabled && r.enabled && r.metric == rule.metric &&
                r.threshold == rule.threshold && r.above == rule.above &&
                r.sustainSeconds == rule.sustainSeconds;
            bool        prevTriggered      = r.triggered;
            float       prevCurrentValue   = r.currentValue;
            int         prevSustainedCount = r.sustainedCount;
            std::string prevLast           = r.lastTriggered;

            r      = rule;
            r.name = sanitizeName(r.name);
            if (r.sustainSeconds < 1) r.sustainSeconds = 1;
            if (!std::isfinite(r.threshold)) r.threshold = 0.0f;

            if (preserve) {
                r.triggered      = prevTriggered;
                r.currentValue   = prevCurrentValue;
                r.sustainedCount = prevSustainedCount;
                r.lastTriggered  = prevLast;
            } else {
                breachStarted_.erase(r.id);
                r.triggered      = false;
                r.sustainedCount = 0;
                r.lastTriggered  = prevLast;
            }
            return;
        }
    }
}

void AlertManager::loadRules(const std::vector<AlertRule>& rules) {
    std::lock_guard<std::mutex> lock(mtx_);
    rules_.clear();
    breachStarted_.clear();
    int maxId = 0;
    for (auto r : rules) {
        r.name = sanitizeName(r.name);
        if (r.sustainSeconds < 1) r.sustainSeconds = 1;
        if (r.id <= 0) r.id = ++maxId;
        if (r.id > maxId) maxId = r.id;
        r.triggered      = false;
        r.currentValue   = 0.0f;
        r.sustainedCount = 0;
        rules_.push_back(std::move(r));
    }
    nextId_ = maxId + 1;
}

std::vector<AlertRule> AlertManager::getRules() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return rules_;
}

void AlertManager::resetTiming() {
    std::lock_guard<std::mutex> lock(mtx_);
    breachStarted_.clear();
    for (auto& rule : rules_) {
        rule.triggered = false;
        rule.sustainedCount = 0;
    }
}

// ---------------------------------------------------------------------------
// Evaluation (deadlock-free callback dispatch)
// ---------------------------------------------------------------------------

static std::string formatValueForMessage(AlertMetric metric, float val) {
    std::ostringstream ss;
    if (metric == AlertMetric::NetUpload || metric == AlertMetric::NetDownload) {
        const char* units[] = {"B/s", "KB/s", "MB/s", "GB/s"};
        double v = val < 0 ? 0.0 : static_cast<double>(val);
        int u = 0;
        while (v >= 1024.0 && u < 3) { v /= 1024.0; ++u; }
        ss << std::fixed << std::setprecision(1) << v << " " << units[u];
    } else if (metric == AlertMetric::CpuTemp || metric == AlertMetric::GpuTemp) {
        ss << std::fixed << std::setprecision(1) << val << " C";
    } else {
        ss << std::fixed << std::setprecision(1) << val << "%";
    }
    return ss.str();
}

void AlertManager::evaluate(const MetricData& data, Clock::time_point observed) {
    std::vector<AlertEvent> fired;
    AlertCallback cbCopy;

    {
        std::lock_guard<std::mutex> lock(mtx_);
        cbCopy = callback_;

        for (auto& rule : rules_) {
            if (!rule.enabled) continue;

            const bool gpu = rule.metric == AlertMetric::GpuUsage ||
                rule.metric == AlertMetric::GpuTemp || rule.metric == AlertMetric::GpuMemUsage;
            // No new poll is neither an all-clear nor a new breach.
            const bool sensor = rule.metric == AlertMetric::BatteryLevel || rule.metric == AlertMetric::CpuTemp;
            const SampleWindow* poll = nullptr;
            if (gpu) poll = &data.gpu;
            if (sensor) poll = &data.sensors;
            if (rule.metric == AlertMetric::DiskUsage) poll = &data.disk;
            if (poll && poll->pending) continue;
            const auto now = poll && poll->sequence ? poll->completed : observed;
            float value = 0.0f;
            if (!extractMetric(data, rule.metric, value) || !std::isfinite(value) || value < 0) {
                // Metric unavailable on this machine/tick — reset partial sustain
                breachStarted_.erase(rule.id);
                rule.currentValue   = -1.0f;
                rule.sustainedCount = 0;
                rule.triggered      = false;
                continue;
            }

            rule.currentValue = value;

            bool conditionMet = rule.above ? (value > rule.threshold)
                                           : (value < rule.threshold);

            if (conditionMet) {
                // No duration can be inferred before the first observed breach.
                auto& start = breachStarted_.try_emplace(rule.id, now).first->second;
                if (now < start) start = now;
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - start);
                rule.sustainedCount = static_cast<int>(
                    std::min(elapsed, std::chrono::seconds(rule.sustainSeconds)).count());

                if (rule.sustainedCount >= rule.sustainSeconds && !rule.triggered) {
                    rule.triggered = true;

                    std::string ts = currentTimestamp();
                    rule.lastTriggered = ts;

                    std::ostringstream msg;
                    msg << rule.name << ": "
                        << formatValueForMessage(rule.metric, value)
                        << (rule.above ? " exceeded " : " dropped below ")
                        << formatValueForMessage(rule.metric, rule.threshold)
                        << " for " << rule.sustainSeconds << "s";

                    AlertEvent ev;
                    ev.timestamp = ts;
                    ev.ruleName  = rule.name;
                    ev.message   = msg.str();
                    ev.value     = value;
                    ev.threshold = rule.threshold;

                    events_.push_back(ev);
                    while (events_.size() > kMaxEvents) {
                        events_.pop_front();
                    }

                    fired.push_back(std::move(ev));
                }
            } else {
                breachStarted_.erase(rule.id);
                rule.sustainedCount = 0;
                rule.triggered      = false;
            }
        }
    } // mutex released BEFORE firing callbacks!

    if (cbCopy) {
        for (const auto& ev : fired) {
            cbCopy(ev);
        }
    }
}

// ---------------------------------------------------------------------------
// Event log
// ---------------------------------------------------------------------------

std::vector<AlertEvent> AlertManager::getEvents() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return std::vector<AlertEvent>(events_.begin(), events_.end());
}

void AlertManager::loadEvents(const std::vector<AlertEvent>& events) {
    std::lock_guard<std::mutex> lock(mtx_);
    events_.clear();
    for (const auto& ev : events) {
        events_.push_back(ev);
        if (events_.size() > kMaxEvents) events_.pop_front();
    }
}

void AlertManager::clearEvents() {
    std::lock_guard<std::mutex> lock(mtx_);
    events_.clear();
}

// ---------------------------------------------------------------------------
// Callback
// ---------------------------------------------------------------------------

void AlertManager::setCallback(AlertCallback cb) {
    std::lock_guard<std::mutex> lock(mtx_);
    callback_ = std::move(cb);
}

// ---------------------------------------------------------------------------
// extractMetric() — returns false when sensor/metric is unavailable
// ---------------------------------------------------------------------------

bool AlertManager::extractMetric(const MetricData& data, AlertMetric metric, float& outValue) {
    switch (metric) {
        case AlertMetric::CpuUsage:
            outValue = data.cpu.totalUsage;
            return true;

        case AlertMetric::MemoryUsage:
            outValue = data.memory.usagePercent;
            return true;

        case AlertMetric::SwapUsage:
            if (data.memory.swapTotal == 0) return false;
            outValue = data.memory.swapPercent;
            return true;

        case AlertMetric::DiskUsage: {
            if (data.disk.disks.empty()) return false;
            float maxUsage = 0.0f;
            for (const auto& d : data.disk.disks) {
                if (d.usagePercent > maxUsage) maxUsage = d.usagePercent;
            }
            outValue = maxUsage;
            return true;
        }

        case AlertMetric::GpuUsage: {
            float maxUtil = -1.0f;
            for (const auto& g : data.gpu.gpus) {
                if (g.utilization >= 0.0f && g.utilization > maxUtil)
                    maxUtil = g.utilization;
            }
            if (maxUtil < 0.0f) return false;
            outValue = maxUtil;
            return true;
        }

        case AlertMetric::CpuTemp:
            if (data.cpu.temperature < 0.0f) return false;
            outValue = data.cpu.temperature;
            return true;

        case AlertMetric::GpuTemp: {
            float maxTemp = -1.0f;
            for (const auto& g : data.gpu.gpus) {
                if (g.temperature >= 0.0f && g.temperature > maxTemp)
                    maxTemp = g.temperature;
            }
            if (maxTemp < 0.0f) return false;
            outValue = maxTemp;
            return true;
        }

        case AlertMetric::NetUpload:
            outValue = data.network.totalUploadRate;
            return true;

        case AlertMetric::NetDownload:
            outValue = data.network.totalDownloadRate;
            return true;

        case AlertMetric::BatteryLevel:
            if (!data.power.hasBattery || data.power.chargePercent < 0.0f)
                return false;
            outValue = data.power.chargePercent;
            return true;

        case AlertMetric::GpuMemUsage: {
            float maxMem = -1.0f;
            for (const auto& g : data.gpu.gpus) {
                if (g.memoryKnown && g.memoryTotal > 0 && g.memoryPercent > maxMem)
                    maxMem = g.memoryPercent;
            }
            if (maxMem < 0.0f) return false;
            outValue = maxMem;
            return true;
        }

        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// currentTimestamp()
// ---------------------------------------------------------------------------

std::string AlertManager::currentTimestamp() {
    auto now   = std::chrono::system_clock::now();
    auto timeT = std::chrono::system_clock::to_time_t(now);
    std::tm tmBuf{};
#ifdef _WIN32
    localtime_s(&tmBuf, &timeT);
#else
    localtime_r(&timeT, &tmBuf);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmBuf);
    return buf;
}
