/**
 * @file database.h
 * @brief Hardened SQLite database for persisting and querying resource metrics.
 *
 * Uses WAL journal mode, busy timeouts, prepared statements, localtime-aligned
 * range queries, RFC 4180 CSV escaping with formula-injection protection,
 * persistent alert rules, and downsampled historical time-series queries.
 */

#pragma once

#include "../metrics.h"

#include <mutex>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

class Database {
public:
    explicit Database(const std::string& db_path);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    /// @brief Create tables, indexes, and prepared statements.
    bool initialize();

    /// @brief Insert a full MetricData snapshot in a single atomic transaction.
    bool insertSnapshot(const MetricData& data, bool boundSession = false);

    /// @brief Persist an alert event.
    void insertAlertEvent(const AlertEvent& ev);

    /// @brief Save the full set of alert rules to SQLite (transactional replace).
    bool saveAlertRules(const std::vector<AlertRule>& rules);

    /// @brief Load persisted alert rules from SQLite.
    std::vector<AlertRule> loadAlertRules() const;

    /// @brief Load most recent persisted alert events (ordered oldest -> newest).
    std::vector<AlertEvent> loadRecentAlertEvents(int limit = 200) const;

    // ---- Flight Recorder Incidents ------------------------------------------
    int  insertIncident(const IncidentSnapshot& inc);
    std::vector<IncidentSnapshot> loadRecentIncidents(int limit = 50) const;

    // ---- Process Automation Rules -------------------------------------------
    bool saveAutomationRules(const std::vector<ProcessAutomationRule>& rules);
    std::vector<ProcessAutomationRule> loadAutomationRules() const;

    // ---- Security Startup Baseline ------------------------------------------
    bool saveStartupBaseline(const std::vector<StartupEntry>& entries);
    std::vector<StartupEntry> loadStartupBaseline() const;
    bool hasStartupBaseline() const;

    // ---- Boot-to-Boot Hardware Baseline & Diff ------------------------------
    std::vector<HardwareChangeEvent> checkAndUpdateHardwareBaseline(const SystemInfoSnapshot& info);
    std::vector<HardwareChangeEvent> loadHardwareChanges(int limit = 50) const;

    /// @brief Query downsampled historical time-series from the last @p hours hours (<=0 = all).
    std::vector<HistoryPoint> queryHistory(int hours, int maxPoints = 600) const;

    /// @brief Return DB file size, row counts per table, and time span.
    DatabaseStats getStats() const;

    /// @brief Delete rows older than @p days days (aligned with localtime timestamps).
    void pruneOlderThan(int days);

    /// @brief Checkpoint WAL and reclaim unused pages.
    bool checkpointAndVacuum();

    /// @brief Export all tables to CSV files in @p directory.
    ExportResult exportToCSV(const std::string& directory = ".");

    /// @brief Export selected tables filtered by timeframe.
    /// @param timeframeHours Only rows from the last N hours (<=0 exports all).
    /// @param csvFormat      true = RFC 4180 CSV (.csv), false = tab-separated (.txt).
    ExportResult exportFiltered(const std::string& directory,
                                int timeframeHours,
                                bool cpu, bool memory, bool network,
                                bool disk, bool gpu,
                                bool csvFormat,
                                bool power = false,
                                bool alerts = false);

    /// @brief Escape a value for RFC 4180 CSV and neutralize spreadsheet formula injection.
    static std::string escapeCsvField(const std::string& raw, bool isNumeric = false);

private:
    sqlite3*           db_ = nullptr;
    std::string        dbPath_;
    unsigned sessionWrites_ = 0;
    mutable std::mutex mtx_;

    sqlite3_stmt* stmtCpu_   = nullptr;
    sqlite3_stmt* stmtMem_   = nullptr;
    sqlite3_stmt* stmtNet_   = nullptr;
    sqlite3_stmt* stmtDisk_  = nullptr;
    sqlite3_stmt* stmtGpu_   = nullptr;
    sqlite3_stmt* stmtPower_ = nullptr;
    sqlite3_stmt* stmtAlert_ = nullptr;

    void closeLocked();
    bool finishWriteLocked(bool ok);
    void prepareStatementsLocked();
    void finalizeStatementsLocked();
    bool execLocked(const char* sql) const;
    static std::string formatTimestamp(int64_t sampleMs = 0);
};
