/**
 * @file process_linux.cpp
 * @brief Hardened Linux process monitoring and management implementation.
 */

#ifdef __linux__

#include "process_linux.h"

#include <dirent.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>

LinuxProcessManager::LinuxProcessManager() {
    clkTck_ = sysconf(_SC_CLK_TCK);
    if (clkTck_ <= 0) clkTck_ = 100;

    numProcessors_ = std::max(1, static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)));
    selfPid_       = static_cast<int>(getpid());

    struct sysinfo si{};
    if (sysinfo(&si) == 0) {
        totalMemBytes_ = static_cast<uint64_t>(si.totalram) * static_cast<uint64_t>(si.mem_unit);
    }
}

bool LinuxProcessManager::parseStat(int pid, ProcessInfo& info, CpuTicks& ticks) const {
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    if (!f.is_open()) return false;

    std::string line;
    if (!std::getline(f, line)) return false;

    auto openParen  = line.find('(');
    auto closeParen = line.rfind(')');
    if (openParen == std::string::npos || closeParen == std::string::npos || closeParen + 2 >= line.size())
        return false;

    info.name = line.substr(openParen + 1, closeParen - openParen - 1);

    // Fields after (comm): state(3) ppid(4) pgrp(5) session(6) tty_nr(7) tpgid(8)
    // flags(9) minflt(10) cminflt(11) majflt(12) cmajflt(13) utime(14) stime(15)
    // cutime(16) cstime(17) priority(18) nice(19) num_threads(20) itrealvalue(21) starttime(22)
    // NOTE: signed long long used for skipped fields because tpgid/tty_nr can be -1!
    std::istringstream ss(line.substr(closeParen + 2));
    char state = '?';
    int ppid = 0, prio = 0, niceVal = 0, numThreads = 0;
    long long dummy = 0;
    unsigned long long utime = 0, stime = 0, startTime = 0;

    ss >> state >> ppid;
    for (int i = 0; i < 9; ++i) ss >> dummy;
    ss >> utime >> stime;
    ss >> dummy >> dummy; // cutime, cstime
    ss >> prio >> niceVal >> numThreads;
    ss >> dummy >> startTime; // itrealvalue(21), starttime(22)

    if (ss.fail()) return false;

    info.pid         = pid;
    info.state       = state;
    info.ppid        = ppid;
    info.startTime   = startTime;
    info.priority    = prio;
    info.nice        = niceVal;
    info.threads     = numThreads;
    info.isProtected = (pid <= 2 || pid == selfPid_);

    ticks.startTime = startTime;
    ticks.utime     = utime;
    ticks.stime     = stime;
    return true;
}

std::string LinuxProcessManager::uidToName(unsigned int uid) {
    // Directory-backed account resolution may cause network traffic.
    return std::to_string(uid);
}

bool LinuxProcessManager::parseStatus(int pid, ProcessInfo& info) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/status");
    if (!f.is_open()) return false;

    std::string line;
    bool gotRss = false, gotAnon = false, gotUid = false;
    while (std::getline(f, line)) {
        if (line.compare(0, 6, "VmRSS:") == 0) {
            std::istringstream ss(line.substr(6));
            uint64_t rssKb = 0;
            if (!(ss >> rssKb)) continue;
            info.residentKnown=true;
            info.memoryBytes = rssKb * 1024ULL;
            if (totalMemBytes_ > 0) {
                info.memoryPercent = std::clamp(
                    static_cast<float>(info.memoryBytes) * 100.0f / static_cast<float>(totalMemBytes_),
                    0.0f, 100.0f);
            }
            gotRss = true;
        } else if (line.compare(0, 8, "RssAnon:") == 0) {
            std::istringstream ss(line.substr(8));
            uint64_t anonKb = 0;
            ss >> anonKb;
            info.privateMemoryBytes = anonKb * 1024ULL;
            gotAnon = true;
        } else if (line.compare(0, 4, "Uid:") == 0) {
            std::istringstream ss(line.substr(4));
            unsigned int uid = 0;
            ss >> uid;
            if (!countersOnly_) info.user = uidToName(uid);
            gotUid = true;
        }
        if (gotRss && gotAnon && gotUid) break;
    }
    return true;
}

