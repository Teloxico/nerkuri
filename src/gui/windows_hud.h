#pragma once

#include "imgui.h"
#include <windows.h>
#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <vector>

// The compact Windows HUD only draws ImGui geometry with one alpha atlas.
// Keep a native-resolution, top-down bitmap for exposure and print requests.
// All rendering and HWND callbacks run on the UI thread.
class WindowsHud {
    HWND child_ = nullptr;
    int width_, height_, atlasWidth_ = 0, atlasHeight_ = 0;
    std::vector<ImU32> pixels_;
    std::vector<unsigned char> atlas_;
    bool ready_ = false, failed_ = false;

    bool paint(HDC dc) const {
        BITMAPINFO info{};
        auto& header = info.bmiHeader;
        header.biSize = sizeof(header);
        header.biWidth = width_;
        header.biHeight = -height_;
        header.biPlanes = 1;
        header.biBitCount = 32;
        return SetDIBitsToDevice(dc, 0, 0, width_, height_, 0, 0, 0, height_,
                                 pixels_.data(), &info, DIB_RGB_COLORS) != 0;
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                       UINT_PTR id, DWORD_PTR data) {
        auto& view = *reinterpret_cast<WindowsHud*>(data);
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PRINTCLIENT) {
            if (view.ready_ && wp) view.paint(reinterpret_cast<HDC>(wp));
            return 0;
        }
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            if (view.ready_ && (!dc || (!IsRectEmpty(&ps.rcPaint) && !view.paint(dc))))
                view.failed_ = true;
            EndPaint(hwnd, &ps);
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, windowProc, id);
            view.child_ = nullptr;
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    // Bilinear coverage at texel centres. The atlas contains both glyphs
    // and the white pixel used by ImGui for untextured primitives.
    float coverage(float u, float v) const {
        const float x = std::clamp(u * atlasWidth_ - 0.5f, 0.f, float(atlasWidth_ - 1));
        const float y = std::clamp(v * atlasHeight_ - 0.5f, 0.f, float(atlasHeight_ - 1));
        const int i = int(x), j = int(y);
        const int next = std::min(i + 1, atlasWidth_ - 1);
        auto row = [&](int r) {
            const auto* p = atlas_.data() + size_t(r) * atlasWidth_;
            return p[i] + (p[next] - p[i]) * (x - i);
        };
        const float top = row(j);
        return top + (row(std::min(j + 1, atlasHeight_ - 1)) - top) * (y - j);
    }

    static ImU32 rgb(ImU32 color) {
        return RGB((color >> IM_COL32_B_SHIFT) & 255, (color >> IM_COL32_G_SHIFT) & 255,
                   (color >> IM_COL32_R_SHIFT) & 255);
    }

    static void blend(ImU32& dest, float r, float g, float b, float opacity) {
        auto channel = [&](int shift, float value) {
            const float base = (dest >> shift) & 255;
            return ImU32(std::clamp(base + opacity * (value - base) + 0.5f, 0.f, 255.f)) << shift;
        };
        dest = channel(16, r) | channel(8, g) | channel(0, b);
    }

    // ImGui emits rectangles and text as two triangles sharing a diagonal.
    // Process these in spans, avoiding two full-window edge tests per pixel.
    bool quad(const RECT& clip, const ImDrawVert& a, const ImDrawVert& b,
              const ImDrawVert& c, const ImDrawVert& d) {
        if (a.col != b.col || a.col != c.col || a.col != d.col ||
            a.pos.x >= c.pos.x || a.pos.y >= c.pos.y ||
            a.pos.x != d.pos.x || b.pos.x != c.pos.x || a.pos.y != b.pos.y || c.pos.y != d.pos.y ||
            a.uv.x != d.uv.x || b.uv.x != c.uv.x || a.uv.y != b.uv.y || c.uv.y != d.uv.y)
            return false;
        auto first = [](float p) { return long(std::ceil(p - 0.5f)); };
        const int x0 = std::max(clip.left, first(a.pos.x)), x1 = std::min(clip.right, first(c.pos.x));
        const int y0 = std::max(clip.top, first(a.pos.y)), y1 = std::min(clip.bottom, first(c.pos.y));
        if (x0 >= x1 || y0 >= y1) return true;
        const float du = (c.uv.x - a.uv.x) / (c.pos.x - a.pos.x);
        const float dv = (c.uv.y - a.uv.y) / (c.pos.y - a.pos.y);
        const float alpha = ((a.col >> IM_COL32_A_SHIFT) & 255) / (255.f * 255.f);
        const bool opaque = du == 0 && dv == 0 && (a.col & IM_COL32_A_MASK) == IM_COL32_A_MASK &&
                            coverage(a.uv.x, a.uv.y) == 255;
        const ImU32 color = rgb(a.col);
        for (int y = y0; y < y1; ++y) {
            auto* row = pixels_.data() + width_ * y;
            if (opaque) {
                std::fill(row + x0, row + x1, color);
                continue;
            }
            const float v = a.uv.y + (y + 0.5f - a.pos.y) * dv;
            for (int x = x0; x < x1; ++x) {
                const float mask = coverage(a.uv.x + (x + 0.5f - a.pos.x) * du, v);
                if (mask > 0)
                    blend(row[x], color >> 16, (color >> 8) & 255, color & 255, mask * alpha);
            }
        }
        return true;
    }

    // Pixel centres are (x + 0.5, y + 0.5), y down. Orient clockwise,
    // then use signed edge areas / total area as barycentric weights.
    // The top-left rule includes each shared edge exactly once.
    struct Edge {
        float x, y, dx, dy;
        Edge(ImVec2 a, ImVec2 b) : x(a.x), y(a.y), dx(b.x - a.x), dy(b.y - a.y) {}
        float at(float px, float py) const { return dx * (py - y) - dy * (px - x); }
        bool covers(float value) const {
            return value > 0 || (value == 0 && (dy < 0 || (dy == 0 && dx > 0)));
        }
    };

    void triangle(const RECT& clip, const ImDrawVert& a, ImDrawVert b, ImDrawVert c) {
        float area = Edge(a.pos, b.pos).at(c.pos.x, c.pos.y);
        if (area == 0) return;
        if (area < 0) { std::swap(b, c); area = -area; }
        const Edge ab(a.pos, b.pos), bc(b.pos, c.pos), ca(c.pos, a.pos);
        // Most of each rounded button consists of opaque, untextured
        // triangles. Only the antialiased perimeter needs interpolation.
        const bool solid = a.col == b.col && b.col == c.col &&
                           (a.col & IM_COL32_A_MASK) == IM_COL32_A_MASK &&
                           a.uv.x == b.uv.x && a.uv.x == c.uv.x &&
                           a.uv.y == b.uv.y && a.uv.y == c.uv.y &&
                           coverage(a.uv.x, a.uv.y) == 255;
        const ImU32 fill = rgb(a.col);
        const int x0 = std::max<int>(clip.left, std::floor(std::min({a.pos.x, b.pos.x, c.pos.x})));
        const int y0 = std::max<int>(clip.top, std::floor(std::min({a.pos.y, b.pos.y, c.pos.y})));
        const int x1 = std::min<int>(clip.right, std::ceil(std::max({a.pos.x, b.pos.x, c.pos.x})));
        const int y1 = std::min<int>(clip.bottom, std::ceil(std::max({a.pos.y, b.pos.y, c.pos.y})));
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const float px = x + 0.5f, py = y + 0.5f;
                const float u = bc.at(px, py), v = ca.at(px, py), w = ab.at(px, py);
                if (!bc.covers(u) || !ca.covers(v) || !ab.covers(w)) continue;
                if (solid) {
                    pixels_[y * width_ + x] = fill;
                    continue;
                }
                auto interpolate = [&](float p, float q, float r) {
                    return p + ((q - p) * v + (r - p) * w) / area;
                };
                auto tint = [&](int shift) {
                    return interpolate((a.col >> shift) & 255, (b.col >> shift) & 255, (c.col >> shift) & 255);
                };
                const float mask = coverage(interpolate(a.uv.x, b.uv.x, c.uv.x),
                                            interpolate(a.uv.y, b.uv.y, c.uv.y));
                blend(pixels_[y * width_ + x], tint(IM_COL32_R_SHIFT), tint(IM_COL32_G_SHIFT),
                      tint(IM_COL32_B_SHIFT), mask * tint(IM_COL32_A_SHIFT) / (255.f * 255.f));
            }
        }
    }

