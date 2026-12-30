/**
 * @file disk_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS Disk monitor.
 */

#include "disk_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "disk_windows.h"
#elif RM_PLATFORM_MACOS
#include "disk_macos.h"
#elif RM_PLATFORM_LINUX
#include "disk_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<Disk> createDisk() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsDisk>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSDisk>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxDisk>();
#else
    return nullptr;
#endif
}
