/**
 * @file disk_linux.h
 * @brief Zero-overhead Linux disk monitor supporting LVM/dm/NVMe/MMC/SATA,
 *        sysfs SSD/model/hwmon temperatures, and PSI I/O stall metrics.
 */

#pragma once

#ifdef __linux__

#include "disk_common.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

class LinuxDisk : public Disk {
public:
    LinuxDisk();
    ~LinuxDisk() override;

    void         update()         override;
    DiskSnapshot snapshot() const override;

private:
    struct DiskStats {
        uint64_t readsCompleted  = 0;
        uint64_t sectorsRead     = 0;
        uint64_t readTimeMs      = 0;
        uint64_t writesCompleted = 0;
        uint64_t sectorsWritten  = 0;
        uint64_t writeTimeMs     = 0;
        uint64_t weightedIoMs   = 0;
        uint64_t ioTicks         = 0;
    };

    struct MountEntry {
        std::string device;
        std::string mountPoint;
        std::string fsType;
        bool        readOnly = false;
    };

    static std::string preadAll(int fd);
    std::vector<MountEntry> readMounts() const;
    std::unordered_map<std::string, DiskStats> readDiskStats() const;
    static std::string baseDeviceName(const std::string& device);
    static std::string parentBlockName(const std::string& shortName);
    static bool        isRealDevice(const std::string& devPath);
    static bool        isWholeDiskName(const std::string& name);
    static float       readBlockTemp(const std::string& wholeDisk);

    int fdDiskstats_ = -1;
    int fdPsiIo_     = -1;

    std::unordered_map<std::string, DiskStats> prevStats_;
    std::chrono::steady_clock::time_point      prevTime_;

    mutable std::mutex mutex_;
    DiskSnapshot       current_;
};

#endif // __linux__
