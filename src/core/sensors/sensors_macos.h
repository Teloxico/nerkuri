/**
 * @file sensors_macos.h
 * @brief Rootless macOS battery (AppleSmartBattery/IOPowerSources), Apple Silicon
 *        thermals (IOHIDEventSystemClient), and SMC fan/thermal monitor.
 */

#pragma once

#ifdef __APPLE__

#include "sensors_common.h"
#include <mutex>

class MacOSSensors : public Sensors {
public:
    MacOSSensors() = default;
    ~MacOSSensors() override = default;

    void            update()                override;
    PowerSnapshot   powerSnapshot() const   override;
    SensorsSnapshot sensorsSnapshot() const override;

private:
    void queryBattery(PowerSnapshot& pwr) const;
    void queryAppleSiliconHidThermals(SensorsSnapshot& sens) const;
    void querySmcFans(SensorsSnapshot& sens) const;

    mutable std::mutex mutex_;
    PowerSnapshot      power_;
    SensorsSnapshot    sensors_;
};

#endif // __APPLE__
