#include "app.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using namespace ImGui;

enum NetworkView { ByProcess, Sockets, Adapters, Totals, ConnectionTest };
constexpr const char* views[] = {"By process", "All sockets", "Adapters", "Totals", "Connection test"};
constexpr const char* protocols[] = {"All protocols", "TCP", "TCP6", "UDP", "UDP6"};
constexpr const char* states[] = {"All states", "Established", "Listening"};

float em(float n) { return n * GetFontSize(); }

// Let each control wrap independently as the user enlarges text.
void beside(float itemWidth) {
    const float right = GetCursorScreenPos().x + GetContentRegionAvail().x;
    if (GetItemRectMax().x + GetStyle().ItemSpacing.x + itemWidth <= right) SameLine();
}

void besideButton(const char* text) {
    beside(CalcTextSize(text).x + 2 * GetStyle().FramePadding.x);
}

void note(const char* text) {
    PushStyleColor(ImGuiCol_Text, Theme::TextSecondary());
    TextWrapped("%s", text);
    PopStyleColor();
}

const char* coverage(const std::string& status) {
    if (status == "disabled") return "Rates off";
    if (status == "warming") return "Waiting for rates";
    if (status == "observed") return "Measured";
    if (status == "partial") return "Partial coverage";
    if (status == "cached") return "Cached rates";
    if (status == "cached_partial") return "Partial, cached rates";
    if (status == "denied") return "Access denied";
    if (status == "unsupported") return "Rates unsupported";
    return "Rates unavailable";
}

const char* rate(double value, char (&buf)[32]) {
    if (!std::isfinite(value) || value < 0) return "-";
    if (value > 0 && value < 0.05) return "<0.1 B/s";
    return Theme::FormatRate(static_cast<float>(value), buf, sizeof(buf));
}

void number(const char* text) {
    TableNextColumn();
    SetCursorPosX(GetCursorPosX() + std::max(0.f, GetContentRegionAvail().x - CalcTextSize(text).x));
    if (std::strcmp(text, "-") == 0) TextDisabled("-");
    else TextUnformatted(text);
}

// Align the heading over the last digit of each numeric column.
void listHeaders(int firstNumber) {
    TableNextRow(ImGuiTableRowFlags_Headers);
    for (int col=0;col<TableGetColumnCount();++col) {
        TableNextColumn();
        const char* title=TableGetColumnName(col);
        if(col>=firstNumber)
            SetCursorPosX(GetCursorPosX()+std::max(0.f,GetContentRegionAvail().x-CalcTextSize(title).x));
        TextUnformatted(title);
    }
}

void countCell(int count) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%d", count);
    number(buf);
}

std::string endpoint(const std::string& ip, uint16_t port) {
    if (ip.empty() || ip == "*") return "-";
    if (!port) return ip;
    const auto host = ip.find(':') == std::string::npos ? ip : "[" + ip + "]";
    return host + ":" + std::to_string(port);
}

std::string peer(const TcpConnection& c) {
    if (c.state == "LISTEN") return "Listening";
    if (!c.remotePort || c.remoteAddr.empty() || c.remoteAddr == "*") return "No remote peer";
    return endpoint(c.remoteAddr, c.remotePort);
}

void drawCellText(ImVec2 pos, float right, const char* text, const ImVec2& size, bool endpointCell) {
    auto* draw=GetWindowDrawList();
    const char* suffix=endpointCell && *text=='[' && size.x>right-pos.x?std::strstr(text,"]:"):nullptr;
    const float port=suffix?CalcTextSize(suffix).x:0.f;
    const float edge=std::max(pos.x,right-port);
    RenderTextEllipsis(draw,pos,{edge,pos.y+GetFontSize()},edge,edge,text,
                       suffix?suffix:text+std::strlen(text),suffix?nullptr:&size);
    if(suffix && port<right-pos.x) draw->AddText({edge,pos.y},GetColorU32(ImGuiCol_Text),suffix);
}

