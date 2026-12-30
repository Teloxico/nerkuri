/**
 * @file sensors_windows.h
 * @brief Windows battery, power plan, and thermal zone monitor (non-admin).
 *
 * Uses Win32 GetSystemPowerStatus, SetupAPI + IOCTL_BATTERY_QUERY_INFORMATION
 * (for design/full capacity, wear, voltage, live watts, cycles, chemistry,
 * battery temp), PowerReadFriendlyName (active power plan), and PDH
 * Thermal Zone Information counters (no WinRing0 / insecure kernel drivers).
 */

#pragma once

#ifdef _WIN32

#include "sensors_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <pdh.h>

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

class WindowsSensors : public Sensors {
public:
    WindowsSensors();
    ~WindowsSensors() override;

    void            update()                override;
    PowerSnapshot   powerSnapshot() const   override;
    SensorsSnapshot sensorsSnapshot() const override;

private:
    struct ThermalCounter {
        std::string  name;
        PDH_HCOUNTER counter = nullptr;
        bool firstZone = false;
    };

    void initThermalPdh();
    void queryBatteryIoctl(PowerSnapshot& pwr);
    std::string queryActivePowerPlan() const;

    PDH_HQUERY                  pdhQuery_ = nullptr;
    std::vector<ThermalCounter> thermalCounters_;

    // Slow-changing battery metadata cached every 10 seconds
    std::chrono::steady_clock::time_point lastStaticBatteryScan_;
    uint32_t    cachedDesignCap_ = 0;
    uint32_t    cachedFullCap_   = 0;
    int         cachedCycles_    = -1;
    std::string cachedChemistry_;
    std::string cachedManufacturer_;
    std::string cachedPowerPlan_;

    mutable std::mutex mutex_;
    PowerSnapshot      power_;
    SensorsSnapshot    sensors_;
};

#endif // _WIN32
