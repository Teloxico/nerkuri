/**
 * @file platform.h
 * @brief Compile-time OS detection and platform capability descriptors
 *        for Windows, Linux (all distributions), and macOS.
 */

#pragma once

#if defined(_WIN32) || defined(_WIN64)
    #define RM_PLATFORM_WINDOWS 1
    #define RM_PLATFORM_LINUX   0
    #define RM_PLATFORM_MACOS   0
    #define RM_PLATFORM_POSIX   0
#elif defined(__APPLE__)
    #include <TargetConditionals.h>
    #define RM_PLATFORM_WINDOWS 0
    #define RM_PLATFORM_LINUX   0
    #define RM_PLATFORM_MACOS   1
    #define RM_PLATFORM_POSIX   1
#elif defined(__linux__)
    #define RM_PLATFORM_WINDOWS 0
    #define RM_PLATFORM_LINUX   1
    #define RM_PLATFORM_MACOS   0
    #define RM_PLATFORM_POSIX   1
#else
    #error "Unsupported target operating system (expected Windows, Linux, or macOS)"
#endif

namespace rm {

/// @brief Human-readable operating system family name.
inline constexpr const char* platformName() {
#if RM_PLATFORM_WINDOWS
    return "Windows";
#elif RM_PLATFORM_LINUX
    return "Linux";
#elif RM_PLATFORM_MACOS
    return "macOS";
#else
    return "Unknown";
#endif
}

/// @brief Describes native OS telemetry characteristics for transparent UI notes.
struct PlatformCapabilities {
    bool hasLoadAverage   = (RM_PLATFORM_LINUX || RM_PLATFORM_MACOS);
    bool hasPSI           = (RM_PLATFORM_LINUX != 0);
    bool hasKernelPools   = (RM_PLATFORM_WINDOWS != 0);
    bool hasWiredMemory   = (RM_PLATFORM_MACOS != 0);
    bool hasSmbiosUserApi = (RM_PLATFORM_WINDOWS || RM_PLATFORM_LINUX);
    bool hasNativeFans    = (RM_PLATFORM_LINUX || RM_PLATFORM_MACOS);
    bool hasIoReportPower = (RM_PLATFORM_MACOS != 0);
};

inline constexpr PlatformCapabilities platformCapabilities() {
    return PlatformCapabilities{};
}

} // namespace rm