// A single keyboard target spans the row. Keep the ID independent from names,
// including names with ImGui's "##" marker. The detail view wraps the full text.
bool row(const char* label, const char* suffix, const char* second = nullptr, bool endpointCell=false) {
    TableNextRow();
    TableNextColumn();
    const auto p = GetCursorScreenPos();
    const float end = p.x + GetContentRegionAvail().x;
    const bool pressed = Selectable("##inspect", false, ImGuiSelectableFlags_SpanAllColumns,
                                    {0, em(second ? 2.35f : 1.f)});
    const float suffixX = end - CalcTextSize(suffix).x;
    const float clip = std::max(p.x, suffixX - (suffix[0] ? em(.5f) : 0.f));
    auto* dl = GetWindowDrawList();
    const ImVec2 size = CalcTextSize(label);
    drawCellText(p,clip,label,size,endpointCell);
    const auto quiet = GetColorU32(Theme::TextSecondary());
    if (suffix[0]) dl->AddText({suffixX, p.y}, quiet, suffix);
    if (second) dl->AddText({p.x, p.y + em(1.35f)}, quiet, second);
    if (size.x > clip - p.x && (IsItemFocused() || IsItemHovered(ImGuiHoveredFlags_DelayNormal)) && BeginTooltip()) {
        PushTextWrapPos(std::min(em(36), GetIO().DisplaySize.x - em(2)));
        TextUnformatted(label);
        PopTextWrapPos();
        EndTooltip();
    }
    return pressed;
}

void setupRates(const char* outbound) {
    TableSetupColumn(outbound, ImGuiTableColumnFlags_WidthFixed, em(7));
    TableSetupColumn("Received", ImGuiTableColumnFlags_WidthFixed, em(7));
}

void rateSummary(char (&buf)[100], double sent, double received, bool ack) {
    char a[32], b[32];
    if (sent < 0 && received < 0) std::snprintf(buf, sizeof(buf), "Socket only");
    else std::snprintf(buf, sizeof(buf), "%s %s    In %s", ack ? "ACK" : "Out", rate(sent,a), rate(received,b));
}

constexpr ImGuiTableFlags listFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_NoSavedSettings | ImGuiTableFlags_SizingStretchProp;

ImVec2 listArea(bool compact) {
    // For very large type, allow the page itself to scroll to the table.
    return {0, std::max(em(compact?2.35f:2.f)+(compact?2:4)*GetStyle().CellPadding.y+2, GetContentRegionAvail().y)};
}

const NetworkOwner* ownerTable(const std::vector<const NetworkOwner*>& rows, bool ack, bool showRates) {
    const float w = GetContentRegionAvail().x;
    const bool compact = w < em(34), counts = !showRates || w >= em(51);
    const int columns = compact ? 1 : 2 + (showRates ? 2 : 0) + (counts ? 3 : 0);
    if (!BeginTable("##owners", columns, listFlags, listArea(compact))) return nullptr;
    TableSetupScrollFreeze(0, compact?0:1);
    TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, 1.f);
    if (!compact) {
        TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, em(5.5f));
        if (showRates) setupRates(ack ? "ACKed" : "Sent");
        if (counts) {
            TableSetupColumn("TCP", ImGuiTableColumnFlags_WidthFixed, em(3.5f));
            TableSetupColumn("UDP", ImGuiTableColumnFlags_WidthFixed, em(3.5f));
            TableSetupColumn("Established", ImGuiTableColumnFlags_WidthFixed, em(6.5f));
        }
    }
    if(!compact) listHeaders(1);
    const NetworkOwner* picked = nullptr;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& o = *rows[i];
            char pid[24], summary[100], a[32], b[32];
            std::snprintf(pid, sizeof(pid), "PID %d", o.pid);
            if (compact) {
                if (showRates) rateSummary(summary, o.sent, o.received, ack);
                else std::snprintf(summary, sizeof(summary), "%d TCP     %d UDP", o.tcp, o.udp);
            }
            PushID(o.pid);
            const auto* start = reinterpret_cast<const char*>(&o.start);
            PushID(start, start + sizeof(o.start));
            if (row(o.name.empty() ? "Unknown" : o.name.c_str(), compact ? pid : "", compact ? summary : nullptr))
                picked = &o;
            PopID();
            PopID();
            if (!compact) {
                countCell(o.pid);
                if (showRates) {
                    number(rate(o.sent, a));
                    number(rate(o.received, b));
                }
                if (counts) { countCell(o.tcp); countCell(o.udp); countCell(o.established); }
            }
        }
    }
    EndTable();
    return picked;
}

