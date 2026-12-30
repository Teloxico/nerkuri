/**
 * @file network_windows.cpp
 * @brief Windows network monitoring using GetIfTable2Ex, GetAdaptersAddresses,
 *        and Extended TCP/UDP tables with WFP/NDIS filter deduplication.
 */

#ifdef _WIN32

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <appmodel.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <tcpmib.h>
#include <udpmib.h>
#include <psapi.h>

#include "network_windows.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

std::string wideToUtf8(const WCHAR* ws) {
    if (!ws || !ws[0]) return {};
    char buf[512]{};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
    return (n > 0) ? std::string(buf) : std::string{};
}

bool isFilterOrPseudoAdapter(const MIB_IF_ROW2& row, const std::string& desc) {
    if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) return true;
    if (row.InterfaceAndOperStatusFlags.FilterInterface) return true;
    if (desc.find("WFP ") != std::string::npos) return true;
    if (desc.find("LightWeight Filter") != std::string::npos) return true;
    if (desc.find("QoS Packet Scheduler") != std::string::npos) return true;
    if (desc.find("Kernel Debug") != std::string::npos) return true;
    if (desc.find("WAN Miniport") != std::string::npos) return true;
    if (desc.find("Microsoft Wi-Fi Direct Virtual") != std::string::npos) return true;
    return false;
}

std::string classifyInterfaceType(const MIB_IF_ROW2& row, const std::string& desc) {
    if (row.Type == IF_TYPE_IEEE80211 ||
        row.PhysicalMediumType == NdisPhysicalMediumNative802_11 ||
        row.PhysicalMediumType == NdisPhysicalMediumWirelessLan) {
        return "Wi-Fi";
    }
    if (row.Type == IF_TYPE_PPP || row.Type == IF_TYPE_TUNNEL ||
        desc.find("VPN") != std::string::npos ||
        desc.find("WireGuard") != std::string::npos ||
        desc.find("NordLynx") != std::string::npos ||
        desc.find("TAP-") != std::string::npos ||
        desc.find("Wintun") != std::string::npos ||
        desc.find("Tailscale") != std::string::npos) {
        return "VPN";
    }
    if (row.Type == IF_TYPE_ETHERNET_CSMACD) {
        return row.InterfaceAndOperStatusFlags.HardwareInterface ? "Ethernet" : "Virtual";
    }
    if (row.Type == IF_TYPE_WWANPP || row.Type == IF_TYPE_WWANPP2) {
        return "Cellular";
    }
    return row.InterfaceAndOperStatusFlags.HardwareInterface ? "Other" : "Virtual";
}

using rm::net::WinTcpKey;
using rm::net::WinTcpSample;

template<class Table, class Query, class Visit>
DWORD visitTable(std::vector<uint64_t>& scratch, Query query, Visit visit) {
    // Query into aligned storage immediately. Each table, including the
    // post-ESTATS identity check, is still a fresh OS observation.
    static_assert(alignof(Table) <= alignof(uint64_t));
    for (int attempt = 0; attempt < 4; ++attempt) {
        const size_t capacity = scratch.size() * sizeof(uint64_t);
        DWORD bytes = static_cast<DWORD>(capacity);
        const DWORD status = query(scratch.data(), &bytes);
        if (status == ERROR_INSUFFICIENT_BUFFER) {
            if (bytes <= capacity || bytes > MAXDWORD - 7 || attempt == 3) return status;
            scratch.resize((bytes + 7) / sizeof(uint64_t));
            continue;
        }
        if (status != NO_ERROR) return status;
        const auto* table = reinterpret_cast<const Table*>(scratch.data());
        constexpr size_t start = offsetof(Table, table);
        if (capacity < start || table->dwNumEntries > (capacity - start) / sizeof(table->table[0]))
            return ERROR_INVALID_DATA;
        for (DWORD i = 0; i < table->dwNumEntries; ++i) visit(table->table[i]);
        return NO_ERROR;
    }
    return ERROR_INSUFFICIENT_BUFFER;
}

