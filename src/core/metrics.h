/**
 * @file metrics.h
 * @brief Comprehensive data structures for Windows, Linux, and macOS telemetry,
 *        plus next-gen diagnostics (bottlenecks, flight recorder, leak detection,
 *        security auditing, process automation, and network quality).
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

/// @brief Per-core CPU information.
struct CoreInfo {
    int         id            = 0;      ///< Logical core index.
    float       usage         = 0.0f;   ///< Usage percentage (0-100).
    float       frequency     = 0.0f;   ///< Current clock speed in MHz.
    float       maxFrequency  = 0.0f;   ///< Max/boost clock speed in MHz (0 if unknown).
    float       temperature   = -1.0f;  ///< Temperature in Celsius, -1 if unavailable.
    std::string coreType;               ///< "P-Core", "E-Core", or empty if homogeneous.
};

/// @brief Aggregated and per-core CPU metrics.
struct CpuSnapshot {
    float  totalUsage       = 0.0f;    ///< Overall CPU usage percentage (0-100).
    float  userPercent      = 0.0f;    ///< Time spent in user mode.
    float  systemPercent    = 0.0f;    ///< Time spent in kernel mode.
    float  idlePercent      = 0.0f;    ///< Idle time percentage.
    float  iowaitPercent    = -1.0f;   ///< I/O wait percentage (-1 if unavailable).
    float  irqPercent       = -1.0f;   ///< Hardware IRQ time percentage (-1 if unavailable).
    float  dpcPercent       = -1.0f;   ///< DPC / SoftIRQ time percentage (-1 if unavailable).
    float  stealPercent     = -1.0f;   ///< Hypervisor steal percentage (-1 if unavailable).

    float  frequency        = 0.0f;    ///< Current/effective average frequency (MHz).
    float  baseFrequency    = 0.0f;    ///< Nominal base clock (MHz).
    float  maxFrequency     = 0.0f;    ///< Maximum boost clock (MHz).

    int    physicalCores    = 0;       ///< Number of physical cores.
    int    logicalCores     = 0;       ///< Number of logical cores.
    int    perfCores        = 0;       ///< Performance cores (hybrid CPUs / Apple Silicon).
    int    effCores         = 0;       ///< Efficiency cores (hybrid CPUs / Apple Silicon).
    int    totalThreads     = 0;       ///< System-wide thread count.
    int    processThreads   = 0;       ///< Thread count for the current process.

    float  loadAvg1         = -1.0f;   ///< 1-minute load average (-1 on Windows).
    float  loadAvg5         = -1.0f;   ///< 5-minute load average.
    float  loadAvg15        = -1.0f;   ///< 15-minute load average.

    float  psiSomeAvg10     = -1.0f;   ///< Linux PSI CPU "some" 10s stall % (-1 if unavailable).

    float  temperature      = -1.0f;   ///< Package temperature in Celsius, -1 if unavailable.
    float  powerWatts       = -1.0f;   ///< CPU package power draw in watts, -1 if unavailable.

    float  contextSwitchesPerSec = 0.0f; ///< Context switches per second.
    float  interruptsPerSec      = 0.0f; ///< Hardware interrupts per second.
    float  systemCallsPerSec     = 0.0f; ///< System calls per second (where available).

    std::vector<CoreInfo> cores;       ///< Per-core details.

    float  averageUsage     = 0.0f;    ///< Running average of total usage.
    float  highestUsage     = 0.0f;    ///< Peak usage observed.
};

/// @brief Physical RAM module details (SMBIOS Type 17 / OS inventory).
struct MemoryModuleInfo {
    std::string slot;
    std::string manufacturer;
    std::string partNumber;
    std::string type;
    std::string formFactor;
    uint64_t    capacityBytes = 0;
    uint32_t    speedMTs      = 0;
};

/// @brief Physical and virtual memory metrics.
struct MemorySnapshot {
    uint64_t totalBytes       = 0;
    uint64_t usedBytes        = 0;
    uint64_t availableBytes   = 0;
    uint64_t freeBytes        = 0;
    uint64_t cachedBytes      = 0;
    uint64_t bufferedBytes    = 0;
    uint64_t activeBytes      = 0;
    uint64_t inactiveBytes    = 0;
    uint64_t wiredBytes       = 0;
    uint64_t compressedBytes  = 0;
    uint64_t sharedBytes      = 0;
    uint64_t slabBytes        = 0;
    float    usagePercent     = 0.0f;

    uint64_t swapTotal        = 0;
    uint64_t swapUsed         = 0;
    uint64_t swapFree         = 0;
    float    swapPercent      = 0.0f;

    uint64_t committedBytes   = 0;
    uint64_t commitLimitBytes = 0;

    float    pageFaultsPerSec = 0.0f;
    float    pageInsPerSec    = 0.0f;
    float    pageOutsPerSec   = 0.0f;
    float    psiSomeAvg10     = -1.0f;

    std::string topProcessName;
    uint64_t    topProcessMemory = 0;

    uint64_t pagedPoolBytes    = 0;
    uint64_t nonPagedPoolBytes = 0;

    std::string pressure = "Normal";

    struct TopProcess {
        std::string name;
        int         pid         = 0;
        uint64_t    memoryBytes = 0;
    };
    std::vector<TopProcess> topProcesses;

    float    averageUsage     = 0.0f;
};

/// @brief Per-interface network statistics.
struct NetworkInterfaceInfo {
    std::string name;
    std::string description;
    std::string type;
    std::string ipAddress;
    std::string ipv6Address;
    std::string macAddress;
    std::string gateway;
    std::string dnsServers;
    uint32_t    mtu            = 0;
    bool        isUp           = false;
    bool        isPhysical     = true;
    float       linkSpeedMbps  = 0.0f;
    float       uploadRate     = 0.0f;
    float       downloadRate   = 0.0f;
    uint64_t    totalSent      = 0;
    uint64_t    totalRecv      = 0;
    uint64_t    packetsIn      = 0;
    uint64_t    packetsOut     = 0;
    uint64_t    errorsIn       = 0;
    uint64_t    errorsOut      = 0;
    uint64_t    dropsIn        = 0;
    uint64_t    dropsOut       = 0;
    bool        hasCounters    = false; ///< A complete interface counter row was read.
};

/// @brief A single TCP or UDP socket/connection entry.
struct TcpConnection {
    std::string protocol     = "TCP";
    std::string localAddr;
    uint16_t    localPort    = 0;
    std::string remoteAddr;
    uint16_t    remotePort   = 0;
    std::string state;
    int         pid          = 0;
    std::string processName;
    // Passive Linux TCP_INFO. Unavailable for UDP, listeners and procfs fallback.
    bool        hasTcpBytes         = false;
    uint64_t    bytesAcked          = 0;    ///< Outbound bytes acknowledged by the peer.
    uint64_t    bytesReceived       = 0;
    int64_t     totalRetrans        = -1;   ///< Retransmitted segments, or -1 if unavailable.
    float       rttMs               = -1;   ///< Smoothed RTT, or -1 if no estimate yet.
    double      ackedBytesPerSec    = -1;   ///< -1 unless two matching samples exist.
    double      receivedBytesPerSec = -1;
    uint64_t    startTime           = 0;  ///< Native owner generation, zero if unavailable.
};

/// @brief Observed rates for surviving TCP sockets with one visible owner.
struct ProcessTcpTraffic {
    int         pid                 = 0;
    std::string processName;
    int         sampledConnections  = 0;
    double      ackedBytesPerSec    = 0;
    double      receivedBytesPerSec = 0;
    uint64_t    startTime           = 0;
};

/// @brief Opt-in TCP connection time, jitter and failed attempts.
struct NetworkQualitySnapshot {
    bool        enabled       = false;
    bool        reachable     = false;
    std::string targetHost    = "1.1.1.1";
    float       rttMs         = -1.0f;  ///< External TCP RTT in ms (-1 if unreachable).
    float       gatewayRttMs  = -1.0f;  ///< Default gateway RTT in ms (-1 if unavailable).
    float       jitterMs      = 0.0f;   ///< RFC 3550 smoothed jitter in ms.
    float       dnsMs         = -1.0f;  ///< DNS resolution latency in ms.
    float       packetLossPct = 0.0f;   ///< Rolling failed connection attempts (last 30 probes), in percent.
    uint64_t    session = 0;
    int         samplesSent   = 0;
    int         samplesLost   = 0;
};

/// @brief Aggregated network metrics across primary non-filter interfaces.
struct NetworkSnapshot {
    float    totalUploadRate     = 0.0f;
    float    totalDownloadRate   = 0.0f;
    uint64_t totalBytesSent      = 0;
    uint64_t totalBytesRecv      = 0;
    float    highestUpload       = 0.0f;
    float    highestDownload     = 0.0f;
    int      activeInterfaces    = 0;
    int      establishedCount    = 0;
    int      listeningCount      = 0;
    std::string topProcess;
    NetworkQualitySnapshot            quality;
    std::vector<NetworkInterfaceInfo> interfaces;
    std::vector<TcpConnection>        connections;
    int                               tcpInfoCount = 0; ///< Sockets with byte counters.
    std::vector<ProcessTcpTraffic>     tcpByProcess;
    std::string trafficStatus = "disabled";
    std::string trafficKind = "tcp_ack";
    bool adapterDetailsDeferred = false;
};

/// @brief Cached, explicitly requested NVMe controller health. Unknown values are -1.
struct NvmeHealth {
    std::string status = "Not requested";
    int64_t sampledAtMs = 0;           ///< Unix ms of the last attempt.
    int criticalWarning = -1;          ///< NVMe critical warning bit mask.
    int availableSparePct = -1;
    int spareThresholdPct = -1;
    int percentageUsed = -1;           ///< Endurance estimate. May exceed 100.
    double terabytesWritten = -1;      ///< Host writes in decimal TB, rounded by the device.
    int64_t powerOnHours = -1;
    int64_t mediaErrors = -1;
    int64_t unsafeShutdowns = -1;
    float temperatureC = -1.0f;
};

/// @brief Per-disk / volume storage and I/O metrics.
struct DiskInfo {
    std::string device;
    std::string mountPoint;
    std::string fsType;
    std::string model;
    std::string interfaceType;
    int         isSSD            = -1;
    bool        isRemovable      = false;
    bool        isReadOnly       = false;
    std::string healthStatus     = "Unknown";
    uint64_t    totalBytes       = 0;
    uint64_t    usedBytes        = 0;
    uint64_t    freeBytes        = 0;
    float       usagePercent     = 0.0f;
    float       readBytesPerSec  = 0.0f;
    float       writeBytesPerSec = 0.0f;
    float       readOpsPerSec    = 0.0f;
    float       writeOpsPerSec   = 0.0f;
    float       utilizationPct   = 0.0f;
    float       avgQueueLength   = -1.0f;
    float       avgLatencyMs     = -1.0f;
    float       temperature      = -1.0f;
    std::chrono::steady_clock::time_point temperatureRead{};
    NvmeHealth  nvme;
};

// A monotonic read window plus wall-clock completion for a driver batch.
// Sequence zero means there is no timed reading. Only the UI can hold a
// previous reading (nonzero sequence) while the next one is pending.
struct SampleWindow {
    uint64_t sequence = 0;
    std::chrono::steady_clock::time_point started{}, completed{};
    int64_t completedUtcUs = 0;
    bool pending = false;
    bool failed = false;
};

/// @brief Aggregated disk snapshot across all volumes.
struct DiskSnapshot : SampleWindow {
    bool warmup = false;
    bool byteRatesValid = true;
    bool hasRates() const { return byteRatesValid && !warmup && !pending && !failed && !disks.empty(); }
    std::vector<DiskInfo> disks;
    float totalReadRate  = 0.0f;
    float totalWriteRate = 0.0f;
    float totalReadOps   = 0.0f;
    float totalWriteOps  = 0.0f;
    float psiSomeAvg10   = -1.0f;
};

/// @brief Per-GPU status and telemetry.
struct GpuInfo {
    uint64_t adapterId = 0;  ///< Windows DXGI LUID, zero if unmapped.
    std::string name;
    std::string vendor;
    std::string driver;
    std::string pciBusId;
    float       utilization        = -1.0f;
    float       memoryUtilization  = -1.0f;
    float       encoderUtil        = -1.0f;
    float       decoderUtil        = -1.0f;
    uint64_t    memoryUsed         = 0;
    uint64_t    memoryTotal        = 0;
    uint64_t    sharedMemoryUsed   = 0;
    uint64_t    sharedMemoryTotal  = 0;
    bool        memoryKnown        = false;
    bool        sharedMemoryKnown  = false;
    std::string busiestEngine;
    float       busiestEnginePct   = -1.0f;
    float       memoryPercent      = 0.0f;
    float       temperature        = -1.0f;
    float       powerWatts         = -1.0f;
    float       powerLimitWatts    = -1.0f;
    float       fanPercent         = -1.0f;
    float       clockMHz           = 0.0f;
    float       memClockMHz        = 0.0f;
    bool        available          = false;
    bool        telemetrySupported = false;
};

/// @brief Per-process GPU utilization and VRAM attribution.
struct ProcessGpuUsage {
    float    utilizationPct = 0.0f;
    uint64_t vramBytes      = 0;
    uint64_t busiestAdapter = 0;
};

/// @brief Snapshot of all detected GPUs.
struct GpuSnapshot : SampleWindow {
    std::vector<GpuInfo> gpus;
    bool supported = false;
};

/// @brief Information about a single OS process (enriched with GPU, energy, leak, and trust data).
struct ProcessInfo {
    int         pid                = 0;
    int         ppid               = 0;
    std::string name;
    std::string path;
    std::string cmdline;
    std::string user;
    char        state              = '?';
    float       cpuPercent         = 0.0f;
    uint64_t    memoryBytes        = 0;
    uint64_t    privateMemoryBytes = 0;
    float       memoryPercent      = 0.0f;
    int64_t     readBytesPerSec    = 0;
    int64_t     writeBytesPerSec   = 0;
    uint64_t    totalReadBytes     = 0;
    uint64_t    totalWriteBytes    = 0;
    int         threads            = 0;
    int         handles            = 0;
    int         priority           = 0;
    int         nice               = 0;
    bool        isProtected        = false;

    bool cpuRateKnown = false;
    bool ioRateKnown = false;
    bool residentKnown = false;

    // Advanced attribution fields
    uint64_t    busiestAdapter     = 0;      ///< Adapter of the busiest measured engine.
    float       gpuPercent         = 0.0f;   ///< Per-process GPU utilization %.
    uint64_t    gpuMemoryBytes     = 0;      ///< Per-process dedicated VRAM bytes.
    float       energyImpact       = 0.0f;   ///< Weighted Energy Impact / estimated Watts.
    float       leakRateMBPerHr    = 0.0f;   ///< Detected memory growth rate (MB/hr) if leaking.
    bool        leakSuspected      = false;  ///< True when staircase leak pattern detected.
    std::string trustStatus        = "Unknown"; ///< Verified, System, Unverified, Unsigned, Temp/Risk or Unknown.
    std::string signerName;                  ///< Authenticode / code-sign subject if verified.
    bool        efficiencyMode     = false;  ///< True if Windows EcoQoS efficiency mode applied.
    uint64_t    affinityMask       = 0;      ///< Current CPU affinity bitmask (0 = unknown/all).
    uint64_t    startTime          = 0;      ///< Opaque OS process generation token, 0 if unavailable.
    uint64_t    privateWorkingSetBytes = 0;  ///< Resident private memory on Windows, distinct from commit.
};

/// @brief Snapshot of all running processes.
struct ProcessSnapshot {
    std::vector<ProcessInfo> processes;
    int  totalProcesses    = 0;
    int  totalThreads      = 0;
    int  runningProcesses  = 0;
    int  sleepingProcesses = 0;
    int  zombieProcesses   = 0;
    int  totalHandles      = 0;
    std::chrono::steady_clock::time_point enumerationStarted{};
};

/// @brief Battery and power supply status.
struct PowerSnapshot {
    bool        hasBattery            = false;
    bool        onACPower             = true;
    bool        charging              = false;
    bool        lowPowerMode          = false;
    float       chargePercent         = -1.0f;
    uint32_t    designCapacityMWh     = 0;
    uint32_t    fullChargeCapacityMWh = 0;
    uint32_t    currentCapacityMWh    = 0;
    float       wearPercent           = -1.0f;
    float       voltageV              = -1.0f;
    float       powerRateWatts        = 0.0f;
    int64_t     timeRemainingSeconds  = -1;
    int         cycleCount            = -1;
    float       temperatureC          = -1.0f;
    std::string chemistry;
    std::string manufacturer;
    std::string status                = "Unknown";
    std::string powerPlan;
    bool        acKnown               = true;
};

struct ThermalSensor {
    std::string name;
    std::string category;
    float       tempC        = -1.0f;
    float       criticalC    = -1.0f;
};

struct FanSensor {
    std::string name;
    int         rpm          = 0;
    float       percent      = -1.0f;
};

struct VoltageSensor {
    std::string name;
    float       volts        = 0.0f;
};

struct SensorsSnapshot : SampleWindow {
    // Windows CPU provider historically reads the first enumerated ACPI
    // zone. Preserve its identity even if some counters fail or reorder.
    float firstZoneC = -1.0f;
    std::vector<ThermalSensor> thermals;
    std::vector<FanSensor>     fans;
    std::vector<VoltageSensor> voltages;
    std::string                thermalState = "Nominal";
    std::string                note;
};

struct DisplayInfo {
    std::string name;
    int         widthPx    = 0;
    int         heightPx   = 0;
    int         refreshHz  = 0;
    float       dpiScale   = 1.0f;
    bool        isPrimary  = false;
};

struct HardwareDeviceInfo {
    std::string category;
    std::string name;
    std::string vendor;
    std::string driver;
};

struct SystemInfoSnapshot {
    std::string osName;
    std::string osVersion;
    std::string kernelVersion;
    std::string platform;
    std::string hostname;
    std::string username;
    std::string arch;
    std::string cpuModel;
    std::string cpuVendor;
    std::string cpuFeatures;
    int         cpuPhysicalCores = 0;
    int         cpuLogicalCores  = 0;
    uint32_t    l1CacheKB        = 0;
    uint32_t    l1DataCacheKB    = 0;
    uint32_t    l1InstCacheKB    = 0;
    uint32_t    l2CacheKB        = 0;
    uint32_t    l3CacheKB        = 0;
    uint64_t    totalRAM         = 0;
    std::string gpuModel;
    std::string systemVendor;
    std::string systemModel;
    std::string motherboardVendor;
    std::string motherboardModel;
    std::string biosVendor;
    std::string biosVersion;
    std::string biosDate;
    std::string chassisType;
    std::string virtualization;
    bool        isElevated       = false;
    int         secureBoot       = -1;
    uint64_t    uptimeSeconds    = 0;
    int64_t     bootTimeEpoch    = 0;

    std::vector<MemoryModuleInfo>   memoryModules;
    std::vector<DisplayInfo>        displays;
    std::vector<HardwareDeviceInfo> devices;
};

enum class AlertMetric {
    CpuUsage = 0,
    MemoryUsage,
    SwapUsage,
    DiskUsage,
    GpuUsage,
    CpuTemp,
    GpuTemp,
    NetUpload,
    NetDownload,
    BatteryLevel,
    GpuMemUsage,
    Count
};

struct AlertRule {
    int          id              = 0;
    std::string  name;
    AlertMetric  metric          = AlertMetric::CpuUsage;
    float        threshold       = 90.0f;
    bool         above           = true;
    int          sustainSeconds  = 5;
    bool         enabled         = true;
    bool         triggered       = false;
    float        currentValue    = 0.0f;
    int          sustainedCount  = 0;
    std::string  lastTriggered;
};

struct AlertEvent {
    std::string timestamp;
    std::string ruleName;
    std::string message;
    float       value     = 0.0f;
    float       threshold = 0.0f;
};

// ---- Next-Gen Diagnostics, Flight Recorder, Security & Automation Structs ---

/// @brief Live automated bottleneck diagnosis ("Why is my PC slow?").
struct BottleneckDiagnosis {
    std::string severity;        ///< "Info", "Warning", "Critical".
    std::string category;        ///< "CPU", "Single-Core", "DPC/Kernel", "Memory", "Storage", "Thermal", "GPU", "Network", "Anomaly".
    std::string title;           ///< Concise headline.
    std::string explanation;     ///< Plain-English root-cause diagnosis & suggested fix.
    std::string culpritProcess;  ///< Top offending process name (if applicable).
    int         culpritPid = 0;  ///< Top offending PID.
    float       metricValue = 0.0f;
};

/// @brief Compact point stored inside a Black-Box Flight Recorder incident.
struct FlightFrame {
    float       relSec      = 0.0f;
    float       cpuUsage    = 0.0f;
    float       maxCoreUse  = 0.0f;
    float       memUsage    = 0.0f;
    float       diskReadMBs = 0.0f;
    float       diskWriteMBs= 0.0f;
    float       diskLatMs   = 0.0f;
    float       gpuUsage    = -1.0f;
    float       netDownMBs  = 0.0f;
    float       tempC       = -1.0f;
    std::string topCpuProc;
    float       topCpuPct   = 0.0f;
};

/// @brief Frozen pre/post Black-Box Incident Snapshot triggered by a spike or manual capture.
struct IncidentSnapshot {
    int         id               = 0;
    std::string timestamp;
    std::string triggerCategory; ///< e.g. "CPU Spike", "RAM Surge", "Disk Stall", "Thermal", "Manual".
    std::string summary;
    std::string culpritProcess;
    int         culpritPid       = 0;
    float       peakCpu          = 0.0f;
    float       peakMem          = 0.0f;
    float       peakDiskLatMs    = 0.0f;
    float       peakTempC        = -1.0f;
    std::vector<FlightFrame> frames; ///< 30-60s timeline around the incident.
};

/// @brief Passive memory / handle leak detection report for a running process.
struct LeakReport {
    int         pid               = 0;
    std::string processName;
    float       startMB           = 0.0f;
    float       currentMB         = 0.0f;
    float       rateMBPerHour     = 0.0f;
    float       rSquared          = 0.0f;
    float       observedMinutes   = 0.0f;
    float       handleGrowthPerHr = 0.0f;
    float       estHoursToOom     = -1.0f; ///< -1 if not approaching OOM.
    bool        isHandleLeak      = false;
};

/// @brief Lightweight security / anomaly sentinel finding.
struct SecurityFinding {
    std::string severity;        ///< "High", "Medium", "Low".
    std::string category;        ///< "Unsigned+Network", "TempPath", "OpenListener", "NewPersistence", "DeletedBinary".
    std::string processName;
    int         pid = 0;
    std::string path;
    std::string detail;
};

/// @brief OS startup / persistence entry discovered by SecurityAuditor.
struct StartupEntry {
    std::string location;        ///< "HKCU\\Run", "HKLM\\Run", "StartupFolder", "systemd", "LaunchAgent"...
    std::string name;
    std::string command;
    bool        isNewSinceBaseline = false;
};

/// @brief Persistent process scheduling automation rule (Cross-OS Process Lasso).
struct ProcessAutomationRule {
    int         id                 = 0;
    std::string processPattern;  ///< Case-insensitive executable name match.
    bool        enabled            = true;
    int         targetPriority     = -99;   ///< -99 = unchanged; Win: -2..2; Unix: nice -20..19.
    bool        efficiencyMode     = false; ///< Windows EcoQoS / Linux low-prio.
    int         pinMode            = 0;     ///< 0=None, 1=P-Cores Only, 2=E-Cores Only, 3=Custom Mask.
    uint64_t    customAffinityMask = 0;
};

/// @brief Audit entry for an automated scheduling change (supports 1-click Undo).
struct AutomationActionLog {
    std::string timestamp;
    std::string reason;          ///< Rule name or "ProBalance Anti-Freeze".
    std::string processName;
    int         pid          = 0;
    std::string action;
    int         prevPriority = 0;
    uint64_t    prevAffinity = 0;
    bool        reverted     = false;
    uint64_t    actionId     = 0; ///< Stable identity across new entries arriving in the action log.
};

/// @brief Detected hardware/firmware change between boots.
struct HardwareChangeEvent {
    std::string timestamp;
    std::string component;
    std::string previousValue;
    std::string currentValue;
};

/// @brief Aggregated diagnostics snapshot computed each tick.
struct DiagnosticsSnapshot {
    int                              healthScore = 100; ///< 0-100 overall system health index.
    std::string                      healthLabel = "Healthy";
    std::vector<BottleneckDiagnosis> bottlenecks;
    std::vector<LeakReport>          leaks;
    std::vector<SecurityFinding>     securityFindings;
    std::vector<StartupEntry>        startupEntries;
    std::vector<IncidentSnapshot>    incidents;
    std::vector<AutomationActionLog> automationLogs;
    std::vector<HardwareChangeEvent> hardwareChanges;
};

struct HistoryPoint {
    std::string timestamp;
    double      epochOffsetSec = 0.0;
    double      captureEpochSec = 0.0;
    float       cpuUsage       = 0.0f;
    float       memUsage       = 0.0f;
    float       swapUsage      = 0.0f;
    float       netUpload      = 0.0f;
    float       netDownload    = 0.0f;
    float       diskRead       = -1.0f;
    float       diskWrite      = -1.0f;
    int64_t     diskCompletedUtcUs = 0;
    float       gpuUsage       = -1.0f;
    float       gpuTemp        = -1.0f;
    int64_t     gpuCompletedUtcUs = 0;
    float       batteryPct     = -1.0f;
    int64_t     sensorCompletedUtcUs = 0;
};

struct DatabaseStats {
    uint64_t    fileSizeBytes = 0;
    uint64_t    cpuRows       = 0;
    uint64_t    memRows       = 0;
    uint64_t    netRows       = 0;
    uint64_t    diskRows      = 0;
    uint64_t    gpuRows       = 0;
    uint64_t    powerRows     = 0;
    uint64_t    alertRows     = 0;
    uint64_t    incidentRows  = 0;
    std::string oldestTimestamp;
    std::string newestTimestamp;
};

struct ExportResult {
    bool        ok           = false;
    int         filesWritten = 0;
    uint64_t    rowsWritten  = 0;
    std::string message;
};

/// @brief Master snapshot filled by the collector thread each tick.
struct MetricData {
    int64_t             timestampMs = 0;
    CpuSnapshot         cpu;
    MemorySnapshot      memory;
    NetworkSnapshot     network;
    DiskSnapshot        disk;
    GpuSnapshot         gpu;
    ProcessSnapshot     process;
    PowerSnapshot       power;
    SensorsSnapshot     sensors;
    SystemInfoSnapshot  systemInfo;
    DiagnosticsSnapshot diagnostics;
};
