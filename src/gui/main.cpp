/**
 * @file main.cpp
 * @brief Entry point & event-driven GLFW loop for Nerkuri.
 */

#include "app.h"
#include "../recorder/password.h"
#include <charconv>
#include "embedded_fonts.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "implot.h"

#include <GLFW/glfw3.h>
#ifdef _WIN32
#include "windows_renderer.h"
#include <appmodel.h>
#include <shobjidl.h>
namespace { struct RendererUnavailable {}; }
#else
#include "imgui_impl_opengl3.h"
#endif
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>

// GLFW callbacks and rendering both run on the main thread.
static std::chrono::steady_clock::time_point gLastInputTime;

static void markInputActive() {
    gLastInputTime = std::chrono::steady_clock::now();
}

static void glfwErrorCB(int err, const char* desc) {
    std::fprintf(stderr, "GLFW error %d: %s\n", err, desc);
}

bool App::init(bool useGpu) {
    glfwSetErrorCallback(glfwErrorCB);
    if (!glfwInit()) return false;

    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode* mode = monitor ? glfwGetVideoMode(monitor) : nullptr;
    int scrW = mode ? mode->width  : 1920;
    int scrH = mode ? mode->height : 1080;

    int workX=0, workY=0;
    if (monitor) glfwGetMonitorWorkarea(monitor, &workX, &workY, &scrW, &scrH);
    const int winW = std::clamp(int(scrW * 0.78f), std::min(1120,scrW), scrW);
    const int winH = std::clamp(int(scrH * 0.82f), std::min(740,scrH), scrH);

#ifdef _WIN32
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
#else
    glfwWindowHint(GLFW_DEPTH_BITS, 0);
    glfwWindowHint(GLFW_STENCIL_BITS, 0);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#endif
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_FALSE);
#ifdef _WIN32
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
#endif
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif

#ifdef __linux__
    glfwWindowHintString(GLFW_X11_CLASS_NAME, "Nerkuri");
    glfwWindowHintString(GLFW_X11_INSTANCE_NAME, "nerkuri");
#endif
    window_ = glfwCreateWindow(winW, winH, "Nerkuri", nullptr, nullptr);
    if (!window_) {
        glfwTerminate();
        return false;
    }

#ifdef __linux__
    static unsigned char pixels[] = {
#include "nerkuri_icon.inc"
    };
    static_assert(sizeof(pixels) == 32 * 32 * 4);
    GLFWimage icon{32, 32, pixels};
    glfwSetWindowIcon(window_, 1, &icon);
#endif
    fitDesktop(workX,workY,scrW,scrH,false);

#ifndef _WIN32
    glfwMakeContextCurrent(window_);
    glfwSwapInterval(1);
#endif

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigMemoryCompactTimer = 3.f;
    io.Fonts->Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight | ImFontAtlasFlags_NoMouseCursors;

    // Install these first so the ImGui backend chains them. Detect input
    // before the next wait, including short key presses and wheel events.
    glfwSetKeyCallback(window_, [](GLFWwindow*, int, int, int, int) { markInputActive(); });
    glfwSetCharCallback(window_, [](GLFWwindow*, unsigned) { markInputActive(); });
    glfwSetMouseButtonCallback(window_, [](GLFWwindow*, int, int, int) { markInputActive(); });
    glfwSetCursorPosCallback(window_, [](GLFWwindow*, double, double) { markInputActive(); });
    glfwSetScrollCallback(window_, [](GLFWwindow*, double, double) { markInputActive(); });
    glfwSetWindowFocusCallback(window_, [](GLFWwindow*, int) { markInputActive(); });
#ifdef _WIN32
    ImGui_ImplGlfw_InitForOther(window_, true);
#else
    ImGui_ImplGlfw_InitForOpenGL(window_, true);
    ImGui_ImplOpenGL3_Init("#version 330 core");
#endif
    desktop_.init(window_); // subclass after ImGui, remove before ImGui shutdown
#ifdef _WIN32
    security_.startBackgroundVerification();
    glfwShowWindow(window_);
#endif

    updateAppearance();

    // Core subsystems

