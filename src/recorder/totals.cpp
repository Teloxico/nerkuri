#include "totals.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <bit>
#include <atomic>
#include <cmath>
#include <stdexcept>
#include <vector>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include "../core/cpu/windows_ticks.h"
#elif defined(__linux__)
#include <cerrno>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <mach/mach.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/route.h>
#include <cerrno>
#include <cstring>
#include <vector>
#endif

namespace rm::recorder {
void Breakdown::set(Metric key, uint64_t value) {
    auto i = static_cast<unsigned>(key);
    if (i>=values.size() || details[i].floating) throw std::logic_error("invalid counter type");
    values[i] = value;
    present |= uint64_t{1} << i;
}
void Breakdown::rate(Metric key, double value) {
    auto i = static_cast<unsigned>(key);
    if (i>=values.size() || !details[i].floating) throw std::logic_error("invalid rate type");
    if (!std::isfinite(value) || value<0) return;
    values[i] = std::bit_cast<uint64_t>(value);
    present |= uint64_t{1} << i;
}

namespace {
using std::uint64_t;
using std::int64_t;
#if defined(__linux__)
using Device = std::string;
#else
using Device = uint64_t;
#endif

// CPU uses busy and idle ticks. Memory uses total and available bytes.
// Devices use received/sent or read/written bytes. Device identifiers
// stay in memory only, to detect hotplug and individual counter resets.
struct Counts {
    uint64_t first{}, second{};
    // CPU user, system, idle, wait, steal or disk read/write ops and time.
    std::array<uint64_t,5> parts{};
    std::array<uint64_t,6> packets{};
    bool detail = false, haveTimes = false;
    Breakdown extra;
    void traffic(uint64_t rx, uint64_t tx, uint64_t re, uint64_t te, uint64_t rd, uint64_t td) {
        if (!detail) return;
        packets[0]+=rx; packets[1]+=tx;
        packets[2]+=re; packets[3]+=te;
        packets[4]+=rd; packets[5]+=td;
    }
    bool continuousParts(const Counts& old) const {
        for (size_t i=0;i<parts.size();++i)
            if (parts[i] < old.parts[i]) return false;
        return true;
    }
    std::map<Device, std::pair<uint64_t, uint64_t>> devices;

    bool add(const Device& id, uint64_t a, uint64_t b) {
        if (a > UINT64_MAX - first || b > UINT64_MAX - second ||
            !devices.emplace(id, std::make_pair(a, b)).second) return false;
        first += a;
        second += b;
        return true;
    }