void socketDetails(const TcpConnection& c) {
    const auto display = GetIO().DisplaySize;
    SetNextWindowSize({std::min(em(32), display.x - em(2)), 0});
    SetNextWindowSizeConstraints({0,0}, {display.x, display.y - em(2)});
    if (!BeginPopup("##socket")) return;
    TextWrapped("%s    %s", c.protocol.c_str(), c.state.c_str());
    TextWrapped("Remote   %s", peer(c).c_str());
    TextWrapped("Local   %s", endpoint(c.localAddr, c.localPort).c_str());
    if (c.pid > 0) TextWrapped("%s    PID %d", c.processName.c_str(), c.pid);
    else TextWrapped("Owner   %s", c.processName.empty() ? "Unavailable" : c.processName.c_str());
    if (c.pid > 0 && !c.startTime) note("PID only. The process start time is unavailable.");
    Separator();
    char a[32], b[32];
    TextWrapped("ACKed   %s     Received   %s", rate(c.ackedBytesPerSec,a), rate(c.receivedBytesPerSec,b));
    if (c.hasTcpBytes) {
        TextWrapped("Total ACKed   %s", Theme::FormatBytes(c.bytesAcked,a,sizeof(a)));
        TextWrapped("Total received   %s", Theme::FormatBytes(c.bytesReceived,b,sizeof(b)));
    }
    if (c.rttMs >= 0) Text("Round trip   %.2f ms", c.rttMs);
    if (c.totalRetrans >= 0) Text("Retransmits   %lld", static_cast<long long>(c.totalRetrans));
    if (Button("Close")) CloseCurrentPopup();
    EndPopup();
}

// Keep the port readable when a full IPv6 endpoint exceeds the cell. A
// clipped process name or address remains available from the row details.
void socketCell(const std::string& value, bool endpointCell=false) {
    TableNextColumn();
    const char* text=value.empty()?"-":value.c_str();
    const ImVec2 pos=GetCursorScreenPos(), size=CalcTextSize(text);
    const float available=GetContentRegionAvail().x;
    if(size.x<=available) {
        TextUnformatted(text);
        return;
    }
    const ImVec2 limit{pos.x+available,pos.y+GetFontSize()};
    drawCellText(pos,limit.x,text,size,endpointCell);
    Dummy({available,GetFontSize()});
    if(IsWindowHovered() && IsMouseHoveringRect(pos,limit) && BeginTooltip()) {
        PushTextWrapPos(std::min(em(36),GetIO().DisplaySize.x-em(2)));
        TextUnformatted(text);
        PopTextWrapPos();
        EndTooltip();
    }
}

