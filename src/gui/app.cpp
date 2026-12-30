/**
 * @file app.cpp
 * @brief Native ImGui + ImPlot Nerkuri UI & collector.
 */

#include "app.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace {

int RateFormatter(double value, char* buf, int size, void*) {
    const char* units[] = {"B/s", "KiB/s", "MiB/s", "GiB/s"};
    double v = value < 0 ? -value : value;
    int u = 0;
    while (v >= 1024.0 && u < 3) { v /= 1024.0; ++u; }
    if (value < 0) v = -v;
    std::snprintf(buf, static_cast<size_t>(size), "%.1f %s", v, units[u]);
    return static_cast<int>(std::strlen(buf));
}

const char* winPriorityLabel(int pri) {
#if RM_PLATFORM_WINDOWS
    switch (pri) {
        case -2: return "Idle";
        case -1: return "Below Normal";
        case  0: return "Normal";
        case  1: return "Above Normal";
        case  2: return "High";
        case  3: return "Realtime";
        default: return "Normal";
    }
#else
    static char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", pri);
    return buf;
#endif
}

} // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

App::App(rm::recorder::HistoryPlan plan,std::unique_ptr<rm::recorder::HistorySink> sink,
         std::vector<rm::recorder::HistoryRow> archive,bool unlocked,bool noSnapshots)
    : plan_(plan), sink_(std::move(sink)), archive_(std::move(archive)),
      unlocked_(unlocked), historyView_(unlocked), trafficEnabled_(plan.traffic), db_(":memory:") {
    if (noSnapshots) dbEnabled_.store(false);
    if (unlocked_) requestedTab_=11;
}

bool App::historyFailed() const { return sessionError_.load() || (sink_ && sink_->failed()); }

App::~App() {
    shutdown();
}

