/**
 * @file security_auditor.cpp
 * @brief Cross-platform zero-driver binary trust, socket anomaly, and startup auditor.
 */

#include "security_auditor.h"
#include "../platform.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#if RM_PLATFORM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <condition_variable>
    #include <deque>
    #include <thread>
    #include <windows.h>
    #include <wintrust.h>
    #include <softpub.h>
    #include <mscat.h>
    #include <shlobj.h>
#elif RM_PLATFORM_LINUX
    #include <sys/stat.h>
    #include <unistd.h>
#elif RM_PLATFORM_MACOS
    #include <Security/Security.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string startupKey(const StartupEntry& e) {
    return e.location + "|" + e.name + "|" + e.command;
}

#if RM_PLATFORM_WINDOWS
std::wstring nativePath(const std::string& path) {
    const auto len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring result(static_cast<size_t>(len), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1,
                             result.data(), len)) return {};
    result.pop_back();
    return result;
}
#endif

} // namespace

#if RM_PLATFORM_WINDOWS
// The queue and cache share the audit mutex. Never hold it across signature
// verification or while waiting for a job. The front job stays in the queue
// while in progress so subsequent samples cannot enqueue it again.
struct SecurityAuditor::Verifier {
    struct Job {
        std::string path;
        FileVersion version;
    };
    // A socket may close before the signature check returns. Remember only
    // the process generation, file identity and exposure types, no addresses.
    struct Exposure {
        Job file;
        int pid;
        uint64_t start;
        std::string name;
        std::chrono::steady_clock::time_point when;
        bool outbound, listener;
    };
    std::vector<Exposure> exposures;
    std::deque<Job> jobs;
    std::condition_variable_any ready;
    std::jthread thread;

    bool pending(const std::string& path) const {
        return std::any_of(jobs.begin(), jobs.end(), [&](const Job& job) { return job.path == path; });
    }

    bool enqueue(const std::string& path, FileVersion version) {
        if (jobs.size() >= 32 || pending(path)) return false;
        jobs.push_back({path, version});
        if (jobs.size() == 1) ready.notify_one();
        return true;
    }

    void observe(const ProcessInfo& p, bool outbound, bool listener) {
        const auto version = fileVersion(p.path);
        if (!version) return;
        for (auto& e : exposures) {
            if (e.pid == p.pid && e.start == p.startTime && e.file.path == p.path &&
                e.file.version == *version) {
                e.outbound |= outbound;
                e.listener |= listener;
                return;
            }
        }
        // Give a transient connection a slot even if this sample already
        // queued its normal batch of eight. Both limits still apply.
        if (exposures.size() >= 128 || (!pending(p.path) && !enqueue(p.path, *version))) return;
        exposures.push_back({{p.path, *version}, p.pid, p.startTime, p.name,
                             std::chrono::steady_clock::now(), outbound, listener});
    }

    void resolve(const SecurityAuditor& owner, const ProcessSnapshot& processes,
                 std::vector<SecurityFinding>& findings) {
        std::erase_if(exposures, [&](const Exposure& e) {
            const auto age = std::chrono::steady_clock::now() - e.when;
            if (age >= std::chrono::minutes(5)) return true;
            if (pending(e.file.path)) return false;
            auto cached = owner.trustCache_.find(e.file.path);
            if (cached == owner.trustCache_.end() || cached->second.result.status != "Unsigned" ||
                cached->second.version != e.file.version || fileVersion(e.file.path) != e.file.version)
                return true;
            const bool sameProcess = std::any_of(processes.processes.begin(), processes.processes.end(),
                [&](const ProcessInfo& p) {
                    return p.pid == e.pid && p.startTime == e.start && p.path == e.file.path;
                });
            auto report = [&](const char* severity, const char* category, const char* description) {
                if (sameProcess && std::any_of(findings.begin(), findings.end(), [&](const auto& f) {
                        return f.pid == e.pid && f.category == category;
                    })) return; // already reported and scored as a live finding
                // No live PID action for past activity, even if the PID was reused.
                findings.push_back({severity, category, e.name, 0, e.file.path,
                    "Unsigned executable " + std::string(description) +
                    " during an earlier sample (then PID " + std::to_string(e.pid) + ")."});
            };
            if (e.outbound) report("High", "Unsigned+Network", "had an external connection");
            if (e.listener) report("Medium", "OpenListener", "listened on all interfaces");
            return true;
        });
    }

