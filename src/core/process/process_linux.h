/**
 * @file process_linux.h
 * @brief Hardened Linux process manager with numeric UID display,
 *        starttime PID-reuse protection, safe signed stat parsing, and kill guards.
 */

#pragma once

#ifdef __linux__

#include "process_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

class LinuxProcessManager : public ProcessManager {
public:
    LinuxProcessManager();
    ~LinuxProcessManager() override = default;

    void            update()                                  override;
    ProcessSnapshot snapshot() const                          override;
    bool            killProcess(int pid, uint64_t startTime = 0)                      override;
    bool            setProcessPriority(int pid, int pri, uint64_t startTime = 0)      override;
    bool            setProcessAffinity(int pid, uint64_t mask, uint64_t startTime = 0) override;
    bool            setProcessEfficiencyMode(int pid, bool en, uint64_t startTime = 0) override;

    bool canRestorePriority(int pid, int previous) const override;

private:
    bool canControl(int pid, uint64_t startTime) const;
    struct CpuTicks {
        unsigned long long startTime = 0;
        unsigned long long utime     = 0;
        unsigned long long stime     = 0;
    };

    struct IoBytes {
        unsigned long long startTime  = 0;
        uint64_t           readBytes  = 0;
        uint64_t           writeBytes = 0;
        bool               denied = false;
    };

    bool        parseStat(int pid, ProcessInfo& info, CpuTicks& ticks) const;
    bool        parseStatus(int pid, ProcessInfo& info);
    std::string parseCmdline(int pid) const;
    bool        parseIo(int pid, IoBytes& ioOut) const;
    int         countOpenFds(int pid) const;
    std::string uidToName(unsigned int uid);

    mutable std::mutex mtx_;
    ProcessSnapshot    snap_;

    std::unordered_map<int, CpuTicks>        prevTicks_;
    std::unordered_map<int, IoBytes>         prevIo_;
    std::chrono::steady_clock::time_point    prevWall_;
    bool     hasPrevSample_ = false;
    long     clkTck_        = 100;
    int      numProcessors_ = 1;
    int      selfPid_       = 0;
    uint64_t totalMemBytes_ = 0;
};

#endif // __linux__
