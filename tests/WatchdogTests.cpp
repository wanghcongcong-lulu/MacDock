// Exercise production watchdog lifecycle and conditional desktop restoration.
// All mutable OS services and visible windows below are local stand-ins.
#include "pch.h"
#include "app/Config.h"
#include "core/StringUtil.h"
#include "shell/WatchdogGuard.h"
#include <cstdio>

namespace wdtest {
int checks{}, failures{};
void Check(bool ok, const char* what, int line) {
    ++checks;
    if (!ok && ++failures < 16) printf("FAIL line=%d: %s\n",line,what);
}
#define CHECK(x) wdtest::Check(!!(x),#x,__LINE__)
constexpr size_t kBytes=128*1024;
alignas(16) unsigned char shm[kBytes];
const HWND tray=reinterpret_cast<HWND>(0x12);
const HWND stage=reinterpret_cast<HWND>(0x14);
const HMONITOR screen=reinterpret_cast<HMONITOR>(0x15);
const HANDLE child=reinterpret_cast<HANDLE>(0x16);
const HANDLE thread=reinterpret_cast<HANDLE>(0x17);
const HANDLE event=reinterpret_cast<HANDLE>(0x18);
const HANDLE mapping=reinterpret_cast<HANDLE>(0x19);
struct State {
    bool mapOpen{}, mappingAtCreate{}, failMap{}, ready=true, hung{}, reused{};
    bool duplicateEvent{}, duplicateMapping{}, failSpawn{}, disabled{}, fixture{};
    int mapOpened{}, mapClosed{}, eventOpened{}, eventClosed{}, childClosed{}, threadClosed{};
    int eventSignals{}, mainQueries{}, changes{}, shows{}, moves{}, elevated{}, badEdits{}, stageShows{}, activated{};
    UINT bits=ABS_AUTOHIDE|ABS_ALWAYSONTOP;
    RECT work{0,37,1920,1030};
} state;
HANDLE WINAPI NewEvent(LPSECURITY_ATTRIBUTES,BOOL,BOOL,LPCWSTR) {
    ++state.eventOpened;SetLastError(state.duplicateEvent?ERROR_ALREADY_EXISTS:ERROR_SUCCESS);return event;
}
HANDLE WINAPI OpenEvent(DWORD,BOOL,LPCWSTR) { return nullptr; }
BOOL WINAPI Reset(HANDLE h) { return h==event; }
BOOL WINAPI Signal(HANDLE h) { if(h==event)++state.eventSignals;return h==event; }
HANDLE WINAPI NewMap(HANDLE,LPSECURITY_ATTRIBUTES,DWORD,DWORD,DWORD bytes,LPCWSTR) {
    if(bytes>kBytes)std::abort();
    ++state.mapOpened;state.mapOpen=true;SetLastError(state.duplicateMapping?ERROR_ALREADY_EXISTS:ERROR_SUCCESS);
    return mapping;
}
HANDLE WINAPI OpenMap(DWORD,BOOL,LPCWSTR) { return state.mapOpen ? mapping : nullptr; }
void* WINAPI Map(HANDLE h,DWORD,DWORD,DWORD,SIZE_T length) {
    if(h!=mapping || length>kBytes)std::abort();
    return state.failMap ? nullptr : shm;
}
BOOL WINAPI Unmap(LPCVOID p) { return p==shm; }
BOOL WINAPI Close(HANDLE h) {
    if(h==mapping){++state.mapClosed;state.mapOpen=false;}
    else if (h==event)++state.eventClosed;
    else if (h==child)++state.childClosed;
    else if (h==thread)++state.threadClosed;
    else std::abort();
    return TRUE;
}
BOOL WINAPI Spawn(LPCWSTR,LPWSTR,LPSECURITY_ATTRIBUTES,LPSECURITY_ATTRIBUTES,BOOL,DWORD,LPVOID,LPCWSTR,
                  LPSTARTUPINFOW,LPPROCESS_INFORMATION proc) {
    if (state.failSpawn) return FALSE;
    proc->hThread=thread;proc->hProcess=child;
    state.mappingAtCreate=state.mapOpen;
    return TRUE;
}
DWORD WINAPI Environment(LPCWSTR name,LPWSTR buffer,DWORD count) {
    if(state.fixture && !wcscmp(name,L"MACDOCK_ISOLATED_FIXTURE")) return 2;
    if(state.disabled && !wcscmp(name,L"MACDOCK_DISABLE_WATCHDOG") && buffer && count>1) {
        buffer[0]=L'1';buffer[1]=0;return 1;
    }
    return 0;
}
DWORD WINAPI Module(HMODULE,LPWSTR out,DWORD n) {
    lstrcpynW(out,L"D:\\fixture\\MacDock.exe",static_cast<int>(n));return lstrlenW(out);
}
HWND WINAPI Primary(LPCWSTR,LPCWSTR) { return state.ready ? tray : nullptr; }
HWND WINAPI Next(HWND,HWND,LPCWSTR,LPCWSTR) { return nullptr; }
BOOL WINAPI Exists(HWND h) { return (state.ready && h==tray) || h==stage; }
BOOL WINAPI Iconic(HWND h) { return h==stage; }
int WINAPI Class(HWND h,LPWSTR out,int count) {
    if(!Exists(h)) return 0;
    lstrcpynW(out,h==stage ? L"Fixture" : L"Shell_TrayWnd",count);return lstrlenW(out);
}
DWORD WINAPI Tid(HWND h,PDWORD pid) {
    if (pid) *pid=(h==tray?11u:21u)+(state.reused?1u:0u);
    return Exists(h)?98:0;
}
UINT_PTR WINAPI AppBar(DWORD msg,PAPPBARDATA data) {
    if(msg==ABM_GETSTATE){++state.mainQueries;return state.bits;}
    if(msg==ABM_SETSTATE){++state.changes;state.bits=static_cast<UINT>(data->lParam);return TRUE;}
    std::abort();
}
BOOL WINAPI Show(HWND h,int cmd) {
    if(h==stage)++state.stageShows;
    else if(h==tray)++state.shows;
    else std::abort();
    if(cmd!=SW_SHOWNOACTIVATE && cmd!=SW_SHOWNA)++state.activated;
    return TRUE;
}
BOOL WINAPI Move(HWND h,HWND z,int,int,int,int,UINT flags) {
    if(h!=tray)std::abort();
    ++state.moves;
    if(z==HWND_TOPMOST || !(flags&SWP_NOACTIVATE) || !(flags&SWP_ASYNCWINDOWPOS))++state.elevated;
    return TRUE;
}
BOOL WINAPI Info(HMONITOR display,LPMONITORINFO out) {
    if(display!=screen)return FALSE;
    out->rcMonitor={0,0,1920,1080};out->rcWork=state.work;
    out->dwFlags=MONITORINFOF_PRIMARY;return TRUE;
}
BOOL WINAPI Bounds(HWND,LPRECT out) { *out={0,1040,1920,1080};return TRUE; }
BOOL WINAPI SPI(UINT op,UINT,void* rect,UINT) {
    if(op!=SPI_SETWORKAREA)std::abort();
    ++state.changes;state.work=*static_cast<RECT*>(rect);return TRUE;
}
}  // namespace wdtest

