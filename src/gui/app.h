/**
 * @file app.h
 * @brief Native ImGui + ImPlot Nerkuri application controller.
 *
 * Concurrency model:
 *   - Background collector thread polls OS monitors + diagnostic engines at
 *     sampleIntervalMs_, evaluates AlertManager, optionally writes SQLite,
 *     then swaps `sharedLatest_` and bumps `sampleSeq_` under `dataMtx_`,
 *     waking the UI via `glfwPostEmptyEvent()`.
 *   - On Windows separate GPU, storage and sensor workers publish timed batches.
 *     The collector is their sole consumer. Shutdown drains history first.
 *   - UI thread moves `sharedLatest_` whenever `sampleSeq_` advances
 *     and pushes samples into UI-owned `ScrollingBuffer`s — no mutex is ever
 *     held during ImPlot rendering.
 */

#pragma once

#include "desktop_integration.h"
#include "game_hud.h"
#include "sample_clock.h"
#include "../recorder/recording.h"
#include "theme.h"
#include "timeline.h"
#include "overview.h"
#include <array>
#include "implot.h"

#include "../core/metrics.h"
#include "../core/platform.h"
#include "../core/cpu/cpu_common.h"
#include "../core/memory/memory_common.h"
#include "../core/network/network_common.h"
#include "../core/disk/disk_sampler.h"
#include "../core/gpu/gpu_sampler.h"
#include "../core/process/process_common.h"
#include "../core/sensors/sensor_sampler.h"
#include "../core/system_info/system_info.h"
#include "../core/alerts/alert_manager.h"
#include "../core/database/database.h"
#include "../core/diagnostics/intelligence_engine.h"
#include "../core/diagnostics/security_auditor.h"
#include "../core/diagnostics/process_automator.h"
#include "../core/diagnostics/network_probe.h"
#include "../core/diagnostics/report_exporter.h"
#include "../utils/logger.h"
#include "../utils/scrolling_buffer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct GLFWwindow;
struct ImFont;

class App {
public:
    App(rm::recorder::HistoryPlan plan, std::unique_ptr<rm::recorder::HistorySink> sink,
        std::vector<rm::recorder::HistoryRow> archive, bool unlocked, bool noSnapshots);
    bool historyFailed() const;
    ~App();

    bool init(bool useGpu = true);
    void run();
    void shutdown();

private:
    GLFWwindow* window_   = nullptr;
    ImFont*     fontUi_   = nullptr;
    ImFont*     fontKpi_  = nullptr;
    ImFont*     fontMono_ = nullptr;

    // ---- Core monitoring & next-gen intelligence modules -------------------
    std::unique_ptr<CPU>            cpu_;
    std::unique_ptr<Memory>         memory_;
    std::unique_ptr<Network>        network_;
    std::unique_ptr<Disk>           disk_;
    std::unique_ptr<GPU>            gpu_;
#ifdef _WIN32
    std::unique_ptr<rm::GpuSampler> gpuSampler_;
    std::unique_ptr<rm::SensorSampler> sensorSampler_;
    std::unique_ptr<rm::DiskSampler> diskSampler_;
#else
    std::unique_ptr<Sensors>        sensors_;
#endif
    std::unique_ptr<ProcessManager> process_;
    SystemInfo                      sysInfo_;
    AlertManager                    alerts_;
    rm::recorder::HistoryPlan plan_;
    std::unique_ptr<rm::recorder::HistorySink> sink_;
    std::vector<rm::recorder::HistoryRow> archive_;
    bool unlocked_{};
    bool historyView_{};
    int lastArchiveType_=-1;
    std::string lastArchiveFilter_;
    std::vector<size_t> matchingRows_;
    char archiveFilter_[96]{};
    int archiveType_{};
    std::atomic<bool> trafficEnabled_{false};
    std::atomic<bool> networkVisible_{false};
    std::atomic<bool> sessionError_{false};
    std::vector<NetworkOwner> networkOwners_;
    uint64_t networkOwnersSeq_ = 0;
    std::string issuePreview_;
    Database                        db_;
    IntelligenceEngine              intel_;
    SecurityAuditor                 security_;
    ProcessAutomator                automator_;
    NetworkProbe                    netProbe_;
    DesktopIntegration              desktop_;

