/**
 * @file database.cpp
 * @brief Hardened SQLite persistence, history querying, and safe CSV/TSV export.
 */

#include "database.h"
#include <optional>
#include "../../utils/logger.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_map>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

namespace {
// This application owns its SQL. No schema programs, extensions or user SQL are needed.
bool configureConnection(sqlite3* db) {
    auto set = [db](int option, int value) {
        int actual = -1;
        return sqlite3_db_config(db, option, value, &actual) == SQLITE_OK && actual == value;
    };
    return set(SQLITE_DBCONFIG_DEFENSIVE, 1) &&
           set(SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0) &&
           set(SQLITE_DBCONFIG_ENABLE_TRIGGER, 0) &&
           set(SQLITE_DBCONFIG_ENABLE_VIEW, 0) &&
           set(SQLITE_DBCONFIG_DQS_DDL, 0) &&
           set(SQLITE_DBCONFIG_DQS_DML, 0) &&
           sqlite3_busy_timeout(db, 5000) == SQLITE_OK;
}

// Refuse a foreign schema instead of silently changing its trigger/view semantics.
bool hasPlainSchema(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM main.sqlite_schema "
                               "WHERE type IN ('trigger','view') LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK) return false;
    const int rc = sqlite3_step(stmt);
    return sqlite3_finalize(stmt) == SQLITE_OK && rc == SQLITE_DONE;
}

// Changing journal mode can return success while leaving the old mode in effect.
bool configureJournal(sqlite3* db, bool inMemory) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode=WAL;", -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const auto* mode = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_text(stmt, 0) : nullptr;
    const bool ok = mode && sqlite3_stricmp(reinterpret_cast<const char*>(mode),
                                            inMemory ? "memory" : "wal") == 0;
    return sqlite3_finalize(stmt) == SQLITE_OK && ok;
}

// A failed read or write must not truncate an existing export or the live database.
bool safeExportTarget(const fs::path& path, sqlite3* db) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found) return true;
    if (ec || !fs::is_regular_file(status)) return false;
    const char* file = sqlite3_db_filename(db, "main");
    if (!file || !*file) return true;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        const auto bytes = std::string(file) + suffix;
        const auto dbFile = fs::path(std::u8string(bytes.begin(),bytes.end()));
        const bool present = fs::exists(dbFile, ec);
        if (ec || (present && (fs::equivalent(path, dbFile, ec) || ec))) return false;
    }
    return true;
}

struct ExportStage {
    fs::path directory;
    fs::path file;

    bool create(const fs::path& parent) {
        uint64_t id = 0;
        sqlite3_randomness(sizeof(id), &id);
        const auto candidate = parent / (".rm-export-" + std::to_string(id));
#ifdef _WIN32
        std::error_code ec;
        if (!fs::create_directory(candidate, ec)) return false;
#else
        if (::mkdir(candidate.c_str(), 0700) != 0) return false;
#endif
        directory = candidate;
        file = directory / "data";
        return true;
    }

    ~ExportStage() {
        std::error_code ec;
        if (!file.empty()) fs::remove(file, ec);
        if (!directory.empty()) fs::remove(directory, ec);
    }
};

void neutralizeSpreadsheetText(std::string& text) {
    const auto i = text.find_first_not_of(" \t\r\n");
    if (text.empty()) return;
    if (text.front() == '\t' || text.front() == '\r' || text.front() == '\n' ||
        (i != std::string::npos && (text[i] == '=' || text[i] == '+' ||
                                    text[i] == '-' || text[i] == '@')))
        text.insert(text.begin(), '\'');
}

int bindValue(sqlite3_stmt* stmt, int i, std::optional<sqlite3_int64> value) {
    return value ? sqlite3_bind_int64(stmt,i,*value) : sqlite3_bind_null(stmt,i);
}
int bindValue(sqlite3_stmt* stmt, int i, int value) {
    return sqlite3_bind_int(stmt, i, value);
}
int bindValue(sqlite3_stmt* stmt, int i, sqlite3_int64 value) {
    return sqlite3_bind_int64(stmt, i, value);
}
int bindValue(sqlite3_stmt* stmt, int i, std::optional<double> value) {
    return value ? sqlite3_bind_double(stmt, i, *value) : sqlite3_bind_null(stmt, i);
}
int bindValue(sqlite3_stmt* stmt, int i, double value) {
    return sqlite3_bind_double(stmt, i, value);
}
int bindValue(sqlite3_stmt* stmt, int i, const std::string& value) {
    // These fields are text throughout the application, including their export paths.
    if (value.find('\0') != std::string::npos) return SQLITE_MISMATCH;
    return sqlite3_bind_text64(stmt, i, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
}

template<typename... Values>
bool writeRow(sqlite3_stmt* stmt, const Values&... values) {
    if (!stmt || sqlite3_bind_parameter_count(stmt) != static_cast<int>(sizeof...(Values)))
        return false;
    int i = 0;
    const bool ok = ((bindValue(stmt, ++i, values) == SQLITE_OK) && ...) &&
                    sqlite3_step(stmt) == SQLITE_DONE;
    // Reset even after errors. Never let a failed bind use a previous row's values.
    const int rc = sqlite3_reset(stmt);
    return sqlite3_clear_bindings(stmt) == SQLITE_OK && rc == SQLITE_OK && ok;
}
} // namespace

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

Database::Database(const std::string& db_path)
    : dbPath_(db_path)
{
    if (db_path.empty() || db_path.find('\0') != std::string::npos) {
        Logger::error("DB: invalid path");
        return;
    }
    int rc = sqlite3_open_v2(
        db_path.c_str(), &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
        nullptr);
    if (rc != SQLITE_OK || !configureConnection(db_)) {
        Logger::error("DB: secure open failed");
        closeLocked();
        return;
    }
#ifndef _WIN32
    if (db_path != ":memory:" && ::chmod(db_path.c_str(), 0600) != 0) {
        Logger::error("DB: cannot restrict file permissions");
        closeLocked();
    }
#endif
}

Database::~Database() {
    std::lock_guard<std::mutex> lock(mtx_);
    closeLocked();
}