inline HANDLE WINAPI NoRealParent(DWORD, BOOL, DWORD) { std::abort(); }
#define OpenProcess NoRealParent
#define CreateEventW wdtest::NewEvent
#define OpenEventW wdtest::OpenEvent
#define ResetEvent wdtest::Reset
#define SetEvent wdtest::Signal
#define CreateFileMappingW wdtest::NewMap
#define OpenFileMappingW wdtest::OpenMap
#define MapViewOfFile wdtest::Map
#define UnmapViewOfFile wdtest::Unmap
#define GetModuleFileNameW wdtest::Module
#define GetEnvironmentVariableW wdtest::Environment
#define CreateProcessW wdtest::Spawn
#define WaitForSingleObject(handle,ms) (WAIT_OBJECT_0)
#define CloseHandle wdtest::Close
#define FindWindowW wdtest::Primary
#define FindWindowExW wdtest::Next
#define IsWindow wdtest::Exists
#define IsIconic wdtest::Iconic
#define GetWindowThreadProcessId wdtest::Tid
#define GetClassNameW wdtest::Class
#define IsHungAppWindow(h) wdtest::state.hung
#define GetWindowRect wdtest::Bounds
#define ShowWindowAsync wdtest::Show
#define SetWindowPos wdtest::Move
#define GetWindowLongPtrW(h,k) WS_EX_LAYERED
#define GetLayeredWindowAttributes(...) FALSE
#define SetLayeredWindowAttributes(...) (++wdtest::state.badEdits)
#define SetWindowLongPtrW(...) (++wdtest::state.badEdits)
#define SetWindowRgn(...) (++wdtest::state.badEdits)
#define EnableWindow(...) (++wdtest::state.badEdits)
#define SHAppBarMessage wdtest::AppBar
#define MonitorFromPoint(...) wdtest::screen
#define GetMonitorInfoW wdtest::Info
#define SystemParametersInfoW wdtest::SPI
#define SendNotifyMessageW(...) TRUE
#define PostMessageW(...) TRUE
#include "shell/WatchdogGuard.cpp"

