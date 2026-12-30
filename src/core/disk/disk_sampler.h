#pragma once

#include "../poll_worker.h"
#include "disk_common.h"

namespace rm {

// Volume discovery, I/O counters and slower storage temperature queries
// share one provider and hotplug cache. Keep them on the same worker.
struct DiskBatch {
    using Provider = Disk;
    static constexpr std::chrono::milliseconds minimumLead{25};
    DiskSnapshot snapshot;

    SampleWindow& window() { return snapshot; }

    static DiskBatch read(Disk& provider, uint64_t sequence) {
        using namespace std::chrono;
        const auto started = steady_clock::now();
        provider.update();
        DiskBatch batch{provider.snapshot()};
        batch.snapshot.completed = steady_clock::now();
        batch.snapshot.completedUtcUs = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        batch.snapshot.started = started;
        batch.snapshot.sequence = sequence;
        return batch;
    }
};

using DiskSampler = PollWorker<DiskBatch>;

} // namespace rm
