/**
 * @file network_macos.cpp
 * @brief Rootless macOS interface, socket and opt-in nettop process measurements.
 */

#ifdef __APPLE__

#include "network_macos.h"
#include "macos_nettop.h"
#include "../process/macos_pids.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>
#include <unordered_map>

namespace {

using namespace std::chrono_literals;
using rm::net::mac::Identity;
using rm::net::mac::Sample;
using Clock = std::chrono::steady_clock;

Identity processIdentity(pid_t pid) {
    proc_bsdinfo bsd{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof bsd) != static_cast<int>(sizeof bsd) ||
        bsd.pbi_pid != static_cast<uint32_t>(pid)) return {};
    const auto name = [](const auto& text) {
        return std::string(text, strnlen(text, sizeof text));
    };
    return {bsd.pbi_start_tvsec * 1'000'000ULL + bsd.pbi_start_tvusec,
            bsd.pbi_name[0] ? name(bsd.pbi_name) : name(bsd.pbi_comm)};
}

// Use a local stream for all three standard descriptors. Nothing is ever
// written to the child. A /dev/null stdin can cause nettop to spin on EOF.
// CLOEXEC_DEFAULT keeps unrelated application descriptors out of the child.
int spawnNettop(int stream, pid_t& pid) {
    posix_spawnattr_t attrs;
    int error = posix_spawnattr_init(&attrs);
    if (error) return error;
    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_CLOEXEC_DEFAULT);
        for (int fd = 0; !error && fd <= STDERR_FILENO; ++fd)
            error = posix_spawn_file_actions_adddup2(&actions, stream, fd);
        if (!error) {
            char path[] = "/usr/bin/nettop", summary[] = "-P", numeric[] = "-n", raw[] = "-x";
            char delta[] = "-d", csv[] = "-L", two[] = "2", delay[] = "-s", three[] = "3";
            char select[] = "-J", columns[] = "time,bytes_in,bytes_out", locale[] = "LC_ALL=C";
            char* args[] = {path, summary, numeric, raw, delta, csv, two, delay, three,
                            select, columns, nullptr};
            char* env[] = {locale, nullptr};
            error = posix_spawn(&pid, path, &actions, &attrs, args, env);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attrs);
    return error;
}

struct NettopChild {
    int stream[2] = {-1, -1};
    pid_t pid = -1;

    ~NettopChild() {
        if (pid > 0) {
            int result;
            do { result = waitpid(pid, nullptr, WNOHANG); } while (result < 0 && errno == EINTR);
            if (!result) {
                kill(pid, SIGKILL);
                while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
        for (int fd : stream) if (fd >= 0) close(fd);
    }

    bool collect(std::stop_token stop, std::string& output) {
        const auto deadline = Clock::now() + 6s;
        // A stop wakes a blocked poll without a periodic timer or any writes.
        std::stop_callback cancel(stop, [this] { shutdown(stream[0], SHUT_RD); });
        bool eof = false;
        while (!stop.stop_requested()) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining <= 0ms) return false;
            if (eof) {
                int status = 0;
                const int result = waitpid(pid, &status, WNOHANG);
                if (result == pid) {
                    pid = -1;
                    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
                }
                if (result < 0 && errno != EINTR) return false;
                std::this_thread::sleep_for(2ms);
                continue;
            }
            pollfd watch{stream[0], POLLIN, 0};
            if (poll(&watch, 1, static_cast<int>(remaining.count())) < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (!watch.revents) return false;
            char data[8192];
            const auto n = recv(stream[0], data, sizeof data, MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                return false;
            }
            if (n == 0) eof = true;
            if (output.size() + static_cast<size_t>(n) > 1024 * 1024) return false;
            output.append(data, static_cast<size_t>(n));
        }
        return false;
    }
};

Sample sampleTraffic(std::stop_token stop) {
    std::unordered_map<int, Identity> before;
    for (pid_t pid : rm::macPids()) {
        if (stop.stop_requested()) return {};
        if (pid <= 0) continue;
        auto owner = processIdentity(pid);
        if (owner.startTime) before.emplace(pid, std::move(owner));
    }
    if (before.empty() || stop.stop_requested()) return {};
    NettopChild child;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, child.stream)) return {};
    for (int& fd : child.stream) {
        if (fd <= STDERR_FILENO) {
            const int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (copy < 0) return {};
            close(fd);
            fd = copy;
        } else if (fcntl(fd, F_SETFD, FD_CLOEXEC)) return {};
    }
    pid_t pid = -1;
    const int error = spawnNettop(child.stream[1], pid);
    if (error == EACCES || error == EPERM) return {"denied", {}};
    if (error == ENOENT) return {"unsupported", {}};
    if (error || pid <= 0) return {};
    child.pid = pid;
    close(child.stream[1]);
    child.stream[1] = -1;

    std::string output;
    if (!child.collect(stop, output)) {
        if (output.find("Permission denied") != output.npos ||
            output.find("Operation not permitted") != output.npos) return {"denied", {}};
        return {};
    }
    auto sample = rm::net::mac::parsePair(output, before, processIdentity);
    sample.completed = Clock::now();
    return sample;
}

