// Controlled replay of real bar / drawer button handlers, dispatcher, callback,
// provider selection, completion and exit paths. Injected OS, COM, clock, drawing
// and process fixtures. Deterministic mode allows KERNEL32 only. Native mode
// adds a strict allowlist of USER32 imports on a new non-input desktop.
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cwchar>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <functional>
#include <optional>
#include <filesystem>
#include <unordered_set>
#include <unordered_map>
#include <string>
#include <utility>
#include "shell/Launcher.h"
#include "shell/ActivationTray.h"
#include "shell/TrayWakeLogic.h"
#include "shell/IconExtractor.h"

struct ContextMenuItem {};
#include "Tray421Model.inl"
#ifdef TRAY421_WINDOW
#include "Tray421WindowFixture.h"
#endif

namespace sim {
std::atomic<int> done{0};
using Key=activation_policy::WindowKey;
using Intent=activation_policy::Intent;
inline HWND H(uintptr_t n){return reinterpret_cast<HWND>(n);}
const HWND owner=H(100),fg=H(101),cb=H(201),mainA=H(202),cb2=H(301),mainB=H(302),notify=H(203),
    menu=H(204),otherMenu=H(304),shell=H(901),sTray=H(902),area=H(903),overflow=H(904),prompt=H(206);
const DWORD A=111,B=222,self=333,sh=444;
const std::wstring img=L"X:\\fixture\\foo.exe";
struct Window {
    DWORD pid=0,tid=0,epoch=1;
    std::wstring cls,title;
    bool visible=false,enabled=true,elevated=false,iconic=false;
    HWND parent=nullptr; RECT bounds{1600,900,1780,1060};
};
struct Process {
    std::wstring path=img;
    bool running=true,denied=false;
    uint64_t started=1;
};
struct Frame {HWND recipient; UINT msg; WPARAM wp; LPARAM lp;};
struct Element {std::wstring label,id; int dest=0; bool usable=true;};
enum class Close {Exit, Cancel, Prompt, Resident, Pending};
enum class Position {Normal,Transient,Repaint,Denied,Delayed,Reused,Retarget,Clipped,Zero,Ignored,NewOwner};
struct Scenario {
    std::unordered_map<HWND,Window> windows;
    std::unordered_map<DWORD,Process> procs;
    std::vector<HWND> top,msg;
    std::vector<Frame> traffic;
    std::vector<DWORD> errors;
    std::vector<std::wstring> log;
    std::vector<std::pair<PTP_SIMPLE_CALLBACK,PVOID>> jobs;
    std::vector<Element> live,folded;
    std::vector<BackgroundTrayApp> snapshot;
    HWND focus=fg,capture=nullptr,menuOwner=nullptr;
    DWORD invokeLag=0,menuPid=A,secondPid=0;
    int delegation=-1, refuseFirst=0;
    bool invokeThrows=false;
    ULONGLONG now=10000,due=0,windowDue=0;
    DWORD input=100,integrity=SECURITY_MANDATORY_MEDIUM_RID,timerDelay=0;
    UINT_PTR timer=0;
    bool denyLaunch=false,poolReject=false,drop=false,focusOnMenu=false,offer=true,makeNotification=false,
        opens=false,failedOnlyUp=false,clickOpens=false,wantDouble=false,providerFailed=false,
        failRefresh=false,enableUia=false,sameAccount=false,alreadyOpen=false,retarget=false;
    Position layout=Position::Normal;
    ULONGLONG reflowAt=0;
    RECT reflowBox{};
    int wrong=0,menuA=0,clickA=0,doubleA=0,rawDouble=0,postDenied=0,closeA=0,launch=0,moved=0,
        movedWrong=0,local=0,refresh=0,activated=0,minimized=0,delay=20,menuTid=1011,
        posX=0,posY=0,providerInvokes=0,providerMenus=0;
    RECT work{-1920,0,0,1080};
    POINT drawerAt{-1900,0};
    std::wstring popupClass=L"#32768";
    Close close=Close::Exit;
    std::function<void()> onFirstMenu, onFocusAfterClick;
    void reset(std::wstring cls=L"Chrome_StatusTrayWindow") {
        *this={}; procs[A]={}; procs[B]={}; procs[sh]={L"X:\\fixture\\explorer.exe"};
        windows[owner]={self,901,1,L"MacDockStub",L"",true};
        windows[fg]={555,999,1,L"StubContext",L"",true};
        windows[cb]={A,1011,1,std::move(cls)};
        windows[cb2]={B,2022,1,L"Chrome_StatusTrayWindow"};
        windows[mainA]={A,1011,1,L"StubFrame",L"Test"};
        windows[mainB]={B,2022,1,L"StubFrame",L"Test"};
        windows[shell]={sh,18,1,L"Progman",L"",true};
        windows[sTray]={sh,18,1,L"Shell_TrayWnd",L"",true};
        windows[area]={sh,18,1,L"TrayNotifyWnd",L"",true};
        windows[overflow]={sh,18,1,L"NotifyIconOverflowWindow",L"",false};
        top={owner,fg,mainA,mainB}; msg={cb,cb2};
    }
    void advance(DWORD delta) {
        now+=delta;
        if(due && now>=due){
            due=0;
            windows[menu]={menuPid,static_cast<DWORD>(menuTid),1,popupClass,L"",true};
            if(secondPid){
                windows[otherMenu]={secondPid,6060,1,popupClass,L"",true};
                windows[otherMenu].parent=cb;
                top.push_back(otherMenu);
            }
            windows[menu].parent=menuOwner;
            if(layout==Position::Clipped)windows[menu].bounds={1748,36,1928,196};
            if(layout==Position::Zero){
                windows[menu].bounds={};reflowAt=now+8;reflowBox={450,240,630,400};
            }
            top.push_back(menu);
            if(focusOnMenu)focus=cb;
        }
        if(reflowAt && now>=reflowAt){
            reflowAt=0;
            auto& w=windows.at(menu);w.visible=true;w.bounds=reflowBox;
            if(layout==Position::Reused)++w.epoch;
            if(layout==Position::Retarget)focus=mainB;
            if(layout==Position::NewOwner)w.parent=cb2;
        }
        if(windowDue && now>=windowDue){
            windowDue=0;windows[mainA].visible=true;
            if(delegation==0)focus=mainA;
            if(delegation==2)focus=mainB;
            if(delegation==3)++windows.at(mainA).epoch;
            if(delegation==4)++windows.at(cb).epoch;
            if(delegation==5)windows.at(mainA).elevated=true;
            if(delegation==6)procs[A].started=2;
            if(delegation==7)procs[9001].started=2;
            if(delegation==11)windows.at(mainA).title=L"Chat title";
            if(delegation==13) {
                BackgroundTrayApp b;b.pid=9001;b.pinKey=L"qq#B";snapshot.push_back(b);
            }
            if(delegation==14)windows.at(mainA).title=L"QQ登录";
            if(delegation==15){
                auto replacement=H(211);
                windows[replacement]=windows.at(mainA);
                auto& a=snapshot.front();a.mainHwnd=replacement;
                a.mainProof={uintptr_t(replacement),A,1011,1};
            }
            if(delegation==16)windows.at(mainA).parent=mainB;
            if(delegation==17)windows.at(mainA).enabled=false;
            if(delegation==18)procs[9001].path=L"Y:\\other\\QQ.exe";
            if(delegation==19)windows.at(mainA).title=L"TIM登录";
            if(delegation==22)windows.at(mainA).title=L"TIM登录";
            if(delegation==23)windows.at(cb).elevated=true;
            if(delegation==24)snapshot.front().notifyUid=1;
            if(delegation==25)snapshot.front().callbackProof.epoch=2;
            if(delegation==26)windows.at(mainA).parent=H(999);
            if(delegation==27)windows.at(mainA).parent=notify;
            if(delegation==28){
                auto replacement=H(211);
                windows[replacement]=windows.at(mainA);
                windows.erase(mainA);
            }
        }
    }
    void right() {
        ++menuA;
        if(auto fn=std::exchange(onFirstMenu,{}))fn();
        if(makeNotification){
            windows[notify]={A,1011,1,L"Chrome_WidgetWin_1",L"",true};top.push_back(notify);
        }
        if(offer)due=now+delay;
    }
    void left(bool dbl) {
        if(dbl)++doubleA;else ++clickA;
        if(clickOpens && dbl==wantDouble) windowDue=now+delay;
    }
    void closing(){
        ++closeA;
        if(close==Close::Exit){procs[A].running=false; windows.erase(mainA);windows.erase(cb);}
        if(close==Close::Resident)windows[mainA].visible=false;
        if(close==Close::Prompt) {
            windows[prompt]={A,1011,1,L"#32770",L"",true};
            windows[prompt].parent=mainA; windows[mainA].enabled=false;
        }
    }
} s;
bool exists(HWND h){return h && s.windows.contains(h);}
BOOL visible(HWND h){
#ifdef TRAY421_WINDOW
    if(h==menu){RECT actual{};return tray421_window::inspect(actual);}
#endif
    return exists(h) && s.windows.at(h).visible;
}
BOOL enabled(HWND h){return exists(h) && s.windows.at(h).enabled;}
BOOL iconic(HWND h){return exists(h) && s.windows.at(h).iconic;}
HWND activePopup(HWND h){return h==mainA && visible(prompt)?prompt:h;}
DWORD pid(HWND h,DWORD* p){
    if(!exists(h)){if(p)*p=0;return 0;}
    if(p)*p=s.windows.at(h).pid;return s.windows.at(h).tid;
}
Key key(HWND h){if(!exists(h))return {};const auto& w=s.windows.at(h);return {uintptr_t(h),w.pid,w.tid,w.epoch};}
HWND parent(HWND h,UINT){return exists(h)?s.windows.at(h).parent:nullptr;}
HWND root(HWND h,UINT){return parent(h,0)?parent(h,0):h;}
int copyText(const std::wstring& t,wchar_t* out,int len){
    if(!out || !len)return 0;
    wcsncpy_s(out,len,t.c_str(),_TRUNCATE);return static_cast<int>(wcslen(out));
}
int cls(HWND h,wchar_t* out,int n){return exists(h)?copyText(s.windows.at(h).cls,out,n):0;}
int title(HWND h,wchar_t* out,int n){return exists(h)?copyText(s.windows.at(h).title,out,n):0;}
HWND findEx(HWND rootH,HWND prev,LPCWSTR clsName,LPCWSTR){
    if(rootH==sTray && s.enableUia)return area;
    const auto& arr=rootH==HWND_MESSAGE?s.msg:s.top;
    bool after=!prev;
    for(HWND h:arr){
        if(after && exists(h) && (!clsName || s.windows.at(h).cls==clsName))return h;
        if(prev==h)after=true;
    }return nullptr;
}
HWND find(LPCWSTR c,LPCWSTR){
    if(!wcscmp(c,L"Shell_TrayWnd"))return s.enableUia?sTray:nullptr;
    if(!wcscmp(c,L"NotifyIconOverflowWindow"))return s.enableUia?overflow:nullptr;
    return findEx(nullptr,nullptr,c,nullptr);
}
BOOL enumerate(WNDENUMPROC visitor,LPARAM ctx){
#ifdef TRAY421_WINDOW
    RECT bounds{};
    if(tray421_window::inspect(bounds)){
        s.windows[menu]={A,1011,1,L"#32768",L"",true};
        s.windows[menu].bounds=bounds;
        if(std::find(s.top.begin(),s.top.end(),menu)==s.top.end())s.top.push_back(menu);
    } else if(exists(menu))s.windows[menu].visible=false;
#endif
    auto copy=s.top;
    for(HWND h:copy)if(exists(h) && !visitor(h,ctx))return FALSE;
    return TRUE;
}
BOOL rect(HWND h,RECT* out){
#ifdef TRAY421_WINDOW
    if(h==menu)return tray421_window::inspect(*out);
#endif
    if(!exists(h))return FALSE;
    *out=s.windows.at(h).bounds;
    return TRUE;
}
BOOL place(HWND h,WINDOWPLACEMENT* wp){return rect(h,&wp->rcNormalPosition);}
BOOL move(HWND h,HWND,int x,int y,int,int,UINT flags){
    if(h!=menu || !(flags&SWP_NOACTIVATE) || !(flags&SWP_NOZORDER))++s.movedWrong;
    else {++s.moved; s.posX=x;s.posY=y;
#ifdef TRAY421_WINDOW
        return tray421_window::move(x,y,flags);
#else
        auto& w=s.windows.at(menu);
        const RECT next{x,y,x+(w.bounds.right-w.bounds.left),y+(w.bounds.bottom-w.bounds.top)};
        if(s.moved==1 && s.layout==Position::Denied){SetLastError(ERROR_ACCESS_DENIED);return FALSE;}
        if(s.layout==Position::Ignored)return TRUE;
        if(s.moved==1 && (s.layout==Position::Transient || s.layout==Position::Reused ||
                          s.layout==Position::Retarget || s.layout==Position::Repaint || s.layout==Position::NewOwner)){
            s.reflowAt=s.now+10;s.reflowBox={450,240,630,400};
            if(s.layout!=Position::Repaint){w.visible=false;SetLastError(ERROR_SUCCESS);return FALSE;}
        }
        if(s.moved==1 && s.layout==Position::Delayed){
            s.reflowAt=s.now+37;s.reflowBox=next;return TRUE;
        }
        w.bounds=next;
#endif
    }
    return TRUE;
}
BOOL monInfo(HMONITOR,MONITORINFO* mi){
#ifdef TRAY421_WINDOW
    mi->rcWork=mi->rcMonitor={0,0,1280,720};
#else
    mi->rcWork=mi->rcMonitor=s.work;
#endif
    return TRUE;
}
LONG_PTR style(HWND h,int ix){return h==notify && ix==GWL_STYLE?WS_POPUP:0;}
BOOL give(HWND h){s.capture=h;return TRUE;}
BOOL release(){s.capture=nullptr;return TRUE;}
BOOL convert(HWND,POINT* p){
#ifdef TRAY421_WINDOW
    p->x+=20;
#else
    p->x+=s.drawerAt.x;p->y+=s.drawerAt.y;
#endif
    return TRUE;
}
BOOL input(LASTINPUTINFO* p){p->dwTime=s.input;return TRUE;}
BOOL post(HWND h,UINT msg,WPARAM wp,LPARAM lp){
    if(!exists(h))return FALSE;
    if(h==owner){++s.refresh;++done;return TRUE;}
    if(s.drop || (s.failedOnlyUp && (lp==WM_LBUTTONUP || lp==WM_RBUTTONUP))){
        ++s.postDenied;SetLastError(ERROR_ACCESS_DENIED);return FALSE;
    }
    s.traffic.push_back({h,msg,wp,lp});
#ifdef TRAY421_WINDOW
    if(h==cb || h==cb2)return tray421_window::post(h==cb2,msg,wp,lp);
#endif
    if(h==mainA && (msg==WM_CLOSE || msg==WM_SYSCOMMAND)){s.closing();return TRUE;}
    if(h==menu && msg==WM_CANCELMODE){s.windows.at(menu).visible=false;return TRUE;}
    if(h!=cb && h!=H(211)){++s.wrong;return TRUE;}
    if(LOWORD(lp)==WM_RBUTTONUP || LOWORD(lp)==WM_CONTEXTMENU)s.right();
    if(LOWORD(lp)==WM_LBUTTONUP || LOWORD(lp)==0x400)s.left(false);
    if(LOWORD(lp)==WM_LBUTTONDBLCLK){++s.rawDouble;s.left(true);}
    return TRUE;
}
BOOL submit(PTP_SIMPLE_CALLBACK cbFn,PVOID ctx,PTP_CALLBACK_ENVIRON){
    if(s.refuseFirst>0){--s.refuseFirst;return FALSE;}
    if(s.poolReject)return FALSE;s.jobs.emplace_back(cbFn,ctx);return TRUE;
}
void run(){
    while(!s.jobs.empty()){
        auto t=s.jobs.front();s.jobs.erase(s.jobs.begin());t.first(nullptr,t.second);
    }
}
HANDLE open(DWORD,BOOL,DWORD id){
    if(!s.procs.contains(id) || !s.procs.at(id).running){SetLastError(ERROR_INVALID_PARAMETER);return nullptr;}
    if(s.procs.at(id).denied){SetLastError(ERROR_ACCESS_DENIED);return nullptr;}
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(id));
}
Process& proc(HANDLE h){return s.procs.at(static_cast<DWORD>(uintptr_t(h)));}
BOOL image(HANDLE h,DWORD,wchar_t* p,DWORD* len){
    if(!h || *len<=proc(h).path.size())return FALSE;
    *len=copyText(proc(h).path,p,*len);return TRUE;
}
BOOL times(HANDLE h,FILETIME* c,FILETIME*,FILETIME*,FILETIME*){
    uint64_t n=proc(h).started;memcpy(c,&n,sizeof(n));return TRUE;
}
DWORD wait(HANDLE h,DWORD n){if(proc(h).running)s.advance(n);return proc(h).running?WAIT_TIMEOUT:WAIT_OBJECT_0;}
bool activate(HWND h){if(h!=mainA)++s.wrong;else ++s.activated;return h==mainA;}
LONG notFound(){return ERROR_NOT_FOUND;}
HWND active(){
    if(s.windowDue && s.clickA && s.onFocusAfterClick) {
        auto fn=std::exchange(s.onFocusAfterClick,{});
        fn();
    }
#ifdef TRAY421_WINDOW
    // Reflect focus measured on the private receiver thread through the
    // injected foreground boundary. The input desktop is never inspected.
    const int target=tray421_window::focusSlot.load();
    if(target)return target==1?cb:cb2;
#endif
    return s.focus;
}
std::atomic<uint64_t> g_intentSerial{0};
Key RootOwner(HWND h){return key(root(h,0));}
bool CurrentInput(const Intent& i){return activation_policy::Fresh(i,g_intentSerial.load(),s.input,true);}
}
using sim::g_intentSerial;
using sim::Intent;
using sim::CurrentInput;
using sim::RootOwner;
using activation_policy::Same;
namespace AppResolver {
std::wstring NormalizeLower(const std::wstring& value){return activation_tray::Fold(value);}
}
namespace Launcher {
activation_policy::WindowKey CurrentWindowKey(HWND h){return sim::key(h);}
bool ActivateWindow(HWND h,HMONITOR,bool){return sim::activate(h);}
bool IsElevatedWindow(HWND h){return sim::exists(h)&&sim::s.windows.at(h).elevated;}
bool CanCollapseWindow(HWND h){return h==sim::s.focus;}
bool MinimizeWindow(HWND h){if(h!=sim::mainA)++sim::s.wrong;++sim::s.minimized;return true;}
void ReportTrayActionDenied(){sim::s.errors.push_back(kTrayActionDenied);}
void ReportExitUnverified(bool pending){sim::s.errors.push_back(pending?kExitPending:kExitUnverified);}
bool ActivateIfCurrent(activation_policy::WindowKey k,const Intent& i,HMONITOR){
    return IntentCurrent(i,sim::H(k.hwnd)) && sim::activate(sim::H(k.hwnd));}
bool CloseWindowGracefully(HWND h){return sim::enabled(h) && sim::post(h,WM_CLOSE,0,0);}
#ifdef TRAY421_NEW_API
bool ActivateTrayIfCurrent(activation_policy::WindowKey k,const Intent& i,HMONITOR){
    return TrayIntentCurrent(i,sim::H(k.hwnd)) && sim::activate(sim::H(k.hwnd));}
bool CloseIfCurrent(activation_policy::WindowKey k){
    return Same(k,CurrentWindowKey(sim::H(k.hwnd))) && CloseWindowGracefully(sim::H(k.hwnd));}
void ReportTrayStatus(DWORD code){sim::s.errors.push_back(code);}
#else
constexpr DWORD kTrayChanged=0xEE000011,kTrayMenuUnconfirmed=0xEE000012,kTrayRequestUnconfirmed=0xEE000013,
    kExitPrompt=0xEE000014,kExitResident=0xEE000015,kExitNoWindow=0xEE000016;
#endif
}
namespace TrayBridge {
std::vector<BackgroundTrayApp> EnumerateBackgroundApps(size_t,bool){
    if(sim::s.failRefresh)throw std::runtime_error("synthetic");return sim::s.snapshot;
}
std::vector<BackgroundTrayApp> GetCachedBackgroundApps(){return sim::s.snapshot;}
}
namespace winrt {
struct handle {
    HANDLE h{};
    void attach(HANDLE hh){h=hh;}
    HANDLE get() const{return h;}
    explicit operator bool() const{return h!=nullptr;}
};
template<class T> struct com_ptr {
    T* p{};
    T** put(){return &p;}
    T* get(){return p;}
    T* operator->(){return p;}
    explicit operator bool()const{return p!=nullptr;}
    template<class U> com_ptr<U> try_as(){return {static_cast<U*>(p)};}
};
}
struct ScopedComInit {explicit ScopedComInit(DWORD){}};
struct IApplicationActivationManager {
    HRESULT ActivateApplication(LPCWSTR,LPCWSTR,DWORD,DWORD*){++sim::s.launch;return E_FAIL;}
};
constexpr int AO_NONE=0;
namespace sim {
struct Condition {};
struct Accessible {
    std::vector<Element>* items=nullptr;
    Element* item=nullptr;
    HRESULT get_CurrentProcessId(int* v){*v=sh;return S_OK;}
    HRESULT get_CurrentIsEnabled(BOOL* v){*v=item->usable;return S_OK;}
    HRESULT get_CurrentName(BSTR* p){*p=item->label.data();return S_OK;}
    HRESULT get_CurrentAutomationId(BSTR* p){*p=item->id.data();return S_OK;}
    HRESULT get_CurrentClassName(BSTR* p){*p=const_cast<wchar_t*>(L"NotifyIcon");return S_OK;}
    HRESULT FindAll(int,Condition*,Accessible** out){*out=this;return S_OK;}
    HRESULT get_Length(int* n){*n=static_cast<int>(items->size());return S_OK;}
    HRESULT GetElement(int i,Accessible** out){
        static Accessible arr[64];auto& a=arr[(items==&s.live?0:32)+i];a.item=&items->at(i);*out=&a;return S_OK;
    }
    HRESULT GetCurrentPatternAs(int,Accessible** out){*out=this;return S_OK;}
    HRESULT ShowContextMenu(){++s.providerMenus;if(item->dest)++s.wrong;else s.right();return s.providerFailed?E_FAIL:S_OK;}
    HRESULT Invoke(){++s.providerInvokes;if(item->dest)++s.wrong;else s.left(false);
        if(s.invokeLag)s.advance(s.invokeLag);
        if(s.invokeThrows)throw std::runtime_error("synthetic provider error");
        return s.providerFailed?E_FAIL:S_OK;}
};
struct Automation {
    HRESULT CreatePropertyCondition(int,VARIANT,Condition** c){static Condition cond;*c=&cond;return S_OK;}
    HRESULT CreateOrCondition(Condition*,Condition*,Condition** c){static Condition cond;*c=&cond;return S_OK;}
    HRESULT ElementFromHandle(HWND h,Accessible** out){
        static Accessible root;root.items=h==overflow?&s.folded:&s.live;*out=&root;return S_OK;
    }
    HRESULT CompareElements(Accessible* a,Accessible* b,BOOL* out){*out=a==b;return S_OK;}
};
HRESULT co(Automation** v){static Automation a; *v=&a;return S_OK;}
HRESULT co(IApplicationActivationManager**){return E_FAIL;}
}
using IUIAutomation=sim::Automation;
using IUIAutomationCondition=sim::Condition;
using IUIAutomationElement=sim::Accessible;
using IUIAutomationElementArray=sim::Accessible;
using IUIAutomationInvokePattern=sim::Accessible;
using IUIAutomationElement3=sim::Accessible;
constexpr int UIA_ButtonControlTypeId=1,UIA_ListItemControlTypeId=2,UIA_ControlTypePropertyId=3,
    TreeScope_Descendants=1,UIA_InvokePatternId=4;
