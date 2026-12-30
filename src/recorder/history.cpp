#include "recording.h"
#include "../core/network/network_common.h"
#include "../core/process/process_common.h"
#include "../core/gpu/gpu_sampler.h"
#include "../core/gpu/accelerator.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace rm::recorder {
using namespace std::chrono;
using enum HistoryType;

void HistoryPlan::validate() const {
    if ((endpoints && !traffic) || (estats && !traffic) ||
        intervalMs<1000 || intervalMs>3600000 || !limit || limit>256)
        throw std::invalid_argument("invalid history selection, interval or row limit");
#ifndef _WIN32
    if (estats) throw std::invalid_argument("ESTATS requires Windows");
#endif
}

std::span<const std::string_view> historyFields(HistoryType t) {
    using S=std::string_view;
    static constexpr S timeline[]{"cpu_percent","memory_percent","swap_percent","tx_Bps","rx_Bps",
        "read_Bps","write_Bps","gpu_percent","battery_percent","visible_owners","visible_sockets",
        "visible_processes","visible_gpus","row_limit","missed","interval_ms"};
    static constexpr S traffic[]{"outbound_Bps","received_Bps","matched_sockets","tcp","udp","established"};
    static constexpr S endpoint[]{"local_port","remote_port","outbound_Bps","received_Bps","rtt_ms","retransmits"};
    static constexpr S process[]{"cpu_percent","resident_B","threads","read_Bps","write_Bps","gpu_percent","gpu_memory_B"};
    static constexpr S gpu[]{"load_percent","memory_B","shared_B","temperature_C","power_W","clock_MHz","busiest_percent"};
    static constexpr S npu[]{"load_percent","clock_MHz","temperature_C"};
    switch(t) {
        case Timeline: return timeline;
        case Traffic: return traffic;
        case Endpoints: return endpoint;
        case Processes: return process;
        case Gpu: return gpu;
        case Npu: return npu;
    }
    throw std::invalid_argument("invalid history type");
}

