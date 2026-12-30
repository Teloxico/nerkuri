/**
 * @file intelligence_engine.cpp
 * @brief Implementation of Bottleneck Advisor, Flight Recorder, Passive Leak Detector,
 *        Energy Attribution, and Statistical Anomaly Engine.
 */

#include "intelligence_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <unordered_set>

// ---------------------------------------------------------------------------
// Time-weighted exponential moving mean and variance, with a 60-second time constant.
// ---------------------------------------------------------------------------

void IntelligenceEngine::RunningStats::push(double x, Clock::time_point now) {
    if (!std::isfinite(x) || x < 0 || x > 100) return;
    if (!count || now < last) {
        first = last = now;
        mean = x;
        variance = 0;
        count = 1;
        return;
    }
    if (now == last) return;
    double seconds = std::chrono::duration<double>(now - last).count();
    double alpha = -std::expm1(-seconds / 60.0);
    double delta = x - mean;
    mean += alpha * delta;
    variance = (1.0 - alpha) * (variance + alpha * delta * delta);
    last = now;
    ++count;
}

std::string IntelligenceEngine::currentTimestamp() {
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

void IntelligenceEngine::setIncidentCallback(IncidentCallback cb) {
    std::lock_guard<std::mutex> lock(mtx_);
    incidentCb_ = std::move(cb);
}

void IntelligenceEngine::configureLeakDetector(int sampleEveryTicks, int minSamples, float minRateMBPerHr) {
    std::lock_guard<std::mutex> lock(mtx_);
    leakSampleEveryTicks_ = std::max(1, sampleEveryTicks);
    leakMinSamples_       = std::max(3, minSamples);
    leakMinRateMBPerHr_   = std::max(0.1f, minRateMBPerHr);
}

void IntelligenceEngine::loadIncidents(const std::vector<IncidentSnapshot>& incidents) {
    std::lock_guard<std::mutex> lock(mtx_);
    incidents_.clear();
    for (const auto& inc : incidents) {
        incidents_.push_back(inc);
        if (incidents_.size() >= kMaxIncidents) break;
    }
}

std::vector<IncidentSnapshot> IntelligenceEngine::getIncidents() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return std::vector<IncidentSnapshot>(incidents_.begin(), incidents_.end());
}

// ---------------------------------------------------------------------------
// Energy & Battery Drain Attribution
// ---------------------------------------------------------------------------

void IntelligenceEngine::computeEnergyAttribution(MetricData& data) {
    // Estimate total system active draw in Watts from battery discharge, GPU/CPU sensors, or TDP baseline
    float systemWatts = 15.0f;
    if (data.power.hasBattery && !data.power.charging && data.power.powerRateWatts < -0.5f) {
        systemWatts = std::fabs(data.power.powerRateWatts);
    } else {
        float measured = 0.0f;
        if (data.cpu.powerWatts > 0.0f) measured += data.cpu.powerWatts;
        for (const auto& g : data.gpu.gpus) {
            if (g.powerWatts > 0.0f) measured += g.powerWatts;
        }
        if (measured > 3.0f) systemWatts = measured + 8.0f;
    }

    double totalWeight = 0.0;
    std::vector<double> weights(data.process.processes.size(), 0.0);
    for (size_t i = 0; i < data.process.processes.size(); ++i) {
        const auto& p = data.process.processes[i];
        if (p.pid <= 0) continue;
        double ioMBs = static_cast<double>(std::max<int64_t>(0, p.readBytesPerSec) +
                                           std::max<int64_t>(0, p.writeBytesPerSec)) / (1024.0 * 1024.0);
        double w = static_cast<double>(p.cpuPercent) * 0.70
                 + std::max(0.0f, p.gpuPercent) * 0.25
                 + std::min(25.0, ioMBs * 1.5)       * 0.15;
        weights[i]   = w;
        totalWeight += w;
    }

    if (totalWeight > 0.05) {
        // Active variable power share attributable to running processes
        double activeWatts = std::max(2.0, static_cast<double>(systemWatts) * 0.80);
        for (size_t i = 0; i < data.process.processes.size(); ++i) {
            data.process.processes[i].energyImpact =
                static_cast<float>((weights[i] / totalWeight) * activeWatts);
        }
    }
}

