// Native resource views. Keep each page in the workspace's vertical scroller.
// Data, including the plots, comes exclusively from the UI-owned snapshot.
#include "app.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

namespace {
using namespace ImGui;

float em(float n) { return GetFontSize() * n; }

void note(const char* text) {
    PushStyleColor(ImGuiCol_Text, Theme::TextSecondary());
    TextWrapped("%s", text);
    PopStyleColor();
}

void section(const char* label) {
    Spacing();
    Separator();
    Spacing();
    TextWrapped("%s", label);
}

bool details(const char* label, bool open = false) {
    Spacing();
    return CollapsingHeader(label, open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
}

void meter(float percent, ImVec4 color) {
    if (!std::isfinite(percent) || percent < 0) return;
    PushStyleColor(ImGuiCol_FrameBg, Theme::Current().trackBg);
    PushStyleColor(ImGuiCol_PlotHistogram, color);
    PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.f);
    ProgressBar(std::clamp(percent / 100.f, 0.f, 1.f), ImVec2(-1, em(.4f)), "");
    PopStyleVar();
    PopStyleColor(2);
}

// Each caption and value travels together on resize. Native table rows take
// the height of their tallest cell, including wrapped paths and model names.
template<class Draw>
void readings(const char* id, Draw draw, int maxColumns = 4, float minWidth = 12.f) {
    int cols = std::clamp(static_cast<int>(GetContentRegionAvail().x / em(minWidth)), 1, maxColumns);
    if (maxColumns == 4 && cols == 3) cols = 2;
    PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(em(.28f), em(.36f)));
    if (BeginTable(id, cols, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings)) {
        draw();
        EndTable();
    }
    PopStyleVar();
}

template<class... Args>
void reading(const char* label, const char* format, Args... args) {
    TableNextColumn();
    note(label);
    TextWrapped(format, args...);
}

void bytes(const char* label, uint64_t value) {
    char buf[32];
    reading(label, "%s", Theme::FormatBytes(value, buf, sizeof(buf)));
}

void named(const char* label, const std::string& value) {
    if (!value.empty()) reading(label, "%s", value.c_str());
}

void status(const char* label, const std::string& value) {
    TableNextColumn();
    note(label);
    const auto ink = value == "Critical" ? Theme::AccentRed :
        value == "Warning" || value == "Serious" ? Theme::AccentOrange : Theme::TextPrimary();
    PushStyleColor(ImGuiCol_Text, ink);
    TextWrapped("%s", value.empty() ? "Unavailable" : value.c_str());
    PopStyleColor();
}

struct Series {
    const char* label;
    const ScrollingBuffer& buffer;
    ImVec4 color;
};

enum class Unit { Percent, Rate, Celsius };

const char* format(float value, Unit unit, char (&buf)[32]) {
    if (!std::isfinite(value) || value < 0) return "Unavailable";
    if (unit == Unit::Rate) return Theme::FormatRate(value, buf, sizeof(buf));
    std::snprintf(buf, sizeof(buf), unit == Unit::Celsius ? "%.1f C" : "%.1f%%", value);
    return buf;
}

int rateTick(double value, char* buf, int size, void*) {
    Theme::FormatRate(static_cast<float>(value), buf, static_cast<size_t>(size));
    return static_cast<int>(std::strlen(buf));
}

int timeTick(double value, char* buf, int size, void* origin) {
    const double seconds = value - *static_cast<const float*>(origin);
    std::snprintf(buf, static_cast<size_t>(size), "%ld s", std::lround(seconds));
    return static_cast<int>(std::strlen(buf));
}

// ImPlot clips strokes at the plot rectangle. Leave room for the full stroke
// above and below the data, even for a flat 0% or 100% run. The ticks and
// sample values stay in their original units.
void plotLimits(float start, float end, float ceiling, float innerHeight) {
    const float edge = std::max(2.f, em(.15f));
    const double margin = ceiling * edge / std::max(em(1), innerHeight - 2 * edge);
    ImPlot::SetupAxesLimits(start, end, -margin, ceiling + margin, ImPlotCond_Always);
}

struct Timeline {
    float end;
    float requested;
    const ScrollingBuffer& gaps;
    const ScrollingBuffer& samples;

    float span() const {
        return std::min(requested, std::max(15.f, std::ceil(end / 15.f) * 15.f));
    }

    // Plot only the visible runs. A gap may be caused by a pause, a missed
    // UI refresh, or a sensor skipping a sample (notably GPU and battery).
    void line(const Series& series, bool small = false) const {
        const auto& b = series.buffer;
        const int size = b.Size();
        if (!size) return;
        struct Run {
            const ScrollingBuffer& ring;
            int first;
        };
        auto emit = [&](int first, int last) {
            if (last < first) return;
            Run run{b, first};
            if (last == first)
                ImPlot::SetNextMarkerStyle(ImPlotMarker_Circle, em(.15f), series.color);
            const bool contrast = Theme::Current().highContrast;
            const float weight = em(contrast ? .175f : small ? .1f : .14f);
            ImPlot::SetNextLineStyle(series.color, std::clamp(weight, 1.5f, contrast ? 4.5f : 3.5f));
            ImPlot::PlotLineG(series.label, [](int i, void* data) {
                const auto& r = *static_cast<Run*>(data);
                const int k = (r.ring.Offset + r.first + i) % r.ring.Size();
                return ImPlotPoint(r.ring.DataX[k], r.ring.DataY[k]);
            }, &run, last - first + 1, ImPlotLineFlags_NoClip);
        };
        int last = size - 1, gap = gaps.Size() - 1, sample = samples.Size() - 1;
        const float start = end - span();
        float newer = end;
        int i = last;
        for (; i >= 0; --i) {
            const int k = (b.Offset + i) % size;
            const float time = b.DataX[k];
            if (time < start) break;
            bool split = false;
            while (gap >= 0 && gaps.DataX[(gaps.Offset + gap) % gaps.Size()] > time) {
                if (gaps.DataX[(gaps.Offset + gap) % gaps.Size()] <= newer) split = true;
                --gap;
            }
            while (sample >= 0) {
                const float tick = samples.DataX[(samples.Offset + sample) % samples.Size()];
                if (tick <= time) break;
                if (tick < newer) split = true;
                --sample;
            }
            const bool missing = !std::isfinite(b.DataY[k]) || b.DataY[k] < 0;
            if (missing || split) {
                emit(i + 1, last);
                last = missing ? i - 1 : i;
            }
            newer = time;
        }
        emit(i + 1, last);
    }