void socketTable(const std::vector<const TcpConnection*>& rows, bool drilled, bool showRates) {
    const float w = GetContentRegionAvail().x;
    const bool compact = w < em(showRates ? 37 : 31);
    const bool owner = !drilled && w >= em(showRates ? 50 : 32);
    const bool local = w >= em((showRates ? 67 : 48) - (drilled ? 15 : 0));
    const int columns = compact ? 1 : 2 + (showRates ? 2 : 0) + int(owner) + int(local);
    if (!BeginTable(drilled ? "##peers" : "##sockets", columns,
                    listFlags, listArea(compact))) return;
    TableSetupScrollFreeze(0, compact?0:1);
    // The peer row is drawn manually. Its label contributes no intrinsic
    // text width, so automatic stretch would give nearly all space to Local.
    TableSetupColumn("Remote peer", ImGuiTableColumnFlags_WidthStretch, 1.18f);
    if (!compact) {
        if (owner) TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, .6f);
        if (local) TableSetupColumn("Local address", ImGuiTableColumnFlags_WidthStretch, 1.f);
        TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, em(8));
        if (showRates) setupRates("ACKed");
    }
    if(!compact) listHeaders(2+int(owner)+int(local));
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& c = *rows[i];
            const auto remote = peer(c);
            const auto source = endpoint(c.localAddr, c.localPort);
            char summary[100], a[32], b[32];
            if (compact) {
                if (showRates) rateSummary(summary, c.ackedBytesPerSec, c.receivedBytesPerSec, true);
                else if (!drilled && c.pid > 0)
                    std::snprintf(summary, sizeof(summary), "%s    PID %d", c.state.c_str(), c.pid);
                else std::snprintf(summary, sizeof(summary), "%s", c.state.c_str());
            }
            // End an open popup if the socket disappears or its identity changes.
            PushID(i);
            PushID(c.pid);
            const auto* start = reinterpret_cast<const char*>(&c.startTime);
            PushID(start, start + sizeof(c.startTime));
            PushID(c.protocol.c_str());
            PushID(source.c_str());
            PushID(remote.c_str());
            if (row(remote.c_str(), c.protocol.c_str(), compact ? summary : nullptr,true)) OpenPopup("##socket");
            socketDetails(c);
            if (!compact) {
                if (owner) socketCell(c.processName);
                if (local) socketCell(source,true);
                socketCell(c.state);
                if (showRates) {
                    number(rate(c.ackedBytesPerSec,a));
                    number(rate(c.receivedBytesPerSec,b));
                }
            }
            for (int k = 0; k < 6; ++k) PopID();
        }
    }
    EndTable();
}

void adapters(const NetworkSnapshot& n, bool& physicalOnly, bool ratesReady, bool paused) {
    Checkbox("Physical adapters only", &physicalOnly);
    int visible = 0;
    for (const auto& iface : n.interfaces) {
        if (physicalOnly && !iface.isPhysical) continue;
        PushID(visible++);
        const auto flags = ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen;
        const bool open = TreeNodeEx("##adapter", flags, "%s   %s", iface.isUp ? "Up" : "Down", iface.name.c_str());
        char a[32], b[32];
        if (iface.hasCounters && ratesReady)
            TextWrapped("Sent   %s      Received   %s", rate(iface.uploadRate,a), rate(iface.downloadRate,b));
        else note(iface.hasCounters ? "Waiting for rates" : "Counters unavailable");
        if (open) {
            TextWrapped("%s    %s", iface.name.c_str(), iface.type.c_str());
            if (iface.linkSpeedMbps > 0) Text("Link   %.0f Mbps", iface.linkSpeedMbps);
            if (n.adapterDetailsDeferred) {
                note(paused ? "Resume monitoring to read adapter addresses." : "Reading adapter addresses...");
            } else {
                TextWrapped("IPv4   %s", iface.ipAddress.empty() ? "-" : iface.ipAddress.c_str());
                if (!iface.ipv6Address.empty()) TextWrapped("IPv6   %s", iface.ipv6Address.c_str());
                TextWrapped("MAC   %s", iface.macAddress.empty() ? "-" : iface.macAddress.c_str());
                TextWrapped("Gateway   %s", iface.gateway.empty() ? "-" : iface.gateway.c_str());
                TextWrapped("DNS   %s", iface.dnsServers.empty() ? "-" : iface.dnsServers.c_str());
            }
            if (iface.hasCounters) {
                TextWrapped("Errors   %llu      Drops   %llu",
                            static_cast<unsigned long long>(iface.errorsIn + iface.errorsOut),
                            static_cast<unsigned long long>(iface.dropsIn + iface.dropsOut));
            }
        }
        Separator();
        PopID();
    }
    if (!visible) note(physicalOnly ? "No physical adapters to show." : "No adapters reported.");
}

