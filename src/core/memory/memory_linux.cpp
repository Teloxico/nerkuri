/**
 * @file memory_linux.cpp
 * @brief Zero-overhead Linux memory monitor (persistent FDs + pread, PSI, vmstat).
 */

#ifdef __linux__

#include "memory_linux.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <sstream>

namespace fs = std::filesystem;

std::string LinuxMemory::preadAll(int fd) {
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

LinuxMemory::LinuxMemory()
    : lastProcessScan_(std::chrono::steady_clock::now() - std::chrono::seconds(kProcessScanIntervalSec + 1))
    , prevTime_(std::chrono::steady_clock::now())
{
    const auto page = ::sysconf(_SC_PAGESIZE);
    if (page > 0) pagesPerKiB_ = 1024.0 / page;
    fdMeminfo_ = ::open("/proc/meminfo",         O_RDONLY | O_CLOEXEC);
    fdVmstat_  = ::open("/proc/vmstat",          O_RDONLY | O_CLOEXEC);
    fdPsiMem_  = ::open("/proc/pressure/memory", O_RDONLY | O_CLOEXEC);

    std::istringstream vm(preadAll(fdVmstat_));
    std::string key;
    uint64_t val = 0;
    while (vm >> key >> val) {
        if      (key == "pgfault") prevPgFault_ = val;
        else if (key == "pgpgin")  prevPgpgin_  = val;
        else if (key == "pgpgout") prevPgpgout_ = val;
    }
    usageHistory_.reserve(kMaxHistory);
}

LinuxMemory::~LinuxMemory() {
    if (fdMeminfo_ >= 0) ::close(fdMeminfo_);
    if (fdVmstat_  >= 0) ::close(fdVmstat_);
    if (fdPsiMem_  >= 0) ::close(fdPsiMem_);
}

void LinuxMemory::scanTopProcess(std::string& outName, uint64_t& outMem,
                                 std::vector<MemorySnapshot::TopProcess>& topProcs) const
{
    std::vector<MemorySnapshot::TopProcess> entries;
    try {
        for (const auto& entry : fs::directory_iterator("/proc")) {
            if (!entry.is_directory()) continue;
            const std::string fname = entry.path().filename().string();
            if (fname.empty() || !std::isdigit(static_cast<unsigned char>(fname[0]))) continue;

            std::ifstream status(entry.path() / "status");
            if (!status.is_open()) continue;

            MemorySnapshot::TopProcess tp;
            tp.pid = std::atoi(fname.c_str());
            std::string line;
            while (std::getline(status, line)) {
                if (line.compare(0, 5, "Name:") == 0) {
                    tp.name = line.substr(5);
                    auto pos = tp.name.find_first_not_of(" \t");
                    if (pos != std::string::npos) tp.name = tp.name.substr(pos);
                } else if (line.compare(0, 6, "VmRSS:") == 0) {
                    std::istringstream ss(line.substr(6));
                    uint64_t rssKb = 0;
                    ss >> rssKb;
                    tp.memoryBytes = rssKb * 1024ULL;
                    break;
                }
            }
            if (tp.memoryBytes > 0) entries.push_back(std::move(tp));
        }
    } catch (...) {}

    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.memoryBytes > b.memoryBytes; });

    if (!entries.empty()) {
        outName = entries[0].name;
        outMem  = entries[0].memoryBytes;
    } else {
        outName = "Unknown";
        outMem  = 0;
    }

    topProcs.clear();
    size_t limit = std::min(entries.size(), static_cast<size_t>(5));
    topProcs.assign(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(limit));
}

