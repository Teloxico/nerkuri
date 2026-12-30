/**
 * @file gpu_linux.cpp
 * @brief Hardened Linux GPU monitoring (NVML, amdgpu sysfs, Intel i915/xe sysfs).
 */

#ifdef __linux__

#include "gpu_linux.h"

#include <dlfcn.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

LinuxGPU::LinuxGPU()
    : prevTime_(std::chrono::steady_clock::now())
{
    loadNvml();
}

LinuxGPU::~LinuxGPU() {
    unloadNvml();
}

int64_t LinuxGPU::readSysfsInt(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return -1;
    int64_t val = -1;
    f >> val;
    return f.fail() ? -1 : val;
}

std::string LinuxGPU::readSysfsString(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return {};
    std::string line;
    std::getline(f, line);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
        line.pop_back();
    return line;
}

std::string LinuxGPU::findHwmonDir(const std::string& devicePath) {
    try {
        for (const auto& entry : fs::directory_iterator(devicePath + "/hwmon")) {
            if (entry.is_directory()) return entry.path().string();
        }
    } catch (...) {}
    return {};
}

float LinuxGPU::parseActiveDpmFreq(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return 0.0f;
    std::string line;
    while (std::getline(f, line)) {
        if (line.find('*') != std::string::npos) {
            auto colonPos = line.find(':');
            if (colonPos != std::string::npos) {
                std::istringstream ss(line.substr(colonPos + 1));
                int mhz = 0;
                if (ss >> mhz && mhz > 0) return static_cast<float>(mhz);
            }
        }
    }
    return 0.0f;
}

void LinuxGPU::loadNvml() {
    nvmlLib_ = dlopen("libnvidia-ml.so.1", RTLD_NOW);
    if (!nvmlLib_) nvmlLib_ = dlopen("libnvidia-ml.so", RTLD_NOW);
    if (!nvmlLib_) return;

    fnInit_          = reinterpret_cast<pfn_nvmlInit_v2>(dlsym(nvmlLib_, "nvmlInit_v2"));
    fnShutdown_      = reinterpret_cast<pfn_nvmlShutdown>(dlsym(nvmlLib_, "nvmlShutdown"));
    fnGetCount_      = reinterpret_cast<pfn_nvmlDeviceGetCount_v2>(dlsym(nvmlLib_, "nvmlDeviceGetCount_v2"));
    fnGetHandle_     = reinterpret_cast<pfn_nvmlDeviceGetHandleByIndex_v2>(dlsym(nvmlLib_, "nvmlDeviceGetHandleByIndex_v2"));
    fnGetName_       = reinterpret_cast<pfn_nvmlDeviceGetName>(dlsym(nvmlLib_, "nvmlDeviceGetName"));
    fnGetTemp_       = reinterpret_cast<pfn_nvmlDeviceGetTemperature>(dlsym(nvmlLib_, "nvmlDeviceGetTemperature"));
    fnGetUtil_       = reinterpret_cast<pfn_nvmlDeviceGetUtilizationRates>(dlsym(nvmlLib_, "nvmlDeviceGetUtilizationRates"));
    fnGetMemInfo_    = reinterpret_cast<pfn_nvmlDeviceGetMemoryInfo>(dlsym(nvmlLib_, "nvmlDeviceGetMemoryInfo"));
    fnGetPower_      = reinterpret_cast<pfn_nvmlDeviceGetPowerUsage>(dlsym(nvmlLib_, "nvmlDeviceGetPowerUsage"));
    fnGetPowerLimit_ = reinterpret_cast<pfn_nvmlDeviceGetEnforcedPowerLimit>(dlsym(nvmlLib_, "nvmlDeviceGetEnforcedPowerLimit"));
    fnGetFan_        = reinterpret_cast<pfn_nvmlDeviceGetFanSpeed>(dlsym(nvmlLib_, "nvmlDeviceGetFanSpeed"));
    fnGetClock_      = reinterpret_cast<pfn_nvmlDeviceGetClockInfo>(dlsym(nvmlLib_, "nvmlDeviceGetClockInfo"));
    fnGetEncUtil_    = reinterpret_cast<pfn_nvmlDeviceGetEncoderUtilization>(dlsym(nvmlLib_, "nvmlDeviceGetEncoderUtilization"));
    fnGetDecUtil_    = reinterpret_cast<pfn_nvmlDeviceGetDecoderUtilization>(dlsym(nvmlLib_, "nvmlDeviceGetDecoderUtilization"));
    fnGetPciInfo_      = reinterpret_cast<pfn_nvmlDeviceGetPciInfo_v3>(dlsym(nvmlLib_, "nvmlDeviceGetPciInfo_v3"));
    fnGetDriver_       = reinterpret_cast<pfn_nvmlSystemGetDriverVersion>(dlsym(nvmlLib_, "nvmlSystemGetDriverVersion"));
    fnGetGfxProcs_     = reinterpret_cast<pfn_nvmlDeviceGetRunningProcesses_v2>(dlsym(nvmlLib_, "nvmlDeviceGetGraphicsRunningProcesses_v2"));
    fnGetComputeProcs_ = reinterpret_cast<pfn_nvmlDeviceGetRunningProcesses_v2>(dlsym(nvmlLib_, "nvmlDeviceGetComputeRunningProcesses_v2"));

    if (!fnInit_ || !fnShutdown_ || !fnGetCount_ || !fnGetHandle_) {
        unloadNvml();
        return;
    }
    if (fnInit_() != NVML_SUCCESS) {
        unloadNvml(); // Safe: nvmlInitialized_ is false, fnShutdown_ will NOT be called!
        return;
    }

    nvmlInitialized_ = true;
    unsigned int count = 0;
    if (fnGetCount_(&count) == NVML_SUCCESS) nvmlDeviceCount_ = count;
    nvmlSupported_ = (nvmlDeviceCount_ > 0);
}