// getifaddrs returns 32-bit byte counters. Match its AF_LINK index against a
// single 64-bit route table, retrying if interfaces changed during the read.
std::unordered_map<unsigned, if_msghdr2> readInterfaceCounters() {
    int mib[] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
    for (int attempt = 0; attempt < 3; ++attempt) {
        size_t size = 0;
        if (sysctl(mib, 6, nullptr, &size, nullptr, 0) || !size) return {};
        std::vector<unsigned char> buffer(size);
        if (sysctl(mib, 6, buffer.data(), &size, nullptr, 0)) {
            if (errno == ENOMEM) continue;
            return {};
        }
        if (size > buffer.size()) return {};
        std::unordered_map<unsigned, if_msghdr2> counters;
        for (size_t pos = 0; pos < size;) {
            if_msghdr2 header{};
            if (size - pos < 4) return {};
            std::memcpy(&header, buffer.data() + pos, 4);
            if (header.ifm_msglen < 4 || header.ifm_msglen > size - pos) return {};
            if (header.ifm_type == RTM_IFINFO2) {
                if (header.ifm_msglen < sizeof header) return {};
                std::memcpy(&header, buffer.data() + pos, sizeof header);
                counters.emplace(header.ifm_index, header);
            }
            pos += header.ifm_msglen;
        }
        return counters;
    }
    return {};
}

} // namespace

// Caller holds mtx_. The worker has no access to MacOSNetwork or any
// shared snapshot. Destroying this session cancels and joins the one pair.
struct MacOSNetwork::TrafficSession {
    Sample current{"warming", {}};
    std::future<Sample> pending;
    std::jthread worker;

    void update(NetworkSnapshot& out, Clock::time_point& nextAttempt,
                std::chrono::milliseconds interval) {
        const auto now = Clock::now();
        bool fresh = false;
        try {
            if (pending.valid() && pending.wait_for(0s) == std::future_status::ready) {
                current = pending.get();
                fresh = true;
            }
            // Latch helper, permission and format failures until a new opt-in.
            if (current.status == "warming" || current.status == "observed" ||
                current.status == "partial") {
                if (now - current.completed > 6s) current = {"warming", {}};
                if (!pending.valid() && now >= nextAttempt) {
                    nextAttempt = now + 3s;
                    std::packaged_task<Sample(std::stop_token)> job([interval](std::stop_token stop) {
                        // At long recorder intervals, take the pair close to
                        // the next read instead of publishing an old sample.
                        if (interval > 5s) {
                            std::condition_variable_any timer;
                            std::mutex mutex;
                            std::unique_lock lock(mutex);
                            timer.wait_for(lock, stop, interval - 5s, [] { return false; });
                        }
                        return stop.stop_requested() ? Sample{} : sampleTraffic(stop);
                    });
                    pending = job.get_future();
                    worker = std::jthread(std::move(job));
                }
            }
        } catch (const std::exception&) {
            current = {};
        }
        out.trafficStatus = current.status;
        if (!fresh && current.status == "observed") out.trafficStatus = "cached";
        if (!fresh && current.status == "partial") out.trafficStatus = "cached_partial";
        out.tcpByProcess = current.rows;
    }
};

