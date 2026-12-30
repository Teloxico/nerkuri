/**
 * @file process_macos.cpp
 * @brief Rootless macOS process monitoring and safe management via libproc.
 */

#ifdef __APPLE__

#include "process_macos.h"
#include "macos_pids.h"

#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <vector>

MacOSProcessManager::MacOSProcessManager() {
    selfPid_ = static_cast<int>(getpid());

    int ncpu = 1;
    size_t len = sizeof(ncpu);
    if (sysctlbyname("hw.logicalcpu", &ncpu, &len, nullptr, 0) == 0 && ncpu > 0)
        numProcessors_ = ncpu;

    len = sizeof(totalMemBytes_);
    sysctlbyname("hw.memsize", &totalMemBytes_, &len, nullptr, 0);

    mach_timebase_info_data_t tb{};
    if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom > 0) {
        timebaseToNs_ = static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
    }
}

std::string MacOSProcessManager::uidToName(unsigned int uid) {
    // Directory-backed account resolution may cause network traffic.
    return std::to_string(uid);
}

void MacOSProcessManager::update() {
    const auto pids = rm::macPids();
    if (pids.empty()) return;

    auto now = std::chrono::steady_clock::now();
    double wallDeltaSec = hasPrevSample_
        ? std::chrono::duration<double>(now - prevWall_).count()
        : 0.0;

    ProcessSnapshot newSnap;
    std::unordered_map<int, PrevSample> newPrev;
    newSnap.processes.reserve(pids.size());

    for (pid_t pid : pids) {
        if (pid <= 0) continue;

        proc_bsdinfo bsd{};
        if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof(bsd)) != static_cast<int>(sizeof(bsd)))
            continue;

        ProcessInfo info;
        info.pid         = static_cast<int>(pid);
        info.startTime   = bsd.pbi_start_tvsec * 1000000ULL + bsd.pbi_start_tvusec;
        info.ppid        = static_cast<int>(bsd.pbi_ppid);
        info.name        = bsd.pbi_name[0] ? bsd.pbi_name : bsd.pbi_comm;
        if (!countersOnly_) info.user = uidToName(bsd.pbi_uid);
        info.nice        = static_cast<int>(bsd.pbi_nice);
        info.priority    = info.nice;
        info.isProtected = (pid <= 1 || pid == selfPid_);

        switch (bsd.pbi_status) {
            case SRUN:  info.state = 'R'; break;
            case SSLEEP:info.state = 'S'; break;
            case SSTOP: info.state = 'T'; break;
            case SZOMB: info.state = 'Z'; break;
            default:    info.state = 'S'; break;
        }

        char pathBuf[PROC_PIDPATHINFO_MAXSIZE]{};
        if (!countersOnly_ && proc_pidpath(pid, pathBuf, sizeof(pathBuf)) > 0) {
            info.path = pathBuf;
        }

        proc_taskinfo ti{};
        if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == static_cast<int>(sizeof(ti))) {
            info.threads     = ti.pti_threadnum;
            info.memoryBytes = ti.pti_resident_size;
            info.residentKnown = true;
            info.priority    = ti.pti_priority;
        }

        rusage_info_v4 ru{};
        if (proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ru)) == 0) {
            // Activity Monitor's true physical memory footprint (including compressed + GPU unified!)
            if (!countersOnly_ && ru.ri_phys_footprint > 0) info.memoryBytes = ru.ri_phys_footprint;
            info.privateMemoryBytes = ru.ri_phys_footprint;
            info.totalReadBytes     = ru.ri_diskio_bytesread;
            info.totalWriteBytes    = ru.ri_diskio_byteswritten;

            uint64_t cpuNs = static_cast<uint64_t>(
                static_cast<double>(ru.ri_user_time + ru.ri_system_time) * timebaseToNs_);
            newPrev[info.pid] = {
                ru.ri_proc_start_abstime, cpuNs,
                ru.ri_diskio_bytesread, ru.ri_diskio_byteswritten
            };

            if (hasPrevSample_ && wallDeltaSec > 0.001) {
                auto pit = prevSamples_.find(info.pid);
                if (pit != prevSamples_.end() && pit->second.startAbsTime == ru.ri_proc_start_abstime) {
                    info.cpuRateKnown = cpuNs>=pit->second.cpuTimeNs;
                    info.ioRateKnown = ru.ri_diskio_bytesread>=pit->second.readBytes &&
                                       ru.ri_diskio_byteswritten>=pit->second.writeBytes;
                    uint64_t dNs = (cpuNs >= pit->second.cpuTimeNs) ? (cpuNs - pit->second.cpuTimeNs) : 0;
                    double cpuSec = static_cast<double>(dNs) / 1e9;
                    info.cpuPercent = std::clamp(
                        static_cast<float>(cpuSec / (wallDeltaSec * numProcessors_) * 100.0),
                        0.0f, 100.0f);

                    uint64_t dR = (ru.ri_diskio_bytesread >= pit->second.readBytes)
                                  ? (ru.ri_diskio_bytesread - pit->second.readBytes) : 0;
                    uint64_t dW = (ru.ri_diskio_byteswritten >= pit->second.writeBytes)
                                  ? (ru.ri_diskio_byteswritten - pit->second.writeBytes) : 0;
                    info.readBytesPerSec  = static_cast<int64_t>(static_cast<double>(dR) / wallDeltaSec);
                    info.writeBytesPerSec = static_cast<int64_t>(static_cast<double>(dW) / wallDeltaSec);
                }
            }
        }

        if (totalMemBytes_ > 0) {
            info.memoryPercent = std::clamp(
                static_cast<float>(info.memoryBytes) * 100.0f / static_cast<float>(totalMemBytes_),
                0.0f, 100.0f);
        }

        newSnap.totalThreads += info.threads;
        if (info.cpuPercent > 0.01f || info.state == 'R') {
            info.state = 'R';
            ++newSnap.runningProcesses;
        } else if (info.state == 'Z') {
            ++newSnap.zombieProcesses;
        } else {
            ++newSnap.sleepingProcesses;
        }
        newSnap.processes.push_back(std::move(info));
    }

    newSnap.totalProcesses = static_cast<int>(newSnap.processes.size());

    {
        std::lock_guard<std::mutex> lock(mtx_);
        snap_          = std::move(newSnap);
        prevSamples_   = std::move(newPrev);
        prevWall_      = now;
        hasPrevSample_ = true;
    }
}