std::vector<HistoryRow> captureHistory(const MetricData& d, const HistoryPlan& p, bool dashboard,
                                       bool warmup, uint64_t missed) {
    p.validate();
    const auto utc=duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
    const auto mono=duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    std::vector<HistoryRow> rows;
    rows.reserve(1+p.limit*(p.traffic+p.endpoints+p.processes)+std::min<size_t>(16,d.gpu.gpus.size()));
    auto add = [&](HistoryType type) -> HistoryRow& {
        auto& r=rows.emplace_back();
        r.utc=utc;
        r.mono=mono;
        r.type=type;
        return r;
    };
    const auto& n=d.network;
    auto owners=p.traffic ? networkOwners(n) : std::vector<NetworkOwner>{};
    auto& summary=add(Timeline);
    summary.source=dashboard ? "gui" : "recorder";
    summary.status=p.traffic ? n.trafficStatus : "disabled";
    auto& v=summary.values;
    if (dashboard) {
        v[0]=d.cpu.totalUsage;
        v[1]=d.memory.usagePercent;
        v[2]=d.memory.swapPercent;
        if (!warmup && !n.interfaces.empty()) { v[3]=n.totalUploadRate; v[4]=n.totalDownloadRate; }
        if (!warmup && d.disk.hasRates()) { v[5]=d.disk.totalReadRate; v[6]=d.disk.totalWriteRate; }
        if (!d.sensors.pending && !d.sensors.failed && d.power.hasBattery &&
            d.power.chargePercent >= 0 && d.power.chargePercent <= 100)
            v[8]=d.power.chargePercent;
    }
    if (p.traffic) { v[9]=owners.size(); v[10]=n.connections.size(); }
    if (p.processes) v[11]=d.process.processes.size();
    if (p.gpu) {
        v[12]=d.gpu.gpus.size();
        for (const auto& g:d.gpu.gpus) v[7]=std::max(v[7],double(g.utilization));
    }
    v[13]=p.limit; v[14]=double(missed); v[15]=p.intervalMs;
    for (size_t i=0;i<std::min<size_t>(p.limit,owners.size());++i) {
        const auto& o=owners[i];
        auto& r=add(Traffic);
        r.pid=o.pid; r.start=o.start; r.name=o.name; r.source=n.trafficKind;
        r.status=warmup || o.sent<0 ? "ownership_only" : n.trafficStatus.starts_with("cached") ? "cached" : "measured";
        if (!warmup) {
            r.values[0]=o.sent; r.values[1]=o.received;
            if (n.trafficKind!="process_bytes") r.values[2]=o.sampled;
        }
        r.values[3]=o.tcp; r.values[4]=o.udp; r.values[5]=o.established;
    }
    if (p.endpoints) {
        // Prefer active remote destinations over listeners when the cap is reached.
        unsigned count=0;
        for (bool remote : {true,false}) for (const auto& c:n.connections) {
            if (count>=p.limit) break;
            if ((c.remotePort!=0)!=remote) continue;
            auto& r=add(Endpoints);
            r.pid=std::max(0,c.pid); r.start=c.startTime; r.name=c.processName;
            r.source=c.protocol; r.status=c.state; r.local=c.localAddr; r.remote=c.remoteAddr;
            r.values[0]=c.localPort;
            if (c.remotePort) r.values[1]=c.remotePort;
            if (!warmup) { r.values[2]=c.ackedBytesPerSec; r.values[3]=c.receivedBytesPerSec; }
            r.values[4]=c.rttMs; r.values[5]=double(c.totalRetrans);
            ++count;
        }
    }
    if (p.processes) {
        std::vector<const ProcessInfo*> ranked;
        ranked.reserve(d.process.processes.size());
        for (const auto& proc:d.process.processes) if (proc.pid>0) ranked.push_back(&proc);
        const auto k=std::min<size_t>(p.limit,ranked.size());
        std::partial_sort(ranked.begin(),ranked.begin()+k,ranked.end(),[](auto* a,auto* b) {
            if (a->cpuPercent!=b->cpuPercent) return a->cpuPercent>b->cpuPercent;
            if (a->memoryBytes!=b->memoryBytes) return a->memoryBytes>b->memoryBytes;
            return a->pid<b->pid;
        });
        for (size_t i=0;i<k;++i) {
            const auto& proc=*ranked[i];
            auto& r=add(Processes);
            r.name=proc.name; r.pid=proc.pid; r.start=proc.startTime;
            r.source="os"; r.status=warmup ? "warmup" : "sample";
            if (!warmup && proc.cpuRateKnown) r.values[0]=proc.cpuPercent;
            if (!warmup && proc.ioRateKnown) {
                r.values[3]=double(proc.readBytesPerSec); r.values[4]=double(proc.writeBytesPerSec);
            }
            if (proc.residentKnown) r.values[1]=double(proc.memoryBytes);
            if (proc.threads>0) r.values[2]=proc.threads;
            if (proc.gpuPercent>0) r.values[5]=proc.gpuPercent;
            if (proc.gpuMemoryBytes) r.values[6]=double(proc.gpuMemoryBytes);
        }
    }
    if (p.gpu) for (size_t i=0;i<std::min<size_t>(p.limit,d.gpu.gpus.size());++i) {
        const auto& g=d.gpu.gpus[i];
        auto& r=add(Gpu);
        // Keep the batch monotonic key for joins with process and timeline
        // rows. The GPU row's UTC is the actual driver read completion.
        if (d.gpu.sequence) r.utc=d.gpu.completedUtcUs;
        r.name=g.name; r.source=g.vendor; r.status=g.busiestEngine;
        r.values[0]=g.utilization;
        if (g.memoryKnown) r.values[1]=double(g.memoryUsed);
        if (g.sharedMemoryKnown) r.values[2]=double(g.sharedMemoryUsed);
        r.values[3]=g.temperature; r.values[4]=g.powerWatts;
        if (g.clockMHz>0) r.values[5]=g.clockMHz;
        r.values[6]=g.busiestEnginePct;
    }
    return rows;
}

