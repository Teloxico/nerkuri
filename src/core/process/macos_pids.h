#pragma once

#ifdef __APPLE__
#include <libproc.h>
#include <limits>
#include <vector>

namespace rm {

// libproc accepts a byte length but returns a PID count on BOTH calls.
// Retry a full buffer in case more processes appeared between the calls.
inline std::vector<pid_t> macPids() {
    const int count = proc_listallpids(nullptr, 0);
    if (count <= 0) return {};

    std::vector<pid_t> pids;
    size_t capacity = static_cast<size_t>(count) + 64;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (capacity > std::numeric_limits<int>::max() / sizeof(pid_t)) return {};
        pids.resize(capacity);
        const int written = proc_listallpids(pids.data(), static_cast<int>(capacity * sizeof(pid_t)));
        if (written <= 0 || static_cast<size_t>(written) > capacity) return {};
        pids.resize(static_cast<size_t>(written));
        if (pids.size() < capacity) break;
        capacity *= 2;
    }
    return pids;
}

} // namespace rm
#endif
