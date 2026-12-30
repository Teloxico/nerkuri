#pragma once

#ifdef __linux__

#include "../metrics.h"

#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/tcp.h>
#include <netinet/in.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <span>
#include <unordered_map>

namespace rm::net {

struct SocketRow {
    TcpConnection connection;
    uint64_t inode = 0;
    uint64_t cookie = 0;
    std::chrono::steady_clock::time_point observed{};
};

// tcp_info grows at the end. Netlink payloads have only 4-byte alignment and
// an older kernel can supply a prefix of our build host's structure.
inline void readTcpInfo(std::span<const char> attributes, TcpConnection& connection) {
    while (attributes.size() >= sizeof(nlattr)) {
        nlattr header{};
        std::memcpy(&header, attributes.data(), sizeof header);
        if (header.nla_len < NLA_HDRLEN || header.nla_len > attributes.size()) return;
        if ((header.nla_type & NLA_TYPE_MASK) == INET_DIAG_INFO) {
            tcp_info info{};
            const size_t n = header.nla_len - NLA_HDRLEN;
            std::memcpy(&info, attributes.data() + NLA_HDRLEN, std::min(n, sizeof info));
            if (n >= offsetof(tcp_info, tcpi_rtt) + sizeof info.tcpi_rtt && info.tcpi_rtt)
                connection.rttMs = static_cast<float>(info.tcpi_rtt) / 1000.0f;
            if (n >= offsetof(tcp_info, tcpi_total_retrans) + sizeof info.tcpi_total_retrans)
                connection.totalRetrans = info.tcpi_total_retrans;
            if (n >= offsetof(tcp_info, tcpi_bytes_received) + sizeof info.tcpi_bytes_received) {
                connection.bytesAcked = info.tcpi_bytes_acked;
                connection.bytesReceived = info.tcpi_bytes_received;
                connection.hasTcpBytes = true;
            }
            return;
        }
        size_t stride = NLA_ALIGN(header.nla_len);
        if (stride > attributes.size()) return;
        attributes = attributes.subspan(stride);
    }
}

struct TcpBaseline {
    uint64_t inode, startTicks, acked, received;
    int pid;
    std::chrono::steady_clock::time_point observed;
};
using TcpHistory = std::unordered_map<uint64_t, TcpBaseline>;

// Only carry a baseline across consecutive complete observations. PID and
// inode alone are reusable. A socket can also change hands without closing.
inline bool sampleTcp(SocketRow& row, uint64_t startTicks, const TcpHistory& previous,
                      TcpHistory& current) {
    auto& c = row.connection;
    if (!c.hasTcpBytes || !row.cookie || row.cookie == UINT64_MAX) return false;
    TcpBaseline sample{row.inode, startTicks, c.bytesAcked, c.bytesReceived, c.pid, row.observed};
    if (!current.emplace(row.cookie, sample).second) return false;
    const auto it = previous.find(row.cookie);
    if (it == previous.end()) return false;
    const auto& prev = it->second;
    const double seconds = std::chrono::duration<double>(row.observed - prev.observed).count();
    if (seconds <= 0 || prev.inode != row.inode ||
        prev.acked > c.bytesAcked || prev.received > c.bytesReceived) return false;
    c.ackedBytesPerSec = static_cast<double>(c.bytesAcked - prev.acked) / seconds;
    c.receivedBytesPerSec = static_cast<double>(c.bytesReceived - prev.received) / seconds;
    return c.pid > 0 && c.pid == prev.pid && startTicks && startTicks == prev.startTicks;
}

struct SocketTable {
    uint8_t family;
    uint8_t protocol;
    const char* label;
    const char* procPath;
};

template <class Dump, class Fallback>
void collectTables(std::vector<SocketRow>& rows, Dump dump, Fallback fallback) {
    constexpr SocketTable tables[] = {
        {AF_INET,  IPPROTO_TCP, "TCP",  "/proc/net/tcp"},
        {AF_INET6, IPPROTO_TCP, "TCP6", "/proc/net/tcp6"},
        {AF_INET,  IPPROTO_UDP, "UDP",  "/proc/net/udp"},
        {AF_INET6, IPPROTO_UDP, "UDP6", "/proc/net/udp6"},
    };
    for (const auto& table : tables) {
        const size_t begin = rows.size();
        if (!dump(table, rows)) {
            rows.resize(begin); // Discard incomplete dump before replacing this table.
            fallback(table, rows);
        }
    }
}

} // namespace rm::net

#endif
