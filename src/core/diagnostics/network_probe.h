/**
 * @file network_probe.h
 * @brief Opt-in, numeric IPv4 network quality probe.
 */
#pragma once

#include "../metrics.h"
#include <mutex>
#include <string>
#include <thread>

class NetworkProbe {
public:
    ~NetworkProbe();

    // Starting the monitor alone never authorizes network activity.
    void start();
    void stop();
    void setEnabled(bool enabled);
    bool isEnabled() const;

    bool setTargetHost(const std::string& ip);
    void setGatewayIp(const std::string& gwIp);
    NetworkQualitySnapshot snapshot() const;

private:
    void restartLocked();
    void probeLoop(std::stop_token stop, const std::string& target, const std::string& gateway);

    mutable std::mutex configMutex_;
    uint64_t session_ = 0;
    bool started_ = false;
    bool enabled_ = false;
    std::string targetIp_ = "1.1.1.1";
    std::string gatewayIp_;

    // The worker never takes configMutex_ so it can be joined under that lock.
    mutable std::mutex sampleMutex_;
    NetworkQualitySnapshot snap_;
    std::jthread worker_;
};
