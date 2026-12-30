/**
 * @file network_windows.h
 * @brief Accurate Windows network monitor with NDIS/WFP filter deduplication,
 *        IPv4/IPv6/Gateway/DNS/MTU metadata, and bounded PID name caching.
 */

#pragma once

#ifdef _WIN32

#include "network_common.h"

#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace rm::net {

// Windows identifies a TCP lookup by its endpoints, including IPv6 zones.
// Retain the bind timestamp and PID too, since that tuple can be reused.
struct WinTcpKey {
    uint64_t created = 0;
    int pid = 0;
    bool ipv6 = false;
    std::array<uint8_t, 16> local{}, remote{};
    uint32_t localScope = 0, remoteScope = 0;
    uint16_t localPort = 0, remotePort = 0; // Network byte order.
    auto operator<=>(const WinTcpKey&) const = default;
};

struct WinTcpSample {
    uint64_t startTime = 0, acked = 0, received = 0;
    std::chrono::steady_clock::time_point observed{};
};
using WinTcpHistory = std::map<WinTcpKey, WinTcpSample>;
bool applyTcpSample(TcpConnection& connection, const WinTcpKey& key,
                    const WinTcpSample& sample, const WinTcpHistory& previous);

} // namespace rm::net

class WindowsNetwork : public Network {
public:
    WindowsNetwork();
    ~WindowsNetwork() override = default;

    void            update()         override;
    NetworkSnapshot readTraffic() override;
    NetworkSnapshot snapshot() const override;
    void setAdapterDetailsEnabled(bool enabled) override { adapterDetails_ = enabled; }
    void setTrafficEnabled(bool enabled) override;
    void setEstatsOptIn(bool enabled) override;

protected:
    // Isolate permission checks and the only operation that changes OS state.
    virtual bool isAdministrator() const;
    virtual uint32_t readEstats(const rm::net::WinTcpKey&, bool& enabled,
                                rm::net::WinTcpSample&) const;
    virtual uint32_t enableEstats(const rm::net::WinTcpKey&) const;

private:
    struct IfPrev {
        uint64_t inOctets  = 0;
        uint64_t outOctets = 0;
    };

    mutable std::mutex mtx_;
    NetworkSnapshot    snap_;
    float              highestUpload_   = 0.0f;
    float              highestDownload_ = 0.0f;
    std::unordered_map<uint64_t, IfPrev>  prevCounters_;
    std::chrono::steady_clock::time_point prevTime_;
    bool               hasPrevSample_ = false;
    bool               adapterDetails_ = true;

    std::mutex trafficMutex_;
    bool trafficEnabled_ = false;
    bool estatsOptIn_ = false;
    std::optional<bool> canWriteEstats_;
    uint32_t readBlock_ = 0, writeBlock_ = 0;
    std::array<uint32_t, 4> tableBlock_{};
    size_t tableBytes_ = 16384;
    size_t expectedConnections_ = 0;
    size_t sampleOffset_ = 0;
    rm::net::WinTcpHistory previousTcp_;
    struct Owner {
        std::string name = "Unknown";
        uint64_t startTime = 0;
        uint64_t deniedBind = 0;
        int established = 0;
        bool denied = false;
        bool seen = false;
    };
    std::unordered_map<int, Owner> owners_;
    static Owner queryOwner(int pid, const Owner& previous);

    void collectConnections(NetworkSnapshot& local);
    static std::string tcpStateToString(int state);
};

#endif // _WIN32
