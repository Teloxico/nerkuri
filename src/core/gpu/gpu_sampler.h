#pragma once

#include "gpu_common.h"

#include "../poll_worker.h"

namespace rm {

struct GpuBatch {
    using Provider = GPU;
    static constexpr std::chrono::milliseconds minimumLead{0};
    SampleWindow& window() { return adapters; }

    GpuSnapshot adapters;
    std::unordered_map<int, ProcessGpuUsage> owners;
    int64_t startedUtcUs = 0;

    static GpuBatch read(GPU& provider, uint64_t sequence, bool includeOwners = true) {
        using namespace std::chrono;
        const auto utc = [] { return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count(); };
        GpuBatch result;
        const auto start = steady_clock::now();
        result.startedUtcUs = utc();
        provider.update();
        result.adapters = provider.snapshot();
        if (includeOwners) result.owners = provider.perProcessGpu();
        result.adapters.completed = steady_clock::now();
        result.adapters.completedUtcUs = utc();
        result.adapters.started = start;
        result.adapters.sequence = sequence;
        return result;
    }

    void mergeWindowsOwners(ProcessSnapshot& table) const {
        // Native creation times are 100 ns FILETIME ticks. The process
        // must span the entire driver query, including a slow power read.
        constexpr uint64_t epoch = 11644473600000000ULL;
        const uint64_t cutoff = (epoch + startedUtcUs) * 10;
        const bool reliable = startedUtcUs > 0 && table.enumerationStarted >= adapters.completed;
        for (auto& p : table.processes) {
            p.busiestAdapter = 0;
            p.gpuPercent = -1;
            p.gpuMemoryBytes = 0;
            if (!reliable || !p.startTime || p.startTime > cutoff) continue;
            if (auto it = owners.find(p.pid); it != owners.end()) {
                p.busiestAdapter = it->second.busiestAdapter;
                p.gpuPercent = it->second.utilizationPct;
                p.gpuMemoryBytes = it->second.vramBytes;
            }
        }
    }
};

using GpuSampler = PollWorker<GpuBatch>;

} // namespace rm