int main() {
    using namespace wdtest;
    for(int i=0;i<100;++i){
        state={};
        WatchdogGuard::StartForCurrentProcess();
        CHECK(state.mainQueries==0); // No synchronous appbar query before the main window.
        CHECK(state.mappingAtCreate); // Child can pin the parent's map before crash.
        WatchdogGuard::PublishStageHiddenWindows({stage});
        state.reused=true;
        WatchdogGuard::EmergencyRecoverStageWindows(GetCurrentProcessId());
        CHECK(state.stageShows==0 && state.activated==0);
        state.reused=false;
        state.stageShows=state.activated=0;
        state.mapOpen=true; // restore simulated parent reference
        WatchdogGuard::EmergencyRecoverStageWindows(GetCurrentProcessId());
        CHECK(state.stageShows==1 && state.activated==0);
        WatchdogGuard::EmergencyRecoverDesktop(0);
        CHECK(!state.changes && !state.moves && !state.shows && !state.badEdits && !state.elevated);
        WatchdogGuard::NotifyGracefulExit();
        WatchdogGuard::NotifyGracefulExit();
        CHECK(state.childClosed==1 && state.threadClosed==1);
        CHECK(state.eventOpened==1 && state.eventClosed==1 && state.eventSignals==1);
    }
#if __has_include("shell/DesktopRecovery.h")
    namespace journal=desktop_recovery;
    for(int i=0;i<100;++i) {
        state={}; journal::state={};
        WatchdogGuard::StartForCurrentProcess();
        WatchdogGuard::StartForCurrentProcess();
        CHECK(state.eventOpened==1 && state.mapOpened==1);
        auto* block=static_cast<StageHiddenShmBlock*>(g_stageShmView);
        if(!block) return 2;
        const auto self=GetCurrentProcessId();
        CHECK(block->magic==kStageShmMagic && block->owner==self);
        CHECK(journal::output==&block->desktop);
        const auto key=journal::Window::Of(tray);
        CHECK(journal::ClaimVisibleWindow(key)==journal::Claim::New);
        journal::OwnAutoHide(true);
        const RECT initial=state.work, applied{0,48,1920,1030};
        CHECK(journal::SetPrimaryArea(applied) && state.changes==1);
        WatchdogGuard::PublishStageHiddenWindows({stage});
        const auto slot=block->desktop.slot;
        const auto active=block->active;
        CHECK((slot==0 || slot==1) && (active==0 || active==1));
        // A crash before commit must not publish the incomplete next record.
        block->desktop.copies[1-slot]={};
        block->stage[1-active].count=0;
        state.changes=0;
        RecoverPinnedMapping(mapping,self+1,true);
        CHECK(!state.changes && !state.shows && !state.stageShows);
        block->magic=0;
        RecoverPinnedMapping(mapping,self,true);
        CHECK(!state.changes && !state.shows && !state.stageShows);
        block->magic=kStageShmMagic;
        block->active=5;block->desktop.slot=-8;
        RecoverPinnedMapping(mapping,self,true);
        CHECK(!state.changes && !state.shows && !state.stageShows);
        block->active=active;block->desktop.slot=slot;
        state.reused=true;state.hung=true;
        state.work.left=11; // another appbar independently changed the area
        RecoverPinnedMapping(mapping,self,true);
        CHECK(!state.changes && !state.mainQueries && !state.shows && !state.stageShows);
        state.reused=false;state.hung=false;state.work=applied;
        RecoverPinnedMapping(mapping,self,true);
        CHECK(state.stageShows==1 && state.shows==1 && state.moves==1);
        CHECK(!state.badEdits && !state.elevated && !state.activated);
        CHECK(state.changes==2 && state.mainQueries==1 && state.bits==ABS_ALWAYSONTOP);
        CHECK(journal::SameRect(initial,state.work));
        WatchdogGuard::InvalidateStageWindow(tray);  // unrelated object
        RecoverPinnedMapping(mapping,self,false);
        CHECK(state.stageShows==2);
        WatchdogGuard::InvalidateStageWindow(stage); // same HWND, PID, TID but new object
        RecoverPinnedMapping(mapping,self,false);
        CHECK(state.stageShows==2);
        WatchdogGuard::NotifyGracefulExit();
        WatchdogGuard::PublishStageHiddenWindows({stage}); // no late resurrection
        CHECK(!journal::output && !g_stageShmHandle && !g_stageShmView);
        CHECK(state.mapOpened==1 && state.mapClosed==1);
        CHECK(state.eventOpened==1 && state.eventClosed==1 && state.eventSignals==1);
        for(int fault=0;fault<6;++fault) {
            state={};journal::state={};
            state.duplicateEvent=fault==0;state.duplicateMapping=fault==1;
            state.failMap=fault==2;state.failSpawn=fault==3;
            state.disabled=fault==4;state.fixture=fault==5;
            WatchdogGuard::StartForCurrentProcess();
            WatchdogGuard::PublishStageHiddenWindows({stage});
            CHECK(!g_gracefulExitEvent && !g_watchdogChildProc && !g_stageShmHandle && !g_stageShmView);
            CHECK(state.eventOpened==state.eventClosed && state.mapOpened==state.mapClosed);
            CHECK(!journal::output && !state.threadClosed && !state.childClosed);
            if(fault==0) CHECK(!state.eventSignals && !state.mapOpened);
            if(fault>=4) CHECK(!state.eventOpened && !state.mapOpened);
            WatchdogGuard::NotifyGracefulExit();
        }
    }
#endif
    printf("WatchdogTests checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