template<class Row>
WinTcpKey tcpKey(const Row& row) {
    WinTcpKey key;
    if (row.liCreateTimestamp.QuadPart > 0)
        key.created = static_cast<uint64_t>(row.liCreateTimestamp.QuadPart);
    key.pid = static_cast<int>(row.dwOwningPid);
    key.localPort = static_cast<uint16_t>(row.dwLocalPort);
    key.remotePort = static_cast<uint16_t>(row.dwRemotePort);
    if constexpr (requires { row.ucLocalAddr; }) {
        key.ipv6 = true;
        key.localScope = row.dwLocalScopeId;
        key.remoteScope = row.dwRemoteScopeId;
        std::memcpy(key.local.data(), row.ucLocalAddr, 16);
        std::memcpy(key.remote.data(), row.ucRemoteAddr, 16);
    } else {
        std::memcpy(key.local.data(), &row.dwLocalAddr, 4);
        std::memcpy(key.remote.data(), &row.dwRemoteAddr, 4);
    }
    return key;
}

MIB_TCPROW tcp4Row(const WinTcpKey& key) {
    MIB_TCPROW row{};
    row.dwState = MIB_TCP_STATE_ESTAB;
    std::memcpy(&row.dwLocalAddr, key.local.data(), 4);
    std::memcpy(&row.dwRemoteAddr, key.remote.data(), 4);
    row.dwLocalPort = key.localPort;
    row.dwRemotePort = key.remotePort;
    return row;
}

MIB_TCP6ROW tcp6Row(const WinTcpKey& key) {
    // The state is first in MIB_TCP6ROW and near the end in an owner row.
    MIB_TCP6ROW row{};
    row.State = static_cast<MIB_TCP_STATE>(MIB_TCP_STATE_ESTAB);
    std::memcpy(&row.LocalAddr, key.local.data(), 16);
    std::memcpy(&row.RemoteAddr, key.remote.data(), 16);
    row.dwLocalScopeId = key.localScope;
    row.dwRemoteScopeId = key.remoteScope;
    row.dwLocalPort = key.localPort;
    row.dwRemotePort = key.remotePort;
    return row;
}

bool denied(DWORD status) {
    return status == ERROR_ACCESS_DENIED || status == ERROR_PRIVILEGE_NOT_HELD ||
           status == ERROR_ELEVATION_REQUIRED;
}

bool permanent(DWORD status) {
    return denied(status) || status == ERROR_NOT_SUPPORTED || status == ERROR_CALL_NOT_IMPLEMENTED;
}

} // namespace

WindowsNetwork::WindowsNetwork()
    : prevTime_(std::chrono::steady_clock::now())
{}

void WindowsNetwork::setTrafficEnabled(bool enabled) {
    std::lock_guard lock(trafficMutex_);
    if (trafficEnabled_ == enabled) return;
    trafficEnabled_ = enabled;
    previousTcp_.clear();
    sampleOffset_ = 0;
    std::lock_guard snapshotLock(mtx_);
    snap_.trafficStatus = enabled ? "warming" : "disabled";
    snap_.tcpByProcess.clear();
    snap_.tcpInfoCount = 0;
    for (auto& conn : snap_.connections) {
        conn.hasTcpBytes = false;
        conn.bytesAcked = conn.bytesReceived = 0;
        conn.ackedBytesPerSec = conn.receivedBytesPerSec = -1;
    }
}

void WindowsNetwork::setEstatsOptIn(bool enabled) {
    std::lock_guard lock(trafficMutex_);
    estatsOptIn_ = enabled;
}

bool WindowsNetwork::isAdministrator() const {
    BYTE sid[SECURITY_MAX_SID_SIZE]{};
    DWORD size = sizeof sid;
    BOOL member = FALSE;
    return CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &size) &&
           CheckTokenMembership(nullptr, sid, &member) && member;
}