void Database::closeLocked() {
    finalizeStatementsLocked();
    if (db_) sqlite3_close_v2(db_);
    db_ = nullptr;
}

// ---------------------------------------------------------------------------
// Initialisation
// ---------------------------------------------------------------------------

bool Database::initialize() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;

    // Some callers continue in live-only mode after an initialization error.
    // Close the connection on failure so no subsequent rule loads or writes can use it.
    auto fail = [&]() {
        Logger::error("DB: initialization failed, persistence unavailable");
        if (!sqlite3_get_autocommit(db_)) execLocked("ROLLBACK;");
        closeLocked();
        return false;
    };
    if (!hasPlainSchema(db_) || !configureJournal(db_, dbPath_ == ":memory:") ||
        !execLocked("PRAGMA synchronous=FULL;") ||
        !execLocked("PRAGMA temp_store=MEMORY;") ||
        !execLocked("PRAGMA wal_autocheckpoint=1000;") ||
        !execLocked("PRAGMA foreign_keys=ON;") ||
        !execLocked("BEGIN IMMEDIATE;") || !hasPlainSchema(db_)) return fail();

    const char* ddl[] = {
        "CREATE TABLE IF NOT EXISTS cpu_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  total_usage REAL, user_pct REAL, system_pct REAL,"
        "  frequency REAL, temperature REAL,"
        "  load_avg_1 REAL, load_avg_5 REAL, load_avg_15 REAL,"
        "  context_switches REAL, interrupts REAL,"
        "  core_count INTEGER, thread_count INTEGER);",

        "CREATE TABLE IF NOT EXISTS memory_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  usage_pct REAL, total_bytes INTEGER, used_bytes INTEGER,"
        "  available_bytes INTEGER, cached_bytes INTEGER, buffered_bytes INTEGER,"
        "  swap_total INTEGER, swap_used INTEGER, swap_pct REAL,"
        "  committed INTEGER, commit_limit INTEGER,"
        "  page_faults REAL, top_process TEXT);",

        "CREATE TABLE IF NOT EXISTS network_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  upload_rate REAL, download_rate REAL,"
        "  total_sent INTEGER, total_recv INTEGER,"
        "  interface_count INTEGER);",

        "CREATE TABLE IF NOT EXISTS disk_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  device TEXT, mount_point TEXT, fs_type TEXT,"
        "  usage_pct REAL, total_bytes INTEGER, used_bytes INTEGER,"
        "  read_rate REAL, write_rate REAL, completed_utc_us INTEGER);",

        "CREATE TABLE IF NOT EXISTS gpu_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  name TEXT, utilization REAL,"
        "  memory_used INTEGER, memory_total INTEGER,"
        "  temperature REAL, power_watts REAL, completed_utc_us INTEGER);",

        "CREATE TABLE IF NOT EXISTS power_metrics ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  has_battery INTEGER, on_ac INTEGER, charging INTEGER,"
        "  charge_pct REAL, power_watts REAL, voltage_v REAL,"
        "  wear_pct REAL, cycle_count INTEGER, status TEXT, completed_utc_us INTEGER);",

        "CREATE TABLE IF NOT EXISTS alert_events ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  rule_name TEXT, message TEXT,"
        "  value REAL, threshold REAL);",

        "CREATE TABLE IF NOT EXISTS alert_rules ("
        "  id INTEGER PRIMARY KEY,"
        "  name TEXT NOT NULL,"
        "  metric INTEGER NOT NULL,"
        "  threshold REAL NOT NULL,"
        "  above INTEGER NOT NULL,"
        "  sustain_seconds INTEGER NOT NULL,"
        "  enabled INTEGER NOT NULL);",

        "CREATE TABLE IF NOT EXISTS incidents ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  trigger_category TEXT,"
        "  summary TEXT,"
        "  culprit_process TEXT,"
        "  culprit_pid INTEGER,"
        "  peak_cpu REAL,"
        "  peak_mem REAL,"
        "  peak_disk_lat REAL,"
        "  peak_temp REAL,"
        "  timeline_blob TEXT);",

        "CREATE TABLE IF NOT EXISTS automation_rules ("
        "  id INTEGER PRIMARY KEY,"
        "  pattern TEXT NOT NULL,"
        "  enabled INTEGER NOT NULL,"
        "  target_priority INTEGER NOT NULL,"
        "  efficiency_mode INTEGER NOT NULL,"
        "  pin_mode INTEGER NOT NULL,"
        "  custom_affinity INTEGER NOT NULL);",

        "CREATE TABLE IF NOT EXISTS startup_baseline ("
        "  location TEXT NOT NULL,"
        "  name TEXT NOT NULL,"
        "  command TEXT NOT NULL,"
        "  PRIMARY KEY (location, name));",

        "CREATE TABLE IF NOT EXISTS hardware_baseline ("
        "  component TEXT PRIMARY KEY,"
        "  value TEXT NOT NULL,"
        "  updated_at TEXT NOT NULL);",

        "CREATE TABLE IF NOT EXISTS hardware_changes ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  timestamp TEXT NOT NULL,"
        "  component TEXT NOT NULL,"
        "  prev_value TEXT,"
        "  curr_value TEXT);",

        "CREATE INDEX IF NOT EXISTS idx_cpu_ts    ON cpu_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_mem_ts    ON memory_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_net_ts    ON network_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_disk_ts   ON disk_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_gpu_ts    ON gpu_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_power_ts  ON power_metrics(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_alert_ts  ON alert_events(timestamp);",
        "CREATE INDEX IF NOT EXISTS idx_inc_ts    ON incidents(timestamp);",
    };

    for (const char* sql : ddl) {
        if (!execLocked(sql)) return fail();
    }

    // Older workspaces lack the optional observation time. Keep their
    // rows and join keys intact, with unknown completion times left NULL.
    for (const char* table : {"gpu_metrics", "power_metrics", "disk_metrics"}) {
        if (sqlite3_table_column_metadata(db_, "main", table, "completed_utc_us",
                nullptr, nullptr, nullptr, nullptr, nullptr) != SQLITE_OK &&
            !execLocked(("ALTER TABLE " + std::string(table) + " ADD COLUMN completed_utc_us INTEGER;").c_str()))
            return fail();
    }
    finalizeStatementsLocked();
    prepareStatementsLocked();
    if (!(stmtCpu_ && stmtMem_ && stmtNet_ && stmtDisk_ && stmtGpu_ && stmtPower_ && stmtAlert_))
        return fail();
    if (!execLocked("COMMIT;")) return fail();
    Logger::log("DB: initialized");
    return true;
}

