/**
 * @file sensors_linux.h
 * @brief Distro-agnostic Linux battery, power supply, hwmon (thermals/fans/voltages),
 *        and thermal_zone monitor (non-root).
 */

#pragma once

#ifdef __linux__

#include "sensors_common.h"
#include <mutex>
#include <string>

class LinuxSensors : public Sensors {
public:
    LinuxSensors() = default;
    ~LinuxSensors() override = default;

    void            update()                override;
    PowerSnapshot   powerSnapshot() const   override;
    SensorsSnapshot sensorsSnapshot() const override;

private:
    static std::string readLine(const std::string& path);
    static bool        readInt64(const std::string& path, int64_t& out);
    static std::string classifyHwmonCategory(const std::string& driver, const std::string& label);

    mutable std::mutex mutex_;
    PowerSnapshot      power_;
    SensorsSnapshot    sensors_;
};

#endif // __linux__
