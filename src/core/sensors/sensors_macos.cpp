/**
 * @file sensors_macos.cpp
 * @brief Rootless macOS battery, Apple Silicon HID thermal sensors, and SMC fan readings.
 */

#ifdef __APPLE__

#include "sensors_macos.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <string>

namespace {

bool readCfInt64(CFDictionaryRef dict, const char* key, int64_t& out) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (!k) return false;
    CFTypeRef v = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        return CFNumberGetValue(reinterpret_cast<CFNumberRef>(v), kCFNumberSInt64Type, &out);
    return false;
}

bool readCfBool(CFDictionaryRef dict, const char* key, bool& out) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (!k) return false;
    CFTypeRef v = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) {
        out = CFBooleanGetValue(reinterpret_cast<CFBooleanRef>(v));
        return true;
    }
    return false;
}

std::string readCfStr(CFDictionaryRef dict, const char* key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (!k) return {};
    CFTypeRef v = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
        char buf[256]{};
        if (CFStringGetCString(reinterpret_cast<CFStringRef>(v), buf, sizeof(buf), kCFStringEncodingUTF8))
            return buf;
    }
    return {};
}

// Minimal AppleSMC struct layout for reading fan RPMs rootless
struct SmcKeyData {
    uint32_t key;
    struct { uint8_t major, minor, build, reserved; uint16_t release; } vers;
    struct { uint16_t version, length; uint32_t cpuPLimit, gpuPLimit, memPLimit; } pLimitData;
    struct { uint32_t dataSize, dataType; uint8_t dataAttributes; } keyInfo;
    uint8_t  result;
    uint8_t  status;
    uint8_t  data8;
    uint32_t data32;
    uint8_t  bytes[32];
};

uint32_t makeSmcKey(const char k[4]) {
    return (static_cast<uint32_t>(k[0]) << 24) |
           (static_cast<uint32_t>(k[1]) << 16) |
           (static_cast<uint32_t>(k[2]) << 8)  |
           (static_cast<uint32_t>(k[3]));
}

bool readSmcKey(io_connect_t conn, const char keyStr[4], SmcKeyData& out) {
    SmcKeyData in{};
    in.key   = makeSmcKey(keyStr);
    in.data8 = 9; // kSMCGetKeyInfo
    size_t outSz = sizeof(out);
    if (IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &outSz) != KERN_SUCCESS)
        return false;

    in.keyInfo.dataSize = out.keyInfo.dataSize;
    in.data8 = 5; // kSMCReadKey
    outSz = sizeof(out);
    return IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &outSz) == KERN_SUCCESS;
}

float decodeSmcFloat(const SmcKeyData& d) {
    // 'flt ' (IEEE-754 float on Apple Silicon) or 'fpe2' (14.2 fixed point on Intel Macs)
    uint32_t t = d.keyInfo.dataType;
    if (t == makeSmcKey("flt ") && d.keyInfo.dataSize == 4) {
        float f = 0.0f;
        std::memcpy(&f, d.bytes, sizeof(float));
        return f;
    }
    if (t == makeSmcKey("fpe2") && d.keyInfo.dataSize == 2) {
        uint16_t raw = static_cast<uint16_t>((d.bytes[0] << 8) | d.bytes[1]);
        return static_cast<float>(raw) / 4.0f;
    }
    return -1.0f;
}

} // namespace

