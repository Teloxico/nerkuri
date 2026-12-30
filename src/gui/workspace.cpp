// The desktop shell and the live, time-aligned instrument view.
#include "app.h"
#include "timeline.h"
#ifdef _WIN32
#include <GLFW/glfw3.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace {
using namespace ImGui;
struct Destination {
    int index;
    const char* label;
    const char* group;
};
// Indices are also used by Inspect, incident links and the unlocked-vault launch.
constexpr Destination pages[] = {
    {0,"Overview",nullptr}, {8,"Processes",nullptr},
    {2,"CPU","Resources"}, {3,"Memory",nullptr}, {6,"GPU",nullptr},
    {4,"Network",nullptr}, {5,"Disk",nullptr}, {7,"Power & sensors",nullptr},
    {1,"Diagnostics","Tools"}, {9,"Security & rules",nullptr}, {10,"Alerts",nullptr},
    {11,"History & vault",nullptr}, {12,"System info",nullptr}, {13,"Settings",nullptr}
};
constexpr float ranges[] = {60,120,300,900};
constexpr const char* rangeNames[] = {"1 min","2 min","5 min","15 min"};
float em(float n) { return n * GetFontSize(); }
float width(const char* text) { return CalcTextSize(text,nullptr,true).x; }
ImU32 color(ImVec4 c) { return GetColorU32(c); }

void glyph(int id, ImVec2 pos, float size, ImVec4 tint) {
    const auto dl=GetWindowDrawList();
    const auto ink=color(tint);
    const float u=size/20, stroke=std::max(1.5f,1.5f*u);
    auto at=[&](float x,float y){ return pos+ImVec2(x*u,y*u); };
    auto line=[&](float x,float y,float X,float Y){ dl->AddLine(at(x,y),at(X,Y),ink,stroke); };
    auto rect=[&](float x,float y,float X,float Y){dl->AddRect(at(x,y),at(X,Y),ink,u*1.3f,0,stroke);};
    auto dot=[&](float x,float y,float r){dl->AddCircle(at(x,y),r*u,ink,0,stroke);};
    switch(id) {
    case 0: case 14:
        line(0,11,5,11); line(5,11,8,3); line(8,3,12,17); line(12,17,15,9); line(15,9,20,9); break;
    case 1: dot(8,8,6); line(12,12,18,18); line(5,8,11,8); line(8,5,8,11); break;
    case 2:
        rect(4,4,16,16);rect(7,7,13,13);
        for(int i:{7,10,13}) {line(i,1,i,4);line(i,16,i,19);line(1,i,4,i);line(16,i,16+3,i);}
        break;
    case 3:
        rect(1,5,19,14);for(int i:{5,10,15}) line(i,8,i,11);
        for(int i:{4,7,10,13,16}) line(i,14,i,17);
        break;
    case 4:
        line(6,17,6,3); line(2,7,6,3); line(6,3,10,7);
        line(14,3,14,17);line(10,13,14,17);line(14,17,18,13);break;
    case 5: rect(2,3,18,17);line(2,11,18,11);line(5,14,8,14);break;
    case 6: rect(1,4,19,15);dot(13,9.5f,3);line(4,8,7,8);line(4,11,7,11);line(5,17,13,17);break;
    case 7: line(11,1,4,11);line(4,11,10,11);line(10,11,9,19);line(9,19,16,9);line(16,9,10,9);line(10,9,11,1);break;
    case 8: for(int i:{5,10,15}) {line(2,i,4,i); line(7,i,18,i);}break;
    case 9: line(2,5,10,2);line(10,2,18,5);line(2,5,4,14);line(18,5,16,14);
        line(4,14,10,18);line(10,18,16,14);line(7,10,9,12);line(9,12,13,8);break;
    case 10: dl->PathArcTo(at(10,8),5*u,IM_PI,2*IM_PI);dl->PathStroke(ink,0,stroke);
        line(5,8,3,15);line(15,8,17,15);line(3,15,17,15);line(8,18,12,18);break;
    case 11: dot(10,10,8);line(10,5,10,10);line(10,10,14,12);break;
    case 12: rect(1,3,19,15);line(10,15,10,18);line(6,18,14,18);break;
    case 13:
        for(int y:{5,10,15}) {float x=y==10?13:7;line(1,y,x-2,y);dot(x,y,2);line(x+2,y,19,y);}break;
    }
}

void hint(const char* tip) {
    if (IsItemHovered(ImGuiHoveredFlags_DelayNormal)) SetTooltip("%s",tip);
}

void textAt(ImVec2 origin,const char* text,ImVec4 tint,bool right=false) {
    if (right) origin.x -= width(text);
    GetWindowDrawList()->AddText(origin,color(tint),text);
}

void subdued(const char* text) {
    PushStyleColor(ImGuiCol_Text,Theme::TextSecondary());
    TextWrapped("%s",text);
    PopStyleColor();
}

bool switcher(const char* label,bool selected,ImVec2 size) {
    PushStyleColor(ImGuiCol_Button,ImVec4(0,0,0,0));
    PushStyleColor(ImGuiCol_Text,selected ? Theme::AccentCyan : Theme::TextSecondary());
    PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    bool clicked=Button(label,size);
    if (selected) {
        const auto p=GetItemRectMin(),q=GetItemRectMax();
        GetWindowDrawList()->AddLine({p.x,p.y+size.y-1},{q.x,q.y-1},color(Theme::AccentCyan),2);
    }
    PopStyleVar();
    PopStyleColor(2);
    return clicked;
}

int choice(const char* id, int current, const char* const* choices, int count, float w) {
    SetNextItemWidth(w);
    Combo(id,&current,choices,count);
    return current;
}
} // namespace

const char* App::pageName(int index) {
    static_assert(std::size(pages)==pageCount_);
    for (auto& p:pages) if (p.index==index) return p.label;
    return "Overview";
}

const char* App::storageLabel() const {
    if (historyFailed()) return "History error";
    if (sink_ && sink_->stopped()) return "Vault stopped";
    if (sink_) return paused_.load() ? "Vault paused" : "Encrypted recording";
    return unlocked_ ? "Read-only vault" : "Memory only";
}


