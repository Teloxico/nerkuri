/**
 * @file disk_macos.cpp
 * @brief Rootless macOS disk monitoring via getmntinfo() + IOKit IOBlockStorageDriver.
 */

#ifdef __APPLE__

#include "disk_macos.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <sys/mount.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cstring>
#include <set>

MacOSDisk::MacOSDisk()
    : prevTime_(std::chrono::steady_clock::now())
{
    prevIo_  = queryIOKitStorageStats();
    hasPrev_ = true;
}

MacOSDisk::IoTotals MacOSDisk::queryIOKitStorageStats() const {
    IoTotals totals;
    io_iterator_t iter = 0;
    CFMutableDictionaryRef match = IOServiceMatching(kIOBlockStorageDriverClass);
    if (!match) return totals;

    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS)
        return totals;

    auto readNum = [](CFDictionaryRef dict, const char* key) -> uint64_t {
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        if (!k) return 0;
        CFNumberRef num = reinterpret_cast<CFNumberRef>(CFDictionaryGetValue(dict, k));
        CFRelease(k);
        int64_t val = 0;
        if (num && CFGetTypeID(num) == CFNumberGetTypeID() &&
            CFNumberGetValue(num, kCFNumberSInt64Type, &val) && val > 0) {
            return static_cast<uint64_t>(val);
        }
        return 0;
    };

    io_registry_entry_t drive = 0;
    while ((drive = IOIteratorNext(iter)) != 0) {
        CFMutableDictionaryRef props = nullptr;
        if (IORegistryEntryCreateCFProperties(drive, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
            CFDictionaryRef stats = reinterpret_cast<CFDictionaryRef>(
                CFDictionaryGetValue(props, CFSTR(kIOBlockStorageDriverStatisticsKey)));
            if (stats && CFGetTypeID(stats) == CFDictionaryGetTypeID()) {
                totals.bytesRead   += readNum(stats, kIOBlockStorageDriverStatisticsBytesReadKey);
                totals.bytesWrite  += readNum(stats, kIOBlockStorageDriverStatisticsBytesWrittenKey);
                totals.opsRead     += readNum(stats, kIOBlockStorageDriverStatisticsReadsKey);
                totals.opsWrite    += readNum(stats, kIOBlockStorageDriverStatisticsWritesKey);
                totals.timeReadNs  += readNum(stats, kIOBlockStorageDriverStatisticsTotalReadTimeKey);
                totals.timeWriteNs += readNum(stats, kIOBlockStorageDriverStatisticsTotalWriteTimeKey);
            }
            CFRelease(props);
        }
        IOObjectRelease(drive);
    }
    IOObjectRelease(iter);
    return totals;
}

void MacOSDisk::update() {
    DiskSnapshot snap;
    auto now = std::chrono::steady_clock::now();
    double dtSec = std::chrono::duration<double>(now - prevTime_).count();
    if (dtSec <= 0.001) dtSec = 1.0;

    // 1. Mounted local volumes via getmntinfo()
    struct statfs* mounts = nullptr;
    int count = getmntinfo(&mounts, MNT_NOWAIT);
    std::set<std::string> seenDevs;

    for (int i = 0; i < count; ++i) {
        const auto& m = mounts[i];
        std::string dev(m.f_mntfromname);
        std::string mnt(m.f_mntonname);
        std::string fstype(m.f_fstypename);

        if (dev.rfind("/dev/", 0) != 0) continue;
        if (fstype == "devfs" || fstype == "autofs" || fstype == "mtmfs") continue;
        if (mnt.rfind("/System/Volumes/", 0) == 0 && mnt != "/System/Volumes/Data") continue;
        if (!seenDevs.insert(dev).second) continue;

        struct statvfs vfs{};
        if (statvfs(mnt.c_str(), &vfs) != 0) continue;

        DiskInfo info;
        info.device        = dev;
        info.mountPoint    = mnt;
        info.fsType        = fstype;
        info.interfaceType = (fstype == "apfs") ? "NVMe / Apple" : "";
        info.isSSD         = (fstype == "apfs") ? 1 : -1;
        info.isReadOnly    = (m.f_flags & MNT_RDONLY) != 0;
        info.healthStatus  = "Unknown";

        uint64_t bsize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
        info.totalBytes = static_cast<uint64_t>(vfs.f_blocks) * bsize;
        info.freeBytes  = static_cast<uint64_t>(vfs.f_bavail) * bsize;
        info.usedBytes  = (info.totalBytes >= info.freeBytes) ? (info.totalBytes - info.freeBytes) : 0;
        if (info.totalBytes > 0) {
            info.usagePercent = std::clamp(
                static_cast<float>(info.usedBytes) * 100.0f / static_cast<float>(info.totalBytes),
                0.0f, 100.0f);
        }
        snap.disks.push_back(std::move(info));
    }

    // 2. IOKit aggregate I/O throughput, IOPS & latency
    IoTotals curIo = queryIOKitStorageStats();
    if (hasPrev_) {
        uint64_t dR  = (curIo.bytesRead   >= prevIo_.bytesRead)   ? (curIo.bytesRead   - prevIo_.bytesRead)   : 0;
        uint64_t dW  = (curIo.bytesWrite  >= prevIo_.bytesWrite)  ? (curIo.bytesWrite  - prevIo_.bytesWrite)  : 0;
        uint64_t dOR = (curIo.opsRead     >= prevIo_.opsRead)     ? (curIo.opsRead     - prevIo_.opsRead)     : 0;
        uint64_t dOW = (curIo.opsWrite    >= prevIo_.opsWrite)    ? (curIo.opsWrite    - prevIo_.opsWrite)    : 0;
        uint64_t dT  = ((curIo.timeReadNs  >= prevIo_.timeReadNs)  ? (curIo.timeReadNs  - prevIo_.timeReadNs)  : 0) +
                       ((curIo.timeWriteNs >= prevIo_.timeWriteNs) ? (curIo.timeWriteNs - prevIo_.timeWriteNs) : 0);

        snap.totalReadRate  = static_cast<float>(static_cast<double>(dR)  / dtSec);
        snap.totalWriteRate = static_cast<float>(static_cast<double>(dW)  / dtSec);
        snap.totalReadOps   = static_cast<float>(static_cast<double>(dOR) / dtSec);
        snap.totalWriteOps  = static_cast<float>(static_cast<double>(dOW) / dtSec);

        float avgLat = (dOR + dOW > 0)
            ? static_cast<float>(static_cast<double>(dT) / 1e6 / static_cast<double>(dOR + dOW))
            : -1.0f;
        float busyPct = std::clamp(static_cast<float>(static_cast<double>(dT) / (dtSec * 1e7)), 0.0f, 100.0f);

        if (!snap.disks.empty()) {
            snap.disks[0].readBytesPerSec  = snap.totalReadRate;
            snap.disks[0].writeBytesPerSec = snap.totalWriteRate;
            snap.disks[0].readOpsPerSec    = snap.totalReadOps;
            snap.disks[0].writeOpsPerSec   = snap.totalWriteOps;
            snap.disks[0].utilizationPct   = busyPct;
            snap.disks[0].avgLatencyMs     = avgLat;
        }
    }

    prevIo_   = curIo;
    prevTime_ = now;
    hasPrev_  = true;

    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(snap);
}

DiskSnapshot MacOSDisk::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __APPLE__
