// Standalone isolated test. The only child is this exact executable in
// --receiver mode on a unique, private non-input desktop. No shell, input
// injection, hooks, global messages, existing processes or desktop discovery.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include "shell/Launcher.h"
#include "shell/ActivationTray.h"
#include "shell/IconExtractor.h"
struct ContextMenuItem {};
#include "Tray421Model.inl"

namespace winrt {
struct handle {
    HANDLE h{};
    ~handle(){if(h)CloseHandle(h);}
    explicit handle(HANDLE p):h(p){}
    handle(const handle&)=delete;
    HANDLE get() const{return h;}
    explicit operator bool() const{return h!=nullptr;}
};
}
namespace qa {
constexpr DWORD rights=DESKTOP_CREATEWINDOW|DESKTOP_CREATEMENU|DESKTOP_READOBJECTS|
                        DESKTOP_WRITEOBJECTS|DESKTOP_ENUMERATE;
constexpr UINT stop=WM_APP+19,ping=WM_APP+20;
constexpr wchar_t prefix[]=L"MD421_ExitQA_";
constexpr wchar_t frame[]=L"MD421_ExitQA_Main";
constexpr wchar_t dialog[]=L"MD421_ExitQA_Save";
constexpr int scCode=1, wmCode=8, cancelledFlag=64, promptFlag=128, hiddenFlag=256;
std::wstring exe,deskName;
HDESK desk{};
std::atomic<int> invalid{}, closes{}, completed{}, reports{}, refreshes{};
std::atomic<DWORD> report{};
bool bound(){
    if(!desk)return false;
    if(GetThreadDesktop(GetCurrentThreadId())==desk)return true;
    return SetThreadDesktop(desk) && GetThreadDesktop(GetCurrentThreadId())==desk;
}
inline LONGLONG stamp(){LARGE_INTEGER n{};QueryPerformanceCounter(&n);return n.QuadPart;}
inline double elapsed(LONGLONG t){
    LARGE_INTEGER freq{};QueryPerformanceFrequency(&freq);
    return double(stamp()-t)*1000./double(freq.QuadPart);
}
bool fixtureOnly(){
    wchar_t flag[5]{};
    wchar_t path[2048]{};
    DWORD n=GetModuleFileNameW(nullptr,path,ARRAYSIZE(path));
    if(!n || n>=ARRAYSIZE(path) ||
       GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE",flag,ARRAYSIZE(flag))!=1 ||
       wcscmp(flag,L"1")!=0)return false;
    exe.assign(path,n);
    wchar_t rootDir[2048]{};
    DWORD rn=GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE_DIR",rootDir,ARRAYSIZE(rootDir));
    if(rn>0 && rn<ARRAYSIZE(rootDir) && !exe.starts_with(std::wstring(rootDir,rn)))return false;
    return std::filesystem::path(exe).filename()==L"Tray421Exit.exe";
}
struct Target {
    DWORD pid{},tid{};
    HANDLE handle{};
    HWND main{};
    bool alive()const{return handle && WaitForSingleObject(handle,0)==WAIT_TIMEOUT;}
    bool owns(HWND h) const {
        if(!h || !bound() || !pid || !tid || !alive())return false;
        DWORD actual=0;
        return GetWindowThreadProcessId(h,&actual)==tid && pid==actual;
    }
    bool primary(HWND h) const {
        if(!h || h!=main || !owns(h))return false;
        wchar_t name[64]{};
        return GetClassNameW(h,name,ARRAYSIZE(name)) && wcscmp(name,frame)==0;
    }
    void release(){if(handle)CloseHandle(handle);*this={};}
};
Target A,B;
wchar_t mode{};
int recorded{};
HWND receiver{},prompt{};
LRESULT CALLBACK procedure(HWND h,UINT msg,WPARAM wp,LPARAM lp){
    if(h!=receiver)return DefWindowProcW(h,msg,wp,lp);
    if(msg==ping && mode==L'b'){SetTimer(h,210,15000,nullptr);return 0;}
    if(msg==stop || (msg==WM_TIMER && wp==210)){
        PostQuitMessage(msg==stop?recorded:700);
        return 0;
    }
    const bool sc=msg==WM_SYSCOMMAND && (wp&0xfff0)==SC_CLOSE;
    if(sc || msg==WM_CLOSE){
        recorded+=sc?scCode:wmCode;
        if(mode==L's' || mode==L'w'){PostQuitMessage(recorded);return 0;}
        if(mode==L'r'){
            recorded+=hiddenFlag;ShowWindow(h,SW_HIDE);
        } else if(mode==L'p' || mode==L'c'){
            // Test-owned, modeless save panel: no MessageBox, default action or sound.
            prompt=CreateWindowExW(WS_EX_TOOLWINDOW,dialog,L"Save test",WS_POPUP|WS_CAPTION,
                110,130,185,90,h,nullptr,GetModuleHandleW(nullptr),nullptr);
            if(!prompt){PostQuitMessage(701);return 0;}
            EnableWindow(h,FALSE);
            ShowWindow(prompt,SW_SHOW);
            SetActiveWindow(prompt);
            if(mode==L'c'){
                EnableWindow(h,TRUE);
                DestroyWindow(prompt);prompt=nullptr;
                recorded+=cancelledFlag;
            } else recorded+=promptFlag;
        }
        SetWindowLongPtrW(h,GWLP_USERDATA,recorded);
        return 0;
    }
    return DefWindowProcW(h,msg,wp,lp);
}
int receive(const wchar_t* desktop,const wchar_t* test){
    if(!desktop || !test || wcslen(test)!=1 || !wcschr(L"swrcpb",*test))return 702;
    deskName=desktop;
    if(!deskName.starts_with(prefix) || deskName.size()>88 ||
       deskName.find_first_not_of(L"0123456789_",wcslen(prefix))!=std::wstring::npos)return 703;
    // The child's startup desktop must be exactly the name supplied by the
    // controller. No window is created unless the inherited assignment matches.
    desk=GetThreadDesktop(GetCurrentThreadId());
    wchar_t check[128]{};DWORD cb{};
    if(!desk || !GetUserObjectInformationW(desk,UOI_NAME,check,sizeof(check),&cb) ||
       wcscmp(check,desktop)!=0 || !bound())return 704;
    mode=*test;
    WNDCLASSW wc{};wc.lpfnWndProc=procedure;wc.hInstance=GetModuleHandleW(nullptr);
    wc.lpszClassName=frame;if(!RegisterClassW(&wc))return 705;
    wc.lpszClassName=dialog;if(!RegisterClassW(&wc))return 706;
    const DWORD style=WS_POPUP|WS_CAPTION|(mode==L'w'?0:WS_SYSMENU);
    receiver=CreateWindowExW(WS_EX_TOOLWINDOW,frame,L"Target fixture",style,
        40,50,330,190,nullptr,nullptr,wc.hInstance,nullptr);
    if(!receiver || !SetTimer(receiver,210,15000,nullptr))return 707;
    ShowWindow(receiver,SW_SHOWNOACTIVATE);
    MSG event{};
    while(GetMessageW(&event,nullptr,0,0)>0)DispatchMessageW(&event);
    const int result=event.message==WM_QUIT?static_cast<int>(event.wParam):708;
    KillTimer(receiver,210);
    if(prompt)DestroyWindow(prompt);
    DestroyWindow(receiver);
    UnregisterClassW(dialog,wc.hInstance);
    UnregisterClassW(frame,wc.hInstance);
    return result;
}
bool launch(Target& t,wchar_t test){
    if(!bound() || t.handle || exe.empty() || !wcschr(L"swrcpb",test))return false;
    // No inherited handles, other executable, arbitrary arguments, interactive
    // desktop, credentials or elevated privileges.
    std::wstring cmd=L"\""+exe+L"\" --receiver "+deskName+L" "+test;
    STARTUPINFOW si{sizeof(si)};si.lpDesktop=deskName.data();
    PROCESS_INFORMATION pi{};
    if(!CreateProcessW(exe.c_str(),cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
                       nullptr,nullptr,&si,&pi))return false;
    CloseHandle(pi.hThread);
    t.pid=pi.dwProcessId;t.tid=pi.dwThreadId;
    const bool kept=DuplicateHandle(GetCurrentProcess(),pi.hProcess,GetCurrentProcess(),&t.handle,
                                    PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,0)!=FALSE;
    CloseHandle(pi.hProcess);
    if(!kept)return false;
    const auto until=GetTickCount64()+5000;
    while(t.alive() && GetTickCount64()<until){
        EnumDesktopWindows(desk,[](HWND w,LPARAM context)->BOOL{
            auto& child=*reinterpret_cast<Target*>(context);
            if(!child.owns(w))return TRUE;
            wchar_t cls[64]{};
            if(!GetClassNameW(w,cls,ARRAYSIZE(cls)) || wcscmp(cls,frame) || !IsWindowVisible(w))return TRUE;
            child.main=w;
            return FALSE;
        },reinterpret_cast<LPARAM>(&t));
        if(t.primary(t.main))return true;
        Sleep(2);
    }
    return false;
}
int collect(Target& t){
    if(t.alive() && t.primary(t.main))PostMessageW(t.main,stop,0,0);
    DWORD code=799;
    if(t.handle && WaitForSingleObject(t.handle,16000)==WAIT_OBJECT_0)GetExitCodeProcess(t.handle,&code);
    t.release();
    return static_cast<int>(code);
}
HANDLE openOwn(DWORD access,BOOL inherit,DWORD pid){
    if(!bound() || inherit || !A.handle || A.pid!=pid || !A.alive() ||
       (access&~(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE))){++invalid;return nullptr;}
    HANDLE out{};
    return DuplicateHandle(GetCurrentProcess(),A.handle,GetCurrentProcess(),&out,access,FALSE,0)?out:nullptr;
}
BOOL postOwn(HWND window,UINT msg,WPARAM w,LPARAM l){
    if(!bound() || !A.primary(window) || l ||
       !((msg==WM_CLOSE && !w) || (msg==WM_SYSCOMMAND && w==SC_CLOSE))) {
        ++invalid;return FALSE;
    }
    ++closes;
    return PostMessageW(window,msg,w,l);
}
int title(HWND h,wchar_t* value,int count){
    if(!A.primary(h)){++invalid;return 0;}
    return GetWindowTextW(h,value,count);
}
} // namespace qa

