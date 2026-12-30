/**
 * @file system_info.cpp
 * @brief Cross-platform hardware & OS inventory (Windows, Linux, macOS).
 *
 * - Windows: Registry + RtlGetVersion (accurate Win11), raw SMBIOS RSMB parser
 *   (BIOS, System, Baseboard, Chassis, every physical RAM stick Type 17 — zero WMI,
 *   zero admin!), CPUID ISA features & hypervisor, per-core cache sizes, Displays,
 *   SetupAPI device inventory, elevation & Secure Boot status.
 * - Linux: /etc/os-release, uname, /proc/cpuinfo (features, unique phys cores),
 *   sysfs cache/DMI/DRM displays/PCI/USB, container/hypervisor detection.
 * - macOS: sysctlbyname (OS, build, model, brand, caches, RAM, boottime, hv),
 *   IOKit IOPlatformExpertDevice, CoreGraphics display list.
 */

#include "system_info.h"
#include "../platform.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if RM_PLATFORM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <setupapi.h>
    #include <devguid.h>
    #if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
        #define RM_HAS_X86_CPUID 1
        #ifdef _MSC_VER
            #include <intrin.h>
        #else
            #include <cpuid.h>
        #endif
    #endif
#elif RM_PLATFORM_LINUX
    #include <filesystem>
    #include <fstream>
    #include <pwd.h>
    #include <sys/sysinfo.h>
    #include <sys/utsname.h>
    #include <unistd.h>
    namespace fs = std::filesystem;
#elif RM_PLATFORM_MACOS
    #include <CoreGraphics/CoreGraphics.h>
    #include <IOKit/IOKitLib.h>
    #include <IOKit/ps/IOPowerSources.h>
    #include <IOKit/ps/IOPSKeys.h>
    #include <pwd.h>
    #include <sys/sysctl.h>
    #include <sys/time.h>
    #include <sys/utsname.h>
    #include <unistd.h>
#endif