ProcessSnapshot MacOSProcessManager::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

bool MacOSProcessManager::canControl(int pid, uint64_t startTime) const {
    if (pid <= 1 || pid == selfPid_) return false;
    proc_bsdinfo bsd{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof(bsd)) != static_cast<int>(sizeof(bsd)))
        return false;
    return !startTime || bsd.pbi_start_tvsec * 1000000ULL + bsd.pbi_start_tvusec == startTime;
}

bool MacOSProcessManager::canRestorePriority(int, int) const {
    return geteuid() == 0;
}

bool MacOSProcessManager::killProcess(int pid, uint64_t startTime) {
    return canControl(pid, startTime) && kill(pid, SIGTERM) == 0;
}

bool MacOSProcessManager::setProcessPriority(int pid, int niceValue, uint64_t startTime) {
    if (!canControl(pid, startTime) || niceValue < -20 || niceValue > 19) return false;
    errno = 0;
    return (setpriority(PRIO_PROCESS, static_cast<id_t>(pid), niceValue) == 0);
}

bool MacOSProcessManager::setProcessEfficiencyMode(int pid, bool enable, uint64_t startTime) {
    if (!canControl(pid, startTime)) return false;
#if defined(PRIO_DARWIN_PROCESS) && defined(PRIO_DARWIN_BG)
    if (setpriority(PRIO_DARWIN_PROCESS, static_cast<id_t>(pid),
                    enable ? PRIO_DARWIN_BG : 0) == 0) {
        return true;
    }
#endif
    return setProcessPriority(pid, enable ? 15 : 0, startTime);
}

#endif // __APPLE__