std::unordered_set<DWORD> CollectAppFamilyPids(const std::wstring&,DWORD hint,const std::vector<DWORD>& known){
    std::unordered_set<DWORD> r(known.begin(),known.end());if(hint)r.insert(hint);
    if(sim::s.sameAccount)r.insert(sim::B);return r;
}
HWND FindBestAppMainWindow(const std::wstring&,DWORD id,const std::wstring& ={},bool hidden=false,bool strict=false){
    HWND h=id==sim::B?sim::mainB:sim::mainA;
    if(sim::s.delegation>=0 && strict && sim::key(h).pid!=id)return nullptr;
    if(sim::exists(h)&&sim::visible(h))return h;
    return !strict && sim::s.sameAccount && sim::visible(sim::mainB)?sim::mainB:nullptr;
}
bool IsBogusHelperWindow(HWND,const std::wstring&,bool){return false;}
std::wstring ResolveLaunchableMainExe(const std::wstring& e){return sim::s.denyLaunch?e:std::wstring{};}
bool LaunchDeElevatedViaExplorerToken(const std::wstring&,const std::wstring&, const std::function<bool()>& confirm){
    if(confirm())++sim::s.launch;
    return false;
}
DWORD QueryProcessIntegrityLevel(HANDLE h) {
    return h==GetCurrentProcess()?SECURITY_MANDATORY_MEDIUM_RID:sim::s.integrity;
}
std::mutex g_bgSnapshotMutex;
auto& g_lastBgSnapshot=sim::s.snapshot;
std::mutex g_lastNativePopupPidsMutex;
activation_policy::WindowKey g_lastNativeTrayPopup{};
#undef IID_PPV_ARGS
#define IID_PPV_ARGS(x) (x)
#define CoCreateInstance(a,b,c,d) sim::co(d)
#define SysStringLen(x) wcslen(x)
#define SysFreeString(x) ((void)0)
namespace slowSink {
    std::atomic<bool> active{}, entered{}, allow{}, overBudget{}, duplicate{}, sourceBlock{};
    std::atomic<int> source{}, ends{}, onUI{};
    std::atomic<bool> scan{};
    std::atomic<uint64_t> last{};
    std::thread::id ui;
    bool inject(const wchar_t* line){
        if(!active.load())return false;
        const bool start=wcsstr(line,L" source=")!=nullptr;
        const bool end=wcsstr(line,L" terminal=")!=nullptr;
        if(!start && !end)return true;
        if(std::this_thread::get_id()==ui)++onUI;
        if(scan.load()){
            uint64_t id=0;
            if(swscanf_s(line,L"Tray event=%llu",&id)!=1 || !id){duplicate=true;return true;}
            if(start){
                if(last.exchange(id))duplicate=true;
                if(++source==2){
                    entered=true;
                    while(!allow.load())std::this_thread::yield();
                }
            }
            if(end){if(last.exchange(0)!=id)duplicate=true;++ends;}
            return true;
        }
        if(start==sourceBlock){
            entered.store(true);
            while(!allow.load())std::this_thread::yield();
        }
        if(start)++source;
        if(end){if(source!=1)duplicate=true;++ends;}
        return true;
    }
}
template<class... A> void noProductLogs(const wchar_t* format,A&&... args){
    wchar_t line[800]{};
    swprintf_s(line,format,std::forward<A>(args)...);
    if(!slowSink::inject(line))sim::s.log.emplace_back(line);
}
#define LOG(...) noProductLogs(__VA_ARGS__)
#define GetTickCount64() sim::s.now
#define GetTickCount() static_cast<DWORD>(sim::s.now)
#define GetCurrentProcessId() sim::self
#define GetCursorPos(p) ((*(p)=POINT{-1700,80}),TRUE)
#define GetLastInputInfo sim::input
#define GetForegroundWindow sim::active
#define GetAncestor sim::root
#define GetWindowThreadProcessId sim::pid
#define GetWindow sim::parent
#define GetClassNameW sim::cls
#define InternalGetWindowText sim::title
#define GetWindowTextW sim::title
#define IsWindow sim::exists
#define IsWindowVisible sim::visible
#define IsWindowEnabled sim::enabled
#define GetLastActivePopup sim::activePopup
#define IsHungAppWindow(h) FALSE
#define IsIconic sim::iconic
#define GetWindowRect sim::rect
#define GetWindowPlacement sim::place
#define GetWindowLongPtrW sim::style
#define GetWindowLongW sim::style
#define MonitorFromPoint(...) ((HMONITOR)1)
#define GetMonitorInfoW sim::monInfo
#define GetSystemMetrics(metric) ((metric)==SM_CXSCREEN?1920:(metric)==SM_CYSCREEN?1080:6)
#define GetShellWindow() sim::shell
#define SetWindowPos sim::move
#define FindWindowExW sim::findEx
#define FindWindowW sim::find
#define EnumWindows sim::enumerate
#define OpenProcess sim::open
#define GetProcessTimes sim::times
#define CloseHandle(x) ((void)0)
#define WaitForSingleObject sim::wait
#define QueryFullProcessImageNameW sim::image
#define GetApplicationUserModelId(...) sim::notFound()
#define Sleep sim::s.advance
#define AllowSetForegroundWindow(x) ((void)0)
#define PostMessageW sim::post
#define TrySubmitThreadpoolCallback sim::submit
#define ShellExecuteExW(...) (++sim::s.launch,FALSE)
#define DwmGetWindowAttribute(...) E_FAIL
#define ShowWindowAsync(h,mode) ((void)(mode),++sim::s.launch,FALSE)
#define GetCapture() sim::s.capture
#define SetCapture sim::give
#define ReleaseCapture sim::release
#define SetTimer(h,id,n,cb) (sim::s.timerDelay=(n),sim::s.timer=(id),sim::s.timer)
#define GetDoubleClickTime() 220u
// Direct fixture calls have no OS device provenance. Never borrow an old
// message timestamp. The queue fixture supplies its own metadata instead.
inline BOOL noPointerSource(INPUT_MESSAGE_SOURCE*){return FALSE;}
#define GetCurrentInputMessageSource noPointerSource
#define InSendMessageEx(...) ISMEX_NOSEND
inline BOOL noQueuedTap(LPMSG, HWND, UINT, UINT, UINT){return FALSE;}
#define PeekMessageW noQueuedTap
#define GetMessageTime() static_cast<LONG>(sim::s.now)
#define KillTimer(h,id) do{if(sim::s.timer==(id))sim::s.timer=0;}while(false)
#define ClientToScreen sim::convert
#define DefWindowProcW(...) 0
#ifdef TRAY421_WINDOW
#undef GetTickCount64
#undef Sleep
#undef GetDoubleClickTime
#undef SetTimer
#undef KillTimer
#define GetTickCount64() tray421_window::now()
#define Sleep tray421_window::pause
#define GetDoubleClickTime() 500u
#define SetTimer(h,id,n,cb) (sim::s.timer=tray421_window::setTimer((id),(n))?(id):0)
#define KillTimer(h,id) do{if(sim::s.timer==(id))sim::s.timer=0;tray421_window::killTimer(id);}while(false)
#endif
#include "Tray421Intent.inl"
#include "Tray421Bridge.inl"
struct FakeContext {
    bool IsVisible() const{return false;}
    bool IsVisibleFor(int) const{return false;}
    void Hide(){}
};
namespace ContextMenuSource {constexpr int MenuBar=2;}
constexpr int kTimerTrayClick=80,kTimerNativeTrayMenu=77,kMsgTrayAsyncRefreshed=78,kBgAppsReadyMsg=79;
struct UiBase {
    HWND m_hwnd=sim::owner;
    float m_dpiScale=1;
    FakeContext ctxt;
    FakeContext* m_contextMenu=&ctxt;
    std::shared_ptr<std::atomic<bool>> m_trayLifetime=std::make_shared<std::atomic<bool>>(true);
    uint64_t m_trayPressEpoch=0;
    TrayBridge::TrayPress m_trayPress;
#ifdef TRAY421_NEW_API
    TrayBridge::TrayClicks m_trayClicks;
#endif
    TrayBridge::NativeMenuRequest m_trayMenuRequest;
    bool m_releasingTrayCapture=false;
    std::vector<BackgroundTrayApp> m_bgApps;
    struct Callbacks{
        std::function<bool(const BackgroundTrayApp&)> onTryRestoreBackgroundApp;
        std::function<void()> onToggleTrayCollapsed,onToggleNativeTaskbar;
        std::function<void(std::wstring)> onTogglePinTrayApp;
    } m_callbacks;
    void Redraw(){}
    void ShowTrayFallback(const BackgroundTrayApp&,int,int){++sim::s.local;}
};
struct MenuBarWindow:UiBase {
#include "Tray421BarData.inl"
    bool m_enabled=true,m_fullscreenHidden=false,m_tempPassThrough=false,m_dropStaleUntilPress=false,
        m_bgDragDetached=false,m_suppressNextClickUp=false,m_trayCollapsed=false,m_imeNativeMode=false;
    int m_pressedBgItemIdx=-1,m_pressedHitIndex=-1,m_barLeftPx=-1900,m_barTopPx=0,m_widthPx=1880,m_heightPx=32;
    HMONITOR m_monitor=nullptr;
    std::wstring m_position=L"top",m_pressedBgPinKey;
    BarBinding m_barPress;
    BarItemId m_openDropdownItem=BarItemId::None;
    std::vector<BarHitItem> m_items{{BarItemId::BgApp,0,20,0,35,28},{BarItemId::BgApp,1,60,0,35,28}};
    POINT m_pressStartPt{};
    uint64_t m_pressStartMs=0;
    BarBinding BindBar(int)const;
    int HitTest(float,float) const;
    LRESULT HandleMessage(HWND,UINT,WPARAM,LPARAM);
    void HandleItemClick(const BarHitItem&,bool);
    void CancelTrayMenuRequest();
    void ScheduleTrayRefresh(){}
    void ClearTrayAppAttentionByPinKey(const std::wstring&){}
};
struct DockTrayPopupWindow:UiBase {
#include "Tray421PanelData.inl"
    bool m_visible=true;
    ULONGLONG m_lastContextMenuTickMs=0;
    struct Layer {float ShadowPadPx()const{return 0;}} m_glass;
    RectF m_rcClose{},m_rcCollapse{},m_rcRefresh{},m_rcFooter{},m_rcListViewport{10,1,330,200};
    std::vector<VisibleTrayHit> m_trayHits{{0,{20,5,120,30},{80,5,20,30},{105,5,30,30}},
                                        {1,{150,5,120,30},{215,5,20,30},{240,5,30,30}}};
    std::vector<QuickTile> m_tiles;
    void Hide(){m_visible=false;CancelTrayMenuRequest();}
    void RefreshIcons(bool){}
    void CancelTrayMenuRequest();
#ifdef TRAY421_NEW_API
    bool m_exitViaTrayMenu=false;
    void ShowAppContextMenu(const BackgroundTrayApp&,int,int,bool=false);
#else
    void ShowAppContextMenu(const BackgroundTrayApp&,int,int);
#endif
    int HitTrayPart(float,float,bool,const BackgroundTrayApp*&)const;
    LRESULT HandleMessage(HWND,UINT,WPARAM,LPARAM);
};
#include "Tray421Bar.inl"
#include "Tray421Panel.inl"