namespace {

std::string trimStr(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n' || s.back() == '\0'))
        s.pop_back();
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return s.substr(start);
}

#if RM_PLATFORM_WINDOWS

#ifdef RM_HAS_X86_CPUID
void runCpuid(int leaf, int subleaf, int out[4]) {
#ifdef _MSC_VER
    __cpuidex(out, leaf, subleaf);
#else
    unsigned int a = 0, b = 0, c = 0, d = 0;
    __cpuid_count(static_cast<unsigned int>(leaf), static_cast<unsigned int>(subleaf), a, b, c, d);
    out[0] = static_cast<int>(a);
    out[1] = static_cast<int>(b);
    out[2] = static_cast<int>(c);
    out[3] = static_cast<int>(d);
#endif
}
#endif

// ---- Bounds-checked raw SMBIOS (RSMB) binary parser (zero WMI, zero admin!) ----
struct RawSmbiosHeader {
    uint8_t  used20CallingMethod;
    uint8_t  smbiosMajorVersion;
    uint8_t  smbiosMinorVersion;
    uint8_t  dmiRevision;
    uint32_t length;
};

std::string readSmbiosString(const uint8_t* structStart, const uint8_t* tableEnd,
                             uint8_t structLen, uint8_t strIdx) {
    if (strIdx == 0) return {};
    const uint8_t* p = structStart + structLen;
    uint8_t curIdx = 1;
    while (p < tableEnd && *p != 0) {
        const uint8_t* sStart = p;
        while (p < tableEnd && *p != 0) ++p;
        if (curIdx == strIdx) {
            return trimStr(std::string(reinterpret_cast<const char*>(sStart),
                                       static_cast<size_t>(p - sStart)));
        }
        ++curIdx;
        if (p < tableEnd) ++p; // skip NUL terminator
    }
    return {};
}

const uint8_t* advanceSmbiosStruct(const uint8_t* p, const uint8_t* tableEnd, uint8_t structLen) {
    p += structLen;
    if (p >= tableEnd) return tableEnd;
    if (*p == 0 && (p + 1) < tableEnd && *(p + 1) == 0) {
        return p + 2;
    }
    while (p + 1 < tableEnd) {
        if (*p == 0 && *(p + 1) == 0) return p + 2;
        ++p;
    }
    return tableEnd;
}

const char* smbiosChassisToString(uint8_t code) {
    switch (code & 0x7F) {
        case 3:  case 4:  case 5:  case 6:  case 7:  return "Desktop";
        case 8:  case 9:  case 10: case 14: case 31: case 32: return "Laptop";
        case 13: return "All-in-One";
        case 17: case 23: case 28: case 29: return "Server";
        case 30: return "Tablet";
        case 35: return "Mini PC";
        default: return "Desktop";
    }
}

const char* smbiosMemTypeToString(uint8_t code) {
    switch (code) {
        case 0x12: return "DDR";
        case 0x13: return "DDR2";
        case 0x18: return "DDR3";
        case 0x1A: return "DDR4";
        case 0x1B: return "LPDDR";
        case 0x1C: return "LPDDR2";
        case 0x1D: return "LPDDR3";
        case 0x1E: return "LPDDR4";
        case 0x22: return "DDR5";
        case 0x23: return "LPDDR5";
        default:   return "RAM";
    }
}

const char* smbiosFormFactorToString(uint8_t code) {
    switch (code) {
        case 0x09: return "DIMM";
        case 0x0D: return "SODIMM";
        case 0x0C: return "Row of Chips (Soldered)";
        case 0x0F: return "FB-DIMM";
        default:   return "Module";
    }
}

void parseWindowsSmbios(SystemInfoSnapshot& data) {
    const DWORD sig = ('R' << 24) | ('S' << 16) | ('M' << 8) | 'B';
    UINT reqSize = GetSystemFirmwareTable(sig, 0, nullptr, 0);
    if (reqSize <= sizeof(RawSmbiosHeader) || reqSize > 4 * 1024 * 1024) return;

    std::vector<uint8_t> buf(reqSize, 0);
    if (GetSystemFirmwareTable(sig, 0, buf.data(), reqSize) != reqSize) return;

    auto* hdr = reinterpret_cast<const RawSmbiosHeader*>(buf.data());
    const uint8_t* p   = buf.data() + sizeof(RawSmbiosHeader);
    const uint8_t* end = buf.data() + std::min<size_t>(reqSize, sizeof(RawSmbiosHeader) + hdr->length);

    while (p + 4 <= end) {
        uint8_t type = p[0];
        uint8_t len  = p[1];
        if (len < 4 || p + len > end) break;
        if (type == 127) break; // End-of-table

        switch (type) {
            case 0: // BIOS Information
                if (len >= 0x09) {
                    data.biosVendor  = readSmbiosString(p, end, len, p[0x04]);
                    data.biosVersion = readSmbiosString(p, end, len, p[0x05]);
                    data.biosDate    = readSmbiosString(p, end, len, p[0x08]);
                }
                break;
            case 1: // System Information
                if (len >= 0x08) {
                    data.systemVendor = readSmbiosString(p, end, len, p[0x04]);
                    data.systemModel  = readSmbiosString(p, end, len, p[0x05]);
                }
                break;
            case 2: // Baseboard (Motherboard)
                if (len >= 0x08) {
                    data.motherboardVendor = readSmbiosString(p, end, len, p[0x04]);
                    data.motherboardModel  = readSmbiosString(p, end, len, p[0x05]);
                }
                break;
            case 3: // System Enclosure / Chassis
                if (len >= 0x06) {
                    data.chassisType = smbiosChassisToString(p[0x05]);
                }
                break;
            case 17: // Memory Device (RAM stick)
                if (len >= 0x17) {
                    uint16_t sizeField = 0;
                    std::memcpy(&sizeField, p + 0x0C, sizeof(uint16_t));

                    MemoryModuleInfo mod;
                    mod.formFactor = smbiosFormFactorToString(p[0x0E]);
                    mod.slot       = readSmbiosString(p, end, len, p[0x10]);
                    mod.type       = smbiosMemTypeToString(p[0x12]);

                    if (sizeField == 0) {
                        mod.capacityBytes = 0; // empty slot
                    } else if (sizeField == 0x7FFF && len >= 0x20) {
                        uint32_t extMb = 0;
                        std::memcpy(&extMb, p + 0x1C, sizeof(uint32_t));
                        mod.capacityBytes = static_cast<uint64_t>(extMb & 0x7FFFFFFFU) * 1024ULL * 1024ULL;
                    } else if (sizeField != 0xFFFF) {
                        bool isKB = (sizeField & 0x8000U) != 0;
                        uint64_t raw = static_cast<uint64_t>(sizeField & 0x7FFFU);
                        mod.capacityBytes = isKB ? (raw * 1024ULL) : (raw * 1024ULL * 1024ULL);
                    }

                    uint16_t speed = 0;
                    std::memcpy(&speed, p + 0x15, sizeof(uint16_t));
                    if (len >= 0x22) {
                        uint16_t cfgSpeed = 0;
                        std::memcpy(&cfgSpeed, p + 0x20, sizeof(uint16_t));
                        if (cfgSpeed > 0 && cfgSpeed != 0xFFFF) speed = cfgSpeed;
                    }
                    if (speed != 0xFFFF) mod.speedMTs = speed;

                    if (len >= 0x1B) {
                        mod.manufacturer = readSmbiosString(p, end, len, p[0x17]);
                        mod.partNumber   = readSmbiosString(p, end, len, p[0x1A]);
                    }

                    if (!mod.slot.empty() || mod.capacityBytes > 0) {
                        data.memoryModules.push_back(std::move(mod));
                    }
                }
                break;
            default:
                break;
        }

        p = advanceSmbiosStruct(p, end, len);
    }
}

void enumerateWindowsDisplays(std::vector<DisplayInfo>& out) {
    struct EnumCtx { std::vector<DisplayInfo>* list; };
    EnumCtx ctx{&out};

    auto cb = [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lParam);
        MONITORINFOEXA mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoA(hMon, &mi)) {
            DisplayInfo di;
            di.name      = mi.szDevice;
            di.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

            DEVMODEA dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsExA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0)) {
                di.widthPx   = static_cast<int>(dm.dmPelsWidth);
                di.heightPx  = static_cast<int>(dm.dmPelsHeight);
                di.refreshHz = static_cast<int>(dm.dmDisplayFrequency);
            } else {
                di.widthPx  = mi.rcMonitor.right  - mi.rcMonitor.left;
                di.heightPx = mi.rcMonitor.bottom - mi.rcMonitor.top;
            }
            c->list->push_back(std::move(di));
        }
        return TRUE;
    };

    EnumDisplayMonitors(nullptr, nullptr, cb, reinterpret_cast<LPARAM>(&ctx));
}