MacOSNetwork::MacOSNetwork()
    : prevTime_(std::chrono::steady_clock::now())
{
    snap_.trafficKind = "process_bytes";
}

MacOSNetwork::~MacOSNetwork() = default;

void MacOSNetwork::setTrafficInterval(unsigned milliseconds) {
    std::lock_guard<std::mutex> lock(mtx_);
    const auto interval = std::chrono::milliseconds(milliseconds);
    if (interval == trafficInterval_) return;
    trafficInterval_ = interval;
    if (traffic_ && traffic_->pending.valid()) {
        traffic_ = std::make_unique<TrafficSession>();
        snap_.tcpByProcess.clear();
        snap_.trafficStatus = "warming";
    }
}

void MacOSNetwork::setTrafficEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (enabled == static_cast<bool>(traffic_)) return;
    if (enabled) traffic_ = std::make_unique<TrafficSession>();
    else traffic_.reset();
    snap_.tcpByProcess.clear();
    snap_.trafficStatus = enabled ? "warming" : "disabled";
}

std::string MacOSNetwork::tcpStateToString(int state) {
    switch (state) {
        case TSI_S_CLOSED:       return "CLOSED";
        case TSI_S_LISTEN:       return "LISTEN";
        case TSI_S_SYN_SENT:     return "SYN_SENT";
        case TSI_S_SYN_RECEIVED: return "SYN_RCVD";
        case TSI_S_ESTABLISHED:  return "ESTABLISHED";
        case TSI_S__CLOSE_WAIT:  return "CLOSE_WAIT";
        case TSI_S_FIN_WAIT_1:   return "FIN_WAIT1";
        case TSI_S_CLOSING:      return "CLOSING";
        case TSI_S_LAST_ACK:     return "LAST_ACK";
        case TSI_S_FIN_WAIT_2:   return "FIN_WAIT2";
        case TSI_S_TIME_WAIT:    return "TIME_WAIT";
        default:                 return "UNKNOWN";
    }
}

