/**
 * @file sensors_factory.cpp
 * @brief Factory creating the platform-specific Sensors monitor.
 */

#include "sensors_common.h"
#include "../platform.h"

#if RM_PLATFORM_WINDOWS
#include "sensors_windows.h"
#elif RM_PLATFORM_MACOS
#include "sensors_macos.h"
#elif RM_PLATFORM_LINUX
#include "sensors_linux.h"
#else
#error "Unsupported platform"
#endif

std::unique_ptr<Sensors> createSensors() {
#if RM_PLATFORM_WINDOWS
    return std::make_unique<WindowsSensors>();
#elif RM_PLATFORM_MACOS
    return std::make_unique<MacOSSensors>();
#elif RM_PLATFORM_LINUX
    return std::make_unique<LinuxSensors>();
#else
    return nullptr;
#endif
}