namespace replay {
using namespace sim;
int failures=0,checks=0;
const char* current="";
void check(bool ok,int line,const char* expr){
    ++checks;
    if(!ok && ++failures<=400)std::printf("FAIL %s line=%d %s\n",current,line,expr);
}
#define CHECK(e) replay::check(!!(e),__LINE__,#e)
BackgroundTrayApp app(bool other=false,bool callback=true,bool main=false) {
    BackgroundTrayApp a;
    a.name=other?L"Other":L"Test";a.tooltip=a.name;a.pinKey=other?L"test#b":L"test";
    a.exePath=img;a.pid=other?B:A;a.pids={a.pid};
    if(callback){a.trayCallbackHwnd=other?cb2:cb;a.callbackProof=key(a.trayCallbackHwnd);}
    if(main){a.mainHwnd=other?mainB:mainA;a.mainProof=key(a.mainHwnd);}
    a.notifyUid=42;
    return a;
}
template<class UI>
void init(UI& u,BackgroundTrayApp a=app()){
    u.m_bgApps={std::move(a),app(true)};
    s.snapshot=u.m_bgApps;
}
template<class UI>
void button(UI& u,UINT message,int x=33,int y=16){
    u.HandleMessage(owner,message,0,MAKELPARAM(static_cast<int>(x*u.m_dpiScale),static_cast<int>(y*u.m_dpiScale)));
}
template<class UI>
void click(UI& u,bool right=false,int x=33){
    button(u,right?WM_RBUTTONDOWN:WM_LBUTTONDOWN,x);
    button(u,right?WM_RBUTTONUP:WM_LBUTTONUP,x);
}
template<class UI>
void flush(UI& u){
    run();
    for(int i=0;i<150 && s.timer;++i){
        s.advance(32);u.HandleMessage(owner,WM_TIMER,s.timer,0);run();
    }
    std::printf("TRACE %s A:click=%d double=%d menu=%d B=%d UIA=%d close=%d move=%d local=%d errors=%d first=%08lX synthetic_ms=%llu\n",
        current,s.clickA,s.doubleA,s.menuA,s.wrong,s.providerInvokes+s.providerMenus,s.closeA,s.moved,s.local,
        int(s.errors.size()),s.errors.empty()?0:s.errors.front(),s.now-10000);
    CHECK(!s.timer);
    const std::string label=current;
    if(label=="menu/target-supersedes-unsubmitted" || label=="right/retired-callback" ||
       label=="right/owner-hidden" || label=="right/aborted"){
        int sources=0,ends=0;
        for(auto& row:s.log){
            if(row.starts_with(L"Tray event=") && row.find(L" source=")!=std::wstring::npos)++sources;
            if(row.starts_with(L"Tray event=") && row.find(L" terminal=")!=std::wstring::npos)++ends;
        }
        std::printf("TRACE-END %s begins=%d terminal=%d\n",current,sources,ends);
        CHECK(sources>0 && sources==ends);
    }
}
bool one(DWORD code){return s.errors.size()==1 && s.errors[0]==code;}
bool none(){return !s.wrong && !s.launch && !s.movedWrong;}
bool waitExit(){
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(!done.load() && std::chrono::steady_clock::now()<end)std::this_thread::yield();
    return done.load()>0;
}
void quit(BackgroundTrayApp a){
    done=0;TrayBridge::QuitBackgroundApp(a,[]{++done;});run();
    if(!waitExit())std::exit(5);
}
template<class UI>
void anchorTest(int dpi,int side,bool v4) {
    current="530/position";
    s.reset(v4?L"QSystemTrayIconSys":L"Chrome_StatusTrayWindow");
    s.focusOnMenu=true;
    s.work=side<0?RECT{-2560,-500,0,940}:RECT{0,0,1920,1080};
    s.drawerAt={s.work.left+180,s.work.top+120};
    UI u;init(u);u.m_dpiScale=dpi/100.0f;
    constexpr bool bar=std::is_same_v<UI,MenuBarWindow>;
    int anchorX=0,anchorY=0;
    if constexpr(bar){
        u.m_barLeftPx=s.work.left+160;u.m_barTopPx=s.work.top+4;
        u.m_heightPx=std::lround(32*u.m_dpiScale);
        anchorX=u.m_barLeftPx+std::lround(37.5f*u.m_dpiScale);
        anchorY=u.m_barTopPx+u.m_heightPx+std::lround(4*u.m_dpiScale);
    } else {
        anchorX=s.drawerAt.x+int(33*u.m_dpiScale);
        anchorY=s.drawerAt.y+int(16*u.m_dpiScale);
    }
    click(u,true);flush(u);
    auto ok=s.menuA==1 && !s.local && s.errors.empty() && none() && s.moved==1 &&
        s.posX==anchorX-60 && s.posY==anchorY && s.posX>=s.work.left && s.posX+180<=s.work.right &&
        s.posY>=s.work.top && s.posY+160<=s.work.bottom;
    if(v4)ok=ok && s.traffic.size()==1 && GET_X_LPARAM(s.traffic[0].wp)==anchorX &&
        GET_Y_LPARAM(s.traffic[0].wp)==anchorY && HIWORD(s.traffic[0].lp)==42;
    std::printf("ANCHOR path=%s dpi=%d side=%d protocol=%s target=%d,%d pos=%d,%d moves=%d A=%d B=%d ok=%d\n",
        bar?"bar":"drawer",dpi,side,v4?"qt":"electron",anchorX,anchorY,s.posX,s.posY,s.moved,s.menuA,s.wrong,int(ok));
    CHECK(ok);
}
void tests(){
    for(bool right:{false,true})for(bool exact:{false,true}){
        current=exact?"uia/strong-tooltip":"uia/wrong-generic";s.reset(L"Unknown");s.enableUia=true;
        s.live={{L"Test",L"NotifyIcon",1}};
        if(exact)s.folded={{L"Test A",L"NotifyIcon",0}};
        auto a=app(false,false);a.tooltip=L"Test A";
        MenuBarWindow u;init(u,a);click(u,right);flush(u);
        CHECK(s.providerInvokes+s.providerMenus==int(exact) && s.clickA+s.menuA==int(exact) && none());
    }

    for(bool known:{false,true})for(bool right:{false,true}){
        current=known?"uid/zero-registered":"uid/missing-default";s.reset();
        auto a=app();a.notifyUid=0;
        []<class Row>(Row& item,bool present){
            if constexpr(requires{item.notifyUidKnown;})item.notifyUidKnown=present;
        }(a,known);
        MenuBarWindow u;init(u,a);click(u,right);flush(u);
        CHECK(s.traffic.size()==2 && s.traffic[0].wp==unsigned(!known) && s.traffic[1].wp==unsigned(!known) &&
              s.menuA+s.clickA==1 && !s.local && none());
    }
    for(bool right:{false,true}){
        current="uid/truncated-v4";s.reset(L"QSystemTrayIconSys");auto a=app();a.notifyUid=0x1002a;
        MenuBarWindow u;init(u,a);click(u,right);flush(u);
        CHECK(s.traffic.empty() && !s.providerInvokes && s.errors.size()==1 && !s.local && none());
    }
    {
        current="uid/gameviewer-right";s.reset(L"GameViewer");
        s.windows[cb].title=L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20";
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && s.traffic.size()==2 && s.traffic[0].wp==42 && s.traffic[1].wp==42 && none());
    }
    for(bool drawer:{false,true})for(bool right:{false,true}){
        current=drawer?"trace/drawer":"trace/bar";s.reset();auto a=app();
        a.name=L"SecretLabel";a.tooltip=L"PrivateMessage";a.pinKey=L"Account#123";
        if(drawer){DockTrayPopupWindow u;init(u,a);click(u,right);flush(u);}
        else {MenuBarWindow u;init(u,a);click(u,right);flush(u);}
        bool safe=true;int marked=0;std::wstring id;
        for(const auto& msg:s.log){
            if(msg.find(L"SecretLabel")!=std::wstring::npos || msg.find(L"PrivateMessage")!=std::wstring::npos ||
               msg.find(L"Account#123")!=std::wstring::npos || msg.find(a.exePath)!=std::wstring::npos)safe=false;
            if(msg.starts_with(L"Tray event=")){
                auto key=msg.substr(11,msg.find(L' ',11)-11);
                if(key.empty() || key==L"0" || (!id.empty() && id!=key))safe=false;
                id=key;++marked;
            }
        }
        CHECK(safe && marked>=3 && none());
    }

