/**
 * @file process_common.h
 * @brief Abstract base class for process management.
 *
 * Platform implementations derive from ProcessManager and override
 * update() / snapshot() / killProcess() / setProcessPriority().
 * The collector thread calls update() periodically; any reader calls
 * snapshot() to obtain a thread-safe copy of the latest ProcessSnapshot.
 */

#pragma once

#include "../metrics.h"
#include <memory>

/**
 * @class ProcessManager
 * @brief Interface for process monitoring and management.
 */
class ProcessManager {
protected:
    bool countersOnly_ = false;
public:
    // Select before the first update. The recorder does not need paths, users,
    // command lines, priorities or other control metadata.
    void useCountersOnly() noexcept { countersOnly_=true; }
    virtual ~ProcessManager() = default;

    /**
     * @brief Collect fresh process data from the operating system.
     *
     * Called by the collector thread. Implementations should enumerate
     * all processes, compute CPU/memory usage deltas, and store the
     * result under a lock for thread-safe access via snapshot().
     */
    virtual void update() = 0;

    /**
     * @brief Return a thread-safe copy of the most recent snapshot.
     */
    virtual ProcessSnapshot snapshot() const = 0;

    // A nonzero startTime binds controls to the observed process instance.
    // The platform checks this token just before acting, including on undo.
    virtual int foregroundPid() const { return 0; }

    // Platforms caching scheduling metadata must refresh it before saving undo state.
    virtual bool refreshScheduling(ProcessInfo&) const { return true; }

    // POSIX nice changes may be one-way for an unprivileged caller.
    virtual bool canRestorePriority(int, int) const { return true; }

    /**
     * @brief Attempt to terminate a process by PID.
     * @param pid The process ID to kill.
     * @return true if the process was successfully terminated, false otherwise.
     */
    virtual bool killProcess(int pid, uint64_t startTime = 0) = 0;

    /**
     * @brief Attempt to change a process's scheduling priority.
     * @param pid The process ID.
     * @param priority Platform-interpreted priority value.
     * @return true if the priority was successfully changed, false otherwise.
     */
    virtual bool setProcessPriority(int pid, int priority, uint64_t startTime = 0) = 0;

    /**
     * @brief Attempt to pin a process to a CPU affinity bitmask (bit N = logical CPU N).
     * @return true on success, false if unsupported or refused.
     */
    virtual bool setProcessAffinity(int pid, uint64_t mask, uint64_t startTime = 0) {
        (void)pid; (void)mask; (void)startTime;
        return false;
    }

    /**
     * @brief Enable or disable OS power-efficiency mode (Windows EcoQoS / macOS Darwin BG / Linux nice +15).
     * @return true on success, false if unsupported or refused.
     */
    virtual bool setProcessEfficiencyMode(int pid, bool enable, uint64_t startTime = 0) {
        (void)pid; (void)enable; (void)startTime;
        return false;
    }

    /**
     * @brief Safely terminate a process and all of its non-protected descendant processes (children first).
     * @return Number of processes successfully terminated.
     */
    virtual int killProcessTree(int rootPid, uint64_t startTime = 0);
};

/**
 * @brief Factory: returns a platform-specific ProcessManager instance.
 */
std::unique_ptr<ProcessManager> createProcessManager();