void enumerateWindowsDevices(std::vector<HardwareDeviceInfo>& out) {
    struct ClassSpec { const GUID* guid; const char* category; };
    ClassSpec specs[] = {
        {&GUID_DEVCLASS_DISPLAY,   "Display"},
        {&GUID_DEVCLASS_NET,       "Network"},
        {&GUID_DEVCLASS_DISKDRIVE, "Storage"},
        {&GUID_DEVCLASS_MEDIA,     "Audio"},
        {&GUID_DEVCLASS_USB,       "USB"},
    };

    for (const auto& sp : specs) {
        HDEVINFO hDev = SetupDiGetClassDevsA(sp.guid, nullptr, nullptr, DIGCF_PRESENT);
        if (hDev == INVALID_HANDLE_VALUE) continue;

        SP_DEVINFO_DATA devData{};
        devData.cbSize = sizeof(devData);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(hDev, idx, &devData) && out.size() < 120; ++idx) {
            auto readProp = [&](DWORD prop) -> std::string {
                char buf[256]{};
                DWORD regType = 0, reqSz = 0;
                if (SetupDiGetDeviceRegistryPropertyA(
                        hDev, &devData, prop, &regType,
                        reinterpret_cast<PBYTE>(buf), sizeof(buf) - 1, &reqSz) &&
                    (regType == REG_SZ || regType == REG_EXPAND_SZ)) {
                    return trimStr(buf);
                }
                return {};
            };

            std::string name = readProp(SPDRP_FRIENDLYNAME);
            if (name.empty()) name = readProp(SPDRP_DEVICEDESC);
            if (name.empty()) continue;

            // Skip noisy WAN Miniports & generic root hubs in summary
            if (name.find("WAN Miniport") != std::string::npos) continue;

            HardwareDeviceInfo hdi;
            hdi.category = sp.category;
            hdi.name     = std::move(name);
            hdi.vendor   = readProp(SPDRP_MFG);
            hdi.driver   = readProp(SPDRP_SERVICE);
            out.push_back(std::move(hdi));
        }
        SetupDiDestroyDeviceInfoList(hDev);
    }
}

#endif // RM_PLATFORM_WINDOWS

#if RM_PLATFORM_LINUX
std::string readTextFileFirstLine(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return {};
    std::string line;
    std::getline(f, line);
    return trimStr(line);
}
#endif

} // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

SystemInfo::SystemInfo() {
    queryStatic();
    queryDynamic();
}

void SystemInfo::update() {
    queryDynamic();
}

void SystemInfo::setGpuModel(const std::string& model) {
    if (model.empty()) return;
    std::lock_guard<std::mutex> lock(mtx_);
    data_.gpuModel = model;
}

SystemInfoSnapshot SystemInfo::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return data_;
}

// ---------------------------------------------------------------------------
// queryStatic()
// ---------------------------------------------------------------------------

