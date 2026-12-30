/**
 * @file cpu_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS CPU monitor.
 */

#include "cpu_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "cpu_windows.h"
#elif RM_PLATFORM_MACOS
#include "cpu_macos.h"
#elif RM_PLATFORM_LINUX
#include "cpu_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<CPU> createCPU([[maybe_unused]] CpuThermals thermals) {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsCPU>(thermals);
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSCPU>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxCPU>();
#else
    return nullptr;
#endif
}
