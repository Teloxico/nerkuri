/**
 * @file database_tests.cpp
 * @brief Tests for Database (WAL, parameterised queries, CSV escaping & formula
 *        neutralization, alert rule persistence, history queries, localtime export).
 */

#include <gtest/gtest.h>
#include "core/database/database.h"
#include "utils/logger.h"

#include <sqlite3.h>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

class DatabaseTest : public ::testing::Test {
protected:
    std::string dbPath  = "test_resource_monitor.db";
    std::string expDir  = "test_export_dir";
    std::unique_ptr<Database> db;

    void SetUp() override {
        std::error_code ec;
        fs::remove(dbPath, ec);
        fs::remove(dbPath + "-wal", ec);
        fs::remove(dbPath + "-shm", ec);
        fs::remove_all(expDir, ec);
        db = std::make_unique<Database>(dbPath);
        ASSERT_TRUE(db->initialize());
    }

    void TearDown() override {
        db.reset();
        Logger::shutdown();
        std::error_code ec;
        fs::remove(dbPath, ec);
        fs::remove(dbPath + "-wal", ec);
        fs::remove(dbPath + "-shm", ec);
        fs::remove_all(expDir, ec);
    }
};

TEST_F(DatabaseTest, InsertSnapshotPreventsSqlInjection) {
    MetricData md{};
    md.cpu.totalUsage = 42.5f;
    md.memory.usagePercent = 65.0f;
    md.memory.topProcessName = "test_proc'; DROP TABLE cpu_metrics;--";
    db->insertSnapshot(md);

    auto stats = db->getStats();
    EXPECT_EQ(stats.cpuRows, 1ULL);
    EXPECT_EQ(stats.memRows, 1ULL);
}

TEST_F(DatabaseTest, InsertAndQueryHistory) {
    MetricData md{};
    md.cpu.totalUsage       = 55.5f;
    md.cpu.frequency        = 3600.0f;
    md.memory.usagePercent  = 48.0f;
    md.power.hasBattery     = true;
    md.power.chargePercent  = 88.0f;
    md.power.status         = "Discharging";
    db->insertSnapshot(md);

    auto hist = db->queryHistory(1, 100);
    ASSERT_EQ(hist.size(), 1u);
    EXPECT_NEAR(hist[0].cpuUsage,   55.5f, 0.1f);
    EXPECT_NEAR(hist[0].memUsage,   48.0f, 0.1f);
    EXPECT_NEAR(hist[0].batteryPct, 88.0f, 0.1f);
}

TEST_F(DatabaseTest, CsvEscapingAndFormulaNeutralization) {
    EXPECT_EQ(Database::escapeCsvField("normal.exe", false), "normal.exe");
    EXPECT_EQ(Database::escapeCsvField("a,b\"c", false), "\"a,b\"\"c\"");
    EXPECT_EQ(Database::escapeCsvField("=CMD|' /C calc'!A0", false), "'=CMD|' /C calc'!A0");
    EXPECT_EQ(Database::escapeCsvField("-1.0", true), "-1.0");
    EXPECT_EQ(Database::escapeCsvField("  =1+2"), "'  =1+2");
}

TEST_F(DatabaseTest, FailedRowRollsBackWholeSnapshotAndNextWriteSucceeds) {
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(dbPath.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "CREATE UNIQUE INDEX test_unique ON memory_metrics(top_process);",
                           nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(raw);
    MetricData m{};
    m.memory.topProcessName = "one";
    ASSERT_TRUE(db->insertSnapshot(m));
    EXPECT_FALSE(db->insertSnapshot(m));
    m.memory.topProcessName = std::string("two\0suffix", 10);
    EXPECT_FALSE(db->insertSnapshot(m));
    m.memory.topProcessName = "two";
    ASSERT_TRUE(db->insertSnapshot(m));
    auto stats = db->getStats();
    EXPECT_EQ(stats.cpuRows, 2u);
    EXPECT_EQ(stats.memRows, 2u);
    EXPECT_EQ(stats.netRows, 2u);
}
