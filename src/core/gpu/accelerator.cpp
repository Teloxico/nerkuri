#include "accelerator.h"

#include <algorithm>
#include <chrono>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include <bit>
#elif defined(__linux__)
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rm {

double accelerator_detail::BusyCounter::update(std::uint64_t busyUs, std::uint64_t nowUs) {
    const auto previousBusy = std::exchange(busy_, busyUs);
    const auto previousClock = std::exchange(clock_, nowUs);
    if (!std::exchange(initialized_, true) || busyUs < previousBusy || nowUs <= previousClock)
        return -1;
    const auto active = busyUs - previousBusy;
    const auto elapsed = nowUs - previousClock;
    // Small overshoots can occur because clock and device reads aren't atomic.
    // A discontinuity must not turn into apparent 100% utilization.
    if (active > elapsed && active - elapsed > elapsed / 100) return -1;
    return std::min(100.0, 100.0 * active / elapsed);
}

// These COM interfaces are implemented by dxcore.dll. Internal linkage would
// tell an optimizing compiler it has seen every implementation of each type.
namespace accelerator_native {
#if defined(_WIN32) || defined(__linux__)
std::uint64_t clockUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

void setStatus(AcceleratorReading& row, bool denied, bool hasBusyCounter) {
    if (row.utilization >= 0 || row.clockMHz >= 0 || row.temperature >= 0)
        row.status = denied ? "Partial data (access denied)" : "Available";
    else if (hasBusyCounter)
        row.status = denied ? "Waiting for interval (partial access denied)" : "Waiting for a valid interval";
    else
        row.status = denied ? "Inventory only (access denied)" : "Inventory only (counters unavailable)";
}
#endif

#if defined(_WIN32)
using Microsoft::WRL::ComPtr;

// Public DXCore COM ABI, including the adapter1 extension. MinGW and older
// SDKs lack these declarations. Load only the OS copy when opted in.
// https://github.com/microsoft/DirectX-Headers/blob/main/include/directx/dxcore_interface.h
constexpr GUID factoryId{0x78ee5945,0xc36e,0x4b13,{0xa6,0x69,0,0x5d,0xd1,0x1c,0x0f,0x06}};
constexpr GUID listId{0x526c7776,0x40e9,0x459b,{0xb7,0x11,0xf3,0x2a,0xd7,0x6d,0xfc,0x28}};
constexpr GUID adapterId{0xf0db4c7f,0xfe5a,0x42a2,{0xbd,0x62,0xf2,0xa6,0xcf,0x6f,0xc8,0x3e}};
constexpr GUID adapter1Id{0xa0783366,0xcfa3,0x43be,{0x9d,0x79,0x55,0xb2,0xda,0x97,0xc6,0x3c}};
constexpr GUID npuType{0xd46140c4,0xadd7,0x451b,{0x9e,0x56,0x06,0xfe,0x8c,0x3b,0x58,0xed}};
enum class Property : UINT { Description = 2, IsHardware = 11, PhysicalCount = 15, EngineCount = 16 };
enum class State : UINT { RunningTimeUs = 4, TemperatureC = 6, FrequencyHz = 9 };
struct EngineIndex { UINT physical, engine; };
struct EngineQueryInput { EngineIndex index; UINT processId; };
struct Frequency { UINT64 current, maximum, overclocked; };

struct Factory : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateAdapterList(UINT, const GUID*, REFIID, void**) = 0;
};
struct AdapterList : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetAdapter(UINT, REFIID, void**) = 0;
    virtual UINT STDMETHODCALLTYPE GetAdapterCount() = 0;
};
struct Adapter : IUnknown {
    virtual bool STDMETHODCALLTYPE IsValid() = 0;
    virtual bool STDMETHODCALLTYPE IsAttributeSupported(REFGUID) = 0;
    virtual bool STDMETHODCALLTYPE IsPropertySupported(Property) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProperty(Property, size_t, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertySize(Property, size_t*) = 0;
    virtual bool STDMETHODCALLTYPE IsQueryStateSupported(State) = 0;
    virtual HRESULT STDMETHODCALLTYPE QueryState(State, size_t, const void*, size_t, void*) = 0;
    virtual bool STDMETHODCALLTYPE IsSetStateSupported(State) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetState(State, size_t, const void*, size_t, const void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFactory(REFIID, void**) = 0;
};
struct Adapter1 : Adapter {
    virtual HRESULT STDMETHODCALLTYPE GetPropertyWithInput(Property, size_t, const void*, size_t, void*) = 0;
};

struct SystemModule {
    HMODULE handle = LoadLibraryExW(L"dxcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ~SystemModule() { if (handle) FreeLibrary(handle); }
};

std::string nameOf(Adapter* adapter, UINT index) {
    std::string name = "NPU " + std::to_string(index);
    size_t size = 0;
    if (SUCCEEDED(adapter->GetPropertySize(Property::Description, &size)) && size > 1 && size <= 512) {
        std::string description(size, '\0');
        if (SUCCEEDED(adapter->GetProperty(Property::Description, size, description.data()))) {
            description.resize(std::char_traits<char>::length(description.c_str()));
            if (!description.empty() && description.find_first_of("\r\n\t") == std::string::npos)
                name += " (" + description + ")";
        }
    }
    return name;
}

struct Engine {
    EngineIndex index{};
    accelerator_detail::BusyCounter busy;
    bool timing = false, frequency = false;
};

struct Device {
    std::string name;
    ComPtr<Adapter> adapter;
    std::vector<Engine> engines;
    std::vector<UINT> temperatureSensors;
    bool denied = false;

    void discoverEngines() {
        ComPtr<Adapter1> extended;
        UINT physicalCount = 0;
        const auto status = adapter->GetProperty(Property::PhysicalCount, sizeof physicalCount, &physicalCount);
        denied = status == E_ACCESSDENIED;
        if (FAILED(status) || physicalCount > 16) return;
        const bool temperature = adapter->IsQueryStateSupported(State::TemperatureC);
        const bool timing = adapter->IsQueryStateSupported(State::RunningTimeUs);
        const bool frequency = adapter->IsQueryStateSupported(State::FrequencyHz);
        denied |= adapter->QueryInterface(adapter1Id, &extended) == E_ACCESSDENIED;
        for (UINT p = 0; p < physicalCount; ++p) {
            if (temperature) temperatureSensors.push_back(p);
            if (!extended || !(timing || frequency)) continue;
            UINT count = 0;
            const auto hr = extended->GetPropertyWithInput(Property::EngineCount, sizeof p, &p,
                                                           sizeof count, &count);
            denied |= hr == E_ACCESSDENIED;
            if (FAILED(hr) || count > 64) continue;
            for (UINT i = 0; i < count; ++i)
                engines.push_back({{p, i}, {}, timing, frequency});
        }
    }

    bool query(State state, const auto& input, auto& output) {
        const auto hr = adapter->QueryState(state, sizeof input, &input, sizeof output, &output);
        denied |= hr == E_ACCESSDENIED;
        return hr == S_OK;
    }

    AcceleratorReading sample() {
        AcceleratorReading row{name, "DXCore NPU", {}};
        bool hasTiming = false;
        std::erase_if(temperatureSensors, [&](UINT physical) {
            float celsius = 0;
            if (!query(State::TemperatureC, physical, celsius)) return true;
            if (celsius > 0 && celsius < 200)
                row.temperature = std::max(row.temperature, static_cast<double>(celsius));
            return false;
        });
        // Peak engine load avoids double-counting concurrent engines. Report
        // the highest current clock independently, never the maximum rating.
        for (auto& e : engines) {
            UINT64 us = 0;
            // DXCore requires the complete DXCoreEngineQueryInput even for
            // the all-process state. No process is opened or enumerated.
            if (e.timing) e.timing = query(State::RunningTimeUs, EngineQueryInput{e.index, 0}, us);
            if (e.timing) {
                hasTiming = true;
                row.utilization = std::max(row.utilization, e.busy.update(us, clockUs()));
            }
            Frequency f{};
            if (e.frequency) e.frequency = query(State::FrequencyHz, e.index, f);
            if (e.frequency && f.current > 0)
                row.clockMHz = std::max(row.clockMHz, f.current / 1e6);
        }
        std::erase_if(engines, [](const auto& e) { return !e.timing && !e.frequency; });
        setStatus(row, denied, hasTiming);
        return row;
    }
};

#elif defined(__linux__)
namespace fs = std::filesystem;

// A PCI driver's directory also contains bind, unbind, module, etc.
bool pciDevice(std::string name) {
    if (name.size() != 12 || name[4] != ':' || name[7] != ':' || name[10] != '.') return false;
    name[4] = name[7] = name[10] = '0';
    return name.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

struct Device {
    std::string name;
    fs::path busyPath, clockPath;
    accelerator_detail::BusyCounter busy;
    bool denied = false;

    // Stop polling a missing, denied or malformed attribute independently.
    bool readNumber(fs::path& path, std::uint64_t& value) {
        if (path.empty()) return false;
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        char bytes[32];
        const auto n = fd < 0 ? -1 : read(fd, bytes, sizeof bytes);
        if (n < 0) denied |= errno == EACCES || errno == EPERM;
        if (fd >= 0) close(fd);
        if (n > 0 && n < static_cast<ssize_t>(sizeof bytes)) {
            const char* end = bytes + n - (bytes[n - 1] == '\n');
            const auto result = std::from_chars(bytes, end, value);
            if (result.ec == std::errc{} && result.ptr == end) return true;
        }
        path.clear();
        return false;
    }

    AcceleratorReading sample() {
        AcceleratorReading row{name, "PCI sysfs", {}};
        // Documentation/ABI/testing/sysfs-driver-ivpu. Idle frequency is a
        // sentinel from the driver, not an operating clock measurement.
        std::uint64_t value = 0;
        if (readNumber(busyPath, value)) row.utilization = busy.update(value, clockUs());
        if (readNumber(clockPath, value) && value > 0 && value <= UINT32_MAX)
            row.clockMHz = static_cast<double>(value);
        setStatus(row, denied, !busyPath.empty());
        return row;
    }
};
#endif
} // namespace accelerator_native

using namespace accelerator_native;

struct AcceleratorSampler::Impl {
#if defined(_WIN32)
    SystemModule module; // Keep the DLL loaded until the COM objects are released.
    std::vector<Device> devices;
    AcceleratorReading unavailable{"NPU", "DXCore", "Unavailable"};

    Impl() {
        if (!module.handle) return;
        using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
        auto create = std::bit_cast<CreateFactory>(GetProcAddress(module.handle, "DXCoreCreateAdapterFactory"));
        if (!create) return;
        ComPtr<Factory> factory;
        ComPtr<AdapterList> list;
        HRESULT hr = create(factoryId, &factory);
        if (SUCCEEDED(hr)) hr = factory->CreateAdapterList(1, &npuType, listId, &list);
        if (FAILED(hr)) {
            if (hr == E_ACCESSDENIED) unavailable.status = "Access denied";
            return;
        }
        const auto count = list->GetAdapterCount();
        unavailable.status = count ? "NPU inventory unavailable" : "No NPU exposed";
        for (UINT i = 0; i < count; ++i) {
            ComPtr<Adapter> adapter;
            bool hardware = false;
            hr = list->GetAdapter(i, adapterId, &adapter);
            if (SUCCEEDED(hr)) hr = adapter->GetProperty(Property::IsHardware, sizeof hardware, &hardware);
            if (hr == E_ACCESSDENIED) unavailable.status = "Access denied";
            if (FAILED(hr) || !hardware || !adapter->IsAttributeSupported(npuType)) continue;
            auto& device = devices.emplace_back();
            device.name = nameOf(adapter.Get(), i);
            device.adapter = std::move(adapter);
            device.discoverEngines();
        }
    }
#elif defined(__linux__)
    std::vector<Device> devices;
    AcceleratorReading unavailable{"NPU", "PCI sysfs", "No supported NPU exposed"};

    explicit Impl(const fs::path& pciDrivers = "/sys/bus/pci/drivers") {
        for (const bool intel : {true, false}) {
            const auto root = pciDrivers / (intel ? "intel_vpu" : "amdxdna");
            std::error_code ec;
            for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                const auto& path = it->path();
                if (!pciDevice(path.filename().string())) continue;
                auto& d = devices.emplace_back();
                d.name = (intel ? "Intel NPU " : "AMD XDNA NPU ") + path.filename().string();
                if (intel) {
                    d.busyPath = path / "npu_busy_time_us";
                    d.clockPath = path / "freq/current_freq";
                }
            }
            if (ec == std::errc::permission_denied) unavailable.status = "Access denied";
        }
        std::sort(devices.begin(), devices.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    }
#else
    AcceleratorReading unavailable{"Neural Engine", "System", "Public counters unavailable"};
#endif
};

AcceleratorSampler::AcceleratorSampler() : impl_(std::make_unique<Impl>()) {}
#ifdef __linux__
AcceleratorSampler::AcceleratorSampler(const std::string& drivers) : impl_(std::make_unique<Impl>(drivers)) {}
#endif
AcceleratorSampler::~AcceleratorSampler() = default;

std::vector<AcceleratorReading> AcceleratorSampler::sample() {
    std::vector<AcceleratorReading> result;
#if defined(_WIN32) || defined(__linux__)
    result.reserve(impl_->devices.size());
    for (auto& device : impl_->devices) result.push_back(device.sample());
#endif
    if (result.empty()) result.push_back(impl_->unavailable);
    return result;
}
} // namespace rm