    bool continuous(const Counts& prior) const {
        if (first < prior.first || second < prior.second ||
            devices.size() != prior.devices.size()) return false;
        auto old = prior.devices.begin();
        for (auto& [id, bytes] : devices) {
            if (old->first != id || bytes.first < old->second.first ||
                bytes.second < old->second.second) return false;
            ++old;
        }
        return true;
    }
};

#if defined(_WIN32)
Status winError(DWORD error) {
    if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD ||
        error == DWORD(PDH_ACCESS_DENIED)) return Status::Denied;
    if (error == ERROR_NOT_SUPPORTED || error == DWORD(PDH_NOT_IMPLEMENTED) ||
        error == DWORD(PDH_CSTATUS_NO_OBJECT) || error == DWORD(PDH_CSTATUS_NO_COUNTER))
        return Status::Unsupported;
    return Status::Unavailable;
}

Status cpu(Counts& out) {
    if (GetActiveProcessorGroupCount() > 1) {
        std::vector<rm::CpuTicks> cores(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        if (!rm::processorGroupQuery()) return Status::Unsupported;
        if (cores.empty() || !rm::readProcessorGroups(cores)) return Status::Unavailable;
        for (const auto& t : cores) {
            if (t.IdleTime.QuadPart<0 || t.UserTime.QuadPart<0 || t.KernelTime.QuadPart<t.IdleTime.QuadPart)
                return Status::Unavailable;
            out.parts[0] += t.UserTime.QuadPart;
            out.parts[1] += t.KernelTime.QuadPart - t.IdleTime.QuadPart;
            out.parts[2] += t.IdleTime.QuadPart;
        }
        out.first = out.parts[0]+out.parts[1];
        out.second = out.parts[2];
        out.devices.emplace(cores.size(),std::pair{out.first,out.second});
        return Status::Ok;
    }
    FILETIME idle, kernel, user;
    if (!GetSystemTimes(&idle, &kernel, &user)) return winError(GetLastError());
    auto ticks = [](FILETIME t) {
        return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    };
    out.second = ticks(idle);
    if (ticks(kernel) < out.second) return Status::Unavailable;
    out.parts = {ticks(user), ticks(kernel)-out.second, out.second};
    out.first = out.parts[0]+out.parts[1];
    return Status::Ok;
}

Status memory(Counts& out, bool& retired) {
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof mem;
    if (!GlobalMemoryStatusEx(&mem)) return winError(GetLastError());
    out.first = mem.ullTotalPhys;
    out.second = mem.ullAvailPhys;
    if (out.detail && !retired) {
        PERFORMANCE_INFORMATION pi{};
        if (GetPerformanceInfo(&pi,sizeof pi)) {
            const uint64_t page = pi.PageSize;
            out.extra.set(Metric::Commit,pi.CommitTotal*page);
            out.extra.set(Metric::Limit,pi.CommitLimit*page);
            out.extra.set(Metric::Cache,pi.SystemCache*page);
            out.extra.set(Metric::Paged,pi.KernelPaged*page);
            out.extra.set(Metric::Nonpaged,pi.KernelNonpaged*page);
            out.extra.set(Metric::Processes,pi.ProcessCount);
            out.extra.set(Metric::Threads,pi.ThreadCount);
            out.extra.set(Metric::Handles,pi.HandleCount);
        } else retired = winError(GetLastError())!=Status::Unavailable;
    }
    return Status::Ok;
}

struct Links {
    // Never hand an owning object to the callback. All instances may reconcile
    // on one OS signal, including a signal racing with cancellation.
    static inline std::atomic<uint64_t> generations{};
    static void CALLBACK changed(void*, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
        generations.fetch_add(1,std::memory_order_relaxed);
    }
    HANDLE subscription{};
    bool attempted{};
    uint64_t seen{};
    std::chrono::steady_clock::time_point refresh{};
    std::vector<uint64_t> ids;
    ~Links() { if (subscription) CancelMibChangeNotify2(subscription); }

    static bool add(Counts& out, const MIB_IF_ROW2& r) {
        out.traffic(r.InUcastPkts+r.InNUcastPkts,r.OutUcastPkts+r.OutNUcastPkts,
                    r.InErrors,r.OutErrors,r.InDiscards,r.OutDiscards);
        return out.add(r.InterfaceLuid.Value,r.InOctets,r.OutOctets);
    }
    Status read(Counts& out, bool cache) {
        if (cache && !attempted) {
            attempted = true;
            if (NotifyIpInterfaceChange(AF_UNSPEC,changed,nullptr,FALSE,&subscription)!=NO_ERROR)
                subscription = nullptr;
        }
        const auto version = generations.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        if (subscription && seen==version && now<refresh && !ids.empty()) {
            bool ok = true;
            for (auto id:ids) {
                MIB_IF_ROW2 row{};
                row.InterfaceLuid.Value = id;
                auto rc = GetIfEntry2(&row);
                if (rc==ERROR_ACCESS_DENIED || rc==ERROR_PRIVILEGE_NOT_HELD)
                    return Status::Denied;
                if (rc!=NO_ERROR || row.InterfaceLuid.Value!=id ||
                    !row.InterfaceAndOperStatusFlags.HardwareInterface || !add(out,row)) {
                    ok = false;
                    break;
                }
            }
            if (ok && generations.load(std::memory_order_relaxed)==seen) return Status::Ok;
            out.devices.clear();
            out.first=out.second=0;
            out.packets.fill(0);
        }
        ids.clear();
        PMIB_IF_TABLE2 table{};
        // Raw rows can expose zero octets on active hardware below NDIS filters.
        auto rc = GetIfTable2Ex(MibIfTableNormal,&table);
        if (rc!=NO_ERROR) return winError(rc);
        std::unique_ptr<MIB_IF_TABLE2,decltype(&FreeMibTable)> guard(table,FreeMibTable);
        for (ULONG i=0;i<table->NumEntries;++i) {
            const auto& row = table->Table[i];
            if (row.InterfaceAndOperStatusFlags.HardwareInterface && !add(out,row))
                return Status::Unavailable;
        }
        // A table query is preferable to unbounded O(n) system calls.
        if (subscription && out.devices.size()<=8) {
            for (auto& item:out.devices) ids.push_back(item.first);
            refresh = now+std::chrono::seconds(30);
            seen = version;
        }
        return out.devices.empty() ? Status::Unavailable : Status::Ok;
    }
};

struct Disk {
    PDH_HQUERY query{};
    PDH_HCOUNTER reads{},writes{};
    std::array<PDH_HCOUNTER,5> extra{};
    std::vector<PDH_RAW_COUNTER_ITEM_W> buffer;
    ~Disk() { if (query) PdhCloseQuery(query); }

    // Instance indices are private. Reject duplicate or mismatched read/write
    // populations instead of treating a newly attached disk as a traffic spike.
    Status instances(PDH_HCOUNTER counter, Counts& out, bool write) {
        DWORD n{}, size=static_cast<DWORD>(buffer.size()*sizeof(buffer[0]));
        auto rc=PdhGetRawCounterArrayW(counter,&size,&n,buffer.empty()?nullptr:buffer.data());
        // PDH does not promise a valid size on an undersized non-null call.
        if (!buffer.empty() && (DWORD(rc)==DWORD(PDH_MORE_DATA) ||
                               DWORD(rc)==DWORD(PDH_INVALID_ARGUMENT))) {
            n = size = 0;
            rc=PdhGetRawCounterArrayW(counter,&size,&n,nullptr);
        }
        if (DWORD(rc)==DWORD(PDH_MORE_DATA) && size && size <= (4u<<20)) {
            buffer.resize((size+sizeof(buffer[0])-1)/sizeof(buffer[0]));
            size=static_cast<DWORD>(buffer.size()*sizeof(buffer[0]));
            rc=PdhGetRawCounterArrayW(counter,&size,&n,buffer.data());
        }
        if (rc) return winError(rc);
        if (!n || n>buffer.size()) return Status::Unavailable;
        size_t matched=0;
        for (DWORD i=0;i<n;++i) {
            auto& item=buffer[i];
            const auto* p=item.szName;
            if (!p || *p<L'0' || *p>L'9') continue; // localized total
            uint64_t disk=0;
            while (*p>=L'0' && *p<=L'9') {
                disk=disk*10+(*p++-L'0');
                if (disk>UINT32_MAX) return Status::Unavailable;
            }
            if (*p && *p!=L' ') return Status::Unavailable;
            auto& raw=item.RawValue;
            if (raw.CStatus!=PDH_CSTATUS_VALID_DATA && raw.CStatus!=PDH_CSTATUS_NEW_DATA)
                return winError(raw.CStatus);
            auto value=static_cast<uint64_t>(raw.FirstValue);
            if (write) {
                auto pos=out.devices.find(disk);
                if (pos==out.devices.end() || pos->second.second!=UINT64_MAX ||
                    value==UINT64_MAX || value>UINT64_MAX-out.second) return Status::Unavailable;
                pos->second.second=value;
                out.second+=value;
            } else {
                if (value>UINT64_MAX-out.first || !out.devices.emplace(disk,
                    std::pair{value,UINT64_MAX}).second) return Status::Unavailable;
                out.first+=value;
            }
            ++matched;
        }
        return matched && matched==out.devices.size() ? Status::Ok : Status::Unavailable;
    }

    Status read(Counts& out) {
        if (!query) {
            auto rc=PdhOpenQueryW(nullptr,0,&query);
            if (rc) return winError(rc);
            rc=PdhAddEnglishCounterW(query,L"\\PhysicalDisk(*)\\Disk Read Bytes/sec",0,&reads);
            if (!rc) rc=PdhAddEnglishCounterW(query,L"\\PhysicalDisk(*)\\Disk Write Bytes/sec",0,&writes);
            if (rc) {
                PdhCloseQuery(query);
                query=nullptr;
                return winError(rc);
            }
            if (out.detail) {
                const wchar_t* paths[]{
                    L"\\PhysicalDisk(_Total)\\Disk Reads/sec",
                    L"\\PhysicalDisk(_Total)\\Disk Writes/sec",
                    L"\\PhysicalDisk(_Total)\\Avg. Disk sec/Read",
                    L"\\PhysicalDisk(_Total)\\Avg. Disk sec/Write",
                    L"\\PhysicalDisk(_Total)\\Current Disk Queue Length"};
                for (size_t i=0;i<extra.size();++i)
                    if (PdhAddEnglishCounterW(query,paths[i],0,&extra[i])) extra[i]=nullptr;
            }
        }
        auto rc=PdhCollectQueryData(query);
        if (rc) return winError(rc);
        auto status=instances(reads,out,false);
        if (status!=Status::Ok) return status;
        status=instances(writes,out,true);
        if (!out.detail || status!=Status::Ok) return status;
        auto formatted = [&](size_t index)->std::optional<double> {
            auto& counter=extra[index];
            if (!counter) return {};
            PDH_FMT_COUNTERVALUE value{};
            auto error=PdhGetFormattedCounterValue(counter,PDH_FMT_DOUBLE|PDH_FMT_NOCAP100,nullptr,&value);
            if (error || value.CStatus>1 || !std::isfinite(value.doubleValue) || value.doubleValue<0) {
                if (winError(error ? DWORD(error) : value.CStatus)==Status::Denied) {
                    PdhRemoveCounter(counter);
                    counter=nullptr;
                }
                return {};
            }
            return value.doubleValue;
        };
        if (auto n=formatted(4); n && *n<=UINT32_MAX) out.extra.set(Metric::Queue,uint64_t(*n));
        for (size_t i=0;i<2;++i) if (auto rate=formatted(i)) {
            out.extra.rate(i?Metric::Writes:Metric::Reads,*rate);
            if (*rate>0) if (auto sec=formatted(i+2))
                out.extra.rate(i?Metric::WriteMs:Metric::ReadMs,*sec*1000);
        }
        return Status::Ok;
    }
};

#elif defined(__linux__)
Status fileError() {
    return errno == EACCES || errno == EPERM ? Status::Denied : Status::Unavailable;
}

Status cpu(Counts& out) {
    std::ifstream in("/proc/stat");
    if (!in) return fileError();
    std::string name;
    uint64_t user, nice, system, idle, wait, irq, softirq, steal;
    if (!(in >> name >> user >> nice >> system >> idle >> wait >> irq >> softirq >> steal)
        || name != "cpu") return fileError();
    // Guest time is already included in user and nice.
    out.parts = {user+nice, system+irq+softirq, idle, wait, steal};
    out.first = user + nice + system + irq + softirq + steal;
    out.second = idle + wait;
    return Status::Ok;
}

Status memory(Counts& out) {
    std::ifstream in("/proc/meminfo");
    if (!in) return fileError();
    std::string line, key, unit;
    bool available = false;
    std::optional<uint64_t> swapTotal,swapFree;
    while (std::getline(in,line)) {
        auto name = line.substr(0,line.find(':'));
        const bool core = name=="MemTotal" || name=="MemAvailable";
        if (!core && (!out.detail || (name!="Cached" && name!="CommitLimit" &&
            name!="Committed_AS" && name!="SwapTotal" && name!="SwapFree"))) continue;
        std::istringstream fields(line);
        uint64_t amount{};
        if (!(fields>>key>>amount>>unit) || unit!="kB" || amount>UINT64_MAX/1024) {
            if (core) return Status::Unavailable;
            continue;
        }
        const auto value = amount*1024;
        if (name=="MemTotal") out.first=value;
        else if (name=="MemAvailable") { out.second=value; available=true; }
        else if (name=="Cached") out.extra.set(Metric::Cache,value);
        else if (name=="CommitLimit") out.extra.set(Metric::Limit,value);
        else if (name=="Committed_AS") out.extra.set(Metric::Commit,value);
        else if (name=="SwapTotal") swapTotal=value;
        else if (name=="SwapFree") swapFree=value;
        if (available && out.first && !out.detail) break;
    }
    if (swapTotal && swapFree && *swapTotal>=*swapFree)
        out.extra.set(Metric::SwapUsed,*swapTotal-*swapFree);
    if (in.bad()) return fileError();
    return available && out.first ? Status::Ok : Status::Unavailable;
}

Status network(Counts& out) {
    std::ifstream in("/proc/net/dev");
    if (!in) return fileError();
    std::string line;
    if (!std::getline(in, line) || !std::getline(in, line)) return fileError();
    while (std::getline(in, line)) {
        auto start = line.find_first_not_of(" \t");
        auto end = line.rfind(':');
        if (end == std::string::npos || start >= end) return Status::Unavailable;
        auto name = line.substr(start, end - start);
        if (name == "lo") continue;
        std::istringstream fields(line.substr(end + 1));
        uint64_t rx,tx,skip,rp,re,rd,tp,te,td;
        if (!(fields >> rx >> rp >> re >> rd >> skip >> skip >> skip >> skip >> tx)
            || !out.add(name, rx, tx)) return Status::Unavailable;
        if (out.detail) {
            if (!(fields >> tp >> te >> td)) return Status::Unavailable;
            out.traffic(rp,tp,re,te,rd,td);
        }
    }
    if (in.bad()) return fileError();
    return out.devices.empty() ? Status::Unavailable : Status::Ok;
}

struct Disk {
    Status read(Counts& out) {
        std::ifstream in("/proc/diskstats");
        if (!in) return fileError();
        std::string line, name;
        while (std::getline(in, line)) {
            std::istringstream fields(line);
            uint64_t skip, reads, writes;
            if (!(fields >> skip >> skip >> name)) return Status::Unavailable;
            // /sys/block has only whole disks. Require a device link to
            // exclude stacked logical devices, loopback and RAM disks.
            struct stat info{};
            if (::stat(("/sys/block/" + name + "/device").c_str(), &info) != 0) {
                if (errno == ENOENT) continue;
                return fileError();
            }
            uint64_t ro,wo,rt,wt,queue;
            if (!(fields >> ro >> skip >> reads >> rt >> wo >> skip >> writes) ||
                reads > UINT64_MAX / 512 || writes > UINT64_MAX / 512 ||
                !out.add(name, reads * 512, writes * 512)) return Status::Unavailable;
            if (out.detail && (fields >> wt >> queue)) {
                out.parts[0]+=ro; out.parts[1]+=wo;
                out.parts[2]+=rt; out.parts[3]+=wt;
                out.parts[4]+=queue;
                out.haveTimes=true;
            } else if (out.detail) return Status::Unavailable;
        }
        if (in.bad()) return fileError();
        return out.devices.empty() ? Status::Unavailable : Status::Ok;
    }
};

#elif defined(__APPLE__)
Status sysError() {
    return errno == EACCES || errno == EPERM ? Status::Denied : Status::Unavailable;
}
Status machError(kern_return_t error) {
    return error == KERN_NO_ACCESS || error == KERN_PROTECTION_FAILURE ||
           error == kIOReturnNotPrivileged || error == kIOReturnNotPermitted
           ? Status::Denied : Status::Unavailable;
}

Status cpu(Counts& out) {
    host_cpu_load_info_data_t data{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    auto host = mach_host_self();
    auto rc = host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&data), &count);
    mach_port_deallocate(mach_task_self(), host);
    if (rc != KERN_SUCCESS) return machError(rc);
    out.first = uint64_t(data.cpu_ticks[CPU_STATE_USER]) +
                data.cpu_ticks[CPU_STATE_NICE] + data.cpu_ticks[CPU_STATE_SYSTEM];
    out.second = data.cpu_ticks[CPU_STATE_IDLE];
    out.parts = {out.first - data.cpu_ticks[CPU_STATE_SYSTEM],data.cpu_ticks[CPU_STATE_SYSTEM],out.second};
    return Status::Ok;
}

Status memory(Counts& out) {
    size_t size = sizeof out.first;
    if (sysctlbyname("hw.memsize", &out.first, &size, nullptr, 0)) return sysError();
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    auto host = mach_host_self();
    auto rc = host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count);
    mach_port_deallocate(mach_task_self(), host);
    if (rc != KERN_SUCCESS) return machError(rc);
    if (out.detail) {
        out.extra.set(Metric::Compressed,uint64_t(vm.compressor_page_count)*vm_page_size);
        out.extra.set(Metric::Wired,uint64_t(vm.wire_count)*vm_page_size);
        out.extra.set(Metric::Cache,uint64_t(vm.external_page_count)*vm_page_size);
    }
    // Estimate available bytes using free and inactive pages.
    out.second = (uint64_t(vm.free_count) + vm.inactive_count) * vm_page_size;
    return Status::Ok;
}