void MacOSSensors::queryBattery(PowerSnapshot& pwr) const {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (svc != 0) {
        CFMutableDictionaryRef props = nullptr;
        if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            bool installed = false;
            readCfBool(props, "BatteryInstalled", installed);
            if (installed) {
                pwr.hasBattery = true;
                readCfBool(props, "ExternalConnected", pwr.onACPower);
                readCfBool(props, "IsCharging",        pwr.charging);

                int64_t curCap = 0, maxCap = 0, designCap = 0, voltMv = 0, ampMa = 0, cycles = -1, temp = 0, pct = -1;
                readCfInt64(props, "CurrentCapacity",         pct);
                readCfInt64(props, "AppleRawCurrentCapacity", curCap);
                readCfInt64(props, "AppleRawMaxCapacity",     maxCap);
                readCfInt64(props, "DesignCapacity",          designCap);
                readCfInt64(props, "Voltage",                 voltMv);
                if (!readCfInt64(props, "InstantAmperage", ampMa))
                    readCfInt64(props, "Amperage", ampMa);
                readCfInt64(props, "CycleCount",  cycles);
                readCfInt64(props, "Temperature", temp);

                if (pct >= 0 && pct <= 100) pwr.chargePercent = static_cast<float>(pct);
                if (voltMv > 0) pwr.voltageV = static_cast<float>(voltMv) / 1000.0f;

                double nomV = (pwr.voltageV > 0.0f) ? pwr.voltageV : 11.4;
                if (designCap > 0) pwr.designCapacityMWh     = static_cast<uint32_t>(designCap * nomV);
                if (maxCap > 0)    pwr.fullChargeCapacityMWh = static_cast<uint32_t>(maxCap    * nomV);
                if (curCap > 0)    pwr.currentCapacityMWh    = static_cast<uint32_t>(curCap    * nomV);

                if (designCap > 0 && maxCap > 0) {
                    float health = static_cast<float>(maxCap) * 100.0f / static_cast<float>(designCap);
                    pwr.wearPercent = std::clamp(100.0f - health, 0.0f, 100.0f);
                }
                if (voltMv > 0 && ampMa != 0) {
                    pwr.powerRateWatts = static_cast<float>((static_cast<double>(voltMv) * static_cast<double>(ampMa)) / 1e6);
                }
                if (cycles >= 0) pwr.cycleCount = static_cast<int>(cycles);
                if (temp > 0 && temp < 15000) pwr.temperatureC = static_cast<float>(temp) / 100.0f;

                pwr.manufacturer = readCfStr(props, "Manufacturer");
                pwr.chemistry    = "Li-ion";

                int64_t timeRemMin = -1;
                if (readCfInt64(props, "TimeRemaining", timeRemMin) && timeRemMin > 0 && timeRemMin < 65535)
                    pwr.timeRemainingSeconds = timeRemMin * 60;
            }
            CFRelease(props);
        }
        IOObjectRelease(svc);
    }

    if (!pwr.hasBattery) {
        pwr.onACPower = true;
        pwr.status    = "AC Only";
    } else if (pwr.charging) {
        pwr.status = "Charging";
    } else if (pwr.onACPower && pwr.chargePercent >= 99.0f) {
        pwr.status = "Full";
    } else if (pwr.onACPower) {
        pwr.status = "Plugged In";
    } else {
        pwr.status = "Discharging";
    }
}