    void plot(const char* id, std::initializer_list<Series> series, Unit unit = Unit::Percent) const {
        PushID(id);
        const float w = GetContentRegionAvail().x;
        const bool narrow = w < em(30);
        const bool compact = narrow || GetWindowHeight() < em(13);
        float ceiling = 100;
        int index = 0;
        bool any = false;
        const ImGuiID plotID = GetID("series");
        auto* state = GetStateStorage();
        // Keep the legend outside the plot. Each live reading is also the
        // keyboard-accessible toggle for its trace. Reserve stable hit areas.
        const char* unavailable = compact ? "N/A" : "Unavailable";
        const float numberWidth = std::max(CalcTextSize(unavailable).x,
            CalcTextSize(unit == Unit::Rate ? "1023.9 MiB/s" :
                         unit == Unit::Celsius ? "100.0 C" : "100.0%").x);
        float labelWidth = 0;
        for (const auto& s : series)
            labelWidth = std::max(labelWidth, CalcTextSize(s.label).x);
        const float indent = em(compact ? .85f : 1.1f);
        const float gutter = em(compact ? .2f : .9f);
        const char* gap = compact ? " " : "    ";
        const float inlineWidth = indent + labelWidth + CalcTextSize(gap).x + numberWidth + gutter;
        const float stackedWidth = indent + std::max(labelWidth, numberWidth) + gutter;
        const int count = static_cast<int>(series.size());
        const bool stack = w < inlineWidth * count && w >= stackedWidth * count;
        const int columns = stack ? count : std::clamp(static_cast<int>(w / inlineWidth), 1, count);
        const float cellWidth = std::floor(w / columns);
        const float itemHeight = compact ? em(1.25f) : GetFrameHeight();
        for (const auto& s : series) {
            if (index % columns) SameLine(0, 0);
            const auto key = ImHashStr(s.label, 0, plotID);
            bool hidden = state->GetBool(key);
            const bool current = !s.buffer.Empty() && s.buffer.LatestX() == end &&
                                 std::isfinite(s.buffer.Back()) && s.buffer.Back() >= 0;
            char value[32], text[96];
            const char* number = current ? format(s.buffer.Back(), unit, value) : unavailable;
            std::snprintf(text, sizeof(text), "%s%s%s", s.label, gap, number);
            const auto pos = GetCursorScreenPos();
            const float secondLine = stack ? em(1.1f) : 0.f;
            PushID(s.label);
            if (Selectable("##trace", false, ImGuiSelectableFlags_NoPadWithHalfSpacing,
                           {cellWidth, itemHeight + secondLine})) {
                hidden = !hidden;
                state->SetBool(key, hidden);
            }
            if (IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                SetTooltip("%s %s%s", hidden ? "Show" : "Hide", s.label, current ? "" : " (unavailable)");
            auto* draw = GetWindowDrawList();
            const auto tint = GetColorU32(hidden ? Theme::TextSecondary() : s.color);
            const auto mark = pos + ImVec2(indent * .43f, itemHeight * .5f);
            if (hidden) draw->AddCircle(mark, em(.2f), tint, 0, em(.09f));
            else draw->AddCircleFilled(mark, em(.2f), tint);
            const auto base = pos + ImVec2(indent, (itemHeight - GetFontSize()) / 2);
            const auto ink = GetColorU32(hidden ? Theme::TextSecondary() : Theme::TextPrimary());
            draw->AddText(base, ink, stack ? s.label : text);
            if (stack) draw->AddText(base + ImVec2(0, secondLine), ink, number);
            PopID();
            ++index;
            if (!hidden) {
                any = true;
                if (unit != Unit::Percent)
                    ceiling = std::max(ceiling, 1.1f * s.buffer.MaxYInWindow(end - span()));
            }
        }
        if (!any) {
            note("Select a reading to show its history.");
            PopID();
            return;
        }
        if (unit == Unit::Rate) ceiling = std::max(1024.f, ceiling);
        if (unit == Unit::Celsius) ceiling = std::ceil(ceiling / 10.f) * 10.f;
        // Fit below the actual legend and device name. Charts farther down
        // the page still get at least half a viewport up to the preferred size.
        const float preferred = std::clamp(w * .235f, em(8.5f), em(18.f));
        const float viewport = std::max(em(4.f), GetWindowHeight() - em(.15f));
        const float remaining = GetContentRegionAvail().y - em(.15f);
        const float minimum = std::max(em(4.f), viewport * .5f);
        const float h = std::min(preferred, std::clamp(remaining, minimum, viewport));
        const float verticalPad = em(h < em(7.f) ? .45f : .72f);
        const float innerHeight = h - 2 * verticalPad - GetTextLineHeight() - ImPlot::GetStyle().LabelPadding.y;
        const int yTicks = innerHeight >= em(5.f) ? 5 : innerHeight >= em(2.5f) ? 3 : 2;
        // ImPlot centres the last tick on the right edge of the plot.
        const float inset = std::ceil(CalcTextSize("0 s").x * .5f + em(.4f));
        ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, {inset, verticalPad});
        if (ImPlot::BeginPlot("##trend", {-1, h}, ImPlotFlags_CanvasOnly | ImPlotFlags_NoChild |
                                ImPlotFlags_NoFrame | ImPlotFlags_NoInputs)) {
            constexpr int flags = ImPlotAxisFlags_NoTickMarks | ImPlotAxisFlags_NoHighlight;
            ImPlot::SetupAxes(nullptr, nullptr, flags, flags);
            plotLimits(end - span(), end, ceiling, innerHeight);
            float reference = end;
            ImPlot::SetupAxisFormat(ImAxis_X1, timeTick, &reference);
            if (unit == Unit::Rate) ImPlot::SetupAxisFormat(ImAxis_Y1, rateTick);
            else ImPlot::SetupAxisFormat(ImAxis_Y1, unit == Unit::Celsius ? "%.0f C" : "%.0f%%");
            ImPlot::SetupAxisTicks(ImAxis_X1, end - span(), end, narrow ? 3 : 5);
            ImPlot::SetupAxisTicks(ImAxis_Y1, 0., ceiling, yTicks);
            for (const auto& s : series)
                if (!state->GetBool(ImHashStr(s.label, 0, plotID))) line(s);
            // Snap to the actual sampling clock. Never interpolate values
            // from either side of a pause or from an absent GPU counter.
            const auto plotPos = ImPlot::GetPlotPos();
            if (IsWindowHovered() && IsMouseHoveringRect(plotPos, plotPos + ImPlot::GetPlotSize()) && !samples.Empty()) {
                const float cursor = static_cast<float>(ImPlot::GetPlotMousePos().x);
                const float pixel = span() / std::max(1.f, ImPlot::GetPlotSize().x);
                float closest = em(.45f) * pixel;
                float at = -1;
                for (int i = samples.Size() - 1; i >= 0; --i) {
                    const float t = samples.DataX[(samples.Offset + i) % samples.Size()];
                    if (t < cursor - closest || t < end - span()) break;
                    if (std::fabs(t - cursor) <= closest) {
                        closest = std::fabs(t - cursor);
                        at = t;
                    }
                }
                if (at >= 0) {
                    ImPlot::GetPlotDrawList()->AddLine(ImPlot::PlotToPixels(at, 0), ImPlot::PlotToPixels(at, ceiling),
                                                        GetColorU32(Theme::TextSecondary()));
                    if (BeginTooltip()) {
                        Text("%.1f s before latest", end - at);
                        for (const auto& s : series) {
                            if (state->GetBool(ImHashStr(s.label, 0, plotID))) continue;
                            const auto& b = s.buffer;
                            float v = -1;
                            for (int i = b.Size() - 1; i >= 0; --i) {
                                const int k = (b.Offset + i) % b.Size();
                                if (b.DataX[k] < at) break;
                                if (b.DataX[k] == at) { v = b.DataY[k]; break; }
                            }
                            char buf[32];
                            Text("%s    %s", s.label, format(v, unit, buf));
                        }
                        EndTooltip();
                    }
                }
            }
            ImPlot::EndPlot();
        }
        ImPlot::PopStyleVar();
        PopID();
    }
};

constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp |
    ImGuiTableFlags_NoSavedSettings;

void valueCell(const char* text) {
    TableNextColumn();
    TextWrapped("%s", text && *text ? text : "-");
}

void byteCell(uint64_t value) {
    char buf[32];
    valueCell(Theme::FormatBytes(value, buf, sizeof(buf)));
}

#if !RM_PLATFORM_MACOS
// WindowsDisk::queryIOCounters leaves the queue sentinel untouched when no
// PhysicalDisk instance matched this drive letter. Zero rates alone cannot
// distinguish an idle device from an unmatched one.
bool hasDiskCounters(const DiskInfo& volume) {
    return !RM_PLATFORM_WINDOWS || volume.avgQueueLength >= 0;
}
#endif

} // namespace

void App::renderCpuTab() {
    const auto& c = uiData_.cpu;
    const auto& s = uiData_.systemInfo;
    if (!lastConsumedSeq_ || !c.logicalCores) {
        note(lastConsumedSeq_ ? "Processor readings unavailable." : "Waiting for a sample.");
        return;
    }
    if (!s.cpuModel.empty()) note(s.cpuModel.c_str());
    const Timeline chart{elapsedSec_, plotWindowSec_, breaks_, hCpu_};
    chart.plot("cpu", {
        {"Total", hCpu_, Theme::AccentCyan},
        {"User", hCpuUser_, Theme::AccentBlue},
        {"Kernel", hCpuSys_, Theme::AccentOrange}
    });
    readings("summary", [&] {
        reading("Rolling average", "%.1f%%", c.averageUsage);
        reading("Rolling peak", "%.1f%%", c.highestUsage);
        reading("Idle", "%.1f%%", c.idlePercent);
        if (c.frequency > 0) reading("Clock", "%.0f MHz", c.frequency);
        if (c.temperature >= 0) reading("Temperature", "%.1f C", c.temperature);
        if (c.powerWatts >= 0) reading("Package power", "%.1f W", c.powerWatts);
    }, 6, 9.4f);

    // Dense, independently labelled small multiples. A saturated core stays
    // visible even on machines where it barely moves the aggregate trace.
    if (!c.cores.empty() && details("Logical processors", true)) {
        ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(0, em(.15f)));
        ImPlot::PushStyleVar(ImPlotStyleVar_PlotMinSize, ImVec2(1, 1));
        ImPlot::PushStyleVar(ImPlotStyleVar_PlotBorderSize, 0.f);
        readings("cores", [&] {
            for (size_t i = 0; i < c.cores.size(); ++i) {
                if (!TableNextColumn()) continue;
                const auto& core = c.cores[i];
                PushID(static_cast<int>(i));
                const auto color = core.coreType == "E-Core" ? Theme::AccentBlue : Theme::AccentCyan;
                TextWrapped("%d%s%s    %.1f%%", core.id, core.coreType.empty() ? "" : " ",
                            core.coreType.c_str(), core.usage);
                meter(core.usage, color);
                if (i < hCores_.size() && ImPlot::BeginPlot("##history", {-1, em(3.f)},
                        ImPlotFlags_CanvasOnly | ImPlotFlags_NoChild | ImPlotFlags_NoInputs | ImPlotFlags_NoFrame)) {
                    ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_NoDecorations);
                    plotLimits(elapsedSec_ - chart.span(), elapsedSec_, 100.f, em(2.7f));
                    chart.line({"Load", hCores_[i], color}, true);
                    ImPlot::EndPlot();
                }
                PopID();
            }
        }, 8, 10.5f);
        ImPlot::PopStyleVar(3);
    }
    if (details("Scheduling and load")) {
        readings("scheduling", [&] {
            reading("System threads", "%d", c.totalThreads);
            reading("Context switches", "%.0f/s", c.contextSwitchesPerSec);
            reading("Interrupts", "%.0f/s", c.interruptsPerSec);
            reading("System calls", "%.0f/s", c.systemCallsPerSec);
            if (c.loadAvg1 >= 0) reading("Load, 1 min", "%.2f", c.loadAvg1);
            if (c.loadAvg5 >= 0) reading("Load, 5 min", "%.2f", c.loadAvg5);
            if (c.loadAvg15 >= 0) reading("Load, 15 min", "%.2f", c.loadAvg15);
            if (c.psiSomeAvg10 >= 0) reading("CPU stalls, 10 s", "%.1f%%", c.psiSomeAvg10);
            if (c.dpcPercent >= 0) reading("DPC / soft IRQ", "%.1f%%", c.dpcPercent);
            if (c.irqPercent >= 0) reading("Hardware IRQ", "%.1f%%", c.irqPercent);
            if (c.iowaitPercent >= 0) reading("I/O wait", "%.1f%%", c.iowaitPercent);
            if (c.stealPercent >= 0) reading("Steal time", "%.1f%%", c.stealPercent);
        });
    }
    if (details("Processor and cache")) {
        readings("processor", [&] {
            named("Vendor", s.cpuVendor);
            if (c.physicalCores > 0) reading("Physical cores", "%d", c.physicalCores);
            reading("Logical processors", "%d", c.logicalCores);
            if (c.perfCores > 0) reading("Performance cores", "%d", c.perfCores);
            if (c.effCores > 0) reading("Efficiency cores", "%d", c.effCores);
            if (c.baseFrequency > 0) reading("Base clock", "%.0f MHz", c.baseFrequency);
            if (c.maxFrequency > 0) reading("Max clock", "%.0f MHz", c.maxFrequency);
            if (s.l1CacheKB) reading("L1 cache", "%u KiB", s.l1CacheKB);
            if (s.l1InstCacheKB) reading("L1 instructions", "%u KiB", s.l1InstCacheKB);
            if (s.l1DataCacheKB) reading("L1 data", "%u KiB", s.l1DataCacheKB);
            if (s.l2CacheKB) reading("L2 cache", "%u KiB", s.l2CacheKB);
            if (s.l3CacheKB) reading("L3 cache", "%u KiB", s.l3CacheKB);
        });
    }
}

