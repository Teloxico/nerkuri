/**
 * @file network_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS Network monitor.
 */

#include "network_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "network_windows.h"
#elif RM_PLATFORM_MACOS
#include "network_macos.h"
#elif RM_PLATFORM_LINUX
#include "network_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<Network> createNetwork() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsNetwork>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSNetwork>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxNetwork>();
#else
    return nullptr;
#endif
}
