#pragma once
#ifdef _WIN32
#include <memory>
#include <cstdint>
struct MetricData;

// UI-thread only. No overlay, timers or profiler while disabled.
class GameHud {
public:
    GameHud();
    ~GameHud();
    void settings(const MetricData& data, bool paused);
    void update(const MetricData& data, bool paused);
    void stop();
    bool active() const { return state_ != nullptr; }
private:
    struct State;
    std::unique_ptr<State> state_;
    int target_ = -1, corner_ = 0, opacity_ = 85, scale_ = 100;
    uint64_t birth_ = 0;
    struct Fields {
        bool fps=true, low=true, timing=false, display=true, split=true, resolution=true;
        bool cpu=true, gpu=true, ram=true, cpuName=false, gpuName=false;
        bool videoMemory=false, temperature=false, clocks=false, power=false;
        bool anyFrame() const { return fps || low || timing || display || split; }
        bool anyResource() const {
            return cpu || gpu || ram || cpuName || gpuName || videoMemory || temperature || clocks || power;
        }
    } fields_;
    bool frames_ = true;
    uint64_t pinnedAdapter_ = 0;
    const char* message_ = nullptr;
};
#endif
