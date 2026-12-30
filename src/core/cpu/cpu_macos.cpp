/**
 * @file cpu_macos.cpp
 * @brief Rootless macOS CPU monitoring via Mach host_processor_info, sysctl, and getloadavg.
 */

#ifdef __APPLE__

#include "cpu_macos.h"

#include <mach/mach.h>
#include <mach/processor_info.h>
#include <mach/vm_map.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cstdlib>
#include <numeric>

namespace {

uint64_t readSysctlU64(const char* name) {
    uint64_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname(name, &v, &len, nullptr, 0) == 0) return v;
    uint32_t v32 = 0;
    len = sizeof(v32);
    if (sysctlbyname(name, &v32, &len, nullptr, 0) == 0) return v32;
    return 0;
}

} // namespace

MacOSCPU::MacOSCPU() {
    physicalCores_ = std::max(1, static_cast<int>(readSysctlU64("hw.physicalcpu")));
    logicalCores_  = std::max(1, static_cast<int>(readSysctlU64("hw.logicalcpu")));
    perfCores_     = static_cast<int>(readSysctlU64("hw.perflevel0.physicalcpu"));
    effCores_      = static_cast<int>(readSysctlU64("hw.perflevel1.physicalcpu"));

    uint64_t hz = readSysctlU64("hw.cpufrequency");
    uint64_t maxHz = readSysctlU64("hw.cpufrequency_max");
    if (hz > 0)    baseFreqMhz_ = static_cast<float>(hz) / 1e6f;
    if (maxHz > 0) maxFreqMhz_  = static_cast<float>(maxHz) / 1e6f;
    if (maxFreqMhz_ <= 0.0f) maxFreqMhz_ = baseFreqMhz_;

    usageHistory_.reserve(kMaxHistory);
    hasPrev_ = readCoreTicks(prevCores_);
}

bool MacOSCPU::readCoreTicks(std::vector<CoreTick>& out) const {
    natural_t numCpus = 0;
    processor_info_array_t cpuInfo = nullptr;
    mach_msg_type_number_t numCpuInfo = 0;

    const auto host = mach_host_self();
    kern_return_t kr = host_processor_info(
        host, PROCESSOR_CPU_LOAD_INFO, &numCpus, &cpuInfo, &numCpuInfo);
    mach_port_deallocate(mach_task_self(),host);
    if (kr != KERN_SUCCESS || !cpuInfo) return false;

    out.resize(numCpus);
    for (natural_t i = 0; i < numCpus; ++i) {
        size_t base = static_cast<size_t>(i) * CPU_STATE_MAX;
        out[i].user   = static_cast<uint64_t>(cpuInfo[base + CPU_STATE_USER]);
        out[i].system = static_cast<uint64_t>(cpuInfo[base + CPU_STATE_SYSTEM]);
        out[i].idle   = static_cast<uint64_t>(cpuInfo[base + CPU_STATE_IDLE]);
        out[i].nice   = static_cast<uint64_t>(cpuInfo[base + CPU_STATE_NICE]);
    }

    vm_deallocate(mach_task_self(),
                  reinterpret_cast<vm_address_t>(cpuInfo),
                  static_cast<vm_size_t>(numCpuInfo) * sizeof(integer_t));
    return true;
}

void MacOSCPU::update() {
    CpuSnapshot snap;
    snap.physicalCores = physicalCores_;
    snap.logicalCores  = logicalCores_;
    snap.perfCores     = perfCores_;
    snap.effCores      = effCores_;
    snap.baseFrequency = baseFreqMhz_;
    snap.maxFrequency  = maxFreqMhz_;
    snap.frequency     = baseFreqMhz_;
    snap.iowaitPercent = -1.0f;

    std::vector<CoreTick> cur;
    if (readCoreTicks(cur)) {
        snap.cores.resize(cur.size());
        uint64_t sumUser = 0, sumSys = 0, sumIdle = 0, sumNice = 0;

        for (size_t i = 0; i < cur.size(); ++i) {
            snap.cores[i].id           = static_cast<int>(i);
            snap.cores[i].frequency    = baseFreqMhz_;
            snap.cores[i].maxFrequency = maxFreqMhz_;
            if (effCores_ > 0 && perfCores_ > 0) {
                snap.cores[i].coreType = (static_cast<int>(i) < effCores_) ? "E-Core" : "P-Core";
            }

            if (hasPrev_ && i < prevCores_.size()) {
                uint64_t dU = (cur[i].user   >= prevCores_[i].user)   ? (cur[i].user   - prevCores_[i].user)   : 0;
                uint64_t dS = (cur[i].system >= prevCores_[i].system) ? (cur[i].system - prevCores_[i].system) : 0;
                uint64_t dI = (cur[i].idle   >= prevCores_[i].idle)   ? (cur[i].idle   - prevCores_[i].idle)   : 0;
                uint64_t dN = (cur[i].nice   >= prevCores_[i].nice)   ? (cur[i].nice   - prevCores_[i].nice)   : 0;
                uint64_t dT = dU + dS + dI + dN;
                if (dT > 0) {
                    snap.cores[i].usage = std::clamp(
                        static_cast<float>(dU + dS + dN) * 100.0f / static_cast<float>(dT),
                        0.0f, 100.0f);
                }
                sumUser += dU;
                sumSys  += dS;
                sumIdle += dI;
                sumNice += dN;
            }
        }

        uint64_t sumAll = sumUser + sumSys + sumIdle + sumNice;
        if (hasPrev_ && sumAll > 0) {
            snap.userPercent   = static_cast<float>(sumUser + sumNice) * 100.0f / static_cast<float>(sumAll);
            snap.systemPercent = static_cast<float>(sumSys)            * 100.0f / static_cast<float>(sumAll);
            snap.idlePercent   = static_cast<float>(sumIdle)           * 100.0f / static_cast<float>(sumAll);
            snap.totalUsage    = std::clamp(100.0f - snap.idlePercent, 0.0f, 100.0f);
        }

        prevCores_ = std::move(cur);
        hasPrev_   = true;
    }

    double load[3]{};
    if (getloadavg(load, 3) == 3) {
        snap.loadAvg1  = static_cast<float>(load[0]);
        snap.loadAvg5  = static_cast<float>(load[1]);
        snap.loadAvg15 = static_cast<float>(load[2]);
    }

    // Own process thread count
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t tCount = 0;
    if (task_threads(mach_task_self(), &threads, &tCount) == KERN_SUCCESS) {
        snap.processThreads = static_cast<int>(tCount);
        for (mach_msg_type_number_t i = 0; i < tCount; ++i)
            mach_port_deallocate(mach_task_self(), threads[i]);
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                      static_cast<vm_size_t>(tCount) * sizeof(thread_act_t));
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.totalUsage);
        if (usageHistory_.size() > kMaxHistory) usageHistory_.erase(usageHistory_.begin());
        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
            snap.highestUsage = *std::max_element(usageHistory_.begin(), usageHistory_.end());
        }
        current_ = std::move(snap);
    }
}

CpuSnapshot MacOSCPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __APPLE__
