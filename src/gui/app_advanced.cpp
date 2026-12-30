/**
 * @file app_advanced.cpp
 * @brief Compact view, command palette, diagnostics and automation.
 */

#include "app.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

ImVec4 healthColor(int score) {
    if (score >= 80) return Theme::AccentGreen;
    if (score >= 55) return Theme::AccentOrange;
    return Theme::AccentRed;
}

ImVec4 severityPillColor(const std::string& sev) {
    if (sev == "Critical" || sev == "High") return Theme::AccentRed;
    if (sev == "Warning"  || sev == "Medium") return Theme::AccentOrange;
    return Theme::AccentBlue;
}

constexpr const char* kCommands = "##commands";

struct WorkArea {
    int x, y, width, height;
};

// Windowed GLFW windows have no assigned monitor. Use the largest overlap
// with a usable desktop, including desktops to the left of the primary.
WorkArea windowWorkArea(GLFWwindow* window) {
    int x, y, w, h, count;
    glfwGetWindowPos(window, &x, &y);
    glfwGetWindowSize(window, &w, &h);
    WorkArea best{x, y, w, h};
    int64_t largest = -1;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    for (int i = 0; i < count; ++i) {
        WorkArea area{};
        glfwGetMonitorWorkarea(monitors[i], &area.x, &area.y, &area.width, &area.height);
        if (area.width <= 0 || area.height <= 0) continue;
        int dx = std::min(x + w, area.x + area.width) - std::max(x, area.x);
        int dy = std::min(y + h, area.y + area.height) - std::max(y, area.y);
        int64_t overlap = int64_t(std::max(0, dx)) * std::max(0, dy);
        if (overlap > largest) {
            largest = overlap;
            best = area;
        }
    }
    return best;
}

struct MiniLayout {
    float padding, gap, control;
    int width, height;
};

MiniLayout miniLayout(const bool (&rows)[7], const char* storage) {
    const float em = ImGui::GetFontSize();
    const float pad = std::ceil(0.75f * em);
    const float gap = std::ceil(0.4f * em);
    const float control = std::max(28.0f, std::ceil(1.75f * em));
    const float header = control + 3 * gap + ImGui::CalcTextSize("Starting").x
                       + ImGui::CalcTextSize(storage).x;
    const int lines = rows[0] + rows[1] + rows[2] + 2 * rows[3] + 2 * rows[4]
                    + rows[5] + 2 * rows[6];
    return {pad, gap, control,
            int(std::ceil(2 * pad + std::max(16.0f * em, header))),
            int(std::ceil(2 * pad + 2 * control + 4 * gap + 2 + std::max(1, lines) * (em + gap)))};
}

void fitMiniWindow(GLFWwindow* window, const WorkArea& area, const MiniLayout& layout, bool entering) {
    const int w = std::min(layout.width, area.width);
    const int h = std::min(layout.height, area.height);
    int oldX, oldY, oldW, oldH;
    glfwGetWindowPos(window, &oldX, &oldY);
    glfwGetWindowSize(window, &oldW, &oldH);
    int x = oldX, y = oldY;
    if (entering) {
        const int inset = static_cast<int>(layout.padding);
        x = area.x + area.width - w - inset;
        y = area.y + inset;
    }
    if (w != oldW || h != oldH) glfwSetWindowSize(window, w, h);
    x = std::clamp(x, area.x, area.x + area.width - w);
    y = std::clamp(y, area.y, area.y + area.height - h);
    if (x != oldX || y != oldY) glfwSetWindowPos(window, x, y);
}

} // namespace

// GLFW positions the client, while the usable work area must contain the whole frame.
void App::fitDesktop(int x, int y, int width, int height, bool restore) {
    int left=0,top=0,right=0,bottom=0;
    glfwGetWindowFrameSize(window_,&left,&top,&right,&bottom);
    const int maxW=std::max(1,width-left-right), maxH=std::max(1,height-top-bottom);
    int w=0,h=0;
    glfwGetWindowSize(window_,&w,&h);
    const int minW=std::min(880,maxW), minH=std::min(560,maxH);
    glfwSetWindowSizeLimits(window_,minW,minH,GLFW_DONT_CARE,GLFW_DONT_CARE);
    const int targetW=std::clamp(restore?savedWinW_:w,minW,maxW);
    const int targetH=std::clamp(restore?savedWinH_:h,minH,maxH);
    x+=left;
    y+=top;
    const int posX=restore?std::clamp(savedWinX_,x,x+maxW-targetW):x+(maxW-targetW)/2;
    const int posY=restore?std::clamp(savedWinY_,y,y+maxH-targetH):y+(maxH-targetH)/2;
    if(w!=targetW || h!=targetH) glfwSetWindowSize(window_,targetW,targetH);
    glfwSetWindowPos(window_,posX,posY);
}