void LinuxGPU::unloadNvml() {
    if (nvmlInitialized_ && fnShutdown_) fnShutdown_();
    nvmlInitialized_ = false;
    nvmlSupported_   = false;
    nvmlDeviceCount_ = 0;

    fnInit_          = nullptr;
    fnShutdown_      = nullptr;
    fnGetCount_      = nullptr;
    fnGetHandle_     = nullptr;
    fnGetName_       = nullptr;
    fnGetTemp_       = nullptr;
    fnGetUtil_       = nullptr;
    fnGetMemInfo_    = nullptr;
    fnGetPower_      = nullptr;
    fnGetPowerLimit_ = nullptr;
    fnGetFan_        = nullptr;
    fnGetClock_      = nullptr;
    fnGetEncUtil_    = nullptr;
    fnGetDecUtil_    = nullptr;
    fnGetPciInfo_      = nullptr;
    fnGetDriver_       = nullptr;
    fnGetGfxProcs_     = nullptr;
    fnGetComputeProcs_ = nullptr;

    if (nvmlLib_) {
        dlclose(nvmlLib_);
        nvmlLib_ = nullptr;
    }
}

void LinuxGPU::queryNvml(std::vector<GpuInfo>& out,
                         std::unordered_map<int, ProcessGpuUsage>& outPerProc) {
    std::string driverStr;
    if (fnGetDriver_) {
        char buf[128]{};
        if (fnGetDriver_(buf, sizeof(buf)) == NVML_SUCCESS) driverStr = buf;
    }

    for (unsigned int i = 0; i < nvmlDeviceCount_; ++i) {
        nvmlDevice_t dev = nullptr;
        if (!fnGetHandle_ || fnGetHandle_(i, &dev) != NVML_SUCCESS) continue;

        GpuInfo info;
        info.available          = true;
        info.telemetrySupported = true;
        info.vendor             = "NVIDIA";
        info.driver             = driverStr;

        if (fnGetName_) {
            char nameBuf[128]{};
            if (fnGetName_(dev, nameBuf, sizeof(nameBuf)) == NVML_SUCCESS) info.name = nameBuf;
        }
        if (fnGetUtil_) {
            nvmlUtilization_t util{};
            if (fnGetUtil_(dev, &util) == NVML_SUCCESS) {
                info.utilization       = static_cast<float>(util.gpu);
                info.memoryUtilization = static_cast<float>(util.memory);
            }
        }
        if (fnGetMemInfo_) {
            nvmlMemory_t mem{};
            if (fnGetMemInfo_(dev, &mem) == NVML_SUCCESS) {
                info.memoryTotal = mem.total;
                info.memoryUsed  = mem.used;
                info.memoryKnown = true;
                if (mem.total > 0)
                    info.memoryPercent = std::clamp(
                        static_cast<float>(mem.used) * 100.0f / static_cast<float>(mem.total), 0.0f, 100.0f);
            }
        }
        if (fnGetTemp_) {
            unsigned int temp = 0;
            if (fnGetTemp_(dev, NVML_TEMPERATURE_GPU, &temp) == NVML_SUCCESS)
                info.temperature = static_cast<float>(temp);
        }
        if (fnGetPower_) {
            unsigned int mw = 0;
            if (fnGetPower_(dev, &mw) == NVML_SUCCESS) info.powerWatts = static_cast<float>(mw) / 1000.0f;
        }
        if (fnGetPowerLimit_) {
            unsigned int mw = 0;
            if (fnGetPowerLimit_(dev, &mw) == NVML_SUCCESS) info.powerLimitWatts = static_cast<float>(mw) / 1000.0f;
        }
        if (fnGetFan_) {
            unsigned int fan = 0;
            if (fnGetFan_(dev, &fan) == NVML_SUCCESS) info.fanPercent = static_cast<float>(fan);
        }
        if (fnGetClock_) {
            unsigned int mhz = 0;
            if (fnGetClock_(dev, NVML_CLOCK_GRAPHICS, &mhz) == NVML_SUCCESS) info.clockMHz = static_cast<float>(mhz);
            mhz = 0;
            if (fnGetClock_(dev, NVML_CLOCK_MEM, &mhz) == NVML_SUCCESS) info.memClockMHz = static_cast<float>(mhz);
        }
        if (fnGetEncUtil_) {
            unsigned int u = 0, p = 0;
            if (fnGetEncUtil_(dev, &u, &p) == NVML_SUCCESS) info.encoderUtil = static_cast<float>(u);
        }
        if (fnGetDecUtil_) {
            unsigned int u = 0, p = 0;
            if (fnGetDecUtil_(dev, &u, &p) == NVML_SUCCESS) info.decoderUtil = static_cast<float>(u);
        }
        if (fnGetPciInfo_) {
            nvmlPciInfo_t pci{};
            if (fnGetPciInfo_(dev, &pci) == NVML_SUCCESS) info.pciBusId = pci.busId;
        }

        auto collectProcs = [&](pfn_nvmlDeviceGetRunningProcesses_v2 fn) {
            if (!fn) return;
            unsigned int cnt = 64;
            std::vector<nvmlProcessInfo_v2_t> procs(cnt);
            if (fn(dev, &cnt, procs.data()) == NVML_SUCCESS) {
                for (unsigned int k = 0; k < cnt && k < procs.size(); ++k) {
                    if (procs[k].pid == 0) continue;
                    uint64_t mem = procs[k].usedGpuMemory;
                    if (mem != ~0ULL && mem < (uint64_t{1} << 46)) {
                        outPerProc[static_cast<int>(procs[k].pid)].vramBytes += mem;
                    }
                }
            }
        };
        collectProcs(fnGetGfxProcs_);
        collectProcs(fnGetComputeProcs_);

        out.push_back(std::move(info));
    }
}