void SystemInfo::queryStatic() {
    std::lock_guard<std::mutex> lock(mtx_);
    data_.platform       = rm::platformName();
    data_.virtualization = "None";

#if RM_PLATFORM_WINDOWS

    // 1. Real kernel build via ntdll!RtlGetVersion (immune to GetVersionEx shim)
    DWORD buildNumber = 0;
    {
        using RtlGetVersionPtr = LONG (WINAPI*)(OSVERSIONINFOEXA*);
        HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
        if (hNtdll) {
            auto pRtlGetVersion = reinterpret_cast<RtlGetVersionPtr>(
                reinterpret_cast<void*>(GetProcAddress(hNtdll, "RtlGetVersion")));
            if (pRtlGetVersion) {
                OSVERSIONINFOEXA osvi{};
                osvi.dwOSVersionInfoSize = sizeof(osvi);
                if (pRtlGetVersion(&osvi) == 0) {
                    buildNumber = osvi.dwBuildNumber;
                    data_.kernelVersion = std::to_string(osvi.dwMajorVersion) + "." +
                                          std::to_string(osvi.dwMinorVersion) + "." +
                                          std::to_string(osvi.dwBuildNumber);
                }
            }
        }
    }

    // 2. OS Name & Version from Registry (correctly upgrades "Windows 10" -> "Windows 11" on build >= 22000)
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            auto regStr = [&](const char* valName) -> std::string {
                char buf[256]{};
                DWORD len = sizeof(buf), type = 0;
                if (RegQueryValueExA(hKey, valName, nullptr, &type,
                                     reinterpret_cast<LPBYTE>(buf), &len) == ERROR_SUCCESS &&
                    type == REG_SZ) {
                    return trimStr(buf);
                }
                return {};
            };

            std::string prod = regStr("ProductName");
            if (buildNumber >= 22000) {
                auto pos = prod.find("Windows 10");
                if (pos != std::string::npos) prod.replace(pos, 10, "Windows 11");
            }
            data_.osName = prod.empty() ? "Windows" : prod;

            std::string disp = regStr("DisplayVersion");
            std::string bld  = regStr("CurrentBuildNumber");
            if (!disp.empty() && !bld.empty())
                data_.osVersion = disp + " (Build " + bld + ")";
            else if (!disp.empty())
                data_.osVersion = disp;
            else if (!bld.empty())
                data_.osVersion = "Build " + bld;

            RegCloseKey(hKey);
        } else {
            data_.osName = "Windows";
        }
    }

    // 3. Hostname & Username
    {
        char buf[MAX_COMPUTERNAME_LENGTH + 1]{};
        DWORD len = sizeof(buf);
        if (GetComputerNameA(buf, &len)) data_.hostname.assign(buf, len);

        char ubuf[256]{};
        DWORD ulen = sizeof(ubuf);
        if (GetUserNameA(ubuf, &ulen) && ulen > 1) data_.username.assign(ubuf, ulen - 1);
    }

    // 4. Architecture
    {
        SYSTEM_INFO si{};
        GetNativeSystemInfo(&si);
        switch (si.wProcessorArchitecture) {
            case PROCESSOR_ARCHITECTURE_AMD64: data_.arch = "x86_64";  break;
            case PROCESSOR_ARCHITECTURE_ARM64: data_.arch = "ARM64";   break;
            case PROCESSOR_ARCHITECTURE_INTEL: data_.arch = "x86";     break;
            case PROCESSOR_ARCHITECTURE_ARM:   data_.arch = "ARM";     break;
            default:                           data_.arch = "Unknown"; break;
        }
    }

    // 5. CPU Vendor, Model, ISA Features & Hypervisor via CPUID
#ifdef RM_HAS_X86_CPUID
    {
        int regs[4]{};
        runCpuid(0, 0, regs);
        char vendor[13]{};
        std::memcpy(vendor + 0, &regs[1], 4);
        std::memcpy(vendor + 4, &regs[3], 4);
        std::memcpy(vendor + 8, &regs[2], 4);
        data_.cpuVendor = trimStr(vendor);

        int maxLeaf = regs[0];
        std::vector<std::string> feats;
        if (maxLeaf >= 1) {
            int l1[4]{};
            runCpuid(1, 0, l1);
            if (l1[2] & (1 << 19)) feats.push_back("SSE4.1");
            if (l1[2] & (1 << 20)) feats.push_back("SSE4.2");
            if (l1[2] & (1 << 25)) feats.push_back("AES-NI");
            if (l1[2] & (1 << 28)) feats.push_back("AVX");
            if (l1[2] & (1 << 12)) feats.push_back("FMA");

            // Hypervisor present bit (ECX bit 31)
            if (l1[2] & (1u << 31)) {
                int hv[4]{};
                runCpuid(0x40000000, 0, hv);
                char hvSig[13]{};
                std::memcpy(hvSig + 0, &hv[1], 4);
                std::memcpy(hvSig + 4, &hv[2], 4);
                std::memcpy(hvSig + 8, &hv[3], 4);
                std::string sig(hvSig);
                if      (sig == "Microsoft Hv") data_.virtualization = "Hyper-V / VBS";
                else if (sig == "VMwareVMware") data_.virtualization = "VMware";
                else if (sig == "KVMKVMKVM")    data_.virtualization = "KVM";
                else if (sig == "VBoxVBoxVBox") data_.virtualization = "VirtualBox";
                else if (sig == "TCGTCGTCGTCG") data_.virtualization = "QEMU";
                else if (sig == "XenVMMXenVMM") data_.virtualization = "Xen";
                else if (!sig.empty())          data_.virtualization = sig;
                else                            data_.virtualization = "Hypervisor";
            }
        }
        if (maxLeaf >= 7) {
            int l7[4]{};
            runCpuid(7, 0, l7);
            if (l7[1] & (1 << 5))  feats.push_back("AVX2");
            if (l7[1] & (1 << 16)) feats.push_back("AVX-512F");
            if (l7[1] & (1 << 29)) feats.push_back("SHA");
        }
        for (size_t i = 0; i < feats.size(); ++i) {
            if (i > 0) data_.cpuFeatures += ", ";
            data_.cpuFeatures += feats[i];
        }

        int ext[4]{};
        runCpuid(static_cast<int>(0x80000000U), 0, ext);
        if (static_cast<unsigned int>(ext[0]) >= 0x80000004U) {
            char brand[49]{};
            for (unsigned int leaf = 0x80000002U; leaf <= 0x80000004U; ++leaf) {
                runCpuid(static_cast<int>(leaf), 0, ext);
                std::memcpy(brand + (leaf - 0x80000002U) * 16, ext, 16);
            }
            data_.cpuModel = trimStr(brand);
        }
    }
