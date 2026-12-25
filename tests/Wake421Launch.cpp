#include "Wake421Host.h"
#include <iterator>
#include <unordered_map>
#include "shell/AppResolver.h"
#include "shell/IconExtractor.h"
#include "shell/WindowTracker.h"
#include "Wake421Row.inc"

// A private COM/Toolhelp model. No real shortcuts, directories, tray icons, windows,
// client IDs, tokens or shell services are opened. Delays use a synthetic clock.
namespace world {
using namespace test421;
using std::wstring;
const wstring qq = LR"(X:\lab\A\QQ.exe)", relay = LR"(X:\lab\A\QQScLauncher.exe)";
const wstring other = LR"(X:\lab\B\QQ.exe)", link = LR"(X:\lab\Start\entry.lnk)";
const wstring arke = LR"(X:\lab\A\arke.exe)";
const wstring apps = LR"(shell:AppsFolder\Test.QQ)";
struct Process {
    DWORD pid{}, parent{};
    wstring image;
    bool denied{}, elevated{};
    DWORD birthday{};
};
std::vector<Process> processes;
std::vector<BackgroundTrayApp> cache;
size_t cursor{};
bool startFails{}, interrupted{}, native{}, decline{}, delay{}, defer{}, withdraw{};
unsigned plans{}, shellRejected{}, active{};
bool unreadable{}, missingLink{}, userCancel{}, providerEntered{};
DWORD revision{}, hostLevel{}, lowerAttempts{};
auto& shells = wire.shells;
auto& trays = wire.trays;
auto& sent = wire.sent;
auto& wrong = wire.wrong;
bool retarget = false, noFocus = false, switchOnEntry = false;
wstring stale;
template<class Row>
void setBirth(Row& row, DWORD birth) {
    if constexpr (requires { row.processBirth; }) row.processBirth = birth;
}
template<class Row>
DWORD getBirth(const Row& row) {
    if constexpr (requires { row.processBirth; }) return DWORD(row.processBirth);
    else return 0;
}
DWORD ready{};
wstring destination, launchArgs, expected, linkPath, linkArgs;
std::function<DWORD()> queued;
void begin(const wstring& path) {
    win(A).visible = win(B).visible = false;
    win(A).name = L"Chrome_WidgetWin_1";
    win(A).title = L"QQ";
    win(B).name = win(A).name;
    win(B).title = win(A).title;
    processes = {{105,0,LR"(X:\lab\unrelated.exe)"}};
    cache.clear();
    cursor = 0;
    startFails = interrupted = native = decline = delay = defer = withdraw = false;
    plans = shells = trays = sent = shellRejected = active = wrong = ready = 0;
    unreadable=missingLink=userCancel=providerEntered=false; revision=10; lowerAttempts=0;
    hostLevel=SECURITY_MANDATORY_MEDIUM_RID;
    destination.clear(); launchArgs.clear(); linkArgs.clear();
    expected = path; linkPath = relay;
    queued = {};
    stale.clear();
    retarget = noFocus = switchOnEntry = false;
}
DWORD id(HANDLE h) { return DWORD(reinterpret_cast<uintptr_t>(h)); }
Process* find(DWORD pid) {
    for (auto& p : processes) if (p.pid == pid) return &p;
    return nullptr;
}
void family(const wstring& path=qq,int helpers=4) {
    for (int n=0;n<helpers;n++) processes.push_back({DWORD(120+n),103,path});
    processes.push_back({103,5,path,false,false,3});
}
void row(DWORD pid,const wstring& path,const wstring& pin=L"qq",bool account=false) {
    auto& app = cache.emplace_back();
    app.exePath=path; app.pid=pid; app.pids.push_back(pid);
    app.pinKey=pin; app.name=pin; app.isMultiInstanceAccount=account;
}
void show() {
    if (!find(win(A).pid))
        processes.push_back({win(A).pid,5,expected == link || expected == relay || expected == apps ? qq : expected});
    win(A).visible = true;
    if (!noFocus) foreground = A;
}
DWORD shell(const wstring& path,const wstring& args) {
    ++shells; destination = path; launchArgs = args;
    if (_wcsicmp(expected.c_str(),path.c_str()) != 0) ++wrong;
    if (userCancel) { ++shellRejected; return ERROR_CANCELLED; }
    if (decline) { ++shellRejected; return ERROR_ACCESS_DENIED; }
    ++sent;
    if (delay) ready = DWORD(tick + 280);
    else if (!withdraw) show();
    return ERROR_SUCCESS;
}
bool dispatched() { return sent == 1 && !wrong && foreground == A && win(A).visible && errors.empty(); }
bool refused() { return !sent && !wrong && !shells && !trays && !win(A).focus && errors.size()==1; }
bool cycle(std::function<DWORD()> work) {
    if (defer) {
        if (queued) ++invalidCalls;
        queued = std::move(work);
        return true;
    }
    auto rc = work(); if (rc != ERROR_SUCCESS) ReportLaunchFailure(rc);
    return true;
}
BOOL next(PROCESSENTRY32W* pe) {
    if (cursor >= processes.size()) {
        lastError = interrupted ? ERROR_BAD_LENGTH : ERROR_NO_MORE_FILES;
        return FALSE;
    }
    auto& p = processes[cursor++];
    pe->th32ProcessID=p.pid; pe->th32ParentProcessID=p.parent;
    wcscpy_s(pe->szExeFile,std::filesystem::path(p.image).filename().c_str());
    return TRUE;
}
HANDLE open(DWORD,BOOL,DWORD pid) {
    auto p = find(pid);
    if (!p || p->denied) { lastError = p ? ERROR_ACCESS_DENIED : ERROR_INVALID_PARAMETER; return nullptr; }
    if (retarget && pid == 103) linkPath = LR"(X:\lab\B\QQScLauncher.exe)";
    return reinterpret_cast<HANDLE>(uintptr_t(pid));
}
BOOL image(HANDLE hp,DWORD,wchar_t* out,DWORD* count) {
    auto p = find(id(hp));
    if (!p || p->image.size() >= *count) return FALSE;
    wcscpy_s(out,*count,p->image.c_str()); *count = DWORD(p->image.size());
    return TRUE;
}
BOOL created(HANDLE hp,FILETIME* start,FILETIME*,FILETIME*,FILETIME*) {
    auto p=find(id(hp)); if (!p) return FALSE;
    *start = {p->birthday ? p->birthday : p->pid,0};
    return TRUE;
}
void advance(DWORD ms) {
    tick += ms;
    if (ready && tick >= ready) { ready = 0; show(); }
}
DWORD wait(HANDLE hp,DWORD ms) {
    advance(ms);
    return find(id(hp)) ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}
BOOL windows(WNDENUMPROC callback, LPARAM context) {
    for (HWND h : {B,A,modal}) if (win(h).pid && !callback(h,context)) return FALSE;
    return TRUE;
}
int title(HWND h,wchar_t* buff,size_t count) {
    wcsncpy_s(buff,count,win(h).title.c_str(),_TRUNCATE); return int(wcslen(buff));
}
struct LinkModel {
    HRESULT ActivateApplication(...) { ++invalidCalls; return E_FAIL; }
    HRESULT Load(const wchar_t*,DWORD) { return S_OK; }
    HRESULT GetArguments(wchar_t* b,size_t n) {
        if (unreadable) return E_FAIL;
        wcsncpy_s(b,n,linkArgs.c_str(),_TRUNCATE); return S_OK;
    }
    HRESULT GetPath(wchar_t* b,size_t n,void*,DWORD) { wcsncpy_s(b,n,linkPath.c_str(),_TRUNCATE); return S_OK; }
    HRESULT GetValue(const PROPERTYKEY&,PROPVARIANT*) { return E_FAIL; }
    HRESULT QueryInterface(...) { return S_OK; }
    HRESULT IsWindowOnCurrentVirtualDesktop(HWND,BOOL*) { return E_FAIL; }
};
}
namespace winrt {
template<typename T> struct com_ptr {
    world::LinkModel model;
    world::LinkModel* operator->() { return &model; }
    explicit operator bool() const { return true; }
    template<class U> com_ptr<U> try_as() const { return {}; }
    void** put() { return nullptr; }
};
struct handle {
    HANDLE h{};
    explicit handle(HANDLE raw=nullptr): h(raw) {}
    HANDLE get() const { return h; }
    void attach(HANDLE value) { h=value; }
    explicit operator bool() const { return h&&h!=INVALID_HANDLE_VALUE; }
};
}
namespace process_app_id { std::wstring Read(HANDLE,const std::wstring&) { return {}; } }
namespace workarea_logic {
std::wstring QueryProcessImagePathSafe(DWORD pid) {
    auto p=world::find(pid); return p && !p->denied ? p->image : world::stale;
}
}
namespace TrayBridge {
std::vector<BackgroundTrayApp> GetCachedBackgroundApps() { return world::cache; }
enum class TrayGesture { Wake, Single, Double };
#if !defined(WAKE421_BRIDGE)
bool ActivateOrLaunchBackgroundApp(const BackgroundTrayApp& app,HMONITOR,TrayGesture=TrayGesture::Wake,
                                   std::shared_ptr<const activation_policy::Intent> = {}) {
    using namespace world;
    ++trays;
    active = getBirth(app);
    if (app.pid != win(A).pid || _wcsicmp(app.exePath.c_str(),other.c_str())==0) ++wrong;
    if (native && app.pid == win(A).pid && find(app.pid) && !wrong) { ++sent; show(); }
    else Launcher::ReportTrayActionDenied();
    return true;
}
#else
#if WAKE421_ORIGINAL
bool ActivateOrLaunchBackgroundApp(const BackgroundTrayApp&, HMONITOR = nullptr);
#else
bool ActivateOrLaunchBackgroundApp(const BackgroundTrayApp&, HMONITOR = nullptr, TrayGesture = TrayGesture::Wake,
                                   std::shared_ptr<const activation_policy::Intent> = {});
#endif
void RecordUserTrayInteraction() {
    if (world::switchOnEntry) { test421::foreground = test421::B; ++test421::inputTime; }
}
#endif
}
std::wstring AppResolver::FriendlyNameForPath(const std::wstring&) { return L"Test"; }
bool AppResolver::ResolveAppExecAlias(const std::wstring&,std::wstring&,std::wstring&) { return false; }
bool AppResolver::ResolveAppsFolderLaunchInfo(const std::wstring&,std::wstring& exe,std::wstring& args,std::wstring*) {
    exe = world::linkPath; args = world::linkArgs; return true;
}
std::wstring AppResolver::ResolveShortcutTarget(const std::wstring&) { return world::linkPath; }
namespace {
void RelocateNewWindowToMonitorAsync(const ResolvedAppIdentity&,std::unordered_set<HWND>,HMONITOR,bool,Intent) {}
BOOL FakeShellExecute(SHELLEXECUTEINFOW* info) {
    if (info->lpVerb) ++test421::invalidCalls;
    const auto status = world::shell(info->lpFile,info->lpParameters ? info->lpParameters : L"");
    SetLastError(status);
    return status == ERROR_SUCCESS;
}
#define ShellExecuteExW FakeShellExecute
#include "Wake421Submit.inc"
#if defined(WAKE421_QUEUE)
#define CoInitializeEx queueFixture::init
#define CoUninitialize queueFixture::release
#include "Wake421Queue.inc"
#else
template<class Action>
bool QueueShellAction(Action action, const ResolvedAppIdentity&,std::unordered_set<HWND>, HMONITOR,bool,Intent) {
    ++world::plans; return world::cycle(std::move(action));
}
#endif
bool TryLaunchDeElevatedViaExplorerIfNeeded(const std::wstring&, const std::wstring&,
                                            const std::wstring&,bool& cancelled,bool* entered=nullptr) {
    if (entered) *entered=world::providerEntered;
    if (world::hostLevel>SECURITY_MANDATORY_MEDIUM_RID) ++world::lowerAttempts;
    cancelled=false;
    return false; // No real shell or privilege transitions in this test.
}
#include "Wake421DesktopSubmit.inc"
[[maybe_unused]] BOOL fixtureAttributes(LPCWSTR name,GET_FILEEX_INFO_LEVELS,void* out) {
    if (world::missingLink || _wcsicmp(name,world::link.c_str())) {
        SetLastError(ERROR_FILE_NOT_FOUND); return FALSE;
    }
    auto& data=*static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(out);
    data={}; data.dwFileAttributes=FILE_ATTRIBUTE_NORMAL;
    data.ftLastWriteTime.dwLowDateTime=world::revision;
    data.nFileSizeLow=125;
    return TRUE;
}
#define GetFileAttributesExW fixtureAttributes
DWORD LaunchAppsFolderItem(const std::wstring& id,const std::wstring& args) {
    return world::shell(L"shell:AppsFolder\\"+id,args);
}
DWORD QueryTokenIntegrityLevel(HANDLE hp) {
    if (world::id(hp)==101) return world::hostLevel; // Matches the synthetic handle used by the snippet.
    const auto p=world::find(world::id(hp));
    return p && p->elevated ? SECURITY_MANDATORY_HIGH_RID : SECURITY_MANDATORY_MEDIUM_RID;
}
}
#undef IID_PPV_ARGS
#define IID_PPV_ARGS(...) nullptr
#define CoCreateInstance(...) S_OK
inline HRESULT NoProperties() { return E_FAIL; }
#define SHGetPropertyStoreForWindow(...) NoProperties()
#define PropVariantInit(p) (*(p) = {})
#define PropVariantClear(p) ((void)0)
#define PKEY_AppUserModel_ID PROPERTYKEY{}
#if defined(WAKE421_DESKTOP)
#define EnumWindows isolated::enumerate
#define InternalGetWindowText GetWindowTextW
#else
#define GetWindowRect(h,p) ((*(p) = RECT{0,0,900,600}),TRUE)
#define EnumWindows world::windows
#define InternalGetWindowText world::title
#endif
#define EnumChildWindows(...) TRUE
#define OpenProcess world::open
#define CloseHandle(h) ((void)(h))
#define QueryFullProcessImageNameW world::image
#define CreateToolhelp32Snapshot(...) (world::startFails ? INVALID_HANDLE_VALUE : HANDLE(uintptr_t(10)))
#define Process32FirstW(s,pe) ((world::cursor=0),world::next(pe))
#define Process32NextW(s,pe) world::next(pe)
#define GetProcessTimes world::created
#define WaitForSingleObject world::wait
#define GetCurrentProcess() HANDLE(uintptr_t(101))
#if !defined(WAKE421_DESKTOP)
#define Sleep world::advance
#endif
#define CharLowerBuffW(p,n) std::transform(p,(p)+(n),p,[](wchar_t c){return wchar_t(towlower(c));})
#define GetFileAttributesW(path) ((path)[0] == L'X' || (path)[0] == L'x' ? FILE_ATTRIBUTE_NORMAL : INVALID_FILE_ATTRIBUTES)
#include "Wake421Resolver.inc"
#include "Wake421Metadata.inc"
#include "Wake421LaunchPath.inc"