bool App::containsCaseInsensitive(const std::string& haystack, const char* needle) {
    if (!needle || !needle[0]) return true;
    size_t nLen = std::strlen(needle);
    if (nLen > haystack.size()) return false;
    for (size_t i = 0; i + nLen <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < nLen; ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Background Collector Thread
// ---------------------------------------------------------------------------

void App::togglePause() {
    const bool pause = !paused_.load();
    paused_.store(pause);
    ++samplingEpoch_;
    sampleClock_.interrupt();
    // Resuming monitoring does not implicitly grant consent for new probes.
    if (pause) {
        netProbe_.setEnabled(false);
        hNetRtt_.Erase();
        breakAfterPause_ = true;
    }
}

void App::captureNow() {
    auto inc = intel_.captureManualIncident(uiData_, "Manual Snapshot");
    uiData_.diagnostics.incidents = intel_.getIncidents();
    selectedIncidentIdx_ = 0;
    std::snprintf(reportStatus_, sizeof(reportStatus_),
                  "Captured %d-frame incident.", (int)inc.frames.size());
}

void App::collectorLoop(std::stop_token stop) {
    using clock = std::chrono::steady_clock;

    std::stop_callback interrupt(stop, [this] { sampleClock_.interrupt(); });
    auto epoch = samplingEpoch_.load();
#ifdef _WIN32
    uint64_t pollEpoch = 0;
    gpuSampler_ = std::make_unique<rm::GpuSampler>(gpu_.get());
    auto& sampler = *gpuSampler_;
    rm::GpuBatch batch;
    rm::SensorBatch sensorBatch;
    rm::DiskBatch diskBatch;
    clock::time_point lastSensorStart{}, lastDiskStart{}, nextDeadline{};
    GpuSnapshot lastGpu;
    uint64_t recordedGpu = 0;
#endif
    auto doUpdate = [&]() {
        if (cpu_)     cpu_->update();
        if (memory_)  memory_->update();
        if (network_) {
            network_->setAdapterDetailsEnabled(networkVisible_.load(std::memory_order_relaxed) ||
                                                netProbe_.isEnabled());
            network_->update();
        }
#ifdef _WIN32
        // Only consume a complete result. Enumerate processes after this
        // handoff so PID reuse during driver calls can be rejected.
        if (!batch.adapters.sequence) batch = sampler.take(pollEpoch);
#else
        if (disk_)    disk_->update();
        if (gpu_)     gpu_->update();
#endif
        if (process_) process_->update();
#ifdef _WIN32
        // A fast storage read can complete inside this tick. Arm the
        // following deadline here as well, otherwise every later query
        // starts on the tick and the periodic temperature read can miss it.
        if (!diskBatch.snapshot.sequence) diskBatch = diskSampler_->request(pollEpoch, nextDeadline);
        if (!sensorBatch.sensors.sequence) sensorBatch = sensorSampler_->take(pollEpoch);
#else
        if (sensors_) sensors_->update();
#endif
        sysInfo_.update();
    };


    unsigned tickCounter = 0;
    auto nextHistory=clock::now();
    bool firstHistory=true;
    auto last = clock::now();
    auto deadline = last;
    bool paused = false;
    while (running_.load() && !stop.stop_requested()) {
        auto t0 = clock::now();

        const auto generation = samplingEpoch_.load();
        const bool isPaused=paused_.load();
        const int interval = std::clamp(sampleIntervalMs_.load(), 250, 10000);
        if (network_) network_->setTrafficEnabled(!isPaused && trafficEnabled_.load());
        if (generation != epoch || isPaused!=paused ||
            t0-last > std::chrono::milliseconds(3*interval+1000)) {
            epoch = generation;
            deadline = t0;
#ifdef _WIN32
            ++pollEpoch;
            sampler.invalidate();
            sensorSampler_->invalidate();
            diskSampler_->invalidate();
            lastDiskStart = {};
            lastSensorStart = {};
            lastGpu = {};
#endif
            firstHistory=true;
            nextHistory=t0;
            alerts_.resetTiming();
            intel_.resetTiming();
            automator_.resetTiming();
            if (process_) automator_.restorePriorities(*process_);
        }
        last=t0;
        paused=isPaused;
        if (!isPaused) {
#ifdef _WIN32
            nextDeadline = deadline + std::chrono::milliseconds(interval);
            batch = sampler.request(pollEpoch, nextDeadline);
            sensorBatch = sensorSampler_->request(pollEpoch, nextDeadline);
            diskBatch = diskSampler_->request(pollEpoch, nextDeadline);
#endif
            doUpdate();

            MetricData md;
            md.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch()).count();
            if (cpu_)     md.cpu     = cpu_->snapshot();
            if (memory_)  md.memory  = memory_->snapshot();
            if (network_) md.network = network_->snapshot();
#ifndef _WIN32
            if (disk_)    md.disk    = disk_->snapshot();
            if (gpu_)     md.gpu     = gpu_->snapshot();
            if (sensors_) {
                md.power   = sensors_->powerSnapshot();
                md.sensors = sensors_->sensorsSnapshot();
            }
#endif
            if (process_) {
                md.process = process_->snapshot();
                Memory::rankProcesses(md.memory,md.process);
            }

#ifdef _WIN32
            // Keep the latest poll for a slower encrypted writer. Only a
            // fresh result belongs in analysis or a session snapshot.
            const auto oldest = clock::now() - std::chrono::milliseconds(std::max(1000, 3*interval));
            std::move(sensorBatch).publish(md, oldest, lastSensorStart);
            diskBatch.snapshot.warmup = lastDiskStart == clock::time_point{};
            if (rm::readyForSample(diskBatch.snapshot, md.disk, oldest, lastDiskStart))
                md.disk = std::move(diskBatch.snapshot);
            const bool expired = lastGpu.sequence && lastGpu.started < oldest;
            if (expired) lastGpu = {};
            if (batch.adapters.sequence && batch.adapters.started < oldest) batch = {};
            if (gpu_) batch.mergeWindowsOwners(md.process);
            md.gpu = std::move(batch.adapters);
            if (md.gpu.sequence) lastGpu = md.gpu;
            else if (expired) md.gpu.pending = false; // break sustained GPU alerts
            if (samplingEpoch_.load() != epoch) continue;
#endif
            // Populate primary GPU model into SystemInfo once detected
            if (!md.gpu.gpus.empty() && !md.gpu.gpus[0].name.empty()) {
                sysInfo_.setGpuModel(md.gpu.gpus[0].name);
            }
#ifndef _WIN32
            // Merge per-process GPU utilization % and dedicated VRAM bytes
            if (gpu_) {
                auto pgpu = gpu_->perProcessGpu();
                if (!pgpu.empty()) {
                    for (auto& p : md.process.processes) {
                        auto it = pgpu.find(p.pid);
                        if (it != pgpu.end()) {
                            p.gpuPercent     = it->second.utilizationPct;
                            p.gpuMemoryBytes = it->second.vramBytes;
                        }
                    }
                }
            }
#endif
            // Feed active default gateway into NetworkProbe & attach latest RTT/jitter/loss
            std::string gateway;
            for (const auto& nic : md.network.interfaces) {
                if (nic.isUp && !nic.gateway.empty()) {
                    gateway = nic.gateway;
                    break;
                }
            }
            netProbe_.setGatewayIp(gateway);
            md.network.quality = netProbe_.snapshot();

            // Cross-enrich CPU package temp from sensors if CPU module didn't read one
            if (md.cpu.temperature < 0.0f) {
                for (const auto& ts : md.sensors.thermals) {
                    if (ts.category == "CPU" && ts.tempC > 0.0f) {
                        md.cpu.temperature = ts.tempC;
                        break;
                    }
                }
            }
            md.systemInfo = sysInfo_.snapshot();

            // Run next-gen intelligence, security sentinel, and process automation engines
            const auto observed=clock::now();
            security_.audit(md);
            if (process_) automator_.apply(md, *process_, observed);
            intel_.analyze(md, observed);
            md.diagnostics.hardwareChanges = hwChanges_;

            alerts_.evaluate(md, observed);

            // Refresh system tray tooltip every 2 ticks
            if ((tickCounter % 2) == 0) {
                char tip[128];
                std::snprintf(tip, sizeof(tip),
                              "Nerkuri | CPU %.0f%% | RAM %.0f%% | Health %d/100",
                              md.cpu.totalUsage, md.memory.usagePercent, md.diagnostics.healthScore);
                desktop_.updateTooltip(tip);
            }

            if (sink_ && !sink_->failed() && !sink_->stopped() && t0>=nextHistory) {
                const auto period=std::chrono::milliseconds(plan_.intervalMs);
                const auto missed=(t0-nextHistory)/period;
                nextHistory+=period*(missed+1);
#ifdef _WIN32
                // Only the vault can retain an independent UTC when the
                // write period lands on a tick with no completed GPU poll.
                const bool borrowed = !md.gpu.sequence && lastGpu.sequence && lastGpu.sequence != recordedGpu;
                if (borrowed) std::swap(md.gpu, lastGpu);
                if (md.gpu.sequence) recordedGpu = md.gpu.sequence;
#endif
                try {
                    sink_->submit(rm::recorder::captureHistory(md,plan_,true,firstHistory || missed,missed));
                } catch (const std::exception&) { sessionError_.store(true); }
#ifdef _WIN32
                if (borrowed) std::swap(md.gpu, lastGpu);
#endif
                firstHistory=false;
            }
            ++tickCounter;
            const bool save=dbEnabled_.load() && tickCounter>=static_cast<unsigned>(std::max(1,dbIntervalTicks_.load()));
            if (save) {
                tickCounter=0;
                if (!db_.insertSnapshot(md, true)) {
                    sessionError_.store(true);
                    dbEnabled_.store(false);
                }
            }
            {
                std::lock_guard<std::mutex> lk(dataMtx_);
                std::swap(sharedLatest_,md);
                sharedTime_ = std::chrono::duration<float>(t0 - startWall_).count();
                sharedEpoch_ = epoch;
                ++sampleSeq_;
            }
            glfwPostEmptyEvent();
        }

        auto targetMs = interval;
        // Keep phase across small wakeup errors. Never replay missed slots.
        deadline = SampleClock::advance(deadline, std::chrono::milliseconds(targetMs), clock::now());
        while (!stop.stop_requested() && running_.load() && samplingEpoch_.load() == epoch) {
            const int next = std::clamp(sampleIntervalMs_.load(), 250, 10000);
            if (next != targetMs) {
                deadline = t0 + std::chrono::milliseconds(next);
#ifdef _WIN32
                if (!isPaused) {
                    ++pollEpoch;
                    sampler.retime(pollEpoch, deadline);
                    sensorSampler_->retime(pollEpoch, deadline);
                    diskSampler_->retime(pollEpoch, deadline);
                    lastGpu = {};
                }
#endif
                targetMs = next;
            }
            if (clock::now() >= deadline) break;
            sampleClock_.waitUntil(deadline);
        }
    }
}

void App::consumeLatestSample() {
    uint64_t seq = 0;
    MetricData incoming;
    float sampleTime;
    {
        std::lock_guard<std::mutex> lk(dataMtx_);
        // A sample published just before a pause must not clear the gap
        // or supply a held value to the first post-resume frame.
        if (sampleSeq_ == lastConsumedSeq_ || sharedEpoch_ != samplingEpoch_.load()) return;
        seq      = sampleSeq_;
        sampleTime = sharedTime_;
        incoming = std::move(sharedLatest_);
    }

    if (lastConsumedSeq_ && (breakAfterPause_ || seq != lastConsumedSeq_ + 1 ||
                              sampleTime - elapsedSec_ > 0.003f * sampleIntervalMs_.load() + 1.0f))
        breaks_.AddPoint(sampleTime, 1);
    // Retained data is display-only. Never feed it back to analysis,
    // session storage or the encrypted writer.
    if (seq == lastConsumedSeq_+1 && !breakAfterPause_) {
        const auto oldest = std::chrono::steady_clock::now() -
            std::chrono::milliseconds(std::max(1000, 3*sampleIntervalMs_.load()));
        if (incoming.gpu.pending && uiData_.gpu.sequence && uiData_.gpu.started >= oldest) {
            incoming.gpu = std::move(uiData_.gpu);
            incoming.gpu.pending = true;
        }
        if (incoming.sensors.pending && uiData_.sensors.sequence && uiData_.sensors.started >= oldest) {
            incoming.sensors = std::move(uiData_.sensors);
            incoming.sensors.pending = true;
            incoming.power = std::move(uiData_.power);
        }
    }
    breakAfterPause_ = false;
    lastConsumedSeq_ = seq;
    uiData_          = std::move(incoming);
    elapsedSec_      = sampleTime;

    float t = elapsedSec_;
    const float missing = std::numeric_limits<float>::quiet_NaN();
    const bool rates=seq>1;
    const bool network=rates && std::any_of(uiData_.network.interfaces.begin(),uiData_.network.interfaces.end(),
        [](const auto& nic){return nic.hasCounters && nic.isUp;});
    const bool disk=rates && uiData_.disk.hasRates();
    hCpu_.AddPoint(t, rates && uiData_.cpu.logicalCores>0 ? uiData_.cpu.totalUsage : missing);
    hCpuUser_.AddPoint(t, uiData_.cpu.userPercent);
    hCpuSys_.AddPoint(t, uiData_.cpu.systemPercent);
    hMem_.AddPoint(t, uiData_.memory.totalBytes ? uiData_.memory.usagePercent : missing);
    hSwap_.AddPoint(t, uiData_.memory.swapPercent);
    hNetUp_.AddPoint(t, network ? uiData_.network.totalUploadRate : missing);
    hNetDown_.AddPoint(t, network ? uiData_.network.totalDownloadRate : missing);
    const auto& quality = uiData_.network.quality;
    if (quality.session != lastProbeSession_) {
        hNetRtt_.Erase();
        lastProbeCount_ = 0;
        lastProbeSession_ = quality.session;
    }
    if (quality.enabled && quality.samplesSent != lastProbeCount_) {
        if (quality.rttMs >= 0) hNetRtt_.AddPoint(t,quality.rttMs);
        lastProbeCount_ = quality.samplesSent;
    }
    hDiskRead_.AddPoint(t, disk ? uiData_.disk.totalReadRate : missing);
    hDiskWrite_.AddPoint(t, disk ? uiData_.disk.totalWriteRate : missing);

    const auto& gpu = uiData_.gpu;
    const float gpuTime = gpu.sequence ? std::chrono::duration<float>(gpu.completed-startWall_).count() : t;
    float gpuLoad=missing;
    if (!uiData_.gpu.pending && !uiData_.gpu.gpus.empty()) {
        const auto& g = uiData_.gpu.gpus[0];
        if (uiData_.gpu.supported && g.available && g.telemetrySupported && g.utilization >= 0.0f) gpuLoad=g.utilization;
        if (g.temperature >= 0.0f) hGpuTemp_.AddPoint(gpuTime, g.temperature);
        if (g.memoryKnown && g.memoryTotal > 0)     hGpuMem_.AddPoint(gpuTime, g.memoryPercent);
    }

    hGpuUtil_.AddPoint(t, gpuLoad);
    if (!gpu.pending && (gpu.sequence || !gpu.gpus.empty()))
        hGpuReads_.AddPoint(gpuTime, gpuLoad);
    const auto& sensors = uiData_.sensors;
    if (sensors.pending) {
        // Break the line once per gap. The UI may still label the last
        // known charge, but no measurement was made at this tick.
        if (!hBattery_.Empty() && std::isfinite(hBattery_.Back())) hBattery_.AddPoint(t, missing);
    } else if (sensors.sequence || sensors.failed || uiData_.power.hasBattery || !hBattery_.Empty()) {
        const float readTime = sensors.sequence ?
            std::chrono::duration<float>(sensors.completed-startWall_).count() : t;
        hBattery_.AddPoint(readTime, uiData_.power.hasBattery && uiData_.power.chargePercent >= 0.0f ?
            uiData_.power.chargePercent : missing);
    }

    int nc = static_cast<int>(uiData_.cpu.cores.size());
    if (static_cast<int>(hCores_.size()) < nc) {
        hCores_.resize(static_cast<size_t>(nc), ScrollingBuffer(3600));
    }
    for (int i = 0; i < nc; ++i) {
        hCores_[static_cast<size_t>(i)].AddPoint(t, uiData_.cpu.cores[static_cast<size_t>(i)].usage);
    }
}

void App::refreshHistoryFromDb() {
    static const int kHours[] = {1, 6, 24, 168, 720, 0};
    int h = kHours[std::clamp(histTimeframeIdx_, 0, 5)];
    historyPoints_ = db_.queryHistory(h, 600);
    dbStats_       = db_.getStats();
    historyLoaded_ = true;
}

// ---------------------------------------------------------------------------
// Plot helpers (UI-thread owned buffers -> zero locking required)
// ---------------------------------------------------------------------------

void App::plotLine(const char* label, const ScrollingBuffer& buf, const ImVec4& col) {
    if (buf.Empty()) return;
    ImPlot::SetNextLineStyle(col, 2.2f);
    ImPlot::PlotLine(label, buf.DataX.data(), buf.DataY.data(),
                     buf.Size(), ImPlotLineFlags_None, buf.Offset, sizeof(float));
}

void App::plotShaded(const char* label, const ScrollingBuffer& buf, const ImVec4& col) {
    if (buf.Empty()) return;
    ImPlot::SetNextFillStyle(col, Theme::Current().isDark ? 0.18f : 0.13f);
    ImPlot::PlotShaded(label, buf.DataX.data(), buf.DataY.data(),
                       buf.Size(), 0, ImPlotShadedFlags_None, buf.Offset, sizeof(float));
    plotLine(label, buf, col);
}

// ---------------------------------------------------------------------------
// Process actions and inspection

void App::processActions(const ProcessInfo& target) {
    const auto* selectedProc=&target;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+std::min(18*ImGui::GetFontSize(),ImGui::GetIO().DisplaySize.x-3*ImGui::GetFontSize()));
    ImGui::Text("%s   PID %d",target.name.c_str(),target.pid);
    ImGui::PopTextWrapPos();
    ImGui::Separator();
    if (!target.startTime || target.isProtected || !process_) {
        ImGui::TextDisabled("Process controls unavailable");
        return;
    }
    if (ImGui::BeginMenu("Priority")) {
        // Priority changer control

        ImGui::BeginDisabled(selectedProc->pid <= 4);
#if RM_PLATFORM_WINDOWS
        ImGui::SetNextItemWidth(10*ImGui::GetFontSize());
        static const char* priNames[] = {"Idle (-2)", "Below (-1)", "Normal (0)", "Above (+1)", "High (+2)"};
        int curPriIdx = selectedProc ? std::clamp(selectedProc->priority + 2, 0, 4) : 2;
        if (ImGui::Combo("##pri_combo", &curPriIdx, priNames, 5) && selectedProc && process_) {
            bool ok = process_->setProcessPriority(selectedProc->pid, curPriIdx - 2, selectedProc->startTime);
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          ok ? "Priority updated for PID %d (%s)"
                             : "Failed to change priority for PID %d (insufficient privileges)",
                          selectedProc->pid, selectedProc->name.c_str());
        }
#else
        ImGui::SetNextItemWidth(9*ImGui::GetFontSize());
        int curNice = selectedProc ? std::clamp(selectedProc->nice, -20, 19) : 0;
        if (ImGui::InputInt("Nice##nice_in", &curNice, 1, 5, ImGuiInputTextFlags_EnterReturnsTrue) && selectedProc && process_) {
            curNice = std::clamp(curNice, -20, 19);
            bool ok = process_->setProcessPriority(selectedProc->pid, curNice, selectedProc->startTime);
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          ok ? "Nice set to %d for PID %d" : "Failed to renice PID %d (needs privileges)",
                          curNice, selectedProc->pid);
        }
