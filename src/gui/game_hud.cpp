#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <evntrace.h>
#include "game_hud.h"
#include "game_frames.h"
#include "core/metrics.h"
#include "imgui.h"
#include <cstdio>
#include <filesystem>
#include <utility>
#include <cwchar>

namespace {
struct Handle {
    HANDLE h{};
    Handle() = default;
    explicit Handle(HANDLE value) : h(value) {}
    Handle(const Handle&) = delete;
    ~Handle() { close(); }
    void close() { if (h && h!=INVALID_HANDLE_VALUE) CloseHandle(h); h=nullptr; }
};

uint64_t counter(bool frequency=false) {
    LARGE_INTEGER q{};
    if (frequency) QueryPerformanceFrequency(&q);
    else QueryPerformanceCounter(&q);
    return static_cast<uint64_t>(q.QuadPart);
}

bool matches(HANDLE process, uint64_t birth) {
    FILETIME created{}, ended{}, kernel{}, user{};
    return process && birth && WaitForSingleObject(process,0)==WAIT_TIMEOUT &&
        GetProcessTimes(process,&created,&ended,&kernel,&user) &&
        ((uint64_t(created.dwHighDateTime)<<32)|created.dwLowDateTime)==birth;
}

bool traceAllowed() {
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    for (DWORD group : {544u,559u}) { // Administrators, Performance Log Users
        PSID sid=nullptr;
        BOOL member=FALSE;
        if (AllocateAndInitializeSid(&nt,2,SECURITY_BUILTIN_DOMAIN_RID,group,0,0,0,0,0,0,&sid)) {
            const BOOL ok=CheckTokenMembership(nullptr,sid,&member);
            FreeSid(sid);
            if (ok && member) return true;
        }
    }
    return false;
}

// Match the published Intel x64 console asset, keeping an open, non-write,
// non-delete shared handle through launch. Never search PATH for a helper.
bool verified(HANDLE file) {
    LARGE_INTEGER size{};
    if (file==INVALID_HANDLE_VALUE || !GetFileSizeEx(file,&size) || size.QuadPart!=980320) return false;
    std::vector<UCHAR> bytes(static_cast<size_t>(size.QuadPart));
    DWORD got=0;
    if (!ReadFile(file,bytes.data(),DWORD(bytes.size()),&got,nullptr) || got!=bytes.size()) return false;
    constexpr std::array<UCHAR,32> known{
        0x80,0x9c,0x33,0x96,0x27,0x13,0x6c,0xb6,0x18,0xb1,0xc7,0x02,0xa3,0x30,0x04,0x56,
        0x14,0xd9,0x0b,0xed,0x42,0xa9,0xa4,0xc7,0x4f,0x0d,0x81,0x7d,0x81,0x42,0x84,0x5a};
    std::array<UCHAR,32> digest{};
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0) return false;
    const auto result=BCryptHash(alg,nullptr,0,bytes.data(),got,digest.data(),DWORD(digest.size()));
    BCryptCloseAlgorithmProvider(alg,0);
    return result>=0 && digest==known;
}

struct Profiler {
    Handle pipe, process, job;
    DWORD threadId{};
    std::wstring session;
    rm::game::FrameStream stream;
    const char* status = nullptr;
    explicit Profiler(unsigned pid) : stream(pid,counter(true)) {}

