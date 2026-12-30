/**
 * @file network_linux.cpp
 * @brief Linux interface, connection and passive TCP statistics.
 */

#ifdef __linux__

#include "network_linux.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <array>

namespace fs = std::filesystem;

std::string LinuxNetwork::preadAll(int fd) {
    if (fd < 0) return {};
    std::string out;
    char buf[8192];
    off_t offset = 0;
    for (;;) {
        ssize_t n = ::pread(fd, buf, sizeof(buf), offset);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        offset += n;
        if (static_cast<size_t>(n) < sizeof(buf)) break;
    }
    return out;
}

LinuxNetwork::LinuxNetwork()
    : prevTime_(std::chrono::steady_clock::now())
{
    fdNetDev_ = ::open("/proc/net/dev", O_RDONLY | O_CLOEXEC);
}

LinuxNetwork::~LinuxNetwork() {
    if (fdNetDev_ >= 0) ::close(fdNetDev_);
}

std::string LinuxNetwork::tcpStateToString(int state) {
    switch (state) {
        case 0x01: return "ESTABLISHED";
        case 0x02: return "SYN_SENT";
        case 0x03: return "SYN_RECV";
        case 0x04: return "FIN_WAIT1";
        case 0x05: return "FIN_WAIT2";
        case 0x06: return "TIME_WAIT";
        case 0x07: return "CLOSE";
        case 0x08: return "CLOSE_WAIT";
        case 0x09: return "LAST_ACK";
        case 0x0A: return "LISTEN";
        case 0x0B: return "CLOSING";
        default:   return "UNKNOWN";
    }
}

namespace {

struct ProcessIdentity {
    std::string name;
    uint64_t startTicks = 0;
};

// Read from the same open proc directory as the FD links, so PID reuse
// cannot attach another process's name or start time to a disappearing FD.
ProcessIdentity readIdentity(int fdDirectory) {
    ProcessIdentity result{"Unknown"};
    const int fd = openat(fdDirectory, "../stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return result;
    char text[4096];
    const ssize_t n = read(fd, text, sizeof text);
    close(fd);
    if (n <= 0) return result;
    std::string stat(text, static_cast<size_t>(n));
    auto openParen = stat.find('(');
    auto closeParen = stat.rfind(')');
    if (openParen == std::string::npos || closeParen == std::string::npos || openParen >= closeParen)
        return result;
    result.name = stat.substr(openParen + 1, closeParen - openParen - 1);
    std::istringstream fields(stat.substr(closeParen + 1));
    std::string skipped;
    for (int field = 3; field < 22; ++field) {
        if (!(fields >> skipped)) return result;
    }
    fields >> result.startTicks;
    return result;
}

struct SocketOwners {
    std::unordered_map<uint64_t, int> byInode;
    std::unordered_map<int, ProcessIdentity> byPid;
};

SocketOwners findOwners(const std::vector<rm::net::SocketRow>& rows) {
    SocketOwners owners;
    for (const auto& row : rows) {
        if (row.inode) owners.byInode.emplace(row.inode, 0);
    }
    if (owners.byInode.empty()) return owners;
    DIR* proc = opendir("/proc");
    if (!proc) return owners;
    while (auto* process = readdir(proc)) {
        if (!std::isdigit(static_cast<unsigned char>(process->d_name[0]))) continue;
        const int pid = std::atoi(process->d_name);
        DIR* fds = opendir(("/proc/" + std::to_string(pid) + "/fd").c_str());
        if (!fds) continue;
        while (auto* entry = readdir(fds)) {
            if (entry->d_name[0] == '.') continue;
            char target[48]{};
            const ssize_t n = readlinkat(dirfd(fds), entry->d_name, target, sizeof target - 1);
            if (n <= 9 || std::strncmp(target, "socket:[", 8) || target[n - 1] != ']') continue;
            auto it = owners.byInode.find(std::strtoull(target + 8, nullptr, 10));
            if (it == owners.byInode.end()) continue;
            // Dup'ed descriptors in one process are fine. Never pick a winner
            // for a socket shared by several visible processes.
            if (it->second != 0 && it->second != pid) {
                it->second = -1;
                continue;
            }
            it->second = pid;
            if (!owners.byPid.contains(pid)) owners.byPid.emplace(pid, readIdentity(dirfd(fds)));
        }
        closedir(fds);
    }
    closedir(proc);
    return owners;
}

} // namespace

bool LinuxNetwork::isPhysicalInterface(const std::string& iface) {
    if (iface.rfind("veth", 0) == 0 || iface.rfind("docker", 0) == 0 ||
        iface.rfind("br-", 0) == 0 || iface.rfind("virbr", 0) == 0 ||
        iface.rfind("tun", 0) == 0 || iface.rfind("tap", 0) == 0 ||
        iface.rfind("wg", 0) == 0 || iface.rfind("tailscale", 0) == 0) {
        return false;
    }
    std::error_code ec;
    return fs::exists("/sys/class/net/" + iface + "/device", ec);
}

std::string LinuxNetwork::classifyInterface(const std::string& iface, bool isPhys) {
    std::error_code ec;
    if (fs::exists("/sys/class/net/" + iface + "/wireless", ec) ||
        iface.rfind("wl", 0) == 0) {
        return "Wi-Fi";
    }
    if (iface.rfind("tun", 0) == 0 || iface.rfind("tap", 0) == 0 ||
        iface.rfind("wg", 0) == 0 || iface.rfind("nordlynx", 0) == 0 ||
        iface.rfind("tailscale", 0) == 0) {
        return "VPN";
    }
    if (isPhys) return "Ethernet";
    return "Virtual";
}

float LinuxNetwork::readLinkSpeed(const std::string& iface) {
    std::ifstream f("/sys/class/net/" + iface + "/speed");
    int speed = 0;
    if (f >> speed && speed > 0) return static_cast<float>(speed);
    return 0.0f;
}

bool LinuxNetwork::readOperState(const std::string& iface) {
    std::ifstream f("/sys/class/net/" + iface + "/operstate");
    std::string state;
    if (!(f >> state)) return false;
    if (state != "unknown") return state == "up";
    // Drivers without an operational state (including tunnels) may still
    // carry traffic, but an administratively disabled link must stay down.
    std::ifstream flags("/sys/class/net/" + iface + "/flags");
    unsigned bits = 0;
    return (flags >> std::hex >> bits) && (bits & IFF_UP);
}

uint32_t LinuxNetwork::readMtu(const std::string& iface) {
    std::ifstream f("/sys/class/net/" + iface + "/mtu");
    uint32_t mtu = 0;
    return (f >> mtu) ? mtu : 0;
}

std::string LinuxNetwork::readDefaultGateway(const std::string& iface) {
    std::ifstream f("/proc/net/route");
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string dev;
        unsigned long dest = 0, gw = 0;
        if (ss >> dev >> std::hex >> dest >> gw) {
            if (dev == iface && dest == 0 && gw != 0) {
                in_addr a{};
                a.s_addr = static_cast<uint32_t>(gw);
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &a, buf, sizeof(buf))) return buf;
            }
        }
    }
    return {};
}

