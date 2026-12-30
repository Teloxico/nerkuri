/**
 * @file process_windows.h
 * @brief Ultra-fast, security-hardened Windows process manager using single-syscall
 *        NtQuerySystemInformation(SystemProcessInformation) and PID+CreateTime metadata caching.
 */

#pragma once

#ifdef _WIN32

#include "process_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

class WindowsProcessManager : public ProcessManager {
public:
    WindowsProcessManager();
    ~WindowsProcessManager() override = default;

    void            update()                                  override;
    ProcessSnapshot snapshot() const                          override;
    bool            killProcess(int pid, uint64_t startTime = 0)                      override;
    bool            setProcessPriority(int pid, int pri, uint64_t startTime = 0)      override;
    bool            setProcessAffinity(int pid, uint64_t mask, uint64_t startTime = 0) override;
    bool            setProcessEfficiencyMode(int pid, bool en, uint64_t startTime = 0) override;

    int foregroundPid() const override;
    bool refreshScheduling(ProcessInfo& process) const override;

private:
    HANDLE openControlled(int pid, uint64_t startTime, DWORD rights) const;
    // The last published row already owns the metadata and I/O counters.
    // Keep only its index and the CPU times absent from ProcessInfo.
    struct PrevSample {
        size_t row = 0;
        int64_t kernelTime = 0;
        int64_t userTime = 0;
        bool metadataValid = false;
        bool seen = false;
    };

    using PfnNtQuerySystemInformation  = LONG (WINAPI*)(ULONG, PVOID, ULONG, PULONG);
    using PfnNtQueryInformationProcess = LONG (WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    using PfnGetProcessInformation     = BOOL (WINAPI*)(HANDLE, ULONG, LPVOID, DWORD);
    using PfnSetProcessInformation     = BOOL (WINAPI*)(HANDLE, ULONG, LPVOID, DWORD);

    PfnNtQuerySystemInformation  fnNtQuerySysInfo_  = nullptr;
    PfnNtQueryInformationProcess fnNtQueryProcInfo_ = nullptr;
    PfnGetProcessInformation     fnGetProcInfo_     = nullptr;
    PfnSetProcessInformation     fnSetProcInfo_     = nullptr;

    void queryStaticMeta(DWORD pid, ProcessInfo& info) const;
    void invalidateMetadata(DWORD pid);
    std::string queryProcessCmdline(HANDLE hProc) const;
    std::string queryProcessUser(HANDLE hProc) const;
    static bool isCriticalProcess(DWORD pid, const std::string& name);

    mutable std::mutex mtx_;
    ProcessSnapshot    snap_;

    std::unordered_map<DWORD, PrevSample> prevSamples_;
    std::mutex cacheMutex_;
    // Preserve the distinction between explicit HighQoS and automatic OS policy.
    std::unordered_map<DWORD, uint64_t> restoreHighQos_;
    std::chrono::steady_clock::time_point prevWall_;
    bool hasPrevSample_ = false;
    int  numProcessors_ = 1;
    DWORD selfPid_      = 0;
    // Single sampling thread. Keep a size hint, never the raw process table.
    ULONG queryBytes_ = 512 * 1024;
};

#endif // _WIN32