namespace {
using namespace ImGui;
enum Symbol { Navigation=15, Search, Overflow, Compact };
bool clearButton(const char* id,ImVec2 size) {
    for(auto target:{ImGuiCol_Button,ImGuiCol_ButtonHovered,ImGuiCol_ButtonActive})
        PushStyleColor(target,ImVec4{0,0,0,0});
    PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    const bool hit=Button(id,size);
    PopStyleVar(); PopStyleColor(3);
    return hit;
}

bool iconButton(Symbol id,const char* description,float h) {
    PushID(int(id));
    const bool pressed=clearButton("##icon",{h,h});
    const auto a=GetItemRectMin(),b=GetItemRectMax();
    auto dl=GetWindowDrawList();
    if(IsItemHovered()||IsItemActive()) dl->AddRectFilled(a,b,color(Theme::Current().hovered),em(.3f));
    if(IsItemFocused()) dl->AddRect(a,b,color(Theme::AccentInk),em(.3f),0,2);
    auto ink=color(Theme::TextPrimary());
    const float u=std::min(em(.065f),h/23),stroke=std::max(1.5f,1.55f*u);
    auto p=[&](float x,float y){return (a+b)*.5f+ImVec2(u*x,u*y);};
    if (id==Overflow) {
        for(int i=-1;i<=1;++i) dl->AddCircleFilled(p(i*6,0),u*1.6f,ink);
    } else if(id==Search) {
        dl->AddCircle(p(-2,-2),u*6.f,ink,24,stroke);
        dl->AddLine(p(2,2),p(8,8),ink,stroke);
    } else {
        dl->AddRect(p(-9,-7),p(9,7),ink,u*2,0,stroke);
        if(id==Navigation) dl->AddLine(p(-3,-7),p(-3,7),ink,stroke);
        else dl->AddRectFilled(p(0,0),p(7,5),ink);
    }
    hint(description);
    PopID();
    return pressed;
}

#ifdef _WIN32
void windowButtons(GLFWwindow* window, float button, float height, float dpi) {
    const float right = GetIO().DisplaySize.x;
    const bool zoomed = glfwGetWindowAttrib(window, GLFW_MAXIMIZED);
    const char* labels[] = {"Minimize", zoomed ? "Restore" : "Maximize", "Close (Alt+F4)"};
    // The caption touches the screen edge without growing the scrollable
    // content bounds of the padded workspace.
    PushClipRect({right-3*button,0},{right,height},false);
    auto* draw = GetWindowDrawList();
    const float stroke = std::max(1.f, dpi);
    const float radius = std::round(std::min(button*.17f, 5.f*dpi));
    for (int i=0; i<3; ++i) {
        const ImVec2 a{right-(3-i)*button, 0}, b{a.x+button,height};
        const ImRect box(a,b);
        const ImGuiID id=GetID(labels[i]);
        if (!ItemAdd(box,id)) continue;
        bool hovered=false, held=false;
        const bool pressed=ButtonBehavior(box,id,&hovered,&held);
        const bool hover=hovered || held;
        const auto ink = hover && i==2 ? IM_COL32_WHITE : color(Theme::TextPrimary());
        const auto center = (a+b)*.5f;
        auto pt = [&](float x,float y) { return center+ImVec2(x*radius,y*radius); };
        if (hover) draw->AddRectFilled(a,b,i==2 ? IM_COL32(190,37,49,255) : color(Theme::Current().hovered));
        if (GetIO().NavVisible && IsItemFocused()) draw->AddRect(a+ImVec2(2,2),b-ImVec2(2,2),color(Theme::AccentInk),0,0,2);
        if (i==0) draw->AddLine(pt(-1,0),pt(1,0),ink,stroke);
        else if (i==2) {
            draw->AddLine(pt(-1,-1),pt(1,1),ink,stroke);
            draw->AddLine(pt(-1,1),pt(1,-1),ink,stroke);
        } else if (zoomed) {
            draw->AddRect(pt(-1,-.55f),pt(.55f,1),ink,0,0,stroke);
            draw->AddLine(pt(-.55f,-1),pt(1,-1),ink,stroke);
            draw->AddLine(pt(1,-1),pt(1,.55f),ink,stroke);
            draw->AddLine(pt(-.55f,-1),pt(-.55f,-.55f),ink,stroke);
            draw->AddLine(pt(.55f,.55f),pt(1,.55f),ink,stroke);
        } else draw->AddRect(pt(-1,-1),pt(1,1),ink,0,0,stroke);
        hint(labels[i]);
        if (pressed) {
            if (i==0) glfwIconifyWindow(window);
            else if (i==2) glfwSetWindowShouldClose(window,GLFW_TRUE);
            else if (zoomed) glfwRestoreWindow(window);
            else glfwMaximizeWindow(window);
        }
    }
    PopClipRect();
}
#endif

bool roomForSidebar() {
    return GetIO().DisplaySize.x>=em(63) && GetIO().DisplaySize.y>=em(35);
}
}

void App::renderSidebar() {
    using namespace ImGui;
    const auto& theme=Theme::Current();
    const float h=std::clamp(std::floor((GetContentRegionAvail().y-em(10))/14),em(1.85f),em(2.55f));
    const auto p=GetCursorScreenPos();
    // Same 16-unit geometry as the application icon. No extra texture.
    const ImVec2 origin=p+ImVec2(em(.4f),em(.5f));
    const float scale=em(.1f);
    auto stripe=[&](ImU32 color, std::initializer_list<ImVec2> vertices) {
        ImVec2 points[8];
        int n=0;
        for(auto v:vertices) points[n++]=origin+v*scale;
        GetWindowDrawList()->AddConvexPolyFilled(points,n,color);
    };
    const auto edge=IM_COL32(22,25,56,255);
    stripe(edge,{{0,4},{3,1},{6,1},{6,13},{3,16},{0,16}});
    stripe(edge,{{10,3},{13,0},{16,0},{16,12},{13,15},{10,15}});
    stripe(edge,{{5,1},{6,1},{11,7.25f},{11,15},{10,15},{5,8.75f}});
    stripe(IM_COL32(22,226,191,255),{{1,4.4f},{3.4f,2},{5,2},{5,5.5f},{1,8.5f}});
    stripe(IM_COL32(48,185,251,255),{{1,9},{5,6},{5,9},{1,12}});
    stripe(IM_COL32(50,138,254,255),{{1,12.5f},{5,9.5f},{5,12.6f},{2.6f,15},{1,15}});
    stripe(IM_COL32(152,109,246,255),{{5,2},{5.5f,2},{11,8.8f},{11,14},{10.5f,14},{5,7.2f}});
    stripe(IM_COL32(252,74,121,255),{{11,10.5f},{15,7.5f},{15,11.6f},{12.6f,14},{11,14}});
    stripe(IM_COL32(255,128,68,255),{{11,7},{15,4},{15,7},{11,10}});
    stripe(IM_COL32(255,205,62,255),{{11,3.4f},{13.4f,1},{15,1},{15,3.5f},{11,6.5f}});
    textAt(p+ImVec2(em(2.6f),em(.8f)),"Nerkuri",theme.textPrimary);
    Dummy({1,em(3)});
    PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
    for(auto& dest:pages) {
        if (dest.group) {
            const auto pos=GetCursorScreenPos()+ImVec2(em(.65f),em(.72f));
            textAt(pos,dest.group,theme.textSecondary);
            Dummy({1,em(2.2f)});
        }
        if (dest.index==13) {
            if(GetContentRegionAvail().y>h+em(.65f)) Dummy({1,GetContentRegionAvail().y-h-em(.55f)});
            else Dummy({1,em(.5f)});
        }
        const auto a=GetCursorScreenPos();
        const bool active=dest.index==page_;
        PushID(dest.index);
        if(Selectable("##navigate",active,0,{0,h})) page_=dest.index;
        if(active) GetWindowDrawList()->AddRectFilled(a+ImVec2(0,h*.21f),a+ImVec2(em(.18f),h*.79f),color(Theme::AccentInk),em(.12f));
        glyph(dest.index,a+ImVec2(em(.67f),(h-em(1.1f))/2),em(1.1f),active?Theme::AccentInk:theme.textSecondary);
        textAt(a+ImVec2(em(2.55f),(h-em(1))/2),dest.label,theme.textPrimary);
        PopID();
    }
    PopStyleVar();
}