    for(bool allow:{false,true}){
        current=allow?"qqnt/login":"qqnt/detached";s.reset();
        s.procs[A].path=L"X:\\fixture\\QQNT.exe";s.windows[mainA].visible=true;
        s.windows[mainA].title=allow?L"QQ登录":L"Other thread";
        auto a=app(false,true,true);a.exePath=s.procs[A].path;a.pinKey=L"qqnt";
        MenuBarWindow u;init(u,a);click(u);flush(u);
        CHECK(s.activated==int(allow) && s.clickA==int(!allow) && !s.doubleA && none());
    }

    for(bool qq:{false,true})for(int mode:{0,1,2,3,4,5}) {
        auto native=qq?L"QQ":L"TIM";
        current=mode==0?"chat/valid-main":mode==1?"chat/valid-login":
                mode==2?"chat/own-single":mode==3?"chat/other-process-wake":mode==4?"chat/exit":"chat/two-hosts";
        s.reset();
        s.procs[A].path=s.procs[B].path=qq?L"X:\\fixture\\QQ.exe":L"X:\\fixture\\TIM.exe";
        const bool other=mode==3 || mode==5;
        if(mode==3)s.windows.erase(cb2); // child conversation only; no second tray owner
        s.sameAccount=other;
        auto& w=s.windows[other?mainB:mainA];w.visible=true;
        w.title=mode==0?std::wstring(native):mode==1?std::wstring(native)+L"登录":L"Child conversation";
        auto a=app(false,!other,!other);
        a.name=native;a.exePath=s.procs[A].path;a.pinKey=qq?L"qq":L"tim";a.pids={A,B};
        if(mode==4){
            quit(a);CHECK(!s.closeA && !s.activated && s.errors.size()==1 && none());
        } else if(other){
            TrayBridge::ActivateOrLaunchBackgroundApp(a);run();
            CHECK(s.clickA==int(mode==3) && s.activated==0 && !s.doubleA && !s.wrong && !s.launch);
        } else {
            MenuBarWindow u;init(u,a);click(u);flush(u);
            CHECK(s.clickA==int(mode==2) && s.activated==int(mode<2) && !s.doubleA && none());
        }
    }
    {
        current="launch/denied-is-terminal";s.reset();
        s.procs[A].path=L"X:\\fixture\\feishu.exe";s.denyLaunch=true;
        auto a=app();a.exePath=s.procs[A].path;a.pinKey=L"feishu";
        TrayBridge::ActivateOrLaunchBackgroundApp(a);run();
        CHECK(s.launch==1 && s.traffic.empty() && !s.providerInvokes && s.errors.size()==1 && !s.wrong);
    }
    {
        current="launch/late-denial-is-terminal";s.reset(L"Unknown");
        s.procs[A].path=L"X:\\fixture\\cloudmusic.exe";s.denyLaunch=true;
        auto a=app(false,false);a.exePath=s.procs[A].path;a.pinKey=L"cloudmusic";
        TrayBridge::ActivateOrLaunchBackgroundApp(a);run();
        CHECK(s.launch==1 && s.traffic.empty() && s.errors.size()==1 && !s.wrong);
    }

