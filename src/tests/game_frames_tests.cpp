#include <gtest/gtest.h>
#include "gui/game_frames.h"

namespace {
using rm::game::FrameStream;
constexpr auto header =
    "Application,ProcessID,SwapChainAddress,Runtime,SyncInterval,PresentFlags,Dropped,"
    "TimeInSeconds,msInPresentAPI,msBetweenPresents,AllowsTearing,PresentMode,"
    "msUntilRenderComplete,msUntilDisplayed,msBetweenDisplayChange,msFlipDelay,QPCTime\r\n";
std::string event(unsigned pid, unsigned chain, int tick, std::string ms, bool drop=false) {
    return "game,with,commas.exe,"+std::to_string(pid)+",0x"+std::to_string(chain)+
           ",DXGI,0,0,"+(drop?"1":"0")+",2.0,0.0,"+ms+",0,Flip,2.0,3.0,"+
           (drop?"0":"20")+",0,"+std::to_string(tick)+"\r\n";
}
TEST(GameFrames, IgnoresUnrelatedProcessesAndSeparatesSwapChains) {
    FrameStream frames(12,1000);
    frames.feed(header);
    for (int i=1;i<=100;++i) {
        frames.feed(event(99,1,i*10,"10"));
        if (i%2==0) frames.feed(event(12,1,i*10,"20"));
        if (i%5==0) frames.feed(event(12,2,i*10,"50"));
    }
    auto r=frames.snapshot(1000);
    EXPECT_EQ(r.frames,50u);
    EXPECT_EQ(r.presented,50.);
    EXPECT_EQ(r.chain,1u);
    EXPECT_EQ(frames.snapshot(2001).frames,0u);
}
TEST(GameFrames, TimeWeightedFpsDroppedFramesAndSplitPipeReads) {
    FrameStream frames(1,1000);
    std::string data=header;
    data+=event(1,0,10,"10",true)+event(1,0,40,"30")+event(1,0,50,"10")+event(1,0,80,"30");
    for (char c : data) frames.feed({&c,1});
    auto r=frames.snapshot(80);
    EXPECT_EQ(r.frames,4u);
    EXPECT_EQ(r.drops,1u);
    EXPECT_DOUBLE_EQ(r.presented,50);
    EXPECT_DOUBLE_EQ(r.meanMs,20);
    EXPECT_DOUBLE_EQ(r.p99Ms,30);
    EXPECT_DOUBLE_EQ(r.displayed,50);
}
TEST(GameFrames, RejectsInvalidDuplicateAndLateData) {
    FrameStream frames(1,1000);
    frames.feed(event(1,0,1,"5"));
    frames.feed(header);
    frames.feed(event(1,0,10,"NaN")+event(1,0,20,"inf")+event(1,0,30,"0")+event(1,0,40,"-1"));
    frames.feed(std::string(4100,'q')+event(1,0,49,"5"));
    frames.feed(event(1,0,50,"12.5")+event(1,0,50,"13")+event(1,0,49,"15")+event(1,0,63,"12.5"));
    auto r=frames.snapshot(65);
    EXPECT_EQ(r.frames,2u);
    EXPECT_DOUBLE_EQ(r.presented,80);
}
TEST(GameFrames, DeliveryDelayDoesNotChangeRatesOrSwitchChains) {
    FrameStream frames(1,1000);
    frames.feed(header);
    for (int i=1;i<=50;++i) frames.feed(event(1,1,i*20,"20",i%10==0));
    for (int i=1;i<=5;++i) frames.feed(event(1,2,950+i*10,"10"));
    const auto initial=frames.snapshot(1000);
    ASSERT_EQ(initial.frames,50u);
    const auto delayed=frames.snapshot(1999);
    EXPECT_EQ(delayed.frames,50u);
    EXPECT_EQ(delayed.drops,5u);
    EXPECT_EQ(delayed.chain,1u);
    EXPECT_DOUBLE_EQ(delayed.presented,initial.presented);
    EXPECT_EQ(frames.snapshot(2000).frames,0u);
    frames.feed(event(1,2,2050,"10")+event(1,2,2060,"10"));
    EXPECT_EQ(frames.snapshot(2060).chain,2u);
}

TEST(GameFrames, InactiveChainCannotOutrankLiveFrames) {
    FrameStream frames(1,1000);
    frames.feed(header);
    for (int i=1;i<=50;++i) frames.feed(event(1,1,i*10,"10"));
    frames.feed(event(1,2,1080,"20")+event(1,2,1100,"20"));
    EXPECT_EQ(frames.snapshot(1600).chain,2u);
}

TEST(GameFrames, OneSecondWindowAndNearestRankP99) {
    FrameStream frames(1,1000);
    frames.feed(header);
    for (int i=1;i<=101;++i) frames.feed(event(1,1,10*i,i==1?"200":i==2?"40":i==3?"30":"10"));
    auto r=frames.snapshot(1010);
    EXPECT_EQ(r.frames,100u);
    EXPECT_DOUBLE_EQ(r.p99Ms,30);
}

constexpr auto typedHeader =
    "Application,ProcessID,SwapChainAddress,PresentRuntime,SyncInterval,PresentFlags,AllowsTearing,"
    "PresentMode,FrameType,TimeInQPC,MsBetweenSimulationStart,MsBetweenPresents,MsBetweenDisplayChange,"
    "MsInPresentAPI,MsRenderPresentLatency,MsUntilDisplayed,CPUStartQPC,MsBetweenAppStart,MsCPUBusy,"
    "MsCPUWait,MsAnimationError,AnimationTime,MsFlipDelay\n";

std::string typed(int tick,std::string type,std::string display="10",std::string delay="5") {
    return "x.exe,1,0xFF,DXGI,0,0,0,Flip,"+type+","+std::to_string(tick)+
           ",NA,20,"+display+",0,0,"+delay+",1,20,18,2,NA,NA,NA\n";
}
TEST(GameFrames, SamePresentCanSupplyGeneratedAndApplicationDisplayEvents) {
    for (auto type:{"AMD AFMF","Intel XeSS-FG"}) {
        FrameStream frames(1,1000);
        frames.feed(typedHeader);
        for (int i=1;i<=50;++i) {
            auto fg=typed(i*20,type,"10","15");
            frames.feed(fg+typed(i*20,"Application")+fg);
        }
        const auto r=frames.snapshot(1000);
        EXPECT_TRUE(r.split);
        EXPECT_EQ(r.frames,50u);
        EXPECT_DOUBLE_EQ(r.presented,50.);
        EXPECT_DOUBLE_EQ(r.appDisplayed,50.);
        EXPECT_DOUBLE_EQ(r.generated,50.);
        EXPECT_DOUBLE_EQ(r.displayed,100.);
        EXPECT_EQ(r.drops,0u);
    }
}
TEST(GameFrames, NeverInferGenerationFromDropsOrUnknownTags) {
    FrameStream frames(1,1000);
    frames.feed(typedHeader);
    frames.feed(typed(10,"Application","NA","NA")+typed(30,"Application","40"));
    auto r=frames.snapshot(30);
    EXPECT_EQ(r.drops,1u);
    EXPECT_DOUBLE_EQ(r.displayed,25.);
    EXPECT_FALSE(r.split);
    frames.feed(typed(50,"Unknown")+typed(70,"AMD AFMF"));
    EXPECT_FALSE(frames.snapshot(70).split);
}
TEST(GameFrames, LowNeeds100IntervalsAndUsesSlowestOnePercentOfLongerHistory) {
    FrameStream frames(1,1000);
    frames.feed(header);
    for (int i=1;i<=99;++i) frames.feed(event(1,1,10*i,i==1?"50":"10"));
    EXPECT_EQ(frames.snapshot(990).low1,0.);
    frames.feed(event(1,1,1000,"30"));
    EXPECT_DOUBLE_EQ(frames.snapshot(1000).low1,20.);
    for (int i=101;i<=200;++i) frames.feed(event(1,1,10*i,"10"));
    auto r=frames.snapshot(2000);
    EXPECT_EQ(r.lowSamples,200u);
    EXPECT_DOUBLE_EQ(r.low1,25.);
    EXPECT_DOUBLE_EQ(r.p99Ms,10.);
    frames.feed(event(1,1,4000,"10")+event(1,1,4010,"10"));
    EXPECT_EQ(frames.snapshot(4010).lowSamples,2u);
}
} // namespace