void App::renderMemoryTab() {
    const auto& m = uiData_.memory;
    const auto& modules = uiData_.systemInfo.memoryModules;
    if (!lastConsumedSeq_ || m.totalBytes == 0) {
        note(lastConsumedSeq_ ? "Memory readings unavailable." : "Waiting for a sample.");
        return;
    }
    const Timeline chart{elapsedSec_, plotWindowSec_, breaks_, hCpu_};
    if (m.swapTotal)
        chart.plot("usage", {{"RAM", hMem_, Theme::AccentBlue}, {"Swap", hSwap_, Theme::AccentOrange}});
    else
        chart.plot("usage", {{"RAM", hMem_, Theme::AccentBlue}});
    readings("physical", [&] {
        bytes("Used", m.usedBytes);
        bytes("Available", m.availableBytes);
        bytes("Total", m.totalBytes);
        status("Pressure", m.pressure);
    }, 4, 9.f);
    // Cached pages can be reclaimable. The provider's used and available
    // values partition physical memory. Cache and buffers can overlap them.
    meter(m.usagePercent, Theme::AccentBlue);

    section("Largest processes");
    if (m.topProcesses.empty()) {
        note("No process memory readings.");
    } else if (BeginTable("consumers", 3, tableFlags)) {
        TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, 2.f);
        TableSetupColumn("PID", ImGuiTableColumnFlags_WidthStretch, 1.f);
        TableSetupColumn("Memory", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        TableHeadersRow();
        for (const auto& process : m.topProcesses) {
            valueCell(process.name.c_str());
            TableNextColumn();
            TextWrapped("%d", process.pid);
            byteCell(process.memoryBytes);
        }
        EndTable();
    }

    if (details("Allocation and paging")) {
        readings("allocation", [&] {
            reading("Rolling average", "%.1f%%", m.averageUsage);
            if (m.swapTotal) {
                bytes("Swap / pagefile used", m.swapUsed);
                bytes("Swap / pagefile size", m.swapTotal);
            } else reading("Swap / pagefile", "%s", "No capacity reported");
            if (m.committedBytes || m.commitLimitBytes) bytes("Committed", m.committedBytes);
            if (m.commitLimitBytes) bytes("Commit limit", m.commitLimitBytes);
            reading("Page faults", "%.0f/s", m.pageFaultsPerSec);
            bytes("Cached", m.cachedBytes);
#if RM_PLATFORM_WINDOWS
            bytes("Paged pool", m.pagedPoolBytes);
            bytes("Nonpaged pool", m.nonPagedPoolBytes);
#else
            bytes("Free", m.freeBytes);
#if RM_PLATFORM_MACOS
            bytes("Wired", m.wiredBytes);
            bytes("Compressed", m.compressedBytes);
#else
            bytes("Buffers", m.bufferedBytes);
            bytes("Shared", m.sharedBytes);
            bytes("Slab", m.slabBytes);
#endif
#endif
            if (m.psiSomeAvg10 >= 0) reading("Memory stalls, 10 s", "%.1f%%", m.psiSomeAvg10);
        });
    }
    if (!modules.empty() && details("Installed memory")) {
        for (size_t i = 0; i < modules.size(); ++i) {
            const auto& module = modules[i];
            PushID(static_cast<int>(i));
            if (i) Separator();
            readings("module", [&] {
                reading("Slot", "%s", module.slot.empty() ? "-" : module.slot.c_str());
                if (module.capacityBytes) bytes("Capacity", module.capacityBytes);
                else reading("Capacity", "%s", "Empty");
                named("Type", module.type);
                named("Form factor", module.formFactor);
                if (module.speedMTs) reading("Speed", "%u MT/s", module.speedMTs);
                named("Manufacturer", module.manufacturer);
                named("Part number", module.partNumber);
            });
            PopID();
        }
    }
}