void totals(const NetworkSnapshot& n, bool ratesReady) {
    const bool physical = std::any_of(n.interfaces.begin(), n.interfaces.end(),
        [](const auto& item) { return item.isUp && item.isPhysical; });
    const bool known = std::any_of(n.interfaces.begin(), n.interfaces.end(),
        [physical](const auto& item) { return item.hasCounters && (physical ? item.isPhysical : item.isUp); });
    char a[32], b[32];
    if (known) {
        note(physical ? "Physical adapter totals" : "Active adapter totals");
        if (ratesReady) {
            TextWrapped("Send   %s      Receive   %s", rate(n.totalUploadRate,a), rate(n.totalDownloadRate,b));
            TextWrapped("Peak send   %s      Peak receive   %s", rate(n.highestUpload,a), rate(n.highestDownload,b));
        } else note("Waiting for rates");
        TextWrapped("Sent   %s      Received   %s", Theme::FormatBytes(n.totalBytesSent,a,sizeof(a)),
                    Theme::FormatBytes(n.totalBytesRecv,b,sizeof(b)));
    } else note("Adapter counters unavailable.");
    Separator();
    TextWrapped("%d active adapters     %d established TCP     %d listening",
                n.activeInterfaces, n.establishedCount, n.listeningCount);
    TextWrapped("Most established connections   %s", n.topProcess.empty() ? "-" : n.topProcess.c_str());
    TextWrapped("TCP sockets with byte counters   %d", n.tcpInfoCount);
    note("Host and process totals can differ. Shared sockets, proxies and short connections can limit attribution.");
}
} // namespace