    explicit Verifier(SecurityAuditor& owner)
        : thread([this, &owner](std::stop_token stop) {
            std::unique_lock lock(owner.mtx_);
            while (ready.wait(lock, stop, [&] { return !jobs.empty(); }) && !stop.stop_requested()) {
                const Job& job = jobs.front(); // push_back preserves deque references
                lock.unlock();
                const auto started = std::chrono::steady_clock::now();
                std::optional<TrustEntry> result;
                try {
                    if (fileVersion(job.path) == job.version) {
                        result = owner.verifyBinaryTrust(job.path);
                        if (fileVersion(job.path) != job.version) result.reset();
                    }
                } catch (const std::exception&) {
                    // A failed check supplies no evidence of trust.
                    result.reset();
                }
                lock.lock();
                if (result)
                    owner.remember(job.path, {job.version, std::move(*result), started});
                jobs.pop_front();
            }
        }) {}
};

void SecurityAuditor::startBackgroundVerification() {
    if (!verifier_) verifier_ = std::make_unique<Verifier>(*this);
}
#endif

SecurityAuditor::~SecurityAuditor() = default;

SecurityAuditor::SecurityAuditor()
    : lastStartupScan_(std::chrono::steady_clock::now() - std::chrono::seconds(120))
{}

void SecurityAuditor::loadStartupBaseline(const std::vector<StartupEntry>& baseline) {
    std::lock_guard<std::mutex> lock(mtx_);
    baselineKeys_.clear();
    for (const auto& e : baseline) baselineKeys_.insert(startupKey(e));
    hasBaseline_ = !baselineKeys_.empty();
}

std::vector<StartupEntry> SecurityAuditor::acceptCurrentAsBaseline() {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cachedStartups_.empty()) cachedStartups_ = scanStartupEntries();
    baselineKeys_.clear();
    for (auto& e : cachedStartups_) {
        e.isNewSinceBaseline = false;
        baselineKeys_.insert(startupKey(e));
    }
    hasBaseline_ = true;
    return cachedStartups_;
}

void SecurityAuditor::rescanStartup() {
    std::lock_guard<std::mutex> lock(mtx_);
    lastStartupScan_ = std::chrono::steady_clock::now() - std::chrono::seconds(120);
}

bool SecurityAuditor::isRiskyPath(const std::string& path) {
    if (path.empty()) return false;
    std::string low = toLower(path);
    static const char* kSuspicious[] = {
        "\\appdata\\local\\temp\\", "\\windows\\temp\\", "\\users\\public\\",
        "\\downloads\\", "/tmp/", "/var/tmp/", "/dev/shm/", "/downloads/", "(deleted)"
    };
    for (const char* sub : kSuspicious) {
        if (low.find(sub) != std::string::npos) return true;
    }
    return false;
}

bool SecurityAuditor::isLoopbackOrPrivate(const std::string& ip) {
    if (ip.empty() || ip == "*" || ip == "0.0.0.0" || ip == "::" ||
        ip == "127.0.0.1" || ip == "::1") return true;
    if (ip.rfind("127.", 0) == 0 || ip.rfind("10.", 0) == 0 ||
        ip.rfind("192.168.", 0) == 0 || ip.rfind("169.254.", 0) == 0 ||
        ip.rfind("fe80:", 0) == 0 || ip.rfind("fc", 0) == 0 || ip.rfind("fd", 0) == 0) {
        return true;
    }
    if (ip.rfind("172.", 0) == 0) {
        int second = std::atoi(ip.c_str() + 4);
        if (second >= 16 && second <= 31) return true;
    }
    return false;
}

