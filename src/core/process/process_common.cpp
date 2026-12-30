/**
 * @file process_common.cpp
 * @brief Shared cross-platform process management helpers (safe process tree termination).
 */

#include "process_common.h"

#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

int ProcessManager::killProcessTree(int rootPid, uint64_t startTime) {
    if (rootPid <= 1) return 0;

    ProcessSnapshot snap = snapshot();
    std::unordered_map<int, const ProcessInfo*> byPid;
    std::unordered_map<int, std::vector<int>>   children;
    byPid.reserve(snap.processes.size());

    for (const auto& p : snap.processes) {
        byPid[p.pid] = &p;
        if (p.ppid > 0 && p.ppid != p.pid) {
            children[p.ppid].push_back(p.pid);
        }
    }

    auto rootIt = byPid.find(rootPid);
    if (rootIt == byPid.end() || rootIt->second->isProtected ||
        (startTime && startTime != rootIt->second->startTime)) return 0;

    // Post-order DFS traversal with cycle guard: terminate children before parent
    std::vector<int> postOrder;
    std::unordered_set<int> visited;

    std::function<void(int)> dfs = [&](int pid) {
        if (!visited.insert(pid).second) return;
        auto cit = children.find(pid);
        if (cit != children.end()) {
            for (int childPid : cit->second) {
                const auto* child = byPid.at(childPid);
                // A lingering parent PID can point at an unrelated, newer process.
                if (child->isProtected || (child->startTime && child->startTime < byPid.at(pid)->startTime))
                    continue;
                dfs(childPid);
            }
        }
        auto pit = byPid.find(pid);
        if (pit != byPid.end() && !pit->second->isProtected) {
            postOrder.push_back(pid);
        }
    };

    dfs(rootPid);

    int killed = 0;
    for (int pid : postOrder) {
        if (killProcess(pid, byPid.at(pid)->startTime)) ++killed;
    }
    return killed;
}
