/**
 * @file gpu_macos.cpp
 * @brief Rootless macOS GPU telemetry via IOKit IOAccelerator PerformanceStatistics.
 */

#ifdef __APPLE__

#include "gpu_macos.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cstdint>
#include <string>

namespace {

std::string cfStringToStd(CFTypeRef ref) {
    if (!ref) return {};
    if (CFGetTypeID(ref) == CFStringGetTypeID()) {
        CFStringRef s = reinterpret_cast<CFStringRef>(ref);
        char buf[256]{};
        if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8))
            return buf;
    } else if (CFGetTypeID(ref) == CFDataGetTypeID()) {
        CFDataRef d = reinterpret_cast<CFDataRef>(ref);
        CFIndex len = CFDataGetLength(d);
        if (len > 0 && len < 256) {
            const char* p = reinterpret_cast<const char*>(CFDataGetBytePtr(d));
            std::string out(p, static_cast<size_t>(len));
            while (!out.empty() && out.back() == '\0') out.pop_back();
            return out;
        }
    }
    return {};
}

bool readDictInt64(CFDictionaryRef dict, const char* key, int64_t& out) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (!k) return false;
    CFTypeRef val = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
        return CFNumberGetValue(reinterpret_cast<CFNumberRef>(val), kCFNumberSInt64Type, &out);
    }
    return false;
}

} // namespace

void MacOSGPU::update() {
    GpuSnapshot snap;

    uint64_t sysRam = 0;
    size_t ramLen = sizeof(sysRam);
    sysctlbyname("hw.memsize", &sysRam, &ramLen, nullptr, 0);

    io_iterator_t iter = 0;
    CFMutableDictionaryRef match = IOServiceMatching("IOAccelerator");
    if (match && IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) == KERN_SUCCESS) {
        io_registry_entry_t entry = 0;
        while ((entry = IOIteratorNext(iter)) != 0) {
            CFMutableDictionaryRef props = nullptr;
            if (IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
                GpuInfo info;
                info.available = true;

                std::string model = cfStringToStd(CFDictionaryGetValue(props, CFSTR("model")));
                if (model.empty()) model = cfStringToStd(CFDictionaryGetValue(props, CFSTR("IOClass")));
                info.name = model.empty() ? "macOS GPU" : model;

                if (info.name.find("Apple") != std::string::npos || info.name.find("AGX") != std::string::npos) {
                    info.vendor = "Apple";
                    info.driver = "Metal / AGX";
                } else if (info.name.find("AMD") != std::string::npos || info.name.find("Radeon") != std::string::npos) {
                    info.vendor = "AMD";
                } else if (info.name.find("Intel") != std::string::npos) {
                    info.vendor = "Intel";
                } else {
                    info.vendor = "Apple";
                }

                CFDictionaryRef perf = reinterpret_cast<CFDictionaryRef>(
                    CFDictionaryGetValue(props, CFSTR("PerformanceStatistics")));
                if (perf && CFGetTypeID(perf) == CFDictionaryGetTypeID()) {
                    int64_t v = 0;
                    if (readDictInt64(perf, "Device Utilization %", v) ||
                        readDictInt64(perf, "GPU Activity(%)", v) ||
                        readDictInt64(perf, "Renderer Utilization %", v)) {
                        info.utilization        = std::clamp(static_cast<float>(v), 0.0f, 100.0f);
                        info.telemetrySupported = true;
                    }

                    int64_t usedMem = 0, freeMem = 0, allocMem = 0;
                    if (readDictInt64(perf, "vramUsedBytes", usedMem) && usedMem >= 0) {
                        info.memoryKnown = true;
                        info.memoryUsed = static_cast<uint64_t>(std::max<int64_t>(0, usedMem));
                        if (readDictInt64(perf, "vramFreeBytes", freeMem) && freeMem >= 0) {
                            info.memoryTotal = info.memoryUsed + static_cast<uint64_t>(freeMem);
                        }
                    } else if (readDictInt64(perf, "In use system memory", usedMem) && usedMem >= 0) {
                        info.memoryKnown = true;
                        info.memoryUsed = static_cast<uint64_t>(std::max<int64_t>(0, usedMem));
                        if (readDictInt64(perf, "Alloc system memory", allocMem) && allocMem > 0)
                            info.sharedMemoryUsed = static_cast<uint64_t>(allocMem);
                        // Unified memory on Apple Silicon
                        info.memoryTotal = sysRam;
                    }

                    if (info.memoryTotal > 0) {
                        info.memoryPercent = std::clamp(
                            static_cast<float>(info.memoryUsed) * 100.0f / static_cast<float>(info.memoryTotal),
                            0.0f, 100.0f);
                    }

                    int64_t temp = 0;
                    if (readDictInt64(perf, "Temperature(C)", temp) && temp > 0 && temp < 150) {
                        info.temperature        = static_cast<float>(temp);
                        info.telemetrySupported = true;
                    }
                    int64_t fan = 0;
                    if (readDictInt64(perf, "Fan Speed(%)", fan) && fan >= 0 && fan <= 100) {
                        info.fanPercent = static_cast<float>(fan);
                    }
                    int64_t mhz = 0;
                    if (readDictInt64(perf, "Core Clock(MHz)", mhz) && mhz > 0) {
                        info.clockMHz = static_cast<float>(mhz);
                    }
                }

                snap.gpus.push_back(std::move(info));
                CFRelease(props);
            }
            IOObjectRelease(entry);
        }
        IOObjectRelease(iter);
    }

    snap.supported = !snap.gpus.empty();

    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(snap);
}

GpuSnapshot MacOSGPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __APPLE__