    const char* start(DWORD pid) {
        if (!traceAllowed()) return "FPS needs Windows Performance Log Users or administrator access.";
        wchar_t module[32768]{};
        const auto len=GetModuleFileNameW(nullptr,module,DWORD(std::size(module)));
        if (!len || len>=std::size(module)) return "Cannot locate the FPS helper.";
        const auto path=std::filesystem::path(module).parent_path()/L"PresentMon"/L"PresentMon-2.6.1-x64.exe";
        Handle image(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
        if (!verified(image.h)) return "FPS helper missing or different from the verified Intel 2.6.1 release.";
        SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
        Handle out, input;
        input.h=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,OPEN_EXISTING,0,nullptr);
        if (input.h==INVALID_HANDLE_VALUE || !CreatePipe(&pipe.h,&out.h,&sa,512*1024) ||
            !SetHandleInformation(pipe.h,HANDLE_FLAG_INHERIT,0)) return "FPS pipe unavailable.";
        job.h=CreateJobObjectW(nullptr,nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job.h || !SetInformationJobObject(job.h,JobObjectExtendedLimitInformation,&limits,sizeof(limits)))
            return "Cannot isolate the FPS helper.";
        session=L"Nerkuri.GameHUD."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(counter());
        std::wstring args=L"\""+path.wstring()+L"\" --process_id "+std::to_wstring(pid)+
            L" --output_stdout --track_frame_type --qpc_time --no_track_input --no_track_gpu"
            L" --terminate_on_proc_exit --no_console_stats --session_name "+session;
        STARTUPINFOEXW si{};
        si.StartupInfo.cb=sizeof(si);
        si.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput=input.h;
        si.StartupInfo.hStdOutput=si.StartupInfo.hStdError=out.h;
        SIZE_T space=0;
        InitializeProcThreadAttributeList(nullptr,1,0,&space);
        std::vector<unsigned char> buf(space);
        si.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
        if (!InitializeProcThreadAttributeList(si.lpAttributeList,1,0,&space)) return "Cannot limit helper handles.";
        HANDLE handles[]{input.h,out.h};
        PROCESS_INFORMATION pi{};
        const bool ok=UpdateProcThreadAttribute(si.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                handles,sizeof(handles),nullptr,nullptr) &&
            CreateProcessW(path.c_str(),args.data(),nullptr,nullptr,TRUE,
                CREATE_NO_WINDOW|EXTENDED_STARTUPINFO_PRESENT|CREATE_SUSPENDED,
                nullptr,path.parent_path().c_str(),&si.StartupInfo,&pi);
        DeleteProcThreadAttributeList(si.lpAttributeList);
        if (!ok) return "Windows could not start PresentMon.";
        Handle thread(pi.hThread);
        process.h=pi.hProcess;
        if (!AssignProcessToJobObject(job.h,process.h) || ResumeThread(thread.h)==DWORD(-1)) {
            TerminateProcess(process.h,1);
            process.close();
            return "Windows could not supervise PresentMon.";
        }
        threadId=pi.dwThreadId;
        return nullptr;
    }

    void drain() {
        if (!process.h) return;
        char text[16384];
        DWORD remaining=0;
        if (!PeekNamedPipe(pipe.h,nullptr,0,nullptr,&remaining,nullptr)) return;
        while (remaining) {
            DWORD n=0;
            if (!ReadFile(pipe.h,text,std::min(remaining,DWORD(sizeof(text))),&n,nullptr) || !n) break;
            stream.feed({text,n});
            remaining-=n;
        }
    }

    ~Profiler() {
        if (!process.h) return;
        // PresentMon filters its message queue by HWND. Thread messages
        // can succeed without ever reaching its shutdown handler.
        bool posted=false;
        for (int i=0;i<100 && WaitForSingleObject(process.h,10)==WAIT_TIMEOUT;++i) {
            drain();
            if (posted) continue;
            HWND w=nullptr;
            while ((w=FindWindowExW(HWND_MESSAGE,w,L"PresentMon",L"PresentMonWnd"))) {
                DWORD pid=0;
                if (GetWindowThreadProcessId(w,&pid)==threadId && pid==GetProcessId(process.h)) {
                    posted=PostMessageW(w,WM_QUIT,0,0)!=0;
                    break;
                }
            }
        }
        DWORD exit=0;
        if (WaitForSingleObject(process.h,0)==WAIT_TIMEOUT) {
            job.close();
            WaitForSingleObject(process.h,250);
        } else if (GetExitCodeProcess(process.h,&exit) && exit<0x80000000u) {
            return; // Clean shutdown or a handled initialization error.
        }
        // A crash or forced job shutdown can leave a live trace. Only
        // address the unique session name handed to this child.
        struct SessionInfo { EVENT_TRACE_PROPERTIES p; wchar_t name[1024]; } info{};
        info.p.Wnode.BufferSize=sizeof(info);
        info.p.LoggerNameOffset=offsetof(SessionInfo,name);
        ControlTraceW(0,session.c_str(),&info.p,EVENT_TRACE_CONTROL_STOP);
    }
};

