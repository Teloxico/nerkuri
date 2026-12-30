/**
 * @file report_exporter.cpp
 * @brief Generates privacy-safe Markdown diagnostic bundles for support & bug reports.
 */

#include "report_exporter.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <set>
#include <sstream>
#include <string_view>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

std::string fmtBytes(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, u[i]);
    return buf;
}

// Shared reports are constructed exclusively from literals. Even category, title,
// rule name and trigger fields can contain arbitrary text from a stored incident.
struct Code {
    std::string_view category;
    std::string_view value;
};

constexpr Code resources[] = {
    {"CPU", "CPU"}, {"Single-Core", "SINGLE_CORE"}, {"DPC/Kernel", "KERNEL"},
    {"Memory", "MEMORY"}, {"Storage", "STORAGE"}, {"Thermal", "THERMAL"},
    {"GPU", "GPU"}, {"Network", "NETWORK"}, {"Anomaly", "ANOMALY"}
};

// Titles are optional refinements. Only an exact built-in match may select a
// code. Changing a title still leaves the generic resource category available.
constexpr Code diagnoses[] = {
    {"CPU Saturation", "CPU_SATURATION"},
    {"Single-Thread CPU Bottleneck", "SINGLE_CORE_SATURATION"},
    {"High Kernel DPC / Interrupt Latency", "INTERRUPT_LATENCY"},
    {"Linux PSI CPU Contention", "CPU_CONTENTION"},
    {"Memory Pressure & Swap Thrashing", "SWAP_THRASHING"},
    {"High Memory Pressure", "MEMORY_PRESSURE"},
    {"Disk I/O Bottleneck", "STORAGE_IO"},
    {"Thermal Headroom Critical", "HIGH_TEMPERATURE"},
    {"CPU Power / Clock Throttling", "CPU_THROTTLING"},
    {"GPU VRAM Nearly Exhausted", "GPU_MEMORY_PRESSURE"},
    {"GPU Compute Saturation", "GPU_SATURATION"},
    {"Probe Target Unavailable", "PROBE_UNREACHABLE"},
    {"Slow or Failing TCP Probes", "PROBE_DEGRADATION"}
};

constexpr Code findings[] = {
    {"TempPath+Network", "RISKY_PATH_CONNECTION"}, {"Unsigned+Network", "UNSIGNED_CONNECTION"},
    {"TempPath", "RISKY_PATH"}, {"OpenListener", "OPEN_LISTENER"},
    {"NewPersistence", "STARTUP_CHANGE"}, {"DeletedBinary", "DELETED_BINARY"}
};

std::string triggerCode(std::string_view category) {
    if (category == "Manual" || category == "Manual Snapshot") return "MANUAL";
    if (category.starts_with("Alert: ")) return "ALERT";
    if (category == "RAM Surge") return "MEMORY_SURGE";
    if (category == "Disk Stall") return "DISK_STALL";
    if (category == "Thermal") return "THERMAL";
    if (category.ends_with(" Spike")) {
        category.remove_suffix(std::string_view(" Spike").size());
        for (auto code : resources)
            if (category == code.category) return std::string(code.value) + "_SPIKE";
    }
    return "OTHER";
}

std::string_view loadBand(float percent) {
    if (!std::isfinite(percent) || percent < 0 || percent > 100) return "UNKNOWN";
    return percent >= 90 ? "90-100%" : percent >= 70 ? "70-<90%" : "<70%";
}

std::string buildSharedReport(const MetricData& data) {
    float storage = -1, gpu = -1;
    for (const auto& d : data.disk.disks)
        if (d.utilizationPct <= 100) storage = std::max(storage, d.utilizationPct);
    for (const auto& g : data.gpu.gpus)
        if (g.utilization <= 100) gpu = std::max(gpu, g.utilization);

    std::ostringstream out;
    out << "# Nerkuri issue report\n\n"
        << "## Resource state\n\n"
        << "- CPU load: " << loadBand(data.cpu.totalUsage) << "\n"
        << "- Memory use: " << loadBand(data.memory.usagePercent) << "\n"
        << "- Storage busy: " << loadBand(storage) << "\n"
        << "- GPU load: " << loadBand(gpu) << "\n\n";

    // Neither the order nor the count of individual processes, findings or
    // incidents is needed to explain a problem.
    std::set<std::string_view> issues;
    for (const auto& b : data.diagnostics.bottlenecks) {
        std::string_view issue = "OTHER";
        for (auto code : resources) if (b.category == code.category) issue = code.value;
        for (auto code : diagnoses) if (b.title == code.category) issue = code.value;
        issues.insert(issue);
    }
    for (const auto& f : data.diagnostics.securityFindings) {
        std::string_view issue = "SECURITY";
        for (auto code : findings) if (f.category == code.category) issue = code.value;
        issues.insert(issue);
    }
    for (const auto& leak : data.diagnostics.leaks) {
        if (leak.isHandleLeak) issues.insert("HANDLE_GROWTH");
        if (!leak.isHandleLeak || leak.rateMBPerHour > 0) issues.insert("MEMORY_GROWTH");
    }
    if (issues.empty()) issues.insert("NONE_DETECTED");
    out << "## Issue codes\n\n";
    for (auto code : issues) out << "- " << code << "\n";
    const auto& incidents = data.diagnostics.incidents;
    out << "\n## Latest incident trigger\n\n"
        << (incidents.empty() ? "NONE_RECORDED" : triggerCode(incidents.front().triggerCategory))
        << "\n";
    return out.str();
}

} // namespace