// ---------------------------------------------------------------------------
// Live Bottleneck & Root-Cause Advisor ("Why is my PC slow?")
// ---------------------------------------------------------------------------

void IntelligenceEngine::detectBottlenecks(const MetricData& data,
                                           std::vector<BottleneckDiagnosis>& out) {
    auto findTopProc = [&](auto extractor) -> std::pair<std::string, int> {
        std::string bestName;
        int bestPid = 0;
        double bestVal = 0.0;
        for (const auto& p : data.process.processes) {
            if (p.pid <= 0) continue;
            double v = extractor(p);
            if (v > bestVal) {
                bestVal  = v;
                bestName = p.name;
                bestPid  = p.pid;
            }
        }
        return {bestName, bestPid};
    };

    // 1. Total CPU Saturation
    if (data.cpu.totalUsage >= 88.0f) {
        auto [pname, pid] = findTopProc([](const ProcessInfo& p) { return p.cpuPercent; });
        BottleneckDiagnosis b;
        b.severity       = (data.cpu.totalUsage >= 95.0f) ? "Critical" : "Warning";
        b.category       = "CPU";
        b.title          = "CPU Saturation";
        b.culpritProcess = pname;
        b.culpritPid     = pid;
        b.metricValue    = data.cpu.totalUsage;
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "All CPU cores heavily loaded (%.1f%%). Top consumer: %s (PID %d). "
                      "Consider lowering priority or pinning background tasks to E-cores.",
                      data.cpu.totalUsage, pname.empty() ? "Unknown" : pname.c_str(), pid);
        b.explanation = msg;
        out.push_back(std::move(b));
    }

    // 2. Single-Core Bottleneck (total CPU low, one logical core pegged)
    float maxCore = 0.0f;
    int maxCoreId = 0;
    for (const auto& c : data.cpu.cores) {
        if (c.usage > maxCore) { maxCore = c.usage; maxCoreId = c.id; }
    }
    if (data.cpu.totalUsage < 65.0f && maxCore >= 92.0f) {
        ++singleCoreStreak_;
    } else {
        singleCoreStreak_ = 0;
    }
    if (singleCoreStreak_ >= 2) {
        auto [pname, pid] = findTopProc([](const ProcessInfo& p) { return p.cpuPercent; });
        BottleneckDiagnosis b;
        b.severity       = "Warning";
        b.category       = "Single-Core";
        b.title          = "Single-Thread CPU Bottleneck";
        b.culpritProcess = pname;
        b.culpritPid     = pid;
        b.metricValue    = maxCore;
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "Core %d is pegged at %.0f%% while total CPU is only %.1f%% — workload is "
                      "single-thread limited (likely %s).",
                      maxCoreId, maxCore, data.cpu.totalUsage, pname.empty() ? "Unknown" : pname.c_str());
        b.explanation = msg;
        out.push_back(std::move(b));
    }

    // 3. DPC / Interrupt / Linux PSI CPU Stall
    if (data.cpu.dpcPercent >= 12.0f || data.cpu.irqPercent >= 12.0f) {
        BottleneckDiagnosis b;
        b.severity    = (data.cpu.dpcPercent >= 25.0f) ? "Critical" : "Warning";
        b.category    = "DPC/Kernel";
        b.title       = "High Kernel DPC / Interrupt Latency";
        b.metricValue = std::max(data.cpu.dpcPercent, data.cpu.irqPercent);
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "Kernel DPC (%.1f%%) / IRQ (%.1f%%) overhead is elevated — often caused by "
                      "network, audio, or GPU driver stalls.",
                      std::max(0.0f, data.cpu.dpcPercent), std::max(0.0f, data.cpu.irqPercent));
        b.explanation = msg;
        out.push_back(std::move(b));
    } else if (data.cpu.psiSomeAvg10 >= 15.0f) {
        BottleneckDiagnosis b;
        b.severity    = (data.cpu.psiSomeAvg10 >= 35.0f) ? "Critical" : "Warning";
        b.category    = "CPU";
        b.title       = "Linux PSI CPU Contention";
        b.metricValue = data.cpu.psiSomeAvg10;
        char msg[200];
        std::snprintf(msg, sizeof(msg),
                      "Tasks spent %.1f%% of the last 10s stalled waiting for CPU scheduling.",
                      data.cpu.psiSomeAvg10);
        b.explanation = msg;
        out.push_back(std::move(b));
    }

    // 4. Memory Pressure / Swap Thrashing
    if (data.memory.usagePercent >= 88.0f || data.memory.swapPercent >= 70.0f ||
        data.memory.psiSomeAvg10 >= 10.0f) {
        auto [pname, pid] = findTopProc([](const ProcessInfo& p) { return static_cast<double>(p.memoryBytes); });
        BottleneckDiagnosis b;
        b.severity       = (data.memory.usagePercent >= 94.0f || data.memory.swapPercent >= 85.0f) ? "Critical" : "Warning";
        b.category       = "Memory";
        b.title          = (data.memory.swapPercent >= 70.0f) ? "Memory Pressure & Swap Thrashing" : "High Memory Pressure";
        b.culpritProcess = pname;
        b.culpritPid     = pid;
        b.metricValue    = data.memory.usagePercent;
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "RAM is %.1f%% full (Swap %.1f%%). Largest consumer: %s (PID %d). "
                      "Closing unused tabs/apps will prevent paging stutters.",
                      data.memory.usagePercent, data.memory.swapPercent,
                      pname.empty() ? "Unknown" : pname.c_str(), pid);
        b.explanation = msg;
        out.push_back(std::move(b));
    }

    // 5. Storage Latency / Saturation
    float worstDiskLat  = -1.0f;
    float worstDiskUtil = -1.0f;
    std::string worstDiskName, busiestDisk;
    for (const auto& d : data.disk.disks) {
        if (d.avgLatencyMs > worstDiskLat) { worstDiskLat = d.avgLatencyMs; worstDiskName = d.device; }
        if (d.utilizationPct > worstDiskUtil) { worstDiskUtil = d.utilizationPct; busiestDisk = d.device; }
    }
    if (worstDiskLat >= 25.0f || worstDiskUtil >= 92.0f || data.disk.psiSomeAvg10 >= 15.0f) {
        auto [pname, pid] = findTopProc([](const ProcessInfo& p) {
            return static_cast<double>(std::max<int64_t>(0, p.readBytesPerSec) +
                                       std::max<int64_t>(0, p.writeBytesPerSec));
        });
        BottleneckDiagnosis b;
        b.severity       = (worstDiskLat >= 60.0f || worstDiskUtil >= 97.0f) ? "Critical" : "Warning";
        b.category       = "Storage";
        b.title          = "Disk I/O Bottleneck";
        b.culpritProcess = pname;
        b.culpritPid     = pid;
        b.metricValue = worstDiskLat >= 25.f ? worstDiskLat :
                        worstDiskUtil >= 92.f ? worstDiskUtil : data.disk.psiSomeAvg10;
        if (worstDiskLat >= 0) b.explanation += "Peak latency on " + worstDiskName +
            " (" + std::to_string(static_cast<int>(worstDiskLat)) + " ms). ";
        if (worstDiskUtil >= 0) b.explanation += "Peak utilization on " + busiestDisk +
            " (" + std::to_string(static_cast<int>(worstDiskUtil)) + "%). ";
        if (data.disk.psiSomeAvg10 >= 15.f) b.explanation += "Elevated I/O pressure. ";
        if (!pname.empty()) b.explanation += "Top process by overall I/O: " + pname + ".";
        out.push_back(std::move(b));
    }

    // 6. Thermal Throttling
    float maxTemp = data.cpu.temperature;
    std::string hotComp = "CPU";
    for (const auto& g : data.gpu.gpus) {
        if (g.temperature > maxTemp) { maxTemp = g.temperature; hotComp = g.name; }
    }
    if (maxTemp >= 85.0f) {
        BottleneckDiagnosis b;
        b.severity    = (maxTemp >= 93.0f) ? "Critical" : "Warning";
        b.category    = "Thermal";
        b.title       = "Thermal Headroom Critical";
        b.metricValue = maxTemp;
        char msg[220];
        std::snprintf(msg, sizeof(msg),
                      "%s reached %.0f C — hardware thermal throttling likely reducing boost clocks.",
                      hotComp.c_str(), maxTemp);
        b.explanation = msg;
        out.push_back(std::move(b));
    } else if (data.cpu.totalUsage > 70.0f && data.cpu.baseFrequency > 500.0f &&
               data.cpu.frequency > 100.0f && data.cpu.frequency < data.cpu.baseFrequency * 0.60f) {
        BottleneckDiagnosis b;
        b.severity    = "Warning";
        b.category    = "Thermal";
        b.title       = "CPU Power / Clock Throttling";
        b.metricValue = data.cpu.frequency;
        char msg[220];
        std::snprintf(msg, sizeof(msg),
                      "CPU running at %.0f MHz (<60%% of %.0f MHz base) under %.0f%% load — "
                      "check power plan, AC adapter, or cooling.",
                      data.cpu.frequency, data.cpu.baseFrequency, data.cpu.totalUsage);
        b.explanation = msg;
        out.push_back(std::move(b));
    }

    // 7. GPU / VRAM Saturation
    for (const auto& g : data.gpu.gpus) {
        if (g.utilization >= 96.0f || (g.memoryTotal > 512ULL * 1024 * 1024 && g.memoryPercent >= 92.0f)) {
            auto [pname, pid] = findTopProc([](const ProcessInfo& p) {
                return p.gpuPercent * 1000.0 + static_cast<double>(p.gpuMemoryBytes) / 1e6;
            });
            BottleneckDiagnosis b;
            b.severity       = (g.memoryPercent >= 96.0f) ? "Critical" : "Warning";
            b.category       = "GPU";
            b.title          = (g.memoryPercent >= 92.0f) ? "GPU VRAM Nearly Exhausted" : "GPU Compute Saturation";
            b.culpritProcess = pname;
            b.culpritPid     = pid;
            b.metricValue    = std::max(g.utilization, g.memoryPercent);
            b.explanation = g.name + ".";
            if (g.utilization >= 0) b.explanation += " Load " + std::to_string(int(g.utilization)) + "%.";
            if (g.memoryKnown && g.memoryTotal) b.explanation += " Memory " + std::to_string(int(g.memoryPercent)) + "%.";
            if (!pname.empty()) b.explanation += " Top GPU process overall: " + pname + ".";
            out.push_back(std::move(b));
            break;
        }
    }

    // 8. Network Quality / Latency Degradation
    const auto& nq = data.network.quality;
    if (nq.enabled && nq.samplesSent >= 3) {
        if (nq.packetLossPct >= 5.0f || nq.rttMs >= 160.0f || nq.jitterMs >= 45.0f) {
            BottleneckDiagnosis b;
            b.severity    = (nq.packetLossPct >= 20.0f || !nq.reachable) ? "Critical" : "Warning";
            b.category    = "Network";
            b.title       = !nq.reachable ? "Probe Target Unavailable" : "Slow or Failing TCP Probes";
            b.metricValue = (nq.packetLossPct >= 5.0f) ? nq.packetLossPct : nq.rttMs;
            auto latency = [](float value) {
                return value >= 0 ? std::to_string(static_cast<int>(value)) + " ms" : std::string("n/a");
            };
            char rate[32];
            std::snprintf(rate,sizeof(rate),"%.1f%%",nq.packetLossPct);
            b.explanation = "TCP probe to " + nq.targetHost + ", connect " + latency(nq.rttMs) +
                ", jitter " + latency(nq.jitterMs) + ", failed attempts " + rate +
                ", gateway " + latency(nq.gatewayRttMs) + ". Other destinations may still work.";
            out.push_back(std::move(b));
        }
    }

    // Score before learning the sample. A noise floor avoids overreacting to quiet baselines.
    if (cpuStats_.count >= 30 && sampleTime_ - cpuStats_.first >= std::chrono::seconds(30)) {
        double sd = std::sqrt(cpuStats_.variance);
        if (data.cpu.totalUsage > cpuStats_.mean + 3.0 * std::max(3.0, sd) && data.cpu.totalUsage >= 45.0f) {
            auto [pname, pid] = findTopProc([](const ProcessInfo& p) { return p.cpuPercent; });
            BottleneckDiagnosis b;
            b.severity       = "Info";
            b.category       = "Anomaly";
            b.title          = "Unusual CPU Spike (>3 sigma baseline)";
            b.culpritProcess = pname;
            b.culpritPid     = pid;
            b.metricValue    = data.cpu.totalUsage;
            char msg[220];
            std::snprintf(msg, sizeof(msg),
                          "CPU jumped to %.1f%% vs normal baseline %.1f%% (+/- %.1f%%). Driven by %s.",
                          data.cpu.totalUsage, cpuStats_.mean, sd,
                          pname.empty() ? "Unknown" : pname.c_str());
            b.explanation = msg;
            out.push_back(std::move(b));
        }
    }
    cpuStats_.push(data.cpu.totalUsage, sampleTime_);
}