    std::vector<HardwareChangeEvent> hwChanges_;

    // ---- Collector synchronization (strictly separated from UI buffers) ----
    std::jthread       collectorThread_;
    SampleClock        sampleClock_;
    std::atomic<uint64_t> samplingEpoch_{0};
    std::atomic<bool>  running_{false};
    std::atomic<bool>  shutdownDone_{false};
    std::atomic<bool>  paused_{false};
    std::atomic<bool>  dbEnabled_{true};
    std::atomic<bool>  desktopNotifEnabled_{false};
    std::atomic<int>   dbIntervalTicks_{10};
    std::atomic<int>   sampleIntervalMs_{1000};

    mutable std::mutex dataMtx_;
    MetricData         sharedLatest_;
    uint64_t           sampleSeq_ = 0;
    uint64_t           sharedEpoch_ = 0;
    float              sharedTime_ = 0;
    ScrollingBuffer    breaks_{3600};
    bool               breakAfterPause_ = false;

    // ---- UI-thread-only state & ring buffers (ZERO data races!) ------------
    MetricData         uiData_;
    uint64_t           lastConsumedSeq_ = 0;
    std::chrono::steady_clock::time_point startWall_;
    float              elapsedSec_      = 0.0f;
    float              plotWindowSec_   = 120.0f;

    ScrollingBuffer hCpu_{3600}, hCpuUser_{3600}, hCpuSys_{3600};
    ScrollingBuffer hMem_{3600}, hSwap_{3600};
    ScrollingBuffer hNetUp_{3600}, hNetDown_{3600}, hNetRtt_{3600};
    ScrollingBuffer hDiskRead_{3600}, hDiskWrite_{3600};
    // Overview aligns each first delivery with the other lanes for pinning.
    // The dedicated GPU charts use the driver's completion clock.
    ScrollingBuffer hGpuUtil_{3600}, hGpuReads_{3600}, hGpuTemp_{3600}, hGpuMem_{3600};
    ScrollingBuffer hBattery_{3600};
    std::vector<ScrollingBuffer> hCores_;

    // ---- Visual, Navigation, Mini-HUD & Command Palette state --------------
    bool darkMode_            = true;
    bool physicalNicOnly_     = false;
    int  requestedTab_        = -1;
    int  page_ = 0;
    int  settingsPage_ = 0;
    int  systemPage_ = 0, securityPage_ = 0;
    bool openRuleEditor_ = false;
    void sectionPicker(const char* id, int& selected, const char* const* labels, int count);
    void fitDesktop(int x, int y, int width, int height, bool restore);
    int  zoom_ = 100;
    bool styleDirty_ = true;
    bool highContrast_ = false;
    bool showCharts_ = true;
    bool showPeak_ = true;
    bool compactRows_ = false;
#ifdef _WIN32
    GameHud gameHud_;
#endif
    bool miniOnTop_ = true;
    int miniOpacity_ = 100;
    int appliedOpacity_ = 100;
    bool miniFade_ = true;
    bool savedMaximized_ = false;
    bool miniRows_[7] = {true, true, true, false, true, false, false};
    float dpiScale_ = 0, rasterDensity_ = 0;
    static constexpr int pageCount_ = 14;
    static const char* pageName(int index);
    const char* storageLabel() const;
    void updateAppearance();
    void renderSettings();
    void chartRange();
    void renderToolbar();
    void renderSidebar();
    bool sidebarOpen_ = true;
    bool sidebarVisible_ = false;
    float pinnedTime_ = -1;
    char overviewStatus_[40]{};
    bool overviewProcesses_=true, rankByMemory_=false;
    struct {
        uint64_t sample=0;
        float span=-1;
        std::array<timeline::Summary,7> stats{};
        OverviewLeaders leaders;
        uint64_t rankedSample=0;
    } overview_;
    void renderOverviewProcesses();
    void renderMiniReadings();
    void renderTrafficHistory();
    int networkPage_=0, ownerPid_=-1, networkOrder_=0;
    uint64_t ownerStart_=0;
    bool networkActiveOnly_=false;
    void renderStatus();