// ---------------------------------------------------------------------------
// Prepared statements
// ---------------------------------------------------------------------------

void Database::prepareStatementsLocked() {
    if (!db_) return;

    auto prepare = [&](const char* sql, sqlite3_stmt*& stmt) {
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            Logger::error("DB: statement preparation failed");
            stmt = nullptr;
        }
    };

    prepare("INSERT INTO cpu_metrics "
            "(timestamp,total_usage,user_pct,system_pct,frequency,temperature,"
            " load_avg_1,load_avg_5,load_avg_15,context_switches,interrupts,"
            " core_count,thread_count) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?);", stmtCpu_);

    prepare("INSERT INTO memory_metrics "
            "(timestamp,usage_pct,total_bytes,used_bytes,available_bytes,"
            " cached_bytes,buffered_bytes,swap_total,swap_used,swap_pct,"
            " committed,commit_limit,page_faults,top_process) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?);", stmtMem_);

    prepare("INSERT INTO network_metrics "
            "(timestamp,upload_rate,download_rate,total_sent,total_recv,"
            " interface_count) "
            "VALUES(?,?,?,?,?,?);", stmtNet_);

    prepare("INSERT INTO disk_metrics "
            "(timestamp,device,mount_point,fs_type,usage_pct,"
            " total_bytes,used_bytes,read_rate,write_rate,completed_utc_us) "
            "VALUES(?,?,?,?,?,?,?,?,?,?);", stmtDisk_);

    prepare("INSERT INTO gpu_metrics "
            "(timestamp,name,utilization,memory_used,memory_total,"
            " temperature,power_watts,completed_utc_us) "
            "VALUES(?,?,?,?,?,?,?,?);", stmtGpu_);

    prepare("INSERT INTO power_metrics "
            "(timestamp,has_battery,on_ac,charging,charge_pct,power_watts,"
            " voltage_v,wear_pct,cycle_count,status,completed_utc_us) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?);", stmtPower_);

    prepare("INSERT INTO alert_events "
            "(timestamp,rule_name,message,value,threshold) "
            "VALUES(?,?,?,?,?);", stmtAlert_);
}

void Database::finalizeStatementsLocked() {
    auto fin = [](sqlite3_stmt*& s) {
        if (s) {
            sqlite3_finalize(s);
            s = nullptr;
        }
    };
    fin(stmtCpu_);
    fin(stmtMem_);
    fin(stmtNet_);
    fin(stmtDisk_);
    fin(stmtGpu_);
    fin(stmtPower_);
    fin(stmtAlert_);
}

// ---------------------------------------------------------------------------
// Insert a full snapshot in a single atomic transaction
// ---------------------------------------------------------------------------

bool Database::finishWriteLocked(bool ok) {
    if (ok && execLocked("COMMIT;")) return true;
    if (!sqlite3_get_autocommit(db_) && !execLocked("ROLLBACK;")) closeLocked();
    Logger::error("DB: transaction failed");
    return false;
}

bool Database::insertSnapshot(const MetricData& data, bool boundSession) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_ || !stmtCpu_) return false;
    // Preserve the GUI millisecond key shared by every table in this
    // transaction. Whole-second joins conflate four 250 ms readings.
    const auto ts = formatTimestamp(data.timestampMs);
    const auto& c = data.cpu;
    const auto& m = data.memory;
    const auto& n = data.network;
    const auto& p = data.power;
    if (!execLocked("BEGIN IMMEDIATE;")) return false;
    bool ok =
        writeRow(stmtCpu_, ts, c.totalUsage, c.userPercent, c.systemPercent, c.frequency,
                 c.temperature, c.loadAvg1, c.loadAvg5, c.loadAvg15, c.contextSwitchesPerSec,
                 c.interruptsPerSec, c.logicalCores, c.totalThreads) &&
        writeRow(stmtMem_, ts, m.usagePercent, static_cast<sqlite3_int64>(m.totalBytes),
                 static_cast<sqlite3_int64>(m.usedBytes), static_cast<sqlite3_int64>(m.availableBytes),
                 static_cast<sqlite3_int64>(m.cachedBytes), static_cast<sqlite3_int64>(m.bufferedBytes),
                 static_cast<sqlite3_int64>(m.swapTotal), static_cast<sqlite3_int64>(m.swapUsed),
                 m.swapPercent, static_cast<sqlite3_int64>(m.committedBytes),
                 static_cast<sqlite3_int64>(m.commitLimitBytes), m.pageFaultsPerSec, m.topProcessName) &&
        writeRow(stmtNet_, ts, n.totalUploadRate, n.totalDownloadRate,
                 static_cast<sqlite3_int64>(n.totalBytesSent), static_cast<sqlite3_int64>(n.totalBytesRecv),
                 static_cast<sqlite3_int64>(n.interfaces.size()));

    for (const auto& d : data.disk.disks) {
        if (!ok || data.disk.pending || data.disk.failed) break;
        ok = writeRow(stmtDisk_, ts, d.device, d.mountPoint, d.fsType, d.usagePercent,
                      static_cast<sqlite3_int64>(d.totalBytes), static_cast<sqlite3_int64>(d.usedBytes),
                      data.disk.warmup ? std::nullopt : std::optional<double>(d.readBytesPerSec),
                      data.disk.warmup ? std::nullopt : std::optional<double>(d.writeBytesPerSec),
                      data.disk.completedUtcUs ? std::optional<sqlite3_int64>(data.disk.completedUtcUs) : std::nullopt);
    }
    for (const auto& g : data.gpu.gpus) {
        if (!ok) break;
        ok = writeRow(stmtGpu_, ts, g.name, g.utilization,
                      g.memoryKnown ? std::optional<sqlite3_int64>(g.memoryUsed) : std::nullopt,
                      static_cast<sqlite3_int64>(g.memoryTotal), g.temperature, g.powerWatts,
                      data.gpu.completedUtcUs ? std::optional<sqlite3_int64>(data.gpu.completedUtcUs) : std::nullopt);
    }
    if (ok && !data.sensors.pending && !data.sensors.failed && (p.hasBattery || !p.status.empty())) {
        ok = writeRow(stmtPower_, ts, p.hasBattery,
                      p.acKnown ? std::optional<sqlite3_int64>(p.onACPower) : std::nullopt, p.charging,
                      p.chargePercent, p.powerRateWatts, p.voltageV, p.wearPercent,
                      p.cycleCount, p.status,
                      data.sensors.completedUtcUs ? std::optional<sqlite3_int64>(data.sensors.completedUtcUs) : std::nullopt);
    }
    // Only trim the transient GUI workspace. Fixed table names, no input-derived SQL.
    if (ok && boundSession && dbPath_==":memory:" && ++sessionWrites_ % 128 == 0) {
        for (const auto* t : {"cpu_metrics","memory_metrics","network_metrics",
                              "power_metrics","disk_metrics","gpu_metrics"}) {
            const std::string query = std::string("DELETE FROM ") + t +
                " WHERE id <= (SELECT max(id) FROM " + t + ") - 4096;";
            if (!execLocked(query.c_str())) { ok=false; break; }
        }
    }
    return finishWriteLocked(ok);
}