void App::renderToolbar() {
    using namespace ImGui;
    const float bodyWidth=GetContentRegionAvail().x;
    float w=bodyWidth;
    const float x=GetCursorStartPos().x;
    const float h=std::min(std::floor(w/7),std::round(em(GetIO().DisplaySize.y<em(15)?1.55f:2.25f)));
    const float gap=std::min(em(.5f),w/40);
#ifdef _WIN32
    const auto origin=GetCursorScreenPos();
    const float button=std::min(std::round(46*dpiScale_),std::floor(w/7));
    if (desktop_.customFrame())
        w=std::min(w,GetIO().DisplaySize.x-origin.x-3*button-gap);
#endif
    const bool collapse=roomForSidebar();
    if(iconButton(Navigation,collapse?(sidebarOpen_?"Hide sidebar":"Show sidebar"):"Choose a page",h)) {
        if(collapse) sidebarOpen_=!sidebarOpen_;
        else OpenPopup("##navigation");
    }
    if(BeginPopup("##navigation")) {
        for (auto& p:pages) {
            if(p.group) SeparatorText(p.group);
            if(MenuItem(p.label,nullptr,page_==p.index)) page_=p.index;
        }
        EndPopup();
    }
    SameLine(0,gap);
    bool big=w>=em(31);
    if(big) PushFont(fontKpi_);
    // The glyph origin may be fractional at high zoom. Leave one pixel for rounding.
    const float titleWidth=std::min(width(pageName(page_))+1.f,std::max(1.f,w-2*h-2*gap));
    const auto pos=GetCursorScreenPos();
    const auto text=pos+ImVec2(0,(h-GetFontSize())/2);
    PushClipRect(pos,pos+ImVec2(titleWidth,h),true);
    RenderTextEllipsis(GetWindowDrawList(),text,pos+ImVec2(titleWidth,h),pos.x+titleWidth,
                       pos.x+titleWidth,pageName(page_),nullptr,nullptr);
    PopClipRect();
    Dummy({titleWidth,h});
    if(big) PopFont();
    const float space=w-h-2*gap-titleWidth;
    const bool networkPlot=page_==4 && (networkPage_==3 || (networkPage_==0 && ownerPid_<=0 && bodyWidth>=em(30) && GetContentRegionAvail().y>=em(26)));
    const bool range=(showCharts_&&page_==0) || networkPlot || (page_>=2 && page_<=6 && page_!=4)
        || (page_==7 && uiData_.power.hasBattery && uiData_.power.chargePercent>=0)
        || (page_==4 && networkPage_==4 && netProbe_.isEnabled() && !hNetRtt_.Empty());
    const bool showRange=range && space>em(6)+h;
    const bool search=space>(showRange?em(6):0)+2*h;
    const bool mini=space>(showRange?em(6):0)+3*h;
    const float controls=(1+int(search)+int(mini))*h;
    if(showRange) {
        SameLine(x+w-controls-em(5.9f));
        SetCursorPosY(GetCursorPosY()+(h-GetFrameHeight())*.5f);
        chartRange();
    }
    if(search) {
        SameLine(x+w-controls);
        if(iconButton(Search,"Find a page or action (Ctrl+K)",h)) showCommandPalette_=focusCommandInput_=true;
    }
    if(mini) {
        SameLine(x+w-2*h);
        if(iconButton(Compact,"Mini view (Ctrl+M)",h)) setMiniHudMode(true);
    }
    SameLine(x+w-h);
    if(iconButton(Overflow,"Menu and settings",h)) OpenPopup("##app-menu");
    SetNextWindowSizeConstraints({0,0},{GetIO().DisplaySize.x-em(.8f),GetIO().DisplaySize.y-em(.8f)});
    if (BeginPopup("##app-menu")) {
        if (MenuItem("Find","Ctrl+K")) showCommandPalette_=focusCommandInput_=true;
        if (MenuItem("Settings","Ctrl+,")) page_=13;
        if (range && !showRange && BeginMenu("Time range")) {
            for (int i=0;i<4;++i)
                if (MenuItem(rangeNames[i],nullptr,ranges[i]==plotWindowSec_)) plotWindowSec_=ranges[i];
            EndMenu();
        }
        Separator();
        if (MenuItem(paused_.load()?"Resume monitoring":"Pause monitoring","Ctrl+P")) togglePause();
        if (MenuItem("Mini view","Ctrl+M")) setMiniHudMode(true);
#ifdef _WIN32
        if (MenuItem("Gaming HUD")) { settingsPage_=5; page_=13; }
#endif
        if (MenuItem("Capture snapshot",nullptr,false,lastConsumedSeq_!=0)) {
            captureNow();requestedTab_=1;
        }
        if (MenuItem("Preview issue codes")) {
            issuePreview_=ReportExporter::buildMarkdownReport(uiData_,true);requestedTab_=1;
        }
        Separator();
        if (MenuItem("Quit")) running_.store(false);
        EndPopup();
    }
#ifdef _WIN32
    if (desktop_.customFrame() && !miniHudMode_) {
        const float edge=origin.x+w-controls-(showRange?em(5.9f):0);
        const float bottom=std::round(origin.y*2+h);
        desktop_.caption={int(GetIO().DisplaySize.x),int(bottom),int(origin.x+h),int(edge),
                          int(button),int(std::round(5*dpiScale_)),false};
        windowButtons(window_,button,bottom,dpiScale_);
    }
#endif
}

void App::renderStatus() {
    using namespace ImGui;
    const bool paused=paused_.load(), error=historyFailed(), stopped=sink_&&sink_->stopped();
    char text[64];
    const int interval=sampleIntervalMs_.load();
    if (interval<1000) std::snprintf(text,sizeof(text),"Live   %d ms",interval);
    else std::snprintf(text,sizeof(text),"Live   %d s",interval/1000);
    const float w=GetContentRegionAvail().x;
    if(w<em(23)) std::snprintf(text,sizeof(text),"Live");
    const char* state=paused?"Paused":lastConsumedSeq_?text:"Starting";
    const auto col=paused?Theme::AccentOrange:Theme::AccentCyan;
    const auto s=GetCursorScreenPos();
    const float h=GetFrameHeight();
    if (Selectable("##status-pause",false,0,{width(state)+em(1),h})) togglePause();
    GetWindowDrawList()->AddCircleFilled({s.x+em(.36f),s.y+h/2},em(.17f),color(col));
    textAt({s.x+em(.95f),s.y+(h-em(1))/2},state,col);
    hint(paused?"Resume (Ctrl+P)":"Pause sampling and stop probes (Ctrl+P)");
    const float storageW=width(storageLabel())+2*GetStyle().FramePadding.x;
    if (page_==0 && overviewStatus_[0]) {
        if(w>storageW+width(overviewStatus_)+width(state)+em(2)) {
            SameLine(0,em(.5f));
            AlignTextToFramePadding();TextDisabled("%s",overviewStatus_);
        } else if(IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) SetTooltip("%s",overviewStatus_);
    } else if (w>storageW+em(21) && lastConsumedSeq_) {
        SameLine(0,em(.95f));
        AlignTextToFramePadding();TextDisabled("%d processes",uiData_.process.totalProcesses);
        if (w>storageW+em(uiData_.sensors.pending ? 35 : 32) && uiData_.power.hasBattery && uiData_.power.chargePercent>=0) {
            SameLine(0,em(.95f));
            AlignTextToFramePadding();TextDisabled("Battery %.0f%%%s",uiData_.power.chargePercent,uiData_.sensors.pending ? " last" : "");
        }
    }
    SameLine(GetCursorStartPos().x+w-storageW);
    PushStyleColor(ImGuiCol_Text,error?Theme::AccentRed:stopped?Theme::AccentOrange:Theme::TextPrimary());
    PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
    PushStyleColor(ImGuiCol_Button,Theme::BgDark());
    if (Button(storageLabel())) requestedTab_=11;
    PopStyleVar();PopStyleColor();
    PopStyleColor();
    hint("Open history and vault details");
}

void App::render() {
    using namespace ImGui;
    auto& io=GetIO();
    if (!GetTopMostPopupModal() && io.KeyCtrl && (!io.WantTextInput || showCommandPalette_)) {
        if (IsKeyPressed(ImGuiKey_K,false)) {
            if (miniHudMode_) setMiniHudMode(false);
            showCommandPalette_=!showCommandPalette_;
            focusCommandInput_=showCommandPalette_;
        }
        if (IsKeyPressed(ImGuiKey_M,false)) {
            showCommandPalette_=false;
            setMiniHudMode(!miniHudMode_);
        }
        if (!showCommandPalette_ && !io.WantTextInput) {
            if (IsKeyPressed(ImGuiKey_Comma,false)) {
                if (miniHudMode_) setMiniHudMode(false);
                requestedTab_=13;
            }
            if (IsKeyPressed(ImGuiKey_P,false)) togglePause();
            if (!miniHudMode_) {
                int old=zoom_;
                if (IsKeyPressed(ImGuiKey_Equal)||IsKeyPressed(ImGuiKey_KeypadAdd)) zoom_=std::min(200,zoom_+25);
                if (IsKeyPressed(ImGuiKey_Minus)||IsKeyPressed(ImGuiKey_KeypadSubtract)) zoom_=std::max(100,zoom_-25);
                if (IsKeyPressed(ImGuiKey_0)) zoom_=100;
                if (zoom_!=old) styleDirty_=true;
            }
        }
    }
    if (!showCommandPalette_) cmdFilter_[0]=0;
    if (miniHudMode_) { renderMiniHud();return; }
    if (requestedTab_>=0) page_=std::exchange(requestedTab_,-1);
    if (page_!=0) pinnedTime_=-1;
    sidebarVisible_=sidebarOpen_ && roomForSidebar();
    const bool wide=io.DisplaySize.x>=em(42);
    const auto& theme=Theme::Current();
    const bool shortView=io.DisplaySize.y<em(19);
    const float pad=em(wide?1.4f:.55f);
    SetNextWindowPos({0,0});
    SetNextWindowSize(io.DisplaySize);
    PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
    PushStyleVar(ImGuiStyleVar_WindowRounding,0);
    Begin("##desktop",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoMove|
          ImGuiWindowFlags_NoBringToFrontOnFocus|ImGuiWindowFlags_NoSavedSettings);
    PopStyleVar(2);
    if(sidebarVisible_) {
        PushStyleVar(ImGuiStyleVar_WindowPadding,{em(.55f),em(.55f)});
        PushStyleVar(ImGuiStyleVar_ChildRounding,0);
        PushStyleColor(ImGuiCol_ChildBg,theme.bgPanel);
        if(BeginChild("##sidebar",{em(13.25f),0},ImGuiChildFlags_AlwaysUseWindowPadding)) renderSidebar();
        EndChild();
        PopStyleColor(); PopStyleVar(2);
        SameLine(0,0);
    }
    PushStyleColor(ImGuiCol_ChildBg,theme.bgCanvas);
    PushStyleVar(ImGuiStyleVar_ItemSpacing,{GetStyle().ItemSpacing.x,shortView?em(.18f):GetStyle().ItemSpacing.y});
    PushStyleVar(ImGuiStyleVar_WindowPadding,{pad,em(shortView?.15f:.55f)});
    BeginChild("##workspace",{0,0},ImGuiChildFlags_AlwaysUseWindowPadding);
    PopStyleVar();
    const bool low=io.DisplaySize.y<em(15);
    if(low) {
        PushStyleVar(ImGuiStyleVar_FramePadding,{em(.45f),em(.13f)});
        PushStyleVar(ImGuiStyleVar_CellPadding,{em(.32f),em(.14f)});
    }
    renderToolbar();
    Separator();
    const float bodyH=std::max(em(1),GetContentRegionAvail().y-GetFrameHeight()-2*GetStyle().ItemSpacing.y-1);
    PushID(page_);
    if (BeginChild("##page-body",{0,bodyH})) {
        PushStyleVar(ImGuiStyleVar_ItemSpacing,{GetStyle().ItemSpacing.x,em(low?.23f:.45f)});
        using Render=void(App::*)();
        static constexpr Render renderers[]={
            &App::renderOverviewTab,&App::renderDiagnosticsTab,&App::renderCpuTab,
            &App::renderMemoryTab,&App::renderNetworkTab,&App::renderDiskTab,
            &App::renderGpuTab,&App::renderSensorsTab,&App::renderProcessTab,
            &App::renderSecurityAutomationTab,&App::renderAlertTab,&App::renderHistoryTab,
            &App::renderSystemTab,&App::renderSettings
        };
        static_assert(std::size(renderers)==pageCount_);
        (this->*renderers[page_])();
        PopStyleVar();
    }
    EndChild();PopID();
    Separator();renderStatus();
    if (low) PopStyleVar(2);
    EndChild();PopStyleVar();PopStyleColor();
    End();
    renderCommandPalette();
#ifdef _WIN32
    desktop_.caption.blocked=IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup);
