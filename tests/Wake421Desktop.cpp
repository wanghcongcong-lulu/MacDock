// Opt-in native integration. A new non-input desktop, and only two QA
// receivers launched from THIS binary. No inherited handles, shell, input,
// default-desktop enumeration, foreground grants, activation hacks or switches.
// All desktop-side API calls in this file precede the simulation macros.
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "shell/Launcher.h"
namespace isolated {
using namespace std;
constexpr wchar_t prefix[]=L"MD421_Wake_QA_";
constexpr wchar_t panelClass[]=L"MD421_OnlyOwnPanel";
constexpr wchar_t callbackClass[]=L"Chrome_StatusTrayWindow";
constexpr UINT resetCmd=WM_APP+180, queryCmd=WM_APP+181, stopCmd=WM_APP+182;
constexpr UINT receivedCmd=WM_APP+183, displayedCmd=WM_APP+184;
constexpr UINT_PTR lifetime=60, showTimer=61;
constexpr unsigned visible=1, active=2, focused=4, activated=8, gotFocus=16;
constexpr unsigned valid=0x40000000;
constexpr DWORD rights=DESKTOP_CREATEWINDOW|DESKTOP_READOBJECTS|DESKTOP_WRITEOBJECTS|DESKTOP_ENUMERATE;
HDESK desk{};
wstring path, name;
LONGLONG now() { LARGE_INTEGER value{}; QueryPerformanceCounter(&value); return value.QuadPart; }
double ms(LONGLONG origin) {
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
    return (now()-origin)*1000./frequency.QuadPart;
}
bool fixtureOnly() {
    wchar_t f[4]{}, p[2048]{};
    const auto n=GetModuleFileNameW(nullptr,p,ARRAYSIZE(p));
    if (!n || n>=ARRAYSIZE(p) ||
        GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE",f,ARRAYSIZE(f))!=1 || f[0]!=L'1') return false;
    path.assign(p,n);
    wchar_t rootDir[2048]{};
    const auto rn=GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE_DIR",rootDir,ARRAYSIZE(rootDir));
    if (rn>0 && rn<ARRAYSIZE(rootDir) && !path.starts_with(wstring(rootDir,rn))) return false;
    return filesystem::path(path).filename()==L"Wake421Live.exe";
}
bool isolatedDesktop() {
    if (!desk || GetThreadDesktop(GetCurrentThreadId())!=desk || !name.starts_with(prefix)) return false;
    wchar_t check[160]{};
    DWORD n{}; BOOL input=TRUE;
    return GetUserObjectInformationW(desk,UOI_NAME,check,sizeof(check),&n) && name==check &&
           GetUserObjectInformationW(desk,UOI_IO,&input,sizeof(input),&n) && !input;
}
namespace receiver {
HWND panel{}, callback{}, neutral{};
unsigned downs{}, accepts{}, rejects{}, events{};
DWORD delay{};
LONGLONG received{},displayed{};
bool display() {
    if (!isolatedDesktop() || !panel) return false;
    ShowWindow(panel,SW_SHOW);    // Only this child decides how to respond.
    SetActiveWindow(panel);      // Active window of this private thread, not the system foreground.
    SetFocus(panel);
    if (!displayed) displayed=now();
    return IsWindowVisible(panel)!=FALSE;
}
LRESULT CALLBACK procedure(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
    if (h==panel) {
        if (msg==WM_ACTIVATE && LOWORD(wp)!=WA_INACTIVE) events|=activated;
        if (msg==WM_SETFOCUS) events|=gotFocus;
    }
    if (h==callback && h) {
        if (msg==resetCmd) {
            if (!isolatedDesktop()) return 0;
            KillTimer(h,showTimer);
            ShowWindow(panel,SW_HIDE);
            // Hiding a window alone can leave a stale thread-active HWND.
            // Prove a genuine transition from this receiver's neutral window.
            SetActiveWindow(neutral);
            SetFocus(neutral);
            if (GetActiveWindow()!=neutral || GetFocus()!=neutral || IsWindowVisible(panel)) return 0;
            downs=accepts=rejects=events=0;
            received=displayed=0;
            delay=DWORD(wp);
            if (!SetTimer(h,lifetime,15000,nullptr)) return 0;
            return valid;
        }
        if (msg==receivedCmd) return received;
        if (msg==displayedCmd) return displayed;
        if (msg==queryCmd) {
            return valid | (IsWindowVisible(panel)?visible:0u) | (GetActiveWindow()==panel?active:0u) |
                   (GetFocus()==panel?focused:0u) | events | (downs<<8u) | (accepts<<16u) | (rejects<<24u);
        }
        if (msg==WM_APP+1) {
            if (!isolatedDesktop() || wp!=25) ++rejects;
            else if (lp==WM_LBUTTONDOWN) ++downs;
            else if (lp==WM_LBUTTONUP && downs>accepts) {
                if (!received) received=now();
                ++accepts;
                if (delay) {
                    if (!SetTimer(h,showTimer,delay,nullptr)) ++rejects;
                } else if (!display()) ++rejects;
            } else ++rejects;
            return 0;
        }
        if (msg==WM_TIMER && wp==showTimer) {
            KillTimer(h,showTimer);
            if (!display()) ++rejects;
            return 0;
        }
        if (msg==stopCmd || (msg==WM_TIMER && wp==lifetime)) {
            PostQuitMessage(msg==stopCmd?0:80);
            return 0;
        }
    }
    return DefWindowProcW(h,msg,wp,lp);
}
int run(const wchar_t* desktop) {
    name=desktop;
    desk=GetThreadDesktop(GetCurrentThreadId());
    if (!isolatedDesktop()) return 81;
    WNDCLASSW wc{};
    wc.hInstance=GetModuleHandleW(nullptr);
    wc.lpfnWndProc=procedure;
    wc.lpszClassName=panelClass;
    if (!RegisterClassW(&wc)) return 82;
    wc.lpszClassName=callbackClass;
    if (!RegisterClassW(&wc)) return 83;
    wc.lpszClassName=L"MD421_Neutral";
    if (!RegisterClassW(&wc)) return 88;
    neutral=CreateWindowExW(WS_EX_TOOLWINDOW,wc.lpszClassName,L"Neutral",WS_POPUP,16,16,40,40,
                            nullptr,nullptr,wc.hInstance,nullptr);
    if (!neutral || !isolatedDesktop()) return 89;
    ShowWindow(neutral,SW_SHOWNOACTIVATE);
    panel=CreateWindowExW(0,panelClass,L"QQ",WS_OVERLAPPEDWINDOW,100,100,700,500,
                          nullptr,nullptr,wc.hInstance,nullptr);
    callback=CreateWindowExW(WS_EX_TOOLWINDOW,callbackClass,L"QA",WS_POPUP,0,0,4,4,
                             nullptr,nullptr,wc.hInstance,nullptr);
    if (!panel || !callback || !SetTimer(callback,lifetime,15000,nullptr)) return 84;
    MSG msg{};
    while (GetMessageW(&msg,nullptr,0,0)>0) DispatchMessageW(&msg);
    const int rc=msg.message==WM_QUIT ? int(msg.wParam):85;
    KillTimer(callback,lifetime);
    KillTimer(callback,showTimer);
    DestroyWindow(callback);
    DestroyWindow(panel);
    DestroyWindow(neutral);
    return rc;
}
}
struct Peer {
    DWORD pid{},tid{};
    HWND panel{},callback{};
    HANDLE process{};
    bool alive() const { return process && WaitForSingleObject(process,0)==WAIT_TIMEOUT; }
    bool owns(HWND h) const {
        DWORD owner{};
        return h && alive() && isolatedDesktop() && GetWindowThreadProcessId(h,&owner)==tid && owner==pid;
    }
    bool validHandles() const { return panel!=callback && owns(panel) && owns(callback); }
    DWORD_PTR read(UINT msg,WPARAM value=0) const {
        DWORD_PTR result{};
        if (!validHandles() ||
            !SendMessageTimeoutW(callback,msg,value,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,250,&result)) return 0;
        return result;
    }
    unsigned query(UINT msg=queryCmd,WPARAM value=0) const { return unsigned(read(msg,value)); }
    bool launch() {
        if (!isolatedDesktop() || process || path.empty()) return false;
        auto cmd=L"\""+path+L"\" --receiver "+name;
        STARTUPINFOW si{sizeof(si)}; si.lpDesktop=name.data();
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(path.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                            nullptr,nullptr,&si,&pi)) return false;
        CloseHandle(pi.hThread);
        pid=pi.dwProcessId;tid=pi.dwThreadId;
        const bool kept=DuplicateHandle(GetCurrentProcess(),pi.hProcess,GetCurrentProcess(),&process,
                               PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,0)!=FALSE;
        CloseHandle(pi.hProcess);
        if (!kept) return false;
        auto started=now();
        while (alive() && ms(started)<5000 && isolatedDesktop()) {
            EnumDesktopWindows(desk,[](HWND h,LPARAM param)->BOOL {
                auto& peer=*reinterpret_cast<Peer*>(param);
                if (!peer.owns(h)) return TRUE;
                wchar_t cls[80]{};
                if (GetClassNameW(h,cls,ARRAYSIZE(cls))) {
                    if (!wcscmp(cls,panelClass)) peer.panel=h;
                    else if (!wcscmp(cls,callbackClass)) peer.callback=h;
                }
                return TRUE;
            },reinterpret_cast<LPARAM>(this));
            if (validHandles() && (query()&valid)) return true;
            Sleep(2);
        }
        return false;
    }
    DWORD finish() {
        if (!process) return 86;
        if (owns(callback)) PostMessageW(callback,stopCmd,0,0);
        DWORD result=87;
        if (WaitForSingleObject(process,16000)==WAIT_OBJECT_0) GetExitCodeProcess(process,&result);
        CloseHandle(process);process=nullptr;
        return result;
    }
};
Peer peerA,peerB;
HWND owner{};
unsigned violations{},pending{},postDown{},postUp{},otherPosted{},lostFocusRequests{};
bool shift{},again{};
LONGLONG firstSubmit{};
vector<DWORD> errors;
deque<pair<PTP_SIMPLE_CALLBACK,PVOID>> work;
bool owns(HWND h) {
    return h && (h==owner || h==peerA.panel || h==peerA.callback || h==peerB.panel || h==peerB.callback) &&
           isolatedDesktop() && (h==owner || peerA.owns(h) || peerB.owns(h));
}
// This non-input desktop never supplies the session foreground. Project only
// the real child thread's own visible/active/focused state for the test receipt.
HWND foreground() {
    if (shift) return peerB.panel;
    if (peerA.validHandles() && IsWindowVisible(peerA.panel)) {
        const auto flags=peerA.query();
        if ((flags&(valid|visible|active|focused))==(valid|visible|active|focused)) return peerA.panel;
    }
    return owner;
}
BOOL requestFocus(HWND) { ++lostFocusRequests; return FALSE; } // No attempt to take system foreground.
BOOL rejectShow(HWND,int) { ++violations; return FALSE; }
BOOL ignoreGrant(DWORD id) { return id==peerA.pid || id==peerB.pid; }
BOOL enumerate(WNDENUMPROC visit,LPARAM lp) {
    if (!peerA.validHandles() || !peerB.validHandles()) {++violations;return FALSE;}
    for (const auto h : {peerB.panel,peerA.panel}) if (!visit(h,lp)) return FALSE;
    return TRUE;
}
HWND nextMessage(HWND parent,HWND prior,LPCWSTR,LPCWSTR) {
    if (!peerA.validHandles() || !peerB.validHandles() || parent!=HWND_MESSAGE) {++violations;return nullptr;}
    if (!prior) return peerB.callback;
    return prior==peerB.callback ? peerA.callback : nullptr;
}
BOOL enqueue(PTP_SIMPLE_CALLBACK job,PVOID data,PTP_CALLBACK_ENVIRON) {
    work.emplace_back(job,data);
    return TRUE;
}
void repeat();
BOOL post(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
    if (!owns(h)) {++violations;return FALSE;}
    if (h==owner && (msg==Launcher::kLaunchFailed || msg==Launcher::kActivationReceipt))
        return PostMessageW(h,msg,wp,lp);
    if ((h!=peerA.callback && h!=peerB.callback) || msg!=WM_APP+1) {++violations;return FALSE;}
    if (h==peerB.callback) ++otherPosted;
    if (lp==WM_LBUTTONDOWN) ++postDown;
    if (lp==WM_LBUTTONUP) {
        ++postUp;
        if (!firstSubmit) firstSubmit=now();
    }
    const BOOL sent=PostMessageW(h,msg,wp,lp);
    if (sent && lp==WM_LBUTTONUP && again) {again=false;repeat();}
    return sent;
}
void pump() {
    while (!work.empty()) {
        auto item=work.front(); work.pop_front();
        item.first(nullptr,item.second);
    }
}
LRESULT CALLBACK sink(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
    if (h==owner && msg==Launcher::kLaunchFailed) {errors.push_back(DWORD(wp));return 0;}
    if (h==owner && msg==Launcher::kActivationReceipt) {++pending;return 0;}
    return DefWindowProcW(h,msg,wp,lp);
}
void drainOwner() {
    MSG msg{};
    while (PeekMessageW(&msg,owner,0,0,PM_REMOVE)) DispatchMessageW(&msg);
}
bool createOwner() {
    if (!isolatedDesktop()) return false;
    WNDCLASSW wc{}; wc.lpfnWndProc=sink; wc.hInstance=GetModuleHandleW(nullptr);
    wc.lpszClassName=L"MD421_QA_Owner";
    if (!RegisterClassW(&wc)) return false;
    owner=CreateWindowExW(WS_EX_TOOLWINDOW,wc.lpszClassName,nullptr,WS_POPUP,0,0,8,8,nullptr,nullptr,wc.hInstance,nullptr);
    return owner!=nullptr;
}
int evaluate(unsigned rounds);
int drive(unsigned rounds) {
    if (!SetThreadDesktop(desk) || !isolatedDesktop()) return 90;
    int result=91;
    if (createOwner() && peerA.launch() && peerB.launch()) result=evaluate(rounds);
    const auto a=peerA.finish(), b=peerB.finish();
    if (owner) DestroyWindow(owner);
    printf("driver=%d childA=%lu childB=%lu\n",result,a,b);
    return a||b ? 92:result;
}
}
int wmain(int argc,wchar_t** argv) {
    using namespace isolated;
    if (!fixtureOnly()) return 93;
    if (argc==3 && !wcscmp(argv[1],L"--receiver")) return receiver::run(argv[2]);
    if (argc!=2 || (wcscmp(argv[1],L"--smoke") && wcscmp(argv[1],L"--hundred"))) return 94;
    const unsigned rounds=!wcscmp(argv[1],L"--smoke") ? 1u : 100u;
    wchar_t value[128]{};
    swprintf_s(value,L"%s%lu_%llu_%lld",prefix,GetCurrentProcessId(),GetTickCount64(),now());
    name=value;
    SetLastError(0);
    desk=CreateDesktopW(value,nullptr,nullptr,0,rights,nullptr);
    if (!desk || GetLastError()==ERROR_ALREADY_EXISTS) {
        if (desk) CloseDesktop(desk);
        return 95;
    }
    int result=96;
    thread worker([&]{result=drive(rounds);});worker.join();
    const int released=CloseDesktop(desk)!=FALSE;
    printf("private_desktop_released=%d return=%d\n",released,result);
    return released?result:97;
}