#ifdef _WIN32
    // Prime the sensor worker alongside normal startup. The first frame
    // may still be waiting for the firmware and must not block on it.
    startWall_ = std::chrono::steady_clock::now();
    sensorSampler_ = std::make_unique<rm::SensorSampler>(createSensors);
    sensorSampler_->request(0);
    cpu_     = createCPU(CpuThermals::External);
#else
    cpu_     = createCPU();
#endif
    memory_  = createMemory();
    network_ = createNetwork();
    if (network_) network_->setEstatsOptIn(plan_.estats);
    disk_    = createDisk();
#ifdef _WIN32
    diskSampler_ = std::make_unique<rm::DiskSampler>(disk_.get());
    diskSampler_->request(0);
#endif
    if (useGpu) gpu_ = createGPU();
    process_ = createProcessManager();
#ifndef _WIN32
    sensors_ = createSensors();
#endif

    if (memory_ && process_) memory_->useExternalProcesses();
    if (!db_.initialize()) {
        std::fputs("In-memory workspace unavailable.\n",stderr);
        return false;
    }

    // Session-local settings and controls never restore untrusted automation.
    sysInfo_.update();
    db_.checkAndUpdateHardwareBaseline(sysInfo_.snapshot());
    hwChanges_ = db_.loadHardwareChanges(50);

    intel_.setIncidentCallback([this](const IncidentSnapshot& inc) {
        Logger::warn("FLIGHT RECORDER CAPTURE: [" + inc.triggerCategory + "] " + inc.summary);
        if (desktopNotifEnabled_.load() && inc.triggerCategory != "Manual") {
            desktop_.showNotification("Nerkuri", "A diagnostic incident was recorded.");
        }
    });

    alerts_.setCallback([this](const AlertEvent& ev) {
        intel_.notifyAlertFired(ev);
        if (desktopNotifEnabled_.load()) {
            desktop_.showNotification("Nerkuri", "A resource alert was triggered.");
        }
        Logger::warn("ALERT: " + ev.message);
    });

    netProbe_.start();

#ifndef _WIN32
    startWall_ = std::chrono::steady_clock::now();
#endif
    markInputActive();

    Logger::log(std::string("GUI initialised on ") + rm::platformName());
    return true;
}

// GLFW uses physical pixels for desktop coordinates on Windows and points
// on Retina. Rasterize at framebuffer density without scaling text twice.
void App::updateAppearance() {
    float dx=1, dy=1;
    int w=0, h=0, fw=0, fh=0;
    glfwGetWindowContentScale(window_, &dx, &dy);
    glfwGetWindowSize(window_, &w, &h);
    glfwGetFramebufferSize(window_, &fw, &fh);
    if (w<=0 || h<=0 || fw<=0 || fh<=0) return;
    const float density = std::max(1.f, std::round(float(fw) / w));
    const float dpi = std::max(1.f, std::max(dx,dy) / density);
    if (!styleDirty_ && dpiScale_ == dpi && rasterDensity_ == density) return;
    const float scale = dpi * zoom_ / 100.f;
    const bool fontsChanged = !fontUi_ || fontUi_->FontSize != std::round(14.f * scale)
                              || rasterDensity_ != density;
    styleDirty_ = false;
    dpiScale_ = dpi;
    rasterDensity_ = density;
    Theme::Apply(darkMode_, highContrast_);
    ImGui::GetStyle().ScaleAllSizes(scale);
    if (!fontsChanged) return;
    ImGuiIO& io = ImGui::GetIO();
#ifdef _WIN32
    io.Fonts->SetTexID(nullptr);
#else
    ImGui_ImplOpenGL3_DestroyFontsTexture();
#endif
    io.Fonts->Clear();
    ImFontConfig uiCfg;
    uiCfg.OversampleH = 2;
    uiCfg.OversampleV = 1;
    uiCfg.RasterizerDensity = rasterDensity_;
    fontUi_ = io.Fonts->AddFontFromMemoryCompressedTTF(
        PlexRegular_compressed_data, PlexRegular_compressed_size,
        std::round(14.0f * scale), &uiCfg);

    ImFontConfig kpiCfg;
    kpiCfg.OversampleH = 2;
    kpiCfg.OversampleV = 1;
    kpiCfg.RasterizerDensity = rasterDensity_;
    fontKpi_ = io.Fonts->AddFontFromMemoryCompressedTTF(
        PlexMedium_compressed_data, PlexMedium_compressed_size,
        std::round(21.0f * scale), &kpiCfg);

    ImFontConfig monoCfg;
    monoCfg.OversampleH = 2;
    monoCfg.OversampleV = 1;
    monoCfg.RasterizerDensity = rasterDensity_;
    fontMono_ = io.Fonts->AddFontFromMemoryCompressedTTF(
        CousineRegular_compressed_data, CousineRegular_compressed_size,
        std::round(13.0f * scale), &monoCfg);

    io.FontDefault = fontUi_;
}