// ---------------------------------------------------------------------------
// Passive Memory & Handle/FD Leak Detector (Online OLS Regression)
// ---------------------------------------------------------------------------

bool IntelligenceEngine::fitLinearRegression(const std::deque<LeakSeries::Point>& pts,
                                             bool useHandles,
                                             float& outSlopePerHr,
                                             float& outR2) {
    const size_t n = pts.size();
    if (n < 3) return false;

    double sumX = 0.0, sumY = 0.0;
    for (const auto& p : pts) {
        sumX += p.minutes;
        sumY += useHandles ? static_cast<double>(p.handles) : static_cast<double>(p.memMB);
    }
    double meanX = sumX / static_cast<double>(n);
    double meanY = sumY / static_cast<double>(n);

    double sxx = 0.0, syy = 0.0, sxy = 0.0;
    for (const auto& p : pts) {
        double dx = p.minutes - meanX;
        double dy = (useHandles ? static_cast<double>(p.handles) : static_cast<double>(p.memMB)) - meanY;
        sxx += dx * dx;
        syy += dy * dy;
        sxy += dx * dy;
    }
    if (sxx <= 1e-9 || syy <= 1e-9) return false;

    double slopePerMin = sxy / sxx;
    double r = sxy / std::sqrt(sxx * syy);
    outSlopePerHr = static_cast<float>(slopePerMin * 60.0);
    outR2         = static_cast<float>(r * r);
    return true;
}

