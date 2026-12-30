/**
 * @file alert_manager.h
 * @brief Thread-safe, deadlock-free rule-based alert engine.
 *
 * AlertManager maintains a set of AlertRules. On each tick the caller
 * invokes evaluate() with the latest MetricData. If a metric breaches
 * its threshold for the configured sustained duration, an AlertEvent is
 * recorded and an optional callback is invoked OUTSIDE the internal mutex
 * (preventing re-entrancy deadlocks).
 */

#pragma once

#include "../metrics.h"

#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class AlertManager {
public:
    AlertManager();

    // ---- Rule CRUD ----------------------------------------------------------

    /**
     * @brief Add a new alert rule.
     * @return The auto-assigned unique rule id.
     */
    int addRule(const AlertRule& rule);

    /**
     * @brief Remove a rule by its id.
     */
    void removeRule(int id);

    /**
     * @brief Enable or disable an existing rule without losing its configuration.
     */
    void setRuleEnabled(int id, bool enabled);

    /**
     * @brief Replace an existing rule (matched by id) with updated values.
     *
     * Changing the condition or disabling a rule resets its sustain timer.
     */
    void updateRule(const AlertRule& rule);

    /**
     * @brief Replace all rules (e.g. when restoring persisted rules from SQLite).
     */
    void loadRules(const std::vector<AlertRule>& rules);

    /**
     * @brief Return a copy of all rules (including runtime state).
     */
    std::vector<AlertRule> getRules() const;

    // ---- Evaluation ---------------------------------------------------------

    /**
     * @brief Check all enabled rules against the latest metrics.
     *
     * Unavailable sentinel readings (e.g. -1.0 for missing temperature or GPU
     * sensors) are safely ignored rather than causing false triggers.
     */
    using Clock = std::chrono::steady_clock;
    void evaluate(const MetricData& data, Clock::time_point now = Clock::now());

    /// @brief Interrupt ongoing breaches on a sampling gap without clearing events.
    void resetTiming();

    // ---- Event log ----------------------------------------------------------

    /**
     * @brief Return a copy of the alert event history (most recent last).
     */
    std::vector<AlertEvent> getEvents() const;

    /**
     * @brief Seed event history (e.g. from SQLite on startup).
     */
    void loadEvents(const std::vector<AlertEvent>& events);

    /**
     * @brief Clear the in-memory event history.
     */
    void clearEvents();

    // ---- Callback -----------------------------------------------------------

    using AlertCallback = std::function<void(const AlertEvent&)>;

    /**
     * @brief Register a callback invoked each time an alert fires.
     *
     * The callback is always called WITHOUT holding AlertManager's internal
     * mutex, so calling AlertManager methods inside the callback is safe.
     */
    void setCallback(AlertCallback cb);

    // ---- Helpers ------------------------------------------------------------

    /// @brief Human-readable name for an AlertMetric.
    static const char* metricName(AlertMetric metric);

    /// @brief Display unit suffix for an AlertMetric ("%", "C", "B/s").
    static const char* metricUnit(AlertMetric metric);

private:
    mutable std::mutex mtx_;

    std::vector<AlertRule> rules_;
    std::unordered_map<int, Clock::time_point> breachStarted_;
    std::deque<AlertEvent> events_;    ///< Capped at kMaxEvents entries (O(1) eviction).
    AlertCallback          callback_;
    int                    nextId_ = 1;

    static constexpr size_t kMaxEvents = 1000;

    /// @brief Extract value and report whether the metric is currently available.
    static bool extractMetric(const MetricData& data, AlertMetric metric, float& outValue);

    /// @brief Strip control chars and bound length of a rule name.
    static std::string sanitizeName(const std::string& name);

    /// @brief Return current local wall-clock time as YYYY-MM-DD HH:MM:SS.
    static std::string currentTimestamp();
};
