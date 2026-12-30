#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace rm::game {

struct Rates {
    double presented{}, displayed{}, meanMs{}, p99Ms{};
    double appDisplayed{}, generated{}, low1{};
    unsigned frames{}, drops{}, lowSamples{};
    bool split{};
    uint64_t chain{}, last{};
};

// PresentMon 2.6.1 --track_frame_type --qpc_time (or legacy v1). Parse by header and count
// from the right: the executable name can contain unquoted commas.
// Keep only numeric timings, partitioned by swap chain. No frame log.
class FrameStream {
    enum class Kind { app, generated, unknown };
    struct Sample {
        uint64_t at;
        double present, display, latency;
        Kind kind;
        bool dropped;
    };
    struct Chain { uint64_t id{}; std::deque<Sample> samples; };
    std::vector<Chain> chains_;
    std::string line_;
    bool skipping_{}, typed_{};
    unsigned columns_{}, pid_;
    uint64_t hz_;
    static constexpr unsigned limit = 8192;

    template<class T>
    static bool parse(std::string_view value, T& out, int base=10) {
        if (value.empty()) return false;
        auto end = value.data()+value.size();
        auto result = std::from_chars(value.data(), end, out, base);
        return result.ec == std::errc{} && result.ptr == end;
    }
    static bool parse(std::string_view value, double& out) {
        if (value.empty()) return false;
        auto end = value.data()+value.size();
        auto result = std::from_chars(value.data(), end, out);
        return result.ec == std::errc{} && result.ptr == end && std::isfinite(out);
    }
public:
    explicit FrameStream(unsigned pid, uint64_t frequency) : pid_(pid), hz_(frequency) {}

    void feed(std::string_view bytes) {
        for (char c : bytes) {
            if (c == '\n') {
                if (!skipping_) consume(line_);
                line_.clear();
                skipping_=false;
            } else if (c!='\r' && !skipping_) {
                if (line_.size()>=4096) skipping_=true;
                else line_+=c;
            }
        }
    }

    bool consume(std::string_view row) {
        if (row.starts_with("Application,ProcessID,")) {
            constexpr std::string_view prefix =
                "Application,ProcessID,SwapChainAddress,Runtime,SyncInterval,PresentFlags,Dropped,"
                "TimeInSeconds,msInPresentAPI,msBetweenPresents,AllowsTearing,PresentMode,"
                "msUntilRenderComplete,msUntilDisplayed,msBetweenDisplayChange,msFlipDelay,";
            const unsigned count = unsigned(std::count(row.begin(),row.end(),','))+1;
            typed_ = row == "Application,ProcessID,SwapChainAddress,PresentRuntime,SyncInterval,"
                "PresentFlags,AllowsTearing,PresentMode,FrameType,TimeInQPC,MsBetweenSimulationStart,"
                "MsBetweenPresents,MsBetweenDisplayChange,MsInPresentAPI,MsRenderPresentLatency,"
                "MsUntilDisplayed,CPUStartQPC,MsBetweenAppStart,MsCPUBusy,MsCPUWait,MsAnimationError,"
                "AnimationTime,MsFlipDelay";
            columns_ = typed_ ? count : row.starts_with(prefix) && row.ends_with(",QPCTime") && count<=32 ? count : 0;
            return false;
        }
        if (!columns_ || row.size()>4096 || !hz_) return false;
        std::array<std::string_view,32> fields;
        for (unsigned i=columns_-1;i>0;--i) {
            auto j=row.rfind(',');
            if (j==std::string_view::npos) return false;
            fields[i]=row.substr(j+1);
            row=row.substr(0,j);
        }
        unsigned pid{}, dropped{};
        uint64_t id{}, tick{};
        double present{}, display{};
        auto address=fields[2];
        if (address.starts_with("0x") || address.starts_with("0X")) address.remove_prefix(2);
        Kind kind=Kind::app;
        double latency=0;
        if (!parse(fields[1],pid) || pid!=pid_ || !parse(address,id,16) ||
            !parse(fields[typed_ ? 9 : columns_-1],tick) || !tick) return false;
        if (typed_) {
            if (fields[8]=="Intel XeSS-FG" || fields[8]=="AMD AFMF") kind=Kind::generated;
            else if (fields[8]!="Application") kind=Kind::unknown;
            if (!parse(fields[11],present) || present<0 || (kind==Kind::app && !present)) return false;
            dropped=fields[15]=="NA" && fields[12]=="NA";
            if (!dropped && ((!parse(fields[15],latency) && fields[15]!="NA") ||
                (!parse(fields[12],display) && fields[12]!="NA") || display<0)) return false;
        } else if (!parse(fields[6],dropped) || dropped>1 ||
                   !parse(fields[9],present) || present<=0 ||
                   (!dropped && (!parse(fields[14],display) || display<0))) return false;
        auto it=std::find_if(chains_.begin(),chains_.end(),[&](auto& c){return c.id==id;});
        if (it==chains_.end()) {
            if (chains_.size()>=8) {
                auto victim=std::min_element(chains_.begin(),chains_.end(),[](auto& a,auto& b){
                    return a.samples.back().at < b.samples.back().at;
                });
                if (tick<=victim->samples.back().at) return false;
                chains_.erase(victim);
            }
            chains_.emplace_back();
            it=std::prev(chains_.end());
            it->id=id;
        }
        auto& q=it->samples;
        // One present can produce several display events at the same
        // QPC timestamp. Only the application contributes a CPU interval.
        if (!q.empty() && tick<q.back().at) return false;
        for (auto i=q.rbegin();i!=q.rend() && i->at==tick;++i) {
            if (i->kind==kind && (kind!=Kind::generated || i->latency==latency)) return false;
        }
        if (!q.empty() && tick-q.back().at>=hz_) q.clear();
        while (!q.empty() && ((tick-q.front().at)/hz_>=10 || q.size()>=limit)) q.pop_front();
        q.push_back({tick,present,display,latency,kind,dropped!=0});
        return true;
    }