void App::run() {
#ifdef _WIN32
    WindowsRenderer renderer;
    bool havePresented = false;
    std::chrono::steady_clock::time_point nextInputFrame{};
#endif
    running_.store(true);
    collectorThread_ = std::jthread([this](std::stop_token stop){collectorLoop(stop);});

    ImGuiIO& io = ImGui::GetIO();
    while (!glfwWindowShouldClose(window_) && running_.load()) {
        if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) {
            hudDragging_ = false;
#ifdef _WIN32
            renderer.release();
#endif
#ifdef _WIN32
            glfwWaitEventsTimeout(gameHud_.active() ? 0.25 : 1.0);
#else
            glfwWaitEventsTimeout(1.0);
#endif
        } else if (hudDragging_ || io.MouseDown[0] || io.MouseDown[1]) {
            // Keep held controls responsive even with a stationary pointer.
            // A release, pointer event or new sample wakes us early.
            glfwWaitEventsTimeout(1.0 / 60.0);
        } else if (std::chrono::steady_clock::now() - gLastInputTime < std::chrono::milliseconds(450)) {
            // Allow follow-up frames for tooltips and queued input without
            // repainting at display speed after every event.
            glfwWaitEventsTimeout(1.0 / 30.0);
        } else {
            // Each published sample posts an event. Input and window changes
            // also wake this wait immediately. Keep a fallback for background
            // status changes while paused and a shorter one for the text caret.
#ifdef _WIN32
            glfwWaitEventsTimeout(io.WantTextInput || gameHud_.active() ? 0.25 : 1.25);
#else
            glfwWaitEventsTimeout(io.WantTextInput ? 0.25 : 1.25);
#endif
        }

#ifdef _WIN32
        // Coalesce bursts of pointer events on high-refresh displays. A new
        // sample, close or minimize bypasses the input-only frame cap.
        while (!glfwWindowShouldClose(window_) &&
               !glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) {
            const auto remaining = nextInputFrame - std::chrono::steady_clock::now();
            if (remaining <= std::chrono::steady_clock::duration::zero()) break;
            {
                std::lock_guard lock(dataMtx_);
                if (sampleSeq_ != lastConsumedSeq_ && sharedEpoch_ == samplingEpoch_.load()) break;
            }
            // GLFW on Windows truncates waits to whole milliseconds.
            const auto wait = std::chrono::ceil<std::chrono::milliseconds>(remaining);
            glfwWaitEventsTimeout(wait.count() * 0.001);
        }
#endif
        if (glfwWindowShouldClose(window_)) break;
        // Keep the chart timeline current even when the window has no surface.
        consumeLatestSample();
#ifdef _WIN32
        if (gameHud_.active()) gameHud_.update(uiData_, paused_.load());
#endif
        if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) {
            networkVisible_.store(false, std::memory_order_relaxed);
            continue;
        }
        int width = 0, height = 0;
        glfwGetFramebufferSize(window_, &width, &height);
        if (width <= 0 || height <= 0) continue;

        updateAppearance();
#ifdef _WIN32
        nextInputFrame = std::chrono::steady_clock::now() + std::chrono::microseconds(16667);
        if (!renderer.prepare(window_, width, height, miniHudMode_)) {
            if (!havePresented) throw RendererUnavailable{};
            // A driver reset during a live session must not stop recording.
            glfwWaitEventsTimeout(0.25);
            continue;
        }
