/**
 * @file disk_linux.cpp
 * @brief Zero-overhead Linux disk monitoring (LVM/dm/NVMe/MMC/SATA, sysfs model/SSD/temp, PSI).
 */

#ifdef __linux__

#include "disk_linux.h"

#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

static constexpr uint64_t kSectorSize = 512;

std::string LinuxDisk::preadAll(int fd) {
    if (fd < 0) return {};
    std::string out;
    char buf[8192];
    off_t offset = 0;
    for (;;) {
        ssize_t n = ::pread(fd, buf, sizeof(buf), offset);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        offset += n;
        if (static_cast<size_t>(n) < sizeof(buf)) break;
    }
    return out;
}

LinuxDisk::LinuxDisk()
    : prevTime_(std::chrono::steady_clock::now())
{
    fdDiskstats_ = ::open("/proc/diskstats",   O_RDONLY | O_CLOEXEC);
    fdPsiIo_     = ::open("/proc/pressure/io", O_RDONLY | O_CLOEXEC);
    prevStats_   = readDiskStats();
}

LinuxDisk::~LinuxDisk() {
    if (fdDiskstats_ >= 0) ::close(fdDiskstats_);
    if (fdPsiIo_     >= 0) ::close(fdPsiIo_);
}

std::string LinuxDisk::baseDeviceName(const std::string& device) {
    // Resolve /dev/mapper/* symlinks to dm-N so diskstats match!
    std::error_code ec;
    fs::path resolved = fs::canonical(device, ec);
    std::string path = ec ? device : resolved.string();
    auto pos = path.rfind('/');
    return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

std::string LinuxDisk::parentBlockName(const std::string& shortName) {
    if (shortName.rfind("nvme", 0) == 0 || shortName.rfind("mmcblk", 0) == 0) {
        auto p = shortName.rfind('p');
        if (p != std::string::npos && p + 1 < shortName.size() &&
            std::isdigit(static_cast<unsigned char>(shortName[p + 1]))) {
            return shortName.substr(0, p);
        }
        return shortName;
    }
    if (shortName.rfind("sd", 0) == 0 || shortName.rfind("vd", 0) == 0 ||
        shortName.rfind("xvd", 0) == 0 || shortName.rfind("hd", 0) == 0) {
        std::string s = shortName;
        while (!s.empty() && std::isdigit(static_cast<unsigned char>(s.back()))) s.pop_back();
        return s;
    }
    return shortName;
}

bool LinuxDisk::isRealDevice(const std::string& devPath) {
    static const char* prefixes[] = {
        "/dev/sd", "/dev/nvme", "/dev/vd", "/dev/xvd", "/dev/hd",
        "/dev/mmcblk", "/dev/md", "/dev/mapper/", "/dev/dm-"
    };
    for (const char* p : prefixes) {
        if (devPath.rfind(p, 0) == 0) return true;
    }
    return false;
}

bool LinuxDisk::isWholeDiskName(const std::string& name) {
    if (name.rfind("nvme", 0) == 0)   return name.find('p') == std::string::npos;
    if (name.rfind("mmcblk", 0) == 0) return name.find('p') == std::string::npos;
    if (name.rfind("sd", 0) == 0 || name.rfind("vd", 0) == 0 || name.rfind("hd", 0) == 0) {
        return !name.empty() && !std::isdigit(static_cast<unsigned char>(name.back()));
    }
    if (name.rfind("xvd", 0) == 0) {
        return !name.empty() && !std::isdigit(static_cast<unsigned char>(name.back()));
    }
    return false;
}

float LinuxDisk::readBlockTemp(const std::string& wholeDisk) {
    // Modern Linux kernels (5.5+) expose NVMe & SATA (drivetemp) temps under /sys/block/<dev>/device/hwmon*
    std::string hwBase = "/sys/block/" + wholeDisk + "/device/hwmon";
    try {
        if (fs::exists(hwBase)) {
            for (const auto& entry : fs::directory_iterator(hwBase)) {
                std::ifstream tf(entry.path() / "temp1_input");
                int mC = 0;
                if (tf >> mC && mC > 0 && mC < 130000) {
                    return static_cast<float>(mC) / 1000.0f;
                }
            }
        }
    } catch (...) {}
    return -1.0f;
}

std::vector<LinuxDisk::MountEntry> LinuxDisk::readMounts() const {
    std::vector<MountEntry> results;
    std::set<std::string> seenDevices;
    std::ifstream fin("/proc/mounts");
    if (!fin.is_open()) return results;

    std::string line;
    while (std::getline(fin, line)) {
        std::istringstream ss(line);
        MountEntry e;
        std::string opts;
        if (!(ss >> e.device >> e.mountPoint >> e.fsType >> opts)) continue;
        if (!isRealDevice(e.device)) continue;

        // Deduplicate bind mounts of the exact same block device
        if (!seenDevices.insert(e.device).second) continue;

        e.readOnly = (opts.rfind("ro,", 0) == 0 || opts == "ro" || opts.find(",ro,") != std::string::npos);
        results.push_back(std::move(e));
    }
    return results;
}

std::unordered_map<std::string, LinuxDisk::DiskStats> LinuxDisk::readDiskStats() const {
    std::unordered_map<std::string, DiskStats> result;
    std::istringstream fin(preadAll(fdDiskstats_));
    std::string line;
    while (std::getline(fin, line)) {
        std::istringstream ss(line);
        int major = 0, minor = 0;
        std::string name;
        if (!(ss >> major >> minor >> name)) continue;
        if (name.rfind("loop", 0) == 0 || name.rfind("ram", 0) == 0) continue;

        DiskStats ds;
        uint64_t ignore = 0;
        if (!(ss >> ds.readsCompleted >> ignore >> ds.sectorsRead >> ds.readTimeMs
                 >> ds.writesCompleted >> ignore >> ds.sectorsWritten >> ds.writeTimeMs
                 >> ignore >> ds.ioTicks >> ds.weightedIoMs)) {
            continue;
        }
        result[name] = ds;
    }
    return result;
}

void LinuxDisk::update() {
    DiskSnapshot snap;

    auto readSysLine = [](const std::string& p) -> std::string {
        std::ifstream f(p);
        std::string s;
        std::getline(f, s);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
        return s;
    };

    auto mounts = readMounts();
    for (const auto& m : mounts) {
        struct statvfs vfs{};
        if (statvfs(m.mountPoint.c_str(), &vfs) != 0) continue;

        DiskInfo info;
        info.device     = m.device;
        info.mountPoint = m.mountPoint;
        info.fsType     = m.fsType;
        info.isReadOnly = m.readOnly;

        uint64_t blockSize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
        info.totalBytes = static_cast<uint64_t>(vfs.f_blocks) * blockSize;
        info.freeBytes  = static_cast<uint64_t>(vfs.f_bfree)  * blockSize;
        info.usedBytes  = (info.totalBytes >= info.freeBytes) ? (info.totalBytes - info.freeBytes) : 0;
        if (info.totalBytes > 0) {
            info.usagePercent = std::clamp(
                static_cast<float>(info.usedBytes) * 100.0f / static_cast<float>(info.totalBytes),
                0.0f, 100.0f);
        }

        std::string shortName = baseDeviceName(m.device);
        std::string wholeDisk = parentBlockName(shortName);

        // Only inherit hardware metadata from an unambiguous backing device.
        // Keep operation accounting on the mounted device-mapper layer.
        for (unsigned level=0;level<8 && wholeDisk.starts_with("dm-");++level) {
            std::error_code ec;
            fs::directory_iterator it("/sys/block/"+wholeDisk+"/slaves",ec);
            if (ec || it==fs::directory_iterator{}) break;
            auto backing=it->path().filename().string();
            it.increment(ec);
            if (ec || it!=fs::directory_iterator{}) break;
            wholeDisk=parentBlockName(backing);
        }
        std::string rot = readSysLine("/sys/block/" + wholeDisk + "/queue/rotational");
        if (rot == "0")      info.isSSD = 1;
        else if (rot == "1") info.isSSD = 0;

        info.isRemovable = (readSysLine("/sys/block/" + wholeDisk + "/removable") == "1");
        info.model       = readSysLine("/sys/block/" + wholeDisk + "/device/model");
        if (wholeDisk.rfind("nvme", 0) == 0)        info.interfaceType = "NVMe";
        else if (wholeDisk.rfind("mmcblk", 0) == 0) info.interfaceType = "Flash";
        else if (wholeDisk.rfind("vd", 0) == 0)     info.interfaceType = "Virtual";
        else if (wholeDisk.rfind("sd", 0) == 0)     info.interfaceType = info.isRemovable ? "USB" : "SATA";

        info.temperature  = readBlockTemp(wholeDisk);
        info.healthStatus = (info.temperature > 70.0f) ? "Warning" : "Unknown";

        snap.disks.push_back(std::move(info));
    }

    auto now = std::chrono::steady_clock::now();
    double dtMs = std::chrono::duration<double, std::milli>(now - prevTime_).count();
    if (dtMs <= 1.0) dtMs = 1000.0;

    auto curStats = readDiskStats();

    std::unordered_map<std::string, DiskInfo*> byName;
    for (auto& d : snap.disks) {
        byName[baseDeviceName(d.device)] = &d;
    }

    float totalRead = 0.0f, totalWrite = 0.0f;
    float totalReadOps = 0.0f, totalWriteOps = 0.0f;

    for (const auto& [name, cur] : curStats) {
        auto pit = prevStats_.find(name);
        if (pit == prevStats_.end()) continue;
        const DiskStats& prev = pit->second;

        uint64_t dReads   = (cur.readsCompleted  >= prev.readsCompleted)  ? (cur.readsCompleted  - prev.readsCompleted)  : 0;
        uint64_t dWrites  = (cur.writesCompleted >= prev.writesCompleted) ? (cur.writesCompleted - prev.writesCompleted) : 0;
        uint64_t dSecRead = (cur.sectorsRead     >= prev.sectorsRead)     ? (cur.sectorsRead     - prev.sectorsRead)     : 0;
        uint64_t dSecWrt  = (cur.sectorsWritten  >= prev.sectorsWritten)  ? (cur.sectorsWritten  - prev.sectorsWritten)  : 0;
        uint64_t dIo      = (cur.ioTicks         >= prev.ioTicks)         ? (cur.ioTicks         - prev.ioTicks)         : 0;
        uint64_t dTime    = ((cur.readTimeMs >= prev.readTimeMs) ? (cur.readTimeMs - prev.readTimeMs) : 0) +
                            ((cur.writeTimeMs >= prev.writeTimeMs) ? (cur.writeTimeMs - prev.writeTimeMs) : 0);

        float readBps  = static_cast<float>(dSecRead * kSectorSize) * 1000.0f / static_cast<float>(dtMs);
        float writeBps = static_cast<float>(dSecWrt  * kSectorSize) * 1000.0f / static_cast<float>(dtMs);
        float readOps  = static_cast<float>(dReads)  * 1000.0f / static_cast<float>(dtMs);
        float writeOps = static_cast<float>(dWrites) * 1000.0f / static_cast<float>(dtMs);
        float util     = std::clamp(static_cast<float>(dIo) * 100.0f / static_cast<float>(dtMs), 0.0f, 100.0f);
        float avgLat   = (dReads + dWrites > 0) ? (static_cast<float>(dTime) / static_cast<float>(dReads + dWrites)) : -1.0f;

        auto it = byName.find(name);
        if (it != byName.end()) {
            DiskInfo* d = it->second;
            d->readBytesPerSec  = readBps;
            d->writeBytesPerSec = writeBps;
            d->readOpsPerSec    = readOps;
            d->writeOpsPerSec   = writeOps;
            d->utilizationPct   = util;
            d->avgLatencyMs     = avgLat;
            if (cur.weightedIoMs >= prev.weightedIoMs)
                d->avgQueueLength = static_cast<float>((cur.weightedIoMs-prev.weightedIoMs)/dtMs);
        }

        if (isWholeDiskName(name)) {
            totalRead     += readBps;
            totalWrite    += writeBps;
            totalReadOps  += readOps;
            totalWriteOps += writeOps;
        }
    }

    snap.totalReadRate  = totalRead;
    snap.totalWriteRate = totalWrite;
    snap.totalReadOps   = totalReadOps;
    snap.totalWriteOps  = totalWriteOps;

    if (fdPsiIo_ >= 0) {
        std::string psi = preadAll(fdPsiIo_);
        auto pos = psi.find("avg10=");
        if (pos != std::string::npos) {
            try { snap.psiSomeAvg10 = std::stof(psi.substr(pos + 6)); } catch (...) {}
        }
    }

    prevStats_ = std::move(curStats);
    prevTime_  = now;

    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(snap);
}

DiskSnapshot LinuxDisk::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __linux__