std::string LinuxNetwork::readDnsServers() {
    std::ifstream f("/etc/resolv.conf");
    std::string line, out;
    int count = 0;
    while (std::getline(f, line) && count < 3) {
        std::istringstream ss(line);
        std::string key, val;
        if (ss >> key >> val && key == "nameserver") {
            if (!out.empty()) out += ", ";
            out += val;
            ++count;
        }
    }
    return out;
}

void LinuxNetwork::parseNetDev(std::vector<NetworkInterfaceInfo>& ifaces, double dtSec) {
    std::istringstream f(preadAll(fdNetDev_));
    std::string line;
    std::getline(f, line);
    std::getline(f, line);

    std::unordered_map<std::string, IfPrev> newPrev;

    while (std::getline(f, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;

        std::string name = line.substr(0, colon);
        auto s = name.find_first_not_of(" \t");
        auto e = name.find_last_not_of(" \t");
        if (s == std::string::npos) continue;
        name = name.substr(s, e - s + 1);
        if (name == "lo") continue;

        std::istringstream ss(line.substr(colon + 1));
        uint64_t rxB = 0, rxP = 0, rxE = 0, rxD = 0, u1 = 0, u2 = 0, u3 = 0, u4 = 0;
        uint64_t txB = 0, txP = 0, txE = 0, txD = 0;
        if (!(ss >> rxB >> rxP >> rxE >> rxD >> u1 >> u2 >> u3 >> u4 >> txB >> txP >> txE >> txD))
            continue;

        NetworkInterfaceInfo info;
        info.name          = name;
        info.isPhysical    = isPhysicalInterface(name);
        info.type          = classifyInterface(name, info.isPhysical);
        info.isUp          = readOperState(name);
        info.linkSpeedMbps = readLinkSpeed(name);
        info.mtu           = readMtu(name);
        info.totalRecv     = rxB;
        info.totalSent     = txB;
        info.packetsIn     = rxP;
        info.packetsOut    = txP;
        info.errorsIn      = rxE;
        info.errorsOut     = txE;
        info.dropsIn       = rxD;
        info.dropsOut      = txD;
        info.hasCounters   = true;

        if (hasPrevSample_) {
            auto pit = prevCounters_.find(name);
            if (pit != prevCounters_.end()) {
                uint64_t dRx = (rxB >= pit->second.rxBytes) ? (rxB - pit->second.rxBytes) : 0;
                uint64_t dTx = (txB >= pit->second.txBytes) ? (txB - pit->second.txBytes) : 0;
                info.downloadRate = static_cast<float>(static_cast<double>(dRx) / dtSec);
                info.uploadRate   = static_cast<float>(static_cast<double>(dTx) / dtSec);
            }
        }
        newPrev[name] = {rxB, txB};
        ifaces.push_back(std::move(info));
    }

    prevCounters_ = std::move(newPrev);
}

void LinuxNetwork::fillAddressesAndMeta(std::vector<NetworkInterfaceInfo>& ifaces) const {
    struct ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) != 0) return;

    std::unordered_map<std::string, std::string> ip4Map, ip6Map, macMap;
    for (auto* ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) continue;
        std::string ifName = ifa->ifa_name;
        if (ifa->ifa_addr->sa_family == AF_INET && ip4Map[ifName].empty()) {
            auto* sa = reinterpret_cast<sockaddr_in*>(ifa->ifa_addr);
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) ip4Map[ifName] = buf;
        } else if (ifa->ifa_addr->sa_family == AF_INET6 && ip6Map[ifName].empty()) {
            auto* sa6 = reinterpret_cast<sockaddr_in6*>(ifa->ifa_addr);
            char buf[INET6_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf))) ip6Map[ifName] = buf;
        } else if (ifa->ifa_addr->sa_family == AF_PACKET) {
            auto* sll = reinterpret_cast<sockaddr_ll*>(ifa->ifa_addr);
            if (sll->sll_halen == 6) {
                char macBuf[18]{};
                std::snprintf(macBuf, sizeof(macBuf), "%02X:%02X:%02X:%02X:%02X:%02X",
                    sll->sll_addr[0], sll->sll_addr[1], sll->sll_addr[2],
                    sll->sll_addr[3], sll->sll_addr[4], sll->sll_addr[5]);
                macMap[ifName] = macBuf;
            }
        }
    }
    freeifaddrs(ifap);

    std::string dns = readDnsServers();
    for (auto& info : ifaces) {
        if (auto it = ip4Map.find(info.name); it != ip4Map.end()) info.ipAddress   = it->second;
        if (auto it = ip6Map.find(info.name); it != ip6Map.end()) info.ipv6Address = it->second;
        if (auto it = macMap.find(info.name); it != macMap.end()) info.macAddress  = it->second;
        if (info.isUp) {
            info.gateway    = readDefaultGateway(info.name);
            info.dnsServers = dns;
        }
    }
}

