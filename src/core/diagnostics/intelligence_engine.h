/**
 * @file intelligence_engine.h
 * @brief Live Bottleneck Advisor, Black-Box Flight Recorder, Passive Memory/Handle
 *        Leak Detector, Energy Attribution, and Time-Decayed 3-Sigma Anomaly Engine.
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

class IntelligenceEngine {
public:
    using Clock = std::chrono::steady_clock;

    /// @brief Analyze one tick of telemetry, enriching `data.process.processes`
    ///        (energyImpact, leakSuspected) and populating `data.diagnostics`.
    void analyze(MetricData& data, Clock::time_point now = Clock::now());

    /// @brief Seal any partial incident, then start fresh time series after a sampling gap.
    void resetTiming();

    /// @brief Immediately capture a manual Flight Recorder incident snapshot.
    IncidentSnapshot captureManualIncident(const MetricData& data,
                                           const std::string& reason = "Manual Snapshot");

    /// @brief Trigger a Flight Recorder capture from an external alert event.
    void notifyAlertFired(const AlertEvent& ev);

    /// @brief Seed persisted incidents loaded from SQLite on startup.
    void loadIncidents(const std::vector<IncidentSnapshot>& incidents);

    /// @brief Register callback invoked (outside lock) whenever an IncidentSnapshot completes.
    using IncidentCallback = std::function<void(const IncidentSnapshot&)>;
    void setIncidentCallback(IncidentCallback cb);

    /// @brief Configure leak detector sampling & threshold parameters (useful for testing).
    void configureLeakDetector(int sampleEveryTicks, int minSamples, float minRateMBPerHr);

    /// @brief Thread-safe copy of recorded incidents (newest first).
    std::vector<IncidentSnapshot> getIncidents() const;

private:
    struct RunningStats {
        uint64_t count = 0;
        double   mean  = 0.0;
        double   variance = 0.0;
        Clock::time_point first{};
        Clock::time_point last{};

        void push(double x, Clock::time_point now);
    };

    struct LeakSeries {
        uint64_t startTime = 0;
        std::string name;
        struct Point {
            double minutes;
            float  memMB;
            int    handles;
        };
        std::deque<Point> points;
    };

    struct PendingIncident {
        bool             active = false;
        Clock::time_point trigger{};
        IncidentSnapshot snapshot;
    };

    struct TimedFrame {
        Clock::time_point time;
        FlightFrame frame;
    };

    void freezeHistory(IncidentSnapshot& snapshot, Clock::time_point trigger) const;
    void finishIncident(std::vector<IncidentSnapshot>& completed);
    void computeEnergyAttribution(MetricData& data);
    void detectBottlenecks(const MetricData& data, std::vector<BottleneckDiagnosis>& out);
    void updateLeakDetector(MetricData& data, std::vector<LeakReport>& outLeaks);
    void updateFlightRecorder(const MetricData& data,
                              const std::vector<BottleneckDiagnosis>& bottlenecks,
                              std::vector<IncidentSnapshot>& completedOut);

    static bool fitLinearRegression(const std::deque<LeakSeries::Point>& pts,
                                    bool useHandles,
                                    float& outSlopePerHr,
                                    float& outR2);
    static FlightFrame makeFlightFrame(const MetricData& data, float relSec);
    static std::string currentTimestamp();

    mutable std::mutex mtx_;

    Clock::time_point sampleTime_{};
    RunningStats cpuStats_;
    int          singleCoreStreak_ = 0;

    static constexpr std::chrono::seconds kPreWindow{45};
    static constexpr std::chrono::seconds kPostWindow{15};
    // A separate memory bound also protects callers sampling faster than the GUI's 4 Hz.
    static constexpr size_t kMaxFrames = 256;
    static constexpr size_t kMaxIncidents = 50;
    std::deque<TimedFrame>        ringBuffer_;
    PendingIncident               pending_;
    std::deque<IncidentSnapshot>  incidents_;
    IncidentCallback              incidentCb_;
    std::chrono::steady_clock::time_point lastAutoIncident_;
    bool                          hasAutoIncident_ = false;
    uint64_t                      prevUsedMemBytes_ = 0;

    // Passive Memory & Handle Leak Detector
    std::unordered_map<int, LeakSeries> leakHistory_;
    int   leakSampleEveryTicks_ = 10;
    int   leakMinSamples_       = 8;
    float leakMinRateMBPerHr_   = 20.0f;
    uint64_t tickCount_         = 0;
};
