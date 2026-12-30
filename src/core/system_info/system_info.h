/**
 * @file system_info.h
 * @brief Complete static and dynamic hardware/OS inventory across Windows, Linux, and macOS.
 */

#pragma once

#include "../metrics.h"
#include <mutex>
#include <string>

class SystemInfo {
public:
    SystemInfo();

    /// @brief Refresh dynamic fields (uptime).
    void update();

    /// @brief Optionally update primary GPU model name once GPU module detects it.
    void setGpuModel(const std::string& model);

    /// @brief Thread-safe copy of the system inventory snapshot.
    SystemInfoSnapshot snapshot() const;

private:
    mutable std::mutex mtx_;
    SystemInfoSnapshot data_;

    void queryStatic();
    void queryDynamic();
};