std::optional<SecurityAuditor::FileVersion> SecurityAuditor::fileVersion(const std::string& path) {
    if (path.empty() || path.find('\0') != std::string::npos) return {};
#if RM_PLATFORM_WINDOWS
    // Do not contact UNC hosts or mapped drives to classify a process.
    const auto native = nativePath(path);
    if (native.size() < 3 || native[1] != L':' || native[2] != L'\\' ||
        GetDriveTypeW(native.substr(0, 3).c_str()) != DRIVE_FIXED) return {};
    // One metadata query instead of opening and closing every executable on
    // every tick. Older systems and reparse points use the handle path below.
    // FileStatBasicByNameInfo (3) is newer than the minimum supported SDK.
    struct StatBasic {
        LARGE_INTEGER id, created, accessed, modified, changed, allocated, size;
        DWORD attributes, reparseTag, links, device, characteristics, reserved;
        LARGE_INTEGER volume;
        BYTE id128[16];
    };
    static_assert(sizeof(StatBasic) == 104);
    using Query = BOOL (WINAPI*)(PCWSTR, int, PVOID, ULONG);
    static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetFileInformationByName")));
    StatBasic stat{};
    if (query && query(native.c_str(), 3, &stat, sizeof(stat)) &&
        !(stat.attributes & FILE_ATTRIBUTE_REPARSE_POINT) && stat.id.QuadPart &&
        stat.volume.QuadPart && stat.changed.QuadPart) {
        if (stat.attributes & FILE_ATTRIBUTE_DIRECTORY) return {};
        return FileVersion{static_cast<uint64_t>(stat.volume.QuadPart),
                           static_cast<uint64_t>(stat.id.QuadPart), static_cast<uint64_t>(stat.size.QuadPart),
                           stat.modified.QuadPart, stat.changed.QuadPart, stat.attributes};
    }
    HANDLE file = CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    bool ok = GetFileInformationByHandle(file, &info) &&
              GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic));
    CloseHandle(file);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return FileVersion{info.dwVolumeSerialNumber,
                       (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow,
                       (uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow,
                       basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart, info.dwFileAttributes};
#else
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return {};
#if RM_PLATFORM_MACOS
    auto nanos = [](timespec value) { return value.tv_sec * 1000000000LL + value.tv_nsec; };
    const auto modified = nanos(info.st_mtimespec);
    const auto changed = nanos(info.st_ctimespec);
#else
    const auto modified = info.st_mtim.tv_sec;
    const auto changed = info.st_ctim.tv_sec;
#endif
    return FileVersion{static_cast<uint64_t>(info.st_dev), info.st_ino,
                       static_cast<uint64_t>(info.st_size), modified, changed, info.st_mode};
#endif
}

SecurityAuditor::TrustEntry SecurityAuditor::checkTrust(const std::string& path, int& remaining) {
    if (isRiskyPath(path)) return {"Temp/Risk", ""};
    const auto before = fileVersion(path);
    if (!before) {
        trustCache_.erase(path);
        return {"Unknown", ""};
    }
#if RM_PLATFORM_LINUX
    // Mode and location cannot prove provenance. stat() already supplies the
    // only evidence we use here, so changes to permission bits apply immediately.
    if (before->mode & S_IWOTH) return {"Temp/Risk", "World-Writable"};
    return {"Unverified", ""};
#else
    const auto now = std::chrono::steady_clock::now();
    auto it = trustCache_.find(path);
    if (it != trustCache_.end()) {
        if (it->second.version == *before && now - it->second.checked < std::chrono::minutes(5))
            return it->second.result;
        trustCache_.erase(it);
    }
    if (remaining == 0) return {"Pending", ""};
#if RM_PLATFORM_WINDOWS
    if (verifier_) {
        if (verifier_->enqueue(path, *before)) --remaining;
        return {"Pending", ""};
    }
#endif
    --remaining;
    auto result = verifyBinaryTrust(path);
    if (fileVersion(path) != before) return {"Unknown", ""};
    remember(path, {*before, result, now});
    return result;
#endif
}

void SecurityAuditor::remember(const std::string& path, CachedTrust result) {
    if (trustCache_.size() >= kMaxTrustEntries) {
        auto oldest = std::min_element(trustCache_.begin(), trustCache_.end(),
            [](const auto& a, const auto& b) { return a.second.checked < b.second.checked; });
        trustCache_.erase(oldest);
    }
    trustCache_.insert_or_assign(path, std::move(result));
}

#if !RM_PLATFORM_LINUX
SecurityAuditor::TrustEntry SecurityAuditor::verifyBinaryTrust(const std::string& path) const {

#if RM_PLATFORM_WINDOWS
    const auto wpath = nativePath(path);
    if (wpath.empty()) return {"Unknown", ""};

    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct      = sizeof(fileInfo);
    fileInfo.pcwszFilePath = wpath.c_str();

    WINTRUST_DATA wtData{};
    wtData.cbStruct            = sizeof(wtData);
    wtData.dwUIChoice          = WTD_UI_NONE;
    wtData.fdwRevocationChecks = WTD_REVOKE_NONE;
    wtData.dwUnionChoice       = WTD_CHOICE_FILE;
    wtData.pFile               = &fileInfo;
    wtData.dwStateAction       = WTD_STATEACTION_VERIFY;
    wtData.dwProvFlags         = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    auto verifyOffline = [&](WINTRUST_DATA data) {
        LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
        return status;
    };
    LONG status = verifyOffline(wtData);
    if (status == ERROR_SUCCESS) {
        return {"Verified", "Authenticode Signed"};
    }

    // Check Windows Catalog signature (core OS binaries in System32 are catalog-signed)
    HANDLE hFile = CreateFileW(wpath.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    bool catalogMember = false;
    bool trustedCatalog = false;
    if (hFile != INVALID_HANDLE_VALUE) {
        HCATADMIN hCatAdmin = nullptr;
        if (CryptCATAdminAcquireContext(&hCatAdmin, nullptr, 0)) {
            DWORD hashLen = 0;
            CryptCATAdminCalcHashFromFileHandle(hFile, &hashLen, nullptr, 0);
            if (hashLen > 0 && hashLen <= 128) {
                std::vector<BYTE> hash(hashLen);
                if (CryptCATAdminCalcHashFromFileHandle(hFile, &hashLen, hash.data(), 0)) {
                    HCATINFO hCatInfo = CryptCATAdminEnumCatalogFromHash(
                        hCatAdmin, hash.data(), hashLen, 0, nullptr);
                    if (hCatInfo) {
                        // Catalog membership alone does not verify its signature.
                        catalogMember = true;
                        CATALOG_INFO info{};
                        info.cbStruct = sizeof(info);
                        if (CryptCATCatalogInfoFromContext(hCatInfo, &info, 0)) {
                            constexpr wchar_t hex[] = L"0123456789ABCDEF";
                            std::wstring tag;
                            for (BYTE b : hash) {
                                tag += hex[b >> 4];
                                tag += hex[b & 15];
                            }
                            WINTRUST_CATALOG_INFO member{};
                            member.cbStruct = sizeof(member);
                            member.pcwszCatalogFilePath = info.wszCatalogFile;
                            member.pcwszMemberTag = tag.c_str();
                            member.pcwszMemberFilePath = wpath.c_str();
                            member.hMemberFile = hFile;
                            member.pbCalculatedFileHash = hash.data();
                            member.cbCalculatedFileHash = hashLen;
                            wtData.dwUnionChoice = WTD_CHOICE_CATALOG;
                            wtData.pCatalog = &member;
                            trustedCatalog = verifyOffline(wtData) == ERROR_SUCCESS;
                        }
                        CryptCATAdminReleaseCatalogContext(hCatAdmin, hCatInfo, 0);
                    }
                }
            }
            CryptCATAdminReleaseContext(hCatAdmin, 0);
        }
        CloseHandle(hFile);
    } else return {"Unknown", ""};
    if (trustedCatalog) return {"Verified", "Windows Catalog"};
    if (catalogMember || status != TRUST_E_NOSIGNATURE) return {"Unverified", ""};
    return {"Unsigned", ""};

#elif RM_PLATFORM_MACOS
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path.c_str()),
        static_cast<CFIndex>(path.size()), false);
    if (!url) return {"Unknown", ""};
    SecStaticCodeRef code = nullptr;
    OSStatus st = SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code);
    CFRelease(url);
    if (st == errSecSuccess && code) {
        // Static validity checks can perform network trust evaluation. Read
        // the signature marker only, without fetching a certificate chain.
        // A marker can also be ad hoc or stale and never establishes trust.
        CFDictionaryRef metadata = nullptr;
        st = SecCodeCopySigningInformation(code, kSecCSDefaultFlags, &metadata);
        CFRelease(code);
        if (metadata) {
            const bool marker = CFDictionaryContainsKey(metadata, kSecCodeInfoIdentifier);
            CFRelease(metadata);
            if (st == errSecSuccess) return {marker ? "Unverified" : "Unsigned", ""};
        }
    }
    return {"Unknown", ""};
