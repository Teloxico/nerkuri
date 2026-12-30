/**
 * @file process_windows.cpp
 * @brief Ultra-fast, security-hardened Windows process monitoring and management.
 *
 * Uses a SINGLE NtQuerySystemInformation(SystemProcessInformation) call per tick
 * for all processes (including elevated/protected ones) and caches static process
 * metadata (path, cmdline, user) keyed by (PID, CreateTime).
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "process_windows.h"
#include <sddl.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <vector>

namespace {

struct PowerState {
    ULONG version = 1;
    ULONG control = 0;
    ULONG state = 0;
};
constexpr ULONG kPowerThrottling = 4;
constexpr ULONG kExecutionSpeed = 1;

int priorityValue(HANDLE process) {
    switch (GetPriorityClass(process)) {
        case IDLE_PRIORITY_CLASS:         return -2;
        case BELOW_NORMAL_PRIORITY_CLASS: return -1;
        case NORMAL_PRIORITY_CLASS:       return  0;
        case ABOVE_NORMAL_PRIORITY_CLASS: return  1;
        case HIGH_PRIORITY_CLASS:         return  2;
        case REALTIME_PRIORITY_CLASS:     return  3;
        default:                          return -99;
    }
}

uint64_t processBirth(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
    return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

constexpr ULONG kSysProcInfoClass            = 5;  // SystemProcessInformation
constexpr ULONG kProcessCommandLineInfoClass = 60; // ProcessCommandLineInformation (Win8.1+)
constexpr LONG  kStatusInfoLengthMismatch    = static_cast<LONG>(0xC0000004L);

struct RmUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
};

struct RmSystemProcessInfo {
    ULONG           NextEntryOffset;
    ULONG           NumberOfThreads;
    LARGE_INTEGER   WorkingSetPrivateSize;
    ULONG           HardFaultCount;
    ULONG           NumberOfThreadsHighWatermark;
    ULONGLONG       CycleTime;
    LARGE_INTEGER   CreateTime;
    LARGE_INTEGER   UserTime;
    LARGE_INTEGER   KernelTime;
    RmUnicodeString ImageName;
    LONG            BasePriority;
    HANDLE          UniqueProcessId;
    HANDLE          InheritedFromUniqueProcessId;
    ULONG           HandleCount;
    ULONG           SessionId;
    ULONG_PTR       UniqueProcessKey;
    SIZE_T          PeakVirtualSize;
    SIZE_T          VirtualSize;
    ULONG           PageFaultCount;
    SIZE_T          PeakWorkingSetSize;
    SIZE_T          WorkingSetSize;
    SIZE_T          QuotaPeakPagedPoolUsage;
    SIZE_T          QuotaPagedPoolUsage;
    SIZE_T          QuotaPeakNonPagedPoolUsage;
    SIZE_T          QuotaNonPagedPoolUsage;
    SIZE_T          PagefileUsage;
    SIZE_T          PeakPagefileUsage;
    SIZE_T          PrivatePageCount;
    LARGE_INTEGER   ReadOperationCount;
    LARGE_INTEGER   WriteOperationCount;
    LARGE_INTEGER   OtherOperationCount;
    LARGE_INTEGER   ReadTransferCount;
    LARGE_INTEGER   WriteTransferCount;
    LARGE_INTEGER   OtherTransferCount;
};

std::string wideToUtf8Len(const WCHAR* ws, size_t wcharCount) {
    if (!ws || wcharCount == 0) return {};
    // A UTF-16 code unit needs at most three UTF-8 bytes. Convert ordinary
    // image names in one pass. Large command lines use the exact-size path.
    if (wcharCount <= 128) {
        char text[384];
        const int n = WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(wcharCount),
                                          text, sizeof(text), nullptr, nullptr);
        if (n > 0) return {text, static_cast<size_t>(n)};
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(wcharCount),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(wcharCount),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

WindowsProcessManager::WindowsProcessManager() {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    numProcessors_ = std::max(1, static_cast<int>(active ? active : si.dwNumberOfProcessors));
    selfPid_       = GetCurrentProcessId();

    HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
    if (hNtdll) {
        fnNtQuerySysInfo_ = reinterpret_cast<PfnNtQuerySystemInformation>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtQuerySystemInformation")));
        fnNtQueryProcInfo_ = reinterpret_cast<PfnNtQueryInformationProcess>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtQueryInformationProcess")));
    }
    HMODULE hKernel = GetModuleHandleA("kernel32.dll");
    if (hKernel) {
        fnGetProcInfo_ = reinterpret_cast<PfnGetProcessInformation>(
            reinterpret_cast<void*>(GetProcAddress(hKernel, "GetProcessInformation")));
        fnSetProcInfo_ = reinterpret_cast<PfnSetProcessInformation>(
            reinterpret_cast<void*>(GetProcAddress(hKernel, "SetProcessInformation")));
    }
}

bool WindowsProcessManager::isCriticalProcess(DWORD pid, const std::string& name) {
    if (pid <= 4) return true;
    std::string low = toLowerAscii(name);
    static const char* kProtected[] = {
        "system", "system idle process", "registry", "memory compression",
        "smss.exe", "csrss.exe", "wininit.exe", "services.exe",
        "lsass.exe", "winlogon.exe", "svchost.exe", "fontdrvhost.exe"
    };
    for (const char* p : kProtected) {
        if (low == p) return true;
    }
    return false;
}

std::string WindowsProcessManager::queryProcessCmdline(HANDLE hProc) const {
    if (!fnNtQueryProcInfo_) return {};
    ULONG retLen = 0;
    fnNtQueryProcInfo_(hProc, kProcessCommandLineInfoClass, nullptr, 0, &retLen);
    if (retLen < sizeof(RmUnicodeString) || retLen > 65536) return {};

    std::vector<BYTE> buf(retLen, 0);
    if (fnNtQueryProcInfo_(hProc, kProcessCommandLineInfoClass, buf.data(), retLen, &retLen) < 0)
        return {};

    auto* ustr = reinterpret_cast<const RmUnicodeString*>(buf.data());
    if (!ustr->Buffer || ustr->Length == 0) return {};
    return wideToUtf8Len(ustr->Buffer, ustr->Length / sizeof(WCHAR));
}

std::string WindowsProcessManager::queryProcessUser(HANDLE hProc) const {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &hToken)) return {};

    DWORD tokenLen = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &tokenLen);
    if (tokenLen == 0 || tokenLen > 4096) {
        CloseHandle(hToken);
        return {};
    }

    std::vector<BYTE> tokenBuf(tokenLen);
    if (!GetTokenInformation(hToken, TokenUser, tokenBuf.data(), tokenLen, &tokenLen)) {
        CloseHandle(hToken);
        return {};
    }
    CloseHandle(hToken);

    auto* pUser = reinterpret_cast<const TOKEN_USER*>(tokenBuf.data());
    // A name lookup can block on, and disclose activity to, a domain controller.
    auto sid = pUser->User.Sid;
    if (IsWellKnownSid(sid, WinLocalSystemSid)) return "SYSTEM";
    if (IsWellKnownSid(sid, WinLocalServiceSid)) return "LOCAL SERVICE";
    if (IsWellKnownSid(sid, WinNetworkServiceSid)) return "NETWORK SERVICE";
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text)) return {};
    std::string result = wideToUtf8Len(text, static_cast<int>(wcslen(text)));
    LocalFree(text);
    return result;
}

void WindowsProcessManager::invalidateMetadata(DWORD pid) {
    auto it = prevSamples_.find(pid);
    if (it != prevSamples_.end()) it->second.metadataValid = false;
}

void WindowsProcessManager::queryStaticMeta(DWORD pid, ProcessInfo& info) const {
    if (pid <= 4) {
        info.user = "NT AUTHORITY\\SYSTEM";
        return;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return;

    if (processBirth(hProc) != info.startTime) {
        CloseHandle(hProc);
        return;
    }
    PowerState power{};
    if (fnGetProcInfo_ && fnGetProcInfo_(hProc, kPowerThrottling, &power, sizeof(power)))
        info.efficiencyMode = (power.control & power.state & kExecutionSpeed) != 0;

    std::wstring path(512, L'\0');
    for (;;) {
        DWORD length = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(hProc, 0, path.data(), &length)) {
            info.path = wideToUtf8Len(path.data(), length);
            break;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || path.size() >= 32768) break;
        path.resize(path.size() * 2);
    }

    info.cmdline = queryProcessCmdline(hProc);
    info.user    = queryProcessUser(hProc);

    int priority = priorityValue(hProc);
    if (priority != -99) info.priority = priority;

    DWORD_PTR procMask = 0, sysMask = 0;
    if (GetProcessAffinityMask(hProc, &procMask, &sysMask)) {
        info.affinityMask = static_cast<uint64_t>(procMask);
    }

    CloseHandle(hProc);
}

void WindowsProcessManager::update() {
    if (!fnNtQuerySysInfo_) return;

    auto now = std::chrono::steady_clock::now();
    double wallDeltaSec = hasPrevSample_
        ? std::chrono::duration<double>(now - prevWall_).count()
        : 0.0;

    constexpr ULONG slack = 64 * 1024;
    ULONG bufSize = queryBytes_;
    ULONG retLen = 0;
    // NtQuerySystemInformation writes the complete table. Do not clear
    // a megabyte of scratch memory before each call or retain it afterwards.
    std::unique_ptr<BYTE[]> buf;
    LONG status = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        buf = std::make_unique_for_overwrite<BYTE[]>(bufSize);
        retLen = 0;
        status = fnNtQuerySysInfo_(kSysProcInfoClass, buf.get(), bufSize, &retLen);
        if (status == kStatusInfoLengthMismatch) {
            const uint64_t next = retLen > bufSize ? uint64_t{retLen} + slack : uint64_t{bufSize} * 2;
            if (next > MAXDWORD) return;
            bufSize = static_cast<ULONG>(next);
            continue;
        }
        break;
    }
    if (status < 0 || retLen < sizeof(RmSystemProcessInfo) || retLen > bufSize) return;
    // Avoid another full kernel enumeration next tick. Shrink after a burst
    // and bound the hint independently of how large a live query can grow.
    queryBytes_ = std::clamp<ULONG>(retLen && retLen <= MAXDWORD - slack ? retLen + slack : bufSize,
                                    512 * 1024, 16 * 1024 * 1024);

    MEMORYSTATUSEX memStat{};
    memStat.dwLength = sizeof(memStat);
    uint64_t totalPhysMem = GlobalMemoryStatusEx(&memStat) ? memStat.ullTotalPhys : 0;

    ProcessSnapshot newSnap;
    newSnap.enumerationStarted = now;
    // update() is the sole writer. Readers only copy snap_ under mtx_.
    // Controls invalidate metadata under cacheMutex_ without resetting rates.
    std::lock_guard<std::mutex> cacheLock(cacheMutex_);
    const auto expected = std::max<size_t>(350, prevSamples_.size() + 16);
    newSnap.processes.reserve(expected);
    if (prevSamples_.empty()) prevSamples_.reserve(expected);
    size_t offset = 0;
    while (offset + sizeof(RmSystemProcessInfo) <= retLen) {
        auto* spi = reinterpret_cast<const RmSystemProcessInfo*>(buf.get() + offset);
        DWORD pid  = static_cast<DWORD>(reinterpret_cast<uintptr_t>(spi->UniqueProcessId));
        DWORD ppid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(spi->InheritedFromUniqueProcessId));

        auto& info = newSnap.processes.emplace_back();
        info.pid     = static_cast<int>(pid);
        info.ppid    = static_cast<int>(ppid);
        info.threads = static_cast<int>(spi->NumberOfThreads);
        info.handles = static_cast<int>(spi->HandleCount);

        if (spi->ImageName.Buffer && spi->ImageName.Length > 0) {
            info.name = wideToUtf8Len(spi->ImageName.Buffer,
                                      spi->ImageName.Length / sizeof(WCHAR));
        } else if (pid == 0) {
            info.name = "System Idle Process";
        } else {
            info.name = "System";
        }

        const auto birth = spi->CreateTime.QuadPart;
        if (birth > 0) info.startTime = static_cast<uint64_t>(birth);
        auto [entry, inserted] = prevSamples_.try_emplace(pid);
        auto& last = entry->second;
        const ProcessInfo* old = nullptr;
        if (!inserted && info.startTime && last.row < snap_.processes.size()) {
            const auto& candidate = snap_.processes[last.row];
            if (candidate.pid == info.pid && candidate.startTime == info.startTime)
                old = &candidate;
        }
        info.isProtected = old && old->name == info.name ? old->isProtected
                            : (pid == selfPid_ || isCriticalProcess(pid, info.name));

        // Memory (all available directly from kernel struct, even for protected processes!)
        info.memoryBytes        = static_cast<uint64_t>(spi->WorkingSetSize);
        info.residentKnown = true;
        info.privateMemoryBytes = static_cast<uint64_t>(spi->PrivatePageCount);
        if (spi->WorkingSetPrivateSize.QuadPart > 0)
            info.privateWorkingSetBytes = static_cast<uint64_t>(spi->WorkingSetPrivateSize.QuadPart);
        if (totalPhysMem > 0) {
            info.memoryPercent = std::clamp(
                static_cast<float>(info.memoryBytes) * 100.0f / static_cast<float>(totalPhysMem),
                0.0f, 100.0f);
        }

        // Cumulative I/O
        uint64_t readTotal  = (spi->ReadTransferCount.QuadPart  > 0)
                              ? static_cast<uint64_t>(spi->ReadTransferCount.QuadPart)  : 0;
        uint64_t writeTotal = (spi->WriteTransferCount.QuadPart > 0)
                              ? static_cast<uint64_t>(spi->WriteTransferCount.QuadPart) : 0;
        info.totalReadBytes  = readTotal;
        info.totalWriteBytes = writeTotal;

        // CPU & I/O deltas guarded by CreateTime (prevents underflow on recycled PIDs!)
        const auto kernel = spi->KernelTime.QuadPart;
        const auto user = spi->UserTime.QuadPart;
        if (old && wallDeltaSec > 0.001) {
            if (kernel >= last.kernelTime && user >= last.userTime) {
                info.cpuRateKnown = true;
                const double cpuSec = (static_cast<double>(kernel - last.kernelTime) +
                                       static_cast<double>(user - last.userTime)) / 1.0e7;
                info.cpuPercent = std::clamp(
                    static_cast<float>(cpuSec / (wallDeltaSec * numProcessors_) * 100.0),
                    0.0f, 100.0f);
            }
            if (readTotal >= old->totalReadBytes && writeTotal >= old->totalWriteBytes) {
                info.ioRateKnown = true;
                info.readBytesPerSec = static_cast<int64_t>((readTotal - old->totalReadBytes) / wallDeltaSec);
                info.writeBytesPerSec = static_cast<int64_t>((writeTotal - old->totalWriteBytes) / wallDeltaSec);
            }
        }

        if (!countersOnly_) {
            if (old && last.metadataValid) {
                info.path = old->path;
                info.cmdline = old->cmdline;
                info.user = old->user;
                info.priority = old->priority;
                info.affinityMask = old->affinityMask;
                info.efficiencyMode = old->efficiencyMode;
            } else {
                queryStaticMeta(pid, info);
            }
        }
        last = {newSnap.processes.size() - 1, kernel, user, !countersOnly_, true};

        if (info.cpuPercent > 0.01f) {
            info.state = 'R';
            ++newSnap.runningProcesses;
        } else {
            info.state = 'S';
            ++newSnap.sleepingProcesses;
        }

        newSnap.totalThreads += info.threads;
        newSnap.totalHandles += info.handles;

        if (spi->NextEntryOffset == 0) break;
        offset += spi->NextEntryOffset;
    }

    for (auto it = prevSamples_.begin(); it != prevSamples_.end();) {
        if (!it->second.seen) it = prevSamples_.erase(it);
        else {
            it->second.seen = false;
            ++it;
        }
    }
    for (auto it = restoreHighQos_.begin(); it != restoreHighQos_.end();) {
        const auto current = prevSamples_.find(it->first);
        if (current == prevSamples_.end() ||
            newSnap.processes[current->second.row].startTime != it->second)
            it = restoreHighQos_.erase(it);
        else ++it;
    }
    newSnap.totalProcesses = static_cast<int>(newSnap.processes.size());

    {
        std::lock_guard<std::mutex> lock(mtx_);
        std::swap(snap_, newSnap);
        prevWall_      = now;
        hasPrevSample_ = true;
    }
}

ProcessSnapshot WindowsProcessManager::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

int WindowsProcessManager::foregroundPid() const {
    DWORD pid = 0;
    HWND window = GetForegroundWindow();
    if (window) GetWindowThreadProcessId(window, &pid);
    // Unknown foreground during a focus transition. Suspend automatic restraints.
    return pid ? static_cast<int>(pid) : -1;
}

HANDLE WindowsProcessManager::openControlled(int pid, uint64_t startTime, DWORD rights) const {
    if (pid <= 4 || static_cast<DWORD>(pid) == selfPid_) return nullptr;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto& processes = snap_.processes;
        auto current = std::find_if(processes.begin(), processes.end(),
                                    [pid](const auto& p) { return p.pid == pid; });
        if (current == processes.end() || current->isProtected || !current->startTime ||
            (startTime && current->startTime != startTime)) return nullptr;
        startTime = current->startTime;
    }
    HANDLE h = OpenProcess(rights | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return nullptr;
    // Verify on the same handle used for the mutation, closing the PID-reuse race.
    if (processBirth(h) != startTime) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

bool WindowsProcessManager::refreshScheduling(ProcessInfo& process) const {
    HANDLE h = openControlled(process.pid, process.startTime, 0);
    if (!h) return false;
    int priority = priorityValue(h);
    DWORD_PTR mask = 0, system = 0;
    process.affinityMask = GetProcessAffinityMask(h, &mask, &system) ? mask : 0;
    PowerState power{};
    if (fnGetProcInfo_ && fnGetProcInfo_(h, kPowerThrottling, &power, sizeof(power)))
        process.efficiencyMode = (power.control & power.state & kExecutionSpeed) != 0;
    CloseHandle(h);
    if (priority < -2 || priority > 2) return false;
    process.priority = priority;
    return true;
}

bool WindowsProcessManager::killProcess(int pid, uint64_t startTime) {
    HANDLE h = openControlled(pid, startTime, PROCESS_TERMINATE);
    if (!h) return false;
    BOOL ok = TerminateProcess(h, 1);
    CloseHandle(h);
    return ok != 0;
}

bool WindowsProcessManager::setProcessPriority(int pid, int priority, uint64_t startTime) {
    DWORD priClass = NORMAL_PRIORITY_CLASS;
    switch (priority) {
        case -2: priClass = IDLE_PRIORITY_CLASS;         break;
        case -1: priClass = BELOW_NORMAL_PRIORITY_CLASS; break;
        case  0: priClass = NORMAL_PRIORITY_CLASS;       break;
        case  1: priClass = ABOVE_NORMAL_PRIORITY_CLASS; break;
        case  2: priClass = HIGH_PRIORITY_CLASS;         break;
        default: return false;
    }

    std::lock_guard<std::mutex> lock(cacheMutex_);
    HANDLE h = openControlled(pid, startTime, PROCESS_SET_INFORMATION);
    if (!h) return false;
    BOOL ok = SetPriorityClass(h, priClass);
    CloseHandle(h);
    if (ok) invalidateMetadata(pid);
    return ok != 0;
}

bool WindowsProcessManager::setProcessAffinity(int pid, uint64_t mask, uint64_t startTime) {
    if (!mask || GetActiveProcessorGroupCount() > 1) return false;
    std::lock_guard<std::mutex> lock(cacheMutex_);
    HANDLE h = openControlled(pid, startTime, PROCESS_SET_INFORMATION);
    if (!h) return false;
    DWORD_PTR current = 0, system = 0;
    bool ok = GetProcessAffinityMask(h, &current, &system) &&
              (mask & static_cast<uint64_t>(system)) == mask &&
              SetProcessAffinityMask(h, static_cast<DWORD_PTR>(mask));
    CloseHandle(h);
    if (ok) invalidateMetadata(pid);
    return ok;
}

bool WindowsProcessManager::setProcessEfficiencyMode(int pid, bool enable, uint64_t startTime) {
    if (!fnGetProcInfo_ || !fnSetProcInfo_) return false;
    std::lock_guard<std::mutex> lock(cacheMutex_);
    HANDLE h = openControlled(pid, startTime, PROCESS_SET_INFORMATION);
    if (!h) return false;
    PowerState power{};
    if (!fnGetProcInfo_(h, kPowerThrottling, &power, sizeof(power))) {
        CloseHandle(h);
        return false;
    }

    // EcoQoS and priority are separate policies. Preserve unrelated flags and
    // return execution speed to the OS unless HighQoS was explicitly selected.
    const uint64_t birth = processBirth(h);
    const bool high = (power.control & kExecutionSpeed) && !(power.state & kExecutionSpeed);
    auto prior = restoreHighQos_.find(pid);
    if (enable || (prior != restoreHighQos_.end() && prior->second == birth))
        power.control |= kExecutionSpeed;
    else
        power.control &= ~kExecutionSpeed;
    if (enable) power.state |= kExecutionSpeed;
    else power.state &= ~kExecutionSpeed;

    bool ok = fnSetProcInfo_(h, kPowerThrottling, &power, sizeof(power)) != 0;
    CloseHandle(h);
    if (ok) {
        if (enable && high) restoreHighQos_[pid] = birth;
        if (!enable) restoreHighQos_.erase(pid);
        invalidateMetadata(pid);
    }
    return ok;
}

#endif // _WIN32
