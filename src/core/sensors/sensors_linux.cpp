/**
 * @file sensors_linux.cpp
 * @brief Linux battery (/sys/class/power_supply) and hardware sensors
 *        (/sys/class/hwmon + /sys/class/thermal) implementation.
 */

#ifdef __linux__

#include "sensors_linux.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

std::string LinuxSensors::readLine(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return {};
    std::string s;
    std::getline(f, s);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}

bool LinuxSensors::readInt64(const std::string& path, int64_t& out) {
    std::ifstream f(path);
    if (!f.is_open()) return false;
    int64_t v = 0;
    f >> v;
    if (f.fail()) return false;
    out = v;
    return true;
}

std::string LinuxSensors::classifyHwmonCategory(const std::string& driver, const std::string& label) {
    if (driver == "coretemp" || driver == "k10temp" || driver == "zenpower" ||
        driver == "cpu_thermal" || label.find("CPU") != std::string::npos ||
        label.find("Core") != std::string::npos || label.find("Package") != std::string::npos ||
        label.find("Tctl") != std::string::npos || label.find("Tdie") != std::string::npos) {
        return "CPU";
    }
    if (driver == "amdgpu" || driver == "nouveau" || driver == "i915" || driver == "xe" ||
        label.find("GPU") != std::string::npos || label.find("edge") != std::string::npos) {
        return "GPU";
    }
    if (driver == "nvme" || driver == "drivetemp" || label.find("Composite") != std::string::npos) {
        return "Disk";
    }
    if (driver.find("BAT") != std::string::npos || label.find("BAT") != std::string::npos) {
        return "Battery";
    }
    return "Board";
}