static void timedRead(const SampleWindow& poll) {
    if (poll.sequence) {
        using namespace std::chrono;
        const auto ms = poll.completedUtcUs / 1000;
        char status[144];
        std::snprintf(status,sizeof(status),"%s%02d:%02d:%02d.%03d UTC    %.0f ms ago    Query %.1f ms",
            poll.pending ? "Waiting. Last read " : "Read ",
            int(ms / 3600000 % 24), int(ms / 60000 % 60), int(ms / 1000 % 60), int(ms % 1000),
            duration<double, std::milli>(steady_clock::now()-poll.completed).count(),
            duration<double, std::milli>(poll.completed-poll.started).count());
        note(status);
    }
}

void App::renderDiskTab() {
    const auto& d = uiData_.disk;
    timedRead(d);
    if (!lastConsumedSeq_ || d.disks.empty()) {
        note(!lastConsumedSeq_ || d.pending ? "Waiting for storage readings." :
            d.failed ? "Storage reading unavailable or expired." : "No storage volumes reported.");
        return;
    }
    const Timeline chart{elapsedSec_, plotWindowSec_, breaks_, hCpu_};
    chart.plot("throughput", {
        {"Read", hDiskRead_, Theme::AccentGreen},
        {"Write", hDiskWrite_, Theme::AccentOrange}
    }, Unit::Rate);
    const bool ratesReady = lastConsumedSeq_ > 1 && d.hasRates();
    readings("activity", [&] {
        if (ratesReady) {
            reading("Read operations", "%.0f/s", d.totalReadOps);
            reading("Write operations", "%.0f/s", d.totalWriteOps);
        }
        reading("Volumes", "%zu", d.disks.size());
        if (d.psiSomeAvg10 >= 0) reading("I/O stalls, 10 s", "%.1f%%", d.psiSomeAvg10);
#if RM_PLATFORM_MACOS
        // IOKit publishes aggregate timing on the first entry only.
        if (ratesReady) {
            reading("Time busy", "%.1f%%", d.disks.front().utilizationPct);
            if (d.disks.front().avgLatencyMs >= 0) reading("Latency", "%.1f ms", d.disks.front().avgLatencyMs);
        }
#endif
    }, d.psiSomeAvg10 >= 0 ? 4 : 3, 9.4f);

    if (details("Compare volumes")) {
#if RM_PLATFORM_WINDOWS
        note("Activity is measured per physical disk. Volumes on the same disk share its counters.");
#endif
        constexpr int flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX |
            ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit;
        const float preferred = em(4.f + 2.8f * static_cast<float>(std::min<size_t>(d.disks.size(), 6)));
        const float height = std::min(preferred, std::max(em(4.5f), GetWindowHeight() - em(.15f)));
        struct Column { const char* name; float width; };
        constexpr Column columns[] = {
            {"Device", 7}, {"Mount / FS", 10}, {"Model", 14}, {"Type", 9},
            {"Used / total", 16}, {"Space used", 7},
#if !RM_PLATFORM_MACOS
            {"Disk read / write", 18}, {"Disk IOPS R/W", 9}, {"Disk busy", 7}, {"Latency", 7}, {"Avg queue", 7},
#endif
            {"Temp", 7}, {"Health", 10}
        };
        if (BeginTable("volume-comparison", IM_ARRAYSIZE(columns), flags, {0, height})) {
            for (auto col : columns) TableSetupColumn(col.name, ImGuiTableColumnFlags_WidthFixed, em(col.width));
            TableSetupScrollFreeze(1, 1);
            TableHeadersRow();
            for (const auto& vol : d.disks) {
                char left[32], right[32];
                valueCell(vol.device.c_str());
                TableNextColumn();
                TextWrapped("%s  %s", vol.mountPoint.c_str(), vol.fsType.c_str());
                valueCell(vol.model.c_str());
                TableNextColumn();
                TextWrapped("%s %s", vol.interfaceType.c_str(), vol.isSSD == 1 ? "SSD" :
                            vol.isSSD == 0 ? "HDD" : vol.isRemovable ? "Removable" : "Disk");
                TableNextColumn();
                if (vol.totalBytes) TextWrapped("%s / %s", Theme::FormatBytes(vol.usedBytes, left, sizeof(left)),
                                               Theme::FormatBytes(vol.totalBytes, right, sizeof(right)));
                else note("-");
                TableNextColumn();
                if (vol.totalBytes) TextWrapped("%.1f%%", vol.usagePercent);
                else note("-");
#if !RM_PLATFORM_MACOS
                const bool activity = ratesReady && hasDiskCounters(vol);
                TableNextColumn();
                if (activity) TextWrapped("%s / %s", Theme::FormatRate(vol.readBytesPerSec, left, sizeof(left)),
                                          Theme::FormatRate(vol.writeBytesPerSec, right, sizeof(right)));
                else note("-");
                TableNextColumn();
                if (activity) TextWrapped("%.0f / %.0f", vol.readOpsPerSec, vol.writeOpsPerSec);
                else note("-");
                TableNextColumn();
                if (activity && vol.utilizationPct >= 0) TextWrapped("%.1f%%", vol.utilizationPct);
                else note("-");
                TableNextColumn();
                if (activity && vol.avgLatencyMs >= 0) TextWrapped("%.1f ms", vol.avgLatencyMs);
                else note("-");
                TableNextColumn();
                if (activity && vol.avgQueueLength >= 0) TextWrapped("%.2f", vol.avgQueueLength);
                else note("-");
#endif
                TableNextColumn();
                if (vol.temperature >= 0) TextWrapped("%.1f C", vol.temperature);
                else note("-");
                valueCell(vol.healthStatus.c_str());
            }
            EndTable();
        }
    }

    for (const auto& vol : d.disks) {
        PushID(vol.device.c_str());
        PushID(vol.mountPoint.c_str());
        const std::string& title = vol.mountPoint.empty() ? vol.device : vol.mountPoint;
        section(title.empty() ? "Volume" : title.c_str());
        if (vol.totalBytes) {
            readings("volume", [&] {
                reading("Space used", "%.1f%%", vol.usagePercent);
                bytes("Used", vol.usedBytes);
                bytes("Free", vol.freeBytes);
                bytes("Capacity", vol.totalBytes);
            }, 4, 7.f);
            meter(vol.usagePercent, Theme::AccentGreen);
        } else note("Capacity unavailable.");
        if (vol.healthStatus == "Critical" || vol.healthStatus == "Warning") {
            PushStyleColor(ImGuiCol_Text, vol.healthStatus == "Critical" ? Theme::AccentRed : Theme::AccentOrange);
            TextWrapped("Drive health   %s", vol.healthStatus.c_str());
            PopStyleColor();
        }
        if (details("Volume details")) {
            readings("device", [&] {
                named("Device", vol.device);
                named("Mount point", vol.mountPoint);
                named("File system", vol.fsType);
                named("Model", vol.model);
                named("Interface", vol.interfaceType);
                if (vol.isSSD >= 0 || vol.isRemovable)
                    reading("Type", "%s%s", vol.isSSD == 1 ? "SSD" : vol.isSSD == 0 ? "HDD" : "Disk",
                            vol.isRemovable ? " (removable)" : "");
                if (vol.temperature >= 0) {
                    using namespace std::chrono;
                    if (vol.temperatureRead != steady_clock::time_point{}) {
                        const auto age = duration<double>(steady_clock::now()-vol.temperatureRead).count();
                        reading("Temperature", "%.1f C   %.1f s ago", vol.temperature, age);
                    } else reading("Temperature", "%.1f C", vol.temperature);
                }
                status("Health", vol.healthStatus);
            });
#if !RM_PLATFORM_MACOS
            TextWrapped("%s", RM_PLATFORM_WINDOWS ? "Physical disk activity" : "Device activity");
            if (!ratesReady) note("Waiting for rates.");
            else if (!hasDiskCounters(vol)) note("Disk counters unavailable.");
            else {
                if (RM_PLATFORM_WINDOWS) note("Includes all volumes on this disk.");
                readings("device-activity", [&] {
                    char buf[32];
                    reading("Read", "%s", Theme::FormatRate(vol.readBytesPerSec, buf, sizeof(buf)));
                    reading("Write", "%s", Theme::FormatRate(vol.writeBytesPerSec, buf, sizeof(buf)));
                    if (vol.utilizationPct >= 0) reading("Time busy", "%.1f%%", vol.utilizationPct);
                    reading("Read operations", "%.0f/s", vol.readOpsPerSec);
                    reading("Write operations", "%.0f/s", vol.writeOpsPerSec);
                    if (vol.avgLatencyMs >= 0) reading("Latency", "%.1f ms", vol.avgLatencyMs);
                    if (vol.avgQueueLength >= 0) reading("Average queue", "%.2f", vol.avgQueueLength);
                }, 4, 9.4f);
            }
#endif
        }
        PopID();
        PopID();
    }

#if RM_PLATFORM_WINDOWS
    section("NVMe controller health");
    note("Volumes on the same controller share these readings.");
    if (disk_ && Button("Read NVMe health once")) disk_->requestHealthRefresh();
    for (const auto& vol : d.disks) {
        const auto& health = vol.nvme;
        if (health.status == "Not requested") continue;
        PushID(vol.device.c_str());
        TextWrapped("%s    %s", vol.device.c_str(), health.status.c_str());
        if (health.sampledAtMs > 0) {
            const auto age = std::max<int64_t>(0, uiData_.timestampMs - health.sampledAtMs) / 1000;
            char buf[80];
            std::snprintf(buf, sizeof(buf), "Cached for %lld s at last sample", static_cast<long long>(age));
            note(buf);
        }
        if (health.status == "Available") {
            readings("controller", [&] {
                if (health.percentageUsed >= 0)
                    reading("Estimated endurance used", "%d%%", health.percentageUsed);
                if (health.availableSparePct >= 0) reading("Spare", "%d%%", health.availableSparePct);
                if (health.spareThresholdPct >= 0) reading("Spare threshold", "%d%%", health.spareThresholdPct);
                if (health.criticalWarning >= 0)
                    reading("Warning bits", "0x%02X", static_cast<unsigned>(health.criticalWarning));
                if (health.terabytesWritten >= 0) reading("Host writes", "%.3f TB", health.terabytesWritten);
                if (health.mediaErrors >= 0) reading("Media errors", "%lld", static_cast<long long>(health.mediaErrors));
                if (health.powerOnHours >= 0) reading("Power on", "%lld h", static_cast<long long>(health.powerOnHours));
                if (health.unsafeShutdowns >= 0)
                    reading("Unsafe shutdowns", "%lld", static_cast<long long>(health.unsafeShutdowns));
            });
        }
        PopID();
    }
#endif
}

