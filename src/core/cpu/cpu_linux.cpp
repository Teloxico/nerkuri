/**
 * @file cpu_linux.cpp
 * @brief Zero-overhead Linux CPU monitor (persistent FDs + pread, PSI, hwmon, RAPL).
 */

#ifdef __linux__

#include "cpu_linux.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

std::string LinuxCPU::preadAll(int fd) {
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

LinuxCPU::LinuxCPU()
    : prevTime_(std::chrono::steady_clock::now())
{
    logicalCores_ = std::max(1, static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)));
    detectPhysicalCores();

    fdStat_    = ::open("/proc/stat",         O_RDONLY | O_CLOEXEC);
    fdLoadavg_ = ::open("/proc/loadavg",      O_RDONLY | O_CLOEXEC);
    fdPsiCpu_  = ::open("/proc/pressure/cpu", O_RDONLY | O_CLOEXEC);

    prevCores_.resize(static_cast<size_t>(logicalCores_));
    maxCoreFreqMhz_.assign(static_cast<size_t>(logicalCores_), 0.0f);
    usageHistory_.reserve(kMaxHistory);

    // Cache per-core max boost frequency once
    for (int i = 0; i < logicalCores_; ++i) {
        std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) +
                        "/cpufreq/cpuinfo_max_freq");
        int khz = 0;
        if (f >> khz && khz > 0) {
            maxCoreFreqMhz_[static_cast<size_t>(i)] = static_cast<float>(khz) / 1000.0f;
        }
    }

    // Prime /proc/stat baseline
    std::istringstream st(preadAll(fdStat_));
    std::string line;
    while (std::getline(st, line)) {
        if (line.compare(0, 4, "cpu ") == 0) {
            std::istringstream ss(line.substr(4));
            ss >> prevAgg_.user >> prevAgg_.nice >> prevAgg_.system
               >> prevAgg_.idle >> prevAgg_.iowait >> prevAgg_.irq
               >> prevAgg_.softirq >> prevAgg_.steal;
        } else if (line.compare(0, 3, "cpu") == 0 && line.size() > 3 &&
                   std::isdigit(static_cast<unsigned char>(line[3]))) {
            int idx = 0;
            std::istringstream ss(line.substr(3));
            ss >> idx;
            if (idx >= 0 && idx < logicalCores_) {
                auto& c = prevCores_[static_cast<size_t>(idx)];
                ss >> c.user >> c.nice >> c.system >> c.idle
                   >> c.iowait >> c.irq >> c.softirq >> c.steal;
            }
        } else if (line.compare(0, 4, "ctxt") == 0) {
            std::istringstream ss(line.substr(4));
            ss >> prevCtx_;
        } else if (line.compare(0, 4, "intr") == 0) {
            std::istringstream ss(line.substr(4));
            ss >> prevIntr_;
        }
    }

    // Prime optional RAPL energy counter (handles PLATYPUS EACCES gracefully)
    std::ifstream rapl("/sys/class/powercap/intel-rapl:0/energy_uj");
    if (rapl.is_open() && (rapl >> prevRaplEnergy_)) {
        hasRapl_ = true;
    }
}

LinuxCPU::~LinuxCPU() {
    if (fdStat_    >= 0) ::close(fdStat_);
    if (fdLoadavg_ >= 0) ::close(fdLoadavg_);
    if (fdPsiCpu_  >= 0) ::close(fdPsiCpu_);
}

void LinuxCPU::detectPhysicalCores() {
    // Count unique (physical id, core id) pairs — accurate across multi-socket systems!
    std::set<std::string> uniqueCores;
    std::ifstream f("/proc/cpuinfo");
    std::string line, physId, coreId;
    while (std::getline(f, line)) {
        if (line.compare(0, 11, "physical id") == 0) {
            auto p = line.find(':');
            if (p != std::string::npos) physId = line.substr(p + 1);
        } else if (line.compare(0, 7, "core id") == 0) {
            auto p = line.find(':');
            if (p != std::string::npos) {
                coreId = line.substr(p + 1);
                uniqueCores.insert(physId + ":" + coreId);
            }
        }
    }
    physicalCores_ = uniqueCores.empty()
                   ? logicalCores_
                   : static_cast<int>(uniqueCores.size());
}

float LinuxCPU::computeUsage(const CoreTick& prev, const CoreTick& cur) {
    uint64_t dTotal  = (cur.total() >= prev.total()) ? (cur.total() - prev.total()) : 0;
    uint64_t dActive = (cur.activeTime() >= prev.activeTime()) ? (cur.activeTime() - prev.activeTime()) : 0;
    if (dTotal == 0) return 0.0f;
    return std::clamp(static_cast<float>(dActive) * 100.0f / static_cast<float>(dTotal), 0.0f, 100.0f);
}

