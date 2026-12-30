/**
 * @file security_auditor.h
 * @brief Lightweight zero-driver Security & Anomaly Sentinel (Windows, Linux, macOS).
 *
 * Performs cached offline code-signature / path-trust verification, compound
 * process+network anomaly detection (unsigned/temp binary with external socket,
 * wildcard listeners), and cross-OS startup persistence baseline diffing.
 */

#pragma once

#include "../metrics.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class SecurityAuditor {
public:
    SecurityAuditor();
    ~SecurityAuditor();

#ifdef _WIN32
    // Opt in before the GUI collector starts. One-shot callers stay synchronous.
    void startBackgroundVerification();
#endif

    /// @brief Load a previously saved startup persistence baseline from SQLite.
    void loadStartupBaseline(const std::vector<StartupEntry>& baseline);

    /// @brief Accept current startup entries as the new known-good baseline.
    std::vector<StartupEntry> acceptCurrentAsBaseline();

    /// @brief Audit processes, sockets, and (periodically) startup persistence.
    ///        Annotates `data.process.processes` with `trustStatus` & `signerName`
    ///        and populates `data.diagnostics.securityFindings` & `startupEntries`.
    void audit(MetricData& data);

    /// @brief Force an immediate startup persistence rescan.
    void rescanStartup();

private:
    struct TrustEntry {
        std::string status;
        std::string signer;
    };

    struct FileVersion {
        uint64_t volume, fileId, size;
        int64_t modified, changed;
        uint32_t mode;
        bool operator==(const FileVersion&) const = default;
    };
    struct CachedTrust {
        FileVersion version;
        TrustEntry result;
        std::chrono::steady_clock::time_point checked;
    };
    static constexpr size_t kMaxTrustEntries = 2048;
    static std::optional<FileVersion> fileVersion(const std::string& path);
    TrustEntry checkTrust(const std::string& path, int& remaining);
    void remember(const std::string& path, CachedTrust result);
    TrustEntry verifyBinaryTrust(const std::string& path) const;
    static bool isRiskyPath(const std::string& path);
    static bool isLoopbackOrPrivate(const std::string& ip);
    std::vector<StartupEntry> scanStartupEntries() const;

    mutable std::mutex mtx_;
    std::unordered_map<std::string, CachedTrust> trustCache_;
    std::set<std::string>                       baselineKeys_;
    bool                                        hasBaseline_ = false;
    std::vector<StartupEntry>                   cachedStartups_;
    std::chrono::steady_clock::time_point       lastStartupScan_;
#ifdef _WIN32
    struct Verifier;
    // Destroyed first so the thread joins before the cache and lock go away.
    std::unique_ptr<Verifier> verifier_;
#endif
};