#else
        ImGui_ImplOpenGL3_NewFrame();
#endif
        // The backend owns the texture. Retain the font configuration for
        // device recovery, but free both temporary raster copies after upload.
        if (io.Fonts->TexID && io.Fonts->TexPixelsAlpha8) io.Fonts->ClearTexData();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        render();
        networkVisible_.store(!miniHudMode_ && page_ == 4, std::memory_order_relaxed);

        ImGui::Render();
        int fbW = 0, fbH = 0;
        glfwGetFramebufferSize(window_, &fbW, &fbH);
        // Caption buttons and HUD shortcuts can change the window in render().
        if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) continue;
        if (width != fbW || height != fbH) {
            markInputActive();
            continue;
        }
#ifdef _WIN32
        if (!renderer.present(Theme::BgDark())) {
            glfwWaitEventsTimeout(0.25);
            continue;
        }
        havePresented = true;
#else
        glViewport(0, 0, fbW, fbH);
        ImVec4 bg = Theme::BgDark();
        glClearColor(bg.x, bg.y, bg.z, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window_);
#endif
    }

    running_.store(false);
}

void App::shutdown() {
    if (shutdownDone_.exchange(true)) return; // Idempotent — never logs twice!

    running_.store(false);
    collectorThread_.request_stop();
    if (collectorThread_.joinable()) collectorThread_.join();
#ifdef _WIN32
    gameHud_.stop();
    if (gpuSampler_) gpuSampler_->requestStop();
    if (sensorSampler_) sensorSampler_->requestStop();
    if (diskSampler_) diskSampler_->requestStop();
#endif
    if (sink_) sink_->finish();
    if (network_) network_->setTrafficEnabled(false);
    netProbe_.stop();
    desktopNotifEnabled_.store(false);
    intel_.resetTiming();
    if (process_ && !automator_.restorePriorities(*process_))
        Logger::warn("One or more temporary priority changes could not be restored");

    intel_.setIncidentCallback(nullptr);
    alerts_.setCallback(nullptr);
    desktop_.shutdown();

    if (window_) {
#ifndef _WIN32
        ImGui_ImplOpenGL3_Shutdown();
#endif
        ImGui_ImplGlfw_Shutdown();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
        glfwDestroyWindow(window_);
        glfwTerminate();
        window_ = nullptr;
    }

#ifdef _WIN32
    // Driver calls cannot safely be cancelled. Close the vault, undo any
    // temporary controls and release the window before waiting for them.
    sensorSampler_.reset();
    diskSampler_.reset();
    gpuSampler_.reset();
#endif
    Logger::log("GUI shutdown complete");
    Logger::shutdown();
}