#endif
        ImGui::EndDisabled();

        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("CPU and automation")) {
        // Hybrid P-Core / E-Core Pin + EcoQoS + Save Auto-Rule quick buttons
        if (ImGui::MenuItem("Performance cores") && selectedProc && process_) {
            uint64_t pMask = 0, eMask = 0;
            ProcessAutomator::computeHybridMasks(uiData_.cpu, pMask, eMask);
            bool ok = (pMask != 0) && process_->setProcessAffinity(selectedProc->pid, pMask, selectedProc->startTime);
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          ok ? "Pinned PID %d (%s) to P-Cores" : "Affinity pin failed for PID %d",
                          selectedProc->pid, selectedProc->name.c_str());
        }
        if (ImGui::MenuItem("Efficiency cores") && selectedProc && process_) {
            uint64_t pMask = 0, eMask = 0;
            ProcessAutomator::computeHybridMasks(uiData_.cpu, pMask, eMask);
            bool ok = (eMask != 0) && process_->setProcessAffinity(selectedProc->pid, eMask, selectedProc->startTime);
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          ok ? "Pinned PID %d (%s) to E-Cores" : "Affinity pin failed for PID %d",
                          selectedProc->pid, selectedProc->name.c_str());
        }
#if RM_PLATFORM_WINDOWS
        if (ImGui::MenuItem(selectedProc && selectedProc->efficiencyMode ? "EcoQoS:ON" : "EcoQoS") &&
            selectedProc && process_) {
            bool nextEn = !selectedProc->efficiencyMode;
            bool ok = process_->setProcessEfficiencyMode(selectedProc->pid, nextEn, selectedProc->startTime);
            if (ok) {
                std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                              "EcoQoS %s for PID %d (%s)",
                              nextEn ? "enabled" : "disabled", selectedProc->pid, selectedProc->name.c_str());
            } else {
                std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                              "EcoQoS failed for PID %d (%s)", selectedProc->pid, selectedProc->name.c_str());
            }
        }
#endif
        if (ImGui::MenuItem("Create automation rule") && selectedProc) {
            std::snprintf(newAutoPattern_, sizeof(newAutoPattern_), "%s", selectedProc->name.c_str());
            securityPage_=2;
            openRuleEditor_=true;
            requestedTab_ = 9;
        }

        ImGui::EndMenu();
    }
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Text,Theme::AccentRed);
    const bool single=ImGui::MenuItem("End process...");
    const bool tree=ImGui::MenuItem("End process tree...");
    ImGui::PopStyleColor();
    if(single || tree) {
        pendingKillPid_=target.pid;
        pendingKillStartTime_=target.startTime;
        std::snprintf(pendingKillName_,sizeof(pendingKillName_),"%s",target.name.c_str());
        openKillModal_=single;openKillTreeModal_=tree;
    }
}

