/**
 * @file memory_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS Memory monitor.
 */

#include "memory_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "memory_windows.h"
#elif RM_PLATFORM_MACOS
#include "memory_macos.h"
#elif RM_PLATFORM_LINUX
#include "memory_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<Memory> createMemory() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsMemory>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSMemory>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxMemory>();
#else
    return nullptr;
#endif
}