Status network(Counts& out) {
    // NET_RT_IFLIST2 provides 64-bit octet counters, unlike getifaddrs.
    int mib[] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
    size_t len{};
    if (sysctl(mib, 6, nullptr, &len, nullptr, 0)) return sysError();
    if (!len) return Status::Unavailable;
    std::vector<unsigned char> data(len);
    if (sysctl(mib, 6, data.data(), &len, nullptr, 0)) return sysError();
    for (size_t pos = 0; pos < len;) {
        if_msghdr2 row{};
        if (len - pos < 4) return Status::Unavailable;
        std::memcpy(&row, data.data() + pos, 4);
        if (row.ifm_msglen < 4 || row.ifm_msglen > len - pos) return Status::Unavailable;
        if (row.ifm_type == RTM_IFINFO2) {
            if (row.ifm_msglen < sizeof row) return Status::Unavailable;
            std::memcpy(&row, data.data() + pos, sizeof row);
            if (!(row.ifm_flags & IFF_LOOPBACK)) {
                const auto& d=row.ifm_data;
                if (!out.add(row.ifm_index,d.ifi_ibytes,d.ifi_obytes)) return Status::Unavailable;
                out.traffic(d.ifi_ipackets,d.ifi_opackets,d.ifi_ierrors,d.ifi_oerrors,
                            d.ifi_iqdrops,static_cast<uint32_t>(row.ifm_snd_drops));
            }
        }
        pos += row.ifm_msglen;
    }
    return out.devices.empty() ? Status::Unavailable : Status::Ok;
}