void LinuxGPU::queryAmdgpu(std::vector<GpuInfo>& out) {
    try {
        for (const auto& card : fs::directory_iterator("/sys/class/drm")) {
            std::string cardName = card.path().filename().string();
            if (cardName.compare(0, 4, "card") != 0 || cardName.find('-') != std::string::npos) continue;

            std::string devPath = card.path().string() + "/device";
            if (readSysfsString(devPath + "/vendor").find("0x1002") == std::string::npos) continue;

            try {
                if (fs::read_symlink(devPath + "/driver").filename().string() != "amdgpu") continue;
            } catch (...) { continue; }

            GpuInfo info;
            info.available          = true;
            info.telemetrySupported = true;
            info.vendor             = "AMD";

            info.name = readSysfsString(devPath + "/product_name");
            if (info.name.empty()) {
                std::string devId = readSysfsString(devPath + "/device");
                info.name = devId.empty() ? "AMD GPU" : ("AMD GPU (" + devId + ")");
            }

            int64_t busy = readSysfsInt(devPath + "/gpu_busy_percent");
            if (busy >= 0) info.utilization = static_cast<float>(busy);

            int64_t total = readSysfsInt(devPath + "/mem_info_vram_total");
            int64_t used  = readSysfsInt(devPath + "/mem_info_vram_used");
            if (total > 0) {
                info.memoryTotal   = static_cast<uint64_t>(total);
                info.memoryKnown   = used >= 0;
                info.memoryUsed    = (used > 0) ? static_cast<uint64_t>(used) : 0;
                info.memoryPercent = std::clamp(
                    static_cast<float>(info.memoryUsed) * 100.0f / static_cast<float>(info.memoryTotal),
                    0.0f, 100.0f);
            }

            std::string hwmon = findHwmonDir(devPath);
            if (!hwmon.empty()) {
                int64_t mC = readSysfsInt(hwmon + "/temp1_input");
                if (mC > 0) info.temperature = static_cast<float>(mC) / 1000.0f;

                int64_t uw = readSysfsInt(hwmon + "/power1_average");
                if (uw <= 0) uw = readSysfsInt(hwmon + "/power1_input");
                if (uw > 0) info.powerWatts = static_cast<float>(uw) / 1e6f;

                int64_t capUw = readSysfsInt(hwmon + "/power1_cap");
                if (capUw > 0) info.powerLimitWatts = static_cast<float>(capUw) / 1e6f;

                int64_t pwm = readSysfsInt(hwmon + "/pwm1");
                if (pwm >= 0) info.fanPercent = static_cast<float>(pwm) * 100.0f / 255.0f;
            }

            info.clockMHz    = parseActiveDpmFreq(devPath + "/pp_dpm_sclk");
            info.memClockMHz = parseActiveDpmFreq(devPath + "/pp_dpm_mclk");
            info.driver      = readSysfsString("/sys/module/amdgpu/version");
            if (info.driver.empty()) info.driver = "amdgpu";

            out.push_back(std::move(info));
        }
    } catch (...) {}
}

