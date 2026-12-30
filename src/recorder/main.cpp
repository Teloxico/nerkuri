#include "recording.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <iostream>
#include <map>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <termios.h>
#include <unistd.h>
#endif

#include "password.h"

namespace {
using namespace rm::recorder;
using namespace std::literals;
using std::string_view;
constexpr auto usage = R"(nerkuri-recorder 1.2   encrypted local telemetry
  init   --vault NEW_DIR [--password-stdin]
  record --vault DIR --pin HEX [--metrics LIST] [--interval-ms N] [--period-ms GROUP=N,...]
         [--detail LIST] [--network-cache] [--duration-ms N] [--flush-ms N] [--max-mib N] [--rotate-mib N] [--expect RECEIPT]
         [--process-network [--endpoints] [--enable-estats]] [--processes] [--gpu] [--npu]
         [--history-ms N] [--history-limit N]
  stop   --vault DIR --pin HEX
  verify --vault DIR --pin HEX [--expect RECEIPT]
  export --vault DIR --pin HEX --output NEW_FILE --format csv|jsonl [--metrics LIST]
         [--schema basic|extended|timeline|traffic|endpoints|processes|gpu|npu] [--from-us N] [--until-us N] [--expect RECEIPT] [--password-stdin]

LIST is a comma-separated selection of cpu,memory,network,disk (default all).
Detail adds available breakdowns only for named, enabled groups. Export uses the
original columns by default. Use --schema extended for all detail fields.
--network-cache opts into Windows adapter caching with periodic reconciliation.
--rotate-mib seals encrypted segments without dropping old history.
--process-network records PID, name, visible socket counts and available rates.
--endpoints additionally records socket addresses. --enable-estats is for portable Windows builds,
requires existing administrator rights and can enable TCP counters until socket close.
--processes, --gpu and --npu collect process and device records. These extra streams default
to 5000 ms and at most 64 rows per type per sample. Timeline records include coverage.
Use the matching export schema. Totals and extra streams are exported independently.
Default period 1000 ms, minimum 250 ms (disk 1000). Flush every 5000 ms or at 192 rows.
Record runs until stopped unless duration is set. Times for export are UTC Unix
microseconds, start inclusive and end exclusive. Export creates a plaintext file.
Keep the enrollment pin independently. Never pass a password in arguments.
)";

void require(bool ok, const char* message = "invalid or missing option (see --help)") {
    if (!ok) throw std::invalid_argument(message);
}

#ifdef _WIN32
using Arg = const wchar_t*;
std::string utf8(std::wstring_view input) {
    if (input.empty()) return {};
    auto convert = [&](char* out,int n){
        return WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,input.data(),
                                   static_cast<int>(input.size()),out,n,nullptr,nullptr);
    };
    const int count = convert(nullptr,0);
    require(count>0);
    std::string result(count,'\0');
    require(convert(result.data(),count)==count);
    return result;
}
std::string arg(Arg input) { return utf8(input); }
std::atomic<bool> cancelled{false};
BOOL WINAPI onCtrl(DWORD type) {
    if (type!=CTRL_C_EVENT && type!=CTRL_BREAK_EVENT) return FALSE;
    cancelled.store(true);
    return TRUE;
}
#else
using Arg = const char*;
std::string arg(Arg input) { return input; }
volatile std::sig_atomic_t cancelled = 0;
void onSignal(int) { cancelled = 1; }
#endif

struct Options {
    std::map<std::string,Arg,std::less<>> values;
    Options(int argc, Arg const* argv) {
        for (int i=2; i<argc; ++i) {
            auto name = arg(argv[i]);
            require(name.starts_with("--") && !values.contains(name));
            if (name=="--password-stdin" || name=="--network-cache" || name=="--process-network" ||
                name=="--processes" || name=="--npu" || name=="--gpu" || name=="--endpoints" || name=="--enable-estats") values[name] = argv[i];
            else {
                require(++i<argc && !arg(argv[i]).starts_with("--") && argv[i][0]);
                values[name] = argv[i];
            }
        }
    }
    Arg take(string_view key) {
        const auto it = values.find(key);
        if (it==values.end()) return nullptr;
        auto value = it->second;
        values.erase(it);
        return value;
    }
    Path path(string_view key) {
        auto p = take(key);
        require(p);
        auto path = std::filesystem::absolute(Path(p));
#ifdef _WIN32
        require(path.root_name().native().size()==2 &&
                path.relative_path().native().find(L':')==std::wstring::npos,
                "use a local drive path without alternate streams");
#endif
        return path;
    }
    std::string get(string_view name) {
        auto value = take(name);
        return value ? arg(value) : "";
    }
    void done() const { require(values.empty()); }
};

