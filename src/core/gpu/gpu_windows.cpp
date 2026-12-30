/**
 * @file gpu_windows.cpp
 * @brief Hardened Windows GPU monitoring (NVML + cached DXGI 1.4 + WDDM PDH GPU Engine).
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "gpu_windows.h"

#include <pdhmsg.h>
#include <shlobj.h>
#include <cmath>
#include <charconv>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace {

uint64_t packLuid(const LUID& luid) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) |
            static_cast<uint64_t>(luid.LowPart);
}

// No locale or formatted I/O on the per-engine hot path.
bool parsePidFromPdhInstance(const char* name, int& outPid) {
    if (!name || std::strncmp(name, "pid_", 4) != 0) return false;
    const auto* end = std::strchr(name + 4, '_');
    if (!end) return false;
    int pid = 0;
    const auto result = std::from_chars(name + 4, end, pid);
    if (result.ec != std::errc{} || result.ptr != end || pid <= 0) return false;
    outPid = pid;
    return true;
}

} // namespace

bool rm::parseGpuLuid(const char* name, uint64_t& outLuid) {
    if (!name) return false;
    const char* p = std::strstr(name, "luid_0x");
    if (!p) return false;
    p += 7;
    const char* end = p + std::strlen(p);
    uint32_t hi = 0, lo = 0;
    const auto high = std::from_chars(p, end, hi, 16);
    if (high.ec != std::errc{} || end - high.ptr < 4 ||
        std::strncmp(high.ptr, "_0x", 3) != 0) return false;
    const auto low = std::from_chars(high.ptr + 3, end, lo, 16);
    if (low.ec != std::errc{} || (low.ptr != end && *low.ptr != '_' && *low.ptr != '#')) return false;
    outLuid = (uint64_t{hi} << 32) | lo;
    return true;
}

WindowsGPU::WindowsGPU() {
    ensureDxgiFactory();
    loadNvml();
    initGpuEnginePdh();
}

WindowsGPU::~WindowsGPU() {
    closeGpuEnginePdh();
    unloadNvml();
    releaseDxgiFactory();
}

void WindowsGPU::ensureDxgiFactory() {
    if (dxgiFactory_ && dxgiFactory_->IsCurrent()) return;
    releaseDxgiFactory();
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&dxgiFactory_)))) return;
    for (UINT i = 0; ; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (dxgiFactory_->EnumAdapters1(i, &adapter) != S_OK) break;
        DXGI_ADAPTER_DESC1 desc{};
        const auto status = adapter->GetDesc1(&desc);
        adapter->Release();
        if (FAILED(status) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        char name[512]{};
        if (WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name),
                                nullptr, nullptr) <= 0) continue;
        adapters_.push_back({desc,name});
    }
    for (auto& a : adapters_) {
        a.sameModel = std::count_if(adapters_.begin(),adapters_.end(),[&](const auto& b) {
            return a.description.VendorId==b.description.VendorId && a.name==b.name;
        });
    }
    if (adapters_.empty()) releaseDxgiFactory();
}

void WindowsGPU::releaseDxgiFactory() {
    adapters_.clear();
    if (dxgiFactory_) {
        dxgiFactory_->Release();
        dxgiFactory_ = nullptr;
    }
}

void WindowsGPU::initGpuEnginePdh() {
    if (PdhOpenQueryA(nullptr, 0, &pdhGpuQuery_) != ERROR_SUCCESS) {
        pdhGpuQuery_ = nullptr;
        return;
    }
    bool anyAdded = false;
    if (PdhAddEnglishCounterA(pdhGpuQuery_,
                              "\\GPU Engine(*)\\Utilization Percentage",
                              0, &pdhGpuEngCnt_) == ERROR_SUCCESS) {
        anyAdded = true;
    } else {
        pdhGpuEngCnt_ = nullptr;
    }
    if (PdhAddEnglishCounterA(pdhGpuQuery_,
                              "\\GPU Process Memory(*)\\Dedicated Usage",
                              0, &pdhGpuMemCnt_) == ERROR_SUCCESS) {
        anyAdded = true;
    } else {
        pdhGpuMemCnt_ = nullptr;
    }

    if (PdhAddEnglishCounterA(pdhGpuQuery_, "\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &dedicated_) == ERROR_SUCCESS)
        anyAdded = true;
    else dedicated_ = nullptr;
    if (PdhAddEnglishCounterA(pdhGpuQuery_, "\\GPU Adapter Memory(*)\\Shared Usage", 0, &shared_) == ERROR_SUCCESS)
        anyAdded = true;
    else shared_ = nullptr;
    if (anyAdded) {
        PdhCollectQueryData(pdhGpuQuery_);
    } else {
        closeGpuEnginePdh();
    }
}

void WindowsGPU::closeGpuEnginePdh() {
    if (pdhGpuQuery_) {
        PdhCloseQuery(pdhGpuQuery_);
        pdhGpuQuery_ = nullptr;
    }
    pdhGpuEngCnt_ = nullptr;
    pdhGpuMemCnt_ = dedicated_ = shared_ = nullptr;
}

// Reuse one aligned buffer across all four wildcard counters. Re-probe from
// zero after process churn. Ignore partial collections and cap allocation.
size_t WindowsGPU::counterItems(PDH_HCOUNTER counter, DWORD format) {
    if (!counter) return 0;
    DWORD count = 0, size = static_cast<DWORD>(scratch_.size() * sizeof(scratch_[0]));
    auto read = [&] {
        return PdhGetFormattedCounterArrayA(counter, format, &size, &count,
                                             size ? scratch_.data() : nullptr);
    };
    auto rc = read();
    if (!scratch_.empty() && (DWORD(rc)==DWORD(PDH_MORE_DATA) || DWORD(rc)==DWORD(PDH_INVALID_ARGUMENT))) {
        count = size = 0;
        rc = read();
    }
    if (DWORD(rc)==DWORD(PDH_MORE_DATA) && size && size <= (16u << 20)) {
        scratch_.resize((size + sizeof(scratch_[0])-1)/sizeof(scratch_[0]));
        size = static_cast<DWORD>(scratch_.size() * sizeof(scratch_[0]));
        rc = read();
    }
    return !rc && count <= scratch_.size() ? count : 0;
}

std::unordered_map<uint64_t, WindowsGPU::AdapterSample> WindowsGPU::sampleAdapters(
    std::unordered_map<int, ProcessGpuUsage>& outPerProc) {
    std::unordered_map<uint64_t, AdapterSample> result;
    if (!pdhGpuQuery_ || PdhCollectQueryData(pdhGpuQuery_) != ERROR_SUCCESS) return result;

    auto valid = [](const auto& item) {
        return item.szName && (item.FmtValue.CStatus == PDH_CSTATUS_VALID_DATA ||
                               item.FmtValue.CStatus == PDH_CSTATUS_NEW_DATA);
    };
    // Include the physical index so that linked adapters' engine 0s stay separate.
    std::unordered_map<uint64_t, std::unordered_map<std::string,double>> engines;
    struct Engine { uint64_t luid = 0; double load = 0; };
    std::unordered_map<int, std::unordered_map<std::string,Engine>> byPid;
    const auto count = counterItems(pdhGpuEngCnt_,PDH_FMT_DOUBLE);
    for (size_t i=0; i<count; ++i) {
        const auto& item = scratch_[i];
        uint64_t luid = 0;
        if (!valid(item) || !rm::parseGpuLuid(item.szName,luid)) continue;
        const double load = item.FmtValue.doubleValue;
        if (!std::isfinite(load) || load < 0) continue;
        result.try_emplace(luid).first->second.load = 0;
        if (load == 0) continue;
        const auto* key = std::strstr(item.szName,"_phys_");
        if (!key) key = std::strstr(item.szName,"_eng_");
        if (!key) continue;
        engines[luid][key] += load;
        int pid = 0;
        if (parsePidFromPdhInstance(item.szName,pid)) {
            auto& engine = byPid[pid][std::to_string(luid)+key];
            engine.luid = luid;
            engine.load += load;
        }
    }
    for (const auto& [luid,entries] : engines) {
        auto& a = result[luid];
        for (const auto& [key,load] : entries) {
            const auto pos = key.find("_engtype_");
            const std::string label = pos==std::string::npos ? key : key.substr(pos+9);
            const auto pct = static_cast<float>(std::min(100., load));
            if (pct > a.load || (pct == a.load && label < a.engine)) {
                a.load = pct;
                a.engine = label;
            }
        }
    }
    for (const auto& [pid,entries] : byPid) {
        Engine peak;
        for (const auto& [_,engine] : entries) {
            if (engine.load > peak.load) peak = engine;
            else if (engine.load == peak.load && engine.luid != peak.luid) peak.luid = 0;
        }
        auto& process = outPerProc[pid];
        process.utilizationPct = static_cast<float>(std::min(100.,peak.load));
        process.busiestAdapter = peak.luid;
    }
    for (auto counter : {pdhGpuMemCnt_, dedicated_, shared_}) {
        const auto n = counterItems(counter,PDH_FMT_LARGE);
        for (size_t i=0; i<n; ++i) {
            const auto& item = scratch_[i];
            if (!valid(item) || item.FmtValue.largeValue < 0) continue;
            const auto bytes = item.FmtValue.largeValue;
            if (counter == pdhGpuMemCnt_) {
                int pid = 0;
                if (bytes && parsePidFromPdhInstance(item.szName,pid)) {
                    auto [owner,added]=outPerProc.try_emplace(pid);
                    if (added) owner->second.utilizationPct=-1; // A memory allocation alone says nothing about activity.
                    owner->second.vramBytes+=bytes;
                }
            } else {
                uint64_t luid = 0;
                if (!rm::parseGpuLuid(item.szName,luid)) continue;
                auto& a = result[luid];
                auto& total = counter==dedicated_ ? a.dedicated : a.shared;
                if (total < 0) total = 0;
                if (bytes <= INT64_MAX-total) total += bytes;
            }
        }
    }
    return result;
}

void WindowsGPU::loadNvml() {
    nvmlLib_ = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!nvmlLib_) {
        PWSTR root = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT, nullptr, &root))) {
            const auto path = std::wstring(root) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
            nvmlLib_ = LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        CoTaskMemFree(root);
    }
    if (!nvmlLib_) {
        nvmlSupported_ = false;
        return;
    }

    auto resolve = [this](const char* name) -> void* {
        return reinterpret_cast<void*>(GetProcAddress(nvmlLib_, name));
    };

    fnInit_          = reinterpret_cast<pfn_nvmlInit_v2>(resolve("nvmlInit_v2"));
    fnShutdown_      = reinterpret_cast<pfn_nvmlShutdown>(resolve("nvmlShutdown"));
    fnGetCount_      = reinterpret_cast<pfn_nvmlDeviceGetCount_v2>(resolve("nvmlDeviceGetCount_v2"));
    fnGetHandle_     = reinterpret_cast<pfn_nvmlDeviceGetHandleByIndex_v2>(resolve("nvmlDeviceGetHandleByIndex_v2"));
    fnGetName_       = reinterpret_cast<pfn_nvmlDeviceGetName>(resolve("nvmlDeviceGetName"));
    fnGetTemp_       = reinterpret_cast<pfn_nvmlDeviceGetTemperature>(resolve("nvmlDeviceGetTemperature"));
    fnGetUtil_       = reinterpret_cast<pfn_nvmlDeviceGetUtilizationRates>(resolve("nvmlDeviceGetUtilizationRates"));
    fnGetMemInfo_    = reinterpret_cast<pfn_nvmlDeviceGetMemoryInfo>(resolve("nvmlDeviceGetMemoryInfo"));
    fnGetPower_      = reinterpret_cast<pfn_nvmlDeviceGetPowerUsage>(resolve("nvmlDeviceGetPowerUsage"));
    fnGetPowerLimit_ = reinterpret_cast<pfn_nvmlDeviceGetEnforcedPowerLimit>(resolve("nvmlDeviceGetEnforcedPowerLimit"));
    fnGetFan_        = reinterpret_cast<pfn_nvmlDeviceGetFanSpeed>(resolve("nvmlDeviceGetFanSpeed"));
    fnGetClock_      = reinterpret_cast<pfn_nvmlDeviceGetClockInfo>(resolve("nvmlDeviceGetClockInfo"));
    fnGetEncUtil_    = reinterpret_cast<pfn_nvmlDeviceGetEncoderUtilization>(resolve("nvmlDeviceGetEncoderUtilization"));
    fnGetDecUtil_    = reinterpret_cast<pfn_nvmlDeviceGetDecoderUtilization>(resolve("nvmlDeviceGetDecoderUtilization"));
    fnGetPciInfo_    = reinterpret_cast<pfn_nvmlDeviceGetPciInfo_v3>(resolve("nvmlDeviceGetPciInfo_v3"));
    fnGetDriver_     = reinterpret_cast<pfn_nvmlSystemGetDriverVersion>(resolve("nvmlSystemGetDriverVersion"));

    if (!fnInit_ || !fnShutdown_ || !fnGetCount_ || !fnGetHandle_) {
        unloadNvml();
        return;
    }

    if (fnInit_() != NVML_SUCCESS) {
        unloadNvml(); // Safe: nvmlInitialized_ is still false, so fnShutdown_ is NOT called!
        return;
    }

    nvmlInitialized_ = true;
    unsigned int count = 0;
    if (fnGetCount_(&count) == NVML_SUCCESS) {
        nvmlDeviceCount_ = count;
    }
    // A loaded driver can retain substantial memory even with no devices.
    // An empty inventory was already ineligible for NVML polling.
    nvmlSupported_ = (nvmlDeviceCount_ > 0);
    if (!nvmlSupported_) unloadNvml();
}

void WindowsGPU::unloadNvml() {
    if (nvmlInitialized_ && fnShutdown_) {
        fnShutdown_();
    }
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
    fnGetPciInfo_    = nullptr;
    fnGetDriver_     = nullptr;

    if (nvmlLib_) {
        FreeLibrary(nvmlLib_);
        nvmlLib_ = nullptr;
    }
}

void WindowsGPU::queryNvml(std::vector<GpuInfo>& out) {
    std::string driverStr;
    if (fnGetDriver_) {
        char buf[128]{};
        if (fnGetDriver_(buf, sizeof(buf)) == NVML_SUCCESS)
            driverStr = buf;
    }

    for (unsigned int i = 0; i < nvmlDeviceCount_; ++i) {
        nvmlDevice_t dev = nullptr;
        if (!fnGetHandle_ || fnGetHandle_(i, &dev) != NVML_SUCCESS)
            continue;

        GpuInfo info;
        info.available          = true;
        info.telemetrySupported = true;
        info.vendor             = "NVIDIA";
        info.driver             = driverStr;

        if (fnGetName_) {
            char nameBuf[128]{};
            if (fnGetName_(dev, nameBuf, sizeof(nameBuf)) == NVML_SUCCESS)
                info.name = nameBuf;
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
                if (mem.total > 0) {
                    info.memoryPercent = std::clamp(
                        static_cast<float>(mem.used) * 100.0f / static_cast<float>(mem.total),
                        0.0f, 100.0f);
                }
            }
        }
        if (fnGetTemp_) {
            unsigned int temp = 0;
            if (fnGetTemp_(dev, NVML_TEMPERATURE_GPU, &temp) == NVML_SUCCESS)
                info.temperature = static_cast<float>(temp);
        }
        if (fnGetPowerLimit_) {
            unsigned int mw = 0;
            if (fnGetPowerLimit_(dev, &mw) == NVML_SUCCESS && mw > 0 && mw < 2000000)
                info.powerLimitWatts = static_cast<float>(mw) / 1000.0f;
        }
        if (fnGetPower_) {
            unsigned int mw = 0;
            if (fnGetPower_(dev, &mw) == NVML_SUCCESS) {
                float w = static_cast<float>(mw) / 1000.0f;
                // Filter known NVIDIA Optimus RTD3 wake-up transient spikes (>2.5x power cap or >1000W)
                float saneCap = (info.powerLimitWatts > 0.0f) ? (info.powerLimitWatts * 2.5f) : 1000.0f;
                if (w >= 0.0f && w <= saneCap) info.powerWatts = w;
            }
        }
        if (fnGetFan_) {
            unsigned int fan = 0;
            if (fnGetFan_(dev, &fan) == NVML_SUCCESS)
                info.fanPercent = static_cast<float>(fan);
        }
        if (fnGetClock_) {
            unsigned int mhz = 0;
            if (fnGetClock_(dev, NVML_CLOCK_GRAPHICS, &mhz) == NVML_SUCCESS)
                info.clockMHz = static_cast<float>(mhz);
            mhz = 0;
            if (fnGetClock_(dev, NVML_CLOCK_MEM, &mhz) == NVML_SUCCESS)
                info.memClockMHz = static_cast<float>(mhz);
        }
        if (fnGetEncUtil_) {
            unsigned int u = 0, period = 0;
            if (fnGetEncUtil_(dev, &u, &period) == NVML_SUCCESS)
                info.encoderUtil = static_cast<float>(u);
        }
        if (fnGetDecUtil_) {
            unsigned int u = 0, period = 0;
            if (fnGetDecUtil_(dev, &u, &period) == NVML_SUCCESS)
                info.decoderUtil = static_cast<float>(u);
        }
        if (fnGetPciInfo_) {
            nvmlPciInfo_t pci{};
            if (fnGetPciInfo_(dev, &pci) == NVML_SUCCESS)
                info.pciBusId = pci.busId;
        }

        out.push_back(std::move(info));
    }
}

void WindowsGPU::queryDxgiAndPdh(std::vector<GpuInfo>& out,
                                 std::unordered_map<int, ProcessGpuUsage>& outPerProc) {
    ensureDxgiFactory();
    if (!dxgiFactory_) return;

    const auto samples = sampleAdapters(outPerProc);
    // Before the first append, out consists exclusively of NVML records.
    // Remove an incomplete model group before adding its WDDM counterparts.
    for (const auto& a : adapters_) {
        if (a.description.VendorId != 0x10DE || a.sameModel <= 1) continue;
        auto matches = [&](const auto& g) { return g.name == a.name; };
        auto n = std::count_if(out.begin(),out.end(),matches);
        if (n && rm::gpuSource(n,a.sameModel)==rm::GpuSource::Wddm)
            std::erase_if(out,matches);
    }
    const size_t nvmlCount = out.size();
    for (const auto& a : adapters_) {
        const auto& desc = a.description;
        const auto& name = a.name;
        GpuInfo* entry = nullptr;
        if (desc.VendorId == 0x10DE && nvmlCount) {
            size_t matches = 0;
            for (size_t j=0; j<nvmlCount; ++j)
                if (out[j].name==name) { ++matches; entry = &out[j]; }
            if (rm::gpuSource(matches,a.sameModel)==rm::GpuSource::Nvml) continue;
        }
        if (!entry) {
            entry = &out.emplace_back();
            entry->available = true;
            entry->name = name;
            switch (desc.VendorId) {
                case 0x10DE: entry->vendor = "NVIDIA"; break;
                case 0x1002: entry->vendor = "AMD"; break;
                case 0x8086: entry->vendor = "Intel"; break;
                default: entry->vendor = "Unknown"; break;
            }
        }
        auto& info = *entry;
        info.adapterId = packLuid(desc.AdapterLuid);
        if (!info.memoryTotal) info.memoryTotal = desc.DedicatedVideoMemory;
        info.sharedMemoryTotal = desc.SharedSystemMemory;
        // DXGI QueryVideoMemoryInfo describes this process. Whole-adapter
        // usage comes from WDDM by LUID, or from NVML when available.
        if (auto it = samples.find(packLuid(desc.AdapterLuid)); it != samples.end()) {
            const auto& a = it->second;
            if (info.utilization < 0) info.utilization = a.load;
            if (a.load >= 0) info.telemetrySupported = true;
            info.busiestEngine = a.engine;
            info.busiestEnginePct = a.load;
            if (a.shared >= 0) {
                info.sharedMemoryUsed = a.shared;
                info.sharedMemoryKnown = true;
            }
            if (!info.memoryKnown && a.dedicated >= 0) {
                info.memoryUsed = a.dedicated;
                info.memoryKnown = true;
                if (info.memoryTotal)
                    info.memoryPercent = std::clamp(100.f*info.memoryUsed/info.memoryTotal,0.f,100.f);
            }
        }
    }
}

void WindowsGPU::update() {
    GpuSnapshot snap;
    std::unordered_map<int, ProcessGpuUsage> perProc;

    if (nvmlSupported_) {
        queryNvml(snap.gpus);
    }
    queryDxgiAndPdh(snap.gpus, perProc);

    snap.supported = !snap.gpus.empty();

    std::lock_guard<std::mutex> lock(mutex_);
    current_    = std::move(snap);
    perProcGpu_ = std::move(perProc);
}

GpuSnapshot WindowsGPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

std::unordered_map<int, ProcessGpuUsage> WindowsGPU::perProcessGpu() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return perProcGpu_;
}

#endif // _WIN32
