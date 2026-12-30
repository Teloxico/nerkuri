/**
 * @file memory_macos.cpp
 * @brief Rootless macOS memory monitor using host_statistics64, vm.swapusage, and proc_pid_rusage.
 */

#ifdef __APPLE__

#include "memory_macos.h"

#include <libproc.h>
#include "../process/macos_pids.h"
#include <mach/mach.h>
#include <mach/vm_statistics.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <numeric>
#include <vector>

MacOSMemory::MacOSMemory()
    : prevTime_(std::chrono::steady_clock::now())
    , lastProcessScan_(std::chrono::steady_clock::now() - std::chrono::seconds(kProcessScanIntervalSec + 1))
{
    size_t len = sizeof(totalMemBytes_);
    sysctlbyname("hw.memsize", &totalMemBytes_, &len, nullptr, 0);

    const auto host = mach_host_self();
    vm_size_t ps = 4096;
    if (host_page_size(host, &ps) == KERN_SUCCESS && ps > 0)
        pageSize_ = static_cast<uint64_t>(ps);

    mach_port_deallocate(mach_task_self(),host);
    usageHistory_.reserve(kMaxHistory);
}

void MacOSMemory::scanTopProcesses(std::string& outName, uint64_t& outMem,
                                   std::vector<MemorySnapshot::TopProcess>& topProcs) const {
    const auto pids = rm::macPids();
    std::vector<MemorySnapshot::TopProcess> entries;
    entries.reserve(pids.size());

    for (pid_t pid : pids) {
        if (pid <= 0) continue;

        rusage_info_v4 ru{};
        if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ru)) != 0)
            continue;
        if (ru.ri_phys_footprint == 0) continue;

        char nameBuf[256]{};
        proc_name(pid, nameBuf, sizeof(nameBuf));

        MemorySnapshot::TopProcess tp;
        tp.pid         = static_cast<int>(pid);
        tp.name        = nameBuf[0] ? nameBuf : "Unknown";
        tp.memoryBytes = ru.ri_phys_footprint;
        entries.push_back(std::move(tp));
    }

    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.memoryBytes > b.memoryBytes; });

    if (!entries.empty()) {
        outName = entries[0].name;
        outMem  = entries[0].memoryBytes;
    } else {
        outName = "Unknown";
        outMem  = 0;
    }
    topProcs.clear();
    size_t limit = std::min(entries.size(), static_cast<size_t>(5));
    topProcs.assign(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(limit));
}

void MacOSMemory::update() {
    MemorySnapshot snap;
    snap.totalBytes = totalMemBytes_;

    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const auto host = mach_host_self();
    if (host_statistics64(host, HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS) {
        // Approximation of application memory:
        // App Memory = (internal - purgeable), Wired = wire_count, Compressed = compressor_page_count
        uint64_t appPages = (vm.internal_page_count >= vm.purgeable_count)
                            ? (vm.internal_page_count - vm.purgeable_count) : 0;
        uint64_t appBytes        = appPages * pageSize_;
        snap.wiredBytes          = static_cast<uint64_t>(vm.wire_count)            * pageSize_;
        snap.compressedBytes     = static_cast<uint64_t>(vm.compressor_page_count) * pageSize_;
        snap.activeBytes         = static_cast<uint64_t>(vm.active_count)          * pageSize_;
        snap.inactiveBytes       = static_cast<uint64_t>(vm.inactive_count)        * pageSize_;
        snap.freeBytes           = static_cast<uint64_t>(vm.free_count)            * pageSize_;
        snap.cachedBytes         = static_cast<uint64_t>(vm.external_page_count + vm.purgeable_count) * pageSize_;

        snap.usedBytes = std::min(totalMemBytes_, appBytes + snap.wiredBytes + snap.compressedBytes);
        snap.availableBytes = (totalMemBytes_ >= snap.usedBytes) ? (totalMemBytes_ - snap.usedBytes) : 0;
        if (totalMemBytes_ > 0) {
            snap.usagePercent = std::clamp(
                static_cast<float>(snap.usedBytes) * 100.0f / static_cast<float>(totalMemBytes_),
                0.0f, 100.0f);
        }

        if (hasPrevVm_) {
            uint64_t dF  = (vm.faults   >= prevFaults_)   ? (vm.faults   - prevFaults_)   : 0;
            uint64_t dIn = (vm.pageins  >= prevPageins_)  ? (vm.pageins  - prevPageins_)  : 0;
            uint64_t dOt = (vm.pageouts >= prevPageouts_) ? (vm.pageouts - prevPageouts_) : 0;
            snap.pageFaultsPerSec = static_cast<float>(static_cast<double>(dF)  / dtSec);
            snap.pageInsPerSec    = static_cast<float>(static_cast<double>(dIn) / dtSec);
            snap.pageOutsPerSec   = static_cast<float>(static_cast<double>(dOt) / dtSec);
        }
        prevFaults_   = vm.faults;
        prevPageins_  = vm.pageins;
        prevPageouts_ = vm.pageouts;
        hasPrevVm_    = true;
    }

    mach_port_deallocate(mach_task_self(),host);

    // Swap usage via sysctl vm.swapusage
    struct xsw_usage xsw{};
    size_t xswLen = sizeof(xsw);
    if (sysctlbyname("vm.swapusage", &xsw, &xswLen, nullptr, 0) == 0) {
        snap.swapTotal = xsw.xsu_total;
        snap.swapUsed  = xsw.xsu_used;
        snap.swapFree  = xsw.xsu_avail;
        if (snap.swapTotal > 0) {
            snap.swapPercent = std::clamp(
                static_cast<float>(snap.swapUsed) * 100.0f / static_cast<float>(snap.swapTotal),
                0.0f, 100.0f);
        }
    }

    // Native macOS memory pressure level
    int level = 1;
    size_t lvlLen = sizeof(level);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &lvlLen, nullptr, 0) == 0) {
        if (level >= 4)      snap.pressure = "Critical";
        else if (level >= 2) snap.pressure = "Warning";
        else                 snap.pressure = "Normal";
    } else if (snap.usagePercent >= 90.0f) {
        snap.pressure = "Critical";
    } else if (snap.usagePercent >= 75.0f) {
        snap.pressure = "Warning";
    }

    prevTime_ = now;

    if (scanProcesses_ && std::chrono::duration_cast<std::chrono::seconds>(now - lastProcessScan_).count()
        >= kProcessScanIntervalSec) {
        scanTopProcesses(cachedTopName_, cachedTopMem_, cachedTopProcs_);
        lastProcessScan_ = now;
    }
    snap.topProcessName   = cachedTopName_;
    snap.topProcessMemory = cachedTopMem_;
    snap.topProcesses     = cachedTopProcs_;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.usagePercent);
        if (usageHistory_.size() > kMaxHistory) usageHistory_.erase(usageHistory_.begin());
        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
        }
        current_ = std::move(snap);
    }
}

MemorySnapshot MacOSMemory::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __APPLE__
