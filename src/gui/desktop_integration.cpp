/**
 * @file desktop_integration.cpp
 * @brief Lightweight native OS System Tray & Desktop Notifications (Windows/Linux/macOS).
 */

#include "desktop_integration.h"

#include <GLFW/glfw3.h>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <windowsx.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
constexpr UINT kTrayIconId = 1001;
constexpr UINT_PTR kFrameId = 1;

// Keep GLFW undecorated so its client sizes, min/max tracking and work-area
// calculations agree with the borderless client returned by WM_NCCALCSIZE.
bool frameStyle(HWND hwnd, bool compact) {
    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    constexpr LONG_PTR desktop = WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX;
    const auto next = compact ? (style & ~desktop) | WS_POPUP : (style & ~LONG_PTR(WS_POPUP)) | desktop;
    if (!SetWindowLongPtrW(hwnd, GWL_STYLE, next)) return false;
    return SetWindowPos(hwnd, nullptr, 0,0,0,0, SWP_FRAMECHANGED | SWP_NOMOVE |
                        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

POINT clientPoint(HWND hwnd, LPARAM location) {
    POINT p{GET_X_LPARAM(location), GET_Y_LPARAM(location)};
    ScreenToClient(hwnd, &p);
    return p;
}

LRESULT frameHit(HWND hwnd, POINT p, const DesktopIntegration::Caption& bar) {
    RECT client{};
    GetClientRect(hwnd, &client);
    if (!IsZoomed(hwnd)) {
        const int edge = bar.border;
        const bool left = p.x < edge, right = p.x >= client.right-edge;
        if (p.y < edge) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
        if (p.y >= client.bottom-edge) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
        if (left || right) return left ? HTLEFT : HTRIGHT;
    }
    // Never let stale hit boxes from a resize or a menu intercept a click.
    if (bar.blocked || client.right != bar.width || p.y >= bar.bottom) return HTCLIENT;
    if (p.x >= bar.dragLeft && p.x < bar.dragRight) return HTCAPTION;
    if (p.x >= bar.width - 2*bar.buttonWidth && p.x < bar.width - bar.buttonWidth)
        return HTMAXBUTTON; // Windows 11 Snap Layouts
    return HTCLIENT;
}

LRESULT CALLBACK frameProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, frameProc, id);
    if (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) {
        if (msg == WM_NCCALCSIZE) {
            // Windows can maximize the thick frame beyond the work area.
            // Exclude that overhang so no drawn controls land off-screen.
            if (IsZoomed(hwnd) && !IsIconic(hwnd)) {
                RECT& proposed = wp ? reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0]
                                    : *reinterpret_cast<RECT*>(lp);
                MONITORINFO info{};
                info.cbSize = sizeof(info);
                RECT visible{};
                if (GetMonitorInfoW(MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST), &info) &&
                    IntersectRect(&visible, &proposed, &info.rcWork))
                    proposed = visible;
            }
            return 0;
        }
        if (msg == WM_SYSKEYDOWN && wp == VK_SPACE && (lp & (1L<<29)))
            return DefWindowProcW(hwnd, WM_SYSCOMMAND, SC_KEYMENU, VK_SPACE);
        const auto& bar = *reinterpret_cast<const DesktopIntegration::Caption*>(data);
        if (msg == WM_NCHITTEST) return frameHit(hwnd, clientPoint(hwnd,lp), bar);
        if ((msg == WM_NCLBUTTONDOWN || msg == WM_NCLBUTTONDBLCLK) && wp == HTMAXBUTTON) {
            // Use the actual ImGui button for activation. GLFW captures the
            // pointer on press so releasing outside cancels normally.
            const POINT pt = clientPoint(hwnd,lp);
            const LPARAM at = MAKELPARAM(pt.x,pt.y);
            DefSubclassProc(hwnd, WM_MOUSEMOVE, 0, at);
            return DefSubclassProc(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
        }
    }
    return DefSubclassProc(hwnd,msg,wp,lp);
}
#endif

#if defined(__APPLE__)
std::string sanitizeAppleScript(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back(' ');
        else if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
    }
    return out;
}
#endif

} // namespace

DesktopIntegration::~DesktopIntegration() {
    shutdown();
}

bool DesktopIntegration::init(GLFWwindow* window) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (initialized_) return true;