struct Disk {
    static bool bytes(CFDictionaryRef dict, CFStringRef key, uint64_t& out) {
        auto num = static_cast<CFNumberRef>(CFDictionaryGetValue(dict, key));
        int64_t n{};
        if (!num || CFGetTypeID(num) != CFNumberGetTypeID() ||
            !CFNumberGetValue(num, kCFNumberSInt64Type, &n) || n < 0) return false;
        out = static_cast<uint64_t>(n);
        return true;
    }

    Status read(Counts& out) {
        auto match = IOServiceMatching("IOBlockStorageDriver");
        if (!match) return Status::Unavailable;
        io_iterator_t iter{};
        auto rc = IOServiceGetMatchingServices(MACH_PORT_NULL, match, &iter);
        if (rc != KERN_SUCCESS) return machError(rc);
        Status status = Status::Ok;
        while (auto drive = IOIteratorNext(iter)) {
            uint64_t id{}, reads{}, writes{};
            rc = IORegistryEntryGetRegistryEntryID(drive, &id);
            // The singular CFProperty API hides the distinction between a
            // missing statistic and an access denial. Keep the error code.
            CFMutableDictionaryRef props{};
            if (rc == KERN_SUCCESS)
                rc = IORegistryEntryCreateCFProperties(drive, &props, kCFAllocatorDefault, 0);
            IOObjectRelease(drive);
            auto stats = props ? static_cast<CFDictionaryRef>(CFDictionaryGetValue(
                props, CFSTR(kIOBlockStorageDriverStatisticsKey))) : nullptr;
            if (rc != KERN_SUCCESS) status = machError(rc);
            else if (!stats || CFGetTypeID(stats) != CFDictionaryGetTypeID() ||
                     !bytes(stats, CFSTR(kIOBlockStorageDriverStatisticsBytesReadKey), reads) ||
                     !bytes(stats, CFSTR(kIOBlockStorageDriverStatisticsBytesWrittenKey), writes))
                status = Status::Unavailable;
            if (props) CFRelease(props);
            if (status != Status::Ok || !out.add(id, reads, writes)) {
                if (status == Status::Ok) status = Status::Unavailable;
                break;
            }
        }
        IOObjectRelease(iter);
        if (status != Status::Ok) return status;
        return out.devices.empty() ? Status::Unavailable : Status::Ok;
    }
};
#else
Status cpu(Counts&) { return Status::Unsupported; }
Status memory(Counts&) { return Status::Unsupported; }
Status network(Counts&) { return Status::Unsupported; }
struct Disk { Status read(Counts&) { return Status::Unsupported; } };
#endif