LRESULT CALLBACK overlayProc(HWND window,UINT msg,WPARAM w,LPARAM l) {
    if (msg==WM_NCHITTEST) return HTTRANSPARENT;
    if (msg==WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg==WM_ERASEBKGND) return 1;
    return DefWindowProcW(window,msg,w,l);
}
HWND overlayWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc=overlayProc;
    wc.hInstance=GetModuleHandleW(nullptr);
    wc.lpszClassName=L"Nerkuri.GameHUD";
    if (!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    return CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,
        wc.lpszClassName,L"Gaming HUD",WS_POPUP,0,0,1,1,nullptr,nullptr,wc.hInstance,nullptr);
}

const ProcessInfo* target(const MetricData& data,int pid,uint64_t birth) {
    for (const auto& p:data.process.processes) if (p.pid==pid && p.startTime==birth) return &p;
    return nullptr;
}

std::wstring modelName(const std::string& name) {
    if (name.empty()) return L"Unavailable";
    std::wstring text(name.size(),L'\0');
    int n=MultiByteToWideChar(CP_UTF8,0,name.data(),int(name.size()),text.data(),int(text.size()));
    if (!n) return L"Unavailable";
    text.resize(n);
    return text;
}

const GpuInfo* adapterFor(const MetricData& data,const ProcessInfo* process,uint64_t pinned) {
    if (data.gpu.pending || data.gpu.failed || !data.gpu.supported) return nullptr;
    const uint64_t id=pinned ? pinned : (process ? process->busiestAdapter : 0);
    if (id) {
        for (const auto& g:data.gpu.gpus) if (g.adapterId==id) return &g;
        return nullptr;
    }
    // A single installed adapter can be named even when the game is
    // idle. Never guess the active GPU on a hybrid system.
    return data.gpu.gpus.size()==1 ? &data.gpu.gpus.front() : nullptr;
}
} // namespace