struct DetailSampler::State {
    HistoryPlan plan;
    std::unique_ptr<Network> network;
    std::unique_ptr<ProcessManager> processes;
    std::unique_ptr<GPU> gpu;
    uint64_t gpuSequence = 0;
    std::unique_ptr<AcceleratorSampler> npu;
    bool first=true;
};
DetailSampler::DetailSampler(const HistoryPlan& p):s_(std::make_unique<State>()) {
    p.validate();
    s_->plan=p;
    if (p.traffic) {
        s_->network=createNetwork();
        if (!s_->network) throw std::runtime_error("no network provider");
        s_->network->setTrafficInterval(static_cast<unsigned>(p.intervalMs));
        s_->network->setEstatsOptIn(p.estats);
        s_->network->setTrafficEnabled(true);
    }
    if (p.processes) {
        s_->processes=createProcessManager();
        if (!s_->processes) throw std::runtime_error("no process provider");
        s_->processes->useCountersOnly();
    }
    if (p.gpu) s_->gpu=createGPU();
    if (p.npu) s_->npu=std::make_unique<AcceleratorSampler>();
}
DetailSampler::~DetailSampler()=default;
std::vector<HistoryRow> DetailSampler::sample(uint64_t missed) {
    MetricData d;
    if (s_->network) {
        if (missed) {
            s_->network->setTrafficEnabled(false);
            s_->network->setTrafficEnabled(true);
        }
        d.network=s_->network->readTraffic();
    }
    // The standalone recorder already has a dedicated detail thread.
    // Timestamp its GPU rows with the same convention as the GUI.
    GpuBatch gpu;
    if (s_->gpu) gpu = GpuBatch::read(*s_->gpu, ++s_->gpuSequence, bool(s_->processes));
    if (s_->processes) { s_->processes->update(); d.process=s_->processes->snapshot(); }
    if (s_->gpu) {
#ifdef _WIN32
        gpu.mergeWindowsOwners(d.process);
#else
        for (auto& proc:d.process.processes) {
            if (auto it=gpu.owners.find(proc.pid);it!=gpu.owners.end()) {
                proc.gpuPercent=it->second.utilizationPct;
                proc.gpuMemoryBytes=it->second.vramBytes;
            }
        }
#endif
        d.gpu=std::move(gpu.adapters);
    }
    auto rows=captureHistory(d,s_->plan,false,s_->first || missed,missed);
    if (s_->npu) {
        auto devices=s_->npu->sample();
        for (size_t i=0;i<std::min<size_t>(s_->plan.limit,devices.size());++i) {
            const auto& device=devices[i];
            auto& r=rows.emplace_back();
            r.utc=rows.front().utc; r.mono=rows.front().mono;
            r.type=Npu; r.name=device.name; r.source=device.source; r.status=device.status;
            r.values[0]=device.utilization; r.values[1]=device.clockMHz; r.values[2]=device.temperature;
        }
    }
    s_->first=false;
    return rows;
}

struct HistorySink::State {
    std::unique_ptr<Writer> writer;
    std::vector<HistoryRow> pending;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::atomic<bool> error{}, stopped{};
    std::atomic<uint64_t> committed{};
    std::jthread worker;
    explicit State(const Vault& vault) : writer(std::make_unique<Writer>(vault,0)),worker([this](std::stop_token stop){
        try {
            std::vector<HistoryRow> batch;
            for (;;) {
                std::unique_lock lock(mutex);
                ready.wait_for(lock,stop,seconds(1),[&]{return !pending.empty();});
                if (!pending.empty())
                    ready.wait_for(lock,stop,seconds(5),[&]{return pending.size()>=192;});
                lock.unlock();
                const bool done = stop.stop_requested() || writer->shouldStop();
                lock.lock();
                if (done) stopped=true;
                batch.swap(pending);
                lock.unlock();
                if (!batch.empty()) {
                    writer->appendHistory(batch,&committed);
                    batch.clear();
                }
                if (done) break;
            }
        } catch (...) { error=true; }
        writer.reset();
    }) {}
};
HistorySink::HistorySink(const Vault& v):s_(std::make_unique<State>(v)) {}
HistorySink::~HistorySink() { finish(); }
void HistorySink::submit(std::vector<HistoryRow> rows) {
    if (rows.empty() || failed()) return;
    std::lock_guard lock(s_->mutex);
    if (stopped() || failed()) return;
    if (s_->pending.size()+rows.size()>2048) { s_->error=true; return; }
    s_->pending.insert(s_->pending.end(),std::make_move_iterator(rows.begin()),std::make_move_iterator(rows.end()));
    s_->ready.notify_one();
}
bool HistorySink::stopped() const { return s_->stopped.load(); }
bool HistorySink::failed() const { return s_->error.load(); }
uint64_t HistorySink::committed() const { return s_->committed.load(); }
void HistorySink::finish() {
    if (s_->worker.joinable()) {
        s_->worker.request_stop();
        s_->worker.join();
    }
}
}
