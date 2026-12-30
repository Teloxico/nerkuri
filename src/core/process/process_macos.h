/**
 * @file process_macos.h
 * @brief Rootless macOS process monitor via libproc (proc_listallpids,
 *        proc_pidinfo, proc_pid_rusage ri_phys_footprint & disk I/O).
 */

#pragma once

#ifdef __APPLE__

#include "process_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

class MacOSProcessManager : public ProcessManager {
public:
    MacOSProcessManager();
    ~MacOSProcessManager() override = default;

    void            update()                                  override;
    ProcessSnapshot snapshot() const                          override;
    bool            killProcess(int pid, uint64_t startTime = 0)                      override;
    bool            setProcessPriority(int pid, int pri, uint64_t startTime = 0)      override;
    bool            setProcessEfficiencyMode(int pid, bool en, uint64_t startTime = 0) override;

    bool canRestorePriority(int pid, int previous) const override;

private:
    bool canControl(int pid, uint64_t startTime) const;
    struct PrevSample {
        uint64_t startAbsTime = 0;
        uint64_t cpuTimeNs    = 0;
        uint64_t readBytes    = 0;
        uint64_t writeBytes   = 0;
    };

    std::string uidToName(unsigned int uid);

    mutable std::mutex mtx_;
    ProcessSnapshot    snap_;

    std::unordered_map<int, PrevSample>           prevSamples_;
    std::chrono::steady_clock::time_point         prevWall_;
    bool     hasPrevSample_ = false;
    int      numProcessors_ = 1;
    int      selfPid_       = 0;
    uint64_t totalMemBytes_ = 0;
    double   timebaseToNs_  = 1.0;
};

#endif // __APPLE__