void App::renderGpuTab() {
    const auto& gpu = uiData_.gpu;
    const auto& devices = gpu.gpus;
    timedRead(gpu);
    if (devices.empty()) {
        note(!plan_.gpu ? "GPU collection disabled." :
            gpu.pending || !lastConsumedSeq_ ? "Waiting for a GPU reading." : "No graphics adapters reported.");
        return;
    }
    const float end = hGpuReads_.Empty() ? elapsedSec_ : hGpuReads_.LatestX();
    const Timeline chart{end, plotWindowSec_, breaks_, hGpuReads_};
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& g = devices[i];
        PushID(static_cast<int>(i));
        if (i) { Spacing(); Separator(); Spacing(); }
        TextWrapped("GPU %zu    %s", i, g.name.c_str());
        const bool load = g.available && g.telemetrySupported && g.utilization >= 0;
        const bool memory = g.memoryKnown && g.memoryTotal > 0;
        const bool shared = g.sharedMemoryKnown && g.sharedMemoryTotal > 0;
        if (!load) note("GPU load unavailable.");
        // The rolling buffers belong only to adapter zero, even if another
        // adapter is currently busier or is the only one reporting counters.
        if (i == 0 && (load || memory)) {
            const Series activity{"Load", hGpuReads_, Theme::AccentPurple};
            const Series vram{"VRAM", hGpuMem_, Theme::AccentBlue};
            if (load && memory) chart.plot("gpu", {activity, vram});
            else if (load) chart.plot("gpu", {activity});
            else chart.plot("gpu", {vram});
        }
        if (load || memory || shared || !g.busiestEngine.empty()) {
            readings("memory", [&] {
                if (i && load) reading("Load", "%.1f%%", g.utilization);
                if (memory) {
                    if (i) reading("VRAM", "%.1f%%", g.memoryPercent);
                    bytes("VRAM used", g.memoryUsed);
                    bytes("VRAM size", g.memoryTotal);
                }
                if (shared) {
                    bytes("Shared used", g.sharedMemoryUsed);
                    bytes("Shared size", g.sharedMemoryTotal);
                }
                if (!g.busiestEngine.empty() && g.busiestEnginePct >= 0)
                    reading("Busiest engine", "%s    %.1f%%", g.busiestEngine.c_str(), g.busiestEnginePct);
            }, 4, 9.2f);
            if (memory) meter(g.memoryPercent, Theme::AccentBlue);
        }

        if (i == 0 && g.temperature >= 0 && !hGpuTemp_.Empty())
            chart.plot("thermal", {{"Temperature", hGpuTemp_, Theme::AccentOrange}}, Unit::Celsius);

        if (details("Device and sensors")) {
            readings("specs", [&] {
                named("Vendor", g.vendor);
                named("Driver", g.driver);
                named("PCI address", g.pciBusId);
                if (g.temperature >= 0) reading("Temperature", "%.1f C", g.temperature);
                if (g.powerWatts >= 0) reading("Power", "%.1f W", g.powerWatts);
                if (g.powerLimitWatts > 0) reading("Power limit", "%.1f W", g.powerLimitWatts);
                if (g.fanPercent >= 0) reading("Fan", "%.0f%%", g.fanPercent);
                if (g.clockMHz > 0) reading("Core clock", "%.0f MHz", g.clockMHz);
                if (g.memClockMHz > 0) reading("Memory clock", "%.0f MHz", g.memClockMHz);
                if (g.encoderUtil >= 0) reading("Video encode", "%.1f%%", g.encoderUtil);
                if (g.decoderUtil >= 0) reading("Video decode", "%.1f%%", g.decoderUtil);
            });
            if (g.temperature < 0 && g.powerWatts < 0 && g.clockMHz <= 0)
                note("Temperature, power and clock sensors are unavailable from this driver.");
        }
        PopID();
    }
}

