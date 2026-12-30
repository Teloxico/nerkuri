/**
 * @file report_exporter.h
 * @brief Shareable issue reports and explicitly requested private diagnostics.
 */

#pragma once

#include "../metrics.h"
#include <string>

class ReportExporter {
public:
    /// @brief Only coarse load bands and fixed issue/trigger codes are shared.
    ///        Passing false includes identifying details for private use.
    static std::string buildMarkdownReport(const MetricData& data, bool anonymize = true);

    /// @brief Write a new issue report or PRIVATE diagnostic file in @p directory.
    /// @return Full path written on success, or empty string on error.
    static std::string exportDiagnosticBundle(const MetricData& data,
                                              const std::string& directory = ".",
                                              bool anonymize = true);
};