void IntelligenceEngine::updateLeakDetector(MetricData& data, std::vector<LeakReport>& outLeaks) {
    ++tickCount_;
    bool shouldSample = (tickCount_ % leakSampleEveryTicks_ == 0) || (tickCount_ == 1);

    const double elapsedMin = std::chrono::duration<double>(sampleTime_.time_since_epoch()).count() / 60.0;

    // A PID can be reused between two leak samples, even by a program of the same name.
    std::unordered_set<int> alivePids;
    for (auto& p : data.process.processes) {
        p.leakSuspected = false;
        p.leakRateMBPerHr = 0;
        if (p.pid <= 4) continue;
        auto it = leakHistory_.find(p.pid);
        if (it != leakHistory_.end() && (it->second.startTime != p.startTime || it->second.name != p.name))
            leakHistory_.erase(it);
        alivePids.insert(p.pid);
        if (!shouldSample) continue;
        uint64_t bytes = p.privateMemoryBytes > 0 ? p.privateMemoryBytes : p.memoryBytes;
        float mb = static_cast<float>(bytes) / (1024.0f * 1024.0f);
        if (mb < 25.0f && p.handles < 100) {
            leakHistory_.erase(p.pid);
            continue;
        }

        auto& series = leakHistory_[p.pid];
        series.startTime = p.startTime;
        series.name = p.name;
        series.points.push_back({elapsedMin, mb, p.handles});
        if (series.points.size() > 120) series.points.pop_front();
    }
    for (auto it = leakHistory_.begin(); it != leakHistory_.end(); ) {
        if (!alivePids.count(it->first)) it = leakHistory_.erase(it);
        else ++it;
    }

    float availMB = static_cast<float>(data.memory.availableBytes) / (1024.0f * 1024.0f);
    std::unordered_map<int, float> leakingPidRates;

    for (const auto& [pid, series] : leakHistory_) {
        if (static_cast<int>(series.points.size()) < leakMinSamples_) continue;

        const auto& first = series.points.front();
        const auto& last  = series.points.back();
        float spanMin = static_cast<float>(last.minutes - first.minutes);
        if (spanMin <= 0.001f) continue;

        // Check staircase vs sawtooth: count drops > 3% of range
        int drops = 0;
        for (size_t i = 1; i < series.points.size(); ++i) {
            if (series.points[i].memMB < series.points[i - 1].memMB - 2.0f) ++drops;
        }
        float dropFraction = static_cast<float>(drops) / static_cast<float>(series.points.size());

        float memRateHr = 0.0f, memR2 = 0.0f;
        bool memFit = fitLinearRegression(series.points, false, memRateHr, memR2);
        bool memLeak = memFit &&
                       (memRateHr >= leakMinRateMBPerHr_) &&
                       (memR2 >= 0.85f) &&
                       ((last.memMB - first.memMB) >= 8.0f) &&
                       (dropFraction < 0.25f);

        float hRateHr = 0.0f, hR2 = 0.0f;
        bool hFit = fitLinearRegression(series.points, true, hRateHr, hR2);
        bool handleLeak = hFit &&
                          (hRateHr >= 60.0f) &&
                          (hR2 >= 0.85f) &&
                          ((last.handles - first.handles) >= 25);

        if (memLeak || handleLeak) {
            LeakReport rep;
            rep.pid               = pid;
            rep.processName       = series.name;
            rep.startMB           = first.memMB;
            rep.currentMB         = last.memMB;
            rep.rateMBPerHour     = memLeak ? memRateHr : 0.0f;
            rep.rSquared          = memLeak ? memR2 : hR2;
            rep.observedMinutes   = spanMin;
            rep.handleGrowthPerHr = handleLeak ? hRateHr : 0.0f;
            rep.isHandleLeak      = handleLeak;
            if (memLeak && availMB > 0.0f && memRateHr > 0.1f) {
                rep.estHoursToOom = availMB / memRateHr;
            }
            outLeaks.push_back(std::move(rep));
            if (memLeak) leakingPidRates[pid] = memRateHr;
        }
    }

    std::sort(outLeaks.begin(), outLeaks.end(),
              [](const LeakReport& a, const LeakReport& b) { return a.rateMBPerHour > b.rateMBPerHour; });

    // Annotate live ProcessInfo entries
    for (auto& p : data.process.processes) {
        auto it = leakingPidRates.find(p.pid);
        if (it != leakingPidRates.end()) {
            p.leakSuspected   = true;
            p.leakRateMBPerHr = it->second;
        }
    }
}

