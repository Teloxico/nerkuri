/**
 * @file logger.cpp
 * @brief Thread-safe, rotating, injection-safe logger implementation.
 */

#include "logger.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

std::mutex            Logger::log_mutex_;
std::string           Logger::log_file_path_ = "Nerkuri.log";
std::ofstream         Logger::stream_;
uint64_t              Logger::current_bytes_ = 0;
uint64_t              Logger::max_bytes_     = 5ULL * 1024ULL * 1024ULL;
int                   Logger::max_backups_   = 2;
std::atomic<LogLevel> Logger::min_level_{LogLevel::Info};
std::atomic<bool>     Logger::console_{false};

std::string Logger::sanitize(const std::string& message) {
    constexpr size_t kMaxMsgLen = 2048;
    std::string out;
    out.reserve(std::min(message.size(), kMaxMsgLen));
    size_t limit = std::min(message.size(), kMaxMsgLen);
    for (size_t i = 0; i < limit; ++i) {
        unsigned char ch = static_cast<unsigned char>(message[i]);
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            out.push_back(' ');
        } else if (ch >= 0x20 && ch != 0x7F) {
            out.push_back(static_cast<char>(ch));
        }
    }
    if (message.size() > kMaxMsgLen) {
        out += "...[truncated]";
    }
    return out;
}

void Logger::openStreamLocked() {
    if (stream_.is_open()) {
        stream_.flush();
        stream_.close();
    }
    current_bytes_ = 0;
    std::error_code ec;
    if (fs::exists(log_file_path_, ec)) {
        auto sz = fs::file_size(log_file_path_, ec);
        if (!ec) current_bytes_ = sz;
    }
    stream_.open(log_file_path_, std::ios_base::app);
#ifndef _WIN32
    if (stream_.is_open()) {
        ::chmod(log_file_path_.c_str(), 0600);
    }
#endif
}

void Logger::rotateIfNeededLocked(size_t incoming_bytes) {
    if (max_bytes_ == 0 || current_bytes_ + incoming_bytes <= max_bytes_)
        return;

    if (stream_.is_open()) {
        stream_.flush();
        stream_.close();
    }

    std::error_code ec;
    if (max_backups_ > 0) {
        std::string oldest = log_file_path_ + "." + std::to_string(max_backups_);
        fs::remove(oldest, ec);
        for (int i = max_backups_ - 1; i >= 1; --i) {
            std::string src = log_file_path_ + "." + std::to_string(i);
            std::string dst = log_file_path_ + "." + std::to_string(i + 1);
            if (fs::exists(src, ec)) {
                fs::rename(src, dst, ec);
            }
        }
        if (fs::exists(log_file_path_, ec)) {
            fs::rename(log_file_path_, log_file_path_ + ".1", ec);
        }
    } else {
        fs::remove(log_file_path_, ec);
    }

    current_bytes_ = 0;
    stream_.open(log_file_path_, std::ios_base::trunc);
#ifndef _WIN32
    if (stream_.is_open()) {
        ::chmod(log_file_path_.c_str(), 0600);
    }
#endif
}

void Logger::initialize(const std::string& path, uint64_t max_file_bytes, int max_backups) {
    std::lock_guard<std::mutex> lk(log_mutex_);
    log_file_path_ = path.empty() ? "Nerkuri.log" : path;
    max_bytes_     = max_file_bytes;
    max_backups_   = (max_backups < 0) ? 0 : max_backups;
    openStreamLocked();
}

void Logger::disableFileOutput() {
    std::lock_guard<std::mutex> lk(log_mutex_);
    if (stream_.is_open()) stream_.close();
    log_file_path_.clear();
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lk(log_mutex_);
    if (stream_.is_open()) {
        stream_.flush();
        stream_.close();
    }
}

void Logger::flush() {
    std::lock_guard<std::mutex> lk(log_mutex_);
    if (stream_.is_open()) {
        stream_.flush();
    }
}

void Logger::setLevel(LogLevel level)       { min_level_.store(level, std::memory_order_relaxed); }
LogLevel Logger::getLevel()                 { return min_level_.load(std::memory_order_relaxed); }
void Logger::setConsoleOutput(bool enabled) { console_.store(enabled, std::memory_order_relaxed); }

void Logger::log(const std::string& msg)   { log(LogLevel::Info,    msg); }
void Logger::debug(const std::string& msg) { log(LogLevel::Debug,   msg); }
void Logger::warn(const std::string& msg)  { log(LogLevel::Warning, msg); }
void Logger::error(const std::string& msg) { log(LogLevel::Error,   msg); }

void Logger::log(LogLevel level, const std::string& message) {
    if (level < min_level_.load(std::memory_order_relaxed)) return;

    static const char* tags[] = {"[DBG]", "[INF]", "[WRN]", "[ERR]"};
    int idx = static_cast<int>(level);
    if (idx < 0 || idx > 3) idx = 1;
    const char* tag = tags[idx];

    auto now = std::chrono::system_clock::now();
    auto tt  = std::chrono::system_clock::to_time_t(now);
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                   now.time_since_epoch()) % 1000;
    if (ms.count() < 0) ms += std::chrono::milliseconds(1000);

    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif

    std::string clean = sanitize(message);

    std::ostringstream ss;
    ss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S")
       << '.' << std::setfill('0') << std::setw(3) << ms.count()
       << ' ' << tag << ' ' << clean << '\n';
    std::string line = ss.str();

    std::lock_guard<std::mutex> lk(log_mutex_);

    if (console_.load(std::memory_order_relaxed)) {
        (level >= LogLevel::Warning ? std::cerr : std::cout) << line;
    }

    if (log_file_path_.empty()) return;
    if (!stream_.is_open()) {
        openStreamLocked();
    }

    rotateIfNeededLocked(line.size());

    if (stream_.is_open()) {
        stream_.write(line.data(), static_cast<std::streamsize>(line.size()));
        stream_.flush();
        current_bytes_ += line.size();
    }
}
