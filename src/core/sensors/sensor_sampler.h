#pragma once

#include "../poll_worker.h"
#include "sensors_common.h"

namespace rm {

// The provider updates both snapshots in one operation. Its owner reads
// both before publication so battery and thermal data cannot cross polls.
struct SensorBatch {
    using Provider = Sensors;
    // A cheap status read is a poor predictor of a firmware refresh.
    // Reserve room for the observed ~67 ms refresh and Windows wake jitter.
    static constexpr std::chrono::milliseconds minimumLead{95};
    PowerSnapshot power;
    SensorsSnapshot sensors;

    SampleWindow& window() { return sensors; }

    static SensorBatch read(Sensors& provider, uint64_t sequence) {
        using namespace std::chrono;
        const auto started = steady_clock::now();
        provider.update();
        SensorBatch batch{provider.powerSnapshot(), provider.sensorsSnapshot()};
        batch.sensors.completed = steady_clock::now();
        batch.sensors.completedUtcUs = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        batch.sensors.started = started;
        batch.sensors.sequence = sequence;
        return batch;
    }

    // Only a new, recent observation is allowed to reach analytics and
    // recording. Expiry breaks any outstanding sustained alert.
    void publish(MetricData& data, std::chrono::steady_clock::time_point oldest,
                 std::chrono::steady_clock::time_point& previous) && {
        if (!readyForSample(sensors, data.sensors, oldest, previous)) return;
        data.power = std::move(power);
        data.sensors = std::move(sensors);
        data.cpu.temperature = data.sensors.firstZoneC;
    }
};

using SensorSampler = PollWorker<SensorBatch>;

} // namespace rm