// ---------------------------------------------------------------------------
// Black-Box Flight Recorder (Automatic & Manual Pre/Post Spike Snapshots)
// ---------------------------------------------------------------------------

FlightFrame IntelligenceEngine::makeFlightFrame(const MetricData& data, float relSec) {
    FlightFrame f;
    f.relSec      = relSec;
    f.cpuUsage    = data.cpu.totalUsage;
    f.memUsage    = data.memory.usagePercent;
    const bool disk = data.disk.hasRates();
    f.diskReadMBs = disk ? data.disk.totalReadRate  / (1024.0f * 1024.0f) : -1;
    f.diskWriteMBs= disk ? data.disk.totalWriteRate / (1024.0f * 1024.0f) : -1;
    f.netDownMBs  = data.network.totalDownloadRate / (1024.0f * 1024.0f);
    f.tempC       = data.cpu.temperature;

    for (const auto& c : data.cpu.cores)
        if (c.usage > f.maxCoreUse) f.maxCoreUse = c.usage;
    for (const auto& d : data.disk.disks)
        if (d.avgLatencyMs > f.diskLatMs) f.diskLatMs = d.avgLatencyMs;
    if (!data.gpu.gpus.empty()) {
        f.gpuUsage = data.gpu.gpus[0].utilization;
        if (f.tempC < 0.0f) f.tempC = data.gpu.gpus[0].temperature;
    }

    for (const auto& p : data.process.processes) {
        if (p.pid > 0 && p.cpuPercent > f.topCpuPct) {
            f.topCpuPct  = p.cpuPercent;
            f.topCpuProc = p.name;
        }
    }
    return f;
}