    for(int dpi:{100,110,125,150,175})for(int side:{1,-1})for(bool v4:{false,true}){
        anchorTest<MenuBarWindow>(dpi,side,v4);
        anchorTest<DockTrayPopupWindow>(dpi,side,v4);
    }
#if defined(TRAY421_NEW_API) && !defined(TRAY421_COMMON)
    for(auto f:{Position::Transient,Position::Repaint,Position::Denied,Position::Delayed,
                Position::Reused,Position::Retarget,Position::Clipped,Position::Zero,Position::Ignored}){
        s.reset();s.layout=f;s.work={0,0,1920,1080};
        current=f==Position::Transient?"530/transient":f==Position::Repaint?"530/toolkit-layout":
            f==Position::Denied?"530/move-denied":f==Position::Delayed?"530/async-delayed":
            f==Position::Reused?"530/reused":f==Position::Retarget?"530/new-foreground":
            f==Position::Clipped?"530/clipped":f==Position::Zero?"530/zero-rect":"530/dropped-move";
        MenuBarWindow u;init(u);u.m_barLeftPx=f==Position::Clipped?1800:130;
        click(u,true);flush(u);s.advance(110);
        const bool good=f==Position::Transient || f==Position::Repaint || f==Position::Delayed ||
                        f==Position::Clipped || f==Position::Zero;
        const auto box=s.windows.at(menu).bounds;
        const int expected=f==Position::Clipped?1734:108;
        const bool located=box.left==expected && box.top==36 && box.right==expected+180 && box.bottom==196;
        const int requests=f==Position::Transient || f==Position::Repaint?2:1;
        int verified=0;
        for(const auto& line:s.log)if(line.find(L"placement=verified")!=std::wstring::npos)++verified;
        std::printf("VERIFY %s posts=%d moved=%d exact=%d verified=%d bounds=%ld,%ld,%ld,%ld\n",
            current,s.menuA,s.moved,int(located),verified,box.left,box.top,box.right,box.bottom);
        CHECK(s.menuA==1 && !s.local && !s.providerMenus && !s.providerInvokes && none() &&
              s.errors.empty() && s.moved==requests && located==good && verified==int(good));
    }


#ifndef TRAY421_WITNESS
    // Hold the simulated sink in a background worker until Cancel or
    // ObserveRows returns, or hold the terminal itself through the caller.
    // A watchdog releases the sink on the failing implementation.
    for(int path=0;path<4;++path) {
        current="menu/slow-log";s.reset();
        auto a=app();s.snapshot={a};
        TrayBridge::NativeMenuRequest req;
        slowSink::ui=std::this_thread::get_id();
        slowSink::source=0;slowSink::ends=0;slowSink::onUI=0;
        slowSink::overBudget=false;slowSink::entered=false;slowSink::allow=false;slowSink::duplicate=false;
        slowSink::sourceBlock=path<2;slowSink::active=true;
        const bool accepted=req.Start(owner,a,45,21);
        if(!accepted || s.jobs.empty())std::exit(27);
        auto job=s.jobs.front();s.jobs.erase(s.jobs.begin());
        std::thread worker;
        if(path<3)worker=std::thread([job]{job.first(nullptr,job.second);});
        if(path<2){
            const auto max=std::chrono::steady_clock::now()+std::chrono::seconds(4);
            while(!slowSink::entered.load() && std::chrono::steady_clock::now()<max)std::this_thread::yield();
            if(!slowSink::entered.load())std::exit(28);
        } else if(path==2)worker.join();
        const auto start=std::chrono::steady_clock::now();
        std::thread watchdog([&]{
            while(!slowSink::allow.load() && std::chrono::steady_clock::now()-start<std::chrono::milliseconds(340))
                std::this_thread::yield();
            if(!slowSink::allow.load()){slowSink::overBudget=true;slowSink::allow=true;}
        });
        bool receipt=true;
        if(path==0 || path==3)req.Cancel();
        if(path==1)req.ObserveRows({});
        if(path==2){int x=0,y=0;BackgroundTrayApp out;
            receipt=req.Poll(s.snapshot,out,x,y)==TrayBridge::NativeMenuRequest::Result::Opened;}
        const double dt=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        slowSink::allow=true;
        watchdog.join();
        if(worker.joinable())worker.join();
        std::thread drain([&]{if(path==3)job.first(nullptr,job.second);run();});drain.join();
        slowSink::active=false;
        std::printf("STALL path=%d duration=%.3f waited=%d ui_records=%d starts=%d ends=%d posted=%d wrong=%d\n",
            path,dt,int(slowSink::overBudget.load()),int(slowSink::onUI),int(slowSink::source),int(slowSink::ends),
            s.menuA,s.wrong);
        CHECK(receipt && !slowSink::overBudget && !slowSink::onUI && slowSink::source==1 && slowSink::ends==1 &&
              !slowSink::duplicate && !req.Pending() && s.menuA==int(path==2) && none());
    }
    // Saturate and recover the local diagnostics queue. Its limit must
    // not change unrelated menu dispatch, issue a retry or block the UI.
    {
        current="menu/queue-exhausted";s.reset();
        auto a=app();s.snapshot={a};TrayBridge::NativeMenuRequest req;
        s.poolReject=true;int accepted=0;
        for(int i=0;i<20;++i)accepted+=int(req.Start(owner,a,45,21));
        const bool empty=s.jobs.empty() && !req.Pending() && s.log.empty() && s.menuA==0;
        s.poolReject=false;const bool started=req.Start(owner,a,45,21);
        run();
        int x=0,y=0;BackgroundTrayApp out;
        const auto result=req.Poll(s.snapshot,out,x,y);
        run();
        int starts=0,ends=0,dropped=0,deferrals=0;
        for(auto& row:s.log) {
            if(row.find(L" source=")!=std::wstring::npos)++starts;
            if(row.find(L" terminal=")!=std::wstring::npos)++ends;
            if(row.find(L" dropped=4")!=std::wstring::npos)++dropped;
            if(row.find(L" deferred=20")!=std::wstring::npos)++deferrals;
        }
        std::printf("BACKLOG rejected=%d empty=%d starts=%d ends=%d loss_reported=%d defer_reported=%d posted=%d wrong=%d\n",
            20-accepted,int(empty),starts,ends,dropped,deferrals,s.menuA,s.wrong);
        CHECK(!accepted && empty && started && result==TrayBridge::NativeMenuRequest::Result::Opened &&
              starts==17 && ends==17 && dropped==17 && deferrals==17 && s.menuA==1 && none());
    }
    // Two failed menu submissions occupy consecutive slots. While the
    // second is being consumed, publish behind the scan into the first.
    // Exactly one further drain must handle it even without new traffic.
    {
        current="menu/drain-handoff";
        int success=0,followUps=0,records=0,touched=0,incorrect=0;
        for(int i=0;i<100;++i){
            s.reset();auto a=app();s.snapshot={a};TrayBridge::NativeMenuRequest req;
            slowSink::source=0;slowSink::ends=0;slowSink::onUI=0;slowSink::last=0;
            slowSink::entered=false;slowSink::allow=false;slowSink::duplicate=false;
            slowSink::scan=true;slowSink::active=true;
            const auto reject=[&]{s.refuseFirst=1;return !req.Start(owner,a,45,21);};
            if(!reject() || !reject() || s.jobs.size()!=1)std::exit(29);
            auto job=s.jobs.front();s.jobs.clear();
            std::thread first([job]{job.first(nullptr,job.second);});
            const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            while(!slowSink::entered.load() && std::chrono::steady_clock::now()<end)std::this_thread::yield();
            const bool late=slowSink::entered.load() && reject();
            slowSink::allow=true;first.join();
            const bool oneMore=s.jobs.size()==1;
            followUps+=int(oneMore);
            std::thread second([]{run();});second.join();
            slowSink::active=false;slowSink::scan=false;
            records+=slowSink::source+slowSink::ends;
            touched+=slowSink::onUI;
            incorrect+=s.menuA+s.wrong;
            success+=int(late && oneMore && !req.Pending() && !slowSink::duplicate && slowSink::last==0 &&
                         slowSink::source==3 && slowSink::ends==3 && !slowSink::onUI && !s.menuA && none());
        }
        std::printf("HANDOFF ok=%d followups=%d records=%d ui_records=%d wrong=%d\n",
                    success,followUps,records,touched,incorrect);
        CHECK(success==100 && followUps==100 && records==600 && !touched && !incorrect);
    }
#endif
    // The same PID/TID/HWND and class no longer authorize movement or
    // cancellation if ownership changed while the popup was being laid out.
    for(int variant=0;variant<7;++variant){
        current=variant==0?"530/owner-out":variant==1?"530/owner-added":variant==2?"530/owner-gone":
                variant==3?"530/owner-reused":variant==4?"530/owner-held":
                variant==5?"530/owner-foreign":"530/owner-corrected";
        s.reset();s.work={0,0,1920,1080};
        s.menuOwner=variant==1?nullptr:variant==5?cb2:cb;
        if(variant==0)s.layout=Position::NewOwner;
        if(variant==6)s.layout=Position::Transient;
        MenuBarWindow u;init(u);click(u,true);flush(u);s.advance(110);
        auto& popup=s.windows.at(menu);
        if(variant==1)popup.parent=cb;
        if(variant==2)popup.parent=nullptr;
        if(variant==3)++s.windows.at(cb).epoch;
        TrayBridge::DismissActiveNativeTrayPopup();
        const bool original=variant==4 || variant==6;
        const int cancels=static_cast<int>(std::count_if(s.traffic.begin(),s.traffic.end(),
                [](const Frame& f){return f.msg==WM_CANCELMODE;}));
        std::printf("OWNER %s moved=%d cancels=%d visible=%d\n",current,s.moved,cancels,int(popup.visible));
        CHECK(s.menuA==1 && !s.local && none() && popup.visible!=original && cancels==int(original) &&
            s.moved==(variant==5?0:variant==6?2:1) &&
            (variant==5?one(Launcher::kTrayMenuUnconfirmed):s.errors.empty()));
    }

    // Two independent rows can claim the same process in different roles.
    // Discovery hints (pids) alone are intentionally not ownership.
    for(bool right:{false,true})for(int mode=0;mode<8;++mode){
        current=right?"419/right":"419/left";
        s.reset();
        constexpr DWORD child=9001;
        s.procs[child]={};
        s.windows.at(cb).pid=child;s.windows.at(cb).tid=6060;
        s.menuPid=child;s.menuTid=6060;
        auto a=app(false,true,true);a.pids={A,child,B};
        auto b=app(true,false,true);b.pids={B};
        if(mode==0 || mode==1){b.pid=child;b.mainHwnd=nullptr;b.mainProof={};}
        if(mode==2){s.windows.at(mainB).pid=child;b.mainProof=key(mainB);}
        if(mode==3){s.windows.at(cb2).pid=A;b.trayCallbackHwnd=cb2;b.callbackProof=key(cb2);}
        if(mode==4){s.windows.at(mainA).pid=B;a.mainProof=key(mainA);}
        if(mode==5){s.windows.at(cb2).pid=child;b.trayCallbackHwnd=cb2;b.callbackProof=key(cb2);s.msg.pop_back();}
        if(mode==6){b.pids={B,child,A};}
        MenuBarWindow u;init(u,a);
        s.snapshot=mode==1?std::vector<BackgroundTrayApp>{b}:mode==7?
                     std::vector<BackgroundTrayApp>{a}:std::vector<BackgroundTrayApp>{a,b};
        const bool unique=TraySlotUnique(a);
        click(u,right);flush(u);
        const bool grant=mode>=6;
        std::printf("SHARED direction=%s mode=%d unique=%d received=%d reports=%zu\n",
            right?"right":"left",mode,int(unique),s.menuA+s.clickA,s.errors.size());
        CHECK(unique==grant && s.menuA==int(right && grant) && s.clickA==int(!right && grant) &&
              !s.local && !s.providerMenus && !s.providerInvokes && !s.doubleA && none() &&
              s.moved==int(right && grant) && (grant || (s.traffic.empty() && s.errors.size()==1)));
    }

    // A verified callback process can delegate rendering to its original
    // primary window, not just to any owner in the same installation.
    for(int mode=0;mode<11;++mode){
        current="420/delegate";
        s.reset();
        constexpr DWORD child=9001;
        s.procs[child]={};
        s.windows.at(cb).pid=child;s.windows.at(cb).tid=6060;
        s.menuOwner=mainA;
        if(mode==1)s.menuTid=6061;
        if(mode==2)s.menuOwner=nullptr;
        if(mode==3)s.menuOwner=mainB;
        if(mode==4){s.windows[prompt]={A,1011,1,L"Other"};s.menuOwner=prompt;}
        if(mode==5)s.onFirstMenu=[] {++s.windows.at(mainA).epoch;};
        if(mode==6)s.onFirstMenu=[] {s.windows.at(mainA).elevated=true;};
        if(mode==7)s.secondPid=child;
        if(mode==8)s.onFirstMenu=[] {auto b=app(true,false);b.pid=9001;s.snapshot.push_back(b);};
        if(mode==9)s.onFirstMenu=[] {s.procs[A].started=2;};
        auto a=app(false,true,mode!=10);a.pids={A,child};a.processBirth=a.callbackBirth=1;
        DockTrayPopupWindow u;init(u,a);click(u,true);flush(u);
        TrayBridge::DismissActiveNativeTrayPopup();
        const bool grant=mode<2;
        int confirmed=0;
        for(const auto& log:s.log)if(log.find(L"confirmation=menu")!=std::wstring::npos)++confirmed;
        std::printf("DELEGATE mode=%d received=%d confirmed=%d reports=%zu moved=%d\n",
                    mode,s.menuA,confirmed,s.errors.size(),s.moved);
        CHECK(s.menuA==1 && !s.local && !s.providerMenus && !s.providerInvokes && !s.moved && none() &&
              confirmed==int(grant) && visible(menu) && (grant?s.errors.empty():one(Launcher::kTrayMenuUnconfirmed)));
    }