// ---------------------------------------------------------------------------
// Alert events & rules persistence
// ---------------------------------------------------------------------------

void Database::insertAlertEvent(const AlertEvent& ev) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_ || !stmtAlert_) return;
    if (!writeRow(stmtAlert_, ev.timestamp, ev.ruleName, ev.message, ev.value, ev.threshold))
        Logger::error("DB: alert write failed");
}

bool Database::saveAlertRules(const std::vector<AlertRule>& rules) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;

    if (!execLocked("BEGIN IMMEDIATE;")) return false;
    if (!execLocked("DELETE FROM alert_rules;")) {
        execLocked("ROLLBACK;");
        return false;
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO alert_rules (id, name, metric, threshold, above, sustain_seconds, enabled) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        execLocked("ROLLBACK;");
        return false;
    }

    bool ok = true;
    for (const auto& r : rules) {
        ok = writeRow(stmt, r.id, r.name, static_cast<int>(r.metric), r.threshold,
                      r.above, r.sustainSeconds, r.enabled);
        if (!ok) break;
    }
    sqlite3_finalize(stmt);
    return finishWriteLocked(ok);
}

std::vector<AlertRule> Database::loadAlertRules() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<AlertRule> rules;
    if (!db_) return rules;

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, name, metric, threshold, above, sustain_seconds, enabled "
        "FROM alert_rules ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return rules;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AlertRule r;
        r.id = sqlite3_column_int(stmt, 0);
        const char* nm = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        r.name = nm ? nm : "";
        int m = sqlite3_column_int(stmt, 2);
        if (m < 0 || m >= static_cast<int>(AlertMetric::Count)) m = 0;
        r.metric         = static_cast<AlertMetric>(m);
        r.threshold      = static_cast<float>(sqlite3_column_double(stmt, 3));
        r.above          = sqlite3_column_int(stmt, 4) != 0;
        r.sustainSeconds = std::max(1, sqlite3_column_int(stmt, 5));
        r.enabled        = sqlite3_column_int(stmt, 6) != 0;
        rules.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return rules;
}

std::vector<AlertEvent> Database::loadRecentAlertEvents(int limit) const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<AlertEvent> out;
    if (!db_ || limit <= 0) return out;

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT timestamp, rule_name, message, value, threshold "
        "FROM alert_events ORDER BY id DESC LIMIT ?;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        AlertEvent ev;
        auto colStr = [&](int c) -> std::string {
            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            return p ? p : "";
        };
        ev.timestamp = colStr(0);
        ev.ruleName  = colStr(1);
        ev.message   = colStr(2);
        ev.value     = static_cast<float>(sqlite3_column_double(stmt, 3));
        ev.threshold = static_cast<float>(sqlite3_column_double(stmt, 4));
        out.push_back(std::move(ev));
    }
    sqlite3_finalize(stmt);
    std::reverse(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------------------
// Flight Recorder Incidents
// ---------------------------------------------------------------------------

static std::string serializeFrames(const std::vector<FlightFrame>& frames) {
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2);
    for (const auto& f : frames) {
        std::string proc = f.topCpuProc;
        for (char& c : proc) if (c == '|' || c == '\n' || c == '\r') c = '_';
        ss << f.relSec << '|' << f.cpuUsage << '|' << f.maxCoreUse << '|'
           << f.memUsage << '|' << f.diskReadMBs << '|' << f.diskWriteMBs << '|'
           << f.diskLatMs << '|' << f.gpuUsage << '|' << f.netDownMBs << '|'
           << f.tempC << '|' << proc << '|' << f.topCpuPct << '\n';
    }
    return ss.str();
}

static std::vector<FlightFrame> deserializeFrames(const std::string& blob) {
    std::vector<FlightFrame> out;
    std::istringstream ss(blob);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.empty()) continue;
        std::vector<std::string> parts;
        std::istringstream ls(line);
        std::string tok;
        while (std::getline(ls, tok, '|')) parts.push_back(tok);
        if (parts.size() < 12) continue;
        try {
            FlightFrame f;
            f.relSec       = std::stof(parts[0]);
            f.cpuUsage     = std::stof(parts[1]);
            f.maxCoreUse   = std::stof(parts[2]);
            f.memUsage     = std::stof(parts[3]);
            f.diskReadMBs  = std::stof(parts[4]);
            f.diskWriteMBs = std::stof(parts[5]);
            f.diskLatMs    = std::stof(parts[6]);
            f.gpuUsage     = std::stof(parts[7]);
            f.netDownMBs   = std::stof(parts[8]);
            f.tempC        = std::stof(parts[9]);
            f.topCpuProc   = parts[10];
            f.topCpuPct    = std::stof(parts[11]);
            out.push_back(std::move(f));
        } catch (...) {}
    }
    return out;
}