void App::setMiniHudMode(bool enable) {
    if (!window_ || miniHudMode_ == enable) return;
    const auto area = windowWorkArea(window_);
    miniHudMode_ = enable;
    hudDragging_ = false;

    if (enable) {
        showCommandPalette_ = focusCommandInput_ = false;
        std::memset(cmdFilter_, 0, sizeof(cmdFilter_));
        savedMaximized_ = glfwGetWindowAttrib(window_, GLFW_MAXIMIZED) == GLFW_TRUE;
        if (savedMaximized_) glfwRestoreWindow(window_);
        glfwGetWindowPos(window_, &savedWinX_, &savedWinY_);
        glfwGetWindowSize(window_, &savedWinW_, &savedWinH_);

        glfwSetWindowSizeLimits(window_, GLFW_DONT_CARE, GLFW_DONT_CARE, GLFW_DONT_CARE, GLFW_DONT_CARE);
#ifdef _WIN32
        if (desktop_.customFrame()) desktop_.setCompactFrame(true);
        else
#endif
            glfwSetWindowAttrib(window_, GLFW_DECORATED, GLFW_FALSE);
        glfwSetWindowAttrib(window_, GLFW_FLOATING, miniOnTop_ ? GLFW_TRUE : GLFW_FALSE);
        fitMiniWindow(window_, area, miniLayout(miniRows_, storageLabel()), true);
    } else {
        if (appliedOpacity_ != 100) {
            glfwSetWindowOpacity(window_, 1.f);
            appliedOpacity_ = 100;
        }
        glfwSetWindowAttrib(window_, GLFW_FLOATING, GLFW_FALSE);
#ifdef _WIN32
        if (desktop_.customFrame()) desktop_.setCompactFrame(false);
        else
#endif
            glfwSetWindowAttrib(window_, GLFW_DECORATED, GLFW_TRUE);
        fitDesktop(area.x,area.y,area.width,area.height,true);
        if (savedMaximized_) glfwMaximizeWindow(window_);
    }
}

void App::renderMiniHud() {
    // Ctrl+M may replace a palette that still owns focus.
    if (ImGui::IsPopupOpen(kCommands)) renderCommandPalette();

    const auto& io = ImGui::GetIO();
    const bool paused = paused_.load();
    const char* storage = storageLabel();
    const auto layout = miniLayout(miniRows_, storage);
    const float gap = layout.gap;
    const float control = layout.control;
    const float em = ImGui::GetFontSize();
    if (!hudDragging_ && (io.DisplaySize.x != layout.width || io.DisplaySize.y != layout.height)) {
        // Refit on font changes and when moving between monitors of different DPI.
        fitMiniWindow(window_, windowWorkArea(window_), layout, false);
    }
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(layout.padding, layout.padding));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::Begin("##mini_hud", nullptr, ImGuiWindowFlags_NoDecoration |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::InvisibleButton("##move", ImVec2(control, control));
    if (ImGui::IsItemActivated()) {
        hudDragging_ = true;
        glfwGetCursorPos(window_, &hudDragOffX_, &hudDragOffY_);
    }
    const bool overGrip = ImGui::IsItemHovered() || ImGui::IsItemActive();
    if (overGrip) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !hudDragging_)
        ImGui::SetTooltip("Drag to move this window");
    const ImVec2 center = ImGui::GetItemRectMin() + ImVec2(control, control) * 0.5f;
    const auto gripColor = ImGui::GetColorU32(overGrip ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    for (int row = -1; row <= 1; ++row) {
        for (int col : {-1, 1}) {
            ImGui::GetWindowDrawList()->AddCircleFilled(
                center + ImVec2(col * 0.17f * em, row * 0.34f * em), 0.1f * em, gripColor);
        }
    }
    if (hudDragging_) {
        if (!ImGui::IsItemActive() || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            hudDragging_ = false;
            fitMiniWindow(window_, windowWorkArea(window_), layout, false);
        } else if (ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            double cx, cy;
            int x, y;
            glfwGetCursorPos(window_, &cx, &cy);
            glfwGetWindowPos(window_, &x, &y);
            glfwSetWindowPos(window_, x + int(cx - hudDragOffX_), y + int(cy - hudDragOffY_));
        }
    }

    const char* state = paused ? "Paused" : (lastConsumedSeq_ ? "Live" : "Starting");
    ImGui::SameLine();
    const float labelY = center.y - 0.5f * em;
    ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, labelY));
    ImGui::TextColored(paused ? Theme::AccentOrange : Theme::TextPrimary(), "%s", state);
    const float storageW = ImGui::CalcTextSize(storage).x;
    if (storageW + 2 * gap + control + ImGui::CalcTextSize(state).x <= width) {
        ImGui::SameLine(layout.padding + width - storageW);
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, labelY));
        ImGui::TextUnformatted(storage);
    } else {
        ImGui::TextWrapped("%s", storage);
    }
    ImGui::Separator();

    // Only the readings scroll on short displays. Keep the controls in view.
    const bool clipped = io.DisplaySize.y < layout.height;
    ImGui::PushStyleColor(ImGuiCol_ChildBg,Theme::Current().bgCanvas);
    ImGui::BeginChild("##readings", ImVec2(0, -(control + 2*gap+1)), ImGuiChildFlags_None,
                      clipped ? ImGuiWindowFlags_AlwaysVerticalScrollbar : ImGuiWindowFlags_None);
    ImGui::PopStyleColor();
    renderMiniReadings();
    ImGui::EndChild();

    ImGui::Separator();
    bool overControl = overGrip;
    auto cornerButton = [&](bool power) {
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0,0,0,0));
        const bool pressed = ImGui::Button(power ? "##PowerMenu" : "##Expand",{control,control});
        ImGui::PopStyleColor();
        overControl |= ImGui::IsItemHovered() || ImGui::IsItemActive();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) || ImGui::IsItemFocused())
            ImGui::SetTooltip("%s", power ? "Opacity, pause and quit" : "Expand (Ctrl+M)");
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 mid = ImGui::GetItemRectMin() + ImVec2(control,control)*.5f;
        const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
        const float radius = .38f*em;
        const float stroke = std::max(1.5f, .10f*em);
        if (power) {
            draw->PathArcTo(mid, radius, -1.02f, 4.16f, 24);
            draw->PathStroke(ink,0,stroke);
            draw->AddLine({mid.x,mid.y-1.25f*radius},mid,ink,stroke);
        } else {
            for (float x : {-radius,radius}) for (float y : {-radius,radius}) {
                draw->PathLineTo({mid.x+.22f*x,mid.y+y});
                draw->PathLineTo({mid.x+x,mid.y+y});
                draw->PathLineTo({mid.x+x,mid.y+.22f*y});
                draw->PathStroke(ink,0,stroke);
            }
        }
        return pressed;
    };
    const bool expand = cornerButton(false);
    ImGui::SameLine(layout.padding+width-control);
    if (cornerButton(true)) ImGui::OpenPopup("##mini-menu");
    if(ImGui::BeginPopup("##mini-menu")) {
        ImGui::SetNextItemWidth(std::min(10.f*em, io.DisplaySize.x*.70f));
        ImGui::SliderInt("##alpha", &miniOpacity_, 20, 100, "Opacity  %d%%", ImGuiSliderFlags_AlwaysClamp);
        ImGui::Checkbox("Fade on hover", &miniFade_);
        ImGui::Separator();
        if(ImGui::MenuItem(paused?"Resume":"Pause","Ctrl+P")) togglePause();
        if(ImGui::MenuItem("Quit")) running_.store(false);
        ImGui::EndPopup();
    }

    const bool inside = ImGui::IsMouseHoveringRect({0,0},io.DisplaySize,false);
    const bool menuOpen = ImGui::IsPopupOpen("##mini-menu") || ImGui::IsPopupOpen(kCommands);
    const bool fade = miniFade_ && inside && !overControl && !menuOpen && !hudDragging_;
    const int opacity = fade ? 12 : miniOpacity_;
    if (opacity != appliedOpacity_) {
        glfwSetWindowOpacity(window_, opacity/100.f);
        appliedOpacity_ = opacity;
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    if (expand) setMiniHudMode(false);
}