#endif
    if (data_.cpuModel.empty()) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            char buf[256]{};
            DWORD len = sizeof(buf), type = 0;
            if (RegQueryValueExA(hKey, "ProcessorNameString", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(buf), &len) == ERROR_SUCCESS &&
                type == REG_SZ) {
                data_.cpuModel = trimStr(buf);
            }
            RegCloseKey(hKey);
        }
    }

    // 6. Cores & accurate per-core L1i/L1d/L2 + shared L3 cache sizes
    {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        data_.cpuLogicalCores = static_cast<int>(si.dwNumberOfProcessors);

        DWORD len = 0;
        GetLogicalProcessorInformation(nullptr, &len);
        if (len > 0) {
            std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> buf(
                len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
            if (GetLogicalProcessorInformation(buf.data(), &len)) {
                int phys = 0;
                uint32_t maxL1d = 0, maxL1i = 0, maxL1u = 0, maxL2 = 0, totalL3 = 0;
                for (const auto& entry : buf) {
                    if (entry.Relationship == RelationProcessorCore) {
                        ++phys;
                    } else if (entry.Relationship == RelationCache) {
                        uint32_t kb = entry.Cache.Size / 1024;
                        if (entry.Cache.Level == 1) {
                            if (entry.Cache.Type == CacheData)             maxL1d = std::max(maxL1d, kb);
                            else if (entry.Cache.Type == CacheInstruction) maxL1i = std::max(maxL1i, kb);
                            else                                           maxL1u = std::max(maxL1u, kb);
                        } else if (entry.Cache.Level == 2) {
                            maxL2 = std::max(maxL2, kb);
                        } else if (entry.Cache.Level == 3) {
                            totalL3 += kb;
                        }
                    }
                }
                data_.cpuPhysicalCores = phys > 0 ? phys : data_.cpuLogicalCores;
                data_.l1DataCacheKB    = maxL1d;
                data_.l1InstCacheKB    = maxL1i;
                data_.l1CacheKB        = (maxL1d + maxL1i > 0) ? (maxL1d + maxL1i) : maxL1u;
                data_.l2CacheKB        = maxL2;
                data_.l3CacheKB        = totalL3;
            }
        }
        if (data_.cpuPhysicalCores <= 0)
            data_.cpuPhysicalCores = std::max(1, data_.cpuLogicalCores / 2);
    }

    // 7. Total RAM
    {
        MEMORYSTATUSEX memStat{};
        memStat.dwLength = sizeof(memStat);
        if (GlobalMemoryStatusEx(&memStat)) data_.totalRAM = memStat.ullTotalPhys;
    }

    // 8. Raw SMBIOS firmware table (BIOS, System, Motherboard, Chassis, ALL RAM sticks!)
    parseWindowsSmbios(data_);

    // Fallback BIOS / Motherboard from Registry if SMBIOS didn't populate
    if (data_.biosVersion.empty() || data_.motherboardModel.empty()) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "HARDWARE\\DESCRIPTION\\System\\BIOS",
                          0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            auto regStr = [&](const char* valName) -> std::string {
                char buf[256]{};
                DWORD len = sizeof(buf), type = 0;
                if (RegQueryValueExA(hKey, valName, nullptr, &type,
                                     reinterpret_cast<LPBYTE>(buf), &len) == ERROR_SUCCESS &&
                    type == REG_SZ) return trimStr(buf);
                return {};
            };
            if (data_.biosVendor.empty())        data_.biosVendor        = regStr("BIOSVendor");
            if (data_.biosVersion.empty())       data_.biosVersion       = regStr("BIOSVersion");
            if (data_.biosDate.empty())          data_.biosDate          = regStr("BIOSReleaseDate");
            if (data_.motherboardVendor.empty()) data_.motherboardVendor = regStr("BaseBoardManufacturer");
            if (data_.motherboardModel.empty())  data_.motherboardModel  = regStr("BaseBoardProduct");
            if (data_.systemVendor.empty())      data_.systemVendor      = regStr("SystemManufacturer");
            if (data_.systemModel.empty())       data_.systemModel       = regStr("SystemProductName");
            RegCloseKey(hKey);
        }
    }

    // 9. Elevation & Secure Boot status
    {
        HANDLE hTok = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) {
            TOKEN_ELEVATION elev{};
            DWORD ret = 0;
            if (GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &ret))
                data_.isElevated = (elev.TokenIsElevated != 0);
            CloseHandle(hTok);
        }

        HKEY hSb = nullptr;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                          "SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\State",
                          0, KEY_READ, &hSb) == ERROR_SUCCESS) {
            DWORD val = 0, len = sizeof(val), type = 0;
            if (RegQueryValueExA(hSb, "UEFISecureBootEnabled", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(&val), &len) == ERROR_SUCCESS &&
                type == REG_DWORD) {
                data_.secureBoot = (val != 0) ? 1 : 0;
            }
            RegCloseKey(hSb);
        }
    }

    // 10. Displays & SetupAPI hardware device inventory
    enumerateWindowsDisplays(data_.displays);
    enumerateWindowsDevices(data_.devices);