int Database::insertIncident(const IncidentSnapshot& inc) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return 0;

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO incidents (timestamp, trigger_category, summary, culprit_process,"
        " culprit_pid, peak_cpu, peak_mem, peak_disk_lat, peak_temp, timeline_blob) "
        "VALUES (?,?,?,?,?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;

    std::string blob = serializeFrames(inc.frames);
    std::string ts   = inc.timestamp.empty() ? formatTimestamp() : inc.timestamp;

    int insertedId = 0;
    if (writeRow(stmt, ts, inc.triggerCategory, inc.summary, inc.culpritProcess, inc.culpritPid,
                 inc.peakCpu, inc.peakMem, inc.peakDiskLatMs, inc.peakTempC, blob)) {
        insertedId = static_cast<int>(sqlite3_last_insert_rowid(db_));
    }
    sqlite3_finalize(stmt);
    return insertedId;
}

std::vector<IncidentSnapshot> Database::loadRecentIncidents(int limit) const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<IncidentSnapshot> out;
    if (!db_ || limit <= 0) return out;

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, timestamp, trigger_category, summary, culprit_process, culprit_pid,"
        " peak_cpu, peak_mem, peak_disk_lat, peak_temp, timeline_blob "
        "FROM incidents ORDER BY id DESC LIMIT ?;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;

    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto colStr = [&](int c) -> std::string {
            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            return p ? p : "";
        };
        IncidentSnapshot inc;
        inc.id              = sqlite3_column_int(stmt, 0);
        inc.timestamp       = colStr(1);
        inc.triggerCategory = colStr(2);
        inc.summary         = colStr(3);
        inc.culpritProcess  = colStr(4);
        inc.culpritPid      = sqlite3_column_int(stmt, 5);
        inc.peakCpu         = static_cast<float>(sqlite3_column_double(stmt, 6));
        inc.peakMem         = static_cast<float>(sqlite3_column_double(stmt, 7));
        inc.peakDiskLatMs   = static_cast<float>(sqlite3_column_double(stmt, 8));
        inc.peakTempC       = static_cast<float>(sqlite3_column_double(stmt, 9));
        inc.frames          = deserializeFrames(colStr(10));
        out.push_back(std::move(inc));
    }
    sqlite3_finalize(stmt);
    return out;
}

// ---------------------------------------------------------------------------
// Process Automation Rules Persistence
// ---------------------------------------------------------------------------

bool Database::saveAutomationRules(const std::vector<ProcessAutomationRule>& rules) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;
    if (!execLocked("BEGIN IMMEDIATE;")) return false;
    if (!execLocked("DELETE FROM automation_rules;")) { execLocked("ROLLBACK;"); return false; }

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO automation_rules (id, pattern, enabled, target_priority,"
        " efficiency_mode, pin_mode, custom_affinity) VALUES (?,?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        execLocked("ROLLBACK;");
        return false;
    }

    bool ok = true;
    for (const auto& r : rules) {
        ok = writeRow(stmt, r.id, r.processPattern, r.enabled, r.targetPriority,
                      r.efficiencyMode, r.pinMode, static_cast<sqlite3_int64>(r.customAffinityMask));
        if (!ok) break;
    }
    sqlite3_finalize(stmt);
    return finishWriteLocked(ok);
}

std::vector<ProcessAutomationRule> Database::loadAutomationRules() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<ProcessAutomationRule> out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, pattern, enabled, target_priority, efficiency_mode, pin_mode, custom_affinity "
        "FROM automation_rules ORDER BY id ASC;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ProcessAutomationRule r;
        r.id = sqlite3_column_int(stmt, 0);
        const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        r.processPattern     = p ? p : "";
        r.enabled            = sqlite3_column_int(stmt, 2) != 0;
        r.targetPriority     = sqlite3_column_int(stmt, 3);
        r.efficiencyMode     = sqlite3_column_int(stmt, 4) != 0;
        r.pinMode            = sqlite3_column_int(stmt, 5);
        r.customAffinityMask = static_cast<uint64_t>(sqlite3_column_int64(stmt, 6));
        out.push_back(std::move(r));
    }
    sqlite3_finalize(stmt);
    return out;
}

// ---------------------------------------------------------------------------
// Startup / Persistence Baseline
// ---------------------------------------------------------------------------

bool Database::saveStartupBaseline(const std::vector<StartupEntry>& entries) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;
    if (!execLocked("BEGIN IMMEDIATE;")) return false;
    if (!execLocked("DELETE FROM startup_baseline;")) { execLocked("ROLLBACK;"); return false; }

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT OR REPLACE INTO startup_baseline (location, name, command) VALUES (?,?,?);";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        execLocked("ROLLBACK;");
        return false;
    }

    bool ok = true;
    for (const auto& e : entries) {
        ok = writeRow(stmt, e.location, e.name, e.command);
        if (!ok) break;
    }
    sqlite3_finalize(stmt);
    return finishWriteLocked(ok);
}

std::vector<StartupEntry> Database::loadStartupBaseline() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<StartupEntry> out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT location, name, command FROM startup_baseline;", -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto s = [&](int c) -> std::string {
            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            return p ? p : "";
        };
        out.push_back({s(0), s(1), s(2), false});
    }
    sqlite3_finalize(stmt);
    return out;
}

bool Database::hasStartupBaseline() const {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    bool has = false;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM startup_baseline;", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) has = (sqlite3_column_int64(stmt, 0) > 0);
        sqlite3_finalize(stmt);
    }
    return has;
}

// ---------------------------------------------------------------------------
// Boot-to-Boot Hardware Baseline & Change Detection
// ---------------------------------------------------------------------------

