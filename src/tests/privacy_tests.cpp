#include <gtest/gtest.h>
#include <limits>
#include "core/diagnostics/report_exporter.h"

namespace {
TEST(SharedReport, OnlyFixedCodesAndCoarseLoadBandsReachTheReport) {
    MetricData data;
    const std::string secret = "private-mark /home/alice [link](https://example.test/)\n"
                               "C:\\Users\\alice\\Desktop 203.0.113.9 2001:db8::1";
    data.timestampMs = 551783255;
    data.systemInfo.hostname = data.systemInfo.username = data.systemInfo.cpuModel = secret;
    data.systemInfo.osName = data.systemInfo.platform = data.systemInfo.systemVendor = secret;
    data.systemInfo.memoryModules.emplace_back().slot = secret;
    data.power.hasBattery = true;
    data.power.status = secret;
    data.cpu.totalUsage = 94.45f;
    data.memory.usagePercent = 77.75f;
    auto& disk = data.disk.disks.emplace_back();
    disk.device = disk.model = disk.fsType = secret;
    disk.utilizationPct = 23.12f;
    auto& gpu = data.gpu.gpus.emplace_back();
    gpu.name = gpu.vendor = secret;
    gpu.utilization = std::numeric_limits<float>::quiet_NaN();
    data.network.quality.targetHost = secret;
    data.network.quality.enabled = true;
    data.network.quality.samplesSent = 100;
    auto& nic = data.network.interfaces.emplace_back();
    nic.isUp = true;
    nic.name = nic.ipAddress = nic.ipv6Address = nic.macAddress = nic.gateway = secret;
    auto& process = data.process.processes.emplace_back();
    process.pid = 883425;
    process.name = process.user = process.path = process.cmdline = process.trustStatus = secret;
    auto& diag = data.diagnostics;
    diag.healthLabel = secret;
    auto& issue = diag.bottlenecks.emplace_back();
    issue.title = issue.explanation = issue.severity = issue.culpritProcess = secret;
    issue.category = "CPU";
    diag.leaks.emplace_back().processName = secret;
    diag.startupEntries.emplace_back().command = secret;
    auto& finding = diag.securityFindings.emplace_back();
    finding.category = "TempPath+Network";
    finding.severity = finding.processName = finding.path = finding.detail = secret;
    diag.securityFindings.push_back(finding);
    auto& incident = diag.incidents.emplace_back();
    incident.summary = incident.timestamp = incident.culpritProcess = secret;
    incident.triggerCategory = "Alert: " + secret;
    incident.frames.emplace_back().topCpuProc = secret;
    diag.incidents.emplace_back().triggerCategory = "CPU Spike";

    EXPECT_EQ(ReportExporter::buildMarkdownReport(data),
              "# Nerkuri issue report\n\n"
              "## Resource state\n\n"
              "- CPU load: 90-100%\n"
              "- Memory use: 70-<90%\n"
              "- Storage busy: <70%\n"
              "- GPU load: UNKNOWN\n\n"
              "## Issue codes\n\n"
              "- CPU\n- MEMORY_GROWTH\n- RISKY_PATH_CONNECTION\n\n"
              "## Latest incident trigger\n\nALERT\n");
    const auto raw = ReportExporter::buildMarkdownReport(data, false);
    EXPECT_NE(raw.find("PRIVATE"), std::string::npos);
    EXPECT_NE(raw.find(secret), std::string::npos);
}

TEST(SharedReport, ArbitraryCategoryAndTriggerStringsFailClosed) {
    MetricData data;
    const std::string sensitive = "CPU\noperator@example.test";
    data.diagnostics.bottlenecks.emplace_back().category = sensitive;
    data.diagnostics.securityFindings.emplace_back().category = sensitive;
    auto& trigger = data.diagnostics.incidents.emplace_back().triggerCategory;
    trigger = sensitive + " Spike";
    auto text = ReportExporter::buildMarkdownReport(data);
    EXPECT_EQ(text.find("operator"), std::string::npos);
    EXPECT_NE(text.find("- OTHER\n- SECURITY\n"), std::string::npos);
    EXPECT_TRUE(text.ends_with("OTHER\n"));
    trigger = "Manual";
    EXPECT_TRUE(ReportExporter::buildMarkdownReport(data).ends_with("MANUAL\n"));
    trigger = "Storage Spike";
    EXPECT_TRUE(ReportExporter::buildMarkdownReport(data).ends_with("STORAGE_SPIKE\n"));
}

} // namespace