using activation_policy::WindowKey;
using activation_policy::Same;
HWND Handle(WindowKey k){return reinterpret_cast<HWND>(k.hwnd);}
namespace Launcher {
WindowKey CurrentWindowKey(HWND h){
    if(!qa::bound())return {};
    for(const auto* child:{&qa::A,&qa::B}){
        if(child->owns(h)){
            return {reinterpret_cast<uintptr_t>(h),child->pid,child->tid,1};
        }
    }
    return {};
}
bool IsElevatedWindow(HWND h){return !qa::A.primary(h);}
bool ActivateWindow(HWND,HMONITOR,bool){++qa::invalid;return false;}
void ReportTrayStatus(DWORD error){qa::report=error;++qa::reports;}
void ReportExitUnverified(bool p){ReportTrayStatus(p?kExitPending:kExitUnverified);}
}
WindowKey RootOwner(HWND){++qa::invalid;return {};}
namespace AppResolver {
std::wstring NormalizeLower(const std::wstring& s){return activation_tray::Fold(s);}
}
struct ScopedComInit {explicit ScopedComInit(DWORD){}};
namespace TrayBridge {
std::vector<BackgroundTrayApp> EnumerateBackgroundApps(size_t,bool){++qa::refreshes;return {};}
}
std::vector<BackgroundTrayApp> g_lastBgSnapshot;
std::mutex g_bgSnapshotMutex;
#define LOG(...) ((void)0)
#define InternalGetWindowText qa::title
#define OpenProcess qa::openOwn
#define PostMessageW qa::postOwn
#include "Tray421Close.inl"
#include "Tray421ExitBody.inl"
#undef PostMessageW
#undef OpenProcess
#undef InternalGetWindowText