    // One second of completed present intervals. Ignore data after a
    // stall; never use the monitor refresh rate or the HUD's own FPS.
    Rates snapshot(uint64_t now) const {
        Rates best;
        // ETW can deliver groups of presents. Advance the statistical
        // window on new events, not each time the UI repaints.
        uint64_t anchor=0;
        for (const auto& chain : chains_) {
            const auto last=chain.samples.back().at;
            if (last<=now) anchor=std::max(anchor,last);
        }
        if (!anchor || now-anchor>=hz_) return best;
        const Chain* main=nullptr;
        for (const auto& chain:chains_) {
            const auto& q=chain.samples;
            if (q.back().at>anchor || now-q.back().at>=hz_) continue;
            unsigned n=0;
            for (auto it=q.rbegin();it!=q.rend() && anchor-it->at<hz_;++it)
                if (it->kind==Kind::app) ++n;
            if (n>=2 && n>best.frames) { best.frames=n; main=&chain; }
        }
        if (!main) return best;
        const auto& q=main->samples;
        best.chain=main->id;
        best.last=q.back().at;
        unsigned shown=0,generated=0,apps=0;
        double presentMs=0,displayMs=0;
        bool unknown=false;
        std::array<double,limit> times;
        for (auto i=q.rbegin();i!=q.rend() && (anchor-i->at)/hz_<10;++i) {
            if (i->kind==Kind::app) times[best.lowSamples++]=i->present;
            if (anchor-i->at>=hz_) continue;
            if (i->kind==Kind::app) {
                presentMs+=i->present;
                if (i->dropped) ++best.drops;
            }
            if (i->display<=0) continue;
            ++shown;
            displayMs+=i->display;
            if (i->kind==Kind::generated) ++generated;
            else if (i->kind==Kind::app) ++apps;
            else unknown=true;
        }
        best.meanMs=presentMs/best.frames;
        best.presented=1000.0/best.meanMs;
        if (shown) {
            best.displayed=1000.0*shown/displayMs;
            // The standard build maps untagged frames to Application.
            // An absent generation tag cannot prove native rendering.
            best.split=generated && apps && !unknown;
            if (best.split) {
                best.appDisplayed=1000.0*apps/displayMs;
                best.generated=1000.0*generated/displayMs;
            }
        }
        const auto index=best.frames-1-best.frames/100;
        std::nth_element(times.begin(),times.begin()+index,times.begin()+best.frames);
        best.p99Ms=times[index];
        if (best.lowSamples>=100) {
            const auto worst=(best.lowSamples+99)/100;
            auto end=times.begin()+best.lowSamples;
            std::nth_element(times.begin(),end-worst,end);
            double slow=0;
            for (auto t=end-worst;t!=end;++t) slow+=*t;
            best.low1=1000.0*worst/slow;
        }
        return best;
    }
};
} // namespace rm::game