void MacOSSensors::queryAppleSiliconHidThermals(SensorsSnapshot& sens) const {
    // Dynamically resolve private IOHIDEventSystemClient symbols (rootless on Apple Silicon!)
    using PfnCreate       = void* (*)(CFAllocatorRef);
    using PfnSetMatching  = void  (*)(void*, CFDictionaryRef);
    using PfnCopyServices = CFArrayRef (*)(void*);
    using PfnCopyProp     = CFTypeRef  (*)(void*, CFStringRef);
    using PfnCopyEvent    = void*      (*)(void*, int64_t, int32_t, int64_t);
    using PfnGetFloat     = double     (*)(void*, int32_t);

    static void* hIoKit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!hIoKit) return;

    static auto fnCreate      = reinterpret_cast<PfnCreate>(dlsym(hIoKit, "IOHIDEventSystemClientCreate"));
    static auto fnSetMatch    = reinterpret_cast<PfnSetMatching>(dlsym(hIoKit, "IOHIDEventSystemClientSetMatching"));
    static auto fnCopySvcs    = reinterpret_cast<PfnCopyServices>(dlsym(hIoKit, "IOHIDEventSystemClientCopyServices"));
    static auto fnCopyProp    = reinterpret_cast<PfnCopyProp>(dlsym(hIoKit, "IOHIDServiceClientCopyProperty"));
    static auto fnCopyEvent   = reinterpret_cast<PfnCopyEvent>(dlsym(hIoKit, "IOHIDServiceClientCopyEvent"));
    static auto fnGetFloat    = reinterpret_cast<PfnGetFloat>(dlsym(hIoKit, "IOHIDEventGetFloatValue"));

    if (!fnCreate || !fnSetMatch || !fnCopySvcs || !fnCopyProp || !fnCopyEvent || !fnGetFloat) return;

    void* client = fnCreate(kCFAllocatorDefault);
    if (!client) return;

    int pageVal = 0xff00;
    int usageVal = 5;
    CFNumberRef cfPage  = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pageVal);
    CFNumberRef cfUsage = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &usageVal);
    const void* keys[]  = {CFSTR("PrimaryUsagePage"), CFSTR("PrimaryUsage")};
    const void* vals[]  = {cfPage, cfUsage};
    CFDictionaryRef match = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    fnSetMatch(client, match);

    CFArrayRef services = fnCopySvcs(client);
    if (services) {
        CFIndex n = CFArrayGetCount(services);
        for (CFIndex i = 0; i < n && sens.thermals.size() < 40; ++i) {
            void* svc = const_cast<void*>(CFArrayGetValueAtIndex(services, i));
            void* ev  = fnCopyEvent(svc, 15 /* kIOHIDEventTypeTemperature */, 0, 0);
            if (!ev) continue;

            double tempC = fnGetFloat(ev, (15 << 16) /* kIOHIDEventFieldTemperatureLevel */);
            CFRelease(ev);
            if (tempC <= 1.0 || tempC >= 130.0) continue;

            std::string name = "SoC Sensor";
            CFTypeRef prod = fnCopyProp(svc, CFSTR("Product"));
            if (prod) {
                if (CFGetTypeID(prod) == CFStringGetTypeID()) {
                    char buf[128]{};
                    if (CFStringGetCString(reinterpret_cast<CFStringRef>(prod), buf, sizeof(buf), kCFStringEncodingUTF8))
                        name = buf;
                }
                CFRelease(prod);
            }

            ThermalSensor ts;
            ts.name  = name;
            ts.tempC = static_cast<float>(tempC);
            if (name.find("GPU") != std::string::npos || name.find("gACC") != std::string::npos)
                ts.category = "GPU";
            else if (name.find("NAND") != std::string::npos)
                ts.category = "Disk";
            else if (name.find("gas gauge") != std::string::npos || name.find("Battery") != std::string::npos)
                ts.category = "Battery";
            else
                ts.category = "CPU";
            sens.thermals.push_back(std::move(ts));
        }
        CFRelease(services);
    }

    CFRelease(match);
    CFRelease(cfPage);
    CFRelease(cfUsage);
    CFRelease(client);
}

void MacOSSensors::querySmcFans(SensorsSnapshot& sens) const {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    if (svc == 0) return;

    io_connect_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self(), 0, &conn) == KERN_SUCCESS) {
        SmcKeyData numFans{};
        if (readSmcKey(conn, "FNum", numFans)) {
            int count = static_cast<int>(numFans.bytes[0]);
            for (int i = 0; i < count && i < 8; ++i) {
                char key[5]{'F', static_cast<char>('0' + i), 'A', 'c', '\0'};
                SmcKeyData rpmData{};
                if (readSmcKey(conn, key, rpmData)) {
                    float rpm = decodeSmcFloat(rpmData);
                    if (rpm >= 0.0f) {
                        FanSensor fs;
                        fs.name = "Fan " + std::to_string(i);
                        fs.rpm  = static_cast<int>(rpm);
                        sens.fans.push_back(std::move(fs));
                    }
                }
            }
        }
        IOServiceClose(conn);
    }
    IOObjectRelease(svc);
}

void MacOSSensors::update() {
    PowerSnapshot pwr;
    SensorsSnapshot sens;

    queryBattery(pwr);
    queryAppleSiliconHidThermals(sens);
    querySmcFans(sens);

    float maxTemp = -1.0f;
    for (const auto& t : sens.thermals) {
        if (t.tempC > maxTemp) maxTemp = t.tempC;
    }
    if (maxTemp >= 95.0f)      sens.thermalState = "Critical";
    else if (maxTemp >= 82.0f) sens.thermalState = "Serious";
    else if (maxTemp >= 68.0f) sens.thermalState = "Fair";
    else                       sens.thermalState = "Nominal";

    sens.note = "Rootless macOS IOKit (AppleSmartBattery, HID thermal sensors, AppleSMC fans).";

    std::lock_guard<std::mutex> lock(mutex_);
    power_   = std::move(pwr);
    sensors_ = std::move(sens);
}

PowerSnapshot MacOSSensors::powerSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return power_;
}

SensorsSnapshot MacOSSensors::sensorsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sensors_;
}

#endif // __APPLE__
