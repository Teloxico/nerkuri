/**
 * @file sensors_windows.cpp
 * @brief Zero-WMI, non-admin Windows battery, power plan, and thermal monitoring.
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "sensors_windows.h"

#include <winioctl.h>
#include <pdhmsg.h>
#include <setupapi.h>
#include <batclass.h>
#include <devguid.h>
#include <powrprof.h>

#include <algorithm>
#include <cmath>
#include <cstring>

// Ensure GUID_DEVINTERFACE_BATTERY is defined on all MinGW/MSVC versions
static const GUID kGuidDevInterfaceBattery =
    {0x72631e54, 0x78a4, 0x11d0, {0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a}};

WindowsSensors::WindowsSensors()
    : lastStaticBatteryScan_(std::chrono::steady_clock::now() - std::chrono::seconds(60))
{
    initThermalPdh();
}

WindowsSensors::~WindowsSensors() {
    if (pdhQuery_) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
    }
}

void WindowsSensors::initThermalPdh() {
    if (PdhOpenQueryA(nullptr, 0, &pdhQuery_) != ERROR_SUCCESS) {
        pdhQuery_ = nullptr;
        return;
    }

    DWORD counterLen  = 0;
    DWORD instanceLen = 0;
    PdhEnumObjectItemsA(nullptr, nullptr, "Thermal Zone Information",
                        nullptr, &counterLen,
                        nullptr, &instanceLen,
                        PERF_DETAIL_WIZARD, 0);
    if (instanceLen == 0) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
        return;
    }

    std::vector<char> counterBuf(counterLen);
    std::vector<char> instanceBuf(instanceLen);
    if (PdhEnumObjectItemsA(nullptr, nullptr, "Thermal Zone Information",
                            counterBuf.data(), &counterLen,
                            instanceBuf.data(), &instanceLen,
                            PERF_DETAIL_WIZARD, 0) != ERROR_SUCCESS) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
        return;
    }

    const char* p = instanceBuf.data();
    while (*p) {
        const bool firstZone = p == instanceBuf.data();
        std::string inst(p);
        p += inst.size() + 1;

        std::string path = "\\Thermal Zone Information(" + inst + ")\\Temperature";
        PDH_HCOUNTER hCounter = nullptr;
        if (PdhAddEnglishCounterA(pdhQuery_, path.c_str(), 0, &hCounter) == ERROR_SUCCESS) {
            thermalCounters_.push_back({inst, hCounter, firstZone});
        }
    }

    if (thermalCounters_.empty()) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
    } else {
        PdhCollectQueryData(pdhQuery_);
    }
}

std::string WindowsSensors::queryActivePowerPlan() const {
    using PfnGetActive = DWORD (WINAPI*)(HKEY, GUID**);
    using PfnReadName  = DWORD (WINAPI*)(HKEY, const GUID*, const GUID*, const GUID*, PUCHAR, LPDWORD);

    HMODULE hPowr = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hPowr) return {};

    auto fnGetActive = reinterpret_cast<PfnGetActive>(reinterpret_cast<void*>(GetProcAddress(hPowr, "PowerGetActiveScheme")));
    auto fnReadName  = reinterpret_cast<PfnReadName>(reinterpret_cast<void*>(GetProcAddress(hPowr, "PowerReadFriendlyName")));

    std::string result;
    if (fnGetActive && fnReadName) {
        GUID* activeGuid = nullptr;
        if (fnGetActive(nullptr, &activeGuid) == ERROR_SUCCESS && activeGuid) {
            DWORD bufSize = 0;
            fnReadName(nullptr, activeGuid, nullptr, nullptr, nullptr, &bufSize);
            if (bufSize > 0 && bufSize < 4096) {
                std::vector<BYTE> buf(bufSize, 0);
                if (fnReadName(nullptr, activeGuid, nullptr, nullptr, buf.data(), &bufSize) == ERROR_SUCCESS) {
                    const wchar_t* wname = reinterpret_cast<const wchar_t*>(buf.data());
                    char utf8[256]{};
                    WideCharToMultiByte(CP_UTF8, 0, wname, -1, utf8, sizeof(utf8), nullptr, nullptr);
                    result = utf8;
                }
            }
            LocalFree(activeGuid);
        }
    }
    FreeLibrary(hPowr);
    return result;
}

void WindowsSensors::queryBatteryIoctl(PowerSnapshot& pwr) {
    HDEVINFO hDev = SetupDiGetClassDevsA(
        &kGuidDevInterfaceBattery, nullptr, nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDev == INVALID_HANDLE_VALUE) return;

    auto now = std::chrono::steady_clock::now();
    bool refreshStatic = std::chrono::duration_cast<std::chrono::seconds>(
                             now - lastStaticBatteryScan_).count() >= 10;

    SP_DEVICE_INTERFACE_DATA did{};
    did.cbSize = sizeof(did);

    // Query primary battery (index 0)
    if (SetupDiEnumDeviceInterfaces(hDev, nullptr, &kGuidDevInterfaceBattery, 0, &did)) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailA(hDev, &did, nullptr, 0, &reqSize, nullptr);
        if (reqSize > 0 && reqSize < 65536) {
            std::vector<BYTE> detailBuf(reqSize, 0);
            auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_A>(detailBuf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
            if (SetupDiGetDeviceInterfaceDetailA(hDev, &did, detail, reqSize, nullptr, nullptr)) {
                HANDLE hBat = CreateFileA(
                    detail->DevicePath,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hBat == INVALID_HANDLE_VALUE) {
                    hBat = CreateFileA(
                        detail->DevicePath,
                        GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                }

                if (hBat != INVALID_HANDLE_VALUE) {
                    ULONG tag = 0;
                    ULONG wait = 0;
                    DWORD bytesRet = 0;
                    if (DeviceIoControl(hBat, IOCTL_BATTERY_QUERY_TAG,
                                        &wait, sizeof(wait), &tag, sizeof(tag),
                                        &bytesRet, nullptr) && tag != 0) {
                        pwr.hasBattery = true;

                        if (refreshStatic) {
                            BATTERY_QUERY_INFORMATION bqi{};
                            bqi.BatteryTag       = tag;
                            bqi.InformationLevel = BatteryInformation;

                            BATTERY_INFORMATION bi{};
                            if (DeviceIoControl(hBat, IOCTL_BATTERY_QUERY_INFORMATION,
                                                &bqi, sizeof(bqi), &bi, sizeof(bi),
                                                &bytesRet, nullptr)) {
                                cachedDesignCap_ = bi.DesignedCapacity;
                                cachedFullCap_   = bi.FullChargedCapacity;
                                cachedCycles_    = (bi.CycleCount > 0) ? static_cast<int>(bi.CycleCount) : -1;

                                char chem[5]{};
                                std::memcpy(chem, bi.Chemistry, 4);
                                cachedChemistry_ = chem;
                                while (!cachedChemistry_.empty() && cachedChemistry_.back() == ' ')
                                    cachedChemistry_.pop_back();
                            }

                            // Manufacturer name (UTF-16)
                            bqi.InformationLevel = BatteryManufactureName;
                            wchar_t mfgW[128]{};
                            if (DeviceIoControl(hBat, IOCTL_BATTERY_QUERY_INFORMATION,
                                                &bqi, sizeof(bqi), mfgW, sizeof(mfgW) - sizeof(wchar_t),
                                                &bytesRet, nullptr)) {
                                char mfgU8[256]{};
                                WideCharToMultiByte(CP_UTF8, 0, mfgW, -1, mfgU8, sizeof(mfgU8), nullptr, nullptr);
                                cachedManufacturer_ = mfgU8;
                            }

                            cachedPowerPlan_ = queryActivePowerPlan();
                            lastStaticBatteryScan_ = now;
                        }

                        // Live Battery Status (voltage, rate, remaining capacity)
                        BATTERY_WAIT_STATUS bws{};
                        bws.BatteryTag = tag;
                        BATTERY_STATUS bs{};
                        if (DeviceIoControl(hBat, IOCTL_BATTERY_QUERY_STATUS,
                                            &bws, sizeof(bws), &bs, sizeof(bs),
                                            &bytesRet, nullptr)) {
                            if (bs.Capacity != BATTERY_UNKNOWN_CAPACITY) {
                                pwr.currentCapacityMWh = bs.Capacity;
                            }
                            if (bs.Voltage != BATTERY_UNKNOWN_VOLTAGE && bs.Voltage > 0) {
                                pwr.voltageV = static_cast<float>(bs.Voltage) / 1000.0f;
                            }
                            if (bs.Rate != static_cast<LONG>(BATTERY_UNKNOWN_RATE)) {
                                pwr.powerRateWatts = static_cast<float>(bs.Rate) / 1000.0f;
                            }
                            if (bs.PowerState & BATTERY_POWER_ON_LINE) {
                                pwr.onACPower = true;
                                pwr.acKnown = true;
                            } else if (!pwr.acKnown && (bs.PowerState & BATTERY_DISCHARGING)) {
                                pwr.onACPower = false;
                                pwr.acKnown = true;
                            }
                            if (bs.PowerState & BATTERY_CHARGING) pwr.charging = true;
                        }

                        // Battery Temperature (in tenths of a Kelvin)
                        BATTERY_QUERY_INFORMATION bqiTemp{};
                        bqiTemp.BatteryTag       = tag;
                        bqiTemp.InformationLevel = BatteryTemperature;
                        ULONG tempDeciK = 0;
                        if (DeviceIoControl(hBat, IOCTL_BATTERY_QUERY_INFORMATION,
                                            &bqiTemp, sizeof(bqiTemp), &tempDeciK, sizeof(tempDeciK),
                                            &bytesRet, nullptr) && tempDeciK > 2000 && tempDeciK < 4500) {
                            pwr.temperatureC = (static_cast<float>(tempDeciK) / 10.0f) - 273.15f;
                        }
                    }
                    CloseHandle(hBat);
                }
            }
        }
    }

    SetupDiDestroyDeviceInfoList(hDev);

    pwr.designCapacityMWh     = cachedDesignCap_;
    pwr.fullChargeCapacityMWh = cachedFullCap_;
    pwr.cycleCount            = cachedCycles_;
    pwr.chemistry             = cachedChemistry_;
    pwr.manufacturer          = cachedManufacturer_;

    if (pwr.designCapacityMWh > 0 && pwr.fullChargeCapacityMWh > 0) {
        float health = static_cast<float>(pwr.fullChargeCapacityMWh) * 100.0f
                     / static_cast<float>(pwr.designCapacityMWh);
        pwr.wearPercent = std::clamp(100.0f - health, 0.0f, 100.0f);
    }
}

void WindowsSensors::update() {
    PowerSnapshot pwr;
    SensorsSnapshot sens;

    // 1. AC source and charge can be unavailable independently.
    SYSTEM_POWER_STATUS sps{};
    const bool haveStatus = GetSystemPowerStatus(&sps) != 0;
    pwr.acKnown = haveStatus && sps.ACLineStatus <= 1;
    if (haveStatus) {
        pwr.onACPower    = (sps.ACLineStatus == 1);
        pwr.lowPowerMode = (sps.SystemStatusFlag == 1);
        if (sps.BatteryFlag != 128 && sps.BatteryFlag != 255) {
            pwr.hasBattery = true;
            if (sps.BatteryLifePercent <= 100)
                pwr.chargePercent = static_cast<float>(sps.BatteryLifePercent);
            pwr.charging = (sps.BatteryFlag & 8) != 0;
            if (sps.BatteryLifeTime != 0xFFFFFFFF)
                pwr.timeRemainingSeconds = static_cast<int64_t>(sps.BatteryLifeTime);
        }
    }

    // 2. Detailed battery IOCTL (wear, watts, voltage, cycles, temp)
    queryBatteryIoctl(pwr);

    if (cachedPowerPlan_.empty()) {
        cachedPowerPlan_ = queryActivePowerPlan();
    }
    pwr.powerPlan = cachedPowerPlan_;

    if (!pwr.acKnown && !pwr.charging) {
        pwr.status = "Unknown";
    } else if (!pwr.hasBattery) {
        pwr.status = haveStatus && sps.BatteryFlag == 128 && pwr.onACPower ? "AC Only" : "Unknown";
    } else if (pwr.charging) {
        pwr.status = "Charging";
    } else if (pwr.onACPower && pwr.chargePercent >= 99.0f) {
        pwr.status = "Full";
    } else if (pwr.onACPower) {
        pwr.status = "Plugged In";
    } else {
        pwr.status = "Discharging";
    }

    // 3. PDH Thermal Zones (non-admin, zero WMI overhead)
    float maxTemp = -1.0f;
    if (pdhQuery_ && PdhCollectQueryData(pdhQuery_) == ERROR_SUCCESS) {
        for (const auto& tc : thermalCounters_) {
            PDH_FMT_COUNTERVALUE val{};
            if (PdhGetFormattedCounterValue(tc.counter, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS &&
                (val.CStatus == PDH_CSTATUS_VALID_DATA || val.CStatus == PDH_CSTATUS_NEW_DATA)) {
                double kelvin = val.doubleValue;
                if (kelvin > 200.0 && kelvin < 450.0) {
                    float c = static_cast<float>(kelvin - 273.15);
                    if (tc.firstZone) sens.firstZoneC = c;
                    ThermalSensor ts;
                    ts.name     = tc.name;
                    ts.category = (tc.name.find("CPU") != std::string::npos ||
                                   tc.name.find("TZ0") != std::string::npos)
                                  ? "CPU" : "Board";
                    ts.tempC    = c;
                    if (c > maxTemp) maxTemp = c;
                    sens.thermals.push_back(std::move(ts));
                }
            }
        }
    }

    // Include battery temperature in thermal sensor list if present
    if (pwr.temperatureC > 0.0f) {
        ThermalSensor bt;
        bt.name     = "Battery Pack";
        bt.category = "Battery";
        bt.tempC    = pwr.temperatureC;
        if (bt.tempC > maxTemp) maxTemp = bt.tempC;
        sens.thermals.push_back(std::move(bt));
    }

    if (maxTemp >= 90.0f)      sens.thermalState = "Critical";
    else if (maxTemp >= 78.0f) sens.thermalState = "Serious";
    else if (maxTemp >= 65.0f) sens.thermalState = "Fair";
    else                       sens.thermalState = "Nominal";

    if (sens.thermals.empty()) {
        sens.thermalState = "Unknown";
        sens.note = "Windows returned no usable temperature readings for battery or ACPI zones.";
    } else if (sens.thermals.size() == 1 && sens.thermals.front().category == "Battery") {
        sens.note = "Only the battery reported a temperature.";
    } else {
        sens.note = "ACPI zone names come from firmware. A zone can cover more than one component.";
    }

    std::lock_guard<std::mutex> lock(mutex_);
    power_   = std::move(pwr);
    sensors_ = std::move(sens);
}

PowerSnapshot WindowsSensors::powerSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return power_;
}

SensorsSnapshot WindowsSensors::sensorsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sensors_;
}

#endif // _WIN32