#define MonitorFromRect(...) nullptr
#define MonitorFromWindow(...) nullptr
struct TrackFixture { std::vector<TrackedApp> apps{1}; HWND foreground{}; };
void gather(TrackFixture* ctx, HWND hwnd, std::wstring exe, const std::wstring& aumidLower,
            bool isBrowserExe = false, bool isPwa = false) {
    const size_t idx = 0;
    const auto host = Launcher::CurrentWindowKey(hwnd);
    const DWORD pid = host.pid;
    const activation_policy::WindowKey contentWindow{};
    PidMeta meta;
    if (exe.empty()) {
        std::unordered_map<DWORD,PidMeta> cacheHere;
        if (!QueryPidMetaCached(host, cacheHere, meta)) { ++test421::invalidCalls; return; }
    } else meta.exeLower = std::move(exe);
    std::wstring title = L"Test";
    #include "Wake421Collect.inc"
}
template<class Identity>
bool carriesArguments(const Identity& identity) {
    if constexpr (requires { identity.hasEntryArguments; }) return identity.hasEntryArguments;
    else return false;
}
template<class Window>
bool pinAccepts(const ResolvedAppIdentity& ident, const TrackedApp& app, const Window& w) {
#if !WAKE421_ORIGINAL
    (void)app;
    return AppResolver::MatchesActivationTarget(ident,w.exePathLower,w.aumidLower);
#else
    (void)w;
    return AppResolver::Matches(ident,app.exePathLower,app.aumidLower);
#endif
}
template<class Window>
bool browserProof(const Window& w, bool pwa) {
    if constexpr (requires { w.exePathLower; w.aumidLower; }) {
        return !w.exePathLower.empty() && (pwa ? w.aumidLower == L"pwa:fake" : w.aumidLower.empty());
    } else {
        return false;
    }
}