std::string ReportExporter::buildMarkdownReport(const MetricData& data, bool anonymize) {
    if (anonymize) return buildSharedReport(data);

    std::ostringstream o;
    o << std::fixed << std::setprecision(1);

    const auto& s = data.systemInfo;
    o << "# PRIVATE Nerkuri Diagnostic Bundle\n\n"
      << "Contains identifying information. Do not attach to a bug report.\n\n";
    o << "- **Overall Health Score:** `" << data.diagnostics.healthScore << "/100` ("
      << data.diagnostics.healthLabel << ")\n";
    o << "- **Platform / OS:** " << s.platform << " — " << s.osName << " " << s.osVersion
      << " (Kernel " << s.kernelVersion << ")\n";
    o << "- **Host / User:** " << s.hostname << " / " << s.username << "\n";
    o << "- **Architecture / Virtualization:** " << s.arch << " / " << s.virtualization << "\n";
    o << "- **System / Motherboard / BIOS:** " << s.systemVendor << " " << s.systemModel
      << " | " << s.motherboardVendor << " " << s.motherboardModel
      << " | BIOS " << s.biosVendor << " " << s.biosVersion << " (" << s.biosDate << ")\n";
    o << "- **CPU:** " << s.cpuModel << " (" << s.cpuPhysicalCores << "P / "
      << s.cpuLogicalCores << "L) @ " << data.cpu.frequency << " MHz\n";
    o << "- **Memory:** " << fmtBytes(data.memory.usedBytes) << " / " << fmtBytes(data.memory.totalBytes)
      << " (" << data.memory.usagePercent << "%, Swap " << data.memory.swapPercent << "%)\n";
    if (!s.memoryModules.empty()) {
        o << "- **RAM Modules:** ";
        for (size_t i = 0; i < s.memoryModules.size(); ++i) {
            const auto& m = s.memoryModules[i];
            if (m.capacityBytes == 0) continue;
            if (i > 0) o << ", ";
            o << m.slot << " " << fmtBytes(m.capacityBytes) << " " << m.type
              << " @ " << m.speedMTs << " MT/s (" << m.manufacturer << ")";
        }
        o << "\n";
    }
    if (data.power.hasBattery) {
        o << "- **Battery:** ";
        if (data.sensors.pending) o << "Last read, ";
        if (data.power.chargePercent >= 0) o << data.power.chargePercent << "% ";
        o << "(" << data.power.status << ")";
        if (data.power.wearPercent >= 0) o << ", Health " << 100.0f - data.power.wearPercent << "%";
        if (data.power.cycleCount >= 0) o << ", Cycles: " << data.power.cycleCount;
        o << "\n";
    }
    const auto& quality = data.network.quality;
    if (quality.enabled && quality.samplesSent > 0) {
        o << "- **Network Quality:** Target `" << quality.targetHost
          << "` RTT=" << quality.rttMs << "ms, Jitter=" << quality.jitterMs
          << "ms, Probe failures=" << quality.packetLossPct << "%\n";
    }
    o << "\n";

    // Active Bottlenecks
    o << "## Active Bottlenecks & Diagnoses (" << data.diagnostics.bottlenecks.size() << ")\n\n";
    if (data.diagnostics.bottlenecks.empty()) {
        o << "_No bottlenecks detected — system running smoothly._\n\n";
    } else {
        for (const auto& b : data.diagnostics.bottlenecks) {
            o << "- **[" << b.severity << " | " << b.category << "] " << b.title << "**: "
              << b.explanation << "\n";
        }
        o << "\n";
    }

    // Detected Memory / Handle Leaks
    if (!data.diagnostics.leaks.empty()) {
        o << "## Suspected Memory / Handle Leaks\n\n";
        o << "| PID | Process | Growth Rate | R^2 | Current MB | Est. Time to OOM |\n";
        o << "|---:|---|---:|---:|---:|---:|\n";
        for (const auto& l : data.diagnostics.leaks) {
            o << "| " << l.pid << " | " << l.processName << " | +" << l.rateMBPerHour
              << " MB/hr | " << std::setprecision(2) << l.rSquared << std::setprecision(1)
              << " | " << l.currentMB << " | "
              << (l.estHoursToOom > 0 ? (std::to_string(static_cast<int>(l.estHoursToOom)) + "h") : "N/A")
              << " |\n";
        }
        o << "\n";
    }

    // Security Findings
    o << "## Security & Anomaly Sentinel (" << data.diagnostics.securityFindings.size() << ")\n\n";
    if (data.diagnostics.securityFindings.empty()) {
        o << "_No security anomalies detected._\n\n";
    } else {
        for (const auto& sf : data.diagnostics.securityFindings) {
            o << "- **[" << sf.severity << " | " << sf.category << "]** `" << sf.processName
              << "` (PID " << sf.pid << "): " << sf.detail << "\n";
        }
        o << "\n";
    }

    // Recent Flight Recorder Incidents
    if (!data.diagnostics.incidents.empty()) {
        o << "## Flight Recorder Incidents (" << data.diagnostics.incidents.size() << ")\n\n";
        size_t lim = std::min<size_t>(10, data.diagnostics.incidents.size());
        for (size_t i = 0; i < lim; ++i) {
            const auto& inc = data.diagnostics.incidents[i];
            o << "- **" << inc.timestamp << " [" << inc.triggerCategory << "]** "
              << inc.summary << " (Peak CPU " << inc.peakCpu << "%, RAM " << inc.peakMem
              << "%, Culprit: " << inc.culpritProcess << ")\n";
        }
        o << "\n";
    }

    // Storage & GPUs
    o << "## Storage Volumes\n\n";
    for (const auto& d : data.disk.disks) {
        o << "- `" << d.device << "` (" << d.fsType << ", " << d.model << "): "
          << fmtBytes(d.usedBytes) << " / " << fmtBytes(d.totalBytes)
          << " (" << d.usagePercent << "%), Busy " << d.utilizationPct << "%\n";
    }
    o << "\n## GPUs\n\n";
    if (data.gpu.sequence) {
        o << (data.gpu.pending ? "Last completed read" : "Read") << " (UTC microseconds) "
          << data.gpu.completedUtcUs << "\n\n";
    }
    for (const auto& g : data.gpu.gpus) {
        o << "- **" << g.name << "** [" << g.vendor << "]: Util " << g.utilization
          << "%, VRAM " << (g.memoryKnown ? fmtBytes(g.memoryUsed) : "n/a") << "/" << fmtBytes(g.memoryTotal)
          << ", Temp " << g.temperature << " C, Power " << g.powerWatts << " W\n";
    }

    // Active Network Adapters
    o << "\n## Active Network Adapters\n\n";
    for (const auto& nif : data.network.interfaces) {
        if (!nif.isUp) continue;
        o << "- **" << nif.name << "** (" << nif.type << "): IPv4 `"
          << nif.ipAddress << "`, Link " << nif.linkSpeedMbps << " Mbps\n";
    }

    // Top 10 Processes
    o << "\n## Top Processes by CPU / Memory\n\n";
    o << "| PID | Process | CPU% | RAM | GPU% | Energy (W) | Trust |\n";
    o << "|---:|---|---:|---:|---:|---:|---|\n";
    auto procs = data.process.processes;
    std::sort(procs.begin(), procs.end(), [](const ProcessInfo& a, const ProcessInfo& b) {
        const auto cpuA = std::isfinite(a.cpuPercent) ? a.cpuPercent : -1.0f;
        const auto cpuB = std::isfinite(b.cpuPercent) ? b.cpuPercent : -1.0f;
        if (cpuA != cpuB) return cpuA > cpuB;
        return a.memoryBytes > b.memoryBytes;
    });
    size_t plim = std::min<size_t>(10, procs.size());
    for (size_t i = 0; i < plim; ++i) {
        const auto& p = procs[i];
        o << "| " << p.pid << " | " << p.name << " | " << p.cpuPercent << "% | "
          << fmtBytes(p.memoryBytes) << " | ";
        if (p.gpuPercent >= 0) o << p.gpuPercent << "%";
        else o << "-";
        o << " | " << p.energyImpact << " | " << p.trustStatus << " |\n";
    }

    return o.str();
}