void MacOSNetwork::collectConnections(std::vector<TcpConnection>& out,
                                      int& estabCount, int& listenCount,
                                      std::string& topProc) const {
    std::unordered_map<std::string, int> procEstab;

    for (pid_t pid : rm::macPids()) {
        if (pid <= 0) continue;

        int fdBufSz = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
        if (fdBufSz <= 0 || fdBufSz % sizeof(proc_fdinfo)) continue;

        std::vector<proc_fdinfo> fds(static_cast<size_t>(fdBufSz) / sizeof(proc_fdinfo));
        int actual = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(), fdBufSz);
        if (actual <= 0 || actual > fdBufSz || actual % sizeof(proc_fdinfo)) continue;

        int nFds = actual / static_cast<int>(sizeof(proc_fdinfo));
        Identity owner;
        bool checkedOwner = false;
        const auto firstConnection = out.size();
        int established = 0, listening = 0;

        for (int j = 0; j < nFds; ++j) {
            if (fds[static_cast<size_t>(j)].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
            if (!checkedOwner) {
                owner = processIdentity(pid);
                checkedOwner = true;
            }

            socket_fdinfo si{};
            int r = proc_pidfdinfo(pid, fds[static_cast<size_t>(j)].proc_fd,
                                   PROC_PIDFDSOCKETINFO, &si, sizeof(si));
            if (r != static_cast<int>(sizeof(si))) continue;

            int fam = si.psi.soi_family;
            int kind = si.psi.soi_kind;
            if ((fam != AF_INET && fam != AF_INET6) ||
                (kind != SOCKINFO_TCP && (kind != SOCKINFO_IN || si.psi.soi_protocol != IPPROTO_UDP))) {
                continue;
            }

            TcpConnection conn;
            conn.pid         = static_cast<int>(pid);
            conn.processName = owner.name.empty() ? "Unknown" : owner.name;
            conn.startTime   = owner.startTime;

            const in_sockinfo& in = (kind == SOCKINFO_TCP) ? si.psi.soi_proto.pri_tcp.tcpsi_ini
                                                           : si.psi.soi_proto.pri_in;
            conn.localPort  = ntohs(static_cast<uint16_t>(in.insi_lport));
            conn.remotePort = ntohs(static_cast<uint16_t>(in.insi_fport));

            char lbuf[INET6_ADDRSTRLEN]{}, rbuf[INET6_ADDRSTRLEN]{};
            if (fam == AF_INET) {
                inet_ntop(AF_INET, &in.insi_laddr.ina_46.i46a_addr4, lbuf, sizeof(lbuf));
                inet_ntop(AF_INET, &in.insi_faddr.ina_46.i46a_addr4, rbuf, sizeof(rbuf));
                conn.protocol = (kind == SOCKINFO_TCP) ? "TCP" : "UDP";
            } else {
                inet_ntop(AF_INET6, &in.insi_laddr.ina_6, lbuf, sizeof(lbuf));
                inet_ntop(AF_INET6, &in.insi_faddr.ina_6, rbuf, sizeof(rbuf));
                conn.protocol = (kind == SOCKINFO_TCP) ? "TCP6" : "UDP6";
            }
            conn.localAddr  = lbuf;
            conn.remoteAddr = rbuf;

            if (kind == SOCKINFO_TCP) {
                conn.state = tcpStateToString(si.psi.soi_proto.pri_tcp.tcpsi_state);
                if (conn.state == "ESTABLISHED") {
                    ++established;
                } else if (conn.state == "LISTEN") {
                    ++listening;
                }
            } else {
                conn.state = "UDP";
            }
            out.push_back(std::move(conn));
        }
        if (out.size() == firstConnection) continue;
        if (owner.startTime && processIdentity(pid) != owner) {
            out.resize(firstConnection); // Exit, exec or PID reuse during enumeration.
            continue;
        }
        estabCount += established;
        listenCount += listening;
        if (established) procEstab[out[firstConnection].processName] += established;
    }

    if (!procEstab.empty()) {
        auto best = std::max_element(procEstab.begin(), procEstab.end(),
            [](const auto& a, const auto& b) { return a.second < b.second; });
        topProc = best->first;
    } else {
        topProc = "N/A";
    }
}

NetworkSnapshot MacOSNetwork::readTraffic() {
    NetworkSnapshot local;
    collectConnections(local.connections,local.establishedCount,local.listeningCount,local.topProcess);
    std::lock_guard lock(mtx_);
    local.trafficKind="process_bytes";
    if (traffic_) traffic_->update(local,nextTrafficAttempt_,trafficInterval_);
    return local;
}