#elif RM_PLATFORM_LINUX

    // 1. OS Name & Version (/etc/os-release — distro-agnostic!)
    {
        std::ifstream f("/etc/os-release");
        std::string line;
        while (std::getline(f, line)) {
            auto stripQuotes = [](std::string v) {
                v = trimStr(v);
                if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
                    v = v.substr(1, v.size() - 2);
                return v;
            };
            if (line.compare(0, 12, "PRETTY_NAME=") == 0)
                data_.osName = stripQuotes(line.substr(12));
            else if (line.compare(0, 11, "VERSION_ID=") == 0)
                data_.osVersion = stripQuotes(line.substr(11));
        }
        if (data_.osName.empty()) data_.osName = "Linux";
    }

    // 2. Kernel, Hostname, Arch, User, Elevation
    {
        struct utsname un{};
        if (uname(&un) == 0) {
            data_.kernelVersion = std::string(un.sysname) + " " + un.release;
            data_.hostname      = un.nodename;
            data_.arch          = un.machine;
        }
        data_.isElevated = (geteuid() == 0);
        struct passwd pwd{};
        struct passwd* res = nullptr;
        char buf[1024]{};
        if (getpwuid_r(getuid(), &pwd, buf, sizeof(buf), &res) == 0 && res && res->pw_name) {
            data_.username = res->pw_name;
        }
    }

    // 3. CPU Model, Vendor, ISA Features, Physical/Logical Cores
    {
        data_.cpuLogicalCores = std::max(1, static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)));
        std::set<std::string> uniqueCores;
        std::ifstream f("/proc/cpuinfo");
        std::string line, physId, coreId;
        bool hasHypervisorFlag = false;
        while (std::getline(f, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key = trimStr(line.substr(0, colon));
            std::string val = trimStr(line.substr(colon + 1));

            if (key == "model name" && data_.cpuModel.empty()) {
                data_.cpuModel = val;
            } else if (key == "vendor_id" && data_.cpuVendor.empty()) {
                data_.cpuVendor = val;
            } else if ((key == "flags" || key == "Features") && data_.cpuFeatures.empty()) {
                std::istringstream fs(val);
                std::string tok;
                std::vector<std::string> interesting;
                while (fs >> tok) {
                    if (tok == "sse4_2" || tok == "avx" || tok == "avx2" || tok == "avx512f" ||
                        tok == "aes" || tok == "fma" || tok == "sha_ni" || tok == "asimd" || tok == "sve")
                        interesting.push_back(tok);
                    if (tok == "hypervisor") hasHypervisorFlag = true;
                }
                for (size_t i = 0; i < interesting.size(); ++i) {
                    if (i > 0) data_.cpuFeatures += ", ";
                    data_.cpuFeatures += interesting[i];
                }
            } else if (key == "physical id") {
                physId = val;
            } else if (key == "core id") {
                coreId = val;
                uniqueCores.insert(physId + ":" + coreId);
            }
        }
        data_.cpuPhysicalCores = uniqueCores.empty()
                               ? data_.cpuLogicalCores
                               : static_cast<int>(uniqueCores.size());

        // Virtualization / Container detection
        if (fs::exists("/.dockerenv")) {
            data_.virtualization = "Docker Container";
        } else if (hasHypervisorFlag) {
            std::string prod = readTextFileFirstLine("/sys/class/dmi/id/product_name");
            data_.virtualization = prod.empty() ? "Hypervisor" : ("VM (" + prod + ")");
        }
    }

    // 4. Cache sizes from cpu0 sysfs (per-core L1i/L1d/L2 + shared L3)
    {
        for (int idx = 0; idx < 10; ++idx) {
            std::string base = "/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(idx);
            std::string lvlStr  = readTextFileFirstLine(base + "/level");
            std::string sizeStr = readTextFileFirstLine(base + "/size");
            std::string typeStr = readTextFileFirstLine(base + "/type");
            if (lvlStr.empty() || sizeStr.empty()) break;

            int level = 0;
            uint32_t sizeKB = 0;
            try {
                level = std::stoi(lvlStr);
                char suffix = sizeStr.back();
                if (suffix == 'K' || suffix == 'k')
                    sizeKB = static_cast<uint32_t>(std::stoul(sizeStr.substr(0, sizeStr.size() - 1)));
                else if (suffix == 'M' || suffix == 'm')
                    sizeKB = static_cast<uint32_t>(std::stoul(sizeStr.substr(0, sizeStr.size() - 1))) * 1024U;
                else
                    sizeKB = static_cast<uint32_t>(std::stoul(sizeStr)) / 1024U;
            } catch (...) { continue; }

            if (level == 1) {
                if (typeStr == "Data")        data_.l1DataCacheKB = sizeKB;
                else if (typeStr == "Instruction") data_.l1InstCacheKB = sizeKB;
                data_.l1CacheKB += sizeKB;
            } else if (level == 2) {
                data_.l2CacheKB = sizeKB;
            } else if (level == 3) {
                data_.l3CacheKB = sizeKB;
            }
        }
    }

    // 5. DMI Motherboard / BIOS / System / Chassis
    data_.systemVendor      = readTextFileFirstLine("/sys/class/dmi/id/sys_vendor");
    data_.systemModel       = readTextFileFirstLine("/sys/class/dmi/id/product_name");
    data_.motherboardVendor = readTextFileFirstLine("/sys/class/dmi/id/board_vendor");
    data_.motherboardModel  = readTextFileFirstLine("/sys/class/dmi/id/board_name");
    data_.biosVendor        = readTextFileFirstLine("/sys/class/dmi/id/bios_vendor");
    data_.biosVersion       = readTextFileFirstLine("/sys/class/dmi/id/bios_version");
    data_.biosDate          = readTextFileFirstLine("/sys/class/dmi/id/bios_date");
    {
        std::string ct = readTextFileFirstLine("/sys/class/dmi/id/chassis_type");
        if (!ct.empty()) {
            try {
                int c = std::stoi(ct);
                if (c == 8 || c == 9 || c == 10 || c == 14 || c == 31) data_.chassisType = "Laptop";
                else if (c == 17 || c == 23)                           data_.chassisType = "Server";
                else                                                   data_.chassisType = "Desktop";
            } catch (...) {}
        }
    }

    // 6. Total RAM
    {
        struct sysinfo si{};
        if (sysinfo(&si) == 0) {
            data_.totalRAM = static_cast<uint64_t>(si.totalram) * static_cast<uint64_t>(si.mem_unit);
        }
    }

    // 7. Connected DRM Displays
    try {
        for (const auto& entry : fs::directory_iterator("/sys/class/drm")) {
            std::string fname = entry.path().filename().string();
            if (fname.find('-') == std::string::npos) continue;
            if (readTextFileFirstLine(entry.path().string() + "/status") != "connected") continue;
            std::string mode = readTextFileFirstLine(entry.path().string() + "/modes");
            DisplayInfo di;
            di.name = fname;
            auto xPos = mode.find('x');
            if (xPos != std::string::npos) {
                try {
                    di.widthPx  = std::stoi(mode.substr(0, xPos));
                    di.heightPx = std::stoi(mode.substr(xPos + 1));
                } catch (...) {}
            }
            di.isPrimary = data_.displays.empty();
            data_.displays.push_back(std::move(di));
        }
    } catch (...) {}

    // 8. USB & PCI Hardware Inventory
    try {
        for (const auto& entry : fs::directory_iterator("/sys/bus/usb/devices")) {
            std::string prod = readTextFileFirstLine(entry.path().string() + "/product");
            if (prod.empty()) continue;
            HardwareDeviceInfo hdi;
            hdi.category = "USB";
            hdi.name     = prod;
            hdi.vendor   = readTextFileFirstLine(entry.path().string() + "/manufacturer");
            hdi.driver   = entry.path().filename().string();
            data_.devices.push_back(std::move(hdi));
            if (data_.devices.size() >= 80) break;
        }
    } catch (...) {}

    // PCI identifiers remain local. A device ID is not a marketing name.
    try {
        size_t count=0;
        for (const auto& entry : fs::directory_iterator("/sys/bus/pci/devices")) {
            const auto dir=entry.path();
            HardwareDeviceInfo pci;
            pci.category="PCI";
            pci.vendor=readTextFileFirstLine((dir/"vendor").string());
            pci.name=readTextFileFirstLine((dir/"device").string());
            if (pci.name.empty()) continue;
            std::error_code ec;
            auto driver=fs::read_symlink(dir/"driver",ec);
            if (!ec) pci.driver=driver.filename().string();
            data_.devices.push_back(std::move(pci));
            if (++count==256) break;
        }
    } catch (const fs::filesystem_error&) {}

