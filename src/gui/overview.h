#pragma once

#include "../core/metrics.h"
#include <array>
#include <cmath>
#include <cstddef>

// Indexes belong to one UI snapshot. Inserting into a fixed shortlist avoids
// copying strings or sorting the entire process table during mouse movement.
struct OverviewLeaders {
    std::array<std::size_t,8> rows{};
    int count=0;
    bool byMemory=false;

    static const ProcessTcpTraffic* traffic(const ProcessInfo& p,const NetworkSnapshot& network) {
        if(!p.startTime || p.pid<=0) return nullptr;
        // macOS reports process deltas independently of socket counts.
        for(const auto& flow:network.tcpByProcess) {
            if(flow.pid!=p.pid || flow.startTime!=p.startTime) continue;
            if(network.trafficKind!="process_bytes" && flow.sampledConnections<=0) continue;
            if(std::isfinite(flow.receivedBytesPerSec) && flow.receivedBytesPerSec>=0 &&
               std::isfinite(flow.ackedBytesPerSec) && flow.ackedBytesPerSec>=0) return &flow;
        }
        return nullptr;
    }

    void rank(const ProcessSnapshot& snapshot,bool memory) {
        const auto& processes=snapshot.processes;
        count=0;
        byMemory=memory;
        auto ahead=[&](const ProcessInfo& a,const ProcessInfo& b) {
            if(memory) {
                if(a.memoryBytes!=b.memoryBytes) return a.memoryBytes>b.memoryBytes;
            } else if(a.cpuPercent!=b.cpuPercent) return a.cpuPercent>b.cpuPercent;
            return a.pid<b.pid;
        };
        for(std::size_t i=0;i<processes.size();++i) {
            const auto& p=processes[i];
            if(p.pid<=0) continue; // includes the Windows idle pseudo-process
            if(memory ? !p.residentKnown : (!p.cpuRateKnown || !std::isfinite(p.cpuPercent) || p.cpuPercent<0)) continue;
            if(count==int(rows.size()) && !ahead(p,processes[rows.back()])) continue;
            if(count<int(rows.size())) ++count;
            int n=count-1;
            while(n>0 && ahead(p,processes[rows[n-1]])) {
                rows[n]=rows[n-1];
                --n;
            }
            rows[n]=i;
        }
    }
};