void App::renderProcessTab() {
    const auto& ps=uiData_.process;
    const float em=ImGui::GetFontSize();
    const float w=ImGui::GetContentRegionAvail().x;
    const ProcessInfo* selectedProc=nullptr;
    for (const auto& p : ps.processes) {
        if (p.pid==selectedPid_ && p.startTime==selectedStartTime_) {selectedProc=&p;break;}
    }
    if (!selectedProc) {selectedPid_=-1;openProcessMenu_=false;}
    const bool find=ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F,false)
        && !ImGui::GetTopMostPopupModal() && !showCommandPalette_;
    if(find) { selectedProc=nullptr;selectedPid_=-1;ImGui::SetKeyboardFocusHere(); }
    const bool narrow=w<30*em;
    const bool tight=w<35*em;
    const bool inspectorOnly=selectedProc && (w<29*em || ImGui::GetContentRegionAvail().y<em*15);
    if (!inspectorOnly) {
        ImGui::SetNextItemWidth(std::min(18*em,w-5.5f*em));
        ImGui::InputTextWithHint("##pfilter",narrow?"Find process":"Search name or PID",processFilter_,sizeof(processFilter_));
        if (w>=33*em) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%d processes",ps.totalProcesses);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%d running, %d sleeping\n%d threads, %d handles",
                ps.runningProcesses,ps.sleepingProcesses,ps.totalThreads,ps.totalHandles);
        }
        ImGui::SameLine(ImGui::GetCursorStartPos().x+w-4.5f*em);
        if (ImGui::Button("View",{4.5f*em,0})) ImGui::OpenPopup("Process layout");
        if (ImGui::BeginPopup("Process layout")) {
            const char* modes[]={"List","Process tree","Group by app"};
            for(int i=0;i<3;i++) if(ImGui::MenuItem(modes[i],nullptr,procViewMode_==i)) procViewMode_=i;
            ImGui::Separator();
            ImGui::MenuItem("Show all columns",nullptr,&fullColumns_);
            ImGui::EndPopup();
        }
    }
    if (processActionStatus_[0]) ImGui::TextWrapped("%s",processActionStatus_);
    bool menuKey=ImGui::GetIO().KeyShift && ImGui::IsKeyPressed(ImGuiKey_F10,false);
    auto rowAction=[&](int pid) {
        const bool focus=ImGui::IsItemFocused();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) || (focus && menuKey)) {
            selectProcess(pid);
            openProcessMenu_=true;
            menuKey=false;
        }
    };
    if (selectedProc) {
        if(openProcessMenu_) ImGui::OpenPopup("Process actions");
        ImGui::SetNextWindowSizeConstraints({0,0}, ImGui::GetIO().DisplaySize-ImVec2(em,em));
        if (ImGui::BeginPopup("Process actions")) {
            processActions(*selectedProc);
            ImGui::EndPopup();
        }
    }
    openProcessMenu_=false;
    // Confirmation Modal for Single Process Termination
    if (openKillModal_) {
        ImGui::OpenPopup("Confirm Terminate Process");
        openKillModal_ = false;
    }
    ImGui::SetNextWindowSize(ImVec2(std::min(ImGui::GetIO().DisplaySize.x - 32, 28 * ImGui::GetFontSize()), 0));
    if (ImGui::BeginPopupModal("Confirm Terminate Process", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextWrapped("End this process?");
        ImGui::TextColored(Theme::AccentRed, "  %s (PID %d)", pendingKillName_, pendingKillPid_);
        ImGui::TextColored(Theme::TextSecondary(), "Unsaved work in this process may be lost.");
        ImGui::PopTextWrapPos();
        ImGui::Separator();
        if (ImGui::Button("Terminate")) {
            bool ok = process_ && process_->killProcess(pendingKillPid_, pendingKillStartTime_);
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          ok ? "Terminated PID %d (%s)" : "Failed to terminate PID %d (access denied or protected)",
                          pendingKillPid_, pendingKillName_);
            if (ok) selectedPid_ = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }

    // Confirmation Modal for Process Tree Termination
    if (openKillTreeModal_) {
        ImGui::OpenPopup("Confirm Terminate Process Tree");
        openKillTreeModal_ = false;
    }
    ImGui::SetNextWindowSize(ImVec2(std::min(ImGui::GetIO().DisplaySize.x - 32, 28 * ImGui::GetFontSize()), 0));
    if (ImGui::BeginPopupModal("Confirm Terminate Process Tree", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextWrapped("End this process and its unprotected child processes?");
        ImGui::TextColored(Theme::AccentRed, "  %s (PID %d) + descendants", pendingKillName_, pendingKillPid_);
        ImGui::TextColored(Theme::TextSecondary(), "Protected OS processes will automatically be skipped.");
        ImGui::PopTextWrapPos();
        ImGui::Separator();
        if (ImGui::Button("End tree")) {
            int cnt = process_ ? process_->killProcessTree(pendingKillPid_, pendingKillStartTime_) : 0;
            std::snprintf(processActionStatus_, sizeof(processActionStatus_),
                          cnt > 0 ? "Terminated %d process(es) in tree of PID %d (%s)"
                                  : "Failed to terminate tree for PID %d",
                          cnt, pendingKillPid_, pendingKillName_);
            if (cnt > 0) selectedPid_ = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }

    // On Windows PID 0 measures unused CPU time. Keep the row accessible
    // without ranking idle time as a workload or making it a tree parent.
    auto idle=[](int pid) {
#if RM_PLATFORM_WINDOWS
        return pid==0;
#else
        (void)pid;
        return false;
#endif
    };
    std::vector<const ProcessInfo*> filtered;
    filtered.reserve(ps.processes.size());
    for (const auto& p : ps.processes) {
        if (processFilter_[0]) {
            char pidBuf[24];
            std::snprintf(pidBuf, sizeof(pidBuf), "%d", p.pid);
            if (!containsCaseInsensitive(p.name,    processFilter_) &&
                !containsCaseInsensitive(pidBuf,    processFilter_) &&
                !containsCaseInsensitive(p.user,    processFilter_) &&
                !containsCaseInsensitive(p.cmdline, processFilter_)) {
                continue;
            }
        }
        filtered.push_back(&p);
    }

    auto trustColor = [](const std::string& ts) -> ImVec4 {
        if (ts == "Verified")  return Theme::AccentGreen;
        if (ts == "System")    return Theme::AccentCyan;
        if (ts == "Temp/Risk") return Theme::AccentRed;
        if (ts == "Unsigned")  return Theme::AccentYellow;
        return Theme::TextSecondary();
    };

    const float inspectorH=selectedProc ? std::clamp(ImGui::GetContentRegionAvail().y*.31f, 7.f*em,11.f*em) : 0;
    if (!inspectorOnly) {
    float tblH = std::max(4*em, ImGui::GetContentRegionAvail().y - inspectorH - (selectedProc ? ImGui::GetStyle().ItemSpacing.y : 0.0f));

    // ---- VIEW MODE 2: GROUPED BY APPLICATION ----
    if (procViewMode_ == 2) {
        struct AppGroup {
            std::string displayName;
            int         count      = 0;
            int         leadPid    = 0;
            float       leadCpu    = -1.0f;
            float       cpuSum     = 0.0f;
            uint64_t    memSum     = 0;
            float       gpuPeak     = 0.0f;
            uint64_t    vramSum    = 0;
            int64_t     ioSum      = 0;
            float       energySum  = 0.0f;
            int         threadsSum = 0;
            int         handlesSum = 0;
            bool        anyLeak    = false;
            std::string trust      = "Unknown";
        };
        std::unordered_map<std::string, AppGroup> gmap;
        for (const auto* p : filtered) {
            std::string key = p->name;
            for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto& g = gmap[key];
            if (g.count == 0) {
                g.displayName = p->name;
                g.trust       = p->trustStatus;
            }
            ++g.count;
            if (!idle(p->pid)) g.cpuSum += p->cpuPercent;
            g.memSum     += p->memoryBytes;
            g.gpuPeak      = std::max(g.gpuPeak, p->gpuPercent);
            g.vramSum    += p->gpuMemoryBytes;
            g.ioSum      += (p->readBytesPerSec + p->writeBytesPerSec);
            g.energySum  += p->energyImpact;
            g.threadsSum += p->threads;
            g.handlesSum += p->handles;
            if (p->leakSuspected) g.anyLeak = true;
            if (p->trustStatus == "Temp/Risk") g.trust = "Temp/Risk";
            else if (p->trustStatus == "Unsigned" && g.trust != "Temp/Risk") g.trust = "Unsigned";
            if (p->cpuPercent > g.leadCpu) {
                g.leadCpu = p->cpuPercent;
                g.leadPid = p->pid;
            }
        }
        std::vector<AppGroup> groups;
        groups.reserve(gmap.size());
        for (auto& [k, v] : gmap) groups.push_back(std::move(v));
        std::sort(groups.begin(), groups.end(), [](const AppGroup& a, const AppGroup& b) {
            if (a.cpuSum != b.cpuSum) return a.cpuSum > b.cpuSum;
            return a.memSum > b.memSum;
        });

        if (ImGui::BeginTable(fullColumns_?"##groups-all":"##proc_groups", 10,
                ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_Hideable,
                ImVec2(0, tblH),std::max(w-2*em,(fullColumns_?84.f:38.f)*em))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Application", ImGuiTableColumnFlags_WidthStretch, 1.8f);
            ImGui::TableSetupColumn("Procs",       ImGuiTableColumnFlags_WidthFixed, 74*em/16);
            ImGui::TableSetupColumn("CPU%",        ImGuiTableColumnFlags_WidthFixed, 74*em/16);
            ImGui::TableSetupColumn("Total RAM",   ImGuiTableColumnFlags_WidthFixed, 98*em/16);
            ImGui::TableSetupColumn("Max PID GPU%", (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 109*em/16);
            ImGui::TableSetupColumn("VRAM",        (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 86*em/16);
            ImGui::TableSetupColumn("Disk I/O",    ImGuiTableColumnFlags_WidthFixed, 98*em/16);
            ImGui::TableSetupColumn("Energy",      (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 76*em/16);
            ImGui::TableSetupColumn("Thr / Hdl",   (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 96*em/16);
            ImGui::TableSetupColumn("Trust",       (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 92*em/16);
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < groups.size(); ++i) {
                const auto& g = groups[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char lbl[160];
                std::snprintf(lbl, sizeof(lbl), "%s##grp_%zu", g.displayName.c_str(), i);
                if (ImGui::Selectable(lbl, selectedPid_ == g.leadPid, ImGuiSelectableFlags_SpanAllColumns)) {
                    selectProcess(g.leadPid);
                }
                rowAction(g.leadPid);
                if (g.anyLeak) { ImGui::SameLine(0, 6); Theme::StatusPill("LEAK", Theme::AccentRed); }
                if (fontMono_) ImGui::PushFont(fontMono_);
                ImGui::TableNextColumn(); ImGui::Text("%d", g.count);
                ImGui::TableNextColumn();
                if(idle(g.leadPid)) ImGui::TextDisabled("Idle");
                else ImGui::TextColored(Theme::SeverityColor(g.cpuSum), "%.1f%%", g.cpuSum);
                char mb[32], vb[32], iob[32];
                ImGui::TableNextColumn(); ImGui::TextUnformatted(Theme::FormatBytes(g.memSum, mb, sizeof(mb)));
                ImGui::TableNextColumn();
                if (g.gpuPeak > 0.05f) ImGui::TextColored(Theme::AccentPurple, "%.1f%%", g.gpuPeak);
                else                  ImGui::TextColored(Theme::TextSecondary(), "-");
                ImGui::TableNextColumn();
                if (g.vramSum > 0) ImGui::TextUnformatted(Theme::FormatBytes(g.vramSum, vb, sizeof(vb)));
                else               ImGui::TextColored(Theme::TextSecondary(), "-");
                ImGui::TableNextColumn();
                if (g.ioSum > 0) ImGui::TextUnformatted(Theme::FormatRate(static_cast<float>(g.ioSum), iob, sizeof(iob)));
                else             ImGui::TextColored(Theme::TextSecondary(), "-");
                ImGui::TableNextColumn();
                if (g.energySum > 0.05f) ImGui::TextColored(Theme::AccentCyan, "%.1f W", g.energySum);
                else                     ImGui::TextColored(Theme::TextSecondary(), "-");
                ImGui::TableNextColumn(); ImGui::Text("%d / %d", g.threadsSum, g.handlesSum);
                if (fontMono_) ImGui::PopFont();
                ImGui::TableNextColumn(); Theme::StatusPill(g.trust.c_str(), trustColor(g.trust));
            }
            ImGui::EndTable();
        }
    } else {
        // ---- VIEW MODE 0 (FLAT) & VIEW MODE 1 (HIERARCHICAL TREE) ----
        struct RowItem {
            const ProcessInfo* proc  = nullptr;
            int                depth = 0;
        };
        std::vector<RowItem> rows;
        rows.reserve(filtered.size());

        if (procViewMode_ == 1) {
            // Hierarchical Tree View (Parent -> Children DFS with cycle guard)
            std::unordered_map<int, const ProcessInfo*> byPid;
            std::unordered_map<int, std::vector<int>>   children;
            byPid.reserve(filtered.size());
            for (const auto* p : filtered) byPid[p->pid] = p;

            std::vector<int> roots;
            for (const auto* p : filtered) {
                if (!idle(p->ppid) && p->ppid != p->pid && byPid.count(p->ppid)) {
                    children[p->ppid].push_back(p->pid);
                } else {
                    roots.push_back(p->pid);
                }
            }
            auto pidSort = [&](int a, int b) {
                const auto* pa = byPid[a];
                const auto* pb = byPid[b];
                if (idle(a)!=idle(b)) return idle(b);
                if (pa->cpuPercent != pb->cpuPercent) return pa->cpuPercent > pb->cpuPercent;
                return pa->pid < pb->pid;
            };
            std::sort(roots.begin(), roots.end(), pidSort);
            for (auto& [ppid, ch] : children) std::sort(ch.begin(), ch.end(), pidSort);

            std::unordered_set<int> visited;
            std::function<void(int, int)> dfs = [&](int pid, int depth) {
                if (!visited.insert(pid).second) return;
                auto it = byPid.find(pid);
                if (it == byPid.end()) return;
                rows.push_back({it->second, std::min(depth, 10)});
                auto cit = children.find(pid);
                if (cit != children.end()) {
                    for (int cpid : cit->second) dfs(cpid, depth + 1);
                }
            };
            for (int r : roots) dfs(r, 0);
            for (const auto* p : filtered) {
                if (!visited.count(p->pid)) dfs(p->pid, 0);
            }
        }

        ImGuiTableFlags tFlags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY;
        if (procViewMode_ == 0) tFlags |= ImGuiTableFlags_Sortable;

        tFlags |= ImGuiTableFlags_ScrollX | ImGuiTableFlags_Hideable | ImGuiTableFlags_Reorderable;
        const bool full=fullColumns_;
        if (ImGui::BeginTable(full?"##procs-all":narrow?"##procs-small":tight?"##procs-medium":"##procs", 14, tFlags, ImVec2(0, tblH),
                              std::max(w-em,(full?119.f:narrow?13.f:tight?28.f:34.f)*em))) {
            ImGui::TableSetupScrollFreeze(full && w<52*em?1:w>=36*em?2:0, 1);
            ImGui::TableSetupColumn("PID",      ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthFixed, (narrow&&!full?3.25f:4.f)*em, 0);
            ImGui::TableSetupColumn("Name",     ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthStretch, 1.7f, 1);
            ImGui::TableSetupColumn("St",       (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 74*em/16, 2);
            ImGui::TableSetupColumn("CPU",      ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending | ImGuiTableColumnFlags_WidthFixed, (narrow&&!full?3.6f:4.625f)*em, 3);
            ImGui::TableSetupColumn("Memory",   (narrow && !full ? ImGuiTableColumnFlags_DefaultHide : 0) | ImGuiTableColumnFlags_WidthFixed, 6.9f*em, 4);
            ImGui::TableSetupColumn("GPU",     (tight && !full ? ImGuiTableColumnFlags_DefaultHide : 0) | ImGuiTableColumnFlags_WidthFixed, 4.8f*em, 5);
            ImGui::TableSetupColumn("VRAM",     (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 80*em/16, 6);
            ImGui::TableSetupColumn("Disk R/W", (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 15*em, 7);
            ImGui::TableSetupColumn("Energy",   (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 74*em/16, 8);
            ImGui::TableSetupColumn("Thr",      (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 74*em/16, 9);
            ImGui::TableSetupColumn("Hdl",      (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 74*em/16, 10);
            ImGui::TableSetupColumn("Priority", (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 86*em/16, 11);
            ImGui::TableSetupColumn("Trust",    (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthFixed, 86*em/16, 12);
            ImGui::TableSetupColumn("User",     (fullColumns_ ? 0 : ImGuiTableColumnFlags_DefaultHide) | ImGuiTableColumnFlags_WidthStretch, 0.9f, 13);
            ImGui::TableHeadersRow();

            if (procViewMode_ == 0) {
                if (auto* specs = ImGui::TableGetSortSpecs()) {
                    if (specs->SpecsCount > 0) {
                        sortCol_ = static_cast<int>(specs->Specs[0].ColumnUserID);
                        sortAsc_ = (specs->Specs[0].SortDirection == ImGuiSortDirection_Ascending);
                        specs->SpecsDirty = false;
                    }
                }
                // Read the active table's own sort before constructing rows.
                auto cmp = [&](const ProcessInfo* lhs, const ProcessInfo* rhs) -> bool {
                    const ProcessInfo* a = sortAsc_ ? lhs : rhs;
                    const ProcessInfo* b = sortAsc_ ? rhs : lhs;
                    switch (sortCol_) {
                        case 0:  return a->pid < b->pid;
                        case 1:  return a->name < b->name;
                        case 2:  return a->state < b->state;
                        case 3:  return a->cpuPercent < b->cpuPercent;
                        case 4:  return a->memoryBytes < b->memoryBytes;
                        case 5:  return a->gpuPercent < b->gpuPercent;
                        case 6:  return a->gpuMemoryBytes < b->gpuMemoryBytes;
                        case 7:  return (a->readBytesPerSec + a->writeBytesPerSec) < (b->readBytesPerSec + b->writeBytesPerSec);
                        case 8:  return a->energyImpact < b->energyImpact;
                        case 9:  return a->threads < b->threads;
                        case 10: return a->handles < b->handles;
                        case 11: return a->priority < b->priority;
                        case 12: return a->trustStatus < b->trustStatus;
                        case 13: return a->user < b->user;
                        default: return a->cpuPercent < b->cpuPercent;
                    }
                };
                std::sort(filtered.begin(),filtered.end(),[&](const auto* a, const auto* b) {
                    if (sortCol_==3 && idle(a->pid)!=idle(b->pid)) return idle(b->pid);
                    if (sortCol_==3 && a->cpuRateKnown!=b->cpuRateKnown) return a->cpuRateKnown;
                    if (sortCol_==4 && a->residentKnown!=b->residentKnown) return a->residentKnown;
                    if (cmp(a,b)) return true;
                    return !cmp(b,a) && a->pid<b->pid;
                });
                for (const auto* p : filtered) rows.push_back({p, 0});
            }

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(rows.size()));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const auto* p = rows[static_cast<size_t>(i)].proc;
                    int depth     = rows[static_cast<size_t>(i)].depth;
                    ImGui::TableNextRow();
                    bool isSel = (p->pid == selectedPid_);

                    ImGui::TableNextColumn();
                    char pidLbl[32];
                    std::snprintf(pidLbl, sizeof(pidLbl), "%d##row_%d", p->pid, p->pid);
                    if (ImGui::Selectable(pidLbl, isSel, ImGuiSelectableFlags_SpanAllColumns)) {
                        selectProcess(p->pid);
                    }
                    rowAction(p->pid);

                    ImGui::TableNextColumn();
                    if (depth > 0) {
                        std::string indent(static_cast<size_t>(depth * 2), ' ');
                        ImGui::TextColored(Theme::TextSecondary(), "%s|-", indent.c_str());
                        ImGui::SameLine(0, 4);
                    }
                    const auto origin=ImGui::GetCursorScreenPos();
                    const auto extent=std::max(1.f,ImGui::GetContentRegionAvail().x);
                    const auto end=origin+ImVec2(extent,em);
                    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(),origin,end,end.x,end.x,
                                              p->name.c_str(),p->name.c_str()+p->name.size(),nullptr);
                    ImGui::Dummy({std::min(extent,ImGui::CalcTextSize(p->name.c_str()).x),em});
                    if (ImGui::IsMouseHoveringRect(origin,end) && ImGui::IsWindowHovered())
                        ImGui::SetTooltip("%s",p->name.c_str());
                    if (p->leakSuspected) {
                        ImGui::SameLine(0, 6);
                        Theme::StatusPill("LEAK", Theme::AccentRed);
                    }
                    if (p->efficiencyMode) {
                        ImGui::SameLine(0, 4);
                        Theme::StatusPill("ECO", Theme::AccentGreen);
                    }

                    ImGui::TableNextColumn();
                    ImGui::TextColored(p->state == 'R' ? Theme::AccentGreen : Theme::TextSecondary(), "%c", p->state);

                    if (fontMono_) ImGui::PushFont(fontMono_);
                    ImGui::TableNextColumn();
                    if(p->cpuRateKnown) {
                        if(!idle(p->pid) && p->cpuPercent>0 && !isSel) {
                            ImVec4 tint=Theme::AccentInk;
                            tint.w=.34f*std::sqrt(std::clamp(p->cpuPercent*.01f,0.f,1.f));
                            ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg,ImGui::GetColorU32(tint));
                        }
                        if(idle(p->pid)) ImGui::TextDisabled("%.1f%%",p->cpuPercent);
                        else ImGui::Text("%.1f%%",p->cpuPercent);
                    }
                    else ImGui::TextDisabled("-");
                    char mb[32], vb[32], rb[24], wb[24];
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(p->residentKnown ? Theme::FormatBytes(p->memoryBytes, mb, sizeof(mb)) : "-");
                    ImGui::TableNextColumn();
                    if (p->gpuPercent > 0.05f) ImGui::TextColored(Theme::AccentPurple, "%.1f%%", p->gpuPercent);
                    else                       ImGui::TextColored(Theme::TextSecondary(), "-");
                    ImGui::TableNextColumn();
                    if (p->gpuMemoryBytes > 0) ImGui::TextUnformatted(Theme::FormatBytes(p->gpuMemoryBytes, vb, sizeof(vb)));
                    else                       ImGui::TextColored(Theme::TextSecondary(), "-");
                    ImGui::TableNextColumn();
                    if (p->ioRateKnown) {
                        Theme::FormatRate(static_cast<float>(p->readBytesPerSec),  rb, sizeof(rb));
                        Theme::FormatRate(static_cast<float>(p->writeBytesPerSec), wb, sizeof(wb));
                        ImGui::Text("%s / %s", rb, wb);
                    } else {
                        ImGui::TextColored(Theme::TextSecondary(), "-");
                    }
                    ImGui::TableNextColumn();
                    if (p->energyImpact > 0.05f) ImGui::TextColored(Theme::AccentCyan, "%.1fW", p->energyImpact);
                    else                         ImGui::TextColored(Theme::TextSecondary(), "-");
                    ImGui::TableNextColumn(); ImGui::Text("%d", p->threads);
                    ImGui::TableNextColumn(); ImGui::Text("%d", p->handles);
                    if (fontMono_) ImGui::PopFont();
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(winPriorityLabel(p->priority));
                    ImGui::TableNextColumn(); Theme::StatusPill(p->trustStatus.c_str(), trustColor(p->trustStatus));
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(p->user.c_str());
                }
            }
            ImGui::EndTable();
        }
    }

    } // List and tree share the inspector below.

    if (selectedProc && !openProcessMenu_ && menuKey && !ImGui::GetTopMostPopupModal() && !showCommandPalette_)
        openProcessMenu_=true;
    if (selectedProc) {
        const auto& p=*selectedProc;
        if(selectedPid_!=p.pid || selectedStartTime_!=p.startTime) return;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsPopupOpen("",ImGuiPopupFlags_AnyPopup)
            && !ImGui::GetIO().WantTextInput) selectedPid_=-1;
        ImGui::BeginChild("##proc_insp",{0,inspectorOnly?0:inspectorH},ImGuiChildFlags_AlwaysUseWindowPadding);
        if (ImGui::Button("Actions")) openProcessMenu_=true;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Right-click a row or press Shift+F10");
        ImGui::SameLine();
        if (ImGui::Button(inspectorOnly?"Back to list":"Close")) selectedPid_=-1;
        if(!narrow) ImGui::SameLine();
        ImGui::TextWrapped("%s  (PID %d)",p.name.c_str(),p.pid);
        char priv[32],ws[32],rd[32],wr[32],vr[32],resident[32];
        auto bytes=[](uint64_t n,char (&out)[32]) {return Theme::FormatBytes(n,out,sizeof(out));};
        // Lay out complete label/value pairs so a wrap never strands the unit.
        auto attribute=[&](const char* label,const char* value) {
            const float needed=ImGui::CalcTextSize(label).x+ImGui::CalcTextSize(value).x+em*1.6f;
            if(ImGui::GetItemRectMax().x+needed<=ImGui::GetCursorScreenPos().x+ImGui::GetContentRegionAvail().x)
                ImGui::SameLine(0,em);
            ImGui::TextWrapped("%s  %s",label,value);
        };
        ImGui::Text("Parent PID  %d",p.ppid);
        attribute("Resident",p.residentKnown?bytes(p.memoryBytes,resident):"-");
#if RM_PLATFORM_WINDOWS
        attribute("Private commit",bytes(p.privateMemoryBytes,priv));
        attribute("Private working set",bytes(p.privateWorkingSetBytes,ws));
#else
        attribute("Private memory",bytes(p.privateMemoryBytes,priv));
        (void)ws;
#endif
        attribute("Read",bytes(p.totalReadBytes,rd));
        attribute("Written",bytes(p.totalWriteBytes,wr));
        attribute("Video memory",bytes(p.gpuMemoryBytes,vr));
        if(p.gpuPercent>0) ImGui::Text("GPU %.1f%%",p.gpuPercent);
        if(p.energyImpact>0) ImGui::Text("Estimated power %.2f W",p.energyImpact);
        ImGui::TextWrapped("Affinity 0x%llX    Efficiency mode %s    Trust %s %s",
            (unsigned long long)p.affinityMask,p.efficiencyMode?"on":"off",p.trustStatus.c_str(),p.signerName.c_str());
        if (p.leakSuspected) ImGui::TextColored(Theme::AccentOrange,"Sustained growth detected");
        // An explicit reveal is valid only for this selected process instance.
        ImGui::PushID(p.pid);
        const char* birth=reinterpret_cast<const char*>(&p.startTime);
        ImGui::PushID(birth,birth+sizeof(p.startTime));
        if (ImGui::Button("Path and command line")) ImGui::OpenPopup("##command-line");
        ImGui::SetNextWindowSizeConstraints({0,0},{std::min(w,em*38),ImGui::GetIO().DisplaySize.y*.65f});
        if(ImGui::BeginPopup("##command-line")) {
            ImGui::TextWrapped("PID %d   %s",p.pid,p.name.c_str());
            ImGui::Separator();
            ImGui::TextWrapped("%s",p.path.empty()?"Path unavailable":p.path.c_str());
            ImGui::TextWrapped("%s",p.cmdline.empty()?"Command line unavailable":p.cmdline.c_str());
            ImGui::EndPopup();
        }
        ImGui::PopID();
        ImGui::PopID();
        ImGui::EndChild();
    }
}

// ---------------------------------------------------------------------------
// Session alerts and event history
// ---------------------------------------------------------------------------

void App::renderAlertTab() {
    auto rules  = alerts_.getRules();
    auto events = alerts_.getEvents();

    static const char* kMetricNames[] = {
        "CPU Usage (%)", "Memory Usage (%)", "Swap Usage (%)", "Disk Usage (%)",
        "GPU Usage (%)", "CPU Temp (C)", "GPU Temp (C)",
        "Net Upload (MiB/s)", "Net Download (MiB/s)", "Battery Level (%)", "GPU VRAM (%)"
    };
    constexpr int kMetricCount = 11;

    const float unit=ImGui::GetFontSize();
    if (ImGui::Button("New alert")) ImGui::OpenPopup("##new-alert");
    ImGui::SetNextWindowSize({std::min(18*unit,ImGui::GetIO().DisplaySize.x-unit),0});
    ImGui::SetNextWindowSizeConstraints({0,0},{ImGui::GetIO().DisplaySize.x-unit,ImGui::GetIO().DisplaySize.y-unit});
    if (ImGui::BeginPopup("##new-alert")) {
    ImGui::TextUnformatted("Alert for this session");
    ImGui::Separator();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##aname", "Rule name", newAlertName_, sizeof(newAlertName_));
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##ametric", &newAlertMetric_, kMetricNames, kMetricCount);
    bool isNet = (newAlertMetric_ == static_cast<int>(AlertMetric::NetUpload) ||
                  newAlertMetric_ == static_cast<int>(AlertMetric::NetDownload));
    const char* compares[]={"Above","Below"};
    int compare=newAlertAbove_?0:1;
    ImGui::SetNextItemWidth(6*unit);
    if(ImGui::Combo("##relation",&compare,compares,2)) newAlertAbove_=compare==0;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputFloat("##athr",&newAlertThresh_,0,0,"%.1f");
    if(!std::isfinite(newAlertThresh_) || newAlertThresh_<0) newAlertThresh_=0;
    ImGui::TextUnformatted("Duration in seconds");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputInt("##seconds",&newAlertSustain_,1,5);
    newAlertSustain_ = std::clamp(newAlertSustain_, 1, 3600);
    ImGui::BeginDisabled(!newAlertName_[0]);
    if (ImGui::Button("Add rule")) {
        AlertRule r;
        r.name           = newAlertName_;
        r.metric         = static_cast<AlertMetric>(newAlertMetric_);
        // The form uses MiB/s. The evaluator uses bytes per second.
        r.threshold      = isNet ? (newAlertThresh_ * 1024.0f * 1024.0f) : newAlertThresh_;
        r.above          = newAlertAbove_;
        r.sustainSeconds = newAlertSustain_;
        r.enabled        = true;
        alerts_.addRule(r);
        if (!db_.saveAlertRules(alerts_.getRules())) sessionError_.store(true);
        newAlertName_[0] = '\0';
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    }
    ImGui::Spacing();
    if (rules.empty()) ImGui::TextWrapped("No rules yet. Create an alert to track a sustained change during this session.");
    else ImGui::Text("Rules (%d)", (int)rules.size());

    if (!rules.empty() && ImGui::BeginTable("##rules", 8,
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_Resizable,
            ImVec2(0, unit*10),unit*62)) {
        ImGui::TableSetupColumn("On",        ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(38));
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Metric");
        ImGui::TableSetupColumn("Condition");
        ImGui::TableSetupColumn("Sustain",   ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(68));
        ImGui::TableSetupColumn("Current",   ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(95));
        ImGui::TableSetupColumn("Status",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(100));
        ImGui::TableSetupColumn("Action",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(64));
        ImGui::TableHeadersRow();

        for (const auto& r : rules) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool en = r.enabled;
            char chkId[24];
            std::snprintf(chkId, sizeof(chkId), "##en_%d", r.id);
            if (ImGui::Checkbox(chkId, &en)) {
                alerts_.setRuleEnabled(r.id, en);
                if (!db_.saveAlertRules(alerts_.getRules())) sessionError_.store(true);
            }

            ImGui::TableNextColumn(); ImGui::TextUnformatted(r.name.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(AlertManager::metricName(r.metric));

            bool net = (r.metric == AlertMetric::NetUpload || r.metric == AlertMetric::NetDownload);
            ImGui::TableNextColumn();
            if (net) {
                char tb[32];
                Theme::FormatRate(r.threshold, tb, sizeof(tb));
                ImGui::Text("%s %s", r.above ? ">" : "<", tb);
            } else {
                ImGui::Text("%s %.1f %s", r.above ? ">" : "<", r.threshold, AlertManager::metricUnit(r.metric));
            }

            ImGui::TableNextColumn(); ImGui::Text("%ds", r.sustainSeconds);

            ImGui::TableNextColumn();
            if (r.currentValue < 0.0f) {
                ImGui::TextColored(Theme::TextSecondary(), "N/A");
            } else if (net) {
                char cb[32];
                ImGui::TextUnformatted(Theme::FormatRate(r.currentValue, cb, sizeof(cb)));
            } else {
                ImGui::Text("%.1f %s", r.currentValue, AlertManager::metricUnit(r.metric));
            }

            ImGui::TableNextColumn();
            if (!r.enabled)       Theme::StatusPill("DISABLED",  Theme::TextSecondary());
            else if (r.triggered) Theme::StatusPill("TRIGGERED", Theme::AccentRed);
            else                  Theme::StatusPill("OK",        Theme::AccentGreen);

            ImGui::TableNextColumn();
            char delBtn[32];
            std::snprintf(delBtn, sizeof(delBtn), "Del##%d", r.id);
            if (ImGui::SmallButton(delBtn)) {
                alerts_.removeRule(r.id);
                if (!db_.saveAlertRules(alerts_.getRules())) sessionError_.store(true);
            }
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    if (!events.empty()) ImGui::Text("Recent alerts (%d)", (int)events.size());
    if(ImGui::GetContentRegionAvail().x>25*unit) ImGui::SameLine();
    if (!events.empty() && ImGui::SmallButton("Clear events")) alerts_.clearEvents();

    if (!events.empty() && ImGui::BeginTable("##events", 4,
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
            ImVec2(0, std::max(unit*5,ImGui::GetContentRegionAvail().y)),unit*48)) {
        ImGui::TableSetupColumn("Timestamp", ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(155));
        ImGui::TableSetupColumn("Rule",      ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(150));
        ImGui::TableSetupColumn("Message",   ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Value",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(110));
        ImGui::TableHeadersRow();
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            ImGui::TableNextRow();
            if (fontMono_) ImGui::PushFont(fontMono_);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(it->timestamp.c_str());
            if (fontMono_) ImGui::PopFont();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(it->ruleName.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(it->message.c_str());
            ImGui::TableNextColumn(); ImGui::Text("%.1f / %.1f", it->value, it->threshold);
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------------------
// Session history and authenticated, bounded archive preview.
// ---------------------------------------------------------------------------

void App::renderArchive() {
    using namespace rm::recorder;
    ImGui::TextWrapped("Verified snapshot at launch. Showing the last %d decrypted rows in RAM, newest first. Close this window to discard the preview.",int(archive_.size()));
    ImGui::SetNextItemWidth(10*ImGui::GetFontSize());
    ImGui::Combo("##history_type",&archiveType_,"All records\0Timeline\0Traffic\0Endpoints\0Processes\0GPU\0NPU\0");
    if (ImGui::GetContentRegionAvail().x>36*ImGui::GetFontSize()) ImGui::SameLine();
    ImGui::SetNextItemWidth(14*ImGui::GetFontSize());
    ImGui::InputTextWithHint("##history_find","Name or address",archiveFilter_,sizeof(archiveFilter_));
    if (ImGui::GetContentRegionAvail().x>36*ImGui::GetFontSize()) ImGui::SameLine();
    if (ImGui::Button("Discard preview")) {
        archive_.clear();
        lastArchiveFilter_.clear();
        std::fill(std::begin(archiveFilter_),std::end(archiveFilter_),0);
        unlocked_=historyView_=false;
        return;
    }
    ImGui::TextWrapped("Rates in bytes/s. A missing value is unavailable. Process start tokens distinguish reused PIDs.");
    if (ImGui::BeginTable("##archive",6,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|
                         ImGuiTableFlags_ScrollY|ImGuiTableFlags_ScrollX|ImGuiTableFlags_BordersInnerV,ImVec2(0,std::max(ImGui::GetFontSize()*8,ImGui::GetContentRegionAvail().y)),ImGui::GetFontSize()*74)) {
        ImGui::TableSetupScrollFreeze(0,1);
        ImGui::TableSetupColumn("UTC (us)",ImGuiTableColumnFlags_WidthFixed,10.5f*ImGui::GetFontSize());
        ImGui::TableSetupColumn("Record",ImGuiTableColumnFlags_WidthFixed,6*ImGui::GetFontSize());
        ImGui::TableSetupColumn("Owner / device");
        ImGui::TableSetupColumn("Source / state");
        ImGui::TableSetupColumn("Values",ImGuiTableColumnFlags_WidthStretch,2.5f);
        ImGui::TableSetupColumn("Detail",ImGuiTableColumnFlags_WidthFixed,4*ImGui::GetFontSize());
        ImGui::TableHeadersRow();
        const bool filtered=archiveType_ || *archiveFilter_;
        if (filtered && (lastArchiveType_!=archiveType_ || lastArchiveFilter_!=archiveFilter_)) {
            matchingRows_.clear();
            for (size_t i=archive_.size();i>0;--i) {
                const auto& r=archive_[i-1];
                if (archiveType_ && int(r.type)+1!=archiveType_) continue;
                if (*archiveFilter_ && r.name.find(archiveFilter_)==std::string::npos &&
                    r.remote.find(archiveFilter_)==std::string::npos && r.local.find(archiveFilter_)==std::string::npos) continue;
                matchingRows_.push_back(i);
            }
            lastArchiveType_=archiveType_;
            lastArchiveFilter_=archiveFilter_;
        }
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(filtered ? matchingRows_.size() : archive_.size()));
        while (clip.Step()) for (int at=clip.DisplayStart;at<clip.DisplayEnd;++at) {
            const size_t i=filtered ? matchingRows_[at] : archive_.size()-at;
            const auto& r=archive_[i-1];
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("%lld", (long long)r.utc);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(historyNames[size_t(r.type)].data());
            ImGui::TableNextColumn();
            if (r.pid) ImGui::Text("%d  %s",r.pid,r.name.c_str());
            else ImGui::TextUnformatted(r.name.c_str());
            ImGui::TableNextColumn(); ImGui::Text("%s  %s",r.source.c_str(),r.status.c_str());
            ImGui::TableNextColumn();
            auto fields=historyFields(r.type);
            if (r.type==HistoryType::Endpoints)
                ImGui::Text("%s  ->  %s",r.local.c_str(),r.remote.c_str());
            else if (r.type==HistoryType::Traffic && r.values[0]<0)
                ImGui::Text("TCP %.0f  UDP %.0f  |  rates unavailable",r.values[3],r.values[4]);
            else {
                bool visible=false;
                for (size_t j=0;j<fields.size();++j) if (r.values[j]>=0) {
                    if (visible) ImGui::SameLine();
                    ImGui::Text("%s %.4g",fields[j].data(),r.values[j]);
                    if (visible) break;
                    visible=true;
                }
                if (!visible) ImGui::TextDisabled("-");
            }
            ImGui::TableNextColumn();
            ImGui::PushID(int(i));
            if (ImGui::SmallButton("View")) ImGui::OpenPopup("Fields");
            ImGui::SetNextWindowSize({std::min(ImGui::GetFontSize()*32,ImGui::GetIO().DisplaySize.x-ImGui::GetFontSize()),0});
            ImGui::SetNextWindowSizeConstraints({0,0},ImGui::GetIO().DisplaySize-ImVec2(12,12));
            if (ImGui::BeginPopup("Fields")) {
                ImGui::TextWrapped("%s",r.name.c_str());
                if (r.start) ImGui::TextWrapped("Start token %llu",(unsigned long long)r.start);
                if (r.type==HistoryType::Endpoints) ImGui::TextWrapped("%s -> %s",r.local.c_str(),r.remote.c_str());
                for (size_t j=0;j<fields.size();++j) {
                    if (r.values[j]<0) ImGui::TextDisabled("%s  n/a",fields[j].data());
                    else ImGui::Text("%s  %.12g",fields[j].data(),r.values[j]);
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void App::renderHistoryTab() {
    if (sink_) {
        ImGui::TextWrapped("Encrypted vault   |   %llu rows committed   |   target %d ms   |   %s",
                    (unsigned long long)sink_->committed(),plan_.intervalMs,
                    sink_->failed() ? "WRITE ERROR" : sink_->stopped() ? "recording stopped" : "writer enabled");
        ImGui::TextWrapped("One sample per live update at most. Pausing stops collection. Session controls and rules stay in RAM.");
    } else if(unlocked_) ImGui::TextWrapped("Read-only vault. Session samples stay in memory.");
    else if (ImGui::CollapsingHeader("Record encrypted history")) {
        ImGui::TextWrapped("This session stays in memory. Create a vault with nerkuri-recorder init, then launch the app with --vault DIR --pin HEX. Add --unlock for a preview.");
    }
    if (unlocked_) {
        if (ImGui::Button(historyView_ ? "View live session" : "View decrypted history")) historyView_=!historyView_;
        if (historyView_) { renderArchive(); return; }
    }
    if (!historyLoaded_) refreshHistoryFromDb();

    const float unit=ImGui::GetFontSize();
    const float available=ImGui::GetContentRegionAvail().x;
    const char* ranges[]={"Last hour","Last 6 hours","Last 24 hours","Last 7 days","Last 30 days","All samples"};
    ImGui::SetNextItemWidth(8.8f*unit);
    if (ImGui::Combo("##session-window",&histTimeframeIdx_,ranges,6)) refreshHistoryFromDb();
    if (available>15*unit) ImGui::SameLine();
    if (ImGui::Button("Refresh")) refreshHistoryFromDb();
    if(available>22*unit || available<=15*unit) ImGui::SameLine();
    if(ImGui::Button("Session")) ImGui::OpenPopup("##session-menu");
    if(ImGui::BeginPopup("##session-menu")) {
        if(ImGui::MenuItem("Remove samples older than 7 days")) { db_.pruneOlderThan(7); refreshHistoryFromDb(); }
        if(ImGui::MenuItem("Compact memory")) { db_.checkpointAndVacuum(); refreshHistoryFromDb(); }
        ImGui::EndPopup();
    }
    if (dbStats_.cpuRows || dbStats_.diskRows || dbStats_.gpuRows || dbStats_.powerRows)
        ImGui::TextWrapped("Session rows     CPU %llu     Disk %llu     GPU %llu     Power %llu\n%s  to  %s",
        (unsigned long long)dbStats_.cpuRows, (unsigned long long)dbStats_.diskRows,
        (unsigned long long)dbStats_.gpuRows, (unsigned long long)dbStats_.powerRows,
        dbStats_.oldestTimestamp.empty() ? "-" : dbStats_.oldestTimestamp.c_str(),
        dbStats_.newestTimestamp.empty() ? "-" : dbStats_.newestTimestamp.c_str());

    ImGui::Spacing();

    // Historical SQLite Charts
    if (!historyPoints_.empty()) {
        const int n = static_cast<int>(historyPoints_.size());
        const double historyEpoch = historyPoints_.front().captureEpochSec;
        std::vector<double> xs(static_cast<size_t>(n)), gpuXs(static_cast<size_t>(n));
        std::vector<double> cpuY(static_cast<size_t>(n)), memY(static_cast<size_t>(n)),
                            gpuY(static_cast<size_t>(n)), upY(static_cast<size_t>(n)),
                            dnY(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            size_t idx = static_cast<size_t>(i);
            xs[idx]   = historyPoints_[idx].epochOffsetSec / 60.0; // minutes
            cpuY[idx] = historyPoints_[idx].cpuUsage;
            memY[idx] = historyPoints_[idx].memUsage;
            const auto utc = historyPoints_[idx].gpuCompletedUtcUs;
            gpuXs[idx] = utc && historyEpoch>0 ? (utc/1e6-historyEpoch)/60.0 : xs[idx];
            gpuY[idx] = historyPoints_[idx].gpuUsage<0 ? std::numeric_limits<float>::quiet_NaN() : historyPoints_[idx].gpuUsage;
            upY[idx]  = historyPoints_[idx].netUpload;
            dnY[idx]  = historyPoints_[idx].netDownload;
        }

        const bool split=available>unit*68;
        float halfW=split?(available-ImGui::GetStyle().ItemSpacing.x)*.5f:available;
        const bool compact=ImGui::GetWindowHeight()<unit*14 || halfW<unit*25;
        const float height=std::min(std::clamp(halfW*.35f,unit*10,unit*18),std::max(6*unit,ImGui::GetWindowHeight()-unit));
        const int flags=ImPlotFlags_NoTitle|ImPlotFlags_NoFrame;
        if (ImPlot::BeginPlot("##utilization", ImVec2(halfW,height),flags)) {
            ImPlot::SetupAxes(compact?"Minutes":"Elapsed (min)", nullptr, ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_Lock);
            ImPlot::SetupAxisFormat(ImAxis_Y1,"%.0f%%");
            ImPlot::SetupAxisLimits(ImAxis_Y1, -4, 104, ImGuiCond_Always);
            ImPlot::SetupAxisTicks(ImAxis_Y1,0.,100.,compact?3:5);
            ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_Horizontal | ImPlotLegendFlags_Outside);
            ImPlot::SetNextLineStyle(Theme::AccentInk, 2.0f);
            ImPlot::PlotLine("CPU", xs.data(), cpuY.data(), n);
            ImPlot::SetNextLineStyle(Theme::AccentBlue, 2.0f);
            ImPlot::PlotLine("RAM", xs.data(), memY.data(), n);
            ImPlot::SetNextLineStyle(Theme::AccentPurple, 2.0f);
            ImPlot::PlotLine(uiData_.gpu.gpus.size()>1?"Busiest GPU":"GPU", gpuXs.data(), gpuY.data(), n);
            ImPlot::EndPlot();
        }
        if(split) ImGui::SameLine();
        if (ImPlot::BeginPlot("##net-history", ImVec2(halfW,height),flags)) {
            ImPlot::SetupAxes(compact?"Minutes":"Elapsed (min)", nullptr, ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_AutoFit | ImPlotAxisFlags_LockMin);
            ImPlot::SetupAxisFormat(ImAxis_Y1, RateFormatter, nullptr);
            ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_Horizontal | ImPlotLegendFlags_Outside);
            ImPlot::SetNextLineStyle(Theme::AccentGreen, 2.0f);
            ImPlot::PlotLine("Upload",   xs.data(), upY.data(), n);
            ImPlot::SetNextLineStyle(Theme::AccentOrange, 2.0f);
            ImPlot::PlotLine("Download", xs.data(), dnY.data(), n);
            ImPlot::EndPlot();
        }
    } else {
        ImGui::TextWrapped("No samples in this range yet. Refresh after the next session snapshot.");
    }

    ImGui::Spacing();

    if (sink_ || unlocked_) ImGui::TextWrapped("To export decrypted data, use nerkuri-recorder export.");
}

// ---------------------------------------------------------------------------
// 11. SYSTEM & HARDWARE TAB — Complete Computer Inventory
// ---------------------------------------------------------------------------

void App::renderSystemTab() {
    const float unit=ImGui::GetFontSize();
    const auto& s = uiData_.systemInfo;
    constexpr const char* labels[]={"System","Displays","Devices"};
    sectionPicker("##inventory",systemPage_,labels,3);
    ImGui::PushID(systemPage_);
    ImGui::BeginChild("##inventory-content");
    const float availW=ImGui::GetContentRegionAvail().x;
    if (systemPage_==0) {
        Theme::StatusPill(s.isElevated ? "Administrator" : "Standard user",
                          s.isElevated ? Theme::AccentOrange : Theme::TextSecondary());
        if (s.secureBoot>=0) {
            if (availW>unit*19) ImGui::SameLine(0,unit);
            Theme::StatusPill(s.secureBoot ? "Secure Boot on" : "Secure Boot off",
                              s.secureBoot ? Theme::AccentGreen : Theme::AccentYellow);
        }
        const bool stack=availW<24*unit;
        auto kvRow=[stack](const char* k,const char* v) {
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_Text,Theme::TextSecondary());
            ImGui::TextWrapped("%s",k);
            ImGui::PopStyleColor();
            if(!stack) ImGui::TableNextColumn();
            ImGui::TextWrapped("%s",(v && v[0])?v:"Unavailable");
        };
        if (ImGui::BeginTable("##sys_spec",stack?1:2,ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_RowBg)) {
        if(!stack) ImGui::TableSetupColumn("Property",ImGuiTableColumnFlags_WidthFixed,unit*11);
        ImGui::TableSetupColumn("Value",ImGuiTableColumnFlags_WidthStretch);
        kvRow("Operating System", s.osName.c_str());
        kvRow("OS Version",       s.osVersion.c_str());
        kvRow("Kernel",           s.kernelVersion.c_str());
        kvRow("Hostname / User",  (s.hostname + "  (" + s.username + ")").c_str());
        kvRow("Architecture",     s.arch.c_str());
        kvRow("Chassis",          s.chassisType.c_str());
        kvRow("Virtualization",   s.virtualization.c_str());
        kvRow("System OEM",       (s.systemVendor + " " + s.systemModel).c_str());
        kvRow("Motherboard",      (s.motherboardVendor + " " + s.motherboardModel).c_str());
        kvRow("BIOS / UEFI",      (s.biosVendor + " " + s.biosVersion + "  (" + s.biosDate + ")").c_str());
        kvRow("CPU Model",        s.cpuModel.c_str());
        kvRow("CPU ISA Features", s.cpuFeatures.c_str());

        char cores[64];
        std::snprintf(cores, sizeof(cores), "%d physical / %d logical", s.cpuPhysicalCores, s.cpuLogicalCores);
        kvRow("CPU Topology", cores);

        if (s.l1CacheKB > 0) {
            char cache[128];
            std::snprintf(cache, sizeof(cache), "L1 %u KB (I:%u / D:%u) | L2 %u KB | L3 %u KB",
                          s.l1CacheKB, s.l1InstCacheKB, s.l1DataCacheKB, s.l2CacheKB, s.l3CacheKB);
            kvRow("CPU Cache", cache);
        }

        char ram[32];
        Theme::FormatBytes(s.totalRAM, ram, sizeof(ram));
        kvRow("Total RAM", ram);
        kvRow("Primary GPU", s.gpuModel.c_str());

        char upBuf[48];
        Theme::FormatDuration(static_cast<int64_t>(s.uptimeSeconds), upBuf, sizeof(upBuf));
        kvRow("Uptime", upBuf);

        ImGui::EndTable();
    }
    } else if(systemPage_==1) {
        if(s.displays.empty()) ImGui::TextWrapped("No displays reported.");
        for (const auto& disp:s.displays) {
            ImGui::TextWrapped("%s",disp.name.c_str());
            if(disp.refreshHz>0)
                ImGui::TextWrapped("%d x %d    %d Hz    %s",disp.widthPx,disp.heightPx,disp.refreshHz,disp.isPrimary?"Primary":"Secondary");
            else ImGui::TextWrapped("%d x %d    %s",disp.widthPx,disp.heightPx,disp.isPrimary?"Primary":"Secondary");
            ImGui::Separator();
        }
    } else {
    if (!uiData_.diagnostics.hardwareChanges.empty()) {
        ImGui::TextWrapped("Hardware changes since baseline");
        for(const auto& ch:uiData_.diagnostics.hardwareChanges) {
            ImGui::TextWrapped("%s    %s",ch.timestamp.c_str(),ch.component.c_str());
            ImGui::TextWrapped("Previous    %s",ch.previousValue.c_str());
            ImGui::TextWrapped("Current    %s",ch.currentValue.c_str());
            ImGui::Separator();
        }
    } else {
        ImGui::TextWrapped("No hardware changes reported.");
    }
    ImGui::Text("%zu %s",s.devices.size(),s.devices.size()==1?"device":"devices");
    if(availW>unit*28) ImGui::SameLine();
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x,unit*16));
    ImGui::InputTextWithHint("##hwf", "Filter devices...", hwFilter_, sizeof(hwFilter_));

    const bool compact=availW<unit*46;
    if (ImGui::BeginTable("##hwdevs",compact?1:4,
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
            ImVec2(0, std::max(unit*5,ImGui::GetContentRegionAvail().y)))) {
        if (!compact) {
            ImGui::TableSetupScrollFreeze(0,1);
            ImGui::TableSetupColumn("Category",ImGuiTableColumnFlags_WidthStretch,1.f);
            ImGui::TableSetupColumn("Device",ImGuiTableColumnFlags_WidthStretch,2.5f);
            ImGui::TableSetupColumn("Vendor",ImGuiTableColumnFlags_WidthStretch,1.4f);
            ImGui::TableSetupColumn("Driver",ImGuiTableColumnFlags_WidthStretch,1.2f);
            ImGui::TableHeadersRow();
        }
        for (const auto& dev : s.devices) {
            if (hwFilter_[0] &&
                !containsCaseInsensitive(dev.name,     hwFilter_) &&
                !containsCaseInsensitive(dev.category, hwFilter_) &&
                !containsCaseInsensitive(dev.vendor,   hwFilter_)) {
                continue;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if(compact) {
                ImGui::TextWrapped("%s",dev.name.c_str());
                ImGui::PushStyleColor(ImGuiCol_Text,Theme::TextSecondary());
                ImGui::TextWrapped("%s    %s    %s",dev.category.c_str(),dev.vendor.c_str(),dev.driver.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::TextWrapped("%s",dev.category.c_str());
                ImGui::TableNextColumn(); ImGui::TextWrapped("%s",dev.name.c_str());
                ImGui::TableNextColumn(); ImGui::TextWrapped("%s",dev.vendor.c_str());
                ImGui::TableNextColumn(); ImGui::TextWrapped("%s",dev.driver.c_str());
            }
        }
        ImGui::EndTable();
    }
    }
    ImGui::EndChild();
    ImGui::PopID();
}

void App::selectProcess(int pid) {
    selectedPid_=-1;
    selectedStartTime_=0;
    for (const auto& p:uiData_.process.processes) {
        if (p.pid!=pid) continue;
        selectedPid_=pid;
        selectedStartTime_=p.startTime;
        break;
    }
}
