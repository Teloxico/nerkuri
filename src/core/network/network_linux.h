/**
 * @file network_linux.h
 * @brief Linux network monitor using procfs, getifaddrs and NETLINK_SOCK_DIAG.
 */

#pragma once

#ifdef __linux__

#include "network_common.h"
#include "linux_tcp_info.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class LinuxNetwork : public Network {
public:
    LinuxNetwork();
    ~LinuxNetwork() override;

    void            update()         override;
    void setTrafficEnabled(bool enabled) override {
        if (trafficEnabled_==enabled) return;
        trafficEnabled_=enabled;
        tcpHistory_.clear();
        std::lock_guard lock(mtx_);
        snap_.tcpByProcess.clear();
        snap_.trafficStatus=enabled ? "warming" : "disabled";
        for (auto& c:snap_.connections) c.ackedBytesPerSec=c.receivedBytesPerSec=-1;
    }
    NetworkSnapshot readTraffic() override;
    NetworkSnapshot snapshot() const override;

private:
    struct IfPrev {
        uint64_t rxBytes = 0;
        uint64_t txBytes = 0;
    };

    static std::string preadAll(int fd);
    void parseNetDev(std::vector<NetworkInterfaceInfo>& ifaces, double dtSec);
    void fillAddressesAndMeta(std::vector<NetworkInterfaceInfo>& ifaces) const;
    static std::string readDefaultGateway(const std::string& iface);
    static std::string readDnsServers();
    static float       readLinkSpeed(const std::string& iface);
    static bool        readOperState(const std::string& iface);
    static uint32_t    readMtu(const std::string& iface);
    static bool        isPhysicalInterface(const std::string& iface);
    static std::string classifyInterface(const std::string& iface, bool isPhys);

    static bool queryNetlinkSockDiag(const rm::net::SocketTable& table, std::vector<rm::net::SocketRow>& out);
    static void parseProcNet(const rm::net::SocketTable& table, std::vector<rm::net::SocketRow>& out);
    void collectConnections(NetworkSnapshot& local);
    static std::string tcpStateToString(int state);

    int fdNetDev_ = -1;

    mutable std::mutex mtx_;
    NetworkSnapshot    snap_;
    float              highestUpload_   = 0.0f;
    float              highestDownload_ = 0.0f;
    std::unordered_map<std::string, IfPrev> prevCounters_;
    std::chrono::steady_clock::time_point   prevTime_;
    bool                                    hasPrevSample_ = false;

    bool trafficEnabled_=true;
    rm::net::TcpHistory                     tcpHistory_;
};

#endif // __linux__