void App::renderSensorsTab() {
    const auto& p = uiData_.power;
    const auto& s = uiData_.sensors;
    if (!lastConsumedSeq_ || (s.pending && !s.sequence)) {
        note("Waiting for power and thermal readings.");
        return;
    }
    if (s.failed) {
        note("Power and thermal readings unavailable or expired.");
        return;
    }
    timedRead(s);
    if (p.hasBattery) {
        if (p.chargePercent >= 0) {
            const float end = hBattery_.Empty() ? elapsedSec_ : hBattery_.LatestX();
            const Timeline chart{end, plotWindowSec_, breaks_, hBattery_};
            chart.plot("battery", {{"Charge", hBattery_, Theme::BatteryColor(p.chargePercent, p.charging)}});
        } else note("Battery charge unavailable.");
    }
    readings("power", [&] {
        reading("Power source", "%s", !p.acKnown ? "Unknown" :
                p.onACPower ? "AC power" : p.hasBattery ? "Battery" : "Unknown");
        if (p.hasBattery) {
            status("Battery", p.status);
            if (std::fabs(p.powerRateWatts) > .05f) reading("Power flow", "%+.2f W", p.powerRateWatts);
            if (p.timeRemainingSeconds > 0) {
                char buf[48];
                reading("Est. remaining", "%s", Theme::FormatDuration(p.timeRemainingSeconds, buf, sizeof(buf)));
            }
        } else reading("Battery", "%s", "None reported");
        if (p.lowPowerMode) reading("Low power mode", "%s", "On");
        named("Power plan", p.powerPlan);
    });
    if (p.hasBattery && details("Battery details")) {
        if (p.chargePercent >= 0) meter(p.chargePercent, Theme::BatteryColor(p.chargePercent, p.charging));
        readings("battery-details", [&] {
            reading("Charging", "%s", p.charging ? "Yes" : "No");
            if (p.voltageV > 0) reading("Voltage", "%.2f V", p.voltageV);
            if (p.temperatureC >= 0) reading("Temperature", "%.1f C", p.temperatureC);
            if (p.designCapacityMWh || p.fullChargeCapacityMWh || p.currentCapacityMWh)
                reading("Current capacity", "%u mWh", p.currentCapacityMWh);
            if (p.fullChargeCapacityMWh) reading("Full charge", "%u mWh", p.fullChargeCapacityMWh);
            if (p.designCapacityMWh) reading("Design capacity", "%u mWh", p.designCapacityMWh);
            if (p.wearPercent >= 0) {
                reading("Battery health", "%.1f%%", 100.f - p.wearPercent);
                reading("Wear", "%.1f%%", p.wearPercent);
            }
            if (p.cycleCount >= 0) reading("Cycles", "%d", p.cycleCount);
            named("Manufacturer", p.manufacturer);
            named("Chemistry", p.chemistry);
        });
    }

    section("Temperature");
    if (!s.thermalState.empty() && (!s.thermals.empty() || s.thermalState != "Nominal")) {
        PushStyleColor(ImGuiCol_Text, s.thermalState == "Critical" ? Theme::AccentRed :
            s.thermalState == "Serious" ? Theme::AccentOrange : Theme::TextPrimary());
        TextWrapped("Thermal state    %s", s.thermalState.c_str());
        PopStyleColor();
    }
    if (!s.note.empty()) note(s.note.c_str());
    if (s.thermals.empty()) {
        // Windows supplies the specific firmware reason in its empty snapshot.
        if (!RM_PLATFORM_WINDOWS || s.note.empty()) note("No temperature readings reported.");
    } else {
        const bool narrow = GetContentRegionAvail().x < em(28);
        TextWrapped("%zu sensors", s.thermals.size());
        if (BeginTable("temperatures", narrow ? 3 : 4, tableFlags)) {
            TableSetupColumn("Sensor", ImGuiTableColumnFlags_WidthStretch, 2.f);
            if (!narrow) TableSetupColumn("Category", ImGuiTableColumnFlags_WidthStretch, 1.25f);
            TableSetupColumn("Temp", ImGuiTableColumnFlags_WidthStretch, 1.15f);
            TableSetupColumn("Critical", ImGuiTableColumnFlags_WidthStretch, 1.1f);
            TableHeadersRow();
            for (const auto& sensor : s.thermals) {
                valueCell(sensor.name.c_str());
                if (!narrow) valueCell(sensor.category.c_str());
                else if (!sensor.category.empty()) note(sensor.category.c_str());
                TableNextColumn();
                if (sensor.tempC >= 0) {
                    const bool hot = sensor.criticalC > 0 && sensor.tempC >= sensor.criticalC;
                    PushStyleColor(ImGuiCol_Text, hot ? Theme::AccentRed : Theme::TextPrimary());
                    TextWrapped("%.1f C", sensor.tempC);
                    PopStyleColor();
                } else note("-");
                TableNextColumn();
                if (sensor.criticalC > 0) TextWrapped("%.0f C", sensor.criticalC);
                else note("-");
            }
            EndTable();
        }
    }

    section("Cooling and voltage");
    if (s.fans.empty()) note("No fan readings reported.");
    else {
        TextWrapped("%zu fans", s.fans.size());
        if (BeginTable("fans", 3, tableFlags)) {
            TableSetupColumn("Fan", ImGuiTableColumnFlags_WidthStretch, 2.f);
            TableSetupColumn("RPM", ImGuiTableColumnFlags_WidthStretch, 1.f);
            TableSetupColumn("Duty", ImGuiTableColumnFlags_WidthStretch, 1.f);
            TableHeadersRow();
            for (const auto& fan : s.fans) {
                valueCell(fan.name.c_str());
                TableNextColumn();
                if (fan.rpm >= 0) TextWrapped("%d", fan.rpm);
                else note("-");
                TableNextColumn();
                if (fan.percent >= 0) TextWrapped("%.0f%%", fan.percent);
                else note("-");
            }
            EndTable();
        }
    }
    if (!s.voltages.empty()) {
        Spacing();
        TextWrapped("%zu voltage rails", s.voltages.size());
        if (BeginTable("voltages", 2, tableFlags)) {
            TableSetupColumn("Rail", ImGuiTableColumnFlags_WidthStretch, 2.f);
            TableSetupColumn("Reading", ImGuiTableColumnFlags_WidthStretch, 1.f);
            TableHeadersRow();
            for (const auto& rail : s.voltages) {
                valueCell(rail.name.c_str());
                TableNextColumn();
                TextWrapped("%.3f V", rail.volts);
            }
            EndTable();
        }
    }
}
