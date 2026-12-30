#include "memory_common.h"
#include <algorithm>
#include <array>

void Memory::rankProcesses(MemorySnapshot& memory, const ProcessSnapshot& processes) {
    // Bounded insertion keeps the hot path allocation-free until the five
    // winning names are known. Do not copy the complete process table.
    std::array<const ProcessInfo*,5> top{};
    for (const auto& process : processes.processes) {
        if (process.pid <= 0 || !process.memoryBytes) continue;
        const auto* candidate = &process;
        for (auto& slot : top) {
            if (!slot || candidate->memoryBytes > slot->memoryBytes ||
                (candidate->memoryBytes == slot->memoryBytes && candidate->pid < slot->pid))
                std::swap(candidate,slot);
            if (!candidate) break;
        }
    }
    memory.topProcesses.clear();
    memory.topProcesses.reserve(top.size());
    for (auto* p : top)
        if (p) memory.topProcesses.push_back({p->name,p->pid,p->memoryBytes});
    memory.topProcessName = top[0] ? top[0]->name : "";
    memory.topProcessMemory = top[0] ? top[0]->memoryBytes : 0;
}