void LinuxMemory::update() {
    MemorySnapshot snap;
    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - prevTime_).count();
    if (elapsed <= 0.001) elapsed = 1.0;

    // 1. /proc/meminfo via pread()
    {
        uint64_t memTotal = 0, memAvail = 0, memFree = 0, buffers = 0, cached = 0;
        uint64_t swapTotal = 0, swapFree = 0, commitAS = 0, commitLim = 0;
        uint64_t active = 0, inactive = 0, shmem = 0, slab = 0, sReclaim = 0;

        std::istringstream mi(preadAll(fdMeminfo_));
        std::string line;
        while (std::getline(mi, line)) {
            std::istringstream ss(line);
            std::string key;
            uint64_t val = 0;
            ss >> key >> val;
            if      (key == "MemTotal:")      memTotal  = val;
            else if (key == "MemAvailable:")  memAvail  = val;
            else if (key == "MemFree:")       memFree   = val;
            else if (key == "Buffers:")       buffers   = val;
            else if (key == "Cached:")        cached    = val;
            else if (key == "SwapTotal:")     swapTotal = val;
            else if (key == "SwapFree:")      swapFree  = val;
            else if (key == "Committed_AS:")  commitAS  = val;
            else if (key == "CommitLimit:")   commitLim = val;
            else if (key == "Active:")        active    = val;
            else if (key == "Inactive:")      inactive  = val;
            else if (key == "Shmem:")         shmem     = val;
            else if (key == "Slab:")          slab      = val;
            else if (key == "SReclaimable:")  sReclaim  = val;
        }

        constexpr uint64_t KB = 1024ULL;
        snap.totalBytes       = memTotal * KB;
        snap.availableBytes   = memAvail * KB;
        snap.freeBytes        = memFree  * KB;
        snap.usedBytes        = (memTotal >= memAvail) ? (memTotal - memAvail) * KB : 0;
        snap.cachedBytes      = (cached + sReclaim) * KB;
        snap.bufferedBytes    = buffers  * KB;
        snap.activeBytes      = active   * KB;
        snap.inactiveBytes    = inactive * KB;
        snap.sharedBytes      = shmem    * KB;
        snap.slabBytes        = slab     * KB;
        snap.swapTotal        = swapTotal * KB;
        snap.swapFree         = swapFree  * KB;
        snap.swapUsed         = (swapTotal >= swapFree) ? (swapTotal - swapFree) * KB : 0;
        snap.committedBytes   = commitAS  * KB;
        snap.commitLimitBytes = commitLim * KB;

        if (memTotal > 0) {
            snap.usagePercent = std::clamp(
                static_cast<float>(snap.usedBytes) * 100.0f / static_cast<float>(snap.totalBytes),
                0.0f, 100.0f);
        }
        if (swapTotal > 0) {
            snap.swapPercent = std::clamp(
                static_cast<float>(snap.swapUsed) * 100.0f / static_cast<float>(snap.swapTotal),
                0.0f, 100.0f);
        }
    }

    // 2. /proc/vmstat paging deltas via pread()
    {
        std::istringstream vm(preadAll(fdVmstat_));
        std::string key;
        uint64_t val = 0;
        while (vm >> key >> val) {
            if (key == "pgfault") {
                if (val >= prevPgFault_)
                    snap.pageFaultsPerSec = static_cast<float>(static_cast<double>(val - prevPgFault_) / elapsed);
                prevPgFault_ = val;
            } else if (key == "pgpgin") {
                if (val >= prevPgpgin_)
                    snap.pageInsPerSec = static_cast<float>(static_cast<double>(val - prevPgpgin_) * pagesPerKiB_ / elapsed);
                prevPgpgin_ = val;
            } else if (key == "pgpgout") {
                if (val >= prevPgpgout_)
                    snap.pageOutsPerSec = static_cast<float>(static_cast<double>(val - prevPgpgout_) * pagesPerKiB_ / elapsed);
                prevPgpgout_ = val;
            }
        }
    }

    // 3. PSI memory pressure (/proc/pressure/memory)
    if (fdPsiMem_ >= 0) {
        std::string psi = preadAll(fdPsiMem_);
        auto pos = psi.find("avg10=");
        if (pos != std::string::npos) {
            try { snap.psiSomeAvg10 = std::stof(psi.substr(pos + 6)); } catch (...) {}
        }
    }

    if (snap.usagePercent >= 90.0f || snap.psiSomeAvg10 >= 20.0f)
        snap.pressure = "Critical";
    else if (snap.usagePercent >= 75.0f || snap.psiSomeAvg10 >= 5.0f)
        snap.pressure = "Warning";
    else
        snap.pressure = "Normal";

    prevTime_ = now;

    if (scanProcesses_ && std::chrono::duration_cast<std::chrono::seconds>(now - lastProcessScan_).count()
        >= kProcessScanIntervalSec) {
        scanTopProcess(cachedTopName_, cachedTopMem_, cachedTopProcs_);
        lastProcessScan_ = now;
    }
    snap.topProcessName   = cachedTopName_;
    snap.topProcessMemory = cachedTopMem_;
    snap.topProcesses     = cachedTopProcs_;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.usagePercent);
        if (usageHistory_.size() > kMaxHistory)
            usageHistory_.erase(usageHistory_.begin());
        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
        }
        current_ = std::move(snap);
    }
}

MemorySnapshot LinuxMemory::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __linux__