std::string LinuxProcessManager::parseCmdline(int pid) const {
    std::ifstream f("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    if (!f.is_open()) return {};

    char buf[4096]{};
    f.read(buf, sizeof(buf) - 1);
    std::streamsize n = f.gcount();
    if (n <= 0) return {};

    std::string raw(buf, static_cast<size_t>(n));
    for (char& c : raw) {
        if (c == '\0') c = ' ';
    }
    while (!raw.empty() && raw.back() == ' ') raw.pop_back();
    return raw;
}

bool LinuxProcessManager::parseIo(int pid, IoBytes& ioOut) const {
    errno = 0;
    std::ifstream f("/proc/" + std::to_string(pid) + "/io");
    if (!f.is_open()) {
        ioOut.denied = errno==EACCES || errno==EPERM;
        return false;
    }
    bool gotRead=false, gotWrite=false;
    std::string line;
    while (std::getline(f,line)) {
        if (line.starts_with("read_bytes: "))
            gotRead=bool(std::istringstream(line.substr(12)) >> ioOut.readBytes);
        else if (line.starts_with("write_bytes: "))
            gotWrite=bool(std::istringstream(line.substr(13)) >> ioOut.writeBytes);
    }
    return gotRead && gotWrite;
}

int LinuxProcessManager::countOpenFds(int pid) const {
    std::string fdPath = "/proc/" + std::to_string(pid) + "/fd";
    DIR* d = opendir(fdPath.c_str());
    if (!d) return 0;
    int count = 0;
    struct dirent* e = nullptr;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] != '.') ++count;
    }
    closedir(d);
    return count;
}

void LinuxProcessManager::update() {
    ProcessSnapshot newSnap;
    std::unordered_map<int, CpuTicks> newTicks;
    std::unordered_map<int, IoBytes>  newIo;

    auto now = std::chrono::steady_clock::now();
    double wallDeltaSec = hasPrevSample_
        ? std::chrono::duration<double>(now - prevWall_).count()
        : 0.0;

    DIR* procDir = opendir("/proc");
    if (!procDir) return;

    struct dirent* entry = nullptr;
    while ((entry = readdir(procDir)) != nullptr) {
        const char* dname = entry->d_name;
        if (!std::isdigit(static_cast<unsigned char>(dname[0]))) continue;
        bool allDigits = true;
        for (const char* p = dname; *p; ++p) {
            if (!std::isdigit(static_cast<unsigned char>(*p))) { allDigits = false; break; }
        }
        if (!allDigits) continue;

        int pid = std::atoi(dname);
        if (pid <= 0) continue;

        ProcessInfo info;
        CpuTicks ticks;
        if (!parseStat(pid, info, ticks)) continue;

        parseStatus(pid, info);
        if (!countersOnly_) info.cmdline = parseCmdline(pid);
        if (!countersOnly_) info.handles = countOpenFds(pid);
        info.efficiencyMode = info.nice >= 15;
        cpu_set_t allowed;
        if (!countersOnly_ && sched_getaffinity(pid, sizeof(allowed), &allowed) == 0) {
            // Do not present truncated masks as restorable on large machines.
            for (int i = 0; i < CPU_SETSIZE; ++i) {
                if (!CPU_ISSET(i, &allowed)) continue;
                if (i >= 64) { info.affinityMask = 0; break; }
                info.affinityMask |= uint64_t{1} << i;
            }
        }

        {
            IoBytes curIo;
            curIo.startTime = ticks.startTime;
            auto it=prevIo_.find(pid);
            const bool same=it!=prevIo_.end() && it->second.startTime==ticks.startTime;
            if (same && it->second.denied) {
                newIo[pid]=it->second;
            } else if (parseIo(pid, curIo)) {
                info.totalReadBytes  = curIo.readBytes;
                info.totalWriteBytes = curIo.writeBytes;
                newIo[pid] = curIo;
                if (hasPrevSample_ && wallDeltaSec > 0.001) {
                    if (same) {
                        info.ioRateKnown = curIo.readBytes>=it->second.readBytes &&
                                           curIo.writeBytes>=it->second.writeBytes;
                        uint64_t dRead  = (curIo.readBytes  >= it->second.readBytes)
                                          ? (curIo.readBytes  - it->second.readBytes)  : 0;
                        uint64_t dWrite = (curIo.writeBytes >= it->second.writeBytes)
                                          ? (curIo.writeBytes - it->second.writeBytes) : 0;
                        info.readBytesPerSec  = static_cast<int64_t>(static_cast<double>(dRead)  / wallDeltaSec);
                        info.writeBytesPerSec = static_cast<int64_t>(static_cast<double>(dWrite) / wallDeltaSec);
                    }
                }
            } else if (curIo.denied) {
                newIo[pid]=curIo;
            }
        }

        if (!countersOnly_) {
            char buf[4096]{};
            std::string exeLink = "/proc/" + std::to_string(pid) + "/exe";
            ssize_t len = readlink(exeLink.c_str(), buf, sizeof(buf) - 1);
            if (len > 0) info.path.assign(buf, static_cast<size_t>(len));
        }

        newTicks[pid] = ticks;
        if (hasPrevSample_ && wallDeltaSec > 0.001) {
            auto it = prevTicks_.find(pid);
            if (it != prevTicks_.end() && it->second.startTime == ticks.startTime) {
                info.cpuRateKnown = ticks.utime>=it->second.utime && ticks.stime>=it->second.stime;
                unsigned long long dU = (ticks.utime >= it->second.utime) ? (ticks.utime - it->second.utime) : 0;
                unsigned long long dS = (ticks.stime >= it->second.stime) ? (ticks.stime - it->second.stime) : 0;
                double cpuSec = static_cast<double>(dU + dS) / static_cast<double>(clkTck_);
                info.cpuPercent = std::clamp(
                    static_cast<float>(cpuSec / (wallDeltaSec * numProcessors_) * 100.0),
                    0.0f, 100.0f);
            }
        }

        newSnap.totalThreads += info.threads;
        newSnap.totalHandles += info.handles;
        if (info.state == 'R')      ++newSnap.runningProcesses;
        else if (info.state == 'Z') ++newSnap.zombieProcesses;
        else                        ++newSnap.sleepingProcesses;

        newSnap.processes.push_back(std::move(info));
    }
    closedir(procDir);

    newSnap.totalProcesses = static_cast<int>(newSnap.processes.size());

    {
        std::lock_guard<std::mutex> lock(mtx_);
        snap_          = std::move(newSnap);
        prevTicks_     = std::move(newTicks);
        prevIo_        = std::move(newIo);
        prevWall_      = now;
        hasPrevSample_ = true;
    }
}