bool LinuxNetwork::queryNetlinkSockDiag(const rm::net::SocketTable& table,
                                        std::vector<rm::net::SocketRow>& out) {
    // Isolate each family/protocol: a timed-out or interrupted dump must
    // never be consumed as the next protocol's data.
    struct DiagnosticSocket {
        int fd = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
        ~DiagnosticSocket() { if (fd >= 0) ::close(fd); }
    } sock;
    if (sock.fd < 0) return false;
    timeval timeout{0, 200000};
    if (setsockopt(sock.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout)) return false;
    struct {
        nlmsghdr header;
        inet_diag_req_v2 request;
    } msg{};
    msg.header.nlmsg_len = sizeof msg;
    msg.header.nlmsg_type = SOCK_DIAG_BY_FAMILY;
    msg.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    msg.header.nlmsg_seq = 1;
    msg.request.sdiag_family = table.family;
    msg.request.sdiag_protocol = table.protocol;
    msg.request.idiag_states = ~0U;
    if (table.protocol == IPPROTO_TCP)
        msg.request.idiag_ext = 1U << (INET_DIAG_INFO - 1);

    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (sendto(sock.fd, &msg, sizeof msg, 0, reinterpret_cast<sockaddr*>(&kernel), sizeof kernel)
            != static_cast<ssize_t>(sizeof msg)) return false;

    alignas(nlmsghdr) std::array<char, 65536> buffer;
    for (;;) {
        sockaddr_nl source{};
        socklen_t addressSize = sizeof source;
        ssize_t len = recvfrom(sock.fd, buffer.data(), buffer.size(), MSG_TRUNC,
                               reinterpret_cast<sockaddr*>(&source), &addressSize);
        if (len <= 0 || static_cast<size_t>(len) > buffer.size() ||
            source.nl_family != AF_NETLINK || source.nl_pid != 0) return false;
        const auto observed = std::chrono::steady_clock::now();
        for (auto* h = reinterpret_cast<nlmsghdr*>(buffer.data());
             len > 0 && NLMSG_OK(h, static_cast<size_t>(len)); h = NLMSG_NEXT(h, len)) {
            if (h->nlmsg_seq != msg.header.nlmsg_seq || (h->nlmsg_flags & NLM_F_DUMP_INTR))
                return false;
            if (h->nlmsg_type == NLMSG_DONE) {
                if (h->nlmsg_len == NLMSG_HDRLEN) return true;
                if (h->nlmsg_len < NLMSG_LENGTH(sizeof(int))) return false;
                int error = 0;
                std::memcpy(&error, NLMSG_DATA(h), sizeof error);
                return error == 0;
            }
            if (h->nlmsg_type != SOCK_DIAG_BY_FAMILY ||
                h->nlmsg_len < NLMSG_LENGTH(sizeof(inet_diag_msg))) return false;
            inet_diag_msg diag{};
            std::memcpy(&diag, NLMSG_DATA(h), sizeof diag);
            if (diag.idiag_family != table.family) return false;

            auto& row = out.emplace_back();
            row.inode = diag.idiag_inode;
            row.observed = observed;
            auto& c = row.connection;
            c.protocol = table.label;
            c.localPort = ntohs(diag.id.idiag_sport);
            c.remotePort = ntohs(diag.id.idiag_dport);
            c.state = table.protocol == IPPROTO_UDP ? "UDP" : tcpStateToString(diag.idiag_state);
            char addr[INET6_ADDRSTRLEN]{};
            if (inet_ntop(table.family, diag.id.idiag_src, addr, sizeof addr)) c.localAddr = addr;
            if (inet_ntop(table.family, diag.id.idiag_dst, addr, sizeof addr)) c.remoteAddr = addr;
            if (c.state == "ESTABLISHED" || c.state == "CLOSE_WAIT") {
                row.cookie = static_cast<uint64_t>(diag.id.idiag_cookie[0]) |
                             (static_cast<uint64_t>(diag.id.idiag_cookie[1]) << 32);
                const auto offset = NLMSG_LENGTH(sizeof diag);
                const auto* payload = reinterpret_cast<const char*>(h) + offset;
                rm::net::readTcpInfo({payload, h->nlmsg_len - offset}, c);
            }
        }
        if (len != 0) return false;
    }
}