std::vector<HardwareChangeEvent> Database::checkAndUpdateHardwareBaseline(const SystemInfoSnapshot& info) {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<HardwareChangeEvent> newChanges;
    if (!db_) return newChanges;

    std::string ramGB = std::to_string(info.totalRAM / (1024ULL * 1024ULL)) + " MB (" +
                        std::to_string(info.memoryModules.size()) + " slots)";
    std::vector<std::pair<std::string, std::string>> cur = {
        {"OS",          info.osName + " " + info.osVersion},
        {"Kernel",      info.kernelVersion},
        {"CPU",         info.cpuModel + " (" + std::to_string(info.cpuLogicalCores) + "L)"},
        {"BIOS",        info.biosVendor + " " + info.biosVersion + " " + info.biosDate},
        {"Motherboard", info.motherboardVendor + " " + info.motherboardModel},
        {"Memory",      ramGB},
    };
    if (!info.gpuModel.empty()) cur.emplace_back("Primary GPU", info.gpuModel);

    // Keep the baseline read, change log and new baseline in the same transaction.
    if (!execLocked("BEGIN IMMEDIATE;")) return newChanges;
    std::unordered_map<std::string, std::string> prev;
    {
        sqlite3_stmt* stmt = nullptr;
        int rc = SQLITE_ERROR;
        if (sqlite3_prepare_v2(db_, "SELECT component, value FROM hardware_baseline;", -1, &stmt, nullptr) == SQLITE_OK) {
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const char* k = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                const char* v = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                if (k && v) prev[k] = v;
            }
            sqlite3_finalize(stmt);
        }
        if (rc != SQLITE_DONE) {
            finishWriteLocked(false);
            return newChanges;
        }
    }

    std::string ts = formatTimestamp();

    sqlite3_stmt* upStmt = nullptr;
    sqlite3_stmt* chStmt = nullptr;
    sqlite3_prepare_v2(db_,
        "INSERT OR REPLACE INTO hardware_baseline (component, value, updated_at) VALUES (?,?,?);",
        -1, &upStmt, nullptr);
    sqlite3_prepare_v2(db_,
        "INSERT INTO hardware_changes (timestamp, component, prev_value, curr_value) VALUES (?,?,?,?);",
        -1, &chStmt, nullptr);

    bool ok = upStmt && chStmt;
    for (const auto& [comp, val] : cur) {
        if (!ok) break;
        if (val.empty()) continue;
        auto it = prev.find(comp);
        if (it != prev.end() && it->second != val) {
            HardwareChangeEvent ev{ts, comp, it->second, val};
            newChanges.push_back(ev);
            ok = writeRow(chStmt, ts, comp, it->second, val);
        }
        ok = ok && writeRow(upStmt, comp, val, ts);
    }

    if (upStmt) sqlite3_finalize(upStmt);
    if (chStmt) sqlite3_finalize(chStmt);
    if (!finishWriteLocked(ok)) newChanges.clear();
    return newChanges;
}

std::vector<HardwareChangeEvent> Database::loadHardwareChanges(int limit) const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<HardwareChangeEvent> out;
    if (!db_ || limit <= 0) return out;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
        "SELECT timestamp, component, prev_value, curr_value FROM hardware_changes ORDER BY id DESC LIMIT ?;",
        -1, &stmt, nullptr) != SQLITE_OK) return out;
    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto s = [&](int c) -> std::string {
            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            return p ? p : "";
        };
        out.push_back({s(0), s(1), s(2), s(3)});
    }
    sqlite3_finalize(stmt);
    return out;
}

// ---------------------------------------------------------------------------
// Historical Time-Series Querying (downsampled)
// ---------------------------------------------------------------------------

static double parseTimestampEpoch(const std::string& ts) {
    std::tm tm{};
    std::istringstream ss(ts);
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) return 0.0;
    tm.tm_isdst = -1;
    std::time_t t = std::mktime(&tm);
    if (t == static_cast<std::time_t>(-1)) return 0.0;
    double fraction = 0;
    if (ts.size() == 23 && ts[19] == '.' && ts.find_first_not_of("0123456789",20) == std::string::npos)
        fraction = ((ts[20]-'0')*100 + (ts[21]-'0')*10 + ts[22]-'0') / 1000.0;
    return static_cast<double>(t) + fraction;
}

