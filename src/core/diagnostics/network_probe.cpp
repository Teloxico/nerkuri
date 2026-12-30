/**
 * @file network_probe.cpp
 * @brief Cancellable TCP connection and optional gateway timing. Numeric IPv4
 *        only. No resolver, detached threads or background DNS requests.
 */

#include "network_probe.h"
#include "../platform.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>

#if RM_PLATFORM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <iphlpapi.h>
    #include <icmpapi.h>
#else
    #include <arpa/inet.h>
    #include <cerrno>
    #include <fcntl.h>
    #include <poll.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

bool validTarget(const std::string& ip) {
    in_addr addr{};
    if (ip.find('\0') != std::string::npos || inet_pton(AF_INET, ip.c_str(), &addr) != 1)
        return false;
    const auto first = ntohl(addr.s_addr) >> 24;
    return first != 0 && first < 224; // reject unspecified, multicast and broadcast
}

struct TcpSocket {
#if RM_PLATFORM_WINDOWS
    SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ~TcpSocket() { if (fd != INVALID_SOCKET) closesocket(fd); }
    bool nonblocking() const {
        u_long mode = 1;
        return fd != INVALID_SOCKET && ioctlsocket(fd, FIONBIO, &mode) == 0;
    }
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ~TcpSocket() { if (fd >= 0) ::close(fd); }
    bool nonblocking() const {
        int flags = fd < 0 ? -1 : fcntl(fd, F_GETFL, 0);
        return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
    }
#endif
};

float measureTcp(std::stop_token stop, const std::string& ip, uint16_t port,
                 std::chrono::milliseconds timeout) {
    if (stop.stop_requested()) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) return -1;
    TcpSocket socket;
    if (!socket.nonblocking()) return -1;

    const auto start = Clock::now();
    if (::connect(socket.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
#if RM_PLATFORM_WINDOWS
        if (WSAGetLastError() != WSAEWOULDBLOCK) return -1;
        WSAPOLLFD pfd{socket.fd, POLLWRNORM, 0};
#else
        if (errno != EINPROGRESS) return -1;
        pollfd pfd{socket.fd, POLLOUT, 0};
#endif
        // Short polls bound cancellation latency even when a firewall silently
        // drops every SYN. A writable socket can also indicate a failed connect.
        for (;;) {
            if (stop.stop_requested() || Clock::now() - start >= timeout) return -1;
#if RM_PLATFORM_WINDOWS
            int ready = WSAPoll(&pfd, 1, 40);
            int len = sizeof(int);
#else
            int ready = ::poll(&pfd, 1, 40);
            if (ready < 0 && errno == EINTR) continue;
            socklen_t len = sizeof(int);
#endif
            if (ready < 0) return -1;
            if (ready == 0) continue;
            int error = 0;
            if (!(pfd.revents & pfd.events) ||
                getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) != 0 ||
                error != 0) return -1;
            break;
        }
    }
    return std::chrono::duration<float, std::milli>(Clock::now() - start).count();
}

float measureGateway(std::stop_token stop, const std::string& gateway) {
    if (gateway.empty() || stop.stop_requested()) return -1;
#if RM_PLATFORM_WINDOWS
    in_addr dest{};
    if (inet_pton(AF_INET, gateway.c_str(), &dest) != 1) return -1;
    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) return -1;
    char payload[] = "RM_PROBE";
    alignas(ICMP_ECHO_REPLY) BYTE reply[sizeof(ICMP_ECHO_REPLY) + 64]{};
    const DWORD n = IcmpSendEcho(icmp, dest.s_addr, payload, sizeof(payload), nullptr,
                                 reply, sizeof(reply), 200);
    IcmpCloseHandle(icmp);
    auto* result = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply);
    return n && result->Status == IP_SUCCESS ? static_cast<float>(result->RoundTripTime) : -1;
#else
    float rtt = measureTcp(stop, gateway, 53, 800ms);
    if (rtt < 0) rtt = measureTcp(stop, gateway, 80, 800ms);
    return rtt;
#endif
}
} // namespace

NetworkProbe::~NetworkProbe() { stop(); }

void NetworkProbe::start() {
    std::lock_guard lock(configMutex_);
    if (started_) return;
    started_ = true;
    restartLocked();
}

void NetworkProbe::stop() {
    std::lock_guard lock(configMutex_);
    started_ = enabled_ = false;
    restartLocked();
}

void NetworkProbe::setEnabled(bool enabled) {
    std::lock_guard lock(configMutex_);
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    restartLocked();
}

bool NetworkProbe::isEnabled() const {
    std::lock_guard lock(configMutex_);
    return enabled_;
}

bool NetworkProbe::setTargetHost(const std::string& ip) {
    if (!validTarget(ip)) return false;
    std::lock_guard lock(configMutex_);
    if (targetIp_ != ip) {
        targetIp_ = ip;
        restartLocked();
    }
    return true;
}

void NetworkProbe::setGatewayIp(const std::string& gwIp) {
    std::lock_guard lock(configMutex_);
    const std::string gateway = validTarget(gwIp) ? gwIp : "";
    if (gatewayIp_ == gateway) return;
    gatewayIp_ = gateway;
    restartLocked();
}

void NetworkProbe::restartLocked() {
    // jthread assignment requests cancellation and joins. Never retain samples
    // from the previous network, target or consent session.
    worker_ = {};
    snap_ = {};
    snap_.session = ++session_;
    if (started_ && enabled_) {
        worker_ = std::jthread([this, target = targetIp_, gateway = gatewayIp_](std::stop_token stop) {
            probeLoop(stop, target, gateway);
        });
    }
}

NetworkQualitySnapshot NetworkProbe::snapshot() const {
    std::lock_guard config(configMutex_);
    std::lock_guard sample(sampleMutex_);
    auto result = snap_;
    result.enabled = enabled_ && started_;
    result.targetHost = targetIp_;
    return result;
}

void NetworkProbe::probeLoop(std::stop_token stop, const std::string& target, const std::string& gateway) {
#if RM_PLATFORM_WINDOWS
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
    struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
#endif
    std::deque<bool> results;
    float previous = -1;
    std::condition_variable_any wake;
    while (!stop.stop_requested()) {
        float rtt = measureTcp(stop, target, 443, 1500ms);
        if (rtt < 0) rtt = measureTcp(stop, target, 53, 1200ms);
        const float gatewayRtt = measureGateway(stop, gateway);
        if (stop.stop_requested()) break;

        std::unique_lock lock(sampleMutex_);
        const bool success = rtt >= 0;
        ++snap_.samplesSent;
        if (!success) ++snap_.samplesLost;
        results.push_back(success);
        if (results.size() > 30) results.pop_front();
        snap_.packetLossPct = 100.0f * std::count(results.begin(), results.end(), false) / results.size();
        snap_.reachable = success;
        snap_.rttMs = rtt;
        snap_.gatewayRttMs = gatewayRtt;
        if (success) {
            if (previous >= 0) snap_.jitterMs += (std::fabs(rtt - previous) - snap_.jitterMs) / 16;
            previous = rtt;
        }
        wake.wait_for(lock, stop, 3s, [] { return false; });
    }
}
