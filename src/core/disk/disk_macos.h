/**
 * @file disk_macos.h
 * @brief Rootless macOS disk monitor via getmntinfo(), statvfs(), and IOKit IOBlockStorageDriver.
 */

#pragma once

#ifdef __APPLE__

#include "disk_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>

class MacOSDisk : public Disk {
public:
    MacOSDisk();
    ~MacOSDisk() override = default;

    void         update()         override;
    DiskSnapshot snapshot() const override;

private:
    struct IoTotals {
        uint64_t bytesRead   = 0;
        uint64_t bytesWrite  = 0;
        uint64_t opsRead     = 0;
        uint64_t opsWrite    = 0;
        uint64_t timeReadNs  = 0;
        uint64_t timeWriteNs = 0;
    };

    IoTotals queryIOKitStorageStats() const;

    IoTotals prevIo_;
    bool     hasPrev_ = false;
    std::chrono::steady_clock::time_point prevTime_;

    mutable std::mutex mutex_;
    DiskSnapshot       current_;
};

#endif // __APPLE__