public:
    WindowsHud(int w, int h) : width_(w), height_(h), pixels_(size_t(w) * h) {}
    WindowsHud(const WindowsHud&) = delete;
    WindowsHud& operator=(const WindowsHud&) = delete;
    ~WindowsHud() {
        if (child_) DestroyWindow(child_);
        if (!atlas_.empty()) {
            auto& io = ImGui::GetIO();
            if (io.Fonts->TexID == this) io.Fonts->SetTexID(nullptr);
            io.BackendFlags &= ~ImGuiBackendFlags_RendererHasVtxOffset;
        }
    }

    bool prepare(HWND parent) {
        if (failed_) return false;
        if (!child_) {
            // Never draw GDI to the parent's flip-model HWND. A disabled
            // child leaves mouse input, focus and dragging with GLFW.
            child_ = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", nullptr, WS_CHILD | WS_DISABLED,
                                     0, 0, width_, height_, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!child_ || !SetWindowSubclass(child_, windowProc, 1, reinterpret_cast<DWORD_PTR>(this)))
                return false;
        }
        auto& io = ImGui::GetIO();
        if (io.Fonts->TexID != this) {
            unsigned char* alpha = nullptr;
            io.Fonts->GetTexDataAsAlpha8(&alpha, &atlasWidth_, &atlasHeight_);
            if (!alpha || atlasWidth_ <= 0 || atlasHeight_ <= 0) return false;
            atlas_.assign(alpha, alpha + size_t(atlasWidth_) * atlasHeight_);
            io.Fonts->SetTexID(this);
            io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        }
        return true;
    }

    bool present(ImVec4 bg) {
        const auto* data = ImGui::GetDrawData();
        if (!child_ || !data || data->DisplayPos.x || data->DisplayPos.y ||
            data->FramebufferScale.x != 1 || data->FramebufferScale.y != 1) return false;
        std::fill(pixels_.begin(), pixels_.end(), rgb(ImGui::ColorConvertFloat4ToU32(bg)));
        for (const auto* list : data->CmdLists) {
            for (const auto& cmd : list->CmdBuffer) {
                if (cmd.UserCallback || cmd.GetTexID() != this || cmd.ElemCount % 3) return false;
                const auto& r = cmd.ClipRect;
                RECT clip{std::max(0L, long(r.x)), std::max(0L, long(r.y)),
                          std::min(long(width_), long(r.z)), std::min(long(height_), long(r.w))};
                if (IsRectEmpty(&clip)) continue;
                const auto* v = list->VtxBuffer.Data + cmd.VtxOffset;
                const auto* idx = list->IdxBuffer.Data + cmd.IdxOffset;
                for (unsigned i = 0; i < cmd.ElemCount; i += 3) {
                    const auto* t = idx + i;
                    if (i + 6 <= cmd.ElemCount && t[0] == t[3] && t[2] == t[4] &&
                        quad(clip, v[t[0]], v[t[1]], v[t[2]], v[t[5]])) {
                        i += 3;
                    } else {
                        triangle(clip, v[t[0]], v[t[1]], v[t[2]]);
                    }
                }
            }
        }
        if (!ready_) {
            ready_ = true;
            ShowWindow(child_, SW_SHOWNOACTIVATE);
        }
        return InvalidateRect(child_, nullptr, FALSE) && UpdateWindow(child_) && !failed_;
    }
};