void LinuxNetwork::parseProcNet(const rm::net::SocketTable& table,
                               std::vector<rm::net::SocketRow>& out) {
    std::ifstream f(table.procPath);
    if (!f.is_open()) return;
    const bool isV6 = table.family == AF_INET6;
    std::string line;
    std::getline(f, line);
    const bool isUdp = table.protocol == IPPROTO_UDP;

    while (std::getline(f, line)) {
        std::istringstream ss(line);
        std::string sl, localHex, remoteHex, stHex, txrx, trtm, retrans;
        uint32_t uid = 0, timeout = 0;
        uint64_t inode = 0;
        if (!(ss >> sl >> localHex >> remoteHex >> stHex >> txrx >> trtm >> retrans >> uid >> timeout >> inode))
            continue;

        auto& row = out.emplace_back();
        row.inode = inode;
        auto& conn = row.connection;
        conn.protocol = table.label;
        conn.state    = isUdp ? "UDP" : tcpStateToString(static_cast<int>(std::strtol(stHex.c_str(), nullptr, 16)));

        auto parseAddr = [&](const std::string& hex, std::string& ip, uint16_t& port) {
            auto colon = hex.find(':');
            if (colon == std::string::npos) return;
            port = static_cast<uint16_t>(std::strtoul(hex.substr(colon + 1).c_str(), nullptr, 16));
            if (!isV6) {
                in_addr a{};
                a.s_addr = static_cast<uint32_t>(std::strtoul(hex.substr(0, colon).c_str(), nullptr, 16));
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &a, buf, sizeof(buf))) ip = buf;
            } else if (colon >= 32) {
                unsigned char addr[16]{};
                for (int i = 0; i < 4; ++i) {
                    uint32_t g = static_cast<uint32_t>(std::strtoul(hex.substr(i * 8, 8).c_str(), nullptr, 16));
                    std::memcpy(addr + i * 4, &g, sizeof g);
                }
                char buf[INET6_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET6, addr, buf, sizeof(buf))) ip = buf;
            }
        };

        parseAddr(localHex,  conn.localAddr,  conn.localPort);
        parseAddr(remoteHex, conn.remoteAddr, conn.remotePort);

    }
}