#ifdef _WIN32
using GuiArg = const wchar_t*;
int wmain(int argc, wchar_t** argv) {
    // Windows assigns the taskbar identity for MSIX installs.
    UINT32 packageLength = 0;
    if (GetCurrentPackageFullName(&packageLength, nullptr) == APPMODEL_ERROR_NO_PACKAGE)
        SetCurrentProcessExplicitAppUserModelID(L"Teloxico.Nerkuri");
    DWORD process;
    if (argc == 1 && GetConsoleProcessList(&process, 1) == 1) FreeConsole();
#else
using GuiArg = const char*;
int main(int argc, char** argv) {
#endif
    using namespace rm::recorder;
    Logger::disableFileOutput();
    Logger::setConsoleOutput(false);
    try {
#ifdef _WIN32
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) return EXIT_FAILURE;
#endif
        bool noDb=false, useGpu=true, unlock=false, view=false, pipe=false;
        Vault vault;
        HistoryPlan plan;
        auto invalid=[](){throw std::invalid_argument("Invalid GUI options. See --help.");};
        for (int i=1; i<argc; ++i) {
            const auto arg=Path(argv[i]);
            auto value=[&]() -> GuiArg {
                if (++i>=argc || !argv[i][0] || (argv[i][0]=='-' && argv[i][1]=='-')) invalid();
                return argv[i];
            };
            if (arg=="--no-db") noDb=true;
            else if (arg=="--no-gpu") useGpu=false;
            else if (arg=="--process-network") plan.traffic=true;
            else if (arg=="--enable-estats") plan.estats=true;
            else if (arg=="--processes") plan.processes=true;
            else if (arg=="--endpoints") plan.endpoints=true;
            else if (arg=="--vault" && vault.path.empty()) vault.path=std::filesystem::absolute(Path(value()));
            else if (arg=="--pin" && vault.pin.empty()) vault.pin=Path(value()).string();
            else if (arg=="--expect" && vault.checkpoint.empty()) vault.checkpoint=Path(value()).string();
            else if (arg=="--unlock") unlock=true;
            else if (arg=="--view-only") view=unlock=true;
            else if (arg=="--password-stdin") pipe=true;
            else if (arg=="--history-ms" || arg=="--history-limit" || arg=="--rotate-mib") {
                auto str=Path(value()).string();
                int num{};
                auto parsed=std::from_chars(str.data(),str.data()+str.size(),num);
                if (parsed.ec!=std::errc{} || parsed.ptr!=str.data()+str.size() || num<=0) invalid();
                if (arg=="--history-ms") plan.intervalMs=num;
                else if (arg=="--rotate-mib") vault.rotateBytes=uint64_t(num)<<20;
                else plan.limit=static_cast<unsigned>(num);
            } else if (arg=="--help") {
                std::puts("Nerkuri [--no-db] [--no-gpu] [--process-network [--enable-estats]]\n"
                    "  [--vault DIR --pin HEX [--expect RECEIPT] [--unlock | --view-only] [--password-stdin]\n"
                    "   [--processes] [--endpoints] [--history-ms N] [--history-limit N] [--rotate-mib N]]\n"
                    "Default session is memory only. --no-db also skips periodic RAM snapshots.\n"
                    "Use nerkuri-recorder init first. A vault records encrypted history unless --view-only.\n"
                    "--unlock reads recent history once. Password input is hidden or supplied by pipe.\n"
                    "Portable Windows builds with --enable-estats may enable TCP counters until socket close with existing rights.");
                return EXIT_SUCCESS;
            } else invalid();
        }
        if (vault.path.empty()!=vault.pin.empty() || (pipe && !unlock) ||
            (vault.path.empty() && (unlock || plan.endpoints || plan.processes || !vault.checkpoint.empty())) ||
            ((view || vault.path.empty()) && vault.rotateBytes) ||
            (view && (plan.processes || plan.endpoints)) || (noDb && !vault.path.empty())) invalid();
        plan.gpu=useGpu;
        plan.validate();
        std::vector<HistoryRow> archive;
        std::unique_ptr<HistorySink> sink;
        if (!vault.path.empty()) {
#ifdef _WIN32
            if (vault.path.root_name().native().size()!=2 ||
                vault.path.relative_path().native().find(L':')!=std::wstring::npos) invalid();
#endif
            if (vault.pin.size()!=96) invalid();
            if (unlock) {
                Password password;
                password.read(pipe,"History passphrase: ");
                archive=recentHistory(vault,password.view());
            }
            if (!view) sink=std::make_unique<HistorySink>(vault);
        }
        App app(plan,std::move(sink),std::move(archive),unlock,noDb);
        if (!app.init(useGpu)) {
            std::fprintf(stderr, "Failed to initialise Nerkuri.\n");
            return EXIT_FAILURE;
        }
        app.run();
        app.shutdown();
        if (app.historyFailed()) throw std::runtime_error("history could not be saved");
        return EXIT_SUCCESS;
#ifdef _WIN32
    } catch (const RendererUnavailable&) {
        std::fputs("Unable to create a Direct3D 11 window with hardware or software rendering.\n", stderr);
#endif
    } catch (const std::invalid_argument&) {
        std::fputs("Invalid options or password format. See --help.\n",stderr);
    } catch (const std::exception&) {
        std::fputs("Unable to open, verify or save the requested session. Check vault credentials, locks and storage.\n",stderr);
    }
    return EXIT_FAILURE;
}
