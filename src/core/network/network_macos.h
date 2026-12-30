/**
 * @file network_macos.h
 * @brief macOS network monitor via NET_RT_IFLIST2, getifaddrs and libproc sockets.
 */

#pragma once

#ifdef __APPLE__

#include "network_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

class MacOSNetwork : public Network {
public:
    MacOSNetwork();
    ~MacOSNetwork() override;

    void            update()         override;
    void            setTrafficEnabled(bool enabled) override;
    void            setTrafficInterval(unsigned milliseconds) override;
    NetworkSnapshot readTraffic() override;
    NetworkSnapshot snapshot() const override;

private:
    struct IfPrev {
        uint64_t rxBytes = 0;
        uint64_t txBytes = 0;
        unsigned index = 0;
    };

    void collectConnections(std::vector<TcpConnection>& out,
                            int& estabCount, int& listenCount,
                            std::string& topProc) const;
    static std::string tcpStateToString(int state);

    mutable std::mutex mtx_;
    struct TrafficSession;
    std::unique_ptr<TrafficSession> traffic_;
    std::chrono::steady_clock::time_point nextTrafficAttempt_{};
    std::chrono::milliseconds trafficInterval_{0};
    NetworkSnapshot    snap_;
    float              highestUpload_   = 0.0f;
    float              highestDownload_ = 0.0f;
    std::unordered_map<std::string, IfPrev> prevCounters_;
    std::chrono::steady_clock::time_point   prevTime_;
    bool                                    hasPrevSample_ = false;
};

#endif // __APPLE__