    // The captured primary is distinct from the callback. Never treat a
    // process family by itself as authorization to foreground a sibling.
    for(int mode=0;mode<29;++mode){
        current="delegated/wake";s.reset();s.delegation=mode;
        constexpr DWORD child=9001;
        s.procs[child]={};
        if(mode!=9){s.windows.at(cb).pid=child;s.windows.at(cb).tid=6060;}
        s.procs[child].path=s.procs[A].path=L"X:\\fixture\\QQ.exe";
        s.windows[mainA].title=L"QQ";
        s.windows[mainB].visible=true;
        s.windows[mainA].visible=mode==12;
        auto a=app(false,true,mode!=8);a.pids={A,child};a.processBirth=a.callbackBirth=1;
        a.pinKey=L"qq";a.name=L"QQ";a.exePath=s.procs[A].path;a.notifyUid=25;
        if(mode==10){a.processBirth=0;a.callbackBirth=0;}
        if(mode==19){
            a.pinKey=L"tim";a.name=L"TIM";s.windows[mainA].title=L"TIM";
            a.exePath=s.procs[A].path=s.procs[child].path=L"X:\\fixture\\TIM.exe";
        }
        if(mode==20){a.pinKey=L"qq#A";a.isMultiInstanceAccount=true;}
        if(mode==21)a.callbackBirth=0;
        if(mode==27)s.windows[notify]={A,1011,1,L"AppOwned",L"",false};
        s.snapshot={a,app(true)};
        s.clickOpens=true;
        const auto pending=std::make_shared<const Intent>(Launcher::BeginIntent());
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Wake,pending);
        run();
        const bool valid=mode==0 || mode==1 || mode==9 || mode==12 || mode==14 ||
                         mode==19 || mode==20 || mode==27;
        int confirmations=0;
        for(const auto& m:s.log)if(m.find(L"confirmation=visible")!=std::wstring::npos)++confirmations;
        std::printf("WAKE mode=%d sent=%d main_visible=%d activated=%d confirmed=%d wrong=%d errors=%zu\n",
            mode,s.clickA,int(visible(mainA)),s.activated,confirmations,s.wrong,s.errors.size());
        CHECK(none() && s.clickA==int(mode!=12) && !s.doubleA && visible(mainA)==(mode!=28) && s.activated==int(valid) &&
              (!valid || s.errors.empty()) && (!valid || mode==12 || confirmations==1));
    }
    // The primary may appear *between* the last visibility sample and
    // GetForegroundWindow. Real activation and unrelated supersession must
    // never be interchangeable, even when the foreground PID is unchanged.
    for(int split:{0,1})for(int race=0;race<18;++race){
        current="delegated/foreground-race";s.reset();s.delegation=0;
        constexpr DWORD child=9001;
        if(split){s.procs[child]={};s.windows.at(cb).pid=child;s.windows.at(cb).tid=6060;}
        s.procs[A].path=L"X:\\fixture\\QQ.exe";
        if(split)s.procs[child].path=s.procs[A].path;
        s.windows[mainA].title=L"QQ";s.windows[mainB].visible=true;
        auto a=app(false,true,race!=10);
        if(split)a.pids.push_back(child);
        a.processBirth=a.callbackBirth=1;
        if(race==11)a.processBirth=0;
        if(race==12)a.callbackBirth=0;
        a.pinKey=L"qq";a.name=L"QQ";a.exePath=s.procs[A].path;a.notifyUid=25;
        s.snapshot={a,app(true)};s.clickOpens=true;
        int interleaved=0;
        s.onFocusAfterClick=[&]{
            ++interleaved;
            s.advance(25);
            switch(race){
            case 1:s.focus=mainB;break;
            case 2:++s.windows.at(mainA).epoch;break;
            case 3:++s.windows.at(cb).epoch;break;
            case 4:++g_intentSerial;break;
            case 5:s.windows.at(mainA).title=L"Other conversation";break;
            case 6:s.windows.at(mainA).parent=mainB;break;
            case 7:s.windows.at(mainA).elevated=true;break;
            case 8:s.procs[A].started=2;break;
            case 9:s.windows.at(mainA).enabled=false;break;
            case 13:s.snapshot.front().mainProof.epoch=2;break;
            case 14:s.windows.at(mainA).title=L"QQ登录";break;
            case 15:s.windows[notify]=s.windows.at(mainA);s.focus=notify;break;
            case 16:s.advance(3100);break;
            case 17:s.windows.at(mainA).visible=false;break;
            }
        };
        const auto pending=std::make_shared<const Intent>(Launcher::BeginIntent());
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Wake,pending);
        run();
        const bool valid=race==0 || race==14;
        int confirmations=0,superseded=0;
        for(const auto& m:s.log){
            if(m.find(L"confirmation=visible")!=std::wstring::npos)++confirmations;
            if(m.find(L"terminal=superseded")!=std::wstring::npos)++superseded;
        }
        std::printf("RACE split=%d mode=%d sent=%d interleaved=%d confirmed=%d activated=%d superseded=%d reports=%zu wrong=%d\n",
                    split,race,s.clickA,interleaved,confirmations,s.activated,superseded,s.errors.size(),s.wrong);
        CHECK(none() && !s.providerInvokes && !s.doubleA && s.clickA==1 && interleaved==1 &&
              confirmations==int(valid) && s.activated==int(valid) && superseded==int(!valid) && s.errors.empty());
    }
    for(int stage=0;stage<3;++stage){
        current="menu/trace-cancel-queue";s.reset();
        MenuBarWindow u;init(u);
        if(stage==1)s.refuseFirst=1; // the menu job failed, but diagnostics can still run
        click(u,true);
        if(stage==0){u.CancelTrayMenuRequest();u.CancelTrayMenuRequest();}
        flush(u);
        int sources=0,ends=0;bool ordered=true;
        for(const auto& row:s.log){
            if(!row.starts_with(L"Tray event="))continue;
            if(row.find(L" source=")!=std::wstring::npos)++sources;
            if(row.find(L" terminal=")!=std::wstring::npos){++ends;if(sources!=1)ordered=false;}
        }
        std::printf("QUEUE stage=%d starts=%d terminals=%d order=%d\n",stage,sources,ends,int(ordered));
        CHECK(none() && sources==1 && ends==1 && ordered && s.menuA==int(stage==2));
    }
    // A menu in the same process but on an unrelated GUI thread is not
    // proof that *our* callback produced a menu. An explicit owner can bind it.
    for(bool owned:{false,true}){
        current=owned?"menu/other-thread-owned":"menu/other-thread-unrelated";
        s.reset();s.menuTid=9009;s.menuOwner=owned?cb:nullptr;
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && !s.local && !s.moved && visible(menu) && none() &&
              (owned?s.errors.empty():one(Launcher::kTrayMenuUnconfirmed)));
    }
    // The work-item deadline expires either before receipt or after it.
    // Never report an already posted request as if delivery had been refused.
    for(int phase:{0,1,2}){
        current=phase==0?"wake/expired-before":phase==1?"wake/expired-after":"wake/late-window";
        s.reset();s.clickOpens=phase==2;s.delay=700;
        auto a=app();TrayBridge::ActivateOrLaunchBackgroundApp(a);
        s.advance(phase==0?3010:2100);run();
        CHECK(s.clickA==int(phase!=0) && !s.doubleA && s.activated==int(phase==2) && none() &&
              (phase==0?one(Launcher::kTrayActionDenied):phase==1?one(Launcher::kTrayRequestUnconfirmed):s.errors.empty()));
    }
    for(int response:{0,1,2,3}){
        current=response==0?"provider/slow-no-window":response==1?"provider/slow-then-error":
                response==2?"provider/slow-visible":"provider/exception-after-receipt";
        s.reset(L"Unknown");s.enableUia=true;s.live={{L"Test",L"NotifyIcon",0}};
        s.invokeLag=3100;s.clickOpens=response==2;s.providerFailed=response==1;s.invokeThrows=response==3;
        auto a=app();TrayBridge::ActivateOrLaunchBackgroundApp(a);run();
        CHECK(s.providerInvokes==1 && s.clickA==1 && !s.doubleA && s.activated==int(response==2) &&
              (response==2?s.errors.empty():one(Launcher::kTrayRequestUnconfirmed)) && none());
    }
    for(int kind:{0,1,2,3}){
        current=kind==0?"trace/early-refused":kind==1?"trace/early-expired":
            kind==2?"trace/accepted-no-window":"trace/visible";
        s.reset();s.windows[cb].elevated=!kind;s.windows[mainA].visible=kind==3;
        auto a=app(false,true,kind==3);
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Single);
        if(kind==1)s.advance(3101);
        run();
        int terminal=0,selection=0;
        for(const auto& row:s.log){
            if(row.starts_with(L"Tray event=") && row.find(L"terminal=")!=std::wstring::npos)++terminal;
            if(row.starts_with(L"Tray event=") && row.find(L"source=")!=std::wstring::npos)++selection;
        }
        CHECK(terminal==1 && selection!=0 && none());
    }


    for(bool right:{false,true})for(int reason:{1,2,3}){
        current=right?"deny/menu":"deny/open";s.reset();
        s.enableUia=true;s.live={{L"Test",L"NotifyIcon",0}};
        s.windows[cb].elevated=reason==1;s.drop=reason==2;
        auto a=app(false,reason!=3,reason==3);
        if(reason==3){s.windows.erase(cb);s.windows[mainA].elevated=true;}
        DockTrayPopupWindow u;init(u,a);click(u,right);flush(u);
        CHECK(s.traffic.empty() && !s.local && !s.providerInvokes && !s.providerMenus &&
              one(Launcher::kTrayAccessDenied) && none());
    }
    {
        current="deny/after-partial-right";s.reset();s.failedOnlyUp=true;
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(s.traffic.size()==1 && !s.menuA && !s.local && one(Launcher::kTrayMenuUnconfirmed) && none());
    }

    for(bool conflict:{true,false}) {
        current=conflict?"token/superseded":"token/current";s.reset();s.clickOpens=true;
        auto token=std::make_shared<const Intent>(Launcher::BeginIntent());
        auto weak=std::weak_ptr<const Intent>(token);
        const auto serial=token->serial;
        TrayBridge::ActivateOrLaunchBackgroundApp(app(),nullptr,TrayBridge::TrayGesture::Wake,token);
        token.reset();
        CHECK(!weak.expired() && g_intentSerial==serial);
        if(conflict)(void)Launcher::BeginIntent();
        run();
        CHECK(weak.expired() && s.clickA==int(!conflict) && s.errors.empty() && none());
    }

    {
        current="menu/repeat-after-submission";s.reset();
        MenuBarWindow u;init(u);s.onFirstMenu=[&]{click(u,true);};
        click(u,true);flush(u);s.advance(60);
        CHECK(s.menuA==1 && visible(menu) && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/drawer-refresh-after-submit";s.reset();
        DockTrayPopupWindow u;init(u);s.onFirstMenu=[&]{
            u.m_bgApps.clear();u.m_trayMenuRequest.ObserveRows(u.m_bgApps);
        };
        click(u,true);flush(u);s.advance(60);
        CHECK(s.menuA==1 && visible(menu) && s.moved==1 && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/duplicate-bar-inflight";s.reset();
        MenuBarWindow u;init(u);click(u,true);click(u,true);flush(u);
        CHECK(s.menuA==1 && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/duplicate-drawer-inflight";s.reset();
        DockTrayPopupWindow u;init(u);click(u,true);click(u,true);flush(u);
        CHECK(s.menuA==1 && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/duplicate-exit-inflight";s.reset();
        DockTrayPopupWindow u;init(u);click(u,false,116);click(u,false,116);flush(u);
        CHECK(!s.closeA && s.menuA==1 && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/target-supersedes-unsubmitted";s.reset();
        MenuBarWindow u;init(u);click(u,true,72);click(u,true);flush(u);
        CHECK(s.menuA==1 && !s.local && s.errors.empty() && none());
    }
    {
        current="menu/press-then-release-elsewhere";s.reset();
        MenuBarWindow u;init(u);button(u,WM_RBUTTONDOWN);button(u,WM_RBUTTONUP,75);flush(u);
        CHECK(!s.menuA && !s.local && s.errors.empty() && none());
    }
    {
        current="cache/live-process-supersedes-stale";s.reset();
        auto a=app();a.processBirth=a.callbackBirth=8;s.procs[A].started=8;
        auto old=a;old.processBirth=old.callbackBirth=7;old.callbackProof.epoch=12;
        s.snapshot={old};
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Single);run();
        CHECK(s.clickA==1 && s.errors.empty() && none());
    }
    {
        current="cache/stale-selected-pid";s.reset();
        auto a=app();a.processBirth=a.callbackBirth=7;s.procs[A].started=8;
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Single);run();
        CHECK(!s.clickA && s.errors.size()==1 && none());
    }
    {
        current="cache/stale-account-slot";s.reset();
        auto a=app();a.processBirth=a.callbackBirth=8;s.procs[A].started=8;
        auto old=a;old.processBirth=old.callbackBirth=7;old.pinKey=L"test#a";
        old.isMultiInstanceAccount=true;s.snapshot={old};
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Single);run();
        CHECK(!s.clickA && s.errors.size()==1 && none());
    }
    {
        current="cache/stale-inconsistent-uid";s.reset();
        auto a=app();auto b=a;b.notifyUid=43;b.trayCallbackHwnd=nullptr;b.callbackProof={};
        s.snapshot={b};
        TrayBridge::ActivateOrLaunchBackgroundApp(a,nullptr,TrayBridge::TrayGesture::Single);run();
        CHECK(!s.clickA && s.errors.size()==1 && none());
    }
    for(bool right:{false,true})for(bool allow:{false,true}){
        current=allow?(right?"menu/rebuilt":"left/rebuilt"):(right?"menu/rebuilt-uid-changed":"left/rebuilt-uid-changed");
        s.reset();MenuBarWindow u;auto a=app();a.processBirth=a.callbackBirth=1;init(u,a);
        button(u,right?WM_RBUTTONDOWN:WM_LBUTTONDOWN);
        auto replacement=H(211);
        s.windows[replacement]=s.windows.at(cb);s.windows.erase(cb);s.msg[0]=replacement;
        a.trayCallbackHwnd=replacement;a.callbackProof=key(replacement);
        if(!allow)++a.notifyUid;
        s.snapshot[0]=u.m_bgApps[0]=a;
        button(u,right?WM_RBUTTONUP:WM_LBUTTONUP);flush(u);
        CHECK((right?s.menuA:s.clickA)==int(allow) && s.errors.empty() && !s.doubleA && none());
    }
    {
        current="exit/bad-primary-sibling";s.reset();s.windows[mainB].visible=true;
        auto a=app();a.pids.push_back(B);a.mainHwnd=mainB;a.mainProof=key(mainB);quit(a);
        CHECK(!s.closeA && !s.wrong && s.errors.size()==1);
    }
    {
        current="left/no-selected-callback-only-other";s.reset();s.sameAccount=true;
        s.windows.erase(cb);
        MenuBarWindow u;init(u,app(false,false));click(u);flush(u);
        CHECK(!s.clickA && s.traffic.empty() && none());
    }
    {
        current="left/hidden-A-visible-B";s.reset();s.sameAccount=true;s.windows[mainB].visible=true;
        MenuBarWindow u;init(u,app(false,true,true));click(u);flush(u);
        CHECK(!s.activated && s.clickA==1 && s.errors.empty() && none());
    }
    for(bool right:{false,true})for(int denial:{1,2,3}){
        current=right?"menu/no-proxy-authority":"left/no-proxy-authority";
        s.reset(L"Unknown");s.enableUia=true;s.live={{L"Test",L"NotifyIcon",0}};
        s.windows[mainA].elevated=denial==1;
        if(denial==2)s.integrity=SECURITY_MANDATORY_HIGH_RID;
        if(denial==3)s.integrity=0;
        MenuBarWindow u;init(u,app(false,false,true));click(u,right);flush(u);
        CHECK(!s.launch && !s.providerMenus && !s.providerInvokes && s.traffic.empty() && none());
    }
    {
        current="left/early-timer";s.reset();MenuBarWindow u;init(u);click(u);run();
        s.advance(215);u.HandleMessage(owner,WM_TIMER,kTimerTrayClick,0);
        CHECK(s.timer==kTimerTrayClick && s.timerDelay<=10 && s.traffic.empty());
        flush(u);CHECK(s.clickA==1 && s.errors.empty() && none());
    }
#endif

    {
        current="bar/double";s.reset();s.clickOpens=true;s.wantDouble=true;
        MenuBarWindow u;init(u);click(u);run();s.advance(90);click(u);flush(u);s.advance(500);
        CHECK(!s.clickA && s.doubleA==1 && visible(mainA) && s.errors.empty() && none());
    }
    {
        current="drawer/double";s.reset();s.clickOpens=true;s.wantDouble=true;
        DockTrayPopupWindow u;init(u);click(u);run();s.advance(90);click(u);flush(u);s.advance(500);
        CHECK(!s.clickA && s.doubleA==1 && visible(mainA) && s.errors.empty() && none());
    }
    {
        current="bar/second-toggle";s.reset(L"WxTrayIconMessageWindowClass");
        MenuBarWindow u;init(u);click(u);run();s.advance(90);click(u);flush(u);
        CHECK(s.clickA==1 && !s.doubleA && s.errors.empty() && none());
    }
    {
        current="right/retired-callback";s.reset();
        MenuBarWindow u;init(u);click(u,true);++s.windows[cb].epoch;flush(u);CHECK(!s.menuA && none());
    }
    {
        current="right/same-path-other-login";s.reset();s.sameAccount=true;s.windows[mainB].visible=true;
        MenuBarWindow u;init(u);click(u);flush(u);CHECK(!s.activated && none());
    }
    {
        current="exit/ambiguous-cache";s.reset();s.windows[mainA].visible=true;
        auto a=app(false,true,true);auto b=a;b.pinKey=L"test#second";s.snapshot={a,b};quit(a);
        CHECK(!s.closeA && s.errors.size()==1 && none());
    }
    {
        current="right/privileged-callback";s.reset();s.windows[cb].elevated=true;
        s.enableUia=true;s.live={{L"Test",L"NotifyIcon",0}};
        DockTrayPopupWindow u;init(u);click(u,true);flush(u);
        CHECK(!s.menuA && !s.providerMenus && none());
    }
    {
        current="right/tied-provider";s.reset(L"Unknown");s.enableUia=true;
        s.live={{L"Test",L"NotifyIcon",0}};s.folded={{L"Test",L"NotifyIcon",1}};
        MenuBarWindow u;init(u);click(u,true);flush(u);CHECK(!s.providerMenus && none());
    }
    {
        current="right/UID";s.reset(L"QSystemTrayIconSys");
        DockTrayPopupWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && s.traffic.size()==1 && HIWORD(s.traffic[0].lp)==42 && none());
    }
    {
        current="right/late-provider";s.reset(L"Unknown");s.enableUia=true;
        s.folded={{L"Test",L"NotifyIcon",0}};s.delay=460;
        MenuBarWindow u;init(u);click(u,true);flush(u);s.advance(700);
        CHECK(s.menuA==1 && visible(menu) && !s.local && !s.errors.size() && none());
    }
    {
        current="single/no-main";s.reset();
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(s.clickA==1 && !s.doubleA && s.errors.empty() && none());
    }
    {
        current="single/pointer-drift";s.reset();s.clickOpens=true;
        MenuBarWindow u;init(u);click(u);s.input+=16;flush(u);
        CHECK(s.clickA==1 && !s.doubleA && s.errors.empty() && none());
    }
    {
        current="single/slow-receiver";s.reset();s.clickOpens=true;s.delay=670;
        DockTrayPopupWindow u;init(u);click(u);flush(u);s.advance(700);
        CHECK(s.clickA==1 && !s.doubleA && visible(mainA) && s.errors.empty() && none());
    }
    {
        current="single/focus-cross";s.reset();MenuBarWindow u;init(u);click(u);s.focus=mainB;flush(u);
        CHECK(s.traffic.empty() && !s.providerInvokes && none());
    }
    {
        current="single/wrong-path";s.reset();s.procs[A].path=L"X:\\wrong\\foo.exe";
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(s.traffic.empty() && none());
    }
    {
        current="single/privilege";s.reset();s.windows[cb].elevated=true;
        s.enableUia=true;s.live={{L"Test",L"NotifyIcon",0}};
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(s.traffic.empty() && !s.providerInvokes && none());
    }
    {
        current="single/cross-row";s.reset();
        MenuBarWindow u;init(u);button(u,WM_LBUTTONDOWN);std::swap(u.m_bgApps[0],u.m_bgApps[1]);
        button(u,WM_LBUTTONUP);flush(u);CHECK(s.traffic.empty() && none());
    }
    {
        current="single/stale-main-callback-stable";s.reset();s.windows.erase(mainA);
        auto a=app();a.mainHwnd=mainA;a.mainProof={uintptr_t(mainA),A,1011,1};
        MenuBarWindow u;init(u,a);click(u);flush(u);
        CHECK(s.clickA==1 && !s.doubleA && s.errors.empty() && none());
    }
    {
        current="single/account";s.reset();s.sameAccount=true;s.windows[mainB].visible=true;
        auto a=app();a.isMultiInstanceAccount=true;a.pinKey=L"test#a";
        MenuBarWindow u;init(u,a);click(u);flush(u);
        CHECK(s.clickA==1 && !s.doubleA && s.errors.empty() && none());
    }
    {
        current="single/ambiguous-process";s.reset();s.sameAccount=true;
        s.enableUia=true;s.live={{L"Test",L"NotifyIcon",1}};
        MenuBarWindow u;init(u);click(u);flush(u);CHECK(!s.providerInvokes && none());
    }
    {
        current="single/in-flight-partial";s.reset();s.failedOnlyUp=true;
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(!s.clickA && !s.doubleA && !s.providerInvokes && s.errors.size()==1 && none());
    }
    for(bool folded:{false,true}){
        current=folded?"uia/folded":"uia/visible";s.reset(L"UnregisteredClass");
        s.enableUia=true;(folded?s.folded:s.live)={{L"Test",L"NotifyIcon",0}};
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(s.providerInvokes==1 && s.clickA==1 && !s.doubleA && none() && s.errors.empty());
    }
    {
        current="uia/same-label";s.reset(L"UnregisteredClass");s.enableUia=true;
        s.live={{L"Test",L"NotifyIcon",0}};s.folded={{L"Test",L"NotifyIcon",1}};
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(!s.providerInvokes && none());
    }
    {
        current="uia/provider-ambiguous";s.reset(L"UnregisteredClass");s.enableUia=true;
        s.live={{L"Test",L"NotifyIcon",0}};s.providerFailed=true;
        MenuBarWindow u;init(u);click(u);flush(u);
        CHECK(s.providerInvokes==1 && s.clickA==1 && one(Launcher::kTrayRequestUnconfirmed) && none());
    }
    {
        current="right/slow";s.reset();s.delay=500;
        MenuBarWindow u;init(u);click(u,true);flush(u);s.advance(600);
        CHECK(s.menuA==1 && visible(menu) && !s.local && !s.errors.size() && none());
    }
    {
        current="right/timeout";s.reset();s.offer=false;
        DockTrayPopupWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && !s.local && one(Launcher::kTrayMenuUnconfirmed) && none());
    }
    {
        current="right/notification-only";s.reset();s.offer=false;s.makeNotification=true;
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(!s.local && !s.moved && one(Launcher::kTrayMenuUnconfirmed) && none());
    }
    {
        current="right/Qt-context";s.reset(L"QSystemTrayIconSys");
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && s.traffic.size()==1 && LOWORD(s.traffic[0].lp)==WM_CONTEXTMENU && !s.local && none());
    }
    {
        current="right/anchor-with-callback-focus";s.reset();s.focusOnMenu=true;
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(s.menuA==1 && s.moved==1 && s.posX<0 && s.posY<100 && none());
    }
    {
        current="right/owner-hidden";s.reset();
        MenuBarWindow u;init(u);click(u,true);s.windows[owner].visible=false;flush(u);
        CHECK(s.traffic.empty() && !s.local && none());
    }
    {
        current="right/no-provider";s.reset(L"Unknown");
        MenuBarWindow u;init(u);click(u,true);flush(u);
        CHECK(!s.menuA && s.local==1 && s.errors.empty() && none());
    }
    {
        current="right/aborted";s.reset();MenuBarWindow u;init(u);click(u,true);
        u.CancelTrayMenuRequest();flush(u);CHECK(s.traffic.empty() && !s.local && none());
    }
    {
        current="right/ui-failure-after-receipt";s.reset(L"Unknown");s.enableUia=true;
        s.live={{L"Test",L"NotifyIcon",0}};s.providerFailed=true;
        MenuBarWindow u;init(u);click(u,true);flush(u);s.advance(60);
        CHECK(s.menuA==1 && visible(menu) && !s.local && s.errors.empty() && none());
    }
    {
        current="exit/no-window";s.reset();quit(app());CHECK(!s.closeA && one(Launcher::kExitNoWindow) && none());
    }
    {
        current="exit/graceful";s.reset();s.windows[mainA].visible=true;quit(app(false,true,true));
        CHECK(s.closeA==1 && !s.procs[A].running && s.procs[B].running && s.errors.empty() && none());
    }
    {
        current="exit/save";s.reset();s.windows[mainA].visible=true;s.close=Close::Prompt;quit(app(false,true,true));
        CHECK(s.closeA==1 && one(Launcher::kExitPrompt) && visible(prompt) && none());
    }
    {
        current="exit/resident";s.reset();s.windows[mainA].visible=true;s.close=Close::Resident;quit(app(false,true,true));
        CHECK(s.closeA==1 && one(Launcher::kExitResident) && !visible(mainA) && none());
    }
    {
        current="exit/cancel";s.reset();s.windows[mainA].visible=true;s.close=Close::Cancel;quit(app(false,true,true));
        CHECK(s.closeA==1 && one(Launcher::kExitPending) && visible(mainA) && none());
    }
    {
        current="exit/invalidated";s.reset();s.windows[mainA].visible=true;auto a=app(false,true,true);
        ++s.windows[mainA].epoch;quit(a);CHECK(!s.closeA && s.errors.size()==1 && none());
    }
    {
        current="exit/refresh-failure";s.reset();s.windows[mainA].visible=true;s.failRefresh=true;
        s.close=Close::Resident;quit(app(false,true,true));
        CHECK(s.closeA==1 && one(Launcher::kExitResident) && none());
    }
    {
        current="drawer/native-exit-first";s.reset();done=0;
        DockTrayPopupWindow u;init(u);click(u,false,116);flush(u);
        if(!s.menuA && !waitExit())std::exit(5);
        CHECK(!s.closeA && s.menuA==1 && visible(menu) && !s.local && s.errors.empty() && none());
    }
}
}
#ifdef TRAY421_WINDOW
namespace replay {
namespace qa=tray421_window;
enum class Flow {Immediate,Deferred,Double,Menu,Exit,Delayed,Overdue,SelectTwice,QtMenu,Retarget};
template<class UI>
bool live(Flow flow,int loops,const char* name) {
    int ok=0,tooLate=0,repeated=0,bad=0,other=0,missing=0;
    std::vector<double> submit,complete;
#ifdef TRAY421_SURFACE
    std::vector<double> surfaceTime;
#endif
    const bool overdue=flow==Flow::Overdue,retarget=flow==Flow::Retarget;
    const bool contextMenu=flow==Flow::Menu || flow==Flow::QtMenu || flow==Flow::Delayed || overdue || retarget;
    const bool qt=flow==Flow::Immediate || flow==Flow::SelectTwice || flow==Flow::QtMenu;
    int aligned=0;
    const bool menuRequest=(contextMenu && !retarget) || flow==Flow::Exit;
    for(int n=0;n<loops;++n) {
        current=name;
        s.reset(qt?L"QSystemTrayIconSys":L"Chrome_StatusTrayWindow");
        qa::menuLag=overdue?1040:(flow==Flow::Delayed?475:0);
        qa::completeMenu=false;qa::sendChoice=flow==Flow::Exit;
        const unsigned started=qa::menus,shown=qa::nativeShown,oldA=qa::opens,oldD=qa::doubles,oldB=qa::wrong,
            exited=qa::exits,badBefore=qa::malformed,closeBefore=qa::closeAttempts;
        const unsigned focusedA=qa::focusA,focusedB=qa::focusB;
        qa::receivedTick=0;
#ifdef TRAY421_SURFACE
        const unsigned beforeActive=qa::activations,beforeFocus=qa::focusses;
        const bool surface=!menuRequest && !retarget;
        qa::showContract=!surface?0:flow==Flow::Double?2:1;
        qa::shownAt=0;
#else
        constexpr bool surface=false;
#endif
        UI u;
        init(u);
        if constexpr(std::is_same_v<UI,MenuBarWindow>)u.m_barLeftPx=20;
        qa::context=&u;
        qa::route=[](void* object,UINT message,WPARAM wp,LPARAM lp) {
            return static_cast<UI*>(object)->HandleMessage(owner,message,wp,lp); };
        const auto start=qa::stamp();
        const auto tap=[&]{
            const auto point=MAKELPARAM(flow==Flow::Exit?116:33,16);
            qa::input(contextMenu?WM_RBUTTONDOWN:WM_LBUTTONDOWN,0,point);
            qa::input(contextMenu?WM_RBUTTONUP:WM_LBUTTONUP,0,point);
        };
        tap();
        if(retarget && !qa::pointAtSibling(true))return false;
        if(flow==Flow::Double || flow==Flow::SelectTwice){qa::pause(35);tap();}
        const auto deadline=qa::now()+2500;
        while(qa::now()<deadline) {
            if(!s.jobs.empty()) {
                // The actual Start/Run queue is captured at the Win32-facing test
                // boundary. Drain it on another thread bound to the private desktop.
                std::thread w([]{
                    if(!qa::bind()){++qa::malformed;return;}
                    run();
                });
                w.join();
            }
            qa::pump();
            if(!s.timer && s.jobs.empty() && (qa::receivedTick || !s.errors.empty() || s.local || retarget))break;
            qa::pause(1);
        }
        const auto end=qa::stamp();
        if(retarget && !qa::pointAtSibling(false))return false;
        if(qa::now()>=deadline)++tooLate;
        if(qa::receivedTick)submit.push_back(qa::milliseconds(start,qa::receivedTick.load()));
        complete.push_back(qa::milliseconds(start,end));
        bool positioned=!menuRequest || overdue;
#ifdef TRAY421_SURFACE
        if(surface){
            positioned=qa::checkSurface(beforeActive,beforeFocus);
            if(positioned)surfaceTime.push_back(qa::milliseconds(start,qa::shownAt.load()));
        }
#endif
        if(menuRequest){
            if(!overdue){
                const bool confirmed=std::any_of(s.log.begin(),s.log.end(),[](const auto& record){
                    return record.find(L"placement=verified")!=std::wstring::npos;
                });
                RECT rect{};
                const auto waitPos=qa::now()+250;
                do {
                    if(confirmed && qa::inspect(rect) && s.moved==1 && s.posX==rect.left && s.posY==rect.top){
                        positioned=true; ++aligned;break;
                    }
                    qa::pause(1);
                }while(qa::now()<waitPos);
                if(!positioned || n==0 || n+1==loops)
                    std::printf("position=%s-%d expected=%d,%d actual=%ld,%ld,%ld,%ld ok=%d\n",name,n+1,
                        s.posX,s.posY,rect.left,rect.top,rect.right,rect.bottom,int(positioned));
            }
            qa::completeMenu=true;
            auto until=qa::now()+2100;
            while(qa::now()<until && qa::menus>started && qa::finishedMenu<qa::menus)qa::pause(2);
        }
        if(qa::finishedMenu!=qa::menus){std::printf("fixture menu did not end\n");return false;}
        qa::context=nullptr;qa::route=nullptr;
        unsigned count=qa::opens-oldA+qa::doubles-oldD+qa::menus-started;
        const bool expected=retarget?count==0:(menuRequest?qa::menus==started+1 && qa::nativeShown==shown+1:
            (flow==Flow::Double ? qa::doubles==oldD+1:qa::opens==oldA+1));
        const bool chose=qa::exits==exited+(flow==Flow::Exit?1:0);
        if(!expected)++missing;
        if(count>1)++repeated;
        if(qa::wrong!=oldB)++other;
        const bool status=(overdue?one(Launcher::kTrayMenuUnconfirmed):s.errors.empty()) &&
            qa::focusA==focusedA+unsigned(menuRequest || surface) && qa::focusB==focusedB+unsigned(retarget) && !qa::focusSlot;
        if(!status || !positioned || s.local || qa::malformed!=badBefore || qa::closeAttempts!=closeBefore ||
           !chose || s.movedWrong || s.launch || s.timer)++bad;
        if(expected && count==unsigned(!retarget) && chose && qa::wrong==oldB && status && positioned && !s.local &&
           qa::malformed==badBefore && qa::closeAttempts==closeBefore && !s.timer && !s.movedWrong && !s.launch)++ok;
        if(n==0 || ok!=n+1 || n+1==loops){
            std::printf("event=%s-%d contract=%d A=%u B=%u seen=%u code=%08lX fallback=%d choseExit=%u dispatch_ms=%.3f observed_ms=%.3f\n",
                name,n+1,int(expected),count,qa::wrong-oldB,qa::nativeShown-shown,s.errors.empty()?0:s.errors.front(),
                s.local,qa::exits-exited,qa::receivedTick ? qa::milliseconds(start,qa::receivedTick.load()):-1.,complete.back());
            std::fflush(stdout);
        }
        if(ok!=n+1 && loops>5)break;
    }
    const auto stats=[](std::vector<double>& a) {
        if(a.empty())a.push_back(-1);
        std::sort(a.begin(),a.end());
        return std::array<double,4>{a.front(),a[(a.size()-1)/2],a[(a.size()*95+99)/100-1],a.back()};
    };
    const auto tx=stats(submit),rx=stats(complete);
#ifdef TRAY421_SURFACE
    if(!surfaceTime.empty()){
        const auto t=stats(surfaceTime);
        std::printf("surface=%s visible_and_active=%zu/%d show_ms=%.3f/%.3f/%.3f/%.3f\n",
            name,surfaceTime.size(),loops,t[0],t[1],t[2],t[3]);
    }
#endif
    std::printf("series=%s success=%d planned=%d timeout=%d dup=%d wrong=%d bad=%d missing=%d delivery_ms=%.3f/%.3f/%.3f/%.3f observation_ms=%.3f/%.3f/%.3f/%.3f\n",
        name,ok,loops,tooLate,repeated,other,bad,missing,tx[0],tx[1],tx[2],tx[3],rx[0],rx[1],rx[2],rx[3]);
    if(menuRequest)std::printf("alignment %s %d/%d\n",name,aligned,overdue?0:loops);
    std::fflush(stdout);
    return ok==loops && !tooLate && !repeated && !other && !bad && !missing;
}
int series(){
    const int loops=TRAY421_ROUNDS;
    bool ok=true;
    qa::stats("before");
    ok &= live<MenuBarWindow>(Flow::Menu,2,"resource-warmup");
    qa::stats("warmed");
    ok &= live<MenuBarWindow>(Flow::Retarget,loops,"bar-retarget");
    ok &= live<MenuBarWindow>(Flow::Immediate,loops,"bar-qt-single");
    ok &= live<DockTrayPopupWindow>(Flow::Immediate,loops,"drawer-qt-single");
    ok &= live<MenuBarWindow>(Flow::SelectTwice,loops,"bar-qt-two-taps");
    ok &= live<MenuBarWindow>(Flow::Double,loops,"bar-double");
    ok &= live<DockTrayPopupWindow>(Flow::Double,loops,"drawer-double");
    ok &= live<MenuBarWindow>(Flow::Menu,loops,"bar-right");
    ok &= live<DockTrayPopupWindow>(Flow::Menu,loops,"drawer-right");
    ok &= live<MenuBarWindow>(Flow::QtMenu,loops,"bar-qt-right");
    ok &= live<DockTrayPopupWindow>(Flow::QtMenu,loops,"drawer-qt-right");
    ok &= live<DockTrayPopupWindow>(Flow::Exit,loops,"drawer-exit");
    qa::stats("menus");
    ok &= live<DockTrayPopupWindow>(Flow::Overdue,std::min(loops,3),"drawer-overdue-menu");
    ok &= live<MenuBarWindow>(Flow::Delayed,std::min(loops,5),"bar-slow-menu");
    ok &= live<MenuBarWindow>(Flow::Deferred,loops,"bar-electron-single");
    ok &= live<DockTrayPopupWindow>(Flow::Deferred,loops,"drawer-electron-single");
    qa::stats("after");
    return ok && !qa::malformed?0:2;
}
#ifdef TRAY421_SOAK
int soak() {
    constexpr unsigned rounds=100, group=13;
    constexpr ULONGLONG duration=31*60000ULL;
    if(!live<MenuBarWindow>(Flow::Menu,2,"warmup"))return 3;
    const auto start=qa::now();
    unsigned n=0;
    qa::stats("warmed");
    auto test=[&]<class UI>(UI*,Flow kind,const char* label){
        if(!live<UI>(kind,1,label))return false;
        const auto until=start+(duration*++n)/(rounds*group);
        for(auto now=qa::now();until>now;now=qa::now())
            qa::pause(static_cast<DWORD>(until-now));
        return !qa::malformed && !qa::wrong;
    };
    MenuBarWindow* bar=nullptr;DockTrayPopupWindow* panel=nullptr;
    for(unsigned pass=0;pass<rounds;++pass){
        std::printf("round=%u\n",pass+1);
        if(!test(bar,Flow::Immediate,"bar-qt-single") ||
           !test(panel,Flow::Immediate,"drawer-qt-single") ||
           !test(bar,Flow::SelectTwice,"bar-qt-two-taps") ||
           !test(bar,Flow::Double,"bar-double") ||
           !test(panel,Flow::Double,"drawer-double") ||
           !test(bar,Flow::Menu,"bar-right") ||
           !test(panel,Flow::Menu,"drawer-right") ||
           !test(bar,Flow::QtMenu,"bar-qt-right") ||
           !test(panel,Flow::QtMenu,"drawer-qt-right") ||
           !test(panel,Flow::Exit,"drawer-exit") ||
           !test(bar,Flow::Retarget,"bar-retarget") ||
           !test(bar,Flow::Deferred,"bar-electron-single") ||
           !test(panel,Flow::Deferred,"drawer-electron-single"))return 4;
        qa::stats("round");
    }
    std::printf("soak_cases=%u elapsed=%llu\n",n,qa::now()-start);
    return n==rounds*group && qa::now()-start>=duration && !qa::wrong && !qa::malformed?0:5;
}
#endif
}
int main(){
#ifdef TRAY421_SOAK
    return tray421_window::onDesktop(replay::soak);
#else
    return tray421_window::onDesktop(replay::series);
#endif
}
#else
int main(){
    replay::tests();
    std::printf("checks=%d failures=%d\n",replay::checks,replay::failures);
    return replay::failures?2:0;
}

#endif