std::vector<HistoryPoint> Database::queryHistory(int hours, int maxPoints) const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<HistoryPoint> result;
    if (!db_) return result;
    if (maxPoints < 10) maxPoints = 10;

    // 1. Load CPU timestamps & usage in timeframe
    std::string whereClause = (hours > 0)
        ? " WHERE timestamp >= datetime('now', 'localtime', '-' || ? || ' hours') "
        : " ";

    std::vector<HistoryPoint> raw;
    {
        std::string sql =
            "SELECT timestamp, total_usage FROM cpu_metrics" + whereClause +
            "ORDER BY id ASC;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                HistoryPoint hp;
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                hp.timestamp = ts ? ts : "";
                hp.cpuUsage  = static_cast<float>(sqlite3_column_double(stmt, 1));
                raw.push_back(std::move(hp));
            }
            sqlite3_finalize(stmt);
        }
    }

    if (raw.empty()) return result;

    // Helper maps indexed by timestamp for fast join
    std::unordered_map<std::string, size_t> tsToIdx;
    tsToIdx.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        tsToIdx[raw[i].timestamp] = i;
    }

    // 2. Join Memory
    {
        std::string sql =
            "SELECT timestamp, usage_pct, swap_pct FROM memory_metrics" + whereClause + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!ts) continue;
                auto it = tsToIdx.find(ts);
                if (it != tsToIdx.end()) {
                    raw[it->second].memUsage  = static_cast<float>(sqlite3_column_double(stmt, 1));
                    raw[it->second].swapUsage = static_cast<float>(sqlite3_column_double(stmt, 2));
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    // 3. Join Network
    {
        std::string sql =
            "SELECT timestamp, upload_rate, download_rate FROM network_metrics" + whereClause + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!ts) continue;
                auto it = tsToIdx.find(ts);
                if (it != tsToIdx.end()) {
                    raw[it->second].netUpload   = static_cast<float>(sqlite3_column_double(stmt, 1));
                    raw[it->second].netDownload = static_cast<float>(sqlite3_column_double(stmt, 2));
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    // 4. Join Disk (aggregate max/sum per timestamp)
    {
        std::string sql =
            "SELECT timestamp, MAX(read_rate), MAX(write_rate), MAX(completed_utc_us) FROM disk_metrics" + whereClause +
            "GROUP BY timestamp;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!ts) continue;
                auto it = tsToIdx.find(ts);
                if (it != tsToIdx.end()) {
                    auto& point = raw[it->second];
                    if (sqlite3_column_type(stmt, 1) != SQLITE_NULL)
                        point.diskRead = static_cast<float>(sqlite3_column_double(stmt, 1));
                    if (sqlite3_column_type(stmt, 2) != SQLITE_NULL)
                        point.diskWrite = static_cast<float>(sqlite3_column_double(stmt, 2));
                    point.diskCompletedUtcUs = sqlite3_column_int64(stmt, 3);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    // 5. Join GPU (primary GPU / max util)
    {
        std::string sql =
            "SELECT timestamp, MAX(utilization), MAX(temperature), MAX(completed_utc_us) FROM gpu_metrics" + whereClause +
            "GROUP BY timestamp;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!ts) continue;
                auto it = tsToIdx.find(ts);
                if (it != tsToIdx.end()) {
                    raw[it->second].gpuUsage = static_cast<float>(sqlite3_column_double(stmt, 1));
                    raw[it->second].gpuTemp  = static_cast<float>(sqlite3_column_double(stmt, 2));
                    raw[it->second].gpuCompletedUtcUs = sqlite3_column_int64(stmt, 3);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    // 6. Join Power
    {
        std::string sql =
            "SELECT timestamp, charge_pct, completed_utc_us FROM power_metrics" + whereClause + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (hours > 0) sqlite3_bind_int(stmt, 1, hours);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!ts) continue;
                auto it = tsToIdx.find(ts);
                if (it != tsToIdx.end()) {
                    raw[it->second].batteryPct = static_cast<float>(sqlite3_column_double(stmt, 1));
                    raw[it->second].sensorCompletedUtcUs = sqlite3_column_int64(stmt, 2);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    // Compute relative seconds & downsample uniformly if needed
    double t0 = parseTimestampEpoch(raw.front().timestamp);
    for (size_t i = 0; i < raw.size(); ++i) {
        double t = parseTimestampEpoch(raw[i].timestamp);
        raw[i].captureEpochSec = t;
        raw[i].epochOffsetSec = (t >= t0 && t0 > 0.0) ? (t - t0) : static_cast<double>(i);
    }

    if (static_cast<int>(raw.size()) <= maxPoints) {
        return raw;
    }

    result.reserve(static_cast<size_t>(maxPoints));
    double step = static_cast<double>(raw.size() - 1) / static_cast<double>(maxPoints - 1);
    for (int i = 0; i < maxPoints; ++i) {
        size_t idx = static_cast<size_t>(std::round(i * step));
        if (idx >= raw.size()) idx = raw.size() - 1;
        result.push_back(raw[idx]);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Database Stats & Maintenance
// ---------------------------------------------------------------------------

DatabaseStats Database::getStats() const {
    std::lock_guard<std::mutex> lock(mtx_);
    DatabaseStats st;
    if (!db_) return st;

    std::error_code ec;
    if (dbPath_ != ":memory:" && fs::exists(dbPath_, ec)) {
        st.fileSizeBytes = fs::file_size(dbPath_, ec);
        if (fs::exists(dbPath_ + "-wal", ec))
            st.fileSizeBytes += fs::file_size(dbPath_ + "-wal", ec);
    }

    auto countTable = [&](const char* tbl) -> uint64_t {
        std::string sql = "SELECT COUNT(*) FROM " + std::string(tbl) + ";";
        sqlite3_stmt* stmt = nullptr;
        uint64_t cnt = 0;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW)
                cnt = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
            sqlite3_finalize(stmt);
        }
        return cnt;
    };

    st.cpuRows   = countTable("cpu_metrics");
    st.memRows   = countTable("memory_metrics");
    st.netRows   = countTable("network_metrics");
    st.diskRows  = countTable("disk_metrics");
    st.gpuRows   = countTable("gpu_metrics");
    st.powerRows    = countTable("power_metrics");
    st.alertRows    = countTable("alert_events");
    st.incidentRows = countTable("incidents");

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT MIN(timestamp), MAX(timestamp) FROM cpu_metrics;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* mn = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const char* mx = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            if (mn) st.oldestTimestamp = mn;
            if (mx) st.newestTimestamp = mx;
        }
        sqlite3_finalize(stmt);
    }
    return st;
}

void Database::pruneOlderThan(int days) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return;
    if (days < 0) days = 0;

    const char* tables[] = {
        "cpu_metrics", "memory_metrics", "network_metrics",
        "disk_metrics", "gpu_metrics", "power_metrics", "alert_events"
    };

    if (!execLocked("BEGIN IMMEDIATE;")) return;
    for (const char* t : tables) {
        std::string sql =
            "DELETE FROM " + std::string(t) +
            " WHERE timestamp < datetime('now', 'localtime', '-' || ? || ' days');";
        sqlite3_stmt* stmt = nullptr;
        const bool ok = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK &&
                        writeRow(stmt, days);
        sqlite3_finalize(stmt);
        if (!ok) {
            finishWriteLocked(false);
            return;
        }
    }
    if (!finishWriteLocked(true)) return;
    Logger::log("DB: pruned data older than " + std::to_string(days) + " days");
}

bool Database::checkpointAndVacuum() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!db_) return false;
    if (sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr) != SQLITE_OK)
        return false;
    bool ok = execLocked("VACUUM;");
    if (ok) Logger::log("DB: checkpoint & VACUUM completed");
    return ok;
}

// ---------------------------------------------------------------------------
// Safe CSV escaping & export
// ---------------------------------------------------------------------------

std::string Database::escapeCsvField(const std::string& raw, bool isNumeric) {
    std::string val = raw;

    // Neutralize CSV/Excel formula injection on non-numeric text values
    if (!isNumeric) neutralizeSpreadsheetText(val);

    bool needQuotes = false;
    for (char c : val) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            needQuotes = true;
            break;
        }
    }
    if (!needQuotes) return val;

    std::string out;
    out.reserve(val.size() + 4);
    out.push_back('"');
    for (char c : val) {
        if (c == '"') out += "\"\"";
        else          out.push_back(c);
    }
    out.push_back('"');
    return out;
}