std::string ReportExporter::exportDiagnosticBundle(const MetricData& data,
                                                   const std::string& directory,
                                                   bool anonymize) {
    std::string dir = directory.empty() ? "." : directory;
    std::error_code ec;
    fs::path dirPath(dir);
    if (!fs::exists(dirPath, ec)) fs::create_directories(dirPath, ec);
    if (!fs::is_directory(dirPath, ec)) return {};

    // Do not include local time in a shared filename. Exclusive creation also
    // prevents overwriting a previous export or following an existing link.
    const std::string md = buildMarkdownReport(data, anonymize);
    const std::string prefix = anonymize ? "resource_issue_" : "PRIVATE_diagnostic_";
    for (int index = 1; index <= 10000; ++index) {
        const auto path = dirPath / (prefix + std::to_string(index) + ".md");
#ifdef _WIN32
        auto* file = _wfopen(path.c_str(), L"wbx");
#else
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        auto* file = fd < 0 ? nullptr : ::fdopen(fd, "wb");
        if (fd >= 0 && !file) {
            ::close(fd);
            fs::remove(path, ec);
            return {};
        }
#endif
        if (!file) {
            if (errno == EEXIST) continue;
            return {};
        }
        const bool written = std::fwrite(md.data(), 1, md.size(), file) == md.size();
        if (std::fclose(file) == 0 && written) return path.string();
        fs::remove(path, ec);
        return {};
    }
    return {};
}
