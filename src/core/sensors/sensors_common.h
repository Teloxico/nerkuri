/**
 * @file sensors_common.h
 * @brief Abstract interface and factory for Battery/Power and Hardware Sensors.
 */

#pragma once

#include "../metrics.h"
#include <memory>

class Sensors {
public:
    virtual ~Sensors() = default;

    /// @brief Sample battery, power plan, thermal, fan, and voltage sensors.
    virtual void update() = 0;

    /// @brief Thread-safe copy of latest power & battery metrics.
    virtual PowerSnapshot powerSnapshot() const = 0;

    /// @brief Thread-safe copy of latest thermal, fan, and voltage metrics.
    virtual SensorsSnapshot sensorsSnapshot() const = 0;
};

/// @brief Create a platform-specific Sensors monitor.
std::unique_ptr<Sensors> createSensors();
