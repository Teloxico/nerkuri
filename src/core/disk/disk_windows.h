/**
 * @file disk_windows.h
 * @brief Windows disk monitoring with hotplug PDH I/O, latency/queue depth,
 *        and IOCTL_STORAGE_QUERY_PROPERTY hardware metadata (model, NVMe/SATA, SSD/HDD, temp).
 */

#pragma once

#ifdef _WIN32

#include "disk_common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace rm::storage {
NvmeHealth decodeNvmeResponse(std::span<const BYTE> bytes);
std::string healthSummary(const NvmeHealth& health);
DWORD singleDiskNumber(std::span<const BYTE> volumeExtents);
}

class WindowsDisk : public Disk {
public:
    WindowsDisk();
    ~WindowsDisk() override;

    void         update()         override;
    DiskSnapshot snapshot() const override;
    void requestHealthRefresh() override { refreshHealth_.store(true); }

private:
    struct DriveHwMeta {
        std::string volumePath;
        DWORD       serial = 0;
        std::string model;
        std::string interfaceType;
        int         isSSD       = -1;
        NvmeHealth  nvme;
        float       temperature = -1.0f;
        bool        queried     = false;
        bool        temperatureSupported = false;
        std::chrono::steady_clock::time_point temperatureRead{};
    };

    struct PdhDiskCounters {
        std::string  instanceName;
        PDH_HCOUNTER readBytes  = nullptr;
        PDH_HCOUNTER writeBytes = nullptr;
        PDH_HCOUNTER readOps    = nullptr;
        PDH_HCOUNTER writeOps   = nullptr;
        PDH_HCOUNTER diskTime   = nullptr;
        PDH_HCOUNTER queueLen   = nullptr;
        PDH_HCOUNTER avgSecXfer = nullptr;
    };

    void initPdh();
    void closePdh();
    void enumeratePdhInstances();
    void queryDriveSpace(DiskSnapshot& snap);
    void queryIOCounters(DiskSnapshot& snap);
    void queryDriveHardware(const DiskInfo& disk, DriveHwMeta& meta, bool request,
                            std::unordered_map<DWORD, NvmeHealth>& controllers) const;

    PDH_HQUERY   pdhQuery_          = nullptr;
    PDH_HCOUNTER readBytesCounter_  = nullptr;
    PDH_HCOUNTER writeBytesCounter_ = nullptr;
    PDH_HCOUNTER readOpsCounter_    = nullptr;
    PDH_HCOUNTER writeOpsCounter_   = nullptr;
    PDH_HCOUNTER diskTimeCounter_   = nullptr;
    bool         pdhReady_          = false;

    std::vector<PdhDiskCounters>                  perDiskCounters_;
    std::string                                   lastDriveSignature_;
    std::unordered_map<std::string, DriveHwMeta>  hwCache_;
    std::chrono::steady_clock::time_point         nextTemperature_{};
    std::atomic<bool>                             refreshHealth_{false};

    mutable std::mutex mutex_;
    DiskSnapshot       current_;
};

#endif // _WIN32