float LinuxCPU::readTemperature() const {
    static const char* preferredDrivers[] = {
        "coretemp", "k10temp", "zenpower", "cpu_thermal",
        "it87", "nct6775", "nct6776", "nct6779", "thinkpad", "acpitz"
    };

    try {
        for (const char* wanted : preferredDrivers) {
            for (const auto& hwmon : fs::directory_iterator("/sys/class/hwmon")) {
                std::ifstream nameFile(hwmon.path() / "name");
                if (!nameFile.is_open()) continue;
                std::string name;
                std::getline(nameFile, name);
                while (!name.empty() && (name.back() == '\n' || name.back() == ' '))
                    name.pop_back();
                if (name != wanted) continue;

                for (int idx = 1; idx <= 4; ++idx) {
                    std::ifstream tempFile(hwmon.path() / ("temp" + std::to_string(idx) + "_input"));
                    int millideg = 0;
                    if (tempFile.is_open() && (tempFile >> millideg) && millideg > 0)
                        return static_cast<float>(millideg) / 1000.0f;
                }
            }
        }
    } catch (...) {}
    return -1.0f;
}

float LinuxCPU::readRaplPowerWatts(double dtSec) {
    if (!hasRapl_ || dtSec <= 0.001) return -1.0f;
    std::ifstream rapl("/sys/class/powercap/intel-rapl:0/energy_uj");
    uint64_t curUj = 0;
    if (!rapl.is_open() || !(rapl >> curUj)) return -1.0f;

    float watts = -1.0f;
    if (curUj >= prevRaplEnergy_) {
        watts = static_cast<float>(static_cast<double>(curUj - prevRaplEnergy_) / (1e6 * dtSec));
    }
    prevRaplEnergy_ = curUj;
    return watts;
}

float LinuxCPU::readPsiCpuSome10() const {
    if (fdPsiCpu_ < 0) return -1.0f;
    std::string content = preadAll(fdPsiCpu_);
    auto pos = content.find("avg10=");
    if (pos == std::string::npos) return -1.0f;
    try {
        return std::stof(content.substr(pos + 6));
    } catch (...) {
        return -1.0f;
    }
}