void MacOSNetwork::update() {
    NetworkSnapshot local;
    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    struct ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) == 0) {
        const auto counters = readInterfaceCounters();
        std::unordered_map<std::string, NetworkInterfaceInfo> ifaceMap;
        std::unordered_map<std::string, IfPrev> newPrev;

        for (auto* ifa = ifap; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || !ifa->ifa_addr) continue;
            std::string name = ifa->ifa_name;
            if (name == "lo0" || (ifa->ifa_flags & IFF_LOOPBACK)) continue;

            auto& info = ifaceMap[name];
            if (info.name.empty()) {
                info.name       = name;
                info.isUp       = ((ifa->ifa_flags & IFF_UP) && (ifa->ifa_flags & IFF_RUNNING));
                info.isPhysical = (name.rfind("en", 0) == 0);
                if (name.rfind("en", 0) == 0)       info.type = (name == "en0") ? "Wi-Fi / Primary" : "Ethernet";
                else if (name.rfind("utun", 0) == 0) info.type = "VPN";
                else                                info.type = "Virtual";
            }

            int fam = ifa->ifa_addr->sa_family;
            if (fam == AF_INET && info.ipAddress.empty()) {
                auto* sa = reinterpret_cast<sockaddr_in*>(ifa->ifa_addr);
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) info.ipAddress = buf;
            } else if (fam == AF_INET6 && info.ipv6Address.empty()) {
                auto* sa6 = reinterpret_cast<sockaddr_in6*>(ifa->ifa_addr);
                char buf[INET6_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET6, &sa6->sin6_addr, buf, sizeof(buf))) info.ipv6Address = buf;
            } else if (fam == AF_LINK) {
                auto* sdl = reinterpret_cast<sockaddr_dl*>(ifa->ifa_addr);
                if (sdl->sdl_alen == 6) {
                    const unsigned char* mac = reinterpret_cast<const unsigned char*>(LLADDR(sdl));
                    char macBuf[18]{};
                    std::snprintf(macBuf, sizeof(macBuf), "%02X:%02X:%02X:%02X:%02X:%02X",
                                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
                    info.macAddress = macBuf;
                }
                const auto entry = counters.find(sdl->sdl_index);
                if (entry != counters.end()) {
                    const auto& data = entry->second.ifm_data;
                    info.hasCounters   = true;
                    info.totalRecv     = data.ifi_ibytes;
                    info.totalSent     = data.ifi_obytes;
                    info.packetsIn     = data.ifi_ipackets;
                    info.packetsOut    = data.ifi_opackets;
                    info.errorsIn      = data.ifi_ierrors;
                    info.errorsOut     = data.ifi_oerrors;
                    info.dropsIn       = data.ifi_iqdrops;
                    info.dropsOut      = static_cast<uint32_t>(entry->second.ifm_snd_drops);
                    info.mtu           = data.ifi_mtu;
                    info.linkSpeedMbps = static_cast<float>(data.ifi_baudrate) / 1e6f;

                    if (hasPrevSample_) {
                        auto pit = prevCounters_.find(name);
                        if (pit != prevCounters_.end() && pit->second.index == sdl->sdl_index) {
                            uint64_t dRx = (info.totalRecv >= pit->second.rxBytes) ? (info.totalRecv - pit->second.rxBytes) : 0;
                            uint64_t dTx = (info.totalSent >= pit->second.txBytes) ? (info.totalSent - pit->second.txBytes) : 0;
                            info.downloadRate = static_cast<float>(static_cast<double>(dRx) / dtSec);
                            info.uploadRate   = static_cast<float>(static_cast<double>(dTx) / dtSec);
                        }
                    }
                    newPrev[name] = {info.totalRecv, info.totalSent, sdl->sdl_index};
                }
            }
        }
        freeifaddrs(ifap);
        prevCounters_ = std::move(newPrev);

        bool hasPhysUp = false;
        for (auto& [k, info] : ifaceMap) {
            if (info.isUp) {
                ++local.activeInterfaces;
                if (info.isPhysical) hasPhysUp = true;
            }
            local.interfaces.push_back(std::move(info));
        }

        for (const auto& iface : local.interfaces) {
            bool countInTotal = hasPhysUp ? iface.isPhysical : iface.isUp;
            if (countInTotal) {
                local.totalBytesSent    += iface.totalSent;
                local.totalBytesRecv    += iface.totalRecv;
                local.totalUploadRate   += iface.uploadRate;
                local.totalDownloadRate += iface.downloadRate;
            }
        }
    } else {
        prevCounters_.clear();
    }

    collectConnections(local.connections, local.establishedCount, local.listeningCount, local.topProcess);

    float newHighUp   = std::max(highestUpload_,   local.totalUploadRate);
    float newHighDown = std::max(highestDownload_, local.totalDownloadRate);
    local.highestUpload   = newHighUp;
    local.highestDownload = newHighDown;

    {
        std::lock_guard<std::mutex> lock(mtx_);
        local.trafficKind = "process_bytes";
        if (traffic_) traffic_->update(local, nextTrafficAttempt_, trafficInterval_);
        snap_            = std::move(local);
        highestUpload_   = newHighUp;
        highestDownload_ = newHighDown;
    }
    hasPrevSample_ = true;
    prevTime_      = now;
}

NetworkSnapshot MacOSNetwork::snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return snap_;
}

#endif // __APPLE__