uint32_t WindowsNetwork::readEstats(const WinTcpKey& key, bool& enabled, WinTcpSample& sample) const {
    TCP_ESTATS_DATA_RW_v0 rw{};
    TCP_ESTATS_DATA_ROD_v0 rod{};
    auto read = [&](auto get, auto row) {
        return get(&row, TcpConnectionEstatsData, reinterpret_cast<PUCHAR>(&rw), 0, sizeof rw,
                   nullptr, 0, 0, reinterpret_cast<PUCHAR>(&rod), 0, sizeof rod);
    };
    DWORD status = key.ipv6 ? read(GetPerTcp6ConnectionEStats, tcp6Row(key))
                            : read(GetPerTcpConnectionEStats, tcp4Row(key));
    // Even a successful call returns undefined ROD bytes when collection is off.
    enabled = status == NO_ERROR && rw.EnableCollection == TRUE;
    if (enabled) {
        sample.observed = std::chrono::steady_clock::now();
        sample.acked = rod.ThruBytesAcked;
        sample.received = rod.ThruBytesReceived;
    }
    return status;
}

uint32_t WindowsNetwork::enableEstats(const WinTcpKey& key) const {
    // Only invoked with separate explicit consent and an existing admin token.
    // Microsoft advises against disabling shared collection as this can reset
    // another monitor's counters. These settings end with the TCP connection.
    TCP_ESTATS_DATA_RW_v0 rw{TRUE};
    auto enable = [&](auto set, auto row) {
        return set(&row, TcpConnectionEstatsData, reinterpret_cast<PUCHAR>(&rw), 0, sizeof rw, 0);
    };
    return key.ipv6 ? enable(SetPerTcp6ConnectionEStats, tcp6Row(key))
                    : enable(SetPerTcpConnectionEStats, tcp4Row(key));
}

bool rm::net::applyTcpSample(TcpConnection& connection, const WinTcpKey& key,
                             const WinTcpSample& sample, const WinTcpHistory& previous) {
    if (!key.created || key.pid <= 0 || key.pid != connection.pid ||
        !sample.startTime || sample.startTime != connection.startTime ||
        sample.startTime > key.created) return false;
    connection.bytesAcked = sample.acked;
    connection.bytesReceived = sample.received;
    connection.hasTcpBytes = true;
    auto found = previous.find(key);
    if (found == previous.end()) return false;
    const auto& last = found->second;
    const auto seconds = std::chrono::duration<double>(sample.observed - last.observed).count();
    if (seconds <= 0 || last.startTime != sample.startTime ||
        last.acked > sample.acked || last.received > sample.received) return false;
    connection.ackedBytesPerSec = static_cast<double>(sample.acked - last.acked) / seconds;
    connection.receivedBytesPerSec = static_cast<double>(sample.received - last.received) / seconds;
    return true;
}

std::string WindowsNetwork::tcpStateToString(int state) {
    switch (state) {
        case  1: return "CLOSED";
        case  2: return "LISTEN";
        case  3: return "SYN_SENT";
        case  4: return "SYN_RCVD";
        case  5: return "ESTABLISHED";
        case  6: return "FIN_WAIT1";
        case  7: return "FIN_WAIT2";
        case  8: return "CLOSE_WAIT";
        case  9: return "CLOSING";
        case 10: return "LAST_ACK";
        case 11: return "TIME_WAIT";
        case 12: return "DELETE_TCB";
        default: return "UNKNOWN";
    }
}

WindowsNetwork::Owner WindowsNetwork::queryOwner(int pid, const Owner& previous) {
    if (pid <= 0) return {"System"};
    Owner owner;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!process) {
        owner.denied = GetLastError() == ERROR_ACCESS_DENIED;
        return owner;
    }
    WCHAR path[MAX_PATH]{};
    DWORD size = MAX_PATH;
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user))
        owner.startTime = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
    // Recheck access and creation time on the current handle every poll.
    // Never trust a cached name by PID alone or cache a failed name lookup.
    if (owner.startTime && owner.startTime == previous.startTime && previous.name != "Unknown") {
        CloseHandle(process);
        owner.name = previous.name;
        return owner;
    }
    const bool named = QueryFullProcessImageNameW(process, 0, path, &size) && size;
    CloseHandle(process);
    if (named) {
        const auto* slash = std::wcsrchr(path, L'\\');
        const auto name = wideToUtf8(slash ? slash + 1 : path);
        if (!name.empty()) owner.name = name;
    }
    return owner;
}