struct Previous {
    std::optional<Counts> counts;
    int64_t mono_us{};
    Status blocked{Status::Ok};
};
} // namespace

struct Totals::State {
    std::array<Previous, 4> previous;
    Disk disk;
    bool detail{},cache{};
#ifdef _WIN32
    Links links;
    bool memoryRetired{};
#endif

    Status collect(Group group, Counts& out) {
        switch (group) {
        case Group::Cpu: return cpu(out);
#ifdef _WIN32
        case Group::Memory: return memory(out,memoryRetired);
        case Group::Network: return links.read(out,cache);
#else
        case Group::Memory: return memory(out);
        case Group::Network: return network(out);
#endif
        case Group::Disk: return disk.read(out);
        }
        return Status::Unsupported;
    }
};

Totals::Totals(bool detail, bool networkCache) : state_(std::make_unique<State>()) {
    state_->detail=detail;
    state_->cache=networkCache;
}
Totals::~Totals() = default;

void Totals::reset(Group group) {
    state_->previous.at(static_cast<size_t>(group)).counts.reset();
#ifdef _WIN32
    if (group==Group::Network) state_->links.ids.clear();
#endif
}

Sample Totals::read(Group group) {
    using namespace std::chrono;
    auto& prev = state_->previous.at(static_cast<size_t>(group));
    Counts now;
    now.detail=state_->detail;
    const auto start = now.detail ? steady_clock::now() : steady_clock::time_point{};
    Sample sample;
    sample.group = group;
    sample.status = prev.blocked == Status::Ok ? state_->collect(group, now) : prev.blocked;
    sample.mono_us = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    sample.utc_us = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();

    if (now.detail) {
        now.extra.set(Metric::CollectionUs,
            sample.mono_us-duration_cast<microseconds>(start.time_since_epoch()).count());
        sample.extra=now.extra;
    }
    if (sample.status != Status::Ok) {
        sample.extra={};
        prev.counts.reset();
        if (sample.status == Status::Denied || sample.status == Status::Unsupported)
            prev.blocked = sample.status;
        return sample;
    }
    if (group == Group::Memory) {
        if (now.first && now.second <= now.first) {
            sample.memory_total = now.first;
            sample.memory_available = now.second;
        } else sample.status = Status::Unavailable;
        return sample;
    }
    if (group == Group::Network) {
        if (now.detail) {
            sample.extra.set(Metric::Links,now.devices.size());
            const Metric keys[]{Metric::RxPackets,Metric::TxPackets,Metric::RxErrors,
                                Metric::TxErrors,Metric::RxDrops,Metric::TxDrops};
            for (size_t i=0;i<now.packets.size();++i) sample.extra.set(keys[i],now.packets[i]);
        }
        sample.rx_bytes = now.first;
        sample.tx_bytes = now.second;
    } else if (group == Group::Disk) {
        if (now.detail) sample.extra.set(Metric::Drives,now.devices.size());
        sample.read_bytes = now.first;
        sample.write_bytes = now.second;
    }
    if (!prev.counts) sample.status = Status::Warmup;
    else if (sample.mono_us <= prev.mono_us || !now.continuous(*prev.counts) ||
             (group==Group::Cpu && !now.continuousParts(*prev.counts)))
        sample.status = Status::Reset;
    else {
        sample.span_us = sample.mono_us - prev.mono_us;
        double a = static_cast<double>(now.first - prev.counts->first);
        double b = static_cast<double>(now.second - prev.counts->second);
        if (group == Group::Cpu) {
            if (a + b > 0) {
                sample.cpu_percent = 100.0 * a / (a + b);
                if (now.detail) {
                    const Metric keys[]{Metric::User,Metric::System,Metric::Idle,
#ifdef __linux__
                                        Metric::Wait,Metric::Steal,
#endif
                    };
                    for (size_t i=0;i<std::size(keys);++i)
                        sample.extra.rate(keys[i],100.0*(now.parts[i]-prev.counts->parts[i])/(a+b));
                }
            }
            else sample.status = Status::Reset;
        } else {
            double seconds = static_cast<double>(sample.span_us) / 1e6;
            if (group == Group::Network) {
                sample.rx_bps = a / seconds;
                sample.tx_bps = b / seconds;
            } else {
                sample.read_bps = a / seconds;
                sample.write_bps = b / seconds;
                if (now.haveTimes && prev.counts->haveTimes) {
                    for (size_t i=0;i<2;++i) {
                        auto& before=prev.counts->parts;
                        if (now.parts[i]<before[i] || now.parts[i+2]<before[i+2]) continue;
                        auto ops=now.parts[i]-before[i];
                        sample.extra.rate(i?Metric::Writes:Metric::Reads,ops/seconds);
                        if (ops) sample.extra.rate(i?Metric::WriteMs:Metric::ReadMs,
                            double(now.parts[i+2]-before[i+2])/ops);
                    }
                }
            }
        }
    }
    if (group==Group::Disk && now.detail) {
        if (now.haveTimes) sample.extra.set(Metric::Queue,now.parts[4]);
        if (sample.status!=Status::Ok)
            for (auto k:{Metric::Reads,Metric::Writes,Metric::ReadMs,Metric::WriteMs})
                sample.extra.present &= ~(uint64_t{1} << static_cast<unsigned>(k));
    }
    prev.counts = std::move(now);
    prev.mono_us = sample.mono_us;
    return sample;
}

} // namespace rm::recorder
