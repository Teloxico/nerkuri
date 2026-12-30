#include "network_common.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>

std::vector<NetworkOwner> networkOwners(const NetworkSnapshot& s) {
    std::vector<NetworkOwner> owners;
    std::unordered_map<int,size_t> index;
    auto owner = [&](int pid, uint64_t birth, const std::string& name) -> NetworkOwner* {
        if (pid <= 0) return nullptr;
        auto [it,added] = index.try_emplace(pid,owners.size());
        if (added) owners.push_back({pid,birth,name});
        auto& o = owners[it->second];
        if (o.pid && o.start && birth && o.start != birth) o.pid = 0; // conflicting identities
        if (!o.pid) return nullptr;
        if (o.name.empty()) o.name = name;
        if (!o.start) o.start = birth;
        return &o;
    };
    for (const auto& c : s.connections) {
        if (auto* o = owner(c.pid,c.startTime,c.processName)) {
            if (c.protocol.starts_with("UDP")) ++o->udp;
            else if (c.protocol.starts_with("TCP")) ++o->tcp;
            if (c.state=="ESTABLISHED") ++o->established;
        }
    }
    for (const auto& r : s.tcpByProcess) {
        if (!std::isfinite(r.ackedBytesPerSec) || !std::isfinite(r.receivedBytesPerSec) ||
            r.ackedBytesPerSec<0 || r.receivedBytesPerSec<0) continue;
        if (auto* o = owner(r.pid,r.startTime,r.processName)) {
            o->sampled = r.sampledConnections;
            o->sent = r.ackedBytesPerSec;
            o->received = r.receivedBytesPerSec;
        }
    }
    std::erase_if(owners,[](auto& o){ return !o.pid; });
    std::sort(owners.begin(),owners.end(),[](const auto& x,const auto& y) {
        const auto a=x.sent+x.received, b=y.sent+y.received;
        if (a!=b) return a>b;
        if (x.established!=y.established) return x.established>y.established;
        return x.pid<y.pid;
    });
    return owners;
}