int64_t number(string_view s, int64_t maximum=INT64_MAX) {
    int64_t n{};
    auto r = std::from_chars(s.data(),s.data()+s.size(),n);
    require(r.ec==std::errc{} && r.ptr==s.data()+s.size() && n>=0 && n<=maximum);
    return n;
}

template<class F> void list(string_view input, F parse) {
    std::array<bool,4> seen{};
    for (;;) {
        auto comma = input.find(',');
        auto item = input.substr(0,comma);
        auto equal = item.find('=');
        const auto pos = std::ranges::find(groups,item.substr(0,equal));
        require(pos!=groups.end());
        auto index = static_cast<size_t>(pos-groups.begin());
        require(!std::exchange(seen[index],true));
        parse(index, item.substr(equal==string_view::npos ? item.size() : equal));
        if (comma==string_view::npos) break;
        input.remove_prefix(comma+1);
    }
}
Selection selection(Options& opts) {
    Selection select;
    if (auto metrics = opts.take("--metrics")) {
        select.enabled.fill(false);
        list(arg(metrics),[&](size_t i, string_view value){
            require(value.empty());
            select.enabled[i] = true;
        });
    }
    return select;
}

Plan makePlan(Options& opts) {
    auto selected = selection(opts);
    Plan plan;
    if (auto p = opts.take("--interval-ms")) {
        auto period = number(arg(p),3600000);
        require(period>0);
        plan.periodMs.fill(static_cast<int>(period));
    }
    for (size_t i=0;i<groups.size();++i) if (!selected.enabled[i]) plan.periodMs[i] = 0;
    if (auto p = opts.take("--period-ms")) {
        list(arg(p),[&](size_t i, string_view value){
            require(!value.empty() && selected.enabled[i]);
            const auto period = number(value.substr(1),3600000);
            require(period>0);
            plan.periodMs[i] = static_cast<int>(period);
        });
    }
    if (auto p = opts.take("--detail")) {
        list(arg(p),[&](size_t i, string_view value){
            require(value.empty() && selected.enabled[i]);
            plan.detail[i] = true;
        });
    }
#ifdef _WIN32
    plan.networkCache = opts.take("--network-cache") != nullptr;
    require(!plan.networkCache || selected.enabled[static_cast<size_t>(Group::Network)]);
#endif
    auto& h=plan.history;
    h.traffic=opts.take("--process-network")!=nullptr;
    h.processes=opts.take("--processes")!=nullptr;
    h.gpu=opts.take("--gpu")!=nullptr;
    h.npu=opts.take("--npu")!=nullptr;
    h.endpoints=opts.take("--endpoints")!=nullptr;
    h.estats=opts.take("--enable-estats")!=nullptr;
    if (auto p=opts.take("--history-ms")) {
        require(h.enabled());
        h.intervalMs=static_cast<int>(number(arg(p),3600000));
    }
    if (auto p=opts.take("--history-limit")) {
        require(h.enabled());
        h.limit=static_cast<unsigned>(number(arg(p),256));
    }
    h.validate();
    if (auto p = opts.take("--duration-ms")) {
        plan.durationMs = number(arg(p),31536000000LL);
        require(plan.durationMs>0);
    }
    if (auto p = opts.take("--flush-ms")) plan.flushMs = static_cast<int>(number(arg(p),60000));
    if (auto p = opts.take("--max-mib")) {
        plan.maxBytes = static_cast<uint64_t>(number(arg(p),INT64_MAX>>20)) << 20;
        require(plan.maxBytes>0);
    }
    opts.done();
    return plan;
}

