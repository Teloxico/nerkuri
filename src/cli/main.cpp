/**
 * @file main.cpp
 * @brief Lightweight cross-platform CLI resource monitor (Windows, Linux, macOS).
 *
 * Features flicker-free terminal updates, --once, --json, --interval <ms>,
 * --no-db, and --export <dir> flags, plus Battery/Sensors & Top Processes.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <string_view>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/platform.h"
#include "core/cpu/cpu_common.h"
#include "core/memory/memory_common.h"
#include "core/network/network_common.h"
#include "core/disk/disk_common.h"
#include "core/gpu/gpu_common.h"
#include "core/process/process_common.h"
#include "core/sensors/sensors_common.h"
#include "core/system_info/system_info.h"
#include "core/alerts/alert_manager.h"
#include "core/database/database.h"
#include "core/diagnostics/intelligence_engine.h"
#include "core/diagnostics/security_auditor.h"
#include "core/diagnostics/report_exporter.h"
#include "utils/logger.h"

#if RM_PLATFORM_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

static std::atomic<bool> gRunning{true};

static void signalHandler(int) {
    gRunning.store(false);
}

static void clearConsoleNoFlicker() {
#if RM_PLATFORM_WINDOWS
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE) {
        CONSOLE_SCREEN_BUFFER_INFO csbi{};
        if (GetConsoleScreenBufferInfo(hOut, &csbi)) {
            DWORD cells = static_cast<DWORD>(csbi.dwSize.X) * static_cast<DWORD>(csbi.dwSize.Y);
            COORD home{0, 0};
            DWORD written = 0;
            FillConsoleOutputCharacterA(hOut, ' ', cells, home, &written);
            SetConsoleCursorPosition(hOut, home);
            return;
        }
    }
#else
    std::cout << "\033[2J\033[H";
#endif
}

static std::string center(const std::string& s, int w) {
    int pad = (w - static_cast<int>(s.size())) / 2;
    return (pad > 0) ? (std::string(static_cast<size_t>(pad), ' ') + s) : s;
}

static std::string fmtBytes(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(b);
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, u[i]);
    return buf;
}

static std::string fmtRate(float b) {
    const char* u[] = {"B/s", "KB/s", "MB/s", "GB/s"};
    double v = (b < 0.0f) ? 0.0 : static_cast<double>(b);
    int i = 0;
    while (v >= 1024.0 && i < 3) { v /= 1024.0; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, u[i]);
    return buf;
}

static std::string escapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
                break;
        }
    }
    return out;
}

static void printJson(const MetricData& md, bool tcpDetail) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(2);
    o << "{\n";
    o << "  \"platform\": \"" << escapeJson(md.systemInfo.platform) << "\",\n";
    o << "  \"os\": \"" << escapeJson(md.systemInfo.osName) << "\",\n";
    o << "  \"kernel\": \"" << escapeJson(md.systemInfo.kernelVersion) << "\",\n";
    o << "  \"hostname\": \"" << escapeJson(md.systemInfo.hostname) << "\",\n";
    o << "  \"uptime_seconds\": " << md.systemInfo.uptimeSeconds << ",\n";
    o << "  \"cpu\": {\n"
      << "    \"model\": \"" << escapeJson(md.systemInfo.cpuModel) << "\",\n"
      << "    \"usage_pct\": " << md.cpu.totalUsage << ",\n"
      << "    \"frequency_mhz\": " << md.cpu.frequency << ",\n"
      << "    \"physical_cores\": " << md.cpu.physicalCores << ",\n"
      << "    \"logical_cores\": " << md.cpu.logicalCores << ",\n"
      << "    \"threads\": " << md.cpu.totalThreads << ",\n"
      << "    \"temperature_c\": " << md.cpu.temperature << "\n"
      << "  },\n";
    o << "  \"memory\": {\n"
      << "    \"usage_pct\": " << md.memory.usagePercent << ",\n"
      << "    \"used_bytes\": " << md.memory.usedBytes << ",\n"
      << "    \"total_bytes\": " << md.memory.totalBytes << ",\n"
      << "    \"swap_pct\": " << md.memory.swapPercent << ",\n"
      << "    \"swap_used_bytes\": " << md.memory.swapUsed << ",\n"
      << "    \"swap_total_bytes\": " << md.memory.swapTotal << ",\n"
      << "    \"pressure\": \"" << escapeJson(md.memory.pressure) << "\"\n"
      << "  },\n";
    o << "  \"network\": {\n"
      << "    \"upload_bps\": " << md.network.totalUploadRate << ",\n"
      << "    \"download_bps\": " << md.network.totalDownloadRate << ",\n"
      << "    \"active_interfaces\": " << md.network.activeInterfaces << ",\n"
      << "    \"established_tcp\": " << md.network.establishedCount << "\n"
      << "  },\n";
    o << "  \"disk\": {\n"
      << "    \"read_bps\": " << md.disk.totalReadRate << ",\n"
      << "    \"write_bps\": " << md.disk.totalWriteRate << ",\n"
      << "    \"volumes\": " << md.disk.disks.size() << "\n"
      << "  },\n";
    o << "  \"gpu_count\": " << md.gpu.gpus.size() << ",\n";
    o << "  \"gpu_adapters\": [";
    for (size_t i=0; i<md.gpu.gpus.size(); ++i) {
        const auto& g=md.gpu.gpus[i];
        if (i) o << ",";
        o << "{\"vendor\":\"" << escapeJson(g.vendor) << "\",\"usage_pct\":";
        if (g.utilization >= 0) o << g.utilization;
        else o << "null";
        o << ",\"memory_used_bytes\":" << (g.memoryKnown ? std::to_string(g.memoryUsed) : "null")
          << ",\"shared_used_bytes\":" << (g.sharedMemoryKnown ? std::to_string(g.sharedMemoryUsed) : "null")
          << ",\"busiest_engine\":";
        if (g.busiestEngine.empty()) o << "null";
        else o << "\"" << escapeJson(g.busiestEngine) << "\"";
        o << ",\"busiest_engine_pct\":";
        if (g.busiestEnginePct >= 0) o << g.busiestEnginePct;
        else o << "null";
        o << "}";
    }
    o << "],\n";
    if (tcpDetail) {
        const auto owners=networkOwners(md.network);
        o << "  \"traffic_status\":\"" << escapeJson(md.network.trafficStatus) << "\",\n"
          << "  \"traffic_source\":\"" << escapeJson(md.network.trafficKind) << "\",\n"
          << "  \"network_by_pid\":[";
        for (size_t i=0;i<owners.size();++i) {
            const auto& t=owners[i];
            if (i) o << ",";
            o << "{\"pid\":" << t.pid << ",\"name\":\"" << escapeJson(t.name)
              << "\",\"start_token\":" << (t.start ? "\""+std::to_string(t.start)+"\"" : "null")
              << ",\"tcp\":" << t.tcp << ",\"udp\":" << t.udp << ",\"established\":" << t.established
              << ",\"outbound_Bps\":" << (t.sent<0 ? "null" : std::to_string(t.sent))
              << ",\"received_Bps\":" << (t.received<0 ? "null" : std::to_string(t.received)) << "}";
        }
        o << "],\n";
        o << "  \"tcp_sockets_with_counters\": " << md.network.tcpInfoCount << ",\n"
          << "  \"observed_tcp_by_pid\": [";
        for (size_t i=0;md.network.trafficKind=="tcp_ack" && i<md.network.tcpByProcess.size();++i) {
            const auto& t=md.network.tcpByProcess[i];
            if (i) o << ",";
            o << "{\"pid\":" << t.pid << ",\"matched_sockets\":" << t.sampledConnections
              << ",\"acknowledged_Bps\":" << t.ackedBytesPerSec
              << ",\"received_Bps\":" << t.receivedBytesPerSec << "}";
        }
        o << "],\n";
    }
    o << "  \"power\": {\n"
      << "    \"has_battery\": " << (md.power.hasBattery ? "true" : "false") << ",\n"
      << "    \"status\": \"" << escapeJson(md.power.status) << "\",\n"
      << "    \"charge_pct\": " << md.power.chargePercent << ",\n"
      << "    \"power_watts\": " << md.power.powerRateWatts << "\n"
      << "  },\n";
    o << "  \"processes\": " << md.process.totalProcesses << ",\n";
    o << "  \"diagnostics\": {\n"
      << "    \"health_score\": " << md.diagnostics.healthScore << ",\n"
      << "    \"health_label\": \"" << escapeJson(md.diagnostics.healthLabel) << "\",\n"
      << "    \"bottleneck_count\": " << md.diagnostics.bottlenecks.size() << ",\n"
      << "    \"security_finding_count\": " << md.diagnostics.securityFindings.size() << ",\n"
      << "    \"startup_entry_count\": " << md.diagnostics.startupEntries.size() << "\n"
      << "  }\n";
    o << "}\n";
    std::cout << o.str();
}

static void printUsage(const char* prog) {
    std::cout << "Nerkuri CLI (" << rm::platformName() << ")\n"
              << "Usage: " << prog << " [options]\n"
              << "  --once             Collect one live sample and exit\n"
              << "  --json             Output snapshot as JSON (implies --once)\n"
              << "  --report <dir>     Export share-safe Markdown report and exit\n"
              << "  --no-anonymize     Create a PRIVATE full diagnostic report\n"
              << "  --interval <ms>    Sampling interval in milliseconds (default: 1000, min: 250)\n"
              << "  --no-gpu           Skip GPU telemetry and driver discovery\n"
              << "  --enable-estats    Windows, opt in to enabling TCP stats until close (admin)\n"
              << "  --tcp-detail       Include visible owners and available rates with --json\n"
              << "  --no-db            Disable even temporary session tables\n"
              << "  --export <dir>     Opt in to RAM tables and plaintext CSV on exit\n"
              << "  --help             Show this help message\n";
}

int main(int argc, char* argv[]) {
    bool once       = false;
    bool jsonOut    = false;
    bool reportOut  = false;
    bool anonymize  = true;
    bool useDb      = true;
    bool useGpu = true, tcpDetail = false, estats = false;
    int  intervalMs = 1000;
    std::string exportDir;
    std::string reportDir = ".";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--interval" || arg == "--export" || arg == "--report") {
            if (i+1 >= argc || !argv[i+1][0] || argv[i+1][0]=='-') {
                std::cerr << "Missing value for " << arg << "\n";
                return EXIT_FAILURE;
            }
        }
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return EXIT_SUCCESS;
        } else if (arg == "--once") {
            once = true;
        } else if (arg == "--json") {
            jsonOut = true;
            once    = true;
        } else if (arg == "--report" && i + 1 < argc) {
            reportOut = true;
            once      = true;
            reportDir = argv[++i];
        } else if (arg == "--no-anonymize") {
            anonymize = false;
        } else if (arg == "--no-gpu") {
            useGpu = false;
        } else if (arg == "--enable-estats") {
            estats = true;
        } else if (arg == "--tcp-detail" || arg == "--process-network") {
            tcpDetail = true;
        } else if (arg == "--no-db") {
            useDb = false;
        } else if (arg == "--interval" && i + 1 < argc) {
            std::string_view value(argv[++i]);
            const auto end = value.data()+value.size();
            auto result = std::from_chars(value.data(),end,intervalMs);
            if (result.ec != std::errc{} || result.ptr != end || intervalMs<=0) {
                std::cerr << "Expected a positive integer interval in milliseconds.\n";
                return EXIT_FAILURE;
            }
            intervalMs = std::clamp(intervalMs,250,60000);
        } else if (arg == "--export" && i + 1 < argc) {
            exportDir = argv[++i];
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            printUsage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if ((reportOut && jsonOut) || (!anonymize && !reportOut) ||
        (tcpDetail && !jsonOut) || (!exportDir.empty() && (!useDb || once))) {
        std::cerr << "Incompatible options. See --help.\n";
        return EXIT_FAILURE;
    }
    if (estats && (!tcpDetail || !RM_PLATFORM_WINDOWS)) {
        std::cerr << "--enable-estats requires Windows, --json and --tcp-detail.\n";
        return EXIT_FAILURE;
    }
    useDb = !exportDir.empty();
    Logger::disableFileOutput();
    if (jsonOut || reportOut) Logger::setConsoleOutput(false);
    std::signal(SIGINT, signalHandler);

    auto cpu     = createCPU();
    auto memory  = createMemory();
    auto network = createNetwork();
    if (network) {
        network->setEstatsOptIn(estats);
        network->setTrafficEnabled(tcpDetail);
    }
    auto disk    = createDisk();
    auto gpu     = useGpu ? createGPU() : nullptr;
    auto proc    = createProcessManager();
    auto sensors = createSensors();
    SystemInfo sysInfo;
    AlertManager alerts;
    IntelligenceEngine intel;
    SecurityAuditor security;

    std::unique_ptr<Database> db;
    if (useDb) {
        db = std::make_unique<Database>(":memory:");
        if (!db->initialize()) {
            std::cerr << "Session memory initialization failed.\n";
            return EXIT_FAILURE;
        }
        {
            alerts.loadRules(db->loadAlertRules());
            alerts.setCallback([&](const AlertEvent& ev) {
                db->insertAlertEvent(ev);
                Logger::warn("CLI ALERT: " + ev.message);
            });
        }
    }

    if (!cpu || !memory || !network) {
        std::cerr << "Failed to initialise core monitoring modules.\n";
        return EXIT_FAILURE;
    }

    if (proc) memory->useExternalProcesses();
    // Prime delta-based modules once before first displayed sample
    cpu->update();
    memory->update();
    network->update();
    if (disk)    disk->update();
    if (gpu)     gpu->update();
    if (proc)    proc->update();
    if (sensors) sensors->update();
    std::this_thread::sleep_for(std::chrono::milliseconds(tcpDetail && RM_PLATFORM_MACOS ? 4300 : once ? 300 : 250));

    Logger::log("CLI started");
    int tick = 0;
    const int W = 94;

    while (gRunning.load()) {
        cpu->update();
        memory->update();
        network->update();
        if (disk)    disk->update();
        if (gpu)     gpu->update();
        if (proc)    proc->update();
        if (sensors) sensors->update();
        sysInfo.update();

        MetricData md;
        md.cpu     = cpu->snapshot();
        md.memory  = memory->snapshot();
        md.network = network->snapshot();
        if (disk)    md.disk    = disk->snapshot();
        if (gpu)     md.gpu     = gpu->snapshot();
        if (proc) {
            md.process = proc->snapshot();
            Memory::rankProcesses(md.memory, md.process);
        }
        if (sensors) {
            md.power   = sensors->powerSnapshot();
            md.sensors = sensors->sensorsSnapshot();
        }
        if (!md.gpu.gpus.empty()) sysInfo.setGpuModel(md.gpu.gpus[0].name);
        if (gpu) {
            auto pgpu = gpu->perProcessGpu();
            for (auto& p : md.process.processes) {
                auto it = pgpu.find(p.pid);
                if (it != pgpu.end()) {
                    p.gpuPercent     = it->second.utilizationPct;
                    p.gpuMemoryBytes = it->second.vramBytes;
                }
            }
        }
        md.systemInfo = sysInfo.snapshot();

        security.audit(md);
        intel.analyze(md);
        alerts.evaluate(md);
        if (db && (++tick % 10 == 0)) db->insertSnapshot(md);

        if (reportOut) {
            std::string saved = ReportExporter::exportDiagnosticBundle(md, reportDir, anonymize);
            if (!saved.empty()) {
                std::cout << "Diagnostic report exported: " << saved << "\n";
            } else {
                std::cerr << "Failed to export diagnostic report to " << reportDir << "\n";
                return EXIT_FAILURE;
            }
            break;
        }
        if (jsonOut) {
            printJson(md,tcpDetail);
            break;
        }

        if (!once) clearConsoleNoFlicker();

        auto line = [&]() { std::cout << std::string(static_cast<size_t>(W), '-') << '\n'; };
        auto hdr  = [&](const char* t) { line(); std::cout << center(t, W) << '\n'; line(); };
        auto row  = [&](const char* l, const std::string& v) {
            std::cout << "  " << std::left << std::setw(26) << l << ": " << v << '\n';
        };

        char buf[192];
        hdr(("RESOURCE MONITOR  [" + md.systemInfo.osName + " | " + md.systemInfo.hostname + "]").c_str());

        // Health Score & Diagnostics Summary
        std::snprintf(buf, sizeof(buf), "%d / 100 (%s)  |  Bottlenecks: %zu  |  Security Findings: %zu",
                      md.diagnostics.healthScore, md.diagnostics.healthLabel.c_str(),
                      md.diagnostics.bottlenecks.size(), md.diagnostics.securityFindings.size());
        row("System Health", buf);
        for (const auto& b : md.diagnostics.bottlenecks) {
            row(("  [" + b.severity + "] " + b.category).c_str(), b.title);
        }

        // CPU
        std::snprintf(buf, sizeof(buf), "%.1f%%  (User %.1f%% / Sys %.1f%% / Avg %.1f%% / Peak %.1f%%)",
                      md.cpu.totalUsage, md.cpu.userPercent, md.cpu.systemPercent,
                      md.cpu.averageUsage, md.cpu.highestUsage);
        row("CPU Usage", buf);
        std::snprintf(buf, sizeof(buf), "%.0f MHz  (Cores: %dP / %dL, Threads: %d)",
                      md.cpu.frequency, md.cpu.physicalCores, md.cpu.logicalCores, md.cpu.totalThreads);
        row("CPU Clock & Topology", buf);
        if (md.cpu.temperature > 0.0f) {
            std::snprintf(buf, sizeof(buf), "%.1f C", md.cpu.temperature);
            row("CPU Temperature", buf);
        }

        // Memory
        std::snprintf(buf, sizeof(buf), "%.1f%%  (%s / %s)  [%s]  Swap: %.1f%% (%s / %s)",
                      md.memory.usagePercent,
                      fmtBytes(md.memory.usedBytes).c_str(), fmtBytes(md.memory.totalBytes).c_str(),
                      md.memory.pressure.c_str(),
                      md.memory.swapPercent,
                      fmtBytes(md.memory.swapUsed).c_str(), fmtBytes(md.memory.swapTotal).c_str());
        row("Memory & Swap", buf);

        // Network
        std::snprintf(buf, sizeof(buf), "Up %s  |  Down %s  |  Active NICs: %d  |  Estab TCP: %d",
                      fmtRate(md.network.totalUploadRate).c_str(),
                      fmtRate(md.network.totalDownloadRate).c_str(),
                      md.network.activeInterfaces, md.network.establishedCount);
        row("Network", buf);

        // Power / Battery
        if (md.power.hasBattery) {
            std::snprintf(buf, sizeof(buf), "%.0f%%  (%s, %+.1f W, Health %.0f%%)",
                          md.power.chargePercent, md.power.status.c_str(), md.power.powerRateWatts,
                          md.power.wearPercent >= 0.0f ? (100.0f - md.power.wearPercent) : 100.0f);
            row("Battery", buf);
        }

        // Disk
        if (!md.disk.disks.empty()) {
            hdr("DISK & STORAGE");
            for (const auto& d : md.disk.disks) {
                std::snprintf(buf, sizeof(buf), "%-6s %-8s %5.1f%%  (%s / %s)  R:%-10s W:%-10s %s",
                              d.device.c_str(), d.fsType.c_str(), d.usagePercent,
                              fmtBytes(d.usedBytes).c_str(), fmtBytes(d.totalBytes).c_str(),
                              fmtRate(d.readBytesPerSec).c_str(), fmtRate(d.writeBytesPerSec).c_str(),
                              d.model.c_str());
                std::cout << "  " << buf << '\n';
            }
        }

        // GPU
        if (!md.gpu.gpus.empty()) {
            hdr("GPU");
            for (const auto& g : md.gpu.gpus) {
                std::snprintf(buf, sizeof(buf), "%s [%s]  Util:%s  VRAM:%s/%s  Temp:%s  Pwr:%s",
                              g.name.c_str(), g.vendor.c_str(),
                              g.utilization >= 0.0f ? (std::to_string(static_cast<int>(g.utilization)) + "%").c_str() : "N/A",
                              g.memoryKnown ? fmtBytes(g.memoryUsed).c_str() : "n/a", fmtBytes(g.memoryTotal).c_str(),
                              g.temperature >= 0.0f ? (std::to_string(static_cast<int>(g.temperature)) + "C").c_str() : "N/A",
                              g.powerWatts  >= 0.0f ? (std::to_string(static_cast<int>(g.powerWatts))  + "W").c_str() : "N/A");
                std::cout << "  " << buf << '\n';
            }
        }

        // Top 5 Processes
        if (!md.process.processes.empty()) {
            hdr("TOP PROCESSES");
            auto sorted = md.process.processes;
            std::sort(sorted.begin(), sorted.end(), [](const ProcessInfo& a, const ProcessInfo& b) {
                if (std::abs(a.cpuPercent - b.cpuPercent) > 0.1f) return a.cpuPercent > b.cpuPercent;
                return a.memoryBytes > b.memoryBytes;
            });
            size_t lim = std::min<size_t>(5, sorted.size());
            for (size_t i = 0; i < lim; ++i) {
                const auto& p = sorted[i];
                if (p.pid == 0) continue;
                std::snprintf(buf, sizeof(buf), "PID %-6d  %-26.26s  CPU %5.1f%%  RAM %-10s  Thr %d",
                              p.pid, p.name.c_str(), p.cpuPercent, fmtBytes(p.memoryBytes).c_str(), p.threads);
                std::cout << "  " << buf << '\n';
            }
        }

        line();
        if (once) break;
        std::cout << "Press Ctrl+C to stop (sampling every " << intervalMs << " ms)...\n" << std::flush;

        int slept = 0;
        while (gRunning.load() && slept < intervalMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            slept += 50;
        }
    }

    bool ok = true;
    if (!exportDir.empty() && db) {
        std::cout << "\nMonitoring stopped. Exporting CSV to " << exportDir << "...\n";
        auto res = db->exportToCSV(exportDir);
        ok = res.ok;
        std::cout << res.message << "\n";
    }
    Logger::log("CLI terminated");
    Logger::shutdown();
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