void LinuxCPU::update() {
    CpuSnapshot snap;
    snap.logicalCores  = logicalCores_;
    snap.physicalCores = physicalCores_;

    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - prevTime_).count();
    if (elapsed <= 0.001) elapsed = 1.0;

    // 1. Parse /proc/stat via pread()
    CoreTick aggNow{};
    std::vector<CoreTick> coresNow(static_cast<size_t>(logicalCores_));
    uint64_t ctxNow = 0, intrNow = 0;

    {
        std::istringstream stat(preadAll(fdStat_));
        std::string line;
        while (std::getline(stat, line)) {
            if (line.compare(0, 4, "cpu ") == 0) {
                std::istringstream ss(line.substr(4));
                ss >> aggNow.user >> aggNow.nice >> aggNow.system
                   >> aggNow.idle >> aggNow.iowait >> aggNow.irq
                   >> aggNow.softirq >> aggNow.steal;
            } else if (line.compare(0, 3, "cpu") == 0 && line.size() > 3 &&
                       std::isdigit(static_cast<unsigned char>(line[3]))) {
                int idx = 0;
                std::istringstream ss(line.substr(3));
                ss >> idx;
                if (idx >= 0 && idx < logicalCores_) {
                    auto& c = coresNow[static_cast<size_t>(idx)];
                    ss >> c.user >> c.nice >> c.system >> c.idle
                       >> c.iowait >> c.irq >> c.softirq >> c.steal;
                }
            } else if (line.compare(0, 4, "ctxt") == 0) {
                std::istringstream ss(line.substr(4));
                ss >> ctxNow;
            } else if (line.compare(0, 4, "intr") == 0) {
                std::istringstream ss(line.substr(4));
                ss >> intrNow;
            }
        }
    }

    uint64_t dTotal = (aggNow.total() >= prevAgg_.total()) ? (aggNow.total() - prevAgg_.total()) : 0;
    if (dTotal > 0) {
        auto pct = [&](uint64_t cur, uint64_t prev) {
            uint64_t diff = (cur >= prev) ? (cur - prev) : 0;
            return std::clamp(static_cast<float>(diff) * 100.0f / static_cast<float>(dTotal), 0.0f, 100.0f);
        };
        snap.userPercent   = pct(aggNow.user + aggNow.nice, prevAgg_.user + prevAgg_.nice);
        snap.systemPercent = pct(aggNow.system,             prevAgg_.system);
        snap.idlePercent   = pct(aggNow.idle,               prevAgg_.idle);
        snap.iowaitPercent = pct(aggNow.iowait,             prevAgg_.iowait);
        snap.irqPercent    = pct(aggNow.irq,                prevAgg_.irq);
        snap.dpcPercent    = pct(aggNow.softirq,            prevAgg_.softirq);
        snap.stealPercent  = pct(aggNow.steal,              prevAgg_.steal);
        snap.totalUsage    = std::clamp(100.0f - snap.idlePercent - snap.iowaitPercent, 0.0f, 100.0f);
    }

    snap.cores.resize(static_cast<size_t>(logicalCores_));
    for (int i = 0; i < logicalCores_; ++i) {
        size_t idx = static_cast<size_t>(i);
        snap.cores[idx].id           = i;
        snap.cores[idx].usage        = computeUsage(prevCores_[idx], coresNow[idx]);
        snap.cores[idx].maxFrequency = maxCoreFreqMhz_[idx];
        snap.cores[idx].temperature  = -1.0f;
        if (maxCoreFreqMhz_[idx] > snap.maxFrequency) snap.maxFrequency = maxCoreFreqMhz_[idx];
    }

    uint64_t dCtx  = (ctxNow  >= prevCtx_)  ? (ctxNow  - prevCtx_)  : 0;
    uint64_t dIntr = (intrNow >= prevIntr_) ? (intrNow - prevIntr_) : 0;
    snap.contextSwitchesPerSec = static_cast<float>(static_cast<double>(dCtx)  / elapsed);
    snap.interruptsPerSec      = static_cast<float>(static_cast<double>(dIntr) / elapsed);

    prevAgg_   = aggNow;
    prevCores_ = std::move(coresNow);
    prevCtx_   = ctxNow;
    prevIntr_  = intrNow;
    prevTime_  = now;

    // 2. Per-core frequency from sysfs (fallback /proc/cpuinfo)
    {
        float freqSum = 0.0f;
        int freqCount = 0;
        for (int i = 0; i < logicalCores_; ++i) {
            std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) +
                            "/cpufreq/scaling_cur_freq");
            int khz = 0;
            if (f >> khz && khz > 0) {
                float mhz = static_cast<float>(khz) / 1000.0f;
                snap.cores[static_cast<size_t>(i)].frequency = mhz;
                freqSum += mhz;
                ++freqCount;
            }
        }
        if (freqCount > 0) {
            snap.frequency = freqSum / static_cast<float>(freqCount);
        } else {
            std::ifstream cpuinfo("/proc/cpuinfo");
            std::string line;
            int coreIdx = 0;
            while (std::getline(cpuinfo, line)) {
                if (line.compare(0, 7, "cpu MHz") == 0) {
                    auto pos = line.find(':');
                    if (pos != std::string::npos) {
                        try {
                            float mhz = std::stof(line.substr(pos + 1));
                            freqSum += mhz;
                            ++freqCount;
                            if (coreIdx < logicalCores_)
                                snap.cores[static_cast<size_t>(coreIdx)].frequency = mhz;
                            ++coreIdx;
                        } catch (...) {}
                    }
                }
            }
            if (freqCount > 0) snap.frequency = freqSum / static_cast<float>(freqCount);
        }
        snap.baseFrequency = snap.frequency;
    }

    // 3. Load averages & total threads in ONE single pread() of /proc/loadavg!
    {
        std::istringstream la(preadAll(fdLoadavg_));
        std::string runTotal;
        if (la >> snap.loadAvg1 >> snap.loadAvg5 >> snap.loadAvg15 >> runTotal) {
            auto slash = runTotal.find('/');
            if (slash != std::string::npos) {
                try { snap.totalThreads = std::stoi(runTotal.substr(slash + 1)); } catch (...) {}
            }
        }
    }

    // 4. Current process thread count
    {
        int count = 0;
        try {
            for (const auto& entry : fs::directory_iterator("/proc/self/task")) {
                (void)entry;
                ++count;
            }
        } catch (...) {}
        snap.processThreads = count;
    }

    // 5. PSI, Temperature, and optional RAPL Package Power
    snap.psiSomeAvg10 = readPsiCpuSome10();
    snap.temperature  = readTemperature();
    snap.powerWatts   = readRaplPowerWatts(elapsed);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        usageHistory_.push_back(snap.totalUsage);
        if (usageHistory_.size() > kMaxHistory)
            usageHistory_.erase(usageHistory_.begin());
        if (!usageHistory_.empty()) {
            float sum = std::accumulate(usageHistory_.begin(), usageHistory_.end(), 0.0f);
            snap.averageUsage = sum / static_cast<float>(usageHistory_.size());
            snap.highestUsage = *std::max_element(usageHistory_.begin(), usageHistory_.end());
        }
        current_ = std::move(snap);
    }
}

CpuSnapshot LinuxCPU::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // __linux__