static void appendFrame(IncidentSnapshot& snapshot, FlightFrame frame, float offset) {
    frame.relSec = offset;
    snapshot.peakCpu       = std::max(snapshot.peakCpu, frame.cpuUsage);
    snapshot.peakMem       = std::max(snapshot.peakMem, frame.memUsage);
    snapshot.peakDiskLatMs = std::max(snapshot.peakDiskLatMs, frame.diskLatMs);
    snapshot.peakTempC     = std::max(snapshot.peakTempC, frame.tempC);
    snapshot.frames.push_back(std::move(frame));
}

void IntelligenceEngine::freezeHistory(IncidentSnapshot& snapshot, Clock::time_point trigger) const {
    for (const auto& item : ringBuffer_)
        appendFrame(snapshot, item.frame, std::chrono::duration<float>(item.time - trigger).count());
}

void IntelligenceEngine::finishIncident(std::vector<IncidentSnapshot>& completed) {
    if (!pending_.active) return;
    pending_.active = false;
    incidents_.push_front(std::move(pending_.snapshot));
    while (incidents_.size() > kMaxIncidents) incidents_.pop_back();
    completed.push_back(incidents_.front());
}

void IntelligenceEngine::resetTiming() {
    std::vector<IncidentSnapshot> completed;
    IncidentCallback callback;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        callback = incidentCb_;
        finishIncident(completed);
        ringBuffer_.clear();
        leakHistory_.clear();
        cpuStats_ = {};
        tickCount_ = 0;
        singleCoreStreak_ = 0;
        prevUsedMemBytes_ = 0;
        hasAutoIncident_ = false;
    }
    if (callback) {
        for (const auto& incident : completed) callback(incident);
    }
}