    // Mini-HUD Always-On-Top Floating Bar (Ctrl+M)
    bool   miniHudMode_   = false;
    int    savedWinX_     = 100, savedWinY_ = 100;
    int    savedWinW_     = 1280, savedWinH_ = 780;
    bool   hudDragging_   = false;
    double hudDragOffX_   = 0.0, hudDragOffY_ = 0.0;

    // Command Palette (Ctrl+K)
    bool showCommandPalette_ = false;
    bool focusCommandInput_  = false;
    char cmdFilter_[128]     = {};

    // Network tab filters & quality probe target
    char connFilter_[128]    = {};
    int  connProtoFilter_    = 0; // 0=All, 1=TCP, 2=TCP6, 3=UDP, 4=UDP6
    int  connStateFilter_    = 0; // 0=All, 1=ESTABLISHED, 2=LISTEN
    void togglePause();
    void captureNow();
    uint64_t lastProbeSession_ = 0;
    int lastProbeCount_ = 0;
    bool invalidProbeTarget_ = false;
    char probeTargetIp_[64]  = "1.1.1.1";

    // Process tab state (Flat / Tree / Grouped by App + safe kill / tree kill)
    char processFilter_[128]      = {};
    int  procViewMode_            = 0; // 0=Flat, 1=Tree, 2=Grouped by App
    bool fullColumns_ = false;
    bool openProcessMenu_ = false;
    void processActions(const ProcessInfo& p);
    int  sortCol_                 = 3; // CPU%
    bool sortAsc_                 = false;
    int  selectedPid_             = -1;
    bool openKillModal_           = false;
    bool openKillTreeModal_       = false;
    uint64_t selectedStartTime_ = 0;
    uint64_t pendingKillStartTime_ = 0;
    void selectProcess(int pid);
    int  pendingKillPid_          = -1;
    char pendingKillName_[128]    = {};
    char processActionStatus_[192]= {};

    // Diagnostics & Flight Recorder tab state
    int  selectedIncidentIdx_  = 0;
    char reportStatus_[224]    = {};

    // Security & Process Automation tab state
    char newAutoPattern_[96]   = {};
    int  newAutoPriorityIdx_   = 0; // Win: 0=Unchanged, 1=Idle..5=High
    bool newAutoSetNice_       = false;
    int  newAutoNice_          = 10;
    int  newAutoPinMode_       = 0; // 0=None, 1=P-Cores, 2=E-Cores
    bool newAutoEcoQos_        = false;
    char secStatus_[192]       = {};

    // Alert tab state
    char  newAlertName_[64]  = {};
    int   newAlertMetric_    = 0;
    float newAlertThresh_    = 85.0f;
    bool  newAlertAbove_     = true;
    int   newAlertSustain_   = 5;

    // History & Vault tab state
    int                       histTimeframeIdx_ = 1; // 0=1h, 1=6h, 2=24h, 3=7d, 4=30d, 5=All
    std::vector<HistoryPoint> historyPoints_;
    DatabaseStats             dbStats_;
    bool                      historyLoaded_    = false;

    void renderArchive();

    // Hardware device filter (System tab)
    char hwFilter_[128] = {};

    // ---- Internal methods --------------------------------------------------
    void collectorLoop(std::stop_token stop);
    void consumeLatestSample();
    void refreshHistoryFromDb();
    void setMiniHudMode(bool enable);

    void render();
    void renderMiniHud();
    void renderCommandPalette();
    void renderOverviewTab();
    void renderDiagnosticsTab();
    void renderCpuTab();
    void renderMemoryTab();
    void renderNetworkTab();
    void renderDiskTab();
    void renderGpuTab();
    void renderSensorsTab();
    void renderProcessTab();
    void renderSecurityAutomationTab();
    void renderAlertTab();
    void renderHistoryTab();
    void renderSystemTab();

    static void plotLine(const char* label, const ScrollingBuffer& buf, const ImVec4& col);
    static void plotShaded(const char* label, const ScrollingBuffer& buf, const ImVec4& col);
    static bool containsCaseInsensitive(const std::string& haystack, const char* needle);
};