#elif RM_PLATFORM_MACOS

    auto sysctlStr = [](const char* name) -> std::string {
        size_t len = 0;
        if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
        std::string s(len, '\0');
        if (sysctlbyname(name, s.data(), &len, nullptr, 0) != 0) return {};
        return trimStr(s);
    };
    auto sysctlU64 = [](const char* name) -> uint64_t {
        uint64_t val = 0;
        size_t len = sizeof(val);
        if (sysctlbyname(name, &val, &len, nullptr, 0) == 0) return val;
        uint32_t val32 = 0;
        len = sizeof(val32);
        if (sysctlbyname(name, &val32, &len, nullptr, 0) == 0) return val32;
        return 0;
    };

    data_.osName      = "macOS";
    std::string ver   = sysctlStr("kern.osproductversion");
    std::string build = sysctlStr("kern.osversion");
    data_.osVersion   = build.empty() ? ver : (ver + " (" + build + ")");

    struct utsname un{};
    if (uname(&un) == 0) {
        data_.kernelVersion = std::string(un.sysname) + " " + un.release;
        data_.hostname      = un.nodename;
        data_.arch          = un.machine;
    }

    data_.isElevated = (geteuid() == 0);
    {
        struct passwd pwd{};
        struct passwd* res = nullptr;
        char buf[1024]{};
        if (getpwuid_r(getuid(), &pwd, buf, sizeof(buf), &res) == 0 && res && res->pw_name)
            data_.username = res->pw_name;
    }

    data_.systemVendor      = "Apple Inc.";
    data_.systemModel       = sysctlStr("hw.model");
    data_.motherboardVendor = "Apple Inc.";
    data_.motherboardModel  = data_.systemModel;
    data_.chassisType       = (data_.systemModel.find("Book") != std::string::npos) ? "Laptop" : "Desktop";

    // Unified MacNN,N model IDs no longer encode the form factor.
    if (auto info=IOPSCopyPowerSourcesInfo()) {
        if (auto sources=IOPSCopyPowerSourcesList(info)) {
            for (CFIndex i=0;i<CFArrayGetCount(sources);++i) {
                auto desc=IOPSGetPowerSourceDescription(info,CFArrayGetValueAtIndex(sources,i));
                auto type=desc ? CFDictionaryGetValue(desc,CFSTR(kIOPSTypeKey)) : nullptr;
                if (type && CFEqual(type,CFSTR(kIOPSInternalBatteryType))) data_.chassisType="Laptop";
            }
            CFRelease(sources);
        }
        CFRelease(info);
    }
    data_.cpuModel = sysctlStr("machdep.cpu.brand_string");
    if (data_.cpuModel.empty()) data_.cpuModel = "Apple Silicon";
    data_.cpuVendor = sysctlStr("machdep.cpu.vendor");
    if (data_.cpuVendor.empty()) data_.cpuVendor = "Apple";
    data_.cpuFeatures      = sysctlStr("machdep.cpu.features");
    data_.cpuPhysicalCores = static_cast<int>(sysctlU64("hw.physicalcpu"));
    data_.cpuLogicalCores  = static_cast<int>(sysctlU64("hw.logicalcpu"));
    data_.l1InstCacheKB    = static_cast<uint32_t>(sysctlU64("hw.l1icachesize") / 1024ULL);
    data_.l1DataCacheKB    = static_cast<uint32_t>(sysctlU64("hw.l1dcachesize") / 1024ULL);
    data_.l1CacheKB        = data_.l1InstCacheKB + data_.l1DataCacheKB;
    data_.l2CacheKB        = static_cast<uint32_t>(sysctlU64("hw.l2cachesize") / 1024ULL);
    data_.l3CacheKB        = static_cast<uint32_t>(sysctlU64("hw.l3cachesize") / 1024ULL);
    data_.totalRAM         = sysctlU64("hw.memsize");

    if (sysctlU64("kern.hv_vmm_present") != 0)
        data_.virtualization = "macOS Virtual Machine";

    // Connected Displays via CoreGraphics
    uint32_t dispCount = 0;
    CGDirectDisplayID displays[16]{};
    if (CGGetActiveDisplayList(16, displays, &dispCount) == kCGErrorSuccess) {
        CGDirectDisplayID mainId = CGMainDisplayID();
        for (uint32_t i = 0; i < dispCount; ++i) {
            DisplayInfo di;
            di.name      = "Display " + std::to_string(i + 1);
            di.isPrimary = (displays[i] == mainId);
            if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displays[i])) {
                di.widthPx   = static_cast<int>(CGDisplayModeGetPixelWidth(mode));
                di.heightPx  = static_cast<int>(CGDisplayModeGetPixelHeight(mode));
                di.refreshHz = static_cast<int>(CGDisplayModeGetRefreshRate(mode));
                CGDisplayModeRelease(mode);
            } else {
                di.widthPx  = static_cast<int>(CGDisplayPixelsWide(displays[i]));
                di.heightPx = static_cast<int>(CGDisplayPixelsHigh(displays[i]));
            }
            data_.displays.push_back(std::move(di));
        }
    }

