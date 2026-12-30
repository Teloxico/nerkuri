#include "recording.h"
#include <gtest/gtest.h>

namespace {
using namespace rm::recorder;

TEST(Recorder, DeniedAndUnsupportedRetireWithoutRetries) {
    for (auto status : {Status::Denied, Status::Unsupported}) {
        RetryPolicy policy;
        EXPECT_EQ(policy.next(Status::Ok),1);
        EXPECT_EQ(policy.next(status),0);
        EXPECT_EQ(policy.next(Status::Ok),0);
    }
}

TEST(Recorder, BackoffIsBoundedAndSuccessfulReadClearsIt) {
    RetryPolicy policy;
    EXPECT_EQ(policy.next(Status::Unavailable),2);
    EXPECT_EQ(policy.next(Status::Warmup),1);
    for (int periods : {2,4,8,0,0}) EXPECT_EQ(policy.next(Status::Unavailable),periods);
}

TEST(Recorder, InvalidPlanFailsBeforeOpeningFiles) {
    Plan plan;
    plan.periodMs.fill(0);
    EXPECT_THROW(record({},plan,{},{}),std::invalid_argument);
    plan.periodMs[3] = 999;
    EXPECT_THROW(record({},plan,{},{}),std::invalid_argument);
    plan.periodMs[3] = 1000;
    plan.flushMs = 60001;
    EXPECT_THROW(record({},plan,{},{}),std::invalid_argument);
}

TEST(Recorder, DiscontinuityDoesNotInventUsage) {
    Totals totals;
    for (auto group : {Group::Cpu,Group::Network,Group::Disk}) {
        auto first = totals.read(group);
        EXPECT_NE(first.status,Status::Ok);
        totals.reset(group);
        auto after = totals.read(group);
        EXPECT_FALSE(after.cpu_percent || after.rx_bps || after.tx_bps ||
                     after.read_bps || after.write_bps);
        EXPECT_EQ(after.span_us,0);
        if (first.status==Status::Denied || first.status==Status::Unsupported)
            EXPECT_EQ(first.status,after.status);
    }
}

} // namespace