int run(int argc, Arg const* argv) {
    if (argc==1 || (argc==2 && arg(argv[1])=="--help")) {
        std::cout << usage;
        return 0;
    }
    auto command = arg(argv[1]);
    Options opts(argc,argv);
    auto root = opts.path("--vault");
    if (command=="init") {
        bool pipe = opts.take("--password-stdin");
        opts.done();
        Password password;
        password.read(pipe,"New passphrase: ");
        if (!pipe) {
            Password other;
            other.read(false,"Repeat passphrase: ");
            require(password.view()==other.view(),"passphrases differ");
        }
        auto pin = initialize(root,password.view());
        std::cout << "pin=" << pin << '\n';
        return 0;
    }
    Vault vault{root,opts.get("--pin"),opts.get("--expect")};
    require(vault.pin.size()==96,"supply the original 96-character public identity pin");
    Result result;
    if (command=="verify") {
        opts.done();
        auto receipt = verify(vault);
        std::cout << "receipt=" << receipt << '\n';
        return 0;
    } else if (command=="stop") {
        opts.done();
        require(vault.checkpoint.empty());
        requestStop(vault);
        std::cout << "stop requested\n";
        return 0;
    } else if (command=="record") {
        if (auto p=opts.take("--rotate-mib")) {
            vault.rotateBytes=static_cast<uint64_t>(number(arg(p),INT64_MAX>>20)) << 20;
            require(vault.rotateBytes>0);
        }
        auto plan = makePlan(opts);
        result = record(vault,plan,{},[]{ return cancelled != 0; });
        for (size_t i=0; i<groups.size(); ++i) {
            if (result.retired[i])
                std::cerr << "Stopped polling " << groups[i] << " ("
                          << states[static_cast<size_t>(*result.retired[i])] << ")\n";
        }
    } else if (command=="export") {
        auto out = opts.path("--output");
        auto format = opts.get("--format");
        require(format=="csv" || format=="jsonl");
        auto sel = selection(opts);
        sel.json = format=="jsonl";
        if (auto p = opts.take("--schema")) {
            auto schema = arg(p);
            auto it=std::ranges::find(historyNames,schema);
            if (it!=historyNames.end()) {
                require(std::ranges::all_of(sel.enabled,[](bool b){return b;}));
                sel.history=static_cast<HistoryType>(it-historyNames.begin());
            } else require(schema=="basic" || schema=="extended");
            sel.basicColumns = schema=="basic";
        }
        if (auto p = opts.take("--from-us")) sel.from = number(arg(p));
        if (auto p = opts.take("--until-us")) sel.until = number(arg(p));
        require(sel.from<sel.until);
        bool pipe = opts.take("--password-stdin");
        opts.done();
        Password password;
        password.read(pipe,"Passphrase: ");
        result = exportArchive(vault,password.view(),out,sel);
    } else throw std::invalid_argument("unknown command (see --help)");
    if (result.historyRows)
        std::cout << "history_rows=" << result.historyRows
                  << "\nhistory_missed=" << result.historyMissed
                  << "\ntraffic_status=" << result.trafficStatus << '\n';
    std::cout << "rows=" << result.rows << "\nmissed=" << result.missed
              << "\nreceipt=" << result.receipt << '\n';
    return 0;
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32) ||
        !SetConsoleCtrlHandler(onCtrl,TRUE)) return 1;
#else
int main(int argc, char** argv) {
    struct sigaction action{};
    sigemptyset(&action.sa_mask);
    action.sa_handler = onSignal;
    if (sigaction(SIGINT,&action,nullptr) || sigaction(SIGTERM,&action,nullptr)) return 1;
#endif
    try {
        return run(argc,argv);
    } catch (const std::filesystem::filesystem_error&) {
        std::cerr << "Recorder stopped. Check local paths, permissions and available space.\n";
    } catch (const std::exception& e) {
        std::cerr << "Recorder stopped. " << e.what() << '\n';
    }
    return 1;
}