ExportResult Database::exportToCSV(const std::string& directory) {
    return exportFiltered(directory, 0, true, true, true, true, true, true, true, true);
}

ExportResult Database::exportFiltered(const std::string& directory,
                                      int timeframeHours,
                                      bool cpu, bool memory, bool network,
                                      bool disk, bool gpu,
                                      bool csvFormat,
                                      bool power,
                                      bool alerts)
{
    std::lock_guard<std::mutex> lock(mtx_);
    ExportResult res;
    if (!db_) {
        res.message = "Database not open";
        return res;
    }

    std::string dir = directory.empty() ? "." : directory;
    if (dir.find('\0') != std::string::npos) {
        res.message = "Invalid export directory";
        return res;
    }
    std::error_code ec;
    fs::path dirPath(dir);
    if (!fs::exists(dirPath, ec)) {
        fs::create_directories(dirPath, ec);
    }
    if (!fs::is_directory(dirPath, ec)) {
        res.message = "Invalid export directory: " + dir;
        return res;
    }

    struct TableDef {
        const char* table;
        const char* baseName;
        const char* header;
        bool        enabled;
    };

    TableDef defs[] = {
        {"cpu_metrics",     "cpu_metrics",
         "timestamp,total_usage,user_pct,system_pct,frequency,temperature,"
         "load_avg_1,load_avg_5,load_avg_15,context_switches,interrupts,"
         "core_count,thread_count",
         cpu},
        {"memory_metrics",  "memory_metrics",
         "timestamp,usage_pct,total_bytes,used_bytes,available_bytes,"
         "cached_bytes,buffered_bytes,swap_total,swap_used,swap_pct,"
         "committed,commit_limit,page_faults,top_process",
         memory},
        {"network_metrics", "network_metrics",
         "timestamp,upload_rate,download_rate,total_sent,total_recv,interface_count",
         network},
        {"disk_metrics",    "disk_metrics",
         "timestamp,device,mount_point,fs_type,usage_pct,total_bytes,"
         "used_bytes,read_rate,write_rate",
         disk},
        {"gpu_metrics",     "gpu_metrics",
         "timestamp,name,utilization,memory_used,memory_total,temperature,power_watts",
         gpu},
        {"power_metrics",   "power_metrics",
         "timestamp,has_battery,on_ac,charging,charge_pct,power_watts,"
         "voltage_v,wear_pct,cycle_count,status",
         power},
        {"alert_events",    "alert_events",
         "timestamp,rule_name,message,value,threshold",
         alerts},
    };

    const char* extension = csvFormat ? ".csv" : ".txt";
    const char* separator = csvFormat ? ","    : "\t";

    int requested = 0;
    for (const auto& def : defs) {
        if (!def.enabled) continue;
        ++requested;

        // Both identifiers and the column projection are application constants.
        // A database with additional columns cannot add them to a user export.
        std::string sql = "SELECT " + std::string(def.header) + " FROM " + def.table;
        if (timeframeHours > 0)
            sql += " WHERE timestamp >= datetime('now', 'localtime', '-' || ? || ' hours')";
        sql += " ORDER BY id ASC;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) continue;
        if (timeframeHours > 0 && sqlite3_bind_int(stmt, 1, timeframeHours) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            continue;
        }

        fs::path outPath = dirPath / (std::string(def.baseName) + extension);
        ExportStage stage;
        if (!safeExportTarget(outPath, db_) || !stage.create(dirPath)) {
            sqlite3_finalize(stmt);
            continue;
        }
        std::ofstream f(stage.file, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            sqlite3_finalize(stmt);
            continue;
        }

        std::string hdr(def.header);
        if (!csvFormat) {
            for (char& ch : hdr) {
                if (ch == ',') ch = '\t';
            }
        }
        f << hdr << "\n";

        int cols = sqlite3_column_count(stmt);
        int rc;
        uint64_t rows = 0;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            for (int i = 0; i < cols; ++i) {
                if (i > 0) f << separator;
                int colType = sqlite3_column_type(stmt, i);
                if (colType == SQLITE_NULL) continue;

                const char* val = reinterpret_cast<const char*>(
                    sqlite3_column_text(stmt, i));
                if (!val) continue;

                bool isNum = (colType == SQLITE_INTEGER || colType == SQLITE_FLOAT);
                if (csvFormat) {
                    f << escapeCsvField(val, isNum);
                } else {
                    std::string s(val);
                    for (char& c : s) {
                        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
                    }
                    if (!isNum) neutralizeSpreadsheetText(s);
                    f << s;
                }
            }
            f << "\n";
            ++rows;
        }
        sqlite3_finalize(stmt);
        f.close();
        if (rc != SQLITE_DONE || !f || !safeExportTarget(outPath, db_)) continue;
#ifndef _WIN32
        if (::chmod(stage.file.c_str(), 0600) != 0) continue;
#endif
        fs::rename(stage.file, outPath, ec);
        if (ec) continue;
        res.rowsWritten += rows;
        ++res.filesWritten;
    }

    res.ok = (requested > 0 && res.filesWritten == requested);
    res.message = res.ok
        ? ("Exported " + std::to_string(res.filesWritten) + " file(s), " +
           std::to_string(res.rowsWritten) + " row(s)")
        : "No tables selected or failed to write export files";
    return res;
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

bool Database::execLocked(const char* sql) const {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) {
            Logger::error("DB: SQL operation failed, code " + std::to_string(sqlite3_errcode(db_)));
            sqlite3_free(err);
        }
        return false;
    }
    return true;
}

std::string Database::formatTimestamp(int64_t sampleMs) {
    const auto tt = sampleMs > 0 ? static_cast<std::time_t>(sampleMs/1000) : std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    std::ostringstream ss;
    ss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (sampleMs > 0) ss << '.' << std::setfill('0') << std::setw(3) << sampleMs % 1000;
    return ss.str();
}