void App::renderMiniReadings() {
    const auto& d=uiData_;
    const float gap=ImGui::GetStyle().ItemSpacing.x;
    auto reading = [&](const char* label, const char* value) {
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float left = right - ImGui::CalcTextSize(value).x;
        const auto tint = std::strcmp(label,"CPU")==0 ? Theme::AccentInk :
            std::strcmp(label,"Memory")==0 ? Theme::AccentBlue :
            std::strstr(label,"GPU") ? Theme::AccentPurple :
            std::strstr(label,"Disk") ? Theme::AccentGreen :
            std::strcmp(label,"Receive")==0 || std::strcmp(label,"Send")==0 ? Theme::AccentOrange : Theme::TextSecondary();
        ImGui::TextColored(tint, "%s", label);
        if (left >= ImGui::GetItemRectSize().x + gap) ImGui::SameLine(left);
        ImGui::TextUnformatted(value);
    };
    char buf[48];
    auto percent = [&](const char* label, float value, bool valid) {
        if (valid && value >= 0 && value <= 100) {
            std::snprintf(buf, sizeof(buf), "%.0f%%", value);
            reading(label, buf);
        } else {
            reading(label, "Unavailable");
        }
    };
    auto rate = [&](const char* label, float value, bool valid) {
        reading(label, valid && std::isfinite(value) && value >= 0
            ? Theme::FormatRate(value, buf, sizeof(buf)) : "Unavailable");
    };
    const bool ratesReady = lastConsumedSeq_ > 1;
    if (miniRows_[0]) percent("CPU", d.cpu.totalUsage, ratesReady && d.cpu.logicalCores > 0);
    if (miniRows_[1]) percent("Memory", d.memory.usagePercent, d.memory.totalBytes > 0);
    if (miniRows_[2]) {
        float load = -1;
        for (const auto& gpu : d.gpu.gpus)
            if (gpu.available && gpu.telemetrySupported && gpu.utilization <= 100)
                load = std::max(load, gpu.utilization);
        const auto* label = d.gpu.gpus.size() > 1 ? "Busiest GPU" : "GPU";
        if (d.gpu.pending && load >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0f%% last", load);
            reading(label, buf);
        } else percent(label, load, d.gpu.supported);
    }
    if (miniRows_[3]) {
        const bool disk = ratesReady && d.disk.hasRates();
        rate("Disk read", d.disk.totalReadRate, disk);
        rate("Disk write", d.disk.totalWriteRate, disk);
    }
    if (miniRows_[4]) {
        const bool net = ratesReady && std::any_of(d.network.interfaces.begin(), d.network.interfaces.end(),
            [](const auto& nic) { return nic.isUp && nic.hasCounters; });
        rate("Receive", d.network.totalDownloadRate, net);
        rate("Send", d.network.totalUploadRate, net);
    }
    if (miniRows_[5]) {
        if (d.sensors.pending && d.power.hasBattery && d.power.chargePercent >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0f%% last", d.power.chargePercent);
            reading("Battery", buf);
        } else percent("Battery", d.power.chargePercent, d.power.hasBattery);
    }
    if (miniRows_[6]) {
        const auto& q = d.network.quality;
        if (q.enabled && q.reachable && netProbe_.isEnabled() && std::isfinite(q.rttMs) && q.rttMs >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0f ms", q.rttMs);
            reading("Latency", buf);
        } else {
            reading("Latency", "Unavailable");
        }
        const int health = d.diagnostics.healthScore;
        std::snprintf(buf, sizeof(buf), "%d / 100", health);
        reading("Health", ratesReady && health >= 0 && health <= 100 ? buf : "Unavailable");
    }
    if (std::none_of(std::begin(miniRows_), std::end(miniRows_), [](bool on) { return on; }))
        ImGui::TextWrapped("Choose readings in Settings.");
}