struct GameHud::State {
    Handle game;
    HWND overlay{};
    ULONGLONG next{};
    std::unique_ptr<Profiler> profiler;
    rm::game::Rates rates;
    HFONT font{}, number{};
    int size{};
    ~State() {
        if (overlay) DestroyWindow(overlay);
        if (font) DeleteObject(font);
        if (number) DeleteObject(number);
    }
    struct Line {
        wchar_t value[256]{};
        COLORREF color{};
        bool headline{};
    };
    void draw(HWND window,const GameHud& hud,const MetricData& data,const ProcessInfo* p) {
        RECT r{};
        POINT origin{};
        if (!GetClientRect(window,&r) || !ClientToScreen(window,&origin) || r.right<160 || r.bottom<80) {
            ShowWindow(overlay,SW_HIDE);
            return;
        }
        const auto& f=hud.fields_;
        const auto* gpu=adapterFor(data,p,hud.pinnedAdapter_);
        constexpr COLORREF mint=RGB(155,241,197), paper=RGB(223,231,236), apricot=RGB(248,200,145);
        std::array<Line,14> lines{};
        int count=0;
        auto line=[&](COLORREF color,const wchar_t* format,auto... values) {
            auto& row=lines[count++];
            row.color=color;
            _snwprintf_s(row.value,std::size(row.value),_TRUNCATE,format,values...);
        };
        auto numberOrDash=[](double value,const wchar_t* format) -> std::wstring {
            if (!std::isfinite(value) || value<0) return L"—";
            wchar_t temp[40]{};
            swprintf_s(temp,format,value);
            return temp;
        };
        const bool measuring=profiler && !profiler->status;
        if (measuring) {
            if (rates.frames) {
                if (f.fps || f.low) {
                    std::wstring title;
                    if (f.fps) title=numberOrDash(rates.presented,L"%.0f FPS");
                    if (f.low) {
                        if (!title.empty()) title+=L"   ";
                        title+=L"1% low "+numberOrDash(rates.low1>0 ? rates.low1 : -1,L"%.0f");
                    }
                    line(mint,L"%ls",title.c_str());
                    lines[0].headline=true;
                }
                if (f.display) line(paper,L"Displayed   %ls    Drops   %u",
                    numberOrDash(rates.displayed>0 ? rates.displayed : -1,L"%.0f FPS").c_str(),rates.drops);
                if (f.split) {
                    if (rates.split) line(mint,L"App   %.0f    Generated   %.0f FPS",rates.appDisplayed,rates.generated);
                    else line(paper,L"App / generated   —");
                }
                if (f.timing) line(apricot,L"Mean   %.1f ms    P99   %.1f ms",rates.meanMs,rates.p99Ms);
            } else if (f.anyFrame()) {
                line(mint,L"Waiting for frames");
            }
        }
        if (f.resolution) line(paper,L"Client   %ld × %ld",r.right,r.bottom);
        if (!measuring && f.anyFrame() && hud.frames_) {
            const bool denied=profiler && profiler->status && std::string_view(profiler->status).starts_with("FPS needs");
            line(apricot,L"%ls",denied ? L"FPS access denied" : profiler ? L"FPS unavailable" : L"Restart for FPS");
        }
        if (f.cpu || f.gpu || f.ram) {
            std::wstring row;
            if (f.cpu) row+=L"CPU "+numberOrDash(p && p->cpuRateKnown ? p->cpuPercent : -1,L"%.0f%%");
            if (f.gpu) row+=(row.empty() ? L"GPU " : L"   GPU ")+numberOrDash(
                p && data.gpu.supported && !data.gpu.pending && !data.gpu.failed ? p->gpuPercent : -1,L"%.0f%%");
            if (f.ram) row+=(row.empty() ? L"RAM " : L"   RAM ")+numberOrDash(
                p && p->residentKnown ? p->memoryBytes/1073741824. : -1,L"%.1f GiB");
            line(paper,L"%ls",row.c_str());
        }
        if (f.cpuName) line(apricot,L"CPU   %ls",modelName(data.systemInfo.cpuModel).c_str());
        if (f.gpuName) line(mint,L"%ls   %ls",hud.pinnedAdapter_ ? L"Pinned GPU" : L"GPU",
            gpu ? modelName(gpu->name).c_str() : L"—");
        if (f.videoMemory) {
            if (gpu && gpu->memoryKnown && gpu->memoryTotal)
                line(paper,L"GPU memory   %.1f / %.1f GiB",gpu->memoryUsed/1073741824.,gpu->memoryTotal/1073741824.);
            else line(paper,L"GPU memory   —");
        }
        if (f.temperature || f.power || f.clocks) {
            std::wstring stats=hud.pinnedAdapter_ ? L"Pinned GPU" : L"GPU";
            if (f.temperature) stats+=L"   "+numberOrDash(gpu ? gpu->temperature : -1,L"%.0f °C");
            if (f.power) stats+=L"   "+numberOrDash(gpu ? gpu->powerWatts : -1,L"%.0f W");
            if (f.clocks) stats+=L"   "+numberOrDash(gpu && gpu->clockMHz>0 ? gpu->clockMHz : -1,L"%.0f MHz");
            line(apricot,L"%ls",stats.c_str());
        }
        if (!count) { ShowWindow(overlay,SW_HIDE); return; }

        const int dpiSize=MulDiv(16,GetDpiForWindow(window),96);
        const int units=5*count+8+(lines[0].headline ? 2 : 0);
        // Size the default panel for roughly one third of the client on large
        // displays. A small window still needs legible text.
        const int cap=std::max(13,int(r.right/(f.cpuName || f.gpuName ? 72 : 62)));
        const int requested=MulDiv(std::min(dpiSize,cap),hud.scale_,100);
        const int em=std::min({requested,cap*5/4,int(r.bottom*4/units),int(r.right/18)});
        if (em<10) { ShowWindow(overlay,SW_HIDE); return; }
        if (size!=em) {
            if (font) DeleteObject(font);
            if (number) DeleteObject(number);
            size=em;
            auto face=[](int px,int weight) {
                return CreateFontW(-px,0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,L"Segoe UI");
            };
            font=face(em,FW_MEDIUM);
            number=face(em*5/4,FW_BOLD);
        }
        const int width=std::min(int(r.right)-em,
            em*((f.cpuName || f.gpuName) ? 23 : (f.cpu || f.gpu || f.ram) ? 20 :
                (f.timing || f.display || f.split || f.videoMemory || f.clocks || f.power || f.temperature) ? 17 : f.low ? 17 : 12));
        const int height=(count*(em*5/4))+em+(lines[0].headline ? em/2 : 0);
        const int x=origin.x+((hud.corner_&1) ? r.right-width-em/2 : em/2);
        const int y=origin.y+((hud.corner_&2) ? r.bottom-height-em/2 : em/2);
        SetLayeredWindowAttributes(overlay,0,BYTE(hud.opacity_*255/100),LWA_ALPHA);
        SetWindowPos(overlay,HWND_TOPMOST,x,y,width,height,SWP_NOACTIVATE|SWP_SHOWWINDOW);
        HDC dc=GetDC(overlay);
        if (!dc) return;
        HDC mem=CreateCompatibleDC(dc);
        auto image=CreateCompatibleBitmap(dc,width,height);
        if (mem && image) {
            auto old=SelectObject(mem,image);
            RECT fill{0,0,width,height};
            SetDCBrushColor(mem,RGB(18,24,28));
            FillRect(mem,&fill,(HBRUSH)GetStockObject(DC_BRUSH));
            SetBkMode(mem,TRANSPARENT);
            int top=em/2;
            for (int i=0;i<count;++i) {
                auto& row=lines[i];
                SelectObject(mem,row.headline ? number : font);
                SetTextColor(mem,row.color);
                RECT area{em*3/4,top,width-em*3/4,top+em*5/4+(row.headline ? em/2 : 0)};
                DrawTextW(mem,row.value,-1,&area,DT_NOPREFIX|DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS);
                top=area.bottom;
            }
            BitBlt(dc,0,0,width,height,mem,0,0,SRCCOPY);
            SelectObject(mem,old);
        }
        if (image) DeleteObject(image);
        if (mem) DeleteDC(mem);
        ReleaseDC(overlay,dc);
    }
};