void WindowsNetwork::collectConnections(NetworkSnapshot& local) {
    std::vector<std::pair<size_t, WinTcpKey>> candidates;
    int mostConnections = 0;
    local.topProcess = "N/A";
    local.connections.reserve(expectedConnections_);

    auto append = [&](const auto& row) {
        auto& conn = local.connections.emplace_back();
        conn.pid = static_cast<int>(row.dwOwningPid);
        auto& owner = owners_[conn.pid];
        if (!owner.seen) {
            uint64_t bind = 0;
            if constexpr (requires { row.liCreateTimestamp; }) {
                if (row.liCreateTimestamp.QuadPart > 0)
                    bind = static_cast<uint64_t>(row.liCreateTimestamp.QuadPart);
            }
            // Recheck a prior denial when the visible bind changes. A PID
            // can be reassigned without an intervening empty socket table.
            if (!owner.denied || (bind && bind != owner.deniedBind)) {
                owner = queryOwner(conn.pid, owner);
                if (owner.denied) owner.deniedBind = bind;
            }
            owner.seen = true;
            owner.established = 0;
        }
        conn.processName = owner.name;
        if constexpr (requires { row.liCreateTimestamp; }) {
            // The bind must belong to this incarnation of the PID.
            if (row.liCreateTimestamp.QuadPart > 0) {
                if (owner.startTime <= static_cast<uint64_t>(row.liCreateTimestamp.QuadPart))
                    conn.startTime = owner.startTime;
                else {
                    conn.pid = 0;
                    conn.processName = "Unknown";
                }
            }
        }

        constexpr bool v6 = requires { row.ucLocalAddr; };
        constexpr bool tcp = requires { row.dwRemotePort; };
        char addr[INET6_ADDRSTRLEN]{};
        if constexpr (v6) inet_ntop(AF_INET6, row.ucLocalAddr, addr, sizeof addr);
        else inet_ntop(AF_INET, &row.dwLocalAddr, addr, sizeof addr);
        conn.localAddr = addr;
        conn.localPort = ntohs(static_cast<uint16_t>(row.dwLocalPort));
        if constexpr (tcp) {
            conn.protocol = v6 ? "TCP6" : "TCP";
            addr[0] = '\0';
            if (row.dwState == MIB_TCP_STATE_LISTEN) {
                conn.remoteAddr = "*"; // Remote fields are undefined for a listener.
            } else {
                if constexpr (v6) inet_ntop(AF_INET6, row.ucRemoteAddr, addr, sizeof addr);
                else inet_ntop(AF_INET, &row.dwRemoteAddr, addr, sizeof addr);
                conn.remoteAddr = addr;
                conn.remotePort = ntohs(static_cast<uint16_t>(row.dwRemotePort));
            }
            conn.state = tcpStateToString(static_cast<int>(row.dwState));
            if (row.dwState == MIB_TCP_STATE_ESTAB) {
                ++local.establishedCount;
                if (conn.pid > 0 && ++owner.established > mostConnections) {
                    mostConnections = owner.established;
                    local.topProcess = conn.processName;
                }
                if constexpr (requires { row.liCreateTimestamp; }) {
                    if (conn.startTime && conn.pid > 0)
                        candidates.emplace_back(local.connections.size() - 1, tcpKey(row));
                }
            } else if (row.dwState == MIB_TCP_STATE_LISTEN) ++local.listeningCount;
        } else {
            conn.protocol = v6 ? "UDP6" : "UDP";
            conn.remoteAddr = "*";
            conn.state = "UDP";
        }
    };

    // One scratch allocation per poll. Do not retain endpoint data between polls.
    // Owner-module rows include timestamps and are much larger than PID
    // rows. Retain a bounded size hint, never the endpoints in the buffer.
    std::vector<uint64_t> scratch(tableBytes_ / sizeof(uint64_t));
    bool tablesComplete = true;
    auto tcp = [](ULONG family, bool module, void* buf, DWORD* size) {
        return GetExtendedTcpTable(buf, size, FALSE, family,
                                  module ? TCP_TABLE_OWNER_MODULE_ALL : TCP_TABLE_OWNER_PID_ALL, 0);
    };
    auto udp = [](ULONG family, bool module, void* buf, DWORD* size) {
        return GetExtendedUdpTable(buf, size, FALSE, family,
                                  module ? UDP_TABLE_OWNER_MODULE : UDP_TABLE_OWNER_PID, 0);
    };
    // With traffic off, keep the smaller PID tables. A missing module table
    // still permits listing endpoints, but cannot establish a stable socket.
    auto collect = [&]<class ModuleTable, class PidTable>(int index, int family, auto query) {
        if (trafficEnabled_ && !tableBlock_[index]) {
            DWORD status = visitTable<ModuleTable>(scratch,
                [&](void* buf, DWORD* size) { return query(family, true, buf, size); }, append);
            if (status == NO_ERROR) return;
            if (permanent(status)) tableBlock_[index] = status;
        }
        if (index < 2) tablesComplete = false;
        visitTable<PidTable>(scratch,
            [&](void* buf, DWORD* size) { return query(family, false, buf, size); }, append);
    };
    collect.operator()<MIB_TCPTABLE_OWNER_MODULE, MIB_TCPTABLE_OWNER_PID>(0, AF_INET, tcp);
    collect.operator()<MIB_TCP6TABLE_OWNER_MODULE, MIB_TCP6TABLE_OWNER_PID>(1, AF_INET6, tcp);
    collect.operator()<MIB_UDPTABLE_OWNER_MODULE, MIB_UDPTABLE_OWNER_PID>(2, AF_INET, udp);
    collect.operator()<MIB_UDP6TABLE_OWNER_MODULE, MIB_UDP6TABLE_OWNER_PID>(3, AF_INET6, udp);
    tableBytes_ = std::min<size_t>(scratch.size() * sizeof(uint64_t), 256 * 1024);
    // One bounded count hint, no retained endpoint buffer.
    expectedConnections_ = std::min<size_t>(4096, local.connections.size() + 16);
    for (auto it = owners_.begin(); it != owners_.end();) {
        if (!it->second.seen) it = owners_.erase(it);
        else {
            it->second.seen = false;
            ++it;
        }
    }
    if (!trafficEnabled_) return;

    if (estatsOptIn_ && !canWriteEstats_.has_value()) {
        // Packaged apps only read existing counters. Never request elevation.
        UINT32 length = 0;
        canWriteEstats_ = GetCurrentPackageFullName(&length, nullptr) == APPMODEL_ERROR_NO_PACKAGE
                       && isAdministrator();
    }
    const bool canEnable = estatsOptIn_ && canWriteEstats_.value_or(false);
    struct Reading {
        size_t index;
        WinTcpSample sample;
        int matches = 0;
    };
    std::map<WinTcpKey, Reading> readings;
    // Bound ESTATS calls and history independently of the system table size.
    // Overlap adjacent windows so even a crowded table yields paired samples.
    constexpr size_t limit = 256;
    const size_t count = std::min(limit, candidates.size());
    bool needV4 = false, needV6 = false;
    for (size_t i = 0; i < count && !readBlock_; ++i) {
        const auto& [index, key] = candidates[(sampleOffset_ + i) % candidates.size()];
        WinTcpSample sample;
        sample.startTime = local.connections[index].startTime;
        bool enabled = false;
        DWORD status = readEstats(key, enabled, sample);
        if (status == NO_ERROR && !enabled && canEnable && !writeBlock_) {
            const DWORD result = enableEstats(key);
            if (permanent(result)) writeBlock_ = result;
            if (result == NO_ERROR) status = readEstats(key, enabled, sample);
        }
        if (permanent(status)) readBlock_ = status;
        if (status != NO_ERROR || !enabled) continue;
        readings.try_emplace(key, Reading{index, sample});
        if (key.ipv6) needV6 = true;
        else needV4 = true;
    }
    sampleOffset_ = candidates.size() > limit ? (sampleOffset_ + limit / 2) % candidates.size() : 0;

    // ESTATS reads use only addresses and ports. Recheck bind time and owner
    // after the reads, rejecting closed, replaced or ambiguous endpoints.
    auto confirm = [&](const auto& row) {
        if (row.dwState != MIB_TCP_STATE_ESTAB) return;
        auto it = readings.find(tcpKey(row));
        if (it != readings.end()) ++it->second.matches;
    };
    if (needV4) visitTable<MIB_TCPTABLE_OWNER_MODULE>(scratch,
        [&](void* buf, DWORD* size) { return tcp(AF_INET, true, buf, size); }, confirm);
    if (needV6) visitTable<MIB_TCP6TABLE_OWNER_MODULE>(scratch,
        [&](void* buf, DWORD* size) { return tcp(AF_INET6, true, buf, size); }, confirm);

    rm::net::WinTcpHistory next;
    std::unordered_map<int, ProcessTcpTraffic> processes;
    int rates = 0;
    for (const auto& [key, reading] : readings) {
        if (reading.matches != 1) continue;
        auto& conn = local.connections[reading.index];
        const bool paired = rm::net::applyTcpSample(conn, key, reading.sample, previousTcp_);
        if (!conn.hasTcpBytes) continue;
        next.emplace(key, reading.sample);
        ++local.tcpInfoCount;
        if (!paired) continue;
        ++rates;
        auto& group = processes[conn.pid];
        group.pid = conn.pid;
        group.processName = conn.processName;
        group.startTime = conn.startTime;
        ++group.sampledConnections;
        group.ackedBytesPerSec += conn.ackedBytesPerSec;
        group.receivedBytesPerSec += conn.receivedBytesPerSec;
    }
    previousTcp_ = std::move(next);
    for (auto& [pid, group] : processes) local.tcpByProcess.push_back(std::move(group));
    std::sort(local.tcpByProcess.begin(), local.tcpByProcess.end(), [](const auto& a, const auto& b) {
        const double first = a.ackedBytesPerSec + a.receivedBytesPerSec;
        const double second = b.ackedBytesPerSec + b.receivedBytesPerSec;
        return first != second ? first > second : a.pid < b.pid;
    });
    if (rates) local.trafficStatus = tablesComplete && rates == local.establishedCount
                                       ? "observed" : "partial";
    else if (local.tcpInfoCount) local.trafficStatus = "warming";
    else if (denied(readBlock_) || denied(tableBlock_[0]) || denied(tableBlock_[1]) ||
             (estatsOptIn_ && (!canEnable || denied(writeBlock_)))) local.trafficStatus = "denied";
    else if (readBlock_ || (estatsOptIn_ && writeBlock_) || (tableBlock_[0] && tableBlock_[1]))
        local.trafficStatus = "unsupported";
    else local.trafficStatus = "unavailable";
}