void App::renderCommandPalette() {
    auto dismiss = [&]() {
        showCommandPalette_ = focusCommandInput_ = false;
        std::memset(cmdFilter_, 0, sizeof(cmdFilter_));
    };
    // Both the full and mini views call this at the root ID level.
    if (showCommandPalette_ && focusCommandInput_ && !ImGui::IsPopupOpen(kCommands))
        ImGui::OpenPopup(kCommands);
    if (!ImGui::IsPopupOpen(kCommands)) {
        if (showCommandPalette_ || cmdFilter_[0]) dismiss();
        return;
    }

    const float em = ImGui::GetFontSize();
    const auto& screen = ImGui::GetIO().DisplaySize;
    const bool compact = screen.y < 12 * em;
    const float margin = compact ? 0.5f * em : em;
    const ImVec2 size(std::min(34 * em, screen.x - 2 * margin),
                      std::min(24 * em, screen.y - 2 * margin));
    ImGui::SetNextWindowPos(ImVec2((screen.x - size.x) * 0.5f, (screen.y - size.y) * 0.3f));
    ImGui::SetNextWindowSize(size);
    if (!ImGui::BeginPopup(kCommands, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) return;
    if (!showCommandPalette_ || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        dismiss();
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    const bool opening = focusCommandInput_;
    focusCommandInput_ = false;
    auto* state = ImGui::GetStateStorage();
    const auto selectionKey = ImGui::GetID("selection");
    int selected = opening ? 0 : state->GetInt(selectionKey);
    const int previous = selected;

    const float closeW = ImGui::CalcTextSize("Close").x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - closeW - ImGui::GetStyle().ItemSpacing.x);
    if (opening) ImGui::SetKeyboardFocusHere();
    const bool submitted = ImGui::InputTextWithHint(
        "##command_query", "Find a page or action", cmdFilter_, sizeof(cmdFilter_),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory,
        [](ImGuiInputTextCallbackData* event) {
            auto& index = *static_cast<int*>(event->UserData);
            index += event->EventKey == ImGuiKey_UpArrow ? -1 : 1;
            return 0;
        }, &selected);
    const bool edited = ImGui::IsItemEdited();
    if (edited) selected = 0;
    ImGui::SameLine();
    const bool close = ImGui::Button("Close");
    if (compact) ImGui::TextWrapped("@name finds a process");
    else ImGui::TextWrapped("@name finds a process. Use arrows to select, Enter to run, Esc to close.");

    struct Command {
        std::string name;
        std::string detail;
        std::function<void()> run;
    };
    std::vector<Command> commands;
    const bool processes = cmdFilter_[0] == '@';
    if (processes) {
        const char* filter = cmdFilter_ + 1;
        for (const auto& p : uiData_.process.processes) {
            if (p.pid <= 0 || !containsCaseInsensitive(p.name, filter)) continue;
            commands.push_back({p.name, "PID " + std::to_string(p.pid), [this, pid = p.pid]() {
                selectProcess(pid);
                requestedTab_ = 8;
            }});
        }
    } else {
        for (int i = 0; i < pageCount_; ++i) {
            if (containsCaseInsensitive(pageName(i), cmdFilter_) ||
                (i == 11 && containsCaseInsensitive("View history", cmdFilter_)))
                commands.push_back({pageName(i), "Page", [this, i]() { requestedTab_ = i; }});
        }
        auto action = [&](const char* label, std::function<void()> run) {
            if (containsCaseInsensitive(label, cmdFilter_))
                commands.push_back({label, "Action", std::move(run)});
        };
        action("Open mini window", [this]() { setMiniHudMode(true); });
#ifdef _WIN32
        action("Gaming HUD", [this]() { settingsPage_=5; requestedTab_=13; });
#endif
        action(darkMode_ ? "Use light theme" : "Use dark theme", [this]() {
            darkMode_ = !darkMode_;
            styleDirty_ = true;
        });
        action(paused_.load() ? "Resume monitoring" : "Pause monitoring", [this]() { togglePause(); });
        action("Capture snapshot", [this]() {
            captureNow();
            requestedTab_ = 1;
        });
        action(automator_.isProBalanceEnabled() ? "Disable ProBalance" : "Enable ProBalance", [this]() {
            automator_.setProBalanceEnabled(!automator_.isProBalanceEnabled());
            securityPage_ = 2;
            requestedTab_ = 9;
        });
        action("Preview issue codes", [this]() {
            issuePreview_ = ReportExporter::buildMarkdownReport(uiData_, true);
            requestedTab_ = 1;
        });
    }

    const int count = static_cast<int>(commands.size());
    selected = std::clamp(selected, 0, std::max(0, count - 1));
    state->SetInt(selectionKey, selected);
    int chosen = submitted && count > 0 ? selected : -1;
    if (submitted && count == 0) focusCommandInput_ = true;
    ImGui::BeginChild("##results", ImVec2(0, 0));
    if (count == 0) ImGui::TextUnformatted(processes ? "No matching processes." : "No matching pages or actions.");
    const float rowH = ImGui::GetFrameHeight();
    for (int i = 0; i < count; ++i) {
        const auto& command = commands[i];
        ImGui::PushID(i);
        const auto pos = ImGui::GetCursorScreenPos();
        const float right = pos.x + ImGui::GetContentRegionAvail().x;
        if (ImGui::Selectable("##result", i == selected, ImGuiSelectableFlags_DontClosePopups,
                              ImVec2(0, rowH))) chosen = i;
        if (i == selected && (opening || edited || previous != selected)) ImGui::SetScrollHereY(0.5f);
        if (ImGui::IsItemVisible()) {
            // Keep PID visible even for a long name or one containing ImGui's "##" marker.
            auto* draw = ImGui::GetWindowDrawList();
            const float y = pos.y + (rowH - em) * 0.5f;
            const float detailX = right - ImGui::CalcTextSize(command.detail.c_str()).x - 0.5f * em;
            if (i == selected)
                draw->AddRectFilled(ImVec2(pos.x, y), ImVec2(pos.x + 0.2f * em, y + em),
                                    ImGui::GetColorU32(ImGuiCol_Text));
            draw->AddText(ImVec2(detailX, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), command.detail.c_str());
            draw->PushClipRect(pos, ImVec2(detailX - 0.5f * em, pos.y + rowH), true);
            draw->AddText(ImVec2(pos.x + 0.5f * em, y), ImGui::GetColorU32(ImGuiCol_Text), command.name.c_str());
            draw->PopClipRect();
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (close || chosen >= 0) {
        dismiss();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (!close && chosen >= 0) commands[chosen].run();
}

// ---------------------------------------------------------------------------
// DIAGNOSTICS & FLIGHT RECORDER TAB
// ---------------------------------------------------------------------------

void App::renderDiagnosticsTab() {
    const auto& d    = uiData_;
    const auto& diag = d.diagnostics;
    const float unit=ImGui::GetFontSize();
    const float availW=ImGui::GetContentRegionAvail().x;
    const bool narrow=availW<unit*28;
    // Reserve a single vertical flow for findings and the selected incident.
    ImGui::Text("Health    %d / 100",diag.healthScore);
    if(availW>unit*15) ImGui::SameLine();
    Theme::StatusPill(diag.healthLabel.c_str(), healthColor(diag.healthScore));
    if(availW>unit*38) ImGui::SameLine(availW-unit*21);
    if (ImGui::Button("Capture snapshot")) captureNow();
    if(availW>unit*21) ImGui::SameLine();
    if (ImGui::Button("Preview issue codes"))
        issuePreview_=ReportExporter::buildMarkdownReport(uiData_,true);
    ImGui::Separator();
    {
        if (diag.bottlenecks.empty()) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", lastConsumedSeq_ ? "No bottlenecks detected in the latest sample."
                                                      : "Waiting for the first sample.");
        } else {
            for (size_t i = 0; i < diag.bottlenecks.size(); ++i) {
                const auto& b = diag.bottlenecks[i];
                ImGui::PushID(static_cast<int>(i));
                Theme::StatusPill(b.severity.c_str(), severityPillColor(b.severity));
                ImGui::SameLine(0, 6);
                Theme::StatusPill(b.category.c_str(), Theme::AccentCyan);
                ImGui::TextWrapped("%s", b.title.c_str());
                if (b.culpritPid > 0) {
                    char btn[40];
                    std::snprintf(btn, sizeof(btn), "Inspect PID %d", b.culpritPid);
                    if (ImGui::SmallButton(btn)) {
                        selectProcess(b.culpritPid);
                        requestedTab_ = 8; // Processes tab
                    }
                }
                ImGui::TextWrapped("%s", b.explanation.c_str());
                if (i + 1 < diag.bottlenecks.size()) ImGui::Separator();
                ImGui::PopID();
            }
        }
    }
    if (!issuePreview_.empty() && !ImGui::IsPopupOpen("Issue report")) ImGui::OpenPopup("Issue report");
    const auto screen = ImGui::GetIO().DisplaySize;
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(std::min(31 * em, screen.x - 2 * em),
                                    std::min(25 * em, screen.y - 2 * em)));
    if (ImGui::BeginPopupModal("Issue report", nullptr, ImGuiWindowFlags_NoResize)) {
        ImGui::BeginChild("##report", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()));
        ImGui::TextWrapped("%s", issuePreview_.c_str());
        ImGui::EndChild();
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            issuePreview_.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (reportStatus_[0]) {
        ImGui::TextWrapped("%s", reportStatus_);
    }

    ImGui::Spacing();
    ImGui::SeparatorText("Incidents");
    if (diag.incidents.empty()) {
        ImGui::TextWrapped("No incidents recorded. Automatic captures include up to 45 seconds before a spike and 15 seconds after.");
    } else {
        // Swap between recorded samples without scrolling a table sideways.
        selectedIncidentIdx_=std::clamp(selectedIncidentIdx_,0,static_cast<int>(diag.incidents.size())-1);
        auto title=[&](int i) {
            const auto& item=diag.incidents[static_cast<size_t>(i)];
            return item.timestamp+"    "+item.triggerCategory;
        };
        ImGui::SetNextItemWidth(std::min(availW,unit*26));
        if(ImGui::BeginCombo("##incident",title(selectedIncidentIdx_).c_str())) {
            for(int i=0;i<static_cast<int>(diag.incidents.size());++i) {
                ImGui::PushID(i);
                if(ImGui::Selectable(title(i).c_str(),selectedIncidentIdx_==i)) selectedIncidentIdx_=i;
                if(i==selectedIncidentIdx_) ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        const auto& inc=diag.incidents[static_cast<size_t>(selectedIncidentIdx_)];
        ImGui::TextWrapped("%s",inc.summary.c_str());
        if (!inc.culpritProcess.empty()) {
            if (inc.culpritPid>0)
                ImGui::TextWrapped("%s    PID %d",inc.culpritProcess.c_str(),inc.culpritPid);
            else if (inc.summary.find(inc.culpritProcess)==std::string::npos)
                ImGui::TextWrapped("%s",inc.culpritProcess.c_str());
        }
        ImGui::PushStyleColor(ImGuiCol_Text,Theme::TextSecondary());
        ImGui::TextWrapped("Peaks    CPU %.1f%%    RAM %.1f%%    Disk latency %.1f ms    %zu samples",
                            inc.peakCpu,inc.peakMem,inc.peakDiskLatMs,inc.frames.size());
        ImGui::PopStyleColor();
        if (!inc.frames.empty()) {
            const int n = static_cast<int>(inc.frames.size());
            std::vector<float> xs(static_cast<size_t>(n)), cpu(static_cast<size_t>(n)),
                               core(static_cast<size_t>(n)), mem(static_cast<size_t>(n)),
                               gpu(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                const auto& f = inc.frames[static_cast<size_t>(i)];
                xs[static_cast<size_t>(i)]   = f.relSec;
                cpu[static_cast<size_t>(i)]  = f.cpuUsage;
                core[static_cast<size_t>(i)] = f.maxCoreUse;
                mem[static_cast<size_t>(i)]  = f.memUsage;
                gpu[static_cast<size_t>(i)]  = f.gpuUsage<0 ? std::numeric_limits<float>::quiet_NaN() : f.gpuUsage;
            }
            const float chartH=std::min(std::clamp(availW*.31f,unit*10,unit*18),std::max(unit*7,ImGui::GetWindowHeight()-unit));
            if (ImPlot::BeginPlot("##fr_plot", ImVec2(-1,chartH), ImPlotFlags_NoTitle|ImPlotFlags_NoFrame)) {
                ImPlot::SetupAxes(narrow?"Seconds":"Seconds from trigger", nullptr,
                                  ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_LockMin);
                ImPlot::SetupAxisLimits(ImAxis_Y1,-4,104,ImGuiCond_Always);
                ImPlot::SetupAxisFormat(ImAxis_Y1,"%.0f%%");
                ImPlot::SetupAxisTicks(ImAxis_Y1,0.,100.,narrow?3:5);
                ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_Horizontal | ImPlotLegendFlags_Outside);
                ImPlot::SetNextLineStyle(Theme::AccentInk, 2.2f);
                ImPlot::PlotLine("CPU",      xs.data(), cpu.data(),  n);
                ImPlot::SetNextLineStyle(Theme::AccentOrange, 1.8f);
                ImPlot::PlotLine("Core peak", xs.data(), core.data(), n);
                ImPlot::SetNextLineStyle(Theme::AccentBlue, 2.0f);
                ImPlot::PlotLine("RAM",      xs.data(), mem.data(),  n);
                ImPlot::SetNextLineStyle(Theme::AccentPurple, 1.8f);
                ImPlot::PlotLine(d.gpu.gpus.size()>1?"GPU 0":"GPU",xs.data(),gpu.data(),n);
                ImPlot::EndPlot();
            }
        }
    }

    ImGui::SeparatorText("Possible leaks");
    if (diag.leaks.empty()) {
        ImGui::TextWrapped("No sustained growth in memory, handles or file descriptors flagged yet.");
    } else if (ImGui::BeginTable("##leak_tbl", 6,
               ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0,std::min(12.f,3.f+2.f*diag.leaks.size())*unit),std::max(42*unit,availW-unit))) {
        ImGui::TableSetupColumn("PID",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(62));
        ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Growth",  ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(95));
        ImGui::TableSetupColumn("R^2",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(54));
        ImGui::TableSetupColumn("Now",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(76));
        ImGui::TableSetupColumn("Est OOM", ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(74));
        ImGui::TableHeadersRow();
        for (const auto& lk : diag.leaks) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char pidLbl[32];
            std::snprintf(pidLbl, sizeof(pidLbl), "%d##lk_%d", lk.pid, lk.pid);
            if (ImGui::Selectable(pidLbl, false, ImGuiSelectableFlags_SpanAllColumns)) {
                selectProcess(lk.pid);
                requestedTab_ = 8;
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(lk.processName.c_str());
            ImGui::TableNextColumn();
            if (lk.isHandleLeak)
                ImGui::TextColored(Theme::AccentOrange, "+%.0f hdl/h", lk.handleGrowthPerHr);
            else
                ImGui::TextColored(Theme::AccentRed, "+%.0f MB/h", lk.rateMBPerHour);
            ImGui::TableNextColumn(); ImGui::Text("%.2f", lk.rSquared);
            ImGui::TableNextColumn(); ImGui::Text("%.0f MB", lk.currentMB);
            ImGui::TableNextColumn();
            if (lk.estHoursToOom > 0.0f && lk.estHoursToOom < 999.0f)
                ImGui::TextColored(Theme::AccentRed, "%.1f h", lk.estHoursToOom);
            else
                ImGui::TextUnformatted("-");
        }
        ImGui::EndTable();
    }
    ImGui::SeparatorText(narrow?"Power estimates":"Estimated power by process");
    {
        std::vector<const ProcessInfo*> topE;
        topE.reserve(d.process.processes.size());
        for (const auto& p : d.process.processes) {
            if (p.pid > 0 && p.energyImpact > 0.01f) topE.push_back(&p);
        }
        std::partial_sort(topE.begin(), topE.begin() + std::min<size_t>(10, topE.size()), topE.end(),
                          [](const ProcessInfo* a, const ProcessInfo* b) {
                              return a->energyImpact > b->energyImpact;
                          });

        if (topE.empty()) ImGui::TextWrapped("No process estimates available.");
        else if (ImGui::BeginTable("##energy_tbl", 6,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0,std::max(unit*5,ImGui::GetContentRegionAvail().y)),std::max(42*unit,availW-unit))) {
            ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("PID",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(60));
            ImGui::TableSetupColumn("Est W",   ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(68));
            ImGui::TableSetupColumn("CPU%",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(58));
            ImGui::TableSetupColumn("GPU%",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(58));
            ImGui::TableSetupColumn("Disk IO", ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(86));
            ImGui::TableHeadersRow();
            size_t lim = std::min<size_t>(10, topE.size());
            for (size_t i = 0; i < lim; ++i) {
                const auto* p = topE[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char pLbl[140];
                std::snprintf(pLbl, sizeof(pLbl), "%s##en_%d", p->name.c_str(), p->pid);
                if (ImGui::Selectable(pLbl, false, ImGuiSelectableFlags_SpanAllColumns)) {
                    selectProcess(p->pid);
                    requestedTab_ = 8;
                }
                if (fontMono_) ImGui::PushFont(fontMono_);
                ImGui::TableNextColumn(); ImGui::Text("%d", p->pid);
                ImGui::TableNextColumn();
                ImGui::TextColored(p->energyImpact > 5.0f ? Theme::AccentOrange : Theme::AccentCyan,
                                   "%.2f W", p->energyImpact);
                ImGui::TableNextColumn(); ImGui::Text("%.1f%%", p->cpuPercent);
                ImGui::TableNextColumn(); if (p->gpuPercent>=0) ImGui::Text("%.1f%%", p->gpuPercent); else ImGui::TextDisabled("-");
                char iob[24];
                Theme::FormatRate(static_cast<float>(p->readBytesPerSec + p->writeBytesPerSec), iob, sizeof(iob));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(iob);
                if (fontMono_) ImGui::PopFont();
            }
            ImGui::EndTable();
        }
    }
}

// ---------------------------------------------------------------------------
// Security and automation
// ---------------------------------------------------------------------------

void App::renderSecurityAutomationTab() {
    const auto& diag = uiData_.diagnostics;
    constexpr const char* sections[]={"Findings","Startup","Process rules","Changes"};
    sectionPicker("##security",securityPage_,sections,4);
    ImGui::PushID(securityPage_);
    ImGui::BeginChild("##security-page");
    const float unit=ImGui::GetFontSize();
    const float availW=ImGui::GetContentRegionAvail().x;
    if(securityPage_==0) {
        if(diag.securityFindings.empty()) {
            ImGui::TextWrapped(lastConsumedSeq_?"No findings from completed checks.":"Waiting for the first sample.");
            ImGui::TextWrapped("Windows checks file signatures offline. Other platforms use file metadata.");
        } else {
            int high=0, medium=0;
            for (const auto& f:diag.securityFindings) {
                high+=f.severity=="High";
                medium+=f.severity=="Medium";
            }
            const auto count=diag.securityFindings.size();
            ImGui::TextWrapped("%zu %s    %d high    %d medium",count,count==1?"finding":"findings",high,medium);
            for(size_t i=0;i<diag.securityFindings.size();++i) {
                const auto& f=diag.securityFindings[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::Separator();
                ImGui::PushStyleColor(ImGuiCol_Text,severityPillColor(f.severity));
                ImGui::TextWrapped("%s    %s",f.severity.c_str(),f.category.c_str());
                ImGui::PopStyleColor();
                if(f.pid>0) {
                    char inspect[48];
                    std::snprintf(inspect,sizeof(inspect),"Inspect PID %d",f.pid);
                    if(ImGui::SmallButton(inspect)) {
                        selectProcess(f.pid);
                        requestedTab_=8;
                    }
                    if(availW>unit*24) ImGui::SameLine();
                }
                if(!f.processName.empty()) ImGui::TextWrapped("%s",f.processName.c_str());
                ImGui::TextWrapped("%s",f.detail.c_str());
                ImGui::PopID();
            }
        }
    } else if(securityPage_==1) {
        const auto count=diag.startupEntries.size();
        ImGui::Text("%zu startup %s",count,count==1?"entry":"entries");
        if(availW>unit*26) ImGui::SameLine();
        if (ImGui::Button("Use for session")) {
            auto entries = security_.acceptCurrentAsBaseline();
            if (!db_.saveStartupBaseline(entries)) sessionError_.store(true);
            std::snprintf(secStatus_, sizeof(secStatus_),"Using %zu startup entries for this session.",entries.size());
        }
        if(ImGui::IsItemHovered()) ImGui::SetTooltip("Mark the current entries as the baseline for this session.");
        if(availW>unit*15) ImGui::SameLine();
        if (ImGui::Button("Rescan")) {
            security_.rescanStartup();
            std::snprintf(secStatus_, sizeof(secStatus_), "Startup scan scheduled.");
        }
        if (secStatus_[0]) ImGui::TextWrapped("%s",secStatus_);
        for (const auto& st:diag.startupEntries) {
            ImGui::PushID(st.location.c_str());
            ImGui::PushID(st.name.c_str());
            ImGui::Separator();
            const bool open=ImGui::TreeNodeEx("##entry",ImGuiTreeNodeFlags_SpanAvailWidth|
                ImGuiTreeNodeFlags_NoTreePushOnOpen,"%s%s",st.isNewSinceBaseline?"New   ":"",st.name.c_str());
            if (open) {
                ImGui::TextWrapped("%s    %s",st.name.c_str(),st.location.c_str());
                ImGui::TextWrapped("%s",st.command.c_str());
            }
            ImGui::PopID();
            ImGui::PopID();
        }
    } else if(securityPage_==2) {
    bool pb = automator_.isProBalanceEnabled();
    if (ImGui::Checkbox("ProBalance", &pb)) {
        automator_.setProBalanceEnabled(pb);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Temporarily lowers priority for eligible processes using at least 55%% CPU\nwhen total CPU use stays at or above 82%% for three seconds.");
    }

    if(availW>unit*20) ImGui::SameLine();
    if(ImGui::Button("New process rule") || openRuleEditor_) {
        ImGui::OpenPopup("##new-auto");
        openRuleEditor_=false;
    }
    ImGui::SetNextWindowSize({std::min(18*unit,ImGui::GetIO().DisplaySize.x-unit),0});
    ImGui::SetNextWindowSizeConstraints({0,0},{ImGui::GetIO().DisplaySize.x-ImGui::GetFontSize(),ImGui::GetIO().DisplaySize.y-ImGui::GetFontSize()});
    if(ImGui::BeginPopup("##new-auto")) {
    ImGui::TextWrapped("Process rule for this session");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##apat", "Process name", newAutoPattern_, sizeof(newAutoPattern_));
#if RM_PLATFORM_WINDOWS
    ImGui::SetNextItemWidth(-1);
    static const char* kWinPriOpts[] = {"Pri: Keep", "Idle (-2)", "Below (-1)", "Normal (0)", "Above (+1)", "High (+2)"};
    ImGui::Combo("##apri", &newAutoPriorityIdx_, kWinPriOpts, 6);
#else
    ImGui::Checkbox("Nice", &newAutoSetNice_);
    if (newAutoSetNice_) {
            ImGui::SetNextItemWidth(-1);
        ImGui::InputInt("##anice", &newAutoNice_, 0, 0);
        newAutoNice_ = std::clamp(newAutoNice_, -20, 19);
    }
#endif
    ImGui::SetNextItemWidth(-1);
    static const char* kPinOpts[] = {"No Pin", "P-Cores", "E-Cores"};
    ImGui::Combo("##apin", &newAutoPinMode_, kPinOpts, 3);
    ImGui::Checkbox("EcoQoS", &newAutoEcoQos_);
    if (ImGui::Button("Enable rule") && newAutoPattern_[0]) {
        ProcessAutomationRule r;
        r.processPattern = newAutoPattern_;
        r.enabled        = true;
#if RM_PLATFORM_WINDOWS
        r.targetPriority = (newAutoPriorityIdx_ == 0) ? -99 : (newAutoPriorityIdx_ - 3);
#else
        r.targetPriority = newAutoSetNice_ ? newAutoNice_ : -99;
#endif
        r.pinMode        = newAutoPinMode_;
        r.efficiencyMode = newAutoEcoQos_;
        automator_.addRule(r);
        if (!db_.saveAutomationRules(automator_.getRules())) sessionError_.store(true);
        newAutoPattern_[0] = '\0';
        ImGui::CloseCurrentPopup();
    }

    ImGui::SameLine();
    if(ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    }

    auto autoRules = automator_.getRules();
    if(autoRules.empty()) ImGui::TextWrapped("No process rules for this session.");
    else if (ImGui::BeginTable("##arules_tbl", 6,
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0,std::max(unit*5,ImGui::GetContentRegionAvail().y)),std::max(42*unit,availW-unit))) {
        ImGui::TableSetupColumn("On",      ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(34));
        ImGui::TableSetupColumn("Pattern", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Pri",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(68));
        ImGui::TableSetupColumn("Pin",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(72));
        ImGui::TableSetupColumn("EcoQoS",  ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(60));
        ImGui::TableSetupColumn("Del",     ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(46));
        ImGui::TableHeadersRow();
        for (const auto& r : autoRules) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool en = r.enabled;
            char chk[24]; std::snprintf(chk, sizeof(chk), "##aen_%d", r.id);
            if (ImGui::Checkbox(chk, &en)) {
                automator_.setRuleEnabled(r.id, en);
                if (!db_.saveAutomationRules(automator_.getRules())) sessionError_.store(true);
            }
            ImGui::TableNextColumn(); ImGui::TextUnformatted(r.processPattern.c_str());
            ImGui::TableNextColumn();
            if (r.targetPriority == -99) ImGui::TextColored(Theme::TextSecondary(), "Keep");
            else                         ImGui::Text("%d", r.targetPriority);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.pinMode == 1 ? "P-Cores" : (r.pinMode == 2 ? "E-Cores" : "-"));
            ImGui::TableNextColumn();
            ImGui::TextColored(r.efficiencyMode ? Theme::AccentGreen : Theme::TextSecondary(),
                               "%s", r.efficiencyMode ? "ON" : "-");
            ImGui::TableNextColumn();
            char del[24]; std::snprintf(del, sizeof(del), "X##ad_%d", r.id);
            if (ImGui::SmallButton(del)) {
                automator_.removeRule(r.id);
                if (!db_.saveAutomationRules(automator_.getRules())) sessionError_.store(true);
            }
        }
        ImGui::EndTable();
    }
    } else {
    if (secStatus_[0]) ImGui::TextWrapped("%s",secStatus_);
    ImGui::Text("Automatic changes (%d)", (int)diag.automationLogs.size());

    if (diag.automationLogs.empty()) {
        ImGui::TextWrapped("No automatic changes to priority, CPU affinity or EcoQoS yet.");
    } else if (ImGui::BeginTable("##alog_tbl", 5,
               ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
               ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0,std::max(unit*5,ImGui::GetContentRegionAvail().y)),std::max(42*unit,availW-unit))) {
        ImGui::TableSetupColumn("Time",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(130));
        ImGui::TableSetupColumn("Reason",  ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(120));
        ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(110));
        ImGui::TableSetupColumn("Action",  ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Undo",    ImGuiTableColumnFlags_WidthFixed, Theme::CardHeight(62));
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < diag.automationLogs.size(); ++i) {
            const auto& lg = diag.automationLogs[i];
            ImGui::TableNextRow();
            if (fontMono_) ImGui::PushFont(fontMono_);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(lg.timestamp.c_str());
            if (fontMono_) ImGui::PopFont();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(lg.reason.c_str());
            ImGui::TableNextColumn(); ImGui::Text("%s (%d)", lg.processName.c_str(), lg.pid);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(lg.action.c_str());
            ImGui::TableNextColumn();
            if (lg.reverted) {
                ImGui::TextColored(Theme::TextSecondary(), "Done");
            } else {
                char ubtn[40]; std::snprintf(ubtn, sizeof(ubtn), "Undo##u_%zu", i);
                if (ImGui::SmallButton(ubtn) && process_) {
                    bool ok = automator_.undoActionById(lg.actionId, *process_);
                    std::snprintf(secStatus_, sizeof(secStatus_),
                                  ok ? "Reverted action on PID %d (%s)"
                                     : "Could not revert PID %d (process exited or access denied)",
                                  lg.pid, lg.processName.c_str());
                }
            }
        }
        ImGui::EndTable();
    }
    }
    ImGui::EndChild();
    ImGui::PopID();
}
