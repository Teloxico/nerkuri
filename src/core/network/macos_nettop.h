#pragma once

#include "../metrics.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <string_view>
#include <unordered_map>

namespace rm::net::mac {

struct Identity {
    uint64_t startTime = 0;
    std::string name;
    bool operator==(const Identity&) const = default;
};

struct Sample {
    std::string status = "unavailable";
    std::vector<ProcessTcpTraffic> rows;
    std::chrono::steady_clock::time_point completed{};
};

template<class T>
inline bool parseNumber(std::string_view field, T& value) {
    if (field.empty()) return false;
    auto parsed = std::from_chars(field.data(), field.data() + field.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == field.data() + field.size();
}

// nettop's "time" column is a local wall clock. Keep integer microseconds
// through subtraction, allow midnight and reject clock jumps below.
inline bool parseTime(std::string_view text, int64_t& micros) {
    if (text.size() < 10 || text.size() > 15 ||
        text[2] != ':' || text[5] != ':' || text[8] != '.') return false;
    unsigned h, m, s, us;
    if (!parseNumber(text.substr(0, 2), h) || h > 23 ||
        !parseNumber(text.substr(3, 2), m) || m > 59 ||
        !parseNumber(text.substr(6, 2), s) || s > 59 ||
        !parseNumber(text.substr(9), us)) return false;
    for (size_t i = text.size(); i < 15; ++i) us *= 10;
    micros = (h * 3600 + m * 60 + s) * 1'000'000LL + us;
    return true;
}

struct Row {
    std::string_view label;
    int64_t time = 0;
    uint64_t received = 0;
    uint64_t sent = 0;
};

// The process label may include dots, spaces and commas. Parse the PID
// suffix and the two counters from the right, never by splitting the name.
inline bool parseRow(std::string_view line, int& pid, Row& row) {
    auto right = [&](auto& value) {
        const auto sep = line.rfind(',');
        if (sep == line.npos || !parseNumber(line.substr(sep + 1), value)) return false;
        line = line.substr(0, sep);
        return true;
    };
    if (!right(row.sent) || !right(row.received)) return false;
    auto first = line.find(',');
    if (first == line.npos || !parseTime(line.substr(0, first), row.time)) return false;
    line.remove_prefix(first + 1);
    if (line.size() > 1 && line.front() == '"' && line.back() == '"')
        line = line.substr(1, line.size() - 2);
    const auto dot = line.rfind('.');
    if (dot == line.npos || !dot || !parseNumber(line.substr(dot + 1), pid) || pid <= 0)
        return false;
    row.label = line.substr(0, dot);
    return true;
}

// For -d -L 2, block one is cumulative. Only block two contains deltas.
// Each process must be unambiguous in both blocks and alive across the
// entire measurement with the same generation and native process name.
template<class Lookup>
Sample parsePair(std::string_view csv, const std::unordered_map<int, Identity>& before,
                 Lookup lookupNow) {
    if (csv.empty() || csv.back() != '\n') return {};
    std::unordered_map<int, Row> blocks[2];
    int count = 0;
    bool partial = false;
    while (!csv.empty()) {
        const auto end = csv.find('\n');
        auto line = csv.substr(0, end);
        csv.remove_prefix(end + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty()) continue;
        if (line.ends_with(',')) line.remove_suffix(1);
        if (line == "time,,bytes_in,bytes_out") {
            if (++count > 2) return {};
            continue;
        }
        if (!count) return {};
        int pid = 0;
        Row row;
        if (!parseRow(line, pid, row)) {
            partial = true;
            continue;
        }
        const auto [it, inserted] = blocks[count - 1].emplace(pid, row);
        if (!inserted) {
            it->second.label = {};
            partial = true;
        }
    }
    if (count != 2 || blocks[0].empty() || blocks[1].empty()) return {};
    if (blocks[0].size() != blocks[1].size()) partial = true;
    Sample sample;
    for (const auto& [pid, delta] : blocks[1]) {
        auto first = blocks[0].find(pid);
        auto owner = before.find(pid);
        if (first == blocks[0].end() || delta.label.empty() ||
            first->second.label != delta.label || owner == before.end() ||
            !owner->second.startTime || !owner->second.name.starts_with(delta.label) ||
            lookupNow(pid) != owner->second) {
            partial = true;
            continue;
        }
        int64_t elapsed = delta.time - first->second.time;
        if (elapsed < 0) elapsed += 86'400'000'000LL;
        // -s 3, allowing modest scheduling delay and timer coalescing.
        if (elapsed < 2'000'000 || elapsed > 5'000'000) {
            partial = true;
            continue;
        }
        const double seconds = static_cast<double>(elapsed) / 1e6;
        ProcessTcpTraffic traffic;
        traffic.pid = pid;
        traffic.startTime = owner->second.startTime;
        traffic.processName = owner->second.name;
        // The process summary does not expose a sampled connection count.
        traffic.receivedBytesPerSec = static_cast<double>(delta.received) / seconds;
        traffic.ackedBytesPerSec = static_cast<double>(delta.sent) / seconds;
        sample.rows.push_back(std::move(traffic));
    }
    std::sort(sample.rows.begin(), sample.rows.end(), [](const auto& a, const auto& b) {
        const double x = a.receivedBytesPerSec + a.ackedBytesPerSec;
        const double y = b.receivedBytesPerSec + b.ackedBytesPerSec;
        return x == y ? a.pid < b.pid : x > y;
    });
    sample.status = partial ? "partial" : "observed";
    return sample;
}

} // namespace rm::net::mac