#endif
}


namespace {
struct Reading {
    const char* label;
    int page;
    const ScrollingBuffer& series;
    ImVec4 ink;
    bool available;
    float peak=0;
    float ceiling=100;
    bool rate() const {return page==4 || page==5;}
};

void formatReading(char (&out)[32],float value,bool rate) {
    if (!std::isfinite(value) || value<0) std::snprintf(out,sizeof(out),"Unavailable");
    else if (!rate) std::snprintf(out,sizeof(out),"%.1f%%",value);
    else {
        constexpr const char* units[]={"B/s","KiB/s","MiB/s","GiB/s","TiB/s"};
        int i=0;
        while (value>=1024 && i<4) {value/=1024; ++i;}
        std::snprintf(out,sizeof(out),i?"%.1f %s":"%.0f %s",value,units[i]);
    }
}

// Context is explicitly the latest snapshot, even during time inspection.
// These fields never trigger a new query or invent history for the selection.
const char* sampleDetail(int lane,const MetricData& d,bool valid,char (&out)[64]) {
    std::snprintf(out,sizeof(out),"-");
    char used[24],total[24];
    auto capacity=[&](uint64_t n,uint64_t max) {
        if(max) std::snprintf(out,sizeof(out),"%s / %s",Theme::FormatBytes(n,used,sizeof(used)),
                              Theme::FormatBytes(max,total,sizeof(total)));
    };
    switch(lane) {
    case 0:
        if (d.cpu.frequency>0) std::snprintf(out,sizeof(out),"%.2f GHz",d.cpu.frequency/1000);
        else if (d.cpu.logicalCores>0) {
            std::snprintf(out,sizeof(out),"%d",d.cpu.logicalCores);
            return "Logical CPUs";
        }
        return "Clock";
    case 1:
        capacity(d.memory.usedBytes,d.memory.totalBytes);
        return "RAM";
    case 2:
        if (d.gpu.pending && d.gpu.sequence) {
            const auto age = std::chrono::steady_clock::now() - d.gpu.completed;
            std::snprintf(out,sizeof(out),"%lld ms ago",static_cast<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(age).count()));
            return "Last read";
        }
        if (!d.gpu.gpus.empty()) {
            const auto& gpu=d.gpu.gpus.front();
            if(gpu.memoryKnown && gpu.memoryTotal) capacity(gpu.memoryUsed,gpu.memoryTotal);
            else if (gpu.sharedMemoryKnown && gpu.sharedMemoryTotal) {
                capacity(gpu.sharedMemoryUsed,gpu.sharedMemoryTotal);
                return "Shared";
            } else if (gpu.temperature>=0) {
                std::snprintf(out,sizeof(out),"%.0f C",gpu.temperature);
                return "Temp";
            }
        }
        return "VRAM";
    case 3: case 4:
        if (valid) Theme::FormatBytes(lane==3?d.network.totalBytesRecv:d.network.totalBytesSent,out,sizeof(out));
        return lane==3?"RX counter":"TX counter";
    default:
        if (valid) std::snprintf(out,sizeof(out),"%.1f /s",lane==5?d.disk.totalReadOps:d.disk.totalWriteOps);
        return lane==5?"Read ops":"Write ops";
    }
}

// Both halves of a transfer pair use the same vertical scale. The baseline
// is the bottom of a utilization trace or the shared center of a pair.
void trace(const Reading& r,const ScrollingBuffer& breaks,ImVec2 a,ImVec2 b,
           float end,float span,bool contrast,float inspect=-1) {
    auto dl=GetWindowDrawList();
    const auto& data=r.series;
    if(data.Empty() || b.x<=a.x || b.y==a.y) return;
    const auto line=color(r.ink);
    auto fill=r.ink;
    fill.w=contrast?.25f:Theme::Current().isDark?.19f:.14f;
    const auto area=color(fill);
    const float weight=std::clamp(em(.089f),contrast?2.55f:1.6f,2.85f);
    const float scaleX=(b.x-a.x)/span;
    const float dot=std::max(2.7f,em(.145f));
    int gap=timeline::lowerBound(breaks,end-span);
    ImVec2 last{},marker{};
    bool havePoint=false,mark=false;
    dl->PushClipRect({a.x-dot,std::min(a.y,b.y)-dot},{b.x+dot+1,std::max(a.y,b.y)+dot+1},true);
    // Fill without anti-aliased internal edges, then stroke each continuous
    // run once. Every visible vertex is retained even at 15 min / 500 ms.
    const auto flags=dl->Flags;
    dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
    auto endRun=[&](){
        if(!havePoint) return;
        if(dl->_Path.Size==1) {dl->PathClear(); dl->AddCircleFilled(last,dot,line);}
        else dl->PathStroke(line,0,weight);
        havePoint=false;
    };
    for(int n=timeline::lowerBound(data,end-span);n<data.Size();++n) {
        const float t=timeline::time(data,n),v=timeline::value(data,n);
        if(t>end) break;
        while(gap<breaks.Size() && timeline::time(breaks,gap)<=t) {endRun();++gap;}
        if (!std::isfinite(v) || v<0) {endRun();continue;}
        const ImVec2 p{b.x-(end-t)*scaleX,b.y-std::clamp(v/r.ceiling,0.f,1.f)*(b.y-a.y)};
        if(havePoint) {
            // PrimQuadUV writes directly and leaves the in-progress line intact.
            const auto uv=dl->_Data->TexUvWhitePixel;
            dl->PrimReserve(6,4);
            dl->PrimQuadUV({last.x,b.y},last,p,{p.x,b.y},uv,uv,uv,uv,area);
        }
        dl->PathLineTo(p);
        if (t==(inspect>=0?inspect:end)) {marker=p;mark=true;}
        last=p;havePoint=true;
    }
    endRun();
    dl->Flags=flags;
    if(mark) dl->AddCircleFilled(marker,dot,line);
    dl->PopClipRect();
}

float horizon(float elapsed,float range) {
    return std::min(range,std::max(15.f,15.f*std::ceil(elapsed/15.f)));
}

