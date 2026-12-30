/**
 * @file network_common.h
 * @brief Abstract base class and factory for platform-specific network monitoring.
 */

#pragma once

#include "../metrics.h"
#include <memory>

/**
 * @brief Abstract interface for collecting network metrics.
 */
class Network {
public:
    virtual ~Network() = default;

    /**
     * @brief Collect fresh network metrics from the OS.
     */
    virtual void update() = 0;
    // Single sampler hint. Providers may omit display-only address settings
    // when neither a view nor an active network probe needs them.
    virtual void setAdapterDetailsEnabled(bool) {}
    // Standalone recorder path avoids adapter metadata, DNS settings and
    // a second full connection list copy. Call from the provider's one sampler.
    virtual NetworkSnapshot readTraffic() { update(); return snapshot(); }
    virtual void setTrafficEnabled(bool) {}
    virtual void setTrafficInterval(unsigned) {}
    virtual void setEstatsOptIn(bool) {}

    /**
     * @brief Return a thread-safe copy of the latest metrics.
     * @return NetworkSnapshot from the most recent update() call.
     */
    virtual NetworkSnapshot snapshot() const = 0;
};

/**
 * @brief Create a platform-specific Network instance.
 * @return Owning pointer to the concrete implementation.
 */
std::unique_ptr<Network> createNetwork();

// Owners of visible sockets are useful even where permission for byte counters
// is absent. Never imply an unmeasured rate is zero.
struct NetworkOwner {
    int pid{};
    uint64_t start{};
    std::string name;
    int tcp{}, udp{}, established{}, sampled{};
    double sent = -1, received = -1;
};
std::vector<NetworkOwner> networkOwners(const NetworkSnapshot& snapshot);
