/**
 * @file gpu_factory.cpp
 * @brief Factory returning a Windows, Linux, or macOS GPU monitor.
 */

#include "gpu_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "gpu_windows.h"
#elif RM_PLATFORM_MACOS
#include "gpu_macos.h"
#elif RM_PLATFORM_LINUX
#include "gpu_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<GPU> createGPU() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsGPU>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSGPU>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxGPU>();
#else
    return nullptr;
#endif
}