ProcessSnapshot LinuxProcessManager::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

bool LinuxProcessManager::canControl(int pid, uint64_t startTime) const {
    if (pid <= 2 || pid == selfPid_) return false;
    ProcessInfo info;
    CpuTicks ticks;
    return parseStat(pid, info, ticks) && !info.isProtected &&
           (!startTime || ticks.startTime == startTime);
}

bool LinuxProcessManager::canRestorePriority(int pid, int previous) const {
    // Even root may lack CAP_SYS_NICE in a container.
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("CapEff:", 0) != 0) continue;
        uint64_t caps = 0;
        std::istringstream(line.substr(7)) >> std::hex >> caps;
        if (caps & (uint64_t{1} << 23)) return true; // CAP_SYS_NICE
        break;
    }
    struct rlimit limit{};
    return prlimit(pid, RLIMIT_NICE, nullptr, &limit) == 0 &&
           limit.rlim_cur >= static_cast<rlim_t>(20 - previous);
}

bool LinuxProcessManager::killProcess(int pid, uint64_t startTime) {
    if (pid <= 2 || pid == selfPid_) return false;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    int fd = static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
    if (fd >= 0) {
        bool ok = canControl(pid, startTime) && syscall(SYS_pidfd_send_signal, fd, SIGTERM, nullptr, 0) == 0;
        close(fd);
        return ok;
    }
    if (errno != ENOSYS) return false;
#endif
    return canControl(pid, startTime) && kill(pid, SIGTERM) == 0;
}

bool LinuxProcessManager::setProcessPriority(int pid, int niceValue, uint64_t startTime) {
    if (niceValue < -20 || niceValue > 19 || !canControl(pid, startTime)) return false;
    return setpriority(PRIO_PROCESS, static_cast<id_t>(pid), niceValue) == 0;
}

bool LinuxProcessManager::setProcessAffinity(int pid, uint64_t mask, uint64_t startTime) {
    if (!mask || !canControl(pid, startTime)) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < std::min(64, CPU_SETSIZE); ++i) {
        if (mask & (uint64_t{1} << i)) CPU_SET(i, &set);
    }
    return sched_setaffinity(pid, sizeof(set), &set) == 0;
}

bool LinuxProcessManager::setProcessEfficiencyMode(int pid, bool enable, uint64_t startTime) {
    return setProcessPriority(pid, enable ? 15 : 0, startTime);
}

#endif // __linux__