#endif
}
#endif

std::vector<StartupEntry> SecurityAuditor::scanStartupEntries() const {
    std::vector<StartupEntry> out;

#if RM_PLATFORM_WINDOWS
    auto readRunKey = [&](HKEY root, const char* subkey, const char* locLabel) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExA(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) return;
        DWORD idx = 0;
        char valName[256];
        BYTE data[1024];
        for (;;) {
            DWORD nameLen = sizeof(valName);
            DWORD dataLen = sizeof(data) - 1;
            DWORD type    = 0;
            LONG rc = RegEnumValueA(hKey, idx++, valName, &nameLen, nullptr, &type, data, &dataLen);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
                data[dataLen] = '\0';
                StartupEntry e;
                e.location = locLabel;
                e.name.assign(valName, nameLen);
                e.command  = reinterpret_cast<const char*>(data);
                out.push_back(std::move(e));
            }
        }
        RegCloseKey(hKey);
    };

    readRunKey(HKEY_CURRENT_USER,  "Software\\Microsoft\\Windows\\CurrentVersion\\Run",     "HKCU\\Run");
    readRunKey(HKEY_CURRENT_USER,  "Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce", "HKCU\\RunOnce");
    readRunKey(HKEY_LOCAL_MACHINE, "Software\\Microsoft\\Windows\\CurrentVersion\\Run",     "HKLM\\Run");
    readRunKey(HKEY_LOCAL_MACHINE, "Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce", "HKLM\\RunOnce");

    // User Startup folder
    char startupPath[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_STARTUP, nullptr, 0, startupPath))) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(startupPath, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string fn = entry.path().filename().string();
            if (toLower(fn) == "desktop.ini") continue;
            out.push_back({"StartupFolder", fn, entry.path().string(), false});
        }
    }

