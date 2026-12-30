/**
 * @file desktop_integration.h
 * @brief Lightweight cross-platform native System Tray & Desktop Alert Notifications.
 */

#pragma once

#include <chrono>
#include <mutex>
#include <string>

struct GLFWwindow;

class DesktopIntegration {
public:
    DesktopIntegration() = default;
    ~DesktopIntegration();

    /// @brief Register system tray icon (Windows) and prepare notification backend.
    bool init(GLFWwindow* window);

#ifdef _WIN32
    // Main thread only. Coordinates are GLFW client pixels from the actual
    // toolbar layout. The tray and the custom window frame fail independently.
    struct Caption {
        int width{}, bottom{}, dragLeft{}, dragRight{}, buttonWidth{}, border{};
        bool blocked{};
    };
    bool customFrame() const { return frameWindow_ != nullptr; }
    void setCompactFrame(bool compact);
    Caption caption;
#endif

    /// @brief Remove tray icon and clean up native handles safely.
    void shutdown();

    /// @brief Update tray hover tooltip (rate-limited, safe from any thread).
    void updateTooltip(const std::string& tooltip);

    /// @brief Show a native OS desktop notification (rate-limited, non-blocking).
    void showNotification(const std::string& title, const std::string& body);

private:
    mutable std::mutex mtx_;
    bool               initialized_ = false;
    void*              nativeHwnd_  = nullptr;
#ifdef _WIN32
    void* frameWindow_ = nullptr;
#endif
    std::chrono::steady_clock::time_point lastNotifTime_;
    bool               hasNotified_ = false;
};