void IntelligenceEngine::updateFlightRecorder(const MetricData& data,
                                              const std::vector<BottleneckDiagnosis>& bottlenecks,
                                              std::vector<IncidentSnapshot>& completedOut) {
    const auto now = sampleTime_;
    const double dt = ringBuffer_.empty() ? 0.0 :
        std::chrono::duration<double>(now - ringBuffer_.back().time).count();
    const auto priorMemory = prevUsedMemBytes_;
    prevUsedMemBytes_ = data.memory.usedBytes;
    ringBuffer_.push_back({now, makeFlightFrame(data, 0.0f)});
    while (ringBuffer_.size() > kMaxFrames || now - ringBuffer_.front().time > kPreWindow)
        ringBuffer_.pop_front();

    if (pending_.active) {
        const auto elapsed = now - pending_.trigger;
        if (elapsed <= kPostWindow && pending_.snapshot.frames.size() < kMaxFrames)
            appendFrame(pending_.snapshot, ringBuffer_.back().frame,
                        std::chrono::duration<float>(elapsed).count());

        if (elapsed < kPostWindow) return;
        finishIncident(completedOut);
    }

    if (hasAutoIncident_ && now - lastAutoIncident_ < std::chrono::seconds(45)) return;

    std::string triggerCat;
    std::string triggerSummary;
    std::string culprit;
    int culpritPid = 0;

    for (const auto& b : bottlenecks) {
        if (b.severity == "Critical") {
            triggerCat     = b.category + " Spike";
            triggerSummary = b.title + " — " + b.explanation;
            culprit        = b.culpritProcess;
            culpritPid     = b.culpritPid;
            break;
        }
    }

    // Normalize memory growth by elapsed time, including changes in sample rate.
    if (triggerCat.empty() && priorMemory > 0 && data.memory.usedBytes > priorMemory && dt > 0 &&
        static_cast<double>(data.memory.usedBytes - priorMemory) > 768.0 * 1024 * 1024 * dt) {
        triggerCat     = "RAM Surge";
        triggerSummary = "Memory grew faster than 768 MiB/s. Top consumer: " +
                         data.memory.topProcessName;
        culprit        = data.memory.topProcessName;
    }

    if (!triggerCat.empty()) {
        hasAutoIncident_  = true;
        lastAutoIncident_ = now;

        pending_.active             = true;
        pending_.trigger = now;
        pending_.snapshot           = IncidentSnapshot{};
        pending_.snapshot.timestamp       = currentTimestamp();
        pending_.snapshot.triggerCategory = triggerCat;
        pending_.snapshot.summary         = triggerSummary;
        pending_.snapshot.culpritProcess  = culprit;
        pending_.snapshot.culpritPid      = culpritPid;

        freezeHistory(pending_.snapshot, now);
    }
}