namespace qa {
void resources(const char* tag){
    DWORD handles{};
    GetProcessHandleCount(GetCurrentProcess(),&handles);
    std::printf("resource=%s handles=%lu GDI=%lu USER=%lu\n",tag,handles,
        GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS),GetGuiResources(GetCurrentProcess(),GR_USEROBJECTS));
}
BackgroundTrayApp row(Target& t){
    BackgroundTrayApp a;
    a.pid=t.pid;a.pids={A.pid,B.pid};a.mainHwnd=t.main;a.mainProof=Launcher::CurrentWindowKey(t.main);
    a.name=L"Fixture";a.pinKey=(&t==&A)?L"fixture#a":L"fixture#b";a.isMultiInstanceAccount=true;
    a.exePath=exe;
    FILETIME time{},exit{},kernel{},user{};
    if(GetProcessTimes(t.handle,&time,&exit,&kernel,&user))
        a.processBirth=(uint64_t(time.dwHighDateTime)<<32)|time.dwLowDateTime;
    return a;
}
bool step(wchar_t test,int index,int loops,double& latency,double& returned) {
    if(!B.primary(B.main) || !PostMessageW(B.main,ping,0,0)){++invalid;return false;}
    const bool normal=test==L's' || test==L'w';
    const bool refused=test==L'n' || test==L't' || test==L'i' || test==L'h';
    const bool duplicate=test==L'd';
    if(!launch(A,refused || duplicate?L'r':test)){
        std::printf("fixture A failed to start, exit=%d\n",collect(A));
        return false;
    }
    auto a=row(A);auto b=row(B);
    if(!a.mainProof || !b.mainProof || !a.processBirth || !b.processBirth){
        collect(A);return false;
    }
    {
        std::lock_guard lock(g_bgSnapshotMutex);
        g_lastBgSnapshot={a,b};
    }
    if(test==L'n'){a.mainHwnd=nullptr;a.mainProof={};}
    if(test==L't')++a.processBirth;
    if(test==L'i'){a.mainHwnd=b.mainHwnd;a.mainProof=b.mainProof;}
    if(test==L'h')++a.mainProof.epoch;
    completed=0;closes=0;reports=0;report=0;refreshes=0;
    const auto started=stamp();
    const auto until=GetTickCount64()+8000;
    TrayBridge::QuitBackgroundApp(a,[]{++completed;});
    if(duplicate)TrayBridge::QuitBackgroundApp(a,[]{++completed;});
    returned=elapsed(started);
    while(!completed && GetTickCount64()<until)Sleep(1);
    latency=elapsed(started);
    const auto alert=test==L'p'?Launcher::kExitPrompt:
        test==L'c'?Launcher::kExitPending:
        test==L'n'?Launcher::kExitNoWindow:
        refused?Launcher::kExitUnverified:
        test==L'r'||duplicate?Launcher::kExitResident:ERROR_SUCCESS;
    bool observed=normal?!A.alive():A.alive();
    if(test==L'r' || duplicate)observed=observed && !IsWindowVisible(A.main);
    if(test==L'p')observed=observed && !IsWindowEnabled(A.main) && A.owns(GetLastActivePopup(A.main)) &&
                          GetLastActivePopup(A.main)!=A.main;
    if(test==L'c')observed=observed && IsWindowVisible(A.main) && IsWindowEnabled(A.main);
    const bool untouched=B.primary(B.main) && IsWindowVisible(B.main) && !GetWindowLongPtrW(B.main,GWLP_USERDATA);
    const int wanted=refused?0:test==L'w'?wmCode:test==L'p'?scCode+promptFlag:
        test==L'c'?scCode+cancelledFlag:(test==L'r' || duplicate)?scCode+hiddenFlag:scCode;
    const int code=collect(A);
    const bool ok=untouched && observed && !invalid && report==alert && reports==int(!normal) &&
        completed==1 && refreshes==1 && closes==int(!refused) && code==wanted;
    if(!ok || index==0 || index+1==loops) {
        std::printf("case=%c-%d ok=%d status=%08lX expected=%08lX reports=%d completed=%d close_posts=%d receiver=%d wanted=%d state=%d B_untouched=%d external_or_invalid=%d return_ms=%.3f elapsed_ms=%.3f\n",
            char(test),index+1,int(ok),report.load(),alert,reports.load(),completed.load(),closes.load(),code,wanted,
            int(observed),int(untouched),invalid.load(),returned,latency);std::fflush(stdout);
    }
    return ok;
}
bool series(wchar_t test,int loops){
    int ok=0;std::vector<double> times,returns;
    for(int i=0;i<loops;++i){
        double latency=0,returned=0;
        if(!step(test,i,loops,latency,returned))break;
        times.push_back(latency);returns.push_back(returned);++ok;
    }
    if(!times.empty()){
        std::sort(times.begin(),times.end());std::sort(returns.begin(),returns.end());
        const auto p95=(times.size()*95+99)/100-1;
        std::printf("series=%c success=%d/%d return_ms=%.3f/%.3f/%.3f/%.3f elapsed_ms=%.3f/%.3f/%.3f/%.3f\n",
            char(test),ok,loops,returns.front(),returns[(returns.size()-1)/2],returns[p95],returns.back(),
            times.front(),times[(times.size()-1)/2],times[p95],times.back());
        std::fflush(stdout);
    }
    return ok==loops;
}
int validation(){
    if(!bound() || !launch(B,L'b')){
        const auto code=collect(B);
        std::printf("controller or QA sibling unavailable code=%d\n",code);
        return 21;
    }
    resources("begin");
    bool ok=true;
    ok &= series(L's',TRAY421_ROUNDS);
    resources("sc");
    if(ok)ok &= series(L'w',TRAY421_ROUNDS);
    resources("wm");
    for(wchar_t test:{L'r',L'p',L'c',L'd',L'n',L't',L'i',L'h'}){
        if(!ok)break;
        ok &= series(test,TRAY421_ROUNDS>1?3:1);
    }
    resources("end");
    const auto b=collect(B);
    std::printf("B_received=%d invalid=%d\n",b,invalid.load());
    return ok && !invalid && !b ? 0:22;
}
} // namespace qa
int wmain(int argc,wchar_t** argv) {
    if(!qa::fixtureOnly())return 70;
    if(argc==4 && !wcscmp(argv[1],L"--receiver"))return qa::receive(argv[2],argv[3]);
    if(argc!=1)return 71;
    wchar_t name[96]{};
    swprintf_s(name,L"%s%lu_%llu_%lld",qa::prefix,GetCurrentProcessId(),GetTickCount64(),qa::stamp());
    qa::deskName=name;
    SetLastError(0);
    qa::desk=CreateDesktopW(name,nullptr,nullptr,0,qa::rights,nullptr);
    if(!qa::desk || GetLastError()==ERROR_ALREADY_EXISTS){
        if(qa::desk)CloseDesktop(qa::desk);
        return 72;
    }
    int rc=73;
    std::thread driver([&]{rc=qa::validation();});driver.join();
    const int closed=CloseDesktop(qa::desk)!=FALSE;
    std::printf("rc=%d desktop_released=%d\n",rc,closed);
    return closed?rc:74;
}