void timeGrid(float x0,float x1,float y0,float y1,float span,bool labels,bool paused) {
    auto dl=GetWindowDrawList();
    const auto& theme=Theme::Current();
    const int ticks=x1-x0>em(36)?6:x1-x0>em(18)?4:2;
    for(int j=0;j<=ticks;++j) {
        float x=x0+(x1-x0)*j/ticks;
        dl->AddLine({x,y0},{x,y1},color(theme.border));
        if (!labels) continue;
        char buf[32];
        int sec=int(std::round(span*(ticks-j)/ticks));
        if (j==ticks) std::snprintf(buf,sizeof(buf),"%s",paused?"Last":"Now");
        else std::snprintf(buf,sizeof(buf),"-%d:%02d",sec/60,sec%60);
        if (x1-x0<em(6) || (j!=0 && j!=ticks && x1-x0<em(11))) continue;
        textAt({std::clamp(x-width(buf)*.5f,x0,x1-width(buf)),y0-em(1.35f)},buf,theme.textSecondary);
    }
}
} // namespace

void App::chartRange() {
    int index=0;
    for (int i=0;i<4;++i) if (plotWindowSec_==ranges[i]) index=i;
    plotWindowSec_=ranges[choice("##chart-window",index,rangeNames,4,em(5.25f))];
    hint("Time shown in live charts");
}

void App::renderTrafficHistory() {
    using namespace ImGui;
    const auto pos=GetCursorScreenPos();
    const float w=GetContentRegionAvail().x,h=em(5.2f),x0=pos.x+em(8.1f),x1=pos.x+w-em(.35f);
    const float span=horizon(elapsedSec_,plotWindowSec_),cy=pos.y+h*.5f;
    auto ink=Theme::AccentOrange;
    const float maxRate=std::max({1.f,hNetUp_.MaxYInWindow(elapsedSec_-span),hNetDown_.MaxYInWindow(elapsedSec_-span)});
    timeGrid(x0,x1,pos.y,pos.y+h,span,false,paused_.load());
    for (int i:{0,1}) {
        const auto& buf=i?hNetUp_:hNetDown_;
        const bool ok=!buf.Empty() && buf.Back()>=0 && std::isfinite(buf.Back());
        Reading r{i?"Send":"Receive",4,buf,ink,ok,0,maxRate};
        float y=pos.y+i*h*.5f;
        textAt({pos.x,y+em(.13f)},r.label,Theme::TextSecondary());
        char v[32];formatReading(v,ok?buf.Back():-1,true);
        textAt({pos.x,y+em(1.27f)},v,Theme::TextPrimary());
        trace(r,breaks_,{x0,cy+(i?1:-1)*h*.45f},{x1,cy},elapsedSec_,span,highContrast_);
    }
    GetWindowDrawList()->AddLine({x0,cy},{x1,cy},color(Theme::Current().textSecondary));
    Dummy({w,h});
}

