/**
 * @file process_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS ProcessManager.
 */

#include "process_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "process_windows.h"
#elif RM_PLATFORM_MACOS
#include "process_macos.h"
#elif RM_PLATFORM_LINUX
#include "process_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<ProcessManager> createProcessManager() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsProcessManager>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSProcessManager>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxProcessManager>();
#else
    return nullptr;
#endif
}
