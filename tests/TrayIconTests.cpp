// No real shell/tray/owner window. Old/new harness can also extract
// DockWindow's call sites verbatim from the source under test.
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <thread>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <functional>

namespace sim {
const HWND owner=(HWND)(UINT_PTR)70, tray=(HWND)(UINT_PTR)71;
const HICON loaded=(HICON)(UINT_PTR)72, fallback=(HICON)(UINT_PTR)73;
DWORD mainThread{};
std::atomic<int> adds{},changes{},deletes{},live{},errors{},calls{},peak{},overlaps{};
std::atomic<int> resources{},released{},onUI{},bad{},submitted{};
std::atomic<int> addMs{},removeMs{};
std::atomic<bool> available{true},hung{},lostOwner{},rejectAdd{},rejectChange{},rejectDelete{},noImage{},noPool{};
std::atomic<DWORD> shellPid{9095};
int checks{};
void check(bool ok,int line, const char* info){
    ++checks;if(!ok && ++errors<20)std::printf("FAIL %d %s\n",line,info);
}
#define CHECK(x) sim::check(!!(x),__LINE__,#x)
HWND WINAPI find(LPCWSTR c,LPCWSTR){if(wcscmp(c,L"Shell_TrayWnd"))std::abort();return available?tray:nullptr;}
DWORD WINAPI tid(HWND w,DWORD* pid) {
    if(w==tray && available){if(pid)*pid=shellPid;return 732;}
    if(w==owner){if(pid)*pid=GetCurrentProcessId()+(lostOwner?1:0);return mainThread;}
    if(pid)*pid=0;return 0;
}
BOOL WINAPI stalled(HWND w){if(w!=tray)std::abort();return hung;}
int WINAPI metric(int){return 16;}
HANDLE WINAPI load(HINSTANCE,LPCWSTR,UINT,int,int,UINT){if(noImage)return nullptr;++resources;return loaded;}
HICON WINAPI shared(HINSTANCE,LPCWSTR){return fallback;}
BOOL WINAPI release(HICON h){if(h!=loaded)++bad;++released;return TRUE;}
BOOL WINAPI notify(DWORD msg,PNOTIFYICONDATAW d) {
    if(!available || hung || lostOwner || !d || d->hWnd!=owner || d->uID!=14)++bad;
    if(GetCurrentThreadId()==mainThread)++onUI;
    const int n=++overlaps;
    if(n>peak)peak=n;
    struct Guard{~Guard(){--overlaps;}} guard;
    ++calls;
    if(msg==NIM_DELETE) {
        ++deletes;
        if(int ms=removeMs.exchange(0))Sleep(ms);
        if(rejectDelete)return FALSE;
        return live.exchange(0)!=0;
    }
    if(msg!=NIM_ADD && msg!=NIM_MODIFY)std::abort();
    if((d->hIcon!=loaded && d->hIcon!=fallback) || d->uCallbackMessage!=626 ||
       d->uFlags!=(NIF_MESSAGE|NIF_TIP|NIF_ICON) || !*d->szTip || d->cbSize!=sizeof(*d))++bad;
    if(msg==NIM_MODIFY) {++changes;return live && !rejectChange;}
    ++adds;
    const DWORD generation=shellPid.load();
    if(int ms=addMs.exchange(0))Sleep(ms);
    if(rejectAdd)return FALSE;
    if(generation!=shellPid || lostOwner)return TRUE; // reply from a retired Explorer
    return live.exchange(1)==0;
}
BOOL submit(PTP_SIMPLE_CALLBACK proc,PVOID context,PTP_CALLBACK_ENVIRON env) {
    if(noPool)return FALSE;
    ++submitted;
    return TrySubmitThreadpoolCallback(proc,context,env);
}
template<class F> bool until(F f,unsigned timeout=3000) {
    const auto end=GetTickCount64()+timeout;
    while(!f() && GetTickCount64()<end)Sleep(1);
    return f();
}
}
#define FindWindowW sim::find
#define IsHungAppWindow sim::stalled
#define GetWindowThreadProcessId sim::tid
#define GetSystemMetrics sim::metric
#define LoadImageW sim::load
#define LoadIconW sim::shared
#define DestroyIcon sim::release
#define Shell_NotifyIconW sim::notify
#define TrySubmitThreadpoolCallback sim::submit
#define LOG(...) ((void)0)
#ifndef LEGACY_TRAY
#include "shell/TrayNotification.h"
#endif
namespace {
constexpr UINT kTrayId=14,kTrayMessage=626,IDI_APPICON=70;
constexpr wchar_t kMacDockVersionW[]=L"test";
struct DockWindow {
    HWND m_renderHwnd=sim::owner;
    HINSTANCE m_hInst=(HINSTANCE)(UINT_PTR)17;
#ifdef LEGACY_TRAY
    NOTIFYICONDATAW m_trayIcon{};
    bool m_trayIconOwned{},m_trayAdded{};
#else
    TrayNotification m_trayIcon;
#endif
#ifdef EXTRACT_TRAY
    void CreateTrayIcon();
    void RemoveTrayIcon();
#else
    void CreateTrayIcon(){m_trayIcon.Show(m_renderHwnd,kTrayId,kTrayMessage,m_hInst,IDI_APPICON,L"MacDock test");}
    void RemoveTrayIcon(){m_trayIcon.Hide();}
#endif
    void retry() {
#ifndef LEGACY_TRAY
        m_trayIcon.RetryUnavailable();
#endif
    }
    bool flush() {
#ifndef LEGACY_TRAY
        return sim::until([&]{return m_trayIcon.Idle();});
#else
        return true;
#endif
    }
};
#ifdef EXTRACT_TRAY
#include "TrayUnderTest.inc"
#endif
}
int main(){
    using namespace sim;
    mainThread=GetCurrentThreadId();
    {DockWindow d;addMs=485;removeMs=355;
        auto start=GetTickCount64();d.CreateTrayIcon();auto attach=GetTickCount64()-start;
        CHECK(attach<220 && until([]{return adds>0;}));
        int heartbeats=0;
        while(overlaps && GetTickCount64()-start<1900){++heartbeats;Sleep(3);}
        CHECK(d.flush() && live==1);
        start=GetTickCount64();d.RemoveTrayIcon();auto detach=GetTickCount64()-start;
        CHECK(detach<180);
        CHECK(d.flush() && !live && resources==released);
        std::printf("tray injected attach=485 remove=355 main_ms=%llu/%llu heartbeat=%d\n",attach,detach,heartbeats);
    }
    {DockWindow d;const int before=calls;
        hung=true;d.CreateTrayIcon();CHECK(d.flush() && calls==before);
        hung=false;d.retry();CHECK(d.flush() && live);
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;const int before=calls;
        available=false;d.CreateTrayIcon();CHECK(d.flush() && calls==before);
        available=true;d.retry();CHECK(d.flush() && live);
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;const int before=calls;
        noPool=true;d.CreateTrayIcon();CHECK(d.flush() && calls==before);
        noPool=false;d.retry();CHECK(d.flush() && live);
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;const int before=adds;
        rejectAdd=true;d.CreateTrayIcon();CHECK(d.flush() && !live);
        for(int n=0;n<100;++n){d.retry();if(!d.flush())std::abort();}
        CHECK(adds-before==4 && !live && resources==released);
        rejectAdd=false;d.CreateTrayIcon();CHECK(d.flush() && live);
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;const int before=calls;addMs=370;
        d.CreateTrayIcon();CHECK(until([&]{return calls>before;}));
        const auto start=GetTickCount64();
        for(int n=0;n<100;++n){d.RemoveTrayIcon();d.CreateTrayIcon();}
        d.RemoveTrayIcon();
        auto delay=GetTickCount64()-start;
        CHECK(delay<250 && d.flush() && !live && resources==released);
        std::printf("storm 100 rebinds calls=%d enqueue_ms=%llu\n",int(calls-before),delay);
        CHECK(calls-before<=3);}
    {DockWindow d;noImage=true;d.CreateTrayIcon();CHECK(d.flush() && live);
        noImage=false;d.RemoveTrayIcon();CHECK(d.flush() && !live && resources==released);}
    {DockWindow d;const int before=calls;addMs=280;
        d.CreateTrayIcon();CHECK(until([&]{return calls>before;}));
        ++shellPid;live=0;d.CreateTrayIcon();CHECK(d.flush() && live);
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;lostOwner=true;
        const int before=calls;
        d.CreateTrayIcon();CHECK(d.flush() && calls==before);lostOwner=false;
        d.RemoveTrayIcon();CHECK(d.flush() && !live);}
    {DockWindow d;d.CreateTrayIcon();CHECK(d.flush() && live);
        const int before=calls;lostOwner=true;live=0;
        d.RemoveTrayIcon();CHECK(d.flush() && calls==before);lostOwner=false;}
    {DockWindow d;d.CreateTrayIcon();CHECK(d.flush() && live);live=0;
        d.CreateTrayIcon();CHECK(d.flush() && live);
        rejectDelete=true;d.RemoveTrayIcon();CHECK(d.flush() && live);
        rejectDelete=false;d.retry();CHECK(d.flush() && !live);}
#ifndef LEGACY_TRAY
    {auto d=std::make_unique<DockWindow>();addMs=400;const int before=calls;
        d->CreateTrayIcon();CHECK(until([&]{return calls>before;}));
        const auto start=GetTickCount64();d.reset();
        CHECK(GetTickCount64()-start<220);
        CHECK(until([&]{return calls>=before+2 && overlaps==0 && !live && resources==released;}));}
#endif
    CHECK(!bad && !onUI && peak==1 && !overlaps && resources==released);
    std::printf("Tray checks=%d errors=%d calls=%d UI=%d simultaneous=%d invalid=%d owned=%d released=%d\n",
        checks,int(errors),int(calls),int(onUI),int(peak),int(bad),int(resources),int(released));
    return errors?1:0;
}