NetworkSnapshot WindowsNetwork::readTraffic() {
    NetworkSnapshot local;
    std::lock_guard lock(trafficMutex_);
    collectConnections(local);
    return local;
}

void WindowsNetwork::update() {
    NetworkSnapshot local;
    local.adapterDetailsDeferred = !adapterDetails_;

    // 1. Collect rich IPv4, IPv6, MAC, Gateway, DNS, MTU metadata via GetAdaptersAddresses
    struct AddrInfo {
        std::string ipv4;
        std::string ipv6;
        std::string mac;
        std::string gateway;
        std::string dns;
        uint32_t    mtu = 0;
    };
    std::unordered_map<uint64_t, AddrInfo> addrMap;

    if (adapterDetails_) {
        // The table below supplies interface names. Keep unicast, DNS and
        // gateways live, but skip lists the snapshot never reads.
        constexpr ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_FRIENDLY_NAME |
                                GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
        ULONG aaSize = 16384;
        std::vector<BYTE> aaBuf;
        ULONG rc = ERROR_BUFFER_OVERFLOW;
        for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
            aaBuf.resize(aaSize);
            rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr,
                                      reinterpret_cast<PIP_ADAPTER_ADDRESSES>(aaBuf.data()),
                                      &aaSize);
        }

        if (rc == NO_ERROR) {
            auto* pAA = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(aaBuf.data());
            for (auto* a = pAA; a; a = a->Next) {
                AddrInfo addressInfo;
                addressInfo.mtu = static_cast<uint32_t>(a->Mtu);

                for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                    if (!ua->Address.lpSockaddr) continue;
                    int fam = ua->Address.lpSockaddr->sa_family;
                    if (fam == AF_INET && addressInfo.ipv4.empty()) {
                        auto* sa = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
                        char buf[INET_ADDRSTRLEN]{};
                        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf)))
                            addressInfo.ipv4 = buf;
                    } else if (fam == AF_INET6 && addressInfo.ipv6.empty()) {
                        auto* sa6 = reinterpret_cast<sockaddr_in6*>(ua->Address.lpSockaddr);
                        char buf[INET6_ADDRSTRLEN]{};
                        if (inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf)))
                            addressInfo.ipv6 = buf;
                    }
                }

                if (a->PhysicalAddressLength == 6) {
                    char macBuf[18]{};
                    std::snprintf(macBuf, sizeof(macBuf),
                        "%02X:%02X:%02X:%02X:%02X:%02X",
                        a->PhysicalAddress[0], a->PhysicalAddress[1],
                        a->PhysicalAddress[2], a->PhysicalAddress[3],
                        a->PhysicalAddress[4], a->PhysicalAddress[5]);
                    addressInfo.mac = macBuf;
                }

                for (auto* gw = a->FirstGatewayAddress; gw; gw = gw->Next) {
                    if (!gw->Address.lpSockaddr) continue;
                    int fam = gw->Address.lpSockaddr->sa_family;
                    if (fam == AF_INET && addressInfo.gateway.empty()) {
                        auto* sa = reinterpret_cast<sockaddr_in*>(gw->Address.lpSockaddr);
                        char buf[INET_ADDRSTRLEN]{};
                        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf)))
                            addressInfo.gateway = buf;
                    }
                }

                int dnsCount = 0;
                for (auto* dns = a->FirstDnsServerAddress; dns && dnsCount < 3; dns = dns->Next) {
                    if (!dns->Address.lpSockaddr) continue;
                    int fam = dns->Address.lpSockaddr->sa_family;
                    char buf[INET6_ADDRSTRLEN]{};
                    if (fam == AF_INET) {
                        auto* sa = reinterpret_cast<sockaddr_in*>(dns->Address.lpSockaddr);
                        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
                            if (!addressInfo.dns.empty()) addressInfo.dns += ", ";
                            addressInfo.dns += buf;
                            ++dnsCount;
                        }
                    } else if (fam == AF_INET6) {
                        auto* sa6 = reinterpret_cast<sockaddr_in6*>(dns->Address.lpSockaddr);
                        if (inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf))) {
                            if (!addressInfo.dns.empty()) addressInfo.dns += ", ";
                            addressInfo.dns += buf;
                            ++dnsCount;
                        }
                    }
                }

                if (a->Luid.Value) addrMap[a->Luid.Value] = std::move(addressInfo);
            }
        }
    }

    // 2. Interface counters via GetIfTable2Ex (deduplicating WFP/NDIS LWF filters!)
    // Time the counter query itself. Switching views can add a variable
    // address lookup before this point and must not bias the byte rates.
    const auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;
    PMIB_IF_TABLE2 ifTable = nullptr;
    if (GetIfTable2Ex(MibIfTableNormal, &ifTable) == NO_ERROR && ifTable) {
        std::unordered_map<uint64_t, IfPrev> newPrev;
        bool hasAnyPhysicalUp = false;

        for (ULONG i = 0; i < ifTable->NumEntries; ++i) {
            const MIB_IF_ROW2& row = ifTable->Table[i];
            std::string desc = wideToUtf8(row.Description);

            if (isFilterOrPseudoAdapter(row, desc)) continue;

            // A numeric interface index can be reused between the two calls.
            const uint64_t luid = row.InterfaceLuid.Value;
            NetworkInterfaceInfo info;
            info.name        = wideToUtf8(row.Alias);
            info.description = desc;
            if (info.name.empty()) info.name = desc;
            info.type        = classifyInterfaceType(row, desc);
            info.isUp        = (row.OperStatus == IfOperStatusUp);
            info.isPhysical  = (row.InterfaceAndOperStatusFlags.HardwareInterface != 0 &&
                                row.InterfaceAndOperStatusFlags.ConnectorPresent != 0 &&
                                (row.Type == IF_TYPE_ETHERNET_CSMACD || row.Type == IF_TYPE_IEEE80211));

            if (row.TransmitLinkSpeed > 0 && row.TransmitLinkSpeed != UINT64_MAX) {
                info.linkSpeedMbps = static_cast<float>(
                    static_cast<double>(row.TransmitLinkSpeed) / 1'000'000.0);
            }

            info.hasCounters = true;
            info.totalRecv  = row.InOctets;
            info.totalSent  = row.OutOctets;
            info.packetsIn  = row.InUcastPkts + row.InNUcastPkts;
            info.packetsOut = row.OutUcastPkts + row.OutNUcastPkts;
            info.errorsIn   = row.InErrors;
            info.errorsOut  = row.OutErrors;
            info.dropsIn    = row.InDiscards;
            info.dropsOut   = row.OutDiscards;
            info.mtu        = static_cast<uint32_t>(row.Mtu);

            auto ait = addrMap.find(luid);
            if (ait != addrMap.end()) {
                info.ipAddress   = ait->second.ipv4;
                info.ipv6Address = ait->second.ipv6;
                info.macAddress  = ait->second.mac;
                info.gateway     = ait->second.gateway;
                info.dnsServers  = ait->second.dns;
                if (ait->second.mtu > 0) info.mtu = ait->second.mtu;
            }

            if (hasPrevSample_) {
                auto pit = prevCounters_.find(luid);
                if (pit != prevCounters_.end()) {
                    uint64_t dIn  = (row.InOctets  >= pit->second.inOctets)
                                    ? (row.InOctets  - pit->second.inOctets)  : 0;
                    uint64_t dOut = (row.OutOctets >= pit->second.outOctets)
                                    ? (row.OutOctets - pit->second.outOctets) : 0;
                    info.downloadRate = static_cast<float>(static_cast<double>(dIn)  / dtSec);
                    info.uploadRate   = static_cast<float>(static_cast<double>(dOut) / dtSec);
                }
            }

            newPrev[luid] = { row.InOctets, row.OutOctets };

            if (info.isUp) {
                ++local.activeInterfaces;
                if (info.isPhysical) hasAnyPhysicalUp = true;
            }

            local.interfaces.push_back(std::move(info));
        }

        // Aggregate totals strictly over physical interfaces (avoiding VPN/virtual double-count),
        // falling back to all UP non-filter interfaces only if no physical NIC exists (e.g. cloud VM).
        for (const auto& iface : local.interfaces) {
            bool countInTotal = hasAnyPhysicalUp ? iface.isPhysical : iface.isUp;
            if (countInTotal) {
                local.totalBytesSent    += iface.totalSent;
                local.totalBytesRecv    += iface.totalRecv;
                local.totalUploadRate   += iface.uploadRate;
                local.totalDownloadRate += iface.downloadRate;
            }
        }

        FreeMibTable(ifTable);
        prevCounters_ = std::move(newPrev);
    } else {
        prevCounters_.clear();
    }

    // Keep configuration stable through publication. Snapshot readers never
    // wait for IP Helper calls, and a disable cannot publish stale rates.
    std::lock_guard trafficLock(trafficMutex_);
    collectConnections(local);

    float newHighUp   = std::max(highestUpload_,   local.totalUploadRate);
    float newHighDown = std::max(highestDownload_, local.totalDownloadRate);
    local.highestUpload   = newHighUp;
    local.highestDownload = newHighDown;

    {
        std::lock_guard<std::mutex> lock(mtx_);
        snap_            = std::move(local);
        highestUpload_   = newHighUp;
        highestDownload_ = newHighDown;
    }

    hasPrevSample_ = true;
    prevTime_      = now;
}

NetworkSnapshot WindowsNetwork::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

#endif // _WIN32