#define WAKE421_DESKTOP 1
#define WAKE421_BRIDGE 1
#include "Wake421Launch.cpp"

namespace {
std::mutex g_bgSnapshotMutex;
auto& g_lastBgSnapshot=world::cache;
struct ScopedComInit { explicit ScopedComInit(DWORD) {} };
DWORD QueryProcessIntegrityLevel(HANDLE hp) { return QueryTokenIntegrityLevel(hp); }
bool IsSystemNoiseProcess(const std::wstring&) { return false; }
std::wstring ResolveLaunchableMainExe(const std::wstring&) { return {}; }
bool LaunchDeElevatedViaExplorerToken(const std::wstring&,const std::wstring& = {}) {
    ++isolated::violations;
    return false;
}
bool InvokeKnownTrayObject(const BackgroundTrayApp&,bool,
                           const std::function<bool()>&,const std::function<bool()>&) {
    return false; // Never connect to Explorer or UI Automation.
}
LONG missingPackage() { return ERROR_NOT_FOUND; }
}
#define AllowSetForegroundWindow isolated::ignoreGrant
#define FindWindowExW isolated::nextMessage
#define GetCursorPos(p) ((*(p)=POINT{320,200}),TRUE)
#define GetApplicationUserModelId(...) missingPackage()
#include "Wake421Bridge.inc"

