/**
 * @file logger.h
 * @brief Thread-safe, injection-safe, rotating logger with severity levels.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

enum class LogLevel { Debug = 0, Info = 1, Warning = 2, Error = 3 };

class Logger {
public:
    static void initialize(const std::string& log_file_path,
                           uint64_t max_file_bytes = 5ULL * 1024ULL * 1024ULL,
                           int max_backups = 2);
    static void disableFileOutput();
    static void shutdown();
    static void flush();

    static void setLevel(LogLevel level);
    static LogLevel getLevel();
    static void setConsoleOutput(bool enabled);

    static void log(const std::string& message);                     // Info
    static void log(LogLevel level, const std::string& message);
    static void debug(const std::string& message);
    static void warn(const std::string& message);
    static void error(const std::string& message);

    /// @brief Strip control characters and newlines to prevent log injection.
    static std::string sanitize(const std::string& message);

private:
    static void openStreamLocked();
    static void rotateIfNeededLocked(size_t incoming_bytes);

    static std::mutex            log_mutex_;
    static std::string           log_file_path_;
    static std::ofstream         stream_;
    static uint64_t              current_bytes_;
    static uint64_t              max_bytes_;
    static int                   max_backups_;
    static std::atomic<LogLevel> min_level_;
    static std::atomic<bool>     console_;
};
