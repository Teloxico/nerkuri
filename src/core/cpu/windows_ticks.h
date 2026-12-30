#pragma once
#ifdef _WIN32
#include <windows.h>
#include <span>

namespace rm {
struct CpuTicks {
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
};

// The ordinary class-8 query and GetSystemTimes can be scoped to the current
// processor group. Read all groups without moving the thread or changing affinity.
inline auto processorGroupQuery() {
    using Query = LONG (NTAPI*)(ULONG, void*, ULONG, void*, ULONG, ULONG*);
    static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQuerySystemInformationEx")));
    return query;
}

inline bool readProcessorGroups(std::span<CpuTicks> result) {
    const auto query = processorGroupQuery();
    if (!query) return false;
    const auto groups = GetActiveProcessorGroupCount();
    for (USHORT group=0; group<groups; ++group) {
        const auto n = GetActiveProcessorCount(group);
        if (!n || n > result.size()) return false;
        ULONG returned{};
        auto bytes = static_cast<ULONG>(n * sizeof(CpuTicks));
        if (query(8,&group,sizeof group,result.data(),bytes,&returned)<0 ||
            returned != bytes) return false;
        result = result.subspan(n);
    }
    return result.empty() && groups == GetActiveProcessorGroupCount();
}
}
#endif
