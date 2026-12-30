/**
 * @file theme.h
 * @brief Resource monitor palettes, ImGui and ImPlot styling, widgets and formatters.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"
#include "implot.h"

namespace Theme {

// ---- Accent & Semantic Palette --------------------------------------------

// Opaque sRGB values keep selection contrast independent of the surface below.
inline constexpr ImVec4 FromHex(unsigned rgb) {
    return {((rgb >> 16) & 255u) / 255.0f, ((rgb >> 8) & 255u) / 255.0f,
            (rgb & 255u) / 255.0f, 1.0f};
}

struct Palette {
    ImVec4 bgCanvas;
    ImVec4 bgPanel;
    ImVec4 bgCard;
    ImVec4 bgElevated;
    ImVec4 border;
    ImVec4 textPrimary;
    ImVec4 textSecondary;
    ImVec4 trackBg;
    bool   isDark = true;
    bool   highContrast = false;
    ImVec4 controlBorder;
    ImVec4 selected;
    ImVec4 hovered;
    ImVec4 active;
    std::array<ImVec4, 16> series;
};

inline constexpr Palette MakePalette(bool dark, bool highContrast) {
    auto color = [highContrast](unsigned normal, unsigned strong) {
        return FromHex(highContrast ? strong : normal);
    };
    if (dark) {
        return {
            .bgCanvas      = color(0x1D1C20, 0x000000),
            .bgPanel       = color(0x242327, 0x090E10),
            .bgCard        = color(0x26252A, 0x0E1315),
            .bgElevated    = color(0x343238, 0x171E21),
            .border        = color(0x3F3D43, 0x718086),
            .textPrimary   = color(0xF7F3EC, 0xFFFFFF),
            .textSecondary = color(0xBCB8BF, 0xE1E9EB),
            .trackBg       = color(0x424047, 0x303B3E),
            .isDark        = true,
            .highContrast  = highContrast,
            .controlBorder = color(0x89858B, 0xC8D2D5),
            .selected      = color(0x40383B, 0x102F2D),
            .hovered       = color(0x37353B, 0x282F32),
            .active        = color(0x4C3A39, 0x193C39),
            .series = {
                FromHex(0xFFA182),        color(0xEFC266, 0xFFCA7C),
                color(0x8CC1F6, 0x9CD0FF), color(0xFF9199, 0xFFAEA7),
                color(0x70D3AE, 0xB2ED9F), color(0xC9A7FB, 0xDECBFF),
                color(0xE4D376, 0xFFE980), color(0xF39AC7, 0xFFB7D9),
                FromHex(0x80DCF4), FromHex(0xF5AB7C), FromHex(0xB8DD88), FromHex(0xE7AAFA),
                FromHex(0xF5E3AB), FromHex(0xA6BEF4), FromHex(0xFFB9C7), FromHex(0x94ECD0)
            }
        };
    }
    return {
        .bgCanvas      = color(0xFBFAF7, 0xFFFFFF),
        .bgPanel       = color(0xF1EFEB, 0xF7F9F9),
        .bgCard        = FromHex(0xFFFFFF),
        .bgElevated    = color(0xEAE7E2, 0xEEF1F2),
        .border        = color(0xDCD8D2, 0x6B787B),
        .textPrimary   = color(0x282529, 0x000000),
        .textSecondary = color(0x625D64, 0x293238),
        .trackBg       = FromHex(0xE3DFDA),
        .isDark        = false,
        .highContrast  = highContrast,
        .controlBorder = color(0x807B77, 0x3C484D),
        .selected      = color(0xF4E1D7, 0xD9F2ED),
        .hovered       = color(0xECE9E5, 0xE3ECED),
        .active        = color(0xF0D9CD, 0xCDE8E2),
        .series = {
            FromHex(0xA83E1B),        color(0x895604, 0x703500),
            color(0x205992, 0x14427A), color(0xA32931, 0x8B1724),
            color(0x006853, 0x104A1F), color(0x7344A3, 0x4C2680),
            color(0x725500, 0x544000), color(0x8F3164, 0x711142),
            FromHex(0x005D72), FromHex(0x883D1B), FromHex(0x465E16), FromHex(0x7B3B86),
            FromHex(0x70500A), FromHex(0x33498C), FromHex(0x933251), FromHex(0x005B41)
        }
    };
}

inline Palette& Current() {
    static Palette p = MakePalette(true, false);
    return p;
}

// Apply updates the same palette in place, so existing widget names stay live.
inline const ImVec4& AccentInk    = Current().series[0];
inline const ImVec4& AccentCyan   = AccentInk; // Original token used by detail views.
inline const ImVec4& AccentOrange = Current().series[1];
inline const ImVec4& AccentBlue   = Current().series[2];
inline const ImVec4& AccentRed    = Current().series[3];
inline const ImVec4& AccentGreen  = Current().series[4];
inline const ImVec4& AccentPurple = Current().series[5];
inline const ImVec4& AccentYellow = Current().series[6];
inline const ImVec4& AccentPink   = Current().series[7];

inline ImVec4 TextPrimary()   { return Current().textPrimary; }
inline ImVec4 TextSecondary() { return Current().textSecondary; }
inline ImVec4 BgDark()        { return Current().bgCanvas; }
inline ImVec4 BgCard()        { return Current().bgCard; }

// ---- Severity & Temperature Colors ----------------------------------------

inline ImVec4 SeverityColor(float pct) {
    if (pct < 35.0f) return AccentGreen;
    if (pct < 60.0f) return AccentCyan;
    if (pct < 80.0f) return AccentOrange;
    return AccentRed;
}

inline ImVec4 TempColor(float tempC) {
    if (tempC < 0.0f)  return TextSecondary();
    if (tempC < 55.0f) return AccentGreen;
    if (tempC < 72.0f) return AccentOrange;
    return AccentRed;
}

inline ImVec4 BatteryColor(float pct, bool charging) {
    if (charging)     return AccentCyan;
    if (pct < 15.0f)  return AccentRed;
    if (pct < 35.0f)  return AccentOrange;
    return AccentGreen;
}

inline ImVec4 CoreColor(int idx) {
    const auto& colors = Current().series;
    return colors[static_cast<unsigned>(idx) % colors.size()];
}

// Call between frames, before applying the current DPI scale. ScaleAllSizes
// rounds its results, so always start from fresh, unscaled dimensions.
inline void Apply(bool darkMode = true, bool highContrast = false) {
    Palette& p = Current();
    p = MakePalette(darkMode, highContrast);

    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle{};
    s.WindowRounding    = 6.0f;
    s.ChildRounding     = 3.0f;
    s.FrameRounding     = 4.0f;
    s.PopupRounding     = 6.0f;
    s.GrabRounding      = 4.0f;
    s.TabRounding       = 4.0f;
    s.ScrollbarRounding = 4.0f;
    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = highContrast ? 1.5f : 0.0f;
    s.WindowPadding     = ImVec2(12, 10);
    s.FramePadding      = ImVec2(9, 5);
    s.ItemSpacing       = ImVec2(10, 8);
    s.ItemInnerSpacing  = ImVec2(6, 4);
    s.CellPadding       = ImVec2(7, 5);
    s.ScrollbarSize     = 10.0f;
    s.GrabMinSize       = 14.0f;
    s.DisabledAlpha     = highContrast ? 0.90f : 0.78f;

    const ImVec4 focus = highContrast ? p.textPrimary : AccentCyan;
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                  = p.textPrimary;
    c[ImGuiCol_TextDisabled]          = p.textSecondary;
    c[ImGuiCol_WindowBg]              = p.bgCanvas;
    c[ImGuiCol_ChildBg]               = p.bgPanel;
    c[ImGuiCol_PopupBg]               = p.bgCard;
    c[ImGuiCol_Border]                = p.controlBorder;
    c[ImGuiCol_BorderShadow]          = {0, 0, 0, 0};
    c[ImGuiCol_FrameBg]               = p.bgElevated;
    c[ImGuiCol_FrameBgHovered]        = p.hovered;
    c[ImGuiCol_FrameBgActive]         = p.active;
    c[ImGuiCol_TitleBg]               = p.bgPanel;
    c[ImGuiCol_TitleBgActive]         = p.bgCard;
    c[ImGuiCol_TitleBgCollapsed]      = p.bgPanel;
    c[ImGuiCol_MenuBarBg]             = p.bgPanel;
    c[ImGuiCol_ScrollbarBg]           = p.bgCanvas;
    c[ImGuiCol_ScrollbarGrab]         = highContrast ? p.controlBorder : p.trackBg;
    c[ImGuiCol_ScrollbarGrabHovered]  = p.textSecondary;
    c[ImGuiCol_ScrollbarGrabActive]   = AccentCyan;
    c[ImGuiCol_CheckMark]             = AccentCyan;
    c[ImGuiCol_SliderGrab]            = AccentCyan;
    c[ImGuiCol_SliderGrabActive]      = p.textPrimary;
    c[ImGuiCol_Button]                = p.bgElevated;
    c[ImGuiCol_ButtonHovered]         = p.hovered;
    c[ImGuiCol_ButtonActive]          = p.active;
    c[ImGuiCol_Header]                = p.selected;
    c[ImGuiCol_HeaderHovered]         = p.hovered;
    c[ImGuiCol_HeaderActive]          = p.active;
    c[ImGuiCol_Separator]             = p.border;
    c[ImGuiCol_SeparatorHovered]      = AccentCyan;
    c[ImGuiCol_SeparatorActive]       = p.textPrimary;
    c[ImGuiCol_ResizeGrip]            = p.controlBorder;
    c[ImGuiCol_ResizeGripHovered]     = AccentCyan;
    c[ImGuiCol_ResizeGripActive]      = p.textPrimary;
    c[ImGuiCol_Tab]                   = p.bgPanel;
    c[ImGuiCol_TabHovered]            = p.hovered;
    c[ImGuiCol_TabSelected]           = p.selected;
    c[ImGuiCol_TabSelectedOverline]   = AccentCyan;
    c[ImGuiCol_TabDimmed]             = p.bgPanel;
    c[ImGuiCol_TabDimmedSelected]     = p.bgElevated;
    c[ImGuiCol_TabDimmedSelectedOverline] = p.textSecondary;
    c[ImGuiCol_PlotLines]             = AccentCyan;
    c[ImGuiCol_PlotLinesHovered]      = AccentBlue;
    c[ImGuiCol_PlotHistogram]         = AccentCyan;
    c[ImGuiCol_PlotHistogramHovered]  = AccentBlue;
    c[ImGuiCol_TableHeaderBg]         = p.bgPanel;
    c[ImGuiCol_TableBorderStrong]     = p.border;
    c[ImGuiCol_TableBorderLight]      = p.border;
    c[ImGuiCol_TableRowBg]            = {0, 0, 0, 0};
    c[ImGuiCol_TableRowBgAlt]         = darkMode ? ImVec4{1, 1, 1, 0.02f} : ImVec4{0, 0, 0, 0.02f};
    c[ImGuiCol_TextSelectedBg]        = darkMode ? FromHex(0x854A37) : FromHex(0xF4B797);
    c[ImGuiCol_DragDropTarget]        = AccentCyan;
    c[ImGuiCol_NavHighlight]          = focus;
    c[ImGuiCol_NavWindowingHighlight] = focus;
    c[ImGuiCol_NavWindowingDimBg]     = {0, 0, 0, 0.35f};
    c[ImGuiCol_ModalWindowDimBg]      = {0, 0, 0, darkMode ? 0.58f : 0.30f};

    if (!ImPlot::GetCurrentContext()) return;
    ImPlotStyle& ps = ImPlot::GetStyle();
    const ImPlotColormap oldMap = ps.Colormap;
    ps = ImPlotStyle{};
    ps.LineWeight      = highContrast ? 2.5f : 2.0f;
    ps.FillAlpha       = darkMode ? 0.14f : 0.10f;
    ps.PlotPadding     = ImVec2(10, 10);
    ps.LabelPadding    = ImVec2(5, 5);
    ps.FitPadding      = ImVec2(0.05f, 0.08f);
    ps.PlotDefaultSize = ImVec2(-1, 180);
    ps.PlotMinSize     = ImVec2(160, 80);

    ImVec4* pc = ps.Colors;
    pc[ImPlotCol_FrameBg]       = p.bgCard;
    pc[ImPlotCol_PlotBg]        = p.bgCanvas;
    pc[ImPlotCol_PlotBorder]    = p.border;
    pc[ImPlotCol_LegendBg]      = p.bgCard;
    pc[ImPlotCol_LegendBorder]  = p.border;
    pc[ImPlotCol_LegendText]    = p.textPrimary;
    pc[ImPlotCol_TitleText]     = p.textPrimary;
    pc[ImPlotCol_InlayText]     = p.textPrimary;
    pc[ImPlotCol_AxisText]      = p.textSecondary;
    pc[ImPlotCol_AxisGrid]      = {p.border.x, p.border.y, p.border.z, highContrast ? 0.70f : 0.80f};
    pc[ImPlotCol_AxisTick]      = p.controlBorder;
    pc[ImPlotCol_AxisBgHovered] = p.hovered;
    pc[ImPlotCol_AxisBgActive]  = p.active;
    pc[ImPlotCol_Selection]     = AccentCyan;
    pc[ImPlotCol_Crosshairs]    = p.textSecondary;

    // Maps belong to an ImPlot context. Reuse them across switches and only
    // invalidate cached item colors when the underlying series colors change.
    const char* name = darkMode ? (highContrast ? "MonitorDarkHC" : "MonitorDark")
                                : (highContrast ? "MonitorLightHC" : "MonitorLight");
    ps.Colormap = ImPlot::GetColormapIndex(name);
    if (ps.Colormap < 0)
        ps.Colormap = ImPlot::AddColormap(name, p.series.data(), static_cast<int>(p.series.size()));
    if (oldMap != ps.Colormap) ImPlot::BustColorCache();
}

// ---- Custom Lightweight Vector Widgets ------------------------------------

// Detail panels use design units at a 16 px body font. Their widths come from
// GetContentRegionAvail() and are already in screen coordinates.
inline float CardHeight(float logicalPx) {
    return std::round(logicalPx * ImGui::GetTextLineHeight() / 16.0f);
}

inline void BeginCard(const char* id, float width = 0, float height = 0, ImGuiWindowFlags extraFlags = 0) {
    // A final, fill-height panel still needs space to scroll its contents
    // when the preceding panels already extend below the viewport.
    height = height > 0.0f ? CardHeight(height)
                           : std::max(CardHeight(160), ImGui::GetContentRegionAvail().y + height);
    extraFlags &= ~ImGuiWindowFlags_NoScrollbar;
    extraFlags |= ImGuiWindowFlags_HorizontalScrollbar;

    // Set the border only while drawing the child. Input controls inside it
    // still need their stronger outline.
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Current().bgCard);
    ImGui::PushStyleColor(ImGuiCol_Border, Current().border);
    ImGui::BeginChild(id, ImVec2(width, height), ImGuiChildFlags_Border, extraFlags);
    ImGui::PopStyleColor(2);
}

inline void EndCard() {
    ImGui::EndChild();
}

// Preserve baseline alignment, text clipping and font scaling in dense rows.
inline void StatusPill(const char* label, const ImVec4& col) {
    ImGui::TextColored(col, "%s", label);
}

/// @brief Anti-aliased 270-degree circular ring gauge rendered via ImDrawList.
inline void RadialGauge(float pct, float radius, const ImVec4& col,
                        const char* centerText, const char* subLabel = nullptr,
                        ImFont* bigFont = nullptr) {
    radius = CardHeight(radius);
    float clamped = std::clamp(pct, 0.0f, 100.0f);
    ImVec2 size(radius * 2.0f + 8.0f, radius * 2.0f + 8.0f);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 center(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);
    float thickness = std::max(5.0f, radius * 0.17f);
    float r = radius - thickness * 0.5f;

    constexpr float kPi       = 3.14159265358979f;
    const float startAngle    = kPi * 0.75f;  // 135 deg (bottom-left)
    const float sweepMax      = kPi * 1.50f;  // 270 deg clockwise
    const float endAngleBg    = startAngle + sweepMax;
    const float endAngleVal   = startAngle + sweepMax * (clamped / 100.0f);

    // Track arc
    dl->PathClear();
    dl->PathArcTo(center, r, startAngle, endAngleBg, 40);
    dl->PathStroke(ImGui::ColorConvertFloat4ToU32(Current().trackBg), 0, thickness);

    // Value arc
    if (clamped > 0.3f) {
        dl->PathClear();
        dl->PathArcTo(center, r, startAngle, endAngleVal, 40);
        dl->PathStroke(ImGui::ColorConvertFloat4ToU32(col), 0, thickness);
    }

    // Center KPI text
    if (bigFont) ImGui::PushFont(bigFont);
    ImVec2 valSz = ImGui::CalcTextSize(centerText);
    ImVec2 valPos(center.x - valSz.x * 0.5f,
                  center.y - valSz.y * (subLabel ? 0.65f : 0.5f));
    dl->AddText(valPos, ImGui::ColorConvertFloat4ToU32(Current().textPrimary), centerText);
    if (bigFont) ImGui::PopFont();

    if (subLabel && subLabel[0]) {
        ImVec2 subSz = ImGui::CalcTextSize(subLabel);
        ImVec2 subPos(center.x - subSz.x * 0.5f, center.y + valSz.y * 0.25f);
        dl->AddText(subPos, ImGui::ColorConvertFloat4ToU32(Current().textSecondary), subLabel);
    }
}

struct BarSegment {
    float  fraction; // 0..1
    ImVec4 color;
    const char* label;
};

/// @brief Multi-segment rounded stacked bar (e.g. Memory composition).
inline void SegmentedBar(float height, const std::vector<BarSegment>& segs) {
    height = CardHeight(height);
    float availW = ImGui::GetContentRegionAvail().x;
    if (availW < 20.0f) availW = 20.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(availW, height));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    float rounding = std::min(height * 0.35f, ImGui::GetStyle().FrameRounding);
    dl->AddRectFilled(pos, pos + ImVec2(availW, height),
                      ImGui::ColorConvertFloat4ToU32(Current().trackBg), rounding);

    float x = pos.x;
    float rightEdge = pos.x + availW;
    for (size_t i = 0; i < segs.size(); ++i) {
        if (segs[i].fraction <= 0.001f) continue;
        float w = std::min(rightEdge - x, availW * segs[i].fraction);
        if (w <= 0.5f) continue;
        ImDrawFlags flags = 0;
        if (x == pos.x)            flags |= ImDrawFlags_RoundCornersLeft;
        if (x + w >= rightEdge - 1) flags |= ImDrawFlags_RoundCornersRight;
        dl->AddRectFilled(ImVec2(x, pos.y), ImVec2(x + w, pos.y + height),
                          ImGui::ColorConvertFloat4ToU32(segs[i].color),
                          flags ? rounding : 0.0f, flags);
        if (x > pos.x)
            dl->AddLine(ImVec2(x, pos.y), ImVec2(x, pos.y + height), ImGui::GetColorU32(BgCard()),
                        Current().highContrast ? 2.0f : 1.0f);
        x += w;
    }

    // Compact legend underneath
    bool first = true;
    const float radius = CardHeight(4);
    for (size_t i = 0; i < segs.size(); ++i) {
        if (!segs[i].label || segs[i].fraction <= 0.0005f) continue;
        if (!first) ImGui::SameLine(0, CardHeight(14));
        first = false;
        ImVec2 dotPos = ImGui::GetCursorScreenPos() + ImVec2(radius, ImGui::GetTextLineHeight() * 0.5f);
        const ImU32 swatch = ImGui::GetColorU32(segs[i].color);
        dl->AddCircleFilled(dotPos, radius, swatch);
        if (swatch == ImGui::GetColorU32(Current().trackBg))
            dl->AddCircle(dotPos, radius, ImGui::GetColorU32(Current().controlBorder));
        ImGui::Dummy(ImVec2(radius * 2.0f, 1));
        ImGui::SameLine(0, CardHeight(5));
        ImGui::TextColored(Current().textSecondary, "%s (%.1f%%)", segs[i].label, segs[i].fraction * 100.0f);
    }
}

// ---- Formatting Helpers ---------------------------------------------------

inline const char* FormatBytes(uint64_t bytes, char* buf, size_t bufSize) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double val = static_cast<double>(bytes);
    int u = 0;
    while (val >= 1024.0 && u < 4) { val /= 1024.0; ++u; }
    std::snprintf(buf, bufSize, u == 0 ? "%.0f %s" : "%.1f %s", val, units[u]);
    return buf;
}

inline const char* FormatRate(float bytesPerSec, char* buf, size_t bufSize) {
    const char* units[] = {"B/s", "KiB/s", "MiB/s", "GiB/s"};
    if (!std::isfinite(bytesPerSec) || bytesPerSec < 0) {
        std::snprintf(buf,bufSize,"-");
        return buf;
    }
    double val = bytesPerSec;
    int u = 0;
    while (val >= 1024.0 && u < 3) { val /= 1024.0; ++u; }
    std::snprintf(buf, bufSize, "%.1f %s", val, units[u]);
    return buf;
}

inline const char* FormatDuration(int64_t seconds, char* buf, size_t bufSize) {
    if (seconds < 0) {
        std::snprintf(buf, bufSize, "N/A");
        return buf;
    }
    int64_t d = seconds / 86400;
    int64_t h = (seconds % 86400) / 3600;
    int64_t m = (seconds % 3600) / 60;
    int64_t s = seconds % 60;
    if (d > 0)      std::snprintf(buf, bufSize, "%lldd %lldh %lldm", (long long)d, (long long)h, (long long)m);
    else if (h > 0) std::snprintf(buf, bufSize, "%lldh %lldm %llds", (long long)h, (long long)m, (long long)s);
    else            std::snprintf(buf, bufSize, "%lldm %llds", (long long)m, (long long)s);
    return buf;
}

} // namespace Theme