#elif RM_PLATFORM_LINUX
    auto scanDir = [&](const std::string& dir, const char* loc) {
        std::error_code ec;
        if (!fs::exists(dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            std::string fn = entry.path().filename().string();
            if (fn.empty() || fn[0] == '.') continue;
            out.push_back({loc, fn, entry.path().string(), false});
            if (out.size() >= 150) break;
        }
    };
    scanDir("/etc/systemd/system", "systemd-sys");
    scanDir("/etc/cron.d",         "cron.d");
    if (const char* home = std::getenv("HOME")) {
        scanDir(std::string(home) + "/.config/autostart",    "autostart");
        scanDir(std::string(home) + "/.config/systemd/user", "systemd-user");
    }

#elif RM_PLATFORM_MACOS
    auto scanPlists = [&](const std::string& dir, const char* loc) {
        std::error_code ec;
        if (!fs::exists(dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            std::string fn = entry.path().filename().string();
            if (fn.size() > 6 && fn.compare(fn.size() - 6, 6, ".plist") == 0) {
                out.push_back({loc, fn, entry.path().string(), false});
            }
        }
    };
    scanPlists("/Library/LaunchAgents",  "LaunchAgents");
    scanPlists("/Library/LaunchDaemons", "LaunchDaemons");
    if (const char* home = std::getenv("HOME")) {
        scanPlists(std::string(home) + "/Library/LaunchAgents", "UserLaunchAgents");
    }
#endif

    return out;
}

void SecurityAuditor::audit(MetricData& data) {
    std::lock_guard<std::mutex> lock(mtx_);

    // Bound expensive signature checks and stat each distinct path once per tick.
    int remaining = 8;
    std::unordered_map<std::string, TrustEntry> current;
    for (auto& p : data.process.processes) {
        p.signerName.clear();
        if (p.pid <= 4) {
            p.trustStatus = "System";
            continue;
        }
        if (p.path.empty()) {
            p.trustStatus = p.isProtected ? "System" : "Unknown";
            continue;
        }
        auto [it, inserted] = current.try_emplace(p.path);
        if (inserted) it->second = checkTrust(p.path, remaining);
        p.trustStatus = it->second.status;
        p.signerName  = it->second.signer;
    }

    // 2. Build map of active external outbound & wildcard-listening PIDs
    std::unordered_map<int, std::string> externalConnsByPid;
    std::unordered_map<int, uint16_t>    wildcardListenPortByPid;

    // A PID can be recycled between the socket and process snapshots.
    // Index only owners for which the network source supplied a generation.
    std::unordered_map<int, uint64_t> owners;
    for (const auto& c : data.network.connections)
        if (c.pid > 4 && c.startTime) owners.try_emplace(c.pid, 0);
    if (!owners.empty()) {
        for (const auto& p : data.process.processes) {
            auto owner = owners.find(p.pid);
            if (owner != owners.end()) owner->second = p.startTime;
        }
    }
    for (const auto& c : data.network.connections) {
        if (c.pid <= 4) continue;
        if (c.startTime) {
            const auto generation = owners.at(c.pid);
            if (generation && generation != c.startTime) continue;
        }
        if (c.state == "ESTABLISHED" && !isLoopbackOrPrivate(c.remoteAddr)) {
            if (externalConnsByPid.find(c.pid) == externalConnsByPid.end()) {
                externalConnsByPid[c.pid] = c.remoteAddr + ":" + std::to_string(c.remotePort);
            }
        } else if (c.state == "LISTEN" && (c.localAddr == "0.0.0.0" || c.localAddr == "::")) {
            if (wildcardListenPortByPid.find(c.pid) == wildcardListenPortByPid.end()) {
                wildcardListenPortByPid[c.pid] = c.localPort;
            }
        }
    }

    // 3. Correlate compound threats
    std::vector<SecurityFinding> findings;
    for (const auto& p : data.process.processes) {
        if (p.pid <= 4) continue;
        bool hasExternal = (externalConnsByPid.find(p.pid) != externalConnsByPid.end());
        bool isTemp      = (p.trustStatus == "Temp/Risk");
        bool isUnsigned  = (p.trustStatus == "Unsigned");

        if ((isTemp || isUnsigned) && hasExternal) {
            SecurityFinding sf;
            sf.severity    = "High";
            sf.category    = isTemp ? "TempPath+Network" : "Unsigned+Network";
            sf.processName = p.name;
            sf.pid         = p.pid;
            sf.path        = p.path;
            sf.detail      = (isTemp ? "Binary in temporary/writable directory" : "Unsigned executable") +
                             std::string(" has active external connection to ") + externalConnsByPid[p.pid];
            findings.push_back(std::move(sf));
        } else if (isTemp) {
            SecurityFinding sf;
            sf.severity    = "Medium";
            sf.category    = "TempPath";
            sf.processName = p.name;
            sf.pid         = p.pid;
            sf.path        = p.path;
            sf.detail      = "Executable is running from a temporary, Downloads, or world-writable path.";
            findings.push_back(std::move(sf));
        }

        auto lit = wildcardListenPortByPid.find(p.pid);
#if RM_PLATFORM_WINDOWS
        if (verifier_ && p.trustStatus == "Pending" && (hasExternal || lit != wildcardListenPortByPid.end()))
            verifier_->observe(p, hasExternal, lit != wildcardListenPortByPid.end());
#endif
        if (lit != wildcardListenPortByPid.end() && isUnsigned) {
            SecurityFinding sf;
            sf.severity    = "Medium";
            sf.category    = "OpenListener";
            sf.processName = p.name;
            sf.pid         = p.pid;
            sf.path        = p.path;
            sf.detail      = "Unsigned process listening on all network interfaces (port " +
                             std::to_string(lit->second) + ").";
            findings.push_back(std::move(sf));
        }
    }

#if RM_PLATFORM_WINDOWS
    if (verifier_) verifier_->resolve(*this, data.process, findings);
#endif

    // 4. Periodic startup persistence scan & baseline diff (every 30 seconds)
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::seconds>(now - lastStartupScan_).count() >= 30) {
        cachedStartups_ = scanStartupEntries();
        lastStartupScan_ = now;
        for (auto& e : cachedStartups_) {
            if (hasBaseline_) {
                e.isNewSinceBaseline = (baselineKeys_.find(startupKey(e)) == baselineKeys_.end());
            } else {
                e.isNewSinceBaseline = false;
            }
        }
    }

    for (const auto& e : cachedStartups_) {
        if (e.isNewSinceBaseline) {
            SecurityFinding sf;
            sf.severity    = "High";
            sf.category    = "NewPersistence";
            sf.processName = e.name;
            sf.path        = e.command;
            sf.detail      = "New startup entry added in " + e.location + " since saved baseline.";
            findings.push_back(std::move(sf));
        }
    }

    data.diagnostics.securityFindings = std::move(findings);
    data.diagnostics.startupEntries   = cachedStartups_;
}