#endif
}

// ---------------------------------------------------------------------------
// queryDynamic()
// ---------------------------------------------------------------------------

void SystemInfo::queryDynamic() {
    std::lock_guard<std::mutex> lock(mtx_);

    auto nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();

#if RM_PLATFORM_WINDOWS
    data_.uptimeSeconds = static_cast<uint64_t>(GetTickCount64() / 1000ULL);
    data_.bootTimeEpoch = nowSec - static_cast<int64_t>(data_.uptimeSeconds);

#elif RM_PLATFORM_LINUX
    struct sysinfo si{};
    if (sysinfo(&si) == 0) {
        data_.uptimeSeconds = static_cast<uint64_t>(si.uptime);
        data_.bootTimeEpoch = nowSec - static_cast<int64_t>(data_.uptimeSeconds);
    }

#elif RM_PLATFORM_MACOS
    struct timeval boottime{};
    size_t len = sizeof(boottime);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boottime, &len, nullptr, 0) == 0 && boottime.tv_sec > 0) {
        data_.bootTimeEpoch = static_cast<int64_t>(boottime.tv_sec);
        data_.uptimeSeconds = (nowSec > data_.bootTimeEpoch)
                              ? static_cast<uint64_t>(nowSec - data_.bootTimeEpoch) : 0;
    }
#endif
}