void LinuxGPU::queryIntel(std::vector<GpuInfo>& out, double dtSec) {
    try {
        for (const auto& card : fs::directory_iterator("/sys/class/drm")) {
            std::string cardName = card.path().filename().string();
            if (cardName.compare(0, 4, "card") != 0 || cardName.find('-') != std::string::npos) continue;

            std::string cardPath = card.path().string();
            std::string devPath  = cardPath + "/device";
            if (readSysfsString(devPath + "/vendor").find("0x8086") == std::string::npos) continue;

            std::string driverName;
            try {
                driverName = fs::read_symlink(devPath + "/driver").filename().string();
            } catch (...) { continue; }
            if (driverName != "i915" && driverName != "xe") continue;

            GpuInfo info;
            info.available = true;
            info.vendor    = "Intel";
            info.driver    = driverName;

            info.name = readSysfsString(devPath + "/product_name");
            if (info.name.empty()) info.name = readSysfsString(devPath + "/label");
            if (info.name.empty()) {
                std::string devId = readSysfsString(devPath + "/device");
                info.name = devId.empty() ? "Intel Integrated GPU" : ("Intel GPU (" + devId + ")");
            }

            int64_t mhz = readSysfsInt(cardPath + "/gt_cur_freq_mhz");
            if (mhz > 0) {
                info.clockMHz           = static_cast<float>(mhz);
                info.telemetrySupported = true;
            }

            std::string hwmon = findHwmonDir(devPath);
            if (!hwmon.empty()) {
                int64_t mC = readSysfsInt(hwmon + "/temp1_input");
                if (mC > 0) {
                    info.temperature        = static_cast<float>(mC) / 1000.0f;
                    info.telemetrySupported = true;
                }

                int64_t uw = readSysfsInt(hwmon + "/power1_average");
                if (uw > 0) {
                    info.powerWatts         = static_cast<float>(uw) / 1e6f;
                    info.telemetrySupported = true;
                } else {
                    // energy1_input is cumulative microjoules — compute true Watts from delta!
                    int64_t curUj = readSysfsInt(hwmon + "/energy1_input");
                    if (curUj > 0) {
                        auto it = prevIntelEnergyUj_.find(cardName);
                        if (it != prevIntelEnergyUj_.end() && curUj >= it->second && dtSec > 0.01) {
                            info.powerWatts         = static_cast<float>(static_cast<double>(curUj - it->second) / (1e6 * dtSec));
                            info.telemetrySupported = true;
                        }
                        prevIntelEnergyUj_[cardName] = curUj;
                    }
                }
            }

            int64_t total = readSysfsInt(devPath + "/mem_info_vram_total");
            int64_t used  = readSysfsInt(devPath + "/mem_info_vram_used");
            if (total > 0) {
                info.memoryTotal   = static_cast<uint64_t>(total);
                info.memoryKnown   = used >= 0;
                info.memoryUsed    = (used > 0) ? static_cast<uint64_t>(used) : 0;
                info.memoryPercent = std::clamp(
                    static_cast<float>(info.memoryUsed) * 100.0f / static_cast<float>(info.memoryTotal),
                    0.0f, 100.0f);
            }

            out.push_back(std::move(info));
        }
    } catch (...) {}
}

void LinuxGPU::update() {
    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;
    prevTime_ = now;

    GpuSnapshot snap;
    std::unordered_map<int, ProcessGpuUsage> perProc;
    if (nvmlSupported_) queryNvml(snap.gpus, perProc);
    queryAmdgpu(snap.gpus);
    queryIntel(snap.gpus, dtSec);
    snap.supported = !snap.gpus.empty();

    std::lock_guard<std::mutex> lock(mutex_);
    current_    = std::move(snap);
    perProcGpu_ = std::move(perProc);
}

GpuSnapshot LinuxGPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

std::unordered_map<int, ProcessGpuUsage> LinuxGPU::perProcessGpu() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return perProcGpu_;
}

#endif // __linux__