void App::renderNetworkTab() {
    using namespace ImGui;
    const auto& n = uiData_.network;
    const float width = GetContentRegionAvail().x;
    const bool ack = n.trafficKind == "tcp_ack";
    const bool activeTest = netProbe_.isEnabled();
    char sample[48]="";
    if(uiData_.timestampMs>0) {
        const auto seconds=static_cast<int>(uiData_.timestampMs/1000%86400);
        std::snprintf(sample,sizeof(sample),"Snapshot %02d:%02d:%02d UTC",seconds/3600,seconds/60%60,seconds%60);
    }
    const bool drill = networkPage_ == ByProcess && ownerPid_ > 0;
    if (drill) {
        if (Button("Back to processes") ||
            (!IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && !GetIO().WantTextInput &&
             IsKeyPressed(ImGuiKey_Escape, false))) {
            ownerPid_ = -1;
            ownerStart_ = 0;
            SetScrollY(0);
            return;
        }
    } else {
        float selector=std::min(width,em(11.5f));
        if(networkPage_==ByProcess && !activeTest) {
            const float action=CalcTextSize(networkActiveOnly_?"Active only":"View").x
                +2*GetStyle().FramePadding.x+GetStyle().ItemSpacing.x;
            if(width-action>em(7)) selector=std::min(selector,std::floor(width-action-1));
        }
        SetNextItemWidth(selector);
        if (Combo("##network-view", &networkPage_, views, IM_ARRAYSIZE(views))) SetScrollY(0);
    }
    if (activeTest && networkPage_ != ConnectionTest) {
        besideButton("Test running");
        PushStyleColor(ImGuiCol_Text, Theme::AccentOrange);
        if (Button("Test running")) {
            ownerPid_ = -1;
            ownerStart_ = 0;
            networkPage_ = ConnectionTest;
            SetScrollY(0);
        }
        PopStyleColor();
    }
    if (networkPage_ == Adapters) {
        if (width >= em(28) && !activeTest) SameLine();
        adapters(n, physicalNicOnly_, lastConsumedSeq_ > 1, paused_.load());
        return;
    }
    if (networkPage_ == Totals) {
        renderTrafficHistory();
        totals(n, lastConsumedSeq_ > 1);
        return;
    }
    if (networkPage_ == ConnectionTest) {
        note("Tests TCP port 443, then 53 if needed, and checks your gateway when available. "
             "The target can see your source IP and when you connect.");
        SetNextItemWidth(std::min(width, em(13)));
        if (InputTextWithHint("##target", "IPv4 address", probeTargetIp_, sizeof(probeTargetIp_)))
            invalidProbeTarget_ = false;
        besideButton("Apply target");
        if (Button("Apply target")) invalidProbeTarget_ = !netProbe_.setTargetHost(probeTargetIp_);
        besideButton("Start test");
        BeginDisabled(paused_.load() && !activeTest);
        if (Button(activeTest ? "Stop test" : "Start test")) {
            if (activeTest) netProbe_.setEnabled(false);
            else {
                invalidProbeTarget_ = !netProbe_.setTargetHost(probeTargetIp_);
                if (!invalidProbeTarget_) netProbe_.setEnabled(true);
            }
        }
        EndDisabled();
        if (invalidProbeTarget_) {
            PushStyleColor(ImGuiCol_Text, Theme::AccentOrange);
            TextWrapped("Invalid IPv4 address. Target unchanged.");
            PopStyleColor();
        }
        const auto q = netProbe_.snapshot();
        if (!q.enabled) {
            note(paused_.load() ? "Resume monitoring before starting a test." : "Test off.");
            return;
        }
        TextWrapped("Testing   %s", q.targetHost.c_str());
        if (!q.samplesSent) { note("Waiting for the first result."); return; }
        if (q.rttMs >= 0) Text("Connect   %.1f ms", q.rttMs);
        else TextUnformatted("Connection failed");
        if (q.gatewayRttMs >= 0) Text("Gateway   %.1f ms", q.gatewayRttMs);
        else note("Gateway unavailable");
        if (q.samplesSent - q.samplesLost >= 2) Text("Jitter   %.1f ms", q.jitterMs);
        TextWrapped("Failed attempts   %.1f%% over the last %d", q.packetLossPct, std::min(q.samplesSent,30));
        if (q.session == lastProbeSession_ && !hNetRtt_.Empty() &&
            ImPlot::BeginPlot("##connect", {-1,em(8)}, ImPlotFlags_NoTitle | ImPlotFlags_NoLegend | ImPlotFlags_NoInputs)) {
            const float from = std::max(0.f, elapsedSec_ - plotWindowSec_);
            ImPlot::SetupAxes(nullptr, "ms", ImPlotAxisFlags_NoTickLabels, ImPlotAxisFlags_LockMin);
            ImPlot::SetupAxisLimits(ImAxis_X1, from, std::max(10.f,elapsedSec_), ImGuiCond_Always);
            ImPlot::SetupAxisLimits(ImAxis_Y1, 0, std::max(25.f,hNetRtt_.MaxYInWindow(from))*1.2, ImGuiCond_Always);
            plotLine("Connect", hNetRtt_, Theme::AccentOrange);
            ImPlot::EndPlot();
        }
        return;
    }

    // Sorting belongs to this view. The history writer uses its own snapshot.
    if (networkPage_ == ByProcess && networkOwnersSeq_ != lastConsumedSeq_) {
        networkOwners_ = networkOwners(uiData_.network);
        networkOwnersSeq_ = lastConsumedSeq_;
    }
    if (networkPage_ == ByProcess && !drill) {
        bool requested = trafficEnabled_.load();
        const char* viewLabel=networkActiveOnly_ ? "Active only" : "View";
        besideButton(viewLabel);
        if(Button(viewLabel)) OpenPopup("##traffic-options");
        if(BeginPopup("##traffic-options")) {
            if (!plan_.traffic && MenuItem("Measure process rates",nullptr,&requested))
                trafficEnabled_.store(requested);
            if(requested) {
                Separator();
                TextDisabled("Order by");
                const char* sortKeys[]={"Total traffic",ack?"TCP acknowledged":"Sent","Received","Established TCP"};
                for(int i=0;i<IM_ARRAYSIZE(sortKeys);++i)
                    if(MenuItem(sortKeys[i],nullptr,networkOrder_==i)) networkOrder_=i;
                Separator();
                MenuItem("Active transfers only",nullptr,&networkActiveOnly_);
            }
            if(MenuItem("Network settings")) {settingsPage_=3; requestedTab_=13;}
            EndPopup();
        }
        if (!requested) {
            networkActiveOnly_ = false;
            if(width>=em(34) && !activeTest) {
                SameLine();
                AlignTextToFramePadding();
                TextDisabled("Per-process rates off");
                if(IsItemHovered()) SetTooltip("Choose View to request per-process rates.");
            }
        }
        if (width >= em(30) && GetContentRegionAvail().y >= em(19))
            renderTrafficHistory();

        int missing = 0;
        std::vector<const NetworkOwner*> rows;
        rows.reserve(networkOwners_.size());
        for (const auto& o : networkOwners_) {
            if (o.sent < 0 || o.received < 0) ++missing;
            if (!networkActiveOnly_ || o.sent > 0 || o.received > 0) rows.push_back(&o);
        }
        // The collector already ranks total traffic. Additional sorts only need pointers.
        if (networkOrder_ != 0 && requested) {
            const auto key = [&](const NetworkOwner& o) -> double {
                return networkOrder_ == 1 ? o.sent : networkOrder_ == 2 ? o.received : o.established;
            };
            std::sort(rows.begin(), rows.end(), [&](const auto* a, const auto* b) {
                return key(*a) != key(*b) ? key(*a) > key(*b) : a->pid < b->pid;
            });
        }
        const char* state = requested && n.trafficStatus == "disabled" ? "Awaiting sample" : coverage(n.trafficStatus);
        char info[224];
        if (!requested && n.trafficStatus == "disabled") {
            if (lastConsumedSeq_) {
                std::snprintf(info, sizeof(info), "%zu sockets     %d established     %d listening",
                              n.connections.size(), n.establishedCount, n.listeningCount);
                note(info);
            }
        } else if(width<em(31)) {
            std::snprintf(info,sizeof(info),"%s    %zu / %zu measured",state,networkOwners_.size()-missing,networkOwners_.size());
            if(width<em(17) && CalcTextSize(info).x>width)
                std::snprintf(info,sizeof(info),"%s    %zu / %zu",state,networkOwners_.size()-missing,networkOwners_.size());
            note(info);
        } else {
            std::snprintf(info, sizeof(info), "%s    %s    %zu of %zu measured    %s%s",
                          ack ? "TCP acknowledgments" : "Process bytes", state,
                          networkOwners_.size() - missing, networkOwners_.size(), sample,
                          missing && !networkActiveOnly_ ? "    - means unavailable" : "");
            note(info);
        }
        if(width<em(31) && IsItemHovered() && sample[0]) SetTooltip("%s",sample);
        if (networkActiveOnly_ && missing) {
            std::snprintf(info, sizeof(info), "%d unmeasured processes hidden", missing);
            note(info);
        }
        if (rows.empty()) {
            note(!lastConsumedSeq_ ? "Waiting for network data." :
                 networkActiveOnly_ ? "No measured transfers. Choose Active only to change the filter." :
                 "No process owners visible. All sockets includes unowned and shared connections.");
        } else if (const auto* selected = ownerTable(rows, ack, requested || n.trafficStatus != "disabled")) {
            ownerPid_ = selected->pid;
            ownerStart_ = selected->start;
            SetScrollY(0);
        }
        return;
    }

    // Only link a live process to socket owners in this same snapshot. A PID can
    // be reused. No start token means a separate, explicitly unverified search.
    if (drill) {
        if (!ownerStart_) {
            TextWrapped("PID %d    Start time unavailable", ownerPid_);
            note("Process identity cannot be verified. You can check the current PID in All sockets.");
            if (Button("Show PID matches")) {
                std::snprintf(connFilter_, sizeof(connFilter_), "pid:%d", ownerPid_);
                connProtoFilter_ = connStateFilter_ = 0;
                networkPage_ = Sockets;
                ownerPid_ = -1;
                SetScrollY(0);
            }
            return;
        }
        const auto it = std::find_if(networkOwners_.begin(), networkOwners_.end(), [&](const auto& o) {
            return o.pid == ownerPid_ && o.start == ownerStart_;
        });
        if (it == networkOwners_.end()) {
            TextWrapped("PID %d    No matching owner in this sample.", ownerPid_);
            note("The process may have exited or closed its connections.");
            return;
        }
        char a[32], b[32];
        TextWrapped("%s    PID %d", it->name.empty() ? "Unknown" : it->name.c_str(), it->pid);
        if (it->sent >= 0 || it->received >= 0)
            TextWrapped("%s   %s      Received   %s", ack ? "ACKed" : "Sent", rate(it->sent,a), rate(it->received,b));
        TextWrapped("%d TCP     %d UDP     %d established", it->tcp, it->udp, it->established);
        if (ack) TextWrapped("%s     %d %s measured     %s",coverage(n.trafficStatus),it->sampled,it->sampled==1?"socket":"sockets",sample);
        else TextWrapped("%s     %s",coverage(n.trafficStatus),sample);
        if(!ack) note("Process byte rates cannot be assigned to individual peers.");
    } else {
        beside(em(16));
        SetNextItemWidth(std::min(em(21), GetContentRegionAvail().x));
        InputTextWithHint("##filter", "Process, address or port", connFilter_, sizeof(connFilter_));
        beside(em(9.1f));
        SetNextItemWidth(em(9.1f));
        Combo("##protocol", &connProtoFilter_, protocols, IM_ARRAYSIZE(protocols));
        beside(em(8.4f));
        SetNextItemWidth(em(8.4f));
        Combo("##state", &connStateFilter_, states, IM_ARRAYSIZE(states));
    }
    const bool pidSearch = !drill && std::strncmp(connFilter_, "pid:", 4) == 0;
    if (pidSearch) note("Current PID matches only. Process identity is unverified.");
    std::vector<const TcpConnection*> sockets;
    sockets.reserve(n.connections.size());
    for (const auto& c : n.connections) {
        if (drill) {
            if (c.pid != ownerPid_ || c.startTime != ownerStart_) continue;
        } else {
            if (connProtoFilter_ && c.protocol != protocols[connProtoFilter_]) continue;
            if (connStateFilter_ == 1 && c.state != "ESTABLISHED") continue;
            if (connStateFilter_ == 2 && c.state != "LISTEN") continue;
            if (pidSearch) {
                if (std::to_string(c.pid) != connFilter_ + 4) continue;
            } else if (connFilter_[0] && !containsCaseInsensitive(c.processName,connFilter_) &&
                       !containsCaseInsensitive(endpoint(c.localAddr,c.localPort),connFilter_) &&
                       !containsCaseInsensitive(endpoint(c.remoteAddr,c.remotePort),connFilter_)) continue;
        }
        sockets.push_back(&c);
    }
    if (sockets.empty()) {
        note(drill ? "No verified sockets in this sample." : "No sockets match this view.");
        return;
    }
    char info[160];
    const bool showRates = ack && n.trafficStatus != "disabled";
    std::snprintf(info, sizeof(info), "%zu %s    Select for details. %s", sockets.size(),
                  sockets.size() == 1 ? "socket" : "sockets",
                  showRates ? "A dash means unavailable." : "Socket rates unavailable.");
    note(info);
    socketTable(sockets, drill, showRates);
}