#if !defined(WAKE421_QUEUE) && !defined(WAKE421_BRIDGE)
int main() {
    using namespace world;
    using Launcher::Launch;
    run("cold-pin",false,[]{
        begin(arke);
        return Launch(arke) && dispatched() && shells == 1 && !trays;
    });
    run("matched-visible",false,[]{
        begin(arke); family(arke,0); win(A).visible = true;
        return Launch(arke) && foreground == A && win(A).focus == 1 && !shells && !trays && errors.empty();
    });
    run("same-name-other-install",false,[]{
        begin(arke); family(arke,0);
        processes.push_back({104,5,LR"(X:\lab\B\arke.exe)"});
        win(A).visible = win(B).visible = true;
        return Launch(arke) && foreground == A && win(A).focus == 1 && !shells && !trays && errors.empty();
    });
    run("pinned-native-tray",false,[]{
        begin(arke); family(arke,0); row(103,arke,L"arke"); native = true;
        return Launch(arke) && dispatched() && trays == 1 && !shells;
    });
    run("single-registered-activation",false,[]{
        const wstring single = LR"(X:\lab\A\Feishu.exe)";
        begin(single); family(single); row(103,single,L"feishu");
        return Launch(single) && dispatched() && shells == 1 && !trays;
    });
    run("qq-five-process-link",false,[]{
        begin(link); family();
        return Launch(link) && dispatched() && shells == 1 && !trays;
    });
    run("qq-five-process-relay",false,[]{
        begin(relay); family(); row(103,qq);
        return Launch(relay) && dispatched() && shells == 1 && !trays;
    });
    run("qq-five-process-apps",false,[]{
        begin(apps); family();
        return Launch(apps) && dispatched() && shells == 1 && !trays;
    });
    run("qq-prefer-existing-main",false,[]{
        begin(relay); family(); win(A).visible = true;
        return Launch(relay) && win(A).focus == 1 && foreground == A && !shells && !trays;
    });
    run("qq-raw-exe-not-single",false,[]{
        begin(qq); family(); row(103,qq); native = true;
        return Launch(qq) && dispatched() && trays == 1 && !shells;
    });
    run("qq-process-root-first",false,[]{
        begin(qq); family(); native = true;
        return Launch(qq) && dispatched() && trays == 1 && !shells;
    });
    run("qq-ignore-chat-child",false,[]{
        begin(relay); family();
        win(B).visible=true; win(B).title=L"Not the primary panel"; win(B).pid=120;
        return Launch(relay) && dispatched() && shells==1 && !trays;
    });
    run("qq-registered-delayed",false,[]{
        begin(link); family(); delay=true;
        return Launch(link) && dispatched() && !trays && shells==1;
    });
    run("qq-foreign-visible-alias",false,[]{
        begin(relay); family(); processes.push_back({104,5,other}); win(B).visible=true;
        return Launch(relay) && dispatched() && !trays && shells==1;
    });
    run("qq-nested-alias-other",true,[]{
        begin(qq); family(); native=true;
        processes.push_back({104,9,LR"(X:\lab\A\Portable\QQNT.exe)"}); win(B).visible=true;
        return Launch(qq) && dispatched() && trays==1 && !shells;
    });
    run("qq-adjacent-alias",false,[]{
        begin(qq);
        processes.push_back({103,9,LR"(X:\lab\A\QQNT.exe)"}); win(A).visible=true;
        return Launch(qq) && foreground==A && win(A).focus==1 && !trays && !shells;
    });
    run("weixin-different-folder",true,[]{
        begin(arke); const auto pin = AppResolver::ResolveConfigTarget(LR"(X:\lab\WX\Weixin.exe)");
        return AppResolver::MatchesTrayApp(pin,LR"(X:\lab\WX\WeChat.exe)",L"WeChat",L"weixin") &&
               !AppResolver::MatchesTrayApp(pin,LR"(X:\lab\WX\Other\WeChat.exe)",L"WeChat",L"weixin");
    });
    run("qq-foreign-cache-alias",false,[]{
        begin(relay); family(); processes.push_back({104,5,other}); row(104,other);
        return Launch(relay) && dispatched() && !trays && shells==1;
    });
    run("qq-foreign-snapshot-alias",false,[]{
        begin(relay); processes.push_back({104,5,other}); family();
        return Launch(relay) && dispatched() && !trays && shells==1;
    });
    run("qq-only-helper",false,[]{
        begin(relay); processes.push_back({104,5,LR"(X:\lab\A\QQHelper.exe)"});
        return Launch(relay) && dispatched() && shells == 1 && !trays;
    });
    run("wechat-root",false,[]{
        const wstring wx = LR"(X:\lab\A\Weixin.exe)";
        begin(wx); family(wx); native=true;
        return Launch(wx) && dispatched() && trays==1 && !shells;
    });
    for (const auto* exe : {L"Telegram.exe",L"Discord.exe",L"Leigod.exe",L"TIM.exe"}) {
        const auto name=std::string("native-")+Str::ToUtf8(exe);
        run(name.c_str(),false,[&]{
            const auto path = std::wstring(L"X:\\lab\\A\\") + exe;
            begin(path); family(path); native=true;
            return Launch(path) && dispatched() && trays==1 && !shells;
        });
    }
    run("different-argv",false,[]{
        begin(arke); family(arke,0); row(103,arke,L"arke"); win(A).visible = true;
        return Launch(arke,L"--profile=fake") && dispatched() && launchArgs==L"--profile=fake" &&
               shells == 1 && !trays && !win(A).focus;
    });
    run("cache-process-exited",true,[]{
        begin(arke); row(104,arke,L"arke");
        return Launch(arke) && dispatched() && !trays && shells == 1;
    });
    // A generic launcher is not a synonym for whichever product the user typed as its label.
    for(const auto& [tag,item] : std::vector<std::pair<const char*,wstring>>{
        {"host-app", LR"(X:\lab\A\app.exe)"}, {"host-client", LR"(X:\lab\A\client.exe)"},
        {"host-launcher", LR"(X:\lab\A\launcher.exe)"}, {"host-main", LR"(X:\lab\A\main.exe)"},
        {"host-relative", L"OtherSample.exe"}}) {
        run(tag,true,[&]{
            begin(item); processes.push_back({104,5,other}); win(B).visible=true; row(104,other);
            return Launch(item,L"",nullptr,L"QQ") && dispatched() && !trays && shells==1 && !win(B).focus;
        });
    }
    run("host-package-entry",true,[]{
        const wstring entry=LR"(shell:AppsFolder\LabPackage!Target)";
        begin(entry); linkPath=LR"(X:\windowsapps\A\Sample.exe)";
        processes.push_back({104,5,other}); win(B).visible=true;
        return Launch(entry,L"",nullptr,L"QQ") && dispatched() && !trays && shells==1 && !win(B).focus;
    });
    run("host-link-app",true,[]{
        begin(link); linkPath=LR"(X:\lab\A\app.exe)"; processes.push_back({104,5,other}); win(B).visible=true;
        return Launch(link,L"",nullptr,L"QQ") && dispatched() && !trays && shells==1 && !win(B).focus;
    });
    for(const auto& [tag,name] : std::vector<std::pair<const char*,wstring>>{
        {"host-exact-app",L"app.exe"},{"host-exact-client",L"client.exe"},
        {"host-exact-launcher",L"launcher.exe"},{"host-exact-main",L"main.exe"}}) {
        run(tag,false,[&]{
            const wstring item=LR"(X:\lab\A\)"+name;
            begin(item); family(item,0); processes.push_back({104,5,LR"(X:\lab\B\)"+name});
            win(A).visible=win(B).visible=true;
            return Launch(item) && foreground==A && win(A).focus==1 && !win(B).focus &&
                   !shells && !trays && errors.empty();
        });
    }
    run("host-renamed-exact-link",false,[]{
        begin(link); linkPath=LR"(X:\lab\A\app.exe)"; family(linkPath,0);
        processes.push_back({104,5,other}); win(A).visible=win(B).visible=true;
        return Launch(link,L"",nullptr,L"QQ") && foreground==A && win(A).focus==1 &&
               !win(B).focus && !shells && !trays && errors.empty();
    });
    run("host-tray",false,[]{
        const wstring item=LR"(X:\lab\A\app.exe)";
        begin(item); family(item,0); row(103,item,L"standalone"); native=true;
        return Launch(item) && dispatched() && !shells && trays==1;
    });
    run("host-ambiguous",true,[]{
        const wstring item=LR"(X:\lab\A\client.exe)";
        begin(item); family(item,0); processes.push_back({104,9,item});
        row(104,item,L"standalone#B",true); row(103,item,L"standalone#A",true); native=true;
        Launch(item); return refused() && !win(B).focus;
    });
    run("host-args-unreadable",true,[]{
        begin(link); linkPath=LR"(X:\lab\A\app.exe)"; unreadable=true; decline=true;
        processes.push_back({104,9,linkPath}); win(B).visible=true;
        Launch(link);
        return !sent && !trays && !wrong && shells==1 && !win(B).focus &&
               errors==std::vector<DWORD>{ERROR_ACCESS_DENIED};
    });
    run("host-args-preserve",false,[]{
        begin(link); linkPath=LR"(X:\lab\A\main.exe)"; linkArgs=L"--example=lab";
        processes.push_back({104,9,linkPath}); win(B).visible=true;
        return Launch(link) && dispatched() && !trays && shells==1 && !win(B).focus;
    });
    run("host-exact-registration",false,[]{
        begin(apps); linkPath=LR"(X:\windowsapps\A\app.exe)";
        const auto id=AppResolver::ResolveConfigTarget(LR"(shell:AppsFolder\Lab!A)",L"QQ");
        const auto accepts=[&](const wstring& appId) {
#if WAKE421_ORIGINAL
            return AppResolver::Matches(id,linkPath,appId);
#else
            return AppResolver::MatchesActivationTarget(id,linkPath,appId);
#endif
        };
        return accepts(L"Lab!A") && !accepts(L"Lab!B");
    });
    run("host-script-label",true,[]{
        const wstring item=LR"(X:\lab\A\python.exe)";
        begin(item); const auto id=AppResolver::ResolveConfigTarget(item,L"QQ");
#if WAKE421_ORIGINAL
        return !AppResolver::Matches(id,other,L"") && !AppResolver::Matches(id,item,L"");
#else
        return !AppResolver::MatchesActivationTarget(id,other,L"") &&
               !AppResolver::MatchesActivationTarget(id,item,L"");
#endif
    });
    run("renamed-pin",true,[]{
        begin(arke); processes.push_back({104,5,other}); win(B).visible=true; row(104,other);
        return Launch(arke,L"",nullptr,L"QQ") && dispatched() && !trays && shells == 1;
    });
    run("multi-account-cache",true,[]{
        begin(relay); family(); processes.push_back({104,9,qq});
        row(104,qq,L"qq#second",true); row(103,qq,L"qq#first",true);
        Launch(relay); return refused();
    });
    run("multi-account-no-cache",true,[]{
        begin(relay); family(); processes.push_back({104,9,qq});
        Launch(relay); return refused();
    });
    run("two-panels",true,[]{
        begin(relay); family(); processes.push_back({104,9,qq});
        win(A).visible=win(B).visible=true;
        Launch(relay); return refused();
    });
    run("permission-denied",true,[]{
        begin(relay); processes.push_back({103,9,qq,true});
        Launch(relay); return refused() && errors.front()==0xE001000Eu;
    });
    run("snapshot-failed",true,[]{
        begin(relay); family(); startFails=true;
        Launch(relay); return refused();
    });
    run("snapshot-cut-short",true,[]{
        begin(relay); family(); interrupted=true;
        Launch(relay); return refused();
    });
    run("relay-access-changed",true,[]{
        begin(relay); family(); defer=true; Launch(relay);
        if (!queued) return false;
        find(103)->denied=true; defer=false; cycle(std::exchange(queued,{}));
        return refused() && errors.front()==0xE001000Eu;
    });
    run("relay-reused",true,[]{
        begin(relay); family(); defer=true; Launch(relay);
        if (!queued) return false;
        find(103)->birthday=713; defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("relay-link-redirected",true,[]{
        begin(link); family(); defer=true; Launch(link);
        if (!queued) return false;
        linkPath=LR"(X:\lab\B\QQScLauncher.exe)"; defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("relay-late-existing-retarget",true,[]{
        begin(link); family(); defer=true; Launch(link);
        if (!queued) return false;
        linkPath=LR"(X:\lab\B\QQScLauncher.exe)"; win(A).visible=true;
        defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("relay-foreground-switch",true,[]{
        begin(relay); family(); defer=true; Launch(relay);
        if (!queued) return false;
        foreground=B; ++inputTime; defer=false; cycle(std::exchange(queued,{}));
        return !sent && !trays && !shells && foreground==B && errors.empty();
    });
    run("relay-click-twice",true,[]{
        begin(relay); family(); defer=true; Launch(relay); Launch(relay);
        if (!queued) return false;
        defer=false; cycle(std::exchange(queued,{}));
        return dispatched() && plans==1 && shells==1 && !trays;
    });
    run("relay-superseded-then-retry",true,[]{
        begin(relay); family(); defer=true; Launch(relay);
        if (!queued) return false;
        auto older=std::exchange(queued,{});
        (void)Launcher::BeginIntent();
        Launch(relay);
        if (!queued) return false;
        defer=false;
        cycle(std::move(older));
        cycle(std::exchange(queued,{}));
        return dispatched() && plans==2 && shells==1 && !trays;
    });
    run("relay-refused-once",true,[]{
        begin(relay); family(); decline=true;
        Launch(relay); return !sent && shells==1 && shellRejected==1 && !trays &&
            errors==std::vector<DWORD>{ERROR_ACCESS_DENIED};
    });
    run("relay-no-window",true,[]{
        begin(relay); family(); withdraw=true; Launch(relay);
        return sent==1 && shells==1 && !trays && errors.size()==1 && foreground==initial;
    });
    run("tracked-mixed-group",true,[]{
        begin(relay); TrackFixture frame;
        frame.apps[0].exePathLower=qq;
        gather(&frame,A,qq,L""); gather(&frame,B,other,L"");
        auto& app=frame.apps[0];
        const auto pin=AppResolver::ResolveConfigTarget(relay);
        return pinAccepts(pin,app,app.windows[0]) && !pinAccepts(pin,app,app.windows[1]);
    });
    run("tracked-browser-profile",false,[]{
        begin(arke); TrackFixture frame;
        gather(&frame,A,LR"(x:\lab\chrome.exe)",L"chrome.profile",true,false);
        gather(&frame,B,LR"(x:\lab\chrome.exe)",L"pwa:fake",true,true);
        const auto& all=frame.apps[0].windows;
        return browserProof(all[0],false) && browserProof(all[1],true);
    });
    run("relay-privilege-restricted",true,[]{
        begin(relay); family(); find(103)->elevated=true;
        Launch(relay); return refused() && errors.front()==0xE001000Eu;
    });
    run("relay-replacement-args",true,[]{
        begin(link); family(); defer=true; Launch(link);
        if (!queued) return false;
        linkArgs=L"--profile=changed"; defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("raw-appsfolder-no-relaunch",false,[]{
        begin(apps); family(); linkPath = qq; native = true;
        return Launch(apps) && dispatched() && trays==1 && !shells;
    });
    run("cold-appsfolder-preserved",false,[]{
        begin(apps); linkPath = qq;
        return Launch(apps) && dispatched() && !trays && shells==1;
    });
    run("visible-stale-path",true,[]{
        begin(arke); family(arke,0); processes.push_back({104,8,other,true}); stale = arke;
        win(A).visible=win(B).visible=true;
        return Launch(arke) && foreground==A && win(A).focus==1 && !trays && !shells;
    });
    run("visible-incomplete-path",true,[]{
        begin(arke); family(arke,0); processes.push_back({104,8,L"arke.exe"});
        win(A).visible=win(B).visible=true;
        return Launch(arke) && foreground==A && win(A).focus==1 && !trays && !shells;
    });
    run("renamed-pin-steam",true,[]{
        begin(arke); processes.push_back({104,5,LR"(X:\lab\B\Steam.exe)"}); win(B).visible=true;
        return Launch(arke,L"",nullptr,L"Steam") && dispatched() && !trays && shells==1;
    });
    run("tracked-stale-path",true,[]{
        begin(arke); TrackFixture frame;
        processes.push_back({104,8,other,true}); stale = arke;
        frame.apps[0].exePathLower=arke;
        gather(&frame,B,L"",L"");
        auto& app=frame.apps[0];
        const auto pin=AppResolver::ResolveConfigTarget(arke);
        return app.windows.size()==1 && !pinAccepts(pin,app,app.windows[0]);
    });
    run("fresh-live-proof",false,[]{
        begin(qq); family(); native=true;
        return Launch(qq) && dispatched() && trays==1 && !shells && active==3;
    });
    run("expired-generic-cache",true,[]{
        begin(qq); family(); native=true; row(103,qq); setBirth(cache.back(),13);
        return Launch(qq) && dispatched() && trays==1 && !shells && active==3;
    });
    run("expired-account-cache",true,[]{
        begin(qq); family(); native=true; row(103,qq,L"qq#stale",true); setBirth(cache.back(),13);
        Launch(qq); return refused();
    });
    run("relay-new-accounts",true,[]{
        begin(link); family(); defer=true; Launch(link);
        if (!queued) return false;
        row(103,qq,L"qq#first",true); row(103,qq,L"qq#second",true);
        defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("relay-late-link-change",true,[]{
        begin(link); family(); defer=true; Launch(link);
        if (!queued) return false;
        retarget=true;
        defer=false; cycle(std::exchange(queued,{}));
        return refused();
    });
    run("link-query-failed",true,[]{
        begin(link); linkPath=qq; unreadable=true; linkArgs=L"--profile=unreadable";
        processes.push_back({104,9,qq});
        win(B).visible=true;
        return Launch(link) && dispatched() && !trays && shells==1 && !win(B).focus;
    });
    run("link-wrong-profile-readable",false,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake";
        processes.push_back({104,9,qq});
        win(B).visible=true;
        return Launch(link) && dispatched() && !trays && shells==1 && !win(B).focus;
    });
    run("link-no-arguments",false,[]{
        begin(link); linkPath=qq; family(); win(A).visible=true;
        return Launch(link) && foreground==A && win(A).focus==1 && !trays && !shells;
    });
    run("link-profile-repeat",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; unreadable=defer=true;
        Launch(link); Launch(link); if (!queued) return false;
        defer=false; cycle(std::exchange(queued,{}));
        return dispatched() && plans==1 && shells==1 && !trays;
    });
    run("link-profile-retarget",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; defer=true;
        Launch(link); if (!queued) return false;
        linkPath=other; defer=false; cycle(std::exchange(queued,{}));
        return refused() && errors.front()==ERROR_FILE_INVALID;
    });
    run("link-profile-rewrite",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=first"; unreadable=defer=true;
        Launch(link); if (!queued) return false;
        ++revision; linkArgs=L"--profile=other";
        defer=false; cycle(std::exchange(queued,{}));
        return refused() && errors.front()==ERROR_FILE_INVALID;
    });
    run("link-profile-cleared",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; defer=true;
        Launch(link); if (!queued) return false;
        linkArgs.clear(); defer=false; cycle(std::exchange(queued,{}));
        return refused() && errors.front()==ERROR_FILE_INVALID;
    });
    run("link-profile-switch",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; defer=true;
        Launch(link); if (!queued) return false;
        foreground=B; ++inputTime; defer=false; cycle(std::exchange(queued,{}));
        return !sent && !trays && !shells && foreground==B && errors.empty();
    });
    run("link-profile-denied",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; decline=true;
        Launch(link);
        return !sent && !trays && shells==1 && shellRejected==1 &&
               errors==std::vector<DWORD>{ERROR_ACCESS_DENIED};
    });
    run("link-unreadable-denied",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; decline=unreadable=true;
        Launch(link);
        return !sent && !trays && shells==1 && shellRejected==1 &&
               errors==std::vector<DWORD>{ERROR_ACCESS_DENIED};
    });
    run("link-profile-missing",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; missingLink=true;
        Launch(link);
        return refused() && errors.front()==ERROR_FILE_NOT_FOUND;
    });
    run("link-profile-elevated-host",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; hostLevel=SECURITY_MANDATORY_HIGH_RID;
        Launch(link);
        return refused() && errors.front()==ERROR_ACCESS_DENIED && lowerAttempts==1;
    });
    run("link-profile-provider-uncertain",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; hostLevel=SECURITY_MANDATORY_HIGH_RID;
        providerEntered=true;
        Launch(link);
        return refused() && errors.front()==0xE0010009u && lowerAttempts==1;
    });
    run("link-profile-unverified-host",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; hostLevel=0;
        Launch(link);
        return refused() && errors.front()==ERROR_ACCESS_DENIED && lowerAttempts==0;
    });
    run("link-profile-cancel",true,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake"; userCancel=true;
        Launch(link);
        return !sent && !trays && shells==1 && shellRejected==1 && errors.empty();
    });
    run("link-profile-preserved",false,[]{
        begin(link); family(); win(A).visible=true;
        linkPath=qq; linkArgs=L"--profile=fake";
        return Launch(link) && dispatched() && !trays && shells==1 && !win(A).focus;
    });
    run("profile-identity-evidence",false,[]{
        begin(link); linkPath=qq; linkArgs=L"--profile=fake";
        return carriesArguments(AppResolver::ResolveConfigTarget(link)) &&
               carriesArguments(AppResolver::ResolveConfigTarget(apps)) &&
               !carriesArguments(AppResolver::ResolveConfigTarget(qq));
    });
    run("apps-profile-preserved",false,[]{
        begin(apps); family(); win(A).visible=true;
        linkPath=qq; linkArgs=L"--profile=fake";
        return Launch(apps) && dispatched() && !trays && shells==1 && !win(A).focus;
    });
    run("apps-starter-arguments",false,[]{
        begin(apps); family(); linkArgs=L"--profile=fake";
        return Launch(apps) && dispatched() && !trays && shells==1;
    });
    run("apps-protected-msix",false,[]{
        begin(apps);
        linkPath=LR"(X:\Program Files\WindowsApps\PackageFake\QQ.exe)";
        return Launch(apps) && dispatched() && !trays && shells==1;
    });
    run("apps-browser-pwa",false,[]{
        const wstring proxy=LR"(X:\lab\Browser\msedge_proxy.exe)";
        begin(proxy);
        linkPath=proxy; linkArgs=L"--app-id=fake --profile-directory=Default";
        return Launch(L"shell:AppsFolder\\Pwa.Test") && dispatched() && !trays &&
               launchArgs==linkArgs && shells==1;
    });
    run("apps-browser-no-bare-exe",false,[]{
        const wstring pwa=LR"(shell:AppsFolder\Pwa.Test)";
        begin(pwa);
        linkPath=LR"(X:\lab\Browser\msedge_proxy.exe)";
        return Launch(pwa) && dispatched() && !trays && shells==1;
    });
    run("starter-tim",false,[]{
        const wstring tim=LR"(X:\lab\A\TIM.exe)";
        begin(link); linkPath=LR"(X:\lab\A\TIMScLauncher.exe)";
        family(tim); win(A).title=L"TIM";
        return Launch(link) && dispatched() && shells==1 && !trays;
    });
    run("qqnt-login-panel",false,[]{
        const wstring entry=LR"(X:\lab\A\QQNT.exe)";
        begin(entry); family(entry); win(A).visible=true; win(A).title=L"QQ登录";
        return Launch(entry) && win(A).focus==1 && foreground==A && !shells && !trays;
    });
    run("unresolved-link-qq-label",true,[]{
        begin(link); linkPath.clear();
        processes.push_back({104,5,other}); win(B).visible=true;
        return Launch(link,L"",nullptr,L"QQ") && dispatched() && !trays && shells==1;
    });
    run("unresolved-appsfolder-label",true,[]{
        begin(apps); linkPath.clear();
        processes.push_back({104,5,other}); win(B).visible=true;
        return Launch(apps,L"",nullptr,L"QQ") && dispatched() && !trays && shells==1;
    });
    run("unresolved-pin-tray-key",true,[]{
        begin(link); linkPath.clear();
        const auto unknown=AppResolver::ResolveConfigTarget(link,L"QQ");
        return !AppResolver::MatchesTrayApp(unknown,other,L"QQ",L"qq#other");
    });
    run("ordinary-active-no-slot",false,[]{
        begin(arke); family(arke,0);
        return Launch(arke) && dispatched() && !trays && shells==1;
    });
    return finish();
}
#endif