GameHud::GameHud() = default;
GameHud::~GameHud() = default;
void GameHud::stop() { state_.reset(); }

void GameHud::settings(const MetricData& data,bool paused) {
    using namespace ImGui;
    const auto* selected=target(data,target_,birth_);
    const std::string label=selected ? selected->name+"  ("+std::to_string(target_)+")" : "Select game window";
    SeparatorText("Game window");
    BeginDisabled(active());
    SetNextItemWidth(GetContentRegionAvail().x);
    if (BeginCombo("##game",label.c_str())) {
        std::vector<DWORD> windows;
        EnumWindows([](HWND w,LPARAM arg)->BOOL {
            if (IsWindowVisible(w) && !GetWindow(w,GW_OWNER) && w!=GetShellWindow()) {
                DWORD pid=0;
                GetWindowThreadProcessId(w,&pid);
                reinterpret_cast<std::vector<DWORD>*>(arg)->push_back(pid);
            }
            return TRUE;
        },reinterpret_cast<LPARAM>(&windows));
        for (const auto& p:data.process.processes) {
            if (p.pid<=0 || !p.startTime || DWORD(p.pid)==GetCurrentProcessId() ||
                std::find(windows.begin(),windows.end(),DWORD(p.pid))==windows.end()) continue;
            PushID(p.pid);
            const auto title=p.name+"  ("+std::to_string(p.pid)+")";
            if (Selectable(title.c_str(), &p==selected)) {
                target_=p.pid; birth_=p.startTime; selected=&p; message_=nullptr;
            }
            PopID();
        }
        EndCombo();
    }
    Checkbox("Frame timing with PresentMon",&frames_);
    EndDisabled();
    auto& f=fields_;
    const bool timingRequested=frames_ && f.anyFrame();
    const bool empty=!timingRequested && !f.resolution && !f.anyResource();
    if (active()) {
        if (Button("Stop gaming HUD")) { stop(); message_=nullptr; }
    } else {
        BeginDisabled(!selected || paused || empty);
        if (Button("Start gaming HUD") && selected) {
            auto state=std::make_unique<State>();
            state->game.h=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,DWORD(target_));
            if (!matches(state->game.h,birth_)) message_="Cannot verify this process. Select a running game.";
            else if (!(state->overlay=overlayWindow())) message_="Windows could not create the overlay.";
            else {
                message_=nullptr;
                if (timingRequested) {
                    state->profiler=std::make_unique<Profiler>(unsigned(target_));
                    auto& profiler=*state->profiler;
                    profiler.status=profiler.start(DWORD(target_));
                    message_=profiler.status;
                }
                state_=std::move(state);
            }
        }
        EndDisabled();
    }
    if (message_) TextWrapped("%s",message_);
    if (active() && state_->rates.frames) {
        const auto& r=state_->rates;
        TextWrapped("Presented %.1f FPS",r.presented);
        if (r.displayed>0) TextWrapped("Displayed %.1f FPS",r.displayed);
    }
    if (empty) TextWrapped("Choose at least one reading below.");
    else if (paused) TextWrapped("Resume monitoring to start the HUD.");
    else TextWrapped("Visible over the selected window in windowed or borderless mode. Pause stops the HUD.");

    SeparatorText("Layout");
    const auto width=std::min(GetContentRegionAvail().x,GetFontSize()*25);
    SetNextItemWidth(width);
    if (BeginCombo("##presets","Apply a preset")) {
        if (Selectable("Compact")) {
            f=Fields{};
            f.display=f.split=f.resolution=f.cpu=f.gpu=f.ram=false;
            if (!frames_) f.cpu=f.gpu=f.ram=true;
        }
        if (Selectable("Balanced")) f=Fields{};
        if (Selectable("Hardware and frame times")) {
            f=Fields{};
            f.cpuName=f.gpuName=f.timing=f.videoMemory=f.temperature=f.power=f.clocks=true;
        }
        EndCombo();
    }
    const char* positions[]{"Top left","Top right","Bottom left","Bottom right"};
    SetNextItemWidth(width);
    Combo("##position",&corner_,positions,4);
    SetNextItemWidth(width);
    SliderInt("##game-opacity",&opacity_,25,100,"Opacity   %d%%",ImGuiSliderFlags_AlwaysClamp);
    SetNextItemWidth(width);
    SliderInt("##game-size",&scale_,80,160,"Text size   %d%%",ImGuiSliderFlags_AlwaysClamp);
    if (IsItemHovered()) SetTooltip("Text size is limited to fit the game window.");
    Checkbox("Client resolution",&f.resolution);

    const bool columns=GetContentRegionAvail().x>=GetFontSize()*41 && BeginTable("##game-fields",2);
    if (columns) TableNextColumn();
    SeparatorText("Frames");
    BeginDisabled(!frames_);
    Checkbox("Presented FPS",&f.fps);
    Checkbox("1% low",&f.low);
    Checkbox("Displayed FPS and drops",&f.display);
    Checkbox("App and generated FPS",&f.split);
    Checkbox("Mean and P99 frame time",&f.timing);
    EndDisabled();
    if (columns) TableNextColumn();
    SeparatorText("Game process");
    Checkbox("CPU use",&f.cpu);
    Checkbox("GPU use",&f.gpu);
    Checkbox("Resident memory",&f.ram);
    Checkbox("CPU model",&f.cpuName);
    if (columns) EndTable();

    SeparatorText("Graphics adapter");
    const auto* gpu=adapterFor(data,selected,pinnedAdapter_);
    const char* current=pinnedAdapter_ ? (gpu ? gpu->name.c_str() : "Pinned GPU unavailable") : "Game's busiest GPU";
    SetNextItemWidth(width);
    if (BeginCombo("##game-adapter",current)) {
        if (Selectable("Game's busiest GPU",!pinnedAdapter_)) pinnedAdapter_=0;
        for (size_t i=0;i<data.gpu.gpus.size();++i) {
            const auto& g=data.gpu.gpus[i];
            if (!g.adapterId) continue;
            const auto option=std::to_string(i+1)+"   "+g.name;
            if (Selectable(option.c_str(),pinnedAdapter_==g.adapterId)) pinnedAdapter_=g.adapterId;
        }
        EndCombo();
    }
    if (gpu) TextWrapped("%s",gpu->name.c_str());
    if (f.cpuName) TextWrapped("%s",data.systemInfo.cpuModel.c_str());
    Checkbox("GPU model",&f.gpuName);
    Checkbox("Dedicated memory",&f.videoMemory);
    Checkbox("Temperature",&f.temperature);
    Checkbox("Clock speed",&f.clocks);
    Checkbox("Power draw",&f.power);
    TextWrapped("Adapter readings cover the whole GPU. Game GPU use follows the process, including when an adapter is pinned.");
    if (active() && !f.anyFrame() && state_->profiler) {
        state_->profiler.reset();
        state_->rates={};
        message_=nullptr;
    }
    if (frames_) {
        if (active() && !state_->profiler && f.anyFrame())
            TextWrapped("Restart the HUD to enable frame capture.");
        if (TreeNode("How frame readings work")) {
            TextWrapped("Presented FPS and frame times use the busiest swap chain over one second. "
                "1%% low uses the slowest 1%% of present intervals over up to ten seconds, after 100 intervals. "
                "Displayed FPS includes generated frames. The split requires explicit Intel XeSS-FG or AMD AFMF tags. "
                "A dash means unavailable. Client size can differ from the internal render resolution. No frame log is saved.");
            TreePop();
        }
    }
}

void GameHud::update(const MetricData& data,bool paused) {
    if (!state_) return;
    auto& state=*state_;
    if (paused || !matches(state.game.h,birth_)) {
        stop();
        message_=paused ? "Stopped on pause. Start again after resuming." : "The selected process exited.";
        return;
    }
    HWND window=GetForegroundWindow();
    DWORD pid=0;
    if (window) GetWindowThreadProcessId(window,&pid);
    const bool show=pid==DWORD(target_) && !IsIconic(window);
    if (!show && IsWindowVisible(state.overlay)) ShowWindow(state.overlay,SW_HIDE);
    const auto now=GetTickCount64();
    if (now<state.next) return;
    state.next=now+210;
    if (auto* pm=state.profiler.get(); pm && !pm->status) {
        pm->drain();
        if (WaitForSingleObject(pm->process.h,0)!=WAIT_TIMEOUT) {
            pm->status=message_="PresentMon stopped. Check trace permissions or retry.";
            state.rates={};
        } else state.rates=pm->stream.snapshot(counter());
    }
    if (show) state.draw(window,*this,data,target(data,target_,birth_));
}
#endif