IncidentSnapshot IntelligenceEngine::captureManualIncident(const MetricData& data,
                                                           const std::string& reason) {
    IncidentSnapshot snap;
    IncidentCallback cbCopy;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        cbCopy = incidentCb_;

        snap.timestamp       = currentTimestamp();
        snap.triggerCategory = "Manual";
        snap.summary         = reason;

        float bestCpu = 0.0f;
        for (const auto& p : data.process.processes) {
            if (p.pid > 0 && p.cpuPercent > bestCpu) {
                bestCpu             = p.cpuPercent;
                snap.culpritProcess = p.name;
                snap.culpritPid     = p.pid;
            }
        }

        freezeHistory(snap, sampleTime_);
        if (snap.frames.empty()) appendFrame(snap, makeFlightFrame(data, 0.0f), 0.0f);

        incidents_.push_front(snap);
        while (incidents_.size() > kMaxIncidents) incidents_.pop_back();
    }

    if (cbCopy) cbCopy(snap);
    return snap;
}

void IntelligenceEngine::notifyAlertFired(const AlertEvent& ev) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (pending_.active) return;

    pending_.active             = true;
    pending_.trigger = ringBuffer_.empty() ? Clock::now() : sampleTime_;
    pending_.snapshot           = IncidentSnapshot{};
    pending_.snapshot.timestamp       = ev.timestamp.empty() ? currentTimestamp() : ev.timestamp;
    pending_.snapshot.triggerCategory = "Alert: " + ev.ruleName;
    pending_.snapshot.summary         = ev.message;

    freezeHistory(pending_.snapshot, pending_.trigger);
}

// ---------------------------------------------------------------------------
// Master analyze() entry point
// ---------------------------------------------------------------------------

void IntelligenceEngine::analyze(MetricData& data, Clock::time_point now) {
    std::vector<IncidentSnapshot> completed;
    IncidentCallback cbCopy;

    computeEnergyAttribution(data);

    {
        std::lock_guard<std::mutex> lock(mtx_);
        cbCopy = incidentCb_;

        sampleTime_ = now;
        data.diagnostics.bottlenecks.clear();
        data.diagnostics.leaks.clear();

        detectBottlenecks(data, data.diagnostics.bottlenecks);
        updateLeakDetector(data, data.diagnostics.leaks);
        updateFlightRecorder(data, data.diagnostics.bottlenecks, completed);

        data.diagnostics.incidents.assign(incidents_.begin(), incidents_.end());

        // Compute 0-100 overall System Health Score
        int score = 100;
        for (const auto& b : data.diagnostics.bottlenecks) {
            if      (b.severity == "Critical") score -= 25;
            else if (b.severity == "Warning")  score -= 12;
            else                               score -= 4;
        }
        score -= static_cast<int>(std::min<size_t>(3, data.diagnostics.leaks.size())) * 8;
        for (const auto& sf : data.diagnostics.securityFindings) {
            if      (sf.severity == "High")   score -= 15;
            else if (sf.severity == "Medium") score -= 5;
        }
        if (data.power.hasBattery && data.power.wearPercent > 40.0f) score -= 5;

        data.diagnostics.healthScore = std::clamp(score, 0, 100);
        if      (data.diagnostics.healthScore >= 85) data.diagnostics.healthLabel = "Optimal";
        else if (data.diagnostics.healthScore >= 65) data.diagnostics.healthLabel = "Fair";
        else if (data.diagnostics.healthScore >= 40) data.diagnostics.healthLabel = "Degraded";
        else                                         data.diagnostics.healthLabel = "Critical";
    }

    if (cbCopy) {
        for (const auto& inc : completed) cbCopy(inc);
    }
}