namespace isolated {
void repeat() {
    ++test421::inputTime;
    (void)Launcher::Launch(world::qq);
}
enum class Mode { Immediate, Pointer, Slow, Repeat, UserSwitch, Replaced };
bool prepare(Mode mode) {
    if (!work.empty() || !isolatedDesktop() ||
        peerA.query(resetCmd,mode==Mode::Slow?620:0)!=valid || peerB.query(resetCmd)!=valid) return false;
    drainOwner();
    firstSubmit=0;
    violations=pending=postDown=postUp=otherPosted=lostFocusRequests=0;
    again=mode==Mode::Repeat; shift=false;
    errors.clear();
    test421::wire={};
    test421::inputTime=4000; test421::inputValid=true; test421::invalidCalls=0;
    test421::lastError=ERROR_SUCCESS;
    Launcher::SetActivationOwner(owner);
    world::begin(world::qq);
    world::processes.clear();
    // Synthetic inventory: four renderers first, second installation B then
    // the primary process A. All HWND/PID/TID evidence uses real QA receivers.
    for (DWORD i=0;i<4;++i)
        world::processes.push_back({DWORD(0xef000100u+i),peerA.pid,world::qq});
    world::processes.push_back({peerB.pid,5,world::other,false,false,7});
    world::processes.push_back({peerA.pid,5,world::qq,false,false,3});
    world::row(peerA.pid,world::qq);
    auto& slot=world::cache.back();
    slot.trayCallbackHwnd=peerA.callback;
    slot.callbackProof=Launcher::CurrentWindowKey(peerA.callback);
    slot.notifyUid=25;
    world::setBirth(slot,3);
    return bool(slot.callbackProof) && !IsWindowVisible(peerA.panel) && !IsWindowVisible(peerB.panel);
}
struct Metrics {
    unsigned passed{},one{},both{},misrouted{},repeatCount{},bad{},hung{},overdue{},noticeCount{};
    unsigned visibleCount{},activeCount{},focusCount{},guiCount{},activateEvents{},focusEvents{},missing{};
    vector<double> total,wire,receipt,reveal;
};
bool series(const char* label,Mode mode,unsigned rounds) {
    Metrics m;
    const bool negative=mode==Mode::UserSwitch || mode==Mode::Replaced;
    for (unsigned n=0;n<rounds;++n) {
        if (!prepare(mode)) return false;
        const auto start=now();
        const bool accepted=Launcher::Launch(world::qq);
        if (mode==Mode::Pointer) ++test421::inputTime;
        if (mode==Mode::UserSwitch) {shift=true;++test421::inputTime;}
        if (mode==Mode::Replaced) world::find(peerA.pid)->birthday=808;
        pump();
        drainOwner();
        auto snapshot=peerA.query();
        while (postUp && ms(start)<1500 &&
               (((snapshot>>16u)&255u)<postUp || !(snapshot&visible))) {
            Sleep(2);
            snapshot=peerA.query();
        }
        drainOwner();
        const auto elapsed=ms(start);
        const auto other=peerB.query();
        if (!(snapshot&valid) || !(other&valid) || !isolatedDesktop()) return false;
        GUITHREADINFO info{sizeof(info)};
        const bool gui=peerA.validHandles() && GetGUIThreadInfo(peerA.tid,&info) &&
                       info.hwndActive==peerA.panel && info.hwndFocus==peerA.panel;
        const unsigned gotDown=(snapshot>>8u)&255u;
        const unsigned delivered=(snapshot>>16u)&255u;
        const unsigned malformed=(snapshot>>24u)&63u;
        const bool seen=(snapshot&visible) && IsWindowVisible(peerA.panel);
        const bool wrong=otherPosted || (other&0x3fffffff) || IsWindowVisible(peerB.panel);
        const bool repeated=gotDown>1 || delivered>1 || postDown>1 || postUp>1;
        const auto received=LONGLONG(peerA.read(receivedCmd)), displayed=LONGLONG(peerA.read(displayedCmd));
        const bool bad=violations || test421::invalidCalls || malformed || world::shells ||
                       (delivered && (!firstSubmit || received<firstSubmit || displayed<received)) ||
                       errors.size()>1 || lostFocusRequests || pending;
        const bool timeout=elapsed>=1500;
        const bool correct=negative ?
            (!delivered && !gotDown && !seen && !(snapshot&focused) && (mode==Mode::UserSwitch ? errors.empty() : errors.size()==1)) :
            (accepted && gotDown==1 && delivered==1 && seen && (snapshot&active) && (snapshot&focused) && (snapshot&activated) && (snapshot&gotFocus) && gui &&
             errors.empty() && foreground()==peerA.panel);
        m.passed+=correct && !wrong && !repeated && !bad && !timeout;
        m.one+=delivered==1; m.both+=delivered; m.misrouted+=wrong;
        m.repeatCount+=repeated; m.bad+=bad; m.hung+=elapsed>3000; m.overdue+=timeout;
        m.noticeCount+=!errors.empty();
        m.visibleCount+=seen; m.activeCount+=(snapshot&active)!=0; m.focusCount+=(snapshot&focused)!=0;
        m.guiCount+=gui; m.activateEvents+=(snapshot&activated)!=0; m.focusEvents+=(snapshot&gotFocus)!=0;
        m.missing+=accepted && !gotDown && !delivered;
        m.total.push_back(elapsed);
        if (firstSubmit) m.wire.push_back(double(firstSubmit-start));
        if (received) m.receipt.push_back(double(received-start));
        if (displayed) m.reveal.push_back(double(displayed-start));
        if (!n || rounds==1)
            printf("first %s scheduled=%d posted=%u/%u received=%u/%u flags=%x gui=%d "
                   "notice=%zu focus_tries=%u violations=%u elapsed_ms=%.3f\n",label,
                   accepted,postDown,postUp,gotDown,delivered,snapshot,gui,errors.size(),
                   lostFocusRequests,violations,elapsed);
    }
    sort(m.total.begin(),m.total.end()); sort(m.wire.begin(),m.wire.end());
    sort(m.receipt.begin(),m.receipt.end()); sort(m.reveal.begin(),m.reveal.end());
    const auto percentile=[](const vector<double>& values,unsigned quantile) {
        return values.empty() ? -1. : values[(values.size()*quantile+99)/100-1];
    };
    LARGE_INTEGER freq{}; QueryPerformanceFrequency(&freq);
    printf("%s %s pass=%u/%u one=%u packets=%u wrongB=%u duplicate=%u invalid=%u hung=%u "
           "timeout=%u notice=%u scheduled_without_packet=%u visible=%u active=%u focus=%u "
           "WM_ACTIVATE=%u WM_SETFOCUS=%u gui_active_focus=%u post_p95_ms=%.3f rx_p95_ms=%.3f shown_p95_ms=%.3f elapsed_ms=%.3f/%.3f/%.3f\n",
           negative || mode==Mode::Repeat?"fault":"clean",label,m.passed,rounds,m.one,m.both,m.misrouted,
           m.repeatCount,m.bad,m.hung,m.overdue,m.noticeCount,m.missing,m.visibleCount,m.activeCount,
           m.focusCount,m.activateEvents,m.focusEvents,m.guiCount,
           m.wire.empty()?-1.:percentile(m.wire,95)*1000./freq.QuadPart,
           m.receipt.empty()?-1.:percentile(m.receipt,95)*1000./freq.QuadPart,
           m.reveal.empty()?-1.:percentile(m.reveal,95)*1000./freq.QuadPart,
           percentile(m.total,50),percentile(m.total,95),m.total.back());
    fflush(stdout);
    return m.passed==rounds;
}
int evaluate(unsigned rounds) {
    bool ok=series("immediate",Mode::Immediate,rounds);
    ok=series("pointer",Mode::Pointer,rounds) && ok;
    ok=series("delayed620",Mode::Slow,rounds) && ok;
    ok=series("repeated",Mode::Repeat,rounds) && ok;
    ok=series("user-switch",Mode::UserSwitch,rounds) && ok;
    ok=series("changed-birth",Mode::Replaced,rounds) && ok;
    Launcher::SetActivationOwner(nullptr);
    return ok?0:1;
}
}