void App::renderOverviewTab() {
    using namespace ImGui;
    const auto& theme=Theme::Current();
    const auto& d=uiData_;
    Reading rows[]={
        {"CPU",2,hCpu_,Theme::AccentInk,true},
        {"Memory",3,hMem_,Theme::AccentBlue,true},
        {d.gpu.gpus.size()>1?"GPU 0":"GPU",6,hGpuUtil_,Theme::AccentPurple,true},
        {"Receive",4,hNetDown_,Theme::AccentOrange,true},
        {"Send",4,hNetUp_,Theme::AccentOrange,true},
        {"Disk read",5,hDiskRead_,Theme::AccentGreen,true},
        {"Disk write",5,hDiskWrite_,Theme::AccentGreen,true},
    };
    int alerts=0,security=0;
    for (const auto& rule:alerts_.getRules()) if(rule.enabled && rule.triggered) ++alerts;
    for (const auto& item:d.diagnostics.securityFindings) if(item.severity=="High") ++security;
    int issues=static_cast<int>(d.diagnostics.bottlenecks.size());
    if (alerts+security+issues>0) {
        char buf[68];
        const int count=alerts+issues+security;
        std::snprintf(buf,sizeof(buf),"%d %s to review",count,count==1?"item":"items");
        PushStyleColor(ImGuiCol_Text,Theme::AccentOrange);
        if(Button(buf)) OpenPopup("##issues");
        PopStyleColor();
        if(BeginPopup("##issues")) {
            auto link=[&](int count,const char* name,int page){
                if(!count) return;
                std::snprintf(buf,sizeof(buf),"%s (%d)",name,count);
                if(MenuItem(buf)) {
                    if(page==9) securityPage_=0;
                    requestedTab_=page;
                }
            };
            link(alerts,"Active alerts",10);link(security,"Security findings",9);link(issues,"Bottlenecks",1);
            EndPopup();
        }
    }

    const auto start=GetCursorScreenPos();
    const float w=GetContentRegionAvail().x;
    const bool tight=w<em(26);
    const bool icons=w>=em(32);
    const bool peak=showPeak_ && w>=em(showCharts_?37:23);
    const bool mean=w>=em(showCharts_?52:32);
    const bool detail=w>=em(showCharts_?66:48);
    const bool axis=peak || mean || detail || GetContentRegionAvail().y>=em(13.5f);
    const float head=axis?em(1.75f):0;
    const float spare=overviewProcesses_ ? std::min(em(15),GetContentRegionAvail().y*.34f) : 0;
    const float h=std::clamp(std::floor((GetContentRegionAvail().y-head-spare-3)/7),
                             em(showCharts_?1.7f:1.65f),em(compactRows_?2.55f:showCharts_?4.f:2.8f));
    const float edge=start.x+w-em(.35f);
    const float details=detail?std::max(em(19),w*.265f):0;
    const float dataEdge=edge-details;
    const float col=em(7.65f);
    const float peakX=dataEdge;
    const float meanX=dataEdge-(peak?col:0);
    const float x0=start.x+(w<em(18)?width("Disk write")+width("1023.9 MiB/s")+em(1.f)
                                    :em(icons?14.6f:tight?11.4f:12.45f));
    const float x1=std::min(meanX-(mean?col:0),x0+em(38));
    const float valueX=showCharts_?x0-em(tight?.45f:1.1f):meanX-(mean?col:0);
    const float top=start.y+head;
    const float span=horizon(elapsedSec_,plotWindowSec_);
    if (!showCharts_ || pinnedTime_<elapsedSec_-span || pinnedTime_>elapsedSec_) pinnedTime_=-1;
    // A pointer sweep can redraw many frames between publications. Reuse
    // statistics only while both the data and the visible range match.
    if (overview_.sample!=lastConsumedSeq_ || overview_.span!=span) {
        for (int i=0;i<7;++i) overview_.stats[i]=timeline::summarize(rows[i].series,elapsedSec_-span);
        overview_.sample=lastConsumedSeq_;
        overview_.span=span;
    }
    for(int i=0;i<7;++i) {
        auto& r=rows[i];
        r.available=!r.series.Empty() && std::isfinite(r.series.Back()) && r.series.Back()>=0;
        r.peak=overview_.stats[i].peak;
    }
    for(int i:{3,5}) rows[i].ceiling=rows[i+1].ceiling=std::max({1.f,rows[i].peak,rows[i+1].peak});

    auto dl=GetWindowDrawList();
    const auto mouse=GetIO().MousePos;
    int peakHover=-1;
    bool pickedPeak=false;
    if(peak && showCharts_) {
        for(int i=0;i<7;++i) {
            const auto when=overview_.stats[i].peakTime;
            if(when<0) continue;
            PushID(i);
            SetCursorScreenPos({peakX-col+em(.45f),top+h*i});
            const bool hit=clearButton("##peak",{col-em(.45f),h});
            if(IsItemHovered() || IsItemFocused()) peakHover=i;
            if(IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                SetTooltip("%s peak   %.1f s ago\nClick to inspect all readings at this sample.",rows[i].label,elapsedSec_-when);
            if(hit) {
                pinnedTime_=pinnedTime_==when?-1:when;
                pickedPeak=true;
            }
            PopID();
        }
    }
    float inspect=pinnedTime_;
    if(showCharts_ && x1>x0) {
        timeGrid(x0,x1,top,top+7*h,span,axis,paused_.load());
        SetCursorScreenPos({x0,top});
        const bool activated=clearButton("##inspect-time",{x1-x0,7*h});
        const bool enter=IsItemFocused() && (IsKeyPressed(ImGuiKey_Enter,false) || IsKeyPressed(ImGuiKey_KeypadEnter,false));
        if(!hCpu_.Empty() && (enter || (activated && GetCurrentContext()->NavActivateId==GetItemID()))) {
            inspect=pinnedTime_=pinnedTime_<0?elapsedSec_:-1;
        } else if(IsItemHovered(ImGuiHoveredFlags_NoNavOverride) && !hCpu_.Empty()) {
            const float pixel=span/(x1-x0);
            const int lane=std::clamp(int((mouse.y-top)/h),0,6);
            const float sample=timeline::pick(rows[lane].series,breaks_,elapsedSec_-(x1-mouse.x)*pixel,pixel);
            if(activated) pinnedTime_=sample==pinnedTime_?-1:sample;
            inspect=pinnedTime_>=0?pinnedTime_:sample;
        }
        // Keep stepping a pinned time even when mouse input hides the
        // keyboard focus marker. Never steal arrows from a dialog or editor.
        const bool canStep=page_==0 && !GetIO().WantTextInput && !showCommandPalette_
                            && !IsPopupOpen(nullptr,ImGuiPopupFlags_AnyPopup);
        if(pickedPeak && pinnedTime_>=0) {
            FocusWindow(GetCurrentWindow());
            SetFocusID(GetItemID(),GetCurrentWindow());
        }
        if(canStep && (pinnedTime_>=0 || IsItemFocused() || GetIO().KeyCtrl) && !hCpu_.Empty()) {
            SetKeyOwner(ImGuiKey_LeftArrow,GetItemID());
            SetKeyOwner(ImGuiKey_RightArrow,GetItemID());
            int step=IsKeyPressed(ImGuiKey_RightArrow,ImGuiInputFlags_Repeat,GetItemID())-IsKeyPressed(ImGuiKey_LeftArrow,ImGuiInputFlags_Repeat,GetItemID());
            if(step) {
                NavMoveRequestCancel();
                if(!IsItemFocused()) {
                    FocusWindow(GetCurrentWindow());
                    SetFocusID(GetItemID(),GetCurrentWindow());
                }
                int first=timeline::lowerBound(hCpu_,elapsedSec_-span);
                int n=timeline::lowerBound(hCpu_,pinnedTime_<0?elapsedSec_:pinnedTime_);
                pinnedTime_=timeline::time(hCpu_,std::clamp(n+step,first,hCpu_.Size()-1));
            }
        }
        if (!IsPopupOpen("",ImGuiPopupFlags_AnyPopup) && IsKeyPressed(ImGuiKey_Escape)) inspect=pinnedTime_=-1;
        if(pinnedTime_>=0) inspect=pinnedTime_;
        if(inspect>=0) {
            float x=x1-(elapsedSec_-inspect)*(x1-x0)/span;
            dl->AddLine({x,top},{x,top+7*h},color(theme.textPrimary),1.5f);
        }
    }
    overviewStatus_[0]=0;
    if(!axis && showCharts_) {
        if(inspect>=0) std::snprintf(overviewStatus_,sizeof(overviewStatus_),"%s-%.1fs",pinnedTime_>=0?"Pin ":"",elapsedSec_-inspect);
        else std::snprintf(overviewStatus_,sizeof(overviewStatus_),"%.0f s",span);
    }
    char title[48];
    if(inspect>=0) std::snprintf(title,sizeof(title),"%s-%.1f s",pinnedTime_>=0?"Pin  ":"",elapsedSec_-inspect);
    else std::snprintf(title,sizeof(title),"%s",paused_.load()?"Last":"Current");
    if(axis) {
        if(valueX-start.x>width(title)+width("Resource")+em(.75f)) textAt({start.x,start.y+em(.3f)},"Resource",theme.textSecondary);
        textAt({valueX,start.y+em(.3f)},title,inspect>=0?theme.textPrimary:theme.textSecondary,true);
        if(mean) textAt({meanX,start.y+em(.3f)},"Sample avg",theme.textSecondary,true);
        if(peak) textAt({peakX,start.y+em(.3f)},"Peak",theme.textSecondary,true);
        if(detail) textAt({dataEdge+em(1.6f),start.y+em(.3f)},"Latest sample",theme.textSecondary);
    }

    PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
    for (int i=0;i<7;++i) {
        const auto& r=rows[i];
        const float y=top+i*h,mid=y+h/2;
        const bool lower=i==4 || i==6;
        SetCursorScreenPos({start.x,y});
        PushID(i);
        if (Selectable("##reading",false,0,{showCharts_?x0-start.x:w,h})) {
            requestedTab_=r.page;
            pinnedTime_=-1;
        }
        if (!lower) dl->AddLine({start.x,y},{edge,y},color(theme.border));
        if(icons && i<3) glyph(r.page,{start.x+em(.25f),mid-em(.57f)},em(1.14f),r.ink);
        if(icons && i>=3) {
            auto center=ImVec2(start.x+em(.82f),mid);
            const float dir=lower?-1:1;
            auto head=center+ImVec2(0,dir*em(.43f));
            dl->AddLine(center-ImVec2(0,dir*em(.43f)),head,color(r.ink),2);
            for (int sign:{-1,1}) dl->AddLine(head,head+ImVec2(em(.3f)*sign,-dir*em(.3f)),color(r.ink),2);
        }
        const bool hot=IsItemHovered()||IsItemFocused();
        textAt({start.x+em(icons?2.f:.12f),mid-em(.5f)},r.label,hot?r.ink:theme.textPrimary);
        const float reading=inspect>=0?timeline::read(r.series,inspect):r.available?r.series.Back():-1;
        char v[32];
        const bool valid=reading>=0 && std::isfinite(reading);
        if (!lastConsumedSeq_) std::snprintf(v,sizeof(v),"Waiting");
        else if (i==2 && inspect<0 && d.gpu.pending) std::snprintf(v,sizeof(v),"Waiting");
        else if (!valid) std::snprintf(v,sizeof(v),"%s",i==2&&!plan_.gpu?"Disabled":"No data");
        else formatReading(v,reading,r.rate());
        const bool large=valid && !r.rate() && h>=em(2.75f) && !tight;
        if (large) PushFont(fontKpi_);
        textAt({valueX,mid-GetFontSize()*.5f},v,valid?theme.textPrimary:theme.textSecondary,true);
        if (large) PopFont();
        auto statistic=[&](float x,float value,bool highlight) {
            formatReading(v,value,r.rate());
            textAt({x,mid-em(.5f)},value>=0?v:"-",highlight?r.ink:theme.textSecondary,true);
        };
        if(mean) statistic(meanX,overview_.stats[i].mean,false);
        if(peak) statistic(peakX,r.peak,peakHover==i || (pinnedTime_>=0 && overview_.stats[i].peakTime==pinnedTime_));
        if(detail) {
            char desc[64];
            const char* field=sampleDetail(i,d,r.available,desc);
            const float left=dataEdge+em(1.6f);
            textAt({left,mid-em(.5f)},field,theme.textSecondary);
            textAt({edge,mid-em(.5f)},desc,theme.textPrimary,true);
        }
        if(showCharts_) {
            const float pad=std::min(h*.24f,em(.56f));
            float base=lower?y:y+h;
            trace(r,breaks_,{x0,lower?y+h-pad:y+pad},{x1,base+(r.rate()?0:-pad)},elapsedSec_,span,highContrast_,inspect);
            if(lower) dl->AddLine({x0,y},{x1,y},color(theme.textSecondary));
        }
        if (IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            BeginTooltip();Text("Open %s",pageName(r.page));
            char desc[64];
            const char* field=sampleDetail(i,d,r.available,desc);
            Text("Latest sample   %s  %s",field,desc);
            if (i==2 && d.gpu.sequence) {
                using namespace std::chrono;
                Text("Last GPU read   %.0f ms ago    %.1f ms query",
                     duration<double, std::milli>(steady_clock::now()-d.gpu.completed).count(),
                     duration<double, std::milli>(d.gpu.completed-d.gpu.started).count());
            }
            if (i==3 || i==4) TextUnformatted("Adapter counters can reset when an interface restarts.");
            if (i==2) TextUnformatted("First GPU");
            if (r.peak>=0 && (peak||showCharts_)) {
                formatReading(v,r.peak,r.rate());Text("Peak over %.0f s   %s",span,v);
                formatReading(v,r.ceiling,r.rate());Text("Scale   0 to %s",v);
            }
            EndTooltip();
        }
        PopID();
    }
    SetCursorScreenPos({start.x,top+7*h}); Dummy({1,1});
    PopStyleVar();
    if(overviewProcesses_) renderOverviewProcesses();
}

void App::renderOverviewProcesses() {
    using namespace ImGui;
    const auto& t=Theme::Current();
    const auto& snapshot=uiData_.process;
    auto& leaders=overview_.leaders;
    const float w=GetContentRegionAvail().x;
    const bool pid=w>=em(29), io=w>=em(49), threads=w>=em(61);
    const bool brief=GetContentRegionAvail().y<em(9);
    const float row=em(compactRows_ || brief?1.6f:2.05f);
    const bool traffic=w>=em(76) && trafficEnabled_.load();
    const float minWidth=em(16);
    const bool narrow=w<minWidth;
    const auto start=GetCursorScreenPos();
    const float edge=start.x+w-em(.35f);
    const float send=edge, receive=send-em(8.65f);
    const float writing=traffic?receive-em(8.65f):edge, reading=writing-em(9.25f);
    const float threadX=io?reading-em(9.25f):edge;
    const float resident=threads?threadX-em(7.f):threadX;
    const float cpu=resident-em(narrow?5.65f:7.2f);
    const float pidX=cpu-em(w>em(36)?9.f:5.f);
    const float nameEnd=(pid?pidX-em(6.75f):cpu-em(4.2f));
    auto dl=GetWindowDrawList();
    const float top=start.y+em(.45f);
    dl->AddLine({start.x,top},{edge,top},color(t.border));
    const float titleY=top+em(.7f);
    const char* title=rankByMemory_?"Top processes by RAM":"Top processes by CPU";
    if(!brief) textAt({start.x,titleY},w<em(21)?"Latest processes":title,t.textPrimary);
    if(!brief && w>=em(21)) {
        char status[80];
        if(w>=em(38) && snapshot.totalThreads>0)
            std::snprintf(status,sizeof(status),"Latest sample    %d threads",snapshot.totalThreads);
        else std::snprintf(status,sizeof(status),"Latest sample");
        textAt({edge,titleY},status,t.textSecondary,true);
    }
    float y=brief?top+em(.12f):titleY+em(1.2f);
    const float headY=y+row*.5f-em(.5f);
    textAt({start.x,headY},brief?(w<em(29)?"Latest":"Latest processes"):"Name",t.textSecondary);
    if(traffic) {
        const auto& network=uiData_.network;
        const bool ack=network.trafficKind=="tcp_ack";
        const bool cached=network.trafficStatus.starts_with("cached");
        textAt({receive,headY},ack?"TCP in":cached?"In (cached)":"Net in",t.textSecondary,true);
        textAt({send,headY},ack?"TCP acked":cached?"Out (cached)":"Net out",t.textSecondary,true);
    }
    if(pid) textAt({pidX,headY},"PID",t.textSecondary,true);
    if(threads) textAt({threadX,headY},"Threads",t.textSecondary,true);
    if(io) {
        textAt({reading,headY},"I/O read",t.textSecondary,true);
        textAt({writing,headY},"I/O write",t.textSecondary,true);
    }
    auto sort=[&](const char* label,float x,bool memory) {
        SetCursorScreenPos({x-width(label)-em(.45f),y});
        PushID(label);
        if(clearButton("##order",{width(label)+em(.75f),row})) rankByMemory_=memory;
        const bool active=rankByMemory_==memory;
        textAt({x,headY},label,active || IsItemHovered()?t.textPrimary:t.textSecondary,true);
        if(active) dl->AddLine({x-width(label),y+row-2},{x,y+row-2},color(memory?Theme::AccentBlue:Theme::AccentInk),2);
        hint(memory?"Rank by resident memory":"Rank by CPU use");
        PopID();
    };
    sort("CPU",cpu,false);
    sort(narrow?"RAM":"Resident",resident,true);
    y+=row;
    if(overview_.rankedSample!=lastConsumedSeq_ || leaders.byMemory!=rankByMemory_) {
        leaders.rank(snapshot,rankByMemory_);
        overview_.rankedSample=lastConsumedSeq_;
    }
    // At short heights keep a few entries reachable via the page scrollbar.
    const float remaining=GetContentRegionAvail().y+GetCursorScreenPos().y-y;
    const int fit=std::clamp(int((remaining-2)/row),brief?2:3,8);
    PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
    for(int n=0;n<std::min(fit,leaders.count);++n,y+=row) {
        const auto& p=snapshot.processes[leaders.rows[n]];
        SetCursorScreenPos({start.x,y});
        PushID(p.pid);
        PushID(int(p.startTime)); PushID(int(p.startTime>>32));
        if(Selectable("##process",false,0,{w,row})) {
            selectProcess(p.pid);
            requestedTab_=8;
        }
        const float ty=y+(row-em(1))*.5f;
        char value[40];
        if(IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            BeginTooltip();
            TextUnformatted(p.name.c_str());
            Text("PID %d   Open in Processes",p.pid);
            EndTooltip();
        }
        const char* name=p.name.empty()?"Unknown":p.name.c_str();
        RenderTextEllipsis(dl,{start.x,ty},{nameEnd,ty+em(1)},nameEnd,nameEnd,name,name+std::strlen(name),nullptr);
        auto number=[&](float x,int k) {
            std::snprintf(value,sizeof(value),"%d",k);
            textAt({x,ty},k>0?value:"-",t.textSecondary,true);
        };
        if(pid) number(pidX,p.pid);
        if(threads) number(threadX,p.threads);
        if(w>em(36) && p.cpuRateKnown && std::isfinite(p.cpuPercent)) {
            const float a=pidX+em(1.f), b=cpu-em(4.2f), cy=y+row*.5f;
            dl->AddRectFilled({a,cy-em(.13f)},{b,cy+em(.13f)},color(t.border));
            dl->AddRectFilled({a,cy-em(.13f)},{a+(b-a)*std::clamp(p.cpuPercent/100.f,0.f,1.f),cy+em(.13f)},color(Theme::AccentInk));
        }
        std::snprintf(value,sizeof(value),"%.1f%%",p.cpuPercent);
        textAt({cpu,ty},p.cpuRateKnown && std::isfinite(p.cpuPercent)?value:"-",t.textPrimary,true);
        textAt({resident,ty},p.residentKnown?Theme::FormatBytes(p.memoryBytes,value,sizeof(value)):"-",t.textPrimary,true);
        if(io) {
            textAt({reading,ty},p.ioRateKnown?Theme::FormatRate(float(p.readBytesPerSec),value,sizeof(value)):"-",t.textSecondary,true);
            textAt({writing,ty},p.ioRateKnown?Theme::FormatRate(float(p.writeBytesPerSec),value,sizeof(value)):"-",t.textSecondary,true);
        }
        if(traffic) {
            const auto* flow=OverviewLeaders::traffic(p,uiData_.network);
            textAt({receive,ty},flow?Theme::FormatRate(float(flow->receivedBytesPerSec),value,sizeof(value)):"-",t.textSecondary,true);
            textAt({send,ty},flow?Theme::FormatRate(float(flow->ackedBytesPerSec),value,sizeof(value)):"-",t.textSecondary,true);
        }
        PopID();PopID();PopID();
    }
    if(!leaders.count) {
        textAt({start.x,y+em(.35f)},lastConsumedSeq_>1?"No measurements":"Waiting for data",t.textSecondary);
        y+=row;
    }
    SetCursorScreenPos({start.x,y}); Dummy({1,1});
    PopStyleVar();
}

// Use the rendered labels for the cutoff so every page keeps its last tab reachable.
void App::sectionPicker(const char* id, int& selected, const char* const* labels, int count) {
    using namespace ImGui;
    const float w=GetContentRegionAvail().x;
    float needed=0;
    for (int i=0;i<count;++i) needed+=width(labels[i])+em(1.48f);
    PushID(id);
    if (w<needed) selected=choice("##section",selected,labels,count,w);
    else {
        for (int i=0;i<count;++i) {
            if(i) SameLine(0,em(.23f));
            if (switcher(labels[i],selected==i,{width(labels[i])+em(1.25f),GetFrameHeight()}))
                selected=i;
        }
    }
    PopID();
}

void App::renderSettings() {
    using namespace ImGui;
    constexpr const char* sections[]={"Appearance","Sampling","Mini view","Privacy","Shortcuts"
#ifdef _WIN32
        ,"Gaming HUD"
#endif
    };
    sectionPicker("##settings-section",settingsPage_,sections,IM_ARRAYSIZE(sections));
    PushID(settingsPage_);
    BeginChild("##settings-body",{0,0});
    Spacing();
    if(settingsPage_!=4) subdued("Changes apply to this session.");
    Spacing();
    const auto heading=[](const char* s) { Spacing();TextColored(Theme::TextSecondary(),"%s",s);Separator(); };
    auto toggle=[](const char* title, std::atomic<bool>& target) {
        bool enabled=target.load();
        if (Checkbox(title,&enabled)) target.store(enabled);
    };
    const bool preview=(settingsPage_==0 || settingsPage_==2) && GetContentRegionAvail().x>=em(43);
    if(preview) BeginChild("##controls",{em(21),0});
    auto label=[](const char* s) {
        AlignTextToFramePadding();TextUnformatted(s);
        if (GetContentRegionAvail().x>=em(18.5f)) SameLine(em(9));
    };
    switch(settingsPage_) {
    case 0: {
        heading("Text and color");
        const char* themes[]={"Dark","Light"};
        const char* sizes[]={"100%","125%","150%","175%","200%"};
        label("Theme");
        const bool dark=choice("##theme",!darkMode_,themes,2,em(8))==0;
        label("Text size");
        const int zoom=100+25*choice("##size",(zoom_-100)/25,sizes,5,em(8));
        if (dark!=darkMode_ || zoom!=zoom_) {
            darkMode_=dark;zoom_=zoom;styleDirty_=true;
        }
        if (Checkbox("High contrast",&highContrast_)) styleDirty_=true;
        heading("Overview");
        Checkbox("Show live charts",&showCharts_);
        Checkbox("Show peaks when space allows",&showPeak_);
        Checkbox("Use shorter rows",&compactRows_);
        Checkbox("Show top processes",&overviewProcesses_);
        Checkbox("Sidebar when space allows",&sidebarOpen_);
        Spacing();
        if (Button("Reset appearance")) {
            darkMode_=showCharts_=showPeak_=overviewProcesses_=styleDirty_=true;
            zoom_=100;highContrast_=compactRows_=false;sidebarOpen_=true;
        }
        break;
    }
    case 1: {
        heading("Live measurements");
        const char* speeds[]={"250 ms","0.5 seconds","1 second","2 seconds","5 seconds"};
        constexpr std::array ms{250,500,1000,2000,5000};
        static_assert(ms.size()==std::size(speeds));
        const int current=sampleIntervalMs_.load();
        auto it=std::find(ms.begin(),ms.end(),current);
        const int index=it==ms.end()?2:static_cast<int>(it-ms.begin());
        label("Sample interval");
        const int next=ms[choice("##speed",index,speeds,static_cast<int>(ms.size()),em(9))];
        if (next!=current) {
            sampleIntervalMs_.store(next);
            sampleClock_.interrupt();
        }
        label("Chart window");
        chartRange();
        subdued("Longer intervals reduce background work. Short bursts can fall between samples.");
        heading("Session history");
        toggle("Keep snapshots in memory",dbEnabled_);
        BeginDisabled(!dbEnabled_.load());
        int ticks=dbIntervalTicks_.load();
        SetNextItemWidth(std::min(em(15),GetContentRegionAvail().x));
        if (SliderInt("##ticks",&ticks,1,60,"Samples per snapshot   %d",ImGuiSliderFlags_AlwaysClamp))
            dbIntervalTicks_.store(std::clamp(ticks,1,60));
        TextWrapped("About %.4g seconds between snapshots. Live charts and encrypted history have separate intervals.",
                    next*dbIntervalTicks_.load()/1000.);
        EndDisabled();
        if (sink_ && next>plan_.intervalMs)
            TextWrapped("The vault can record only once per live sample. Its target is %d ms.",plan_.intervalMs);
        heading("Notifications");
        toggle("Desktop alerts",desktopNotifEnabled_);
        subdued("Your OS may keep notifications. Messages omit names, paths and readings.");
        if (Button("Edit alert rules")) requestedTab_=10;
        break;
    }
    case 2: {
        heading("Floating window");
        Checkbox("Keep on top",&miniOnTop_);
        SetNextItemWidth(std::min(em(16), GetContentRegionAvail().x));
        SliderInt("##mini-opacity", &miniOpacity_, 20, 100, "Opacity   %d%%", ImGuiSliderFlags_AlwaysClamp);
        Checkbox("Fade over readings", &miniFade_);
        subdued("Hover the grip or either button to restore the chosen opacity.");
        subdued("Choose which readings appear in the compact window.");
        const char* options[]={"CPU","Memory","GPU","Disk read and write","Network traffic","Battery","Health and latency"};
        for(int i=0;i<7;++i) Checkbox(options[i],&miniRows_[i]);
        Spacing();
        if (Button("Open mini view")) setMiniHudMode(true);
        break;
    }
#ifdef _WIN32
    case 5: {
        gameHud_.settings(uiData_, paused_.load());
        break;
    }
#endif
    case 3: {
        heading("Storage");
        TextColored(historyFailed()?Theme::AccentRed:Theme::AccentCyan,"%s",storageLabel());
        if(sink_) {
            TextWrapped("%llu rows committed. Target interval %d ms, up to %u rows per detail group.",
                (unsigned long long)sink_->committed(),plan_.intervalMs,plan_.limit);
            TextWrapped("Process details %s. Endpoints %s.",plan_.processes?"on":"off",plan_.endpoints?"on":"off");
        } else if (unlocked_) subdued("Saved history is open for viewing. Live measurements stay in memory.");
        else subdued("Nothing is recorded to disk. To record encrypted history, start with a vault and its pinned key.");
        if (Button("Open history")) requestedTab_=11;
        heading("Network access");
        if (!plan_.traffic) toggle("Request live process rates",trafficEnabled_);
        else TextUnformatted("Process rates requested at launch");
        subdued("Visible sockets can still include addresses with rates off. Access depends on system permissions.");
        if (plan_.estats) TextWrapped("Windows TCP statistics were requested at launch. Counters may stay enabled until each socket closes.");
        TextWrapped("Active network probe is %s.",netProbe_.isEnabled()?"on":"off");
        if(Button("Review network access")) requestedTab_=4;
        heading("Issue reports");
        subdued("Preview the issue codes in Diagnostics. Nothing is sent automatically.");
        if(Button("Preview issue codes")) {
            issuePreview_=ReportExporter::buildMarkdownReport(uiData_,true);requestedTab_=1;
        }
        break;
    }
    case 4: {
        heading("Keyboard");
        for(auto [key,action]:{std::pair{"Ctrl+K","Find a page or action"},
            {"Ctrl+F","Filter processes"},{"Shift+F10","Process actions"},{"Ctrl+,","Open settings"},{"Ctrl+M","Switch mini view"},{"Ctrl+P","Pause or resume"},
            {"Ctrl++ / -","Change text size"},{"Ctrl+0","Reset text size"},{"Tab","Next control"},
            {"Shift+Tab","Previous control"},{"Arrows","Move within a list"},{"Enter","Choose an item"},
            {"Space","Toggle a control"},{"Escape","Cancel or close"}}) {
            TextColored(Theme::AccentCyan,"%s",key);
            if(GetContentRegionAvail().x>em(15)) SameLine(em(6.5f));
            PushTextWrapPos(GetCursorPosX()+std::max(em(4),GetContentRegionAvail().x-em(.65f)));
            TextUnformatted(action);
            PopTextWrapPos();
        }
        Spacing();
        subdued("On Overview, click a peak or trace or use Ctrl+Left to inspect a sample. Use Left and Right to step, then Escape to return to live.");
        subdued("In Find, start with @ to include process names. Pausing stops active probes. Resume leaves them off.");
        break;
    }
    }
    if(preview) {
        EndChild();
        SameLine(0,em(1.8f));
        BeginChild("##appearance-preview");
        heading(settingsPage_==0?"Overview preview":"Mini view preview");
        if(settingsPage_==0) {
            // Reuse the actual view and its layout thresholds. Disable clicks
            // so a preview cannot unexpectedly navigate away from Settings.
            BeginDisabled();
            PushStyleVar(ImGuiStyleVar_Alpha,1.f);
            BeginChild("##preview",{0,std::min(GetContentRegionAvail().y,em(22))});
            renderOverviewTab();
            EndChild();
            PopStyleVar();
            EndDisabled();
        } else {
            renderMiniReadings();
        }
        EndChild();
    }
    EndChild();
    PopID();
}
