/**
 * @file disk_windows.cpp
 * @brief Windows disk monitoring with hardware identification, SSD/HDD detection,
 *        storage temperature IOCTL, latency, queue depth, and hotplug PDH refresh.
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "disk_windows.h"

#include <winioctl.h>
#include <nvme.h>
#include <pdhmsg.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstring>

namespace {

std::string busTypeToString(STORAGE_BUS_TYPE bus) {
    switch (bus) {
        case BusTypeNvme:             return "NVMe";
        case BusTypeSata:             return "SATA";
        case BusTypeUsb:              return "USB";
        case BusTypeSas:              return "SAS";
        case BusTypeScsi:             return "SCSI";
        case BusTypeRAID:             return "RAID";
        case BusTypeSd:
        case BusTypeMmc:              return "Flash";
        case BusTypeVirtual:
        case BusTypeFileBackedVirtual:return "Virtual";
        case BusTypeAta:
        case BusTypeAtapi:            return "ATA";
        default:                      return "";
    }
}

std::string trimWhitespace(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\0'))
        s.pop_back();
    size_t start = s.find_first_not_of(" \t");
    if (start == std::string::npos) return {};
    return s.substr(start);
}

struct QueryHandle {
    HANDLE value;
    explicit QueryHandle(const std::string& path)
        : value(CreateFileA(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0, nullptr)) {}
    QueryHandle(const QueryHandle&) = delete;
    QueryHandle& operator=(const QueryHandle&) = delete;
    ~QueryHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

const char* queryFailure(DWORD error) {
    switch (error) {
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD: return "Access denied";
        case ERROR_NOT_SUPPORTED:
        case ERROR_INVALID_FUNCTION:
        case ERROR_INVALID_PARAMETER: return "Unsupported";
        default: return "Unavailable";
    }
}

std::string descriptorString(std::span<const BYTE> data, DWORD offset) {
    if (offset < offsetof(STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties) ||
        offset >= data.size()) return {};
    const auto* begin = reinterpret_cast<const char*>(data.data() + offset);
    const auto* end = static_cast<const char*>(std::memchr(begin, 0, data.size() - offset));
    return end ? trimWhitespace(std::string(begin, end)) : std::string{};
}

// Windows reports the variable-length descriptor's full size even if the
// caller's buffer was shorter. Limit strings to the actual returned bytes.
const char* deviceMetadata(HANDLE device, STORAGE_DEVICE_DESCRIPTOR& descriptor, std::string* model) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    BYTE data[4096]{};
    DWORD bytes = 0;
    if (!DeviceIoControl(device, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q,
                         data, sizeof data, &bytes, nullptr)) return queryFailure(GetLastError());
    if (bytes < sizeof descriptor || bytes > sizeof data) return "Invalid data";
    std::memcpy(&descriptor, data, sizeof descriptor);
    if (descriptor.Size < sizeof descriptor) return "Invalid data";
    if (model) {
        std::span<const BYTE> returned(data, std::min(bytes, descriptor.Size));
        const auto vendor = descriptorString(returned, descriptor.VendorIdOffset);
        const auto product = descriptorString(returned, descriptor.ProductIdOffset);
        *model = vendor.empty() ? product : product.empty() ? vendor : vendor + " " + product;
    }
    return nullptr;
}

float storageTemperature(HANDLE device) {
    STORAGE_PROPERTY_QUERY q{};
    q.PropertyId = StorageDeviceTemperatureProperty;
    q.QueryType = PropertyStandardQuery;
    BYTE data[512]{};
    DWORD bytes = 0;
    STORAGE_TEMPERATURE_DATA_DESCRIPTOR report{};
    if (!DeviceIoControl(device, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q,
                         data, sizeof data, &bytes, nullptr) ||
        bytes < sizeof report || bytes > sizeof data) return -1;
    std::memcpy(&report, data, sizeof report);
    if (!report.InfoCount || report.Size < sizeof report) return -1;
    const auto celsius = report.TemperatureInfo[0].Temperature;
    return celsius >= 0 && celsius < 150 ? static_cast<float>(celsius) : -1.0f;
}

// NVMe log counters are unsigned little-endian 128-bit integers. Never
// silently wrap an out-of-range count into a plausible signed value.
int64_t integerCounter(const UCHAR (&counter)[16]) {
    uint64_t value = 0;
    for (int i = 15; i >= 0; --i) {
        if (value > (static_cast<uint64_t>(INT64_MAX) >> 8)) return -1;
        value = (value << 8) | counter[i];
    }
    return static_cast<int64_t>(value);
}

NvmeHealth readControllerHealth(DWORD number) {
    QueryHandle drive("\\\\.\\PhysicalDrive" + std::to_string(number));
    if (drive.value == INVALID_HANDLE_VALUE) return {queryFailure(GetLastError())};
    BOOL powered = FALSE;
    if (!GetDevicePowerState(drive.value, &powered)) return {queryFailure(GetLastError())};
    if (!powered) return {"Asleep"};

    STORAGE_DEVICE_NUMBER current{};
    DWORD bytes = 0;
    if (!DeviceIoControl(drive.value, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                         &current, sizeof current, &bytes, nullptr)) return {queryFailure(GetLastError())};
    if (bytes < sizeof current || current.DeviceType != FILE_DEVICE_DISK ||
        current.DeviceNumber != number) return {"Ambiguous mapping"};
    STORAGE_DEVICE_DESCRIPTOR descriptor{};
    if (const auto* failure = deviceMetadata(drive.value, descriptor, nullptr)) return {failure};
    if (descriptor.BusType != BusTypeNvme || descriptor.RemovableMedia) return {"Unsupported"};

    // Controller-scope Get Log Page 02h only. Preserve asynchronous events.
    constexpr size_t headerSize = offsetof(STORAGE_PROPERTY_QUERY, AdditionalParameters);
    static_assert(headerSize == offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData));
    static_assert(sizeof(NVME_HEALTH_INFO_LOG) == 512);
    std::array<BYTE, headerSize + sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA) + 512> buffer{};
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageAdapterProtocolSpecificProperty;
    query.QueryType = PropertyStandardQuery;
    STORAGE_PROTOCOL_SPECIFIC_DATA request{};
    request.ProtocolType = ProtocolTypeNvme;
    request.DataType = NVMeDataTypeLogPage;
    request.ProtocolDataRequestValue = NVME_LOG_PAGE_HEALTH_INFO;
    request.ProtocolDataRequestSubValue4 = 1; // RetainAsynEvent.
    request.ProtocolDataOffset = sizeof request;
    request.ProtocolDataLength = sizeof(NVME_HEALTH_INFO_LOG);
    std::memcpy(buffer.data(), &query, headerSize);
    std::memcpy(buffer.data() + headerSize, &request, sizeof request);
    if (!DeviceIoControl(drive.value, IOCTL_STORAGE_QUERY_PROPERTY, buffer.data(),
                         sizeof buffer, buffer.data(), sizeof buffer, &bytes, nullptr))
        return {queryFailure(GetLastError())};
    if (bytes > buffer.size()) return {"Invalid data"};
    return rm::storage::decodeNvmeResponse({buffer.data(), bytes});
}

} // namespace

namespace rm::storage {

DWORD singleDiskNumber(std::span<const BYTE> volumeExtents) {
    VOLUME_DISK_EXTENTS extents{};
    if (volumeExtents.size() < sizeof extents) return MAXDWORD;
    std::memcpy(&extents, volumeExtents.data(), sizeof extents);
    if (extents.NumberOfDiskExtents != 1 || extents.Extents[0].StartingOffset.QuadPart < 0 ||
        extents.Extents[0].ExtentLength.QuadPart <= 0) return MAXDWORD;
    return extents.Extents[0].DiskNumber;
}

NvmeHealth decodeNvmeResponse(std::span<const BYTE> bytes) {
    STORAGE_PROTOCOL_DATA_DESCRIPTOR descriptor{};
    if (bytes.size() < sizeof descriptor) return {"Invalid data"};
    std::memcpy(&descriptor, bytes.data(), sizeof descriptor);
    const auto& protocol = descriptor.ProtocolSpecificData;
    const auto body = bytes.subspan(offsetof(STORAGE_PROTOCOL_DATA_DESCRIPTOR, ProtocolSpecificData));
    if (descriptor.Version != sizeof descriptor || descriptor.Size != sizeof descriptor ||
        protocol.ProtocolType != ProtocolTypeNvme || protocol.DataType != NVMeDataTypeLogPage ||
        protocol.ProtocolDataRequestValue != NVME_LOG_PAGE_HEALTH_INFO ||
        protocol.ProtocolDataOffset < sizeof protocol || protocol.ProtocolDataOffset > body.size() ||
        protocol.ProtocolDataLength < sizeof(NVME_HEALTH_INFO_LOG) ||
        protocol.ProtocolDataLength > body.size() - protocol.ProtocolDataOffset)
        return {"Invalid data"};
    NVME_HEALTH_INFO_LOG log{};
    const auto page = body.subspan(protocol.ProtocolDataOffset, sizeof log);
    if (std::all_of(page.begin(), page.end(), [](BYTE b) { return b == 0; }))
        return {"Invalid data"};
    std::memcpy(&log, page.data(), sizeof log);
    if (log.AvailableSpare > 100 || log.AvailableSpareThreshold > 100)
        return {"Invalid data"};
    NvmeHealth result{"Available"};
    result.criticalWarning = log.CriticalWarning.AsUchar;
    result.availableSparePct = log.AvailableSpare;
    result.spareThresholdPct = log.AvailableSpareThreshold;
    result.percentageUsed = log.PercentageUsed;
    result.powerOnHours = integerCounter(log.PowerOnHours);
    result.mediaErrors = integerCounter(log.MediaErrors);
    result.unsafeShutdowns = integerCounter(log.UnsafeShutdowns);
    double units = 0;
    for (int i = 15; i >= 0; --i) units = units * 256.0 + log.DataUnitWritten[i];
    if (units > 0) result.terabytesWritten = units * 512000.0 / 1e12;
    const int kelvin = log.Temperature[0] | (log.Temperature[1] << 8);
    if (kelvin >= 274 && kelvin < 423) result.temperatureC = static_cast<float>(kelvin) - 273.15f;
    return result;
}

std::string healthSummary(const NvmeHealth& health) {
    if (health.status != "Available" || health.criticalWarning < 0) return "Unknown";
    if (health.criticalWarning != 0) return "Critical";
    if (health.availableSparePct < health.spareThresholdPct || health.percentageUsed >= 100 ||
        health.mediaErrors > 0) return "Warning";
    return health.mediaErrors < 0 ? "Unknown" : "No warnings";
}

} // namespace rm::storage

WindowsDisk::WindowsDisk() {
    initPdh();
}

WindowsDisk::~WindowsDisk() {
    closePdh();
}

void WindowsDisk::closePdh() {
    perDiskCounters_.clear();
    if (pdhQuery_) {
        PdhCloseQuery(pdhQuery_);
        pdhQuery_ = nullptr;
    }
    readBytesCounter_  = nullptr;
    writeBytesCounter_ = nullptr;
    readOpsCounter_    = nullptr;
    writeOpsCounter_   = nullptr;
    diskTimeCounter_   = nullptr;
    pdhReady_          = false;
}

void WindowsDisk::initPdh() {
    closePdh();
    if (PdhOpenQueryA(nullptr, 0, &pdhQuery_) != ERROR_SUCCESS) {
        pdhQuery_ = nullptr;
        return;
    }

    bool ok = true;
    ok = ok && (PdhAddEnglishCounterA(pdhQuery_, "\\PhysicalDisk(_Total)\\Disk Read Bytes/sec",  0, &readBytesCounter_)  == ERROR_SUCCESS);
    ok = ok && (PdhAddEnglishCounterA(pdhQuery_, "\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &writeBytesCounter_) == ERROR_SUCCESS);
    ok = ok && (PdhAddEnglishCounterA(pdhQuery_, "\\PhysicalDisk(_Total)\\Disk Reads/sec",       0, &readOpsCounter_)    == ERROR_SUCCESS);
    ok = ok && (PdhAddEnglishCounterA(pdhQuery_, "\\PhysicalDisk(_Total)\\Disk Writes/sec",      0, &writeOpsCounter_)   == ERROR_SUCCESS);
    ok = ok && (PdhAddEnglishCounterA(pdhQuery_, "\\PhysicalDisk(_Total)\\% Disk Time",          0, &diskTimeCounter_)   == ERROR_SUCCESS);

    if (!ok) {
        closePdh();
        return;
    }

    enumeratePdhInstances();
    PdhCollectQueryData(pdhQuery_);
    pdhReady_ = true;
}

void WindowsDisk::enumeratePdhInstances() {
    if (!pdhQuery_) return;

    DWORD counterListSize  = 0;
    DWORD instanceListSize = 0;
    PdhEnumObjectItemsA(nullptr, nullptr, "PhysicalDisk",
                        nullptr, &counterListSize,
                        nullptr, &instanceListSize,
                        PERF_DETAIL_WIZARD, 0);
    if (instanceListSize == 0) return;

    std::vector<char> instanceBuf(instanceListSize);
    std::vector<char> counterBuf(counterListSize);
    if (PdhEnumObjectItemsA(nullptr, nullptr, "PhysicalDisk",
                            counterBuf.data(), &counterListSize,
                            instanceBuf.data(), &instanceListSize,
                            PERF_DETAIL_WIZARD, 0) != ERROR_SUCCESS) {
        return;
    }

    const char* p = instanceBuf.data();
    const char* end = p + instanceBuf.size();
    while (p < end && *p) {
        const char* stop = std::find(p, end, '\0');
        if (stop == end) break;
        std::string inst(p, stop);
        p = stop + 1;
        if (inst == "_Total") continue;

        PdhDiskCounters dc;
        dc.instanceName = inst;
        std::string prefix = "\\PhysicalDisk(" + inst + ")\\";
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Disk Read Bytes/sec").c_str(),    0, &dc.readBytes);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Disk Write Bytes/sec").c_str(),   0, &dc.writeBytes);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Disk Reads/sec").c_str(),         0, &dc.readOps);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Disk Writes/sec").c_str(),        0, &dc.writeOps);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "% Disk Time").c_str(),            0, &dc.diskTime);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Avg. Disk Queue Length").c_str(), 0, &dc.queueLen);
        PdhAddEnglishCounterA(pdhQuery_, (prefix + "Avg. Disk sec/Transfer").c_str(), 0, &dc.avgSecXfer);
        perDiskCounters_.push_back(std::move(dc));
    }
}

void WindowsDisk::queryDriveHardware(const DiskInfo& disk, DriveHwMeta& meta, bool request,
                                    std::unordered_map<DWORD, NvmeHealth>& controllers) const {
    const bool readMetadata = !meta.queried || request;
    meta.queried = true; // Include failed attempts. Retry only on refresh or device change.
    meta.temperatureSupported = false;
    meta.temperature = -1;
    // Open the volume GUID directly when possible. A letter may have been
    // reassigned since enumeration. Only the GUID path is eligible for SMART.
    QueryHandle volume(meta.volumePath.empty() ? "\\\\.\\" + disk.device : meta.volumePath);
    if (volume.value == INVALID_HANDLE_VALUE) {
        if (request) meta.nvme = {queryFailure(GetLastError())};
        return;
    }
    BOOL powered = FALSE;
    if (!GetDevicePowerState(volume.value, &powered)) {
        if (request) meta.nvme = {queryFailure(GetLastError())};
        return;
    }
    if (!powered) {
        if (request) meta.nvme = {"Asleep"};
        return;
    }

    if (readMetadata) {
        STORAGE_DEVICE_DESCRIPTOR descriptor{};
        const auto* failure = deviceMetadata(volume.value, descriptor, &meta.model);
        if (!failure) {
            meta.interfaceType = busTypeToString(descriptor.BusType);
            if (descriptor.BusType == BusTypeNvme) meta.isSSD = 1;
        } else if (std::strcmp(failure, "Access denied") == 0) {
            if (request) meta.nvme = {failure};
            return;
        }
        if (meta.isSSD < 0 && !disk.isRemovable) {
            STORAGE_PROPERTY_QUERY query{};
            query.PropertyId = StorageDeviceSeekPenaltyProperty;
            query.QueryType = PropertyStandardQuery;
            DEVICE_SEEK_PENALTY_DESCRIPTOR penalty{};
            DWORD bytes = 0;
            if (DeviceIoControl(volume.value, IOCTL_STORAGE_QUERY_PROPERTY,
                                &query, sizeof query, &penalty, sizeof penalty, &bytes, nullptr) &&
                bytes >= sizeof penalty && penalty.Size >= sizeof penalty)
                meta.isSSD = penalty.IncursSeekPenalty ? 0 : 1;
        }
    }
    // Only poll an awake fixed SSD, and stop periodic retries on any failure.
    if (!disk.isRemovable && meta.isSSD == 1) {
        meta.temperature = storageTemperature(volume.value);
        meta.temperatureSupported = meta.temperature >= 0;
        meta.temperatureRead = std::chrono::steady_clock::now();
    }
    if (!request) return;
    if (disk.isRemovable || (!meta.interfaceType.empty() && meta.interfaceType != "NVMe")) {
        meta.nvme = {"Unsupported"};
        return;
    }

    // Fail closed on spanned or unresolved volumes. Do not guess physical
    // drives from drive-letter order, PDH names or the number of volumes.
    VOLUME_DISK_EXTENTS extents{};
    DWORD bytes = 0;
    if (!DeviceIoControl(volume.value, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                         &extents, sizeof extents, &bytes, nullptr)) {
        const DWORD error = GetLastError();
        meta.nvme = {error == ERROR_MORE_DATA ? "Ambiguous mapping" : queryFailure(error)};
        return;
    }
    const DWORD number = rm::storage::singleDiskNumber(
        {reinterpret_cast<const BYTE*>(&extents), std::min<size_t>(bytes, sizeof extents)});
    if (number == MAXDWORD) {
        meta.nvme = {"Ambiguous mapping"};
        return;
    }
    auto [entry, inserted] = controllers.try_emplace(number);
    if (inserted) entry->second = readControllerHealth(number);
    meta.nvme = entry->second;
    if (meta.nvme.status == "Available") {
        meta.interfaceType = "NVMe";
        meta.isSSD = 1;
    }
}

void WindowsDisk::queryDriveSpace(DiskSnapshot& snap) {
    const bool refreshHealth = refreshHealth_.exchange(false);
    char driveBuf[512]{};
    DWORD len = GetLogicalDriveStringsA(sizeof(driveBuf) - 1, driveBuf);
    if (len == 0 || len > sizeof(driveBuf) - 1) {
        hwCache_.clear();
        return;
    }

    std::string sig;
    const auto now = std::chrono::steady_clock::now();
    const bool refreshTemp = now >= nextTemperature_;
    if (refreshTemp) nextTemperature_ = now + std::chrono::seconds(5);
    std::unordered_map<DWORD, NvmeHealth> controllers;
    std::unordered_map<std::string, DriveHwMeta> nextCache;

    const char* p = driveBuf;
    while (*p) {
        std::string root(p);
        p += root.size() + 1;

        UINT driveType = GetDriveTypeA(root.c_str());
        if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE)
            continue;

        DiskInfo info;
        info.device      = root.substr(0, 2);
        info.mountPoint  = root;
        info.isRemovable = (driveType == DRIVE_REMOVABLE);
        char volumeName[MAX_PATH]{};
        std::string volumePath;
        if (GetVolumeNameForVolumeMountPointA(root.c_str(), volumeName, sizeof volumeName)) {
            volumePath.assign(volumeName, std::find(volumeName, volumeName + sizeof volumeName, '\0'));
            if (!volumePath.empty() && volumePath.back() == '\\') volumePath.pop_back();
        }

        char fsName[64]{};
        DWORD fsFlags = 0, serial = 0;
        if (GetVolumeInformationA(root.c_str(), nullptr, 0,
                                  &serial, nullptr, &fsFlags,
                                  fsName, sizeof(fsName))) {
            info.fsType     = fsName;
            info.isReadOnly = (fsFlags & FILE_READ_ONLY_VOLUME) != 0;
        }

        ULARGE_INTEGER freeBytesAvail{}, totalBytes{}, totalFreeBytes{};
        if (GetDiskFreeSpaceExA(root.c_str(), &freeBytesAvail, &totalBytes, &totalFreeBytes)) {
            info.totalBytes = totalBytes.QuadPart;
            info.freeBytes  = totalFreeBytes.QuadPart;
            info.usedBytes  = (info.totalBytes >= info.freeBytes)
                              ? (info.totalBytes - info.freeBytes) : 0;
            if (info.totalBytes > 0) {
                info.usagePercent = std::clamp(
                    static_cast<float>(info.usedBytes) * 100.0f / static_cast<float>(info.totalBytes),
                    0.0f, 100.0f);
            }
        }

        // A replacement can reuse the same letter. Retain no health data
        // across mount identity changes, transient loss or unplug/replug.
        sig += info.device + volumePath + ":" + std::to_string(serial);
        auto& meta = nextCache[info.device];
        auto previous = hwCache_.find(info.device);
        if (previous != hwCache_.end() && previous->second.volumePath == volumePath &&
            previous->second.serial == serial)
            meta = std::move(previous->second);
        meta.volumePath = std::move(volumePath);
        meta.serial = serial;
        if (refreshHealth || !meta.queried || (refreshTemp && meta.temperatureSupported)) {
            queryDriveHardware(info, meta, refreshHealth && !meta.volumePath.empty(), controllers);
        }
        if (refreshHealth) {
            if (meta.volumePath.empty()) meta.nvme = {"Ambiguous mapping"};
            meta.nvme.sampledAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        }
        info.model         = meta.model;
        info.interfaceType = meta.interfaceType;
        info.isSSD         = meta.isSSD;
        info.nvme          = meta.nvme;
        info.healthStatus  = rm::storage::healthSummary(info.nvme);
        info.temperature   = meta.temperature;
        if (meta.temperature >= 0) info.temperatureRead = meta.temperatureRead;

        snap.disks.push_back(std::move(info));
    }

    hwCache_ = std::move(nextCache);

    // Hotplug detection: re-enumerate PDH instances if logical drives changed
    if (!lastDriveSignature_.empty() && sig != lastDriveSignature_) {
        initPdh();
    }
    lastDriveSignature_ = sig;
}

void WindowsDisk::queryIOCounters(DiskSnapshot& snap) {
    snap.byteRatesValid = false;
    if (!pdhReady_ || !pdhQuery_) return;
    if (PdhCollectQueryData(pdhQuery_) != ERROR_SUCCESS) return;

    auto getDouble = [](PDH_HCOUNTER counter, bool* valid = nullptr) -> double {
        if (!counter) return 0.0;
        PDH_FMT_COUNTERVALUE val{};
        if (PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, nullptr, &val) == ERROR_SUCCESS &&
            (val.CStatus == PDH_CSTATUS_VALID_DATA || val.CStatus == PDH_CSTATUS_NEW_DATA) &&
            std::isfinite(val.doubleValue) && val.doubleValue >= 0) {
            if (valid) *valid = true;
            return val.doubleValue;
        }
        return 0.0;
    };

    for (const auto& dc : perDiskCounters_) {
        float readBps  = static_cast<float>(getDouble(dc.readBytes));
        float writeBps = static_cast<float>(getDouble(dc.writeBytes));
        float readOps  = static_cast<float>(getDouble(dc.readOps));
        float writeOps = static_cast<float>(getDouble(dc.writeOps));
        float diskTime = std::clamp(static_cast<float>(getDouble(dc.diskTime)), 0.0f, 100.0f);
        float qLen     = static_cast<float>(getDouble(dc.queueLen));
        double secXfer = getDouble(dc.avgSecXfer);
        float latMs    = (secXfer > 0.0) ? static_cast<float>(secXfer * 1000.0) : -1.0f;

        for (auto& disk : snap.disks) {
            if (dc.instanceName.find(disk.device) != std::string::npos) {
                disk.readBytesPerSec  = readBps;
                disk.writeBytesPerSec = writeBps;
                disk.readOpsPerSec    = readOps;
                disk.writeOpsPerSec   = writeOps;
                disk.utilizationPct   = diskTime;
                disk.avgQueueLength   = qLen;
                disk.avgLatencyMs     = latMs;
            }
        }
    }

    bool readValid=false, writeValid=false;
    snap.totalReadRate  = static_cast<float>(getDouble(readBytesCounter_, &readValid));
    snap.totalWriteRate = static_cast<float>(getDouble(writeBytesCounter_, &writeValid));
    snap.byteRatesValid = readValid && writeValid;
    snap.totalReadOps   = static_cast<float>(getDouble(readOpsCounter_));
    snap.totalWriteOps  = static_cast<float>(getDouble(writeOpsCounter_));
}

void WindowsDisk::update() {
    DiskSnapshot snap;
    queryDriveSpace(snap);
    queryIOCounters(snap);

    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(snap);
}

DiskSnapshot WindowsDisk::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

#endif // _WIN32