void LinuxSensors::update() {
    PowerSnapshot pwr;
    SensorsSnapshot sens;

    // 1. Power supplies & Battery (/sys/class/power_supply)
    bool foundAc = false, acOnline = false;
    try {
        if (fs::exists("/sys/class/power_supply")) {
            for (const auto& entry : fs::directory_iterator("/sys/class/power_supply")) {
                std::string base = entry.path().string();
                std::string type = readLine(base + "/type");

                if (readLine(base + "/scope") == "Device") continue;
                if (type == "Mains" || type == "USB" || type == "USB_PD") {
                    int64_t online = 0;
                    if (readInt64(base + "/online", online)) {
                        foundAc = true;
                        if (online == 1) acOnline = true;
                    }
                } else if (type == "Battery" && !pwr.hasBattery) {
                    int64_t present = 1;
                    readInt64(base + "/present", present);
                    if (present == 0) continue;

                    pwr.hasBattery   = true;
                    pwr.status       = readLine(base + "/status");
                    pwr.chemistry    = readLine(base + "/technology");
                    pwr.manufacturer = readLine(base + "/manufacturer");
                    pwr.charging     = (pwr.status == "Charging");
                    if (pwr.status == "Discharging") pwr.onACPower = false;
                    else if (pwr.status == "Charging" || pwr.status == "Full") pwr.onACPower = true;

                    int64_t cap = -1;
                    if (readInt64(base + "/capacity", cap) && cap >= 0 && cap <= 100) {
                        pwr.chargePercent = static_cast<float>(cap);
                    }

                    int64_t voltUv = 0;
                    if (readInt64(base + "/voltage_now", voltUv) && voltUv > 0) {
                        pwr.voltageV = static_cast<float>(voltUv) / 1e6f;
                    }

                    // Energy-based (µWh) or Charge-based (µAh) batteries
                    int64_t eNow = 0, eFull = 0, eDesign = 0, pNow = 0;
                    if (readInt64(base + "/energy_now", eNow) &&
                        readInt64(base + "/energy_full", eFull)) {
                        readInt64(base + "/energy_full_design", eDesign);
                        pwr.currentCapacityMWh    = static_cast<uint32_t>(eNow    / 1000);
                        pwr.fullChargeCapacityMWh = static_cast<uint32_t>(eFull   / 1000);
                        pwr.designCapacityMWh     = static_cast<uint32_t>(eDesign / 1000);
                        if (readInt64(base + "/power_now", pNow)) {
                            float w = static_cast<float>(pNow) / 1e6f;
                            pwr.powerRateWatts = pwr.charging ? std::abs(w) :
                                (pwr.status == "Discharging" ? -std::abs(w) : 0.0f);
                            if (pNow > 0 && pwr.status == "Discharging" && eNow > 0) {
                                pwr.timeRemainingSeconds = (eNow * 3600LL) / pNow;
                            }
                        }
                    } else {
                        int64_t cNow = 0, cFull = 0, cDesign = 0, iNow = 0;
                        if (readInt64(base + "/charge_now", cNow) &&
                            readInt64(base + "/charge_full", cFull)) {
                            readInt64(base + "/charge_full_design", cDesign);
                            double v = (pwr.voltageV > 0.0f) ? pwr.voltageV : 11.4;
                            pwr.currentCapacityMWh    = static_cast<uint32_t>((cNow    * v) / 1000.0);
                            pwr.fullChargeCapacityMWh = static_cast<uint32_t>((cFull   * v) / 1000.0);
                            pwr.designCapacityMWh     = static_cast<uint32_t>((cDesign * v) / 1000.0);
                            if (readInt64(base + "/current_now", iNow)) {
                                float w = static_cast<float>((static_cast<double>(std::abs(iNow)) * v) / 1e6);
                                pwr.powerRateWatts = pwr.charging ? std::abs(w) :
                                (pwr.status == "Discharging" ? -std::abs(w) : 0.0f);
                                if (std::abs(iNow) > 0 && pwr.status == "Discharging" && cNow > 0) {
                                    pwr.timeRemainingSeconds = (cNow * 3600LL) / std::abs(iNow);
                                }
                            }
                        }
                    }

                    if (pwr.designCapacityMWh > 0 && pwr.fullChargeCapacityMWh > 0) {
                        float health = static_cast<float>(pwr.fullChargeCapacityMWh) * 100.0f
                                     / static_cast<float>(pwr.designCapacityMWh);
                        pwr.wearPercent = std::clamp(100.0f - health, 0.0f, 100.0f);
                    }

                    int64_t cycles = -1;
                    if (readInt64(base + "/cycle_count", cycles) && cycles >= 0) {
                        pwr.cycleCount = static_cast<int>(cycles);
                    }

                    int64_t tempDeciC = 0;
                    if (readInt64(base + "/temp", tempDeciC) && tempDeciC > 0 && tempDeciC < 1200) {
                        pwr.temperatureC = static_cast<float>(tempDeciC) / 10.0f;
                    }
                }
            }
        }
    } catch (...) {}

    if (!pwr.hasBattery) {
        pwr.onACPower = true;
        pwr.status    = "AC Only";
    } else if (foundAc) {
        pwr.onACPower = acOnline;
    } else if (pwr.status == "Discharging") {
        pwr.onACPower = false;
    }

    // Active CPU scaling governor as power plan
    std::string gov = readLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    std::string prof = readLine("/sys/firmware/acpi/platform_profile");
    if (!prof.empty() && !gov.empty()) pwr.powerPlan = prof + " (" + gov + ")";
    else if (!prof.empty())            pwr.powerPlan = prof;
    else                               pwr.powerPlan = gov;

    // 2. All hwmon thermals, fans, and voltages (/sys/class/hwmon)
    float maxTemp = -1.0f;
    try {
        if (fs::exists("/sys/class/hwmon")) {
            for (const auto& hw : fs::directory_iterator("/sys/class/hwmon")) {
                std::string dir    = hw.path().string();
                std::string driver = readLine(dir + "/name");
                if (driver.empty()) driver = hw.path().filename().string();

                for (const auto& f : fs::directory_iterator(hw.path())) {
                    std::string fn = f.path().filename().string();

                    // Temperatures: tempN_input
                    if (fn.rfind("temp", 0) == 0 && fn.size() > 10 &&
                        fn.compare(fn.size() - 6, 6, "_input") == 0) {
                        std::string prefix = fn.substr(0, fn.size() - 6);
                        int64_t mC = 0;
                        if (readInt64(f.path().string(), mC) && mC > -40000 && mC < 150000) {
                            ThermalSensor ts;
                            std::string lbl = readLine(dir + "/" + prefix + "_label");
                            ts.name     = lbl.empty() ? (driver + " " + prefix) : (driver + ": " + lbl);
                            ts.category = classifyHwmonCategory(driver, lbl);
                            ts.tempC    = static_cast<float>(mC) / 1000.0f;
                            int64_t crit = 0;
                            if (readInt64(dir + "/" + prefix + "_crit", crit) && crit > 0)
                                ts.criticalC = static_cast<float>(crit) / 1000.0f;
                            if (ts.tempC > maxTemp) maxTemp = ts.tempC;
                            sens.thermals.push_back(std::move(ts));
                        }
                    }
                    // Fans: fanN_input
                    else if (fn.rfind("fan", 0) == 0 && fn.size() > 9 &&
                             fn.compare(fn.size() - 6, 6, "_input") == 0) {
                        std::string prefix = fn.substr(0, fn.size() - 6);
                        int64_t rpm = 0;
                        if (readInt64(f.path().string(), rpm) && rpm >= 0) {
                            FanSensor fsens;
                            std::string lbl = readLine(dir + "/" + prefix + "_label");
                            fsens.name = lbl.empty() ? (driver + " " + prefix) : (driver + ": " + lbl);
                            fsens.rpm  = static_cast<int>(rpm);
                            std::string numStr = prefix.substr(3);
                            int64_t pwm = -1;
                            if (readInt64(dir + "/pwm" + numStr, pwm) && pwm >= 0 && pwm <= 255) {
                                fsens.percent = static_cast<float>(pwm) * 100.0f / 255.0f;
                            }
                            sens.fans.push_back(std::move(fsens));
                        }
                    }
                    // Voltages: inN_input
                    else if (fn.rfind("in", 0) == 0 && fn.size() > 8 &&
                             fn.compare(fn.size() - 6, 6, "_input") == 0) {
                        std::string prefix = fn.substr(0, fn.size() - 6);
                        int64_t mv = 0;
                        if (readInt64(f.path().string(), mv) && mv >= 0) {
                            VoltageSensor vs;
                            std::string lbl = readLine(dir + "/" + prefix + "_label");
                            vs.name  = lbl.empty() ? (driver + " " + prefix) : (driver + ": " + lbl);
                            vs.volts = static_cast<float>(mv) / 1000.0f;
                            sens.voltages.push_back(std::move(vs));
                        }
                    }
                }
            }
        }
    } catch (...) {}

    // Fallback to /sys/class/thermal/thermal_zone* if hwmon had no thermals
    if (sens.thermals.empty()) {
        try {
            if (fs::exists("/sys/class/thermal")) {
                for (const auto& tz : fs::directory_iterator("/sys/class/thermal")) {
                    std::string fn = tz.path().filename().string();
                    if (fn.rfind("thermal_zone", 0) != 0) continue;
                    int64_t mC = 0;
                    if (readInt64(tz.path().string() + "/temp", mC) && mC > 0 && mC < 150000) {
                        ThermalSensor ts;
                        std::string t = readLine(tz.path().string() + "/type");
                        ts.name     = t.empty() ? fn : t;
                        ts.category = classifyHwmonCategory(ts.name, ts.name);
                        ts.tempC    = static_cast<float>(mC) / 1000.0f;
                        if (ts.tempC > maxTemp) maxTemp = ts.tempC;
                        sens.thermals.push_back(std::move(ts));
                    }
                }
            }
        } catch (...) {}
    }

    if (maxTemp >= 90.0f)      sens.thermalState = "Critical";
    else if (maxTemp >= 78.0f) sens.thermalState = "Serious";
    else if (maxTemp >= 65.0f) sens.thermalState = "Fair";
    else                       sens.thermalState = "Nominal";

    sens.note = "Read directly from Linux sysfs (/sys/class/hwmon & /sys/class/power_supply).";

    std::lock_guard<std::mutex> lock(mutex_);
    power_   = std::move(pwr);
    sensors_ = std::move(sens);
}

PowerSnapshot LinuxSensors::powerSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return power_;
}

SensorsSnapshot LinuxSensors::sensorsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sensors_;
}

#endif // __linux__