#ifdef _WIN32
    if (!window) return false;
    HWND hwnd = glfwGetWin32Window(window);
    if (!hwnd) return false;
    if (SetWindowSubclass(hwnd, frameProc, kFrameId, reinterpret_cast<DWORD_PTR>(&caption))) {
        if (frameStyle(hwnd, false)) frameWindow_ = hwnd;
        else RemoveWindowSubclass(hwnd, frameProc, kFrameId);
    }
    if (!frameWindow_) glfwSetWindowAttrib(window, GLFW_DECORATED, GLFW_TRUE);

    NOTIFYICONDATAA nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = hwnd;
    nid.uID    = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_TIP;
    const auto loadIcon = [](int width, int height) {
        return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), L"GLFW_ICON",
            IMAGE_ICON, GetSystemMetrics(width), GetSystemMetrics(height), LR_SHARED));
    };
    nid.hIcon = loadIcon(SM_CXSMICON, SM_CYSMICON);
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(nid.hIcon));
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(loadIcon(SM_CXICON, SM_CYICON)));
    std::snprintf(nid.szTip, sizeof(nid.szTip), "Nerkuri");

    if (Shell_NotifyIconA(NIM_ADD, &nid)) {
        nativeHwnd_  = static_cast<void*>(hwnd);
        initialized_ = true;
        return true;
    }
    return false;
#else
    (void)window;
    initialized_ = true;
    return true;
#endif
}

#ifdef _WIN32
void DesktopIntegration::setCompactFrame(bool compact) {
    caption = {};
    if (frameWindow_) frameStyle(static_cast<HWND>(frameWindow_),compact);
}
#endif

void DesktopIntegration::shutdown() {
    std::lock_guard<std::mutex> lock(mtx_);
#ifdef _WIN32
    if (frameWindow_) {
        RemoveWindowSubclass(static_cast<HWND>(frameWindow_), frameProc, kFrameId);
        frameWindow_ = nullptr;
    }
    if (nativeHwnd_) {
        NOTIFYICONDATAA nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = static_cast<HWND>(nativeHwnd_);
        nid.uID    = kTrayIconId;
        Shell_NotifyIconA(NIM_DELETE, &nid);
        nativeHwnd_ = nullptr;
    }
#endif
    initialized_ = false;
}

void DesktopIntegration::updateTooltip(const std::string& tooltip) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!initialized_) return;

#ifdef _WIN32
    if (!nativeHwnd_) return;
    NOTIFYICONDATAA nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = static_cast<HWND>(nativeHwnd_);
    nid.uID    = kTrayIconId;
    nid.uFlags = NIF_TIP;
    std::snprintf(nid.szTip, sizeof(nid.szTip), "%.126s", tooltip.c_str());
    Shell_NotifyIconA(NIM_MODIFY, &nid);
#else
    (void)tooltip;
#endif
}

void DesktopIntegration::showNotification(const std::string& title, const std::string& body) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!initialized_) return;

    // Rate-limit desktop popups to at most once every 8 seconds to avoid notification storms
    auto now = std::chrono::steady_clock::now();
    if (hasNotified_ &&
        std::chrono::duration_cast<std::chrono::seconds>(now - lastNotifTime_).count() < 8) {
        return;
    }
    lastNotifTime_ = now;
    hasNotified_   = true;

#ifdef _WIN32
    if (!nativeHwnd_) return;
    NOTIFYICONDATAA nid{};
    nid.cbSize      = sizeof(nid);
    nid.hWnd        = static_cast<HWND>(nativeHwnd_);
    nid.uID         = kTrayIconId;
    nid.uFlags      = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    std::snprintf(nid.szInfoTitle, sizeof(nid.szInfoTitle), "%.62s",  title.c_str());
    std::snprintf(nid.szInfo,      sizeof(nid.szInfo),      "%.250s", body.c_str());
    Shell_NotifyIconA(NIM_MODIFY, &nid);
#elif defined(__linux__)
    // Safe double-fork execvp (zero shell injection, zero zombie processes)
    pid_t pid = fork();
    if (pid == 0) {
        pid_t grand = fork();
        if (grand == 0) {
            execlp("notify-send", "notify-send", "-a", "Nerkuri",
                   title.c_str(), body.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        _exit(0);
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
#elif defined(__APPLE__)
    std::string script = "display notification \"" + sanitizeAppleScript(body) +
                         "\" with title \"" + sanitizeAppleScript(title) + "\"";
    pid_t pid = fork();
    if (pid == 0) {
        pid_t grand = fork();
        if (grand == 0) {
            execl("/usr/bin/osascript", "osascript", "-e", script.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        _exit(0);
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
#else
    (void)title; (void)body;
#endif
}