void LinuxNetwork::collectConnections(NetworkSnapshot& local) {
    std::vector<rm::net::SocketRow> rows;
    rm::net::collectTables(rows, queryNetlinkSockDiag, parseProcNet);
    const auto owners = findOwners(rows);
    rm::net::TcpHistory next;
    std::unordered_map<int, int> established;
    std::unordered_map<int, ProcessTcpTraffic> traffic;
    bool incomplete=false;
    local.connections.reserve(rows.size());
    for (auto& row : rows) {
        auto& c = row.connection;
        uint64_t startTicks = 0;
        auto owner = owners.byInode.find(row.inode);
        if (owner != owners.byInode.end() && owner->second > 0) {
            c.pid = owner->second;
            const auto& identity = owners.byPid.at(c.pid);
            c.processName = identity.name;
            c.startTime = startTicks = identity.startTicks;
        } else {
            c.processName = owner != owners.byInode.end() && owner->second < 0 ? "Shared" : "N/A";
        }

        if (c.hasTcpBytes) ++local.tcpInfoCount;
        if (trafficEnabled_ && rm::net::sampleTcp(row, startTicks, tcpHistory_, next)) {
            auto& group = traffic[c.pid];
            group.pid = c.pid;
            group.startTime = startTicks;
            group.processName = c.processName;
            ++group.sampledConnections;
            group.ackedBytesPerSec += c.ackedBytesPerSec;
            group.receivedBytesPerSec += c.receivedBytesPerSec;
        }
        if (c.state == "ESTABLISHED") {
            if (!c.hasTcpBytes) incomplete=true;
            ++local.establishedCount;
            if (c.pid > 0) ++established[c.pid];
        } else if (c.state == "LISTEN") {
            ++local.listeningCount;
        }
        local.connections.push_back(std::move(c));
    }
    tcpHistory_ = std::move(next);
    int matched = 0;
    for (const auto& entry : traffic) matched += entry.second.sampledConnections;
    local.trafficStatus = !trafficEnabled_ ? "disabled" : !local.tcpInfoCount ? "unavailable" : !matched ? "warming" :
        (incomplete || matched < local.tcpInfoCount) ? "partial" : "observed";
    for (auto& [pid, group] : traffic) local.tcpByProcess.push_back(std::move(group));
    std::sort(local.tcpByProcess.begin(), local.tcpByProcess.end(), [](const auto& a, const auto& b) {
        const auto first = a.ackedBytesPerSec + a.receivedBytesPerSec;
        const auto second = b.ackedBytesPerSec + b.receivedBytesPerSec;
        return first != second ? first > second : a.pid < b.pid;
    });
    const auto top = std::max_element(established.begin(), established.end(),
        [](const auto& a, const auto& b) { return a.second < b.second; });
    local.topProcess = top == established.end() ? "N/A" : owners.byPid.at(top->first).name;
}

NetworkSnapshot LinuxNetwork::readTraffic() {
    NetworkSnapshot local;
    collectConnections(local);
    return local;
}

void LinuxNetwork::update() {
    NetworkSnapshot local;
    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    parseNetDev(local.interfaces, dtSec);
    fillAddressesAndMeta(local.interfaces);

    bool hasPhysicalUp = false;
    for (const auto& iface : local.interfaces) {
        if (iface.isUp) {
            ++local.activeInterfaces;
            if (iface.isPhysical) hasPhysicalUp = true;
        }
    }

    // Avoid double-counting virtual bridge/veth/docker/VPN interfaces when physical NICs exist
    for (const auto& iface : local.interfaces) {
        bool countInTotal = hasPhysicalUp ? iface.isPhysical : iface.isUp;
        if (countInTotal) {
            local.totalBytesSent    += iface.totalSent;
            local.totalBytesRecv    += iface.totalRecv;
            local.totalUploadRate   += iface.uploadRate;
            local.totalDownloadRate += iface.downloadRate;
        }
    }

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

NetworkSnapshot LinuxNetwork::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

#endif // __linux__
