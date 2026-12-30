/**
 * @file memory_tests.cpp
 * @brief Tests for Memory monitoring (including swap 0-100% bounds regression guard).
 */

#include <gtest/gtest.h>
#include "core/memory/memory_common.h"

class MemoryTest : public ::testing::Test {
protected:
    std::unique_ptr<Memory> mem;
    void SetUp() override {
        mem = createMemory();
        ASSERT_NE(mem, nullptr);
        mem->update();
    }
};

TEST_F(MemoryTest, UsageInRange) {
    auto s = mem->snapshot();
    EXPECT_GE(s.usagePercent, 0.0f);
    EXPECT_LE(s.usagePercent, 100.0f);
}

TEST_F(MemoryTest, TotalBytesPositive) {
    auto s = mem->snapshot();
    EXPECT_GT(s.totalBytes, 0ULL);
}

TEST_F(MemoryTest, UsedLessThanTotal) {
    auto s = mem->snapshot();
    EXPECT_LE(s.usedBytes, s.totalBytes);
}

TEST_F(MemoryTest, SwapInValidRange) {
    auto s = mem->snapshot();
    EXPECT_LE(s.swapUsed, s.swapTotal);
    EXPECT_GE(s.swapPercent, 0.0f);
    EXPECT_LE(s.swapPercent, 100.0f);
}
