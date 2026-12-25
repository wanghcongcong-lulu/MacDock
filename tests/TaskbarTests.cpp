// Isolation: all taskbar, AppBar, hooks and work-area effects are substituted.
// No user shell HWND is located or touched. Replays the production controller.
#include "pch.h"
#include "core/Log.h"
#include "shell/TrayBridge.h"
#include "shell/WorkAreaLogic.h"
#include <cstdio>
#include <deque>

namespace sim {
int checks{}, failures{};
void Check(bool ok, const char* what, int line) {
    ++checks;
    if (!ok && ++failures <= 20) std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(x) sim::Check(!!(x), #x, __LINE__)
const HWND first = reinterpret_cast<HWND>(0x5201);
const HWND a = reinterpret_cast<HWND>(0x5202), b = reinterpret_cast<HWND>(0x5203);
const HWND owner = reinterpret_cast<HWND>(0x5204);
const HMONITOR display = reinterpret_cast<HMONITOR>(0x5242);
const HMONITOR leftDisplay = reinterpret_cast<HMONITOR>(0x5243);

struct State {
    bool ready = true, hung = false, slow = false, cyclic = false, busy = false;
    bool failSet = false, rejectNew = false;
    bool rejectDuplicate=false;
    std::function<void()> onQuery;
    bool rejectRemove=false, normalize=false, failQuery=false, failPosition=false;
    int barQueries=0, badOwners=0, doubleNew=0;
    HWND registration=nullptr;
    DWORD intercept=~DWORD{};
    std::function<void()> onBar;
    bool hiddenPrimary = false, denyHide = false, denyShow = false, denyArea = false;
    RECT work{0,0,1920,1080};
    int areaSets=0,showAttempts=0,hungCalls=0;
    std::function<void()> onArea;
    DWORD generation = 73, appTid = 971;
    bool refitApp=false, max=true, moved=false, invisible=false, cloaked=false, unknownClass=false;
    bool alternateClass=false, failBounds=false, emptyBounds=false, stylePopup=false;
    RECT before{-8,-8,1928,1088};
    int moves=0;
    std::function<void()> onBounds;
    bool firstShow = false, secondaryShow = false;
    std::function<void()> onSet;
    UINT bits = ABS_ALWAYSONTOP;
    int hides = 0, restores = 0, regions = 0, enables = 0, raises = 0;
    int enumerations = 0, trips = 0, queries = 0, applies = 0, hooks = 0;
    int added = 0, removed = 0, positions = 0, refits = 0;
    std::deque<HWND> secondary;
} sim;
HWND WINAPI Primary(LPCWSTR cls, LPCWSTR) {
    if (wcscmp(cls, L"Shell_TrayWnd") == 0) return sim.ready ? first : nullptr;
    std::abort();
}
HWND WINAPI Next(HWND, HWND prev, LPCWSTR cls, LPCWSTR) {
    if (wcscmp(cls, L"Shell_SecondaryTrayWnd") != 0) std::abort();
    if (++sim.enumerations > 64) { ++sim.trips; return nullptr; }  // break a legacy infinite loop
    if (sim.secondary.empty()) return nullptr;
    if (sim.cyclic || !prev) return sim.secondary.front();
    auto it = std::find(sim.secondary.begin(), sim.secondary.end(), prev);
    return it != sim.secondary.end() && ++it != sim.secondary.end() ? *it : nullptr;
}
BOOL WINAPI Exists(HWND w) { return w == owner || (w == first && sim.ready) || w == a || w == b; }
int WINAPI Class(HWND w, PWSTR name, int n) {
    if (!Exists(w)) return 0;
    if (sim.refitApp && w==a) {
        if (sim.unknownClass) return 0;
        return lstrcpynW(name,sim.alternateClass?L"OtherApplication":L"Fixture",n) ? lstrlenW(name):0;
    }
    return lstrcpynW(name, w == first ? L"Shell_TrayWnd" : L"Shell_SecondaryTrayWnd", n) ? lstrlenW(name) : 0;
}
DWORD WINAPI Tid(HWND w, DWORD* pid) {
    if (pid) *pid = Exists(w) ? sim.generation : 0;
    return Exists(w) ? sim.appTid : 0;
}
BOOL WINAPI Visible(HWND w) { return Exists(w) && !(w == first && sim.hiddenPrimary) && !(w==a && sim.invisible); }
BOOL WINAPI Hung(HWND) { return sim.hung; }
BOOL WINAPI Show(HWND w, int cmd) {
    if (!Exists(w)) std::abort();
    if (cmd == SW_HIDE) {
        if (sim.denyHide) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
        ++sim.hides;
    } else {
        ++sim.showAttempts;
        if (sim.denyShow) return FALSE;
        if (w == first) sim.firstShow = true;
        else sim.secondaryShow = true;
        ++sim.restores;
    }
    return TRUE;
}
BOOL WINAPI Position(HWND w, HWND z, int, int, int, int, UINT flags) {
    if (!Exists(w) || !(flags & SWP_NOACTIVATE) || !(flags & SWP_ASYNCWINDOWPOS)) std::abort();
    if (sim.refitApp && w==a) {
        if (z || !(flags&SWP_NOZORDER) || !(flags&SWP_NOOWNERZORDER)) std::abort();
        ++sim.moves;
    }
    if (sim.denyShow && (flags & SWP_SHOWWINDOW)) return FALSE;
    if ((flags & SWP_NOZORDER) == 0 && z == HWND_TOPMOST) ++sim.raises;
    // The shell may process ASYNCWINDOWPOS before the caller resumes enumeration.
    if ((flags & SWP_NOZORDER) == 0 && z == HWND_BOTTOM && (w == a || w == b)) {
        std::erase(sim.secondary, w);
        sim.secondary.push_back(w);
    }
    return TRUE;
}
int WINAPI RegionType(HWND, LPRECT rc) {
    *rc = {0,0,1920,48}; return SIMPLEREGION;
}
__declspec(noinline) int WINAPI Region(HWND, HRGN rgn, BOOL) {
    ++sim.regions;
    if (sim.slow) {
        sim.slow = false;
        void* frames[16]{};
        const auto n = CaptureStackBackTrace(0, 16, frames, nullptr);
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        std::printf("main-thread stack RVAs (synthetic slow SetWindowRgn):");
        for (unsigned i = 0; i < n; ++i) {
            auto rva = reinterpret_cast<uintptr_t>(frames[i]) - base;
            if (rva < 0x04000000u) std::printf(" %llx", static_cast<unsigned long long>(rva));
        }
        std::printf("\n");
        Sleep(730); // Deliberately simulate unanswered window messages in the test, never in production.
    }
    if (rgn) DeleteObject(rgn);
    return TRUE;
}
BOOL WINAPI Enable(HWND, BOOL) { ++sim.enables; return TRUE; }
UINT_PTR WINAPI Bar(DWORD msg, PAPPBARDATA abd) {
    if (sim.hung) ++sim.hungCalls;
    if (msg == ABM_GETSTATE) {
        ++sim.queries;
        if (sim.onQuery) { auto f=std::move(sim.onQuery); sim.onQuery={};f(); }
        return sim.bits;
    }
    if (msg == ABM_SETSTATE) {
        ++sim.applies;
        if (sim.onSet) { auto notify = std::move(sim.onSet); sim.onSet = {}; notify(); }
        if (sim.failSet) return FALSE;
        sim.bits = static_cast<UINT>(abd->lParam);
        return TRUE;
    }
    if (msg!=ABM_NEW && sim.registration!=abd->hWnd) ++sim.badOwners;
    if (msg==ABM_NEW) {
        ++sim.added;
        if (sim.rejectNew || (sim.rejectDuplicate && sim.registration)) return FALSE;
        if (sim.registration) ++sim.doubleNew;
        sim.registration=abd->hWnd;
    } else if (msg==ABM_REMOVE) {
        ++sim.removed;
        if (sim.rejectRemove) return FALSE;
        sim.registration=nullptr;
    } else if (msg==ABM_QUERYPOS) {
        ++sim.barQueries;
        if (sim.failQuery) return FALSE;
        if (sim.normalize) abd->rc.bottom-=30;
    } else if (msg==ABM_SETPOS) {
        ++sim.positions;
        if (sim.failPosition) return FALSE;
        if (sim.normalize) abd->rc.bottom-=2;
    } else std::abort();
    if (sim.intercept==msg && sim.onBar) {
        auto f=std::move(sim.onBar);sim.onBar={};f();
    }
    return TRUE;
}
HWINEVENTHOOK WINAPI Hook(DWORD, DWORD, HMODULE, WINEVENTPROC, DWORD, DWORD, DWORD) {
    ++sim.hooks; return reinterpret_cast<HWINEVENTHOOK>(0x7891);
}
BOOL WINAPI Unhook(HWINEVENTHOOK) { --sim.hooks; return TRUE; }
BOOL WINAPI MonInfo(HMONITOR mon, LPMONITORINFO mi) {
    if (mon == leftDisplay) {
        mi->dwFlags = 0;
        mi->rcMonitor = RECT{-1600,0,0,900};
        mi->rcWork = RECT{-1600,28,0,824};
        return TRUE;
    }
    if (mon != display) return FALSE;
    mi->dwFlags = MONITORINFOF_PRIMARY;
    mi->rcMonitor = RECT{0,0,1920,1080};
    mi->rcWork=sim.work; return TRUE;
}
BOOL WINAPI SetArea(UINT command,UINT,void* target,UINT flags) {
    if (command!=SPI_SETWORKAREA || !target || flags) std::abort();
    ++sim.areaSets;
    if(sim.onArea) {auto once=std::move(sim.onArea);sim.onArea={};once();}
    if(sim.denyArea) return FALSE;
    sim.work=*static_cast<RECT*>(target);return TRUE;
}
BOOL WINAPI Enumerate(WNDENUMPROC fn, LPARAM data) {
    ++sim.refits;
    if(sim.refitApp) return fn(a,data);
    return TRUE;
}
BOOL WINAPI Zoomed(HWND w) { return sim.refitApp && w==a && sim.max; }
HMONITOR WINAPI Screen(HWND w,DWORD) { return w==a && !sim.moved ? display : nullptr; }
BOOL WINAPI Bounds(HWND w,RECT* out) {
    if (!sim.refitApp || w!=a) std::abort();
    *out=sim.before;
    return TRUE;
}
HRESULT WINAPI Frame(HWND w,DWORD what,PVOID out,DWORD bytes) {
    if (!sim.refitApp || w!=a) std::abort();
    if (what==DWMWA_CLOAKED && bytes==sizeof(DWORD)) {
        *static_cast<DWORD*>(out)=sim.cloaked?1:0;
        return S_OK;
    }
    if (what!=DWMWA_EXTENDED_FRAME_BOUNDS || bytes!=sizeof(RECT)) std::abort();
    *static_cast<RECT*>(out)=sim.emptyBounds?RECT{}:RECT{0,0,1920,1080};
    if (sim.onBounds) { auto f=std::move(sim.onBounds);sim.onBounds={};f(); }
    return sim.failBounds?E_FAIL:S_OK;
}
LONG_PTR WINAPI Style(HWND w,int which) {
    if (!sim.refitApp || w!=a || which!=GWL_STYLE) return 0;
    return (sim.stylePopup?WS_POPUP:0) | WS_CAPTION | WS_MAXIMIZE;
}
} // namespace sim
void Log::Write(const wchar_t*, ...) {}
bool TrayBridge::IsExplorerTrayProxyActive() { return sim::sim.busy; }
#define RegisterWindowMessageW(...) (WM_APP + 201)
#define RegisterClassExW(...) (sim::Check(false, "unexpected native guard", __LINE__), ATOM{})
#define CreateWindowExW(...) (sim::Check(false, "unexpected native guard", __LINE__), static_cast<HWND>(nullptr))
#define DestroyWindow(...) (sim::Check(false, "unexpected native guard", __LINE__), FALSE)
#define ShowWindow(...) (sim::Check(false, "unexpected native guard", __LINE__), FALSE)
#define EnumDisplayMonitors(...) FALSE
#define FindWindowW sim::Primary
#define FindWindowExW sim::Next
#define IsWindow sim::Exists
#define IsWindowVisible sim::Visible
#define IsHungAppWindow sim::Hung
#define GetClassNameW sim::Class
#define GetWindowThreadProcessId sim::Tid
#define ShowWindowAsync sim::Show
#define SetWindowPos sim::Position
#define SetWindowRgn sim::Region
#define GetWindowRgnBox sim::RegionType
#define EnableWindow sim::Enable
static SHORT NoInput(int) { return 0; }
#define GetAsyncKeyState NoInput
#define SHAppBarMessage sim::Bar
#define SetWinEventHook sim::Hook
#define UnhookWinEvent sim::Unhook
#define SystemParametersInfoW sim::SetArea
#define SendNotifyMessageW(...) TRUE
#define PostMessageW(...) TRUE
#define MonitorFromPoint(...) sim::display
#define GetMonitorInfoW sim::MonInfo
#define GetForegroundWindow() nullptr
namespace workarea_logic {
inline bool NoRealScreenshot(HWND,HMONITOR=nullptr){return false;}
}
#define IsLiveScreenshotOverlayWindow NoRealScreenshot
#define IsZoomed sim::Zoomed
#define MonitorFromWindow sim::Screen
#define GetWindowRect sim::Bounds
#define DwmGetWindowAttribute sim::Frame
#undef GetWindowLongPtrW
#define GetWindowLongPtrW sim::Style
#define EnumWindows sim::Enumerate
#include "shell/TaskbarController.cpp"

#if __has_include("shell/DesktopRecovery.h")
static void TestUnavailableAndSlowExplorer() {
    auto& s = sim::sim;
    s = {};
    s.ready = false;
    TaskbarController t;
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    CHECK(s.queries == 0 && s.hides == 0 && s.hooks == 1);
    s.ready = true;
    s.slow = true;
    auto start = GetTickCount64();
    t.EnforceHidden();
    auto elapsed = GetTickCount64() - start;
    std::printf("deferred explorer attach: slow_ms=730 elapsed_ms=%llu hidden=%d hooks=%d bits=%u region_edits=%d\n",
                elapsed, s.hides, s.hooks, s.bits, s.regions);
    CHECK(elapsed < 400);
    CHECK(s.hides == 1);
    CHECK(s.bits == (ABS_AUTOHIDE | ABS_ALWAYSONTOP));
    CHECK(!s.regions && !s.enables);
    s.busy = true;
    const int before = s.hides;
    t.EnforceHidden();
    CHECK(s.hides == before);
    s.busy = false;
    t.SetSystemTaskbarTemporaryVisible(true);
    CHECK(s.restores == 1 && s.bits == ABS_ALWAYSONTOP && !s.hooks);
    t.SetSystemTaskbarTemporaryVisible(false);
    t.RestoreAll();
    CHECK(!s.hooks && !s.regions && !s.enables && !s.raises && s.bits == ABS_ALWAYSONTOP);
    const int restored = s.restores;
    t.RestoreAll();
    TaskbarController::EmergencyRestoreTaskbar();
    CHECK(s.restores == restored);
}

static void TestSnapshot() {
    auto& s = sim::sim;
    for (bool cycle : {false,true}) {
        s = {};
        s.secondary = {sim::a, sim::b};
        s.cyclic = cycle;
        TaskbarController t;
        t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
        std::printf("cycle=%d hides=%d next=%d guard_trips=%d\n", cycle, s.hides, s.enumerations, s.trips);
        CHECK(s.hides == (cycle ? 2 : 3));
        CHECK(!s.trips && s.enumerations <= 3);
        s.enumerations = 0;
        t.RestoreAll();
        CHECK(!s.trips && s.enumerations <= 3 && s.restores == (cycle ? 2 : 3));
        CHECK(!s.enables && !s.raises && !s.regions && !s.hooks);
    }
}

static void TestFlagsAndRescan() {
    auto& s = sim::sim;
    s = {};
    s.bits = ABS_AUTOHIDE | ABS_ALWAYSONTOP;
    TaskbarController t;
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    t.RestoreAll();
    CHECK(s.applies == 0); // User already owns the desired state.
    s = {};
    s.failSet = true;
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    s.failSet = false;
    t.EnforceHidden();
    CHECK(s.bits == (ABS_AUTOHIDE | ABS_ALWAYSONTOP));
    t.RestoreAll();
    CHECK(s.bits == ABS_ALWAYSONTOP && !s.hooks);
}

static void TestMonitorHandoff() {
    auto& s=sim::sim;
    s={};
    TaskbarController t;
    t.Apply(TaskbarMode::AppBar,true,sim::owner,sim::leftDisplay,76);
    CHECK(s.registration==sim::owner && s.added==1 && s.removed==0 && s.positions==1);
    s.rejectRemove=true;
    t.Apply(TaskbarMode::AppBar,true,sim::owner,sim::display,114);
    CHECK(s.removed==1 && s.added==1 && s.positions==1 && s.registration==sim::owner);
    s.rejectRemove=false;
    t.EnforceHidden();
    CHECK(s.removed==2 && s.added==2 && s.positions==2 && s.registration==sim::owner);
    for (int i=0;i<40;++i) {
        auto target=i%2 ? sim::display : sim::leftDisplay;
        t.Apply(TaskbarMode::AppBar,true,sim::owner,target,i%2 ? 114 : 76);
        CHECK(s.added==3+i && s.positions==3+i && s.removed==3+i);
        t.Apply(TaskbarMode::AppBar,true,sim::owner,target,i%2 ? 114 : 76);
        CHECK(s.added==3+i && s.positions==3+i && s.removed==3+i);
    }
    t.RestoreAll();
    CHECK(!s.registration && !s.doubleNew && !s.badOwners && s.removed==43);

    s={};
    t.Apply(TaskbarMode::AppBar,true,sim::owner,sim::leftDisplay,76);
    CHECK(t.ReleaseForMonitorMove(sim::leftDisplay) && s.registration==sim::owner);
    s.rejectRemove=true;
    CHECK(!t.ReleaseForMonitorMove(sim::display) && s.registration==sim::owner);
    s.rejectRemove=false;
    CHECK(t.ReleaseForMonitorMove(sim::display) && !s.registration);
    t.EnforceHidden();
    CHECK(!s.registration && s.added==1);
    t.Apply(TaskbarMode::AppBar,true,sim::owner,sim::display,114);
    CHECK(s.registration==sim::owner && s.added==2 && s.positions==2 && s.removed==2);
    t.RestoreAll();
    CHECK(!s.registration && !s.doubleNew && !s.badOwners);
}

static void TestAppBar() {
    auto& s = sim::sim;
    s = {};
    TaskbarController t;
    t.Apply(TaskbarMode::AppBar, true, sim::owner, sim::display, 74);
    CHECK(s.added == 1 && s.positions == 1);
    for (int n=0; n<100; ++n) {
        t.Apply(TaskbarMode::AppBar, true, sim::owner, sim::display, 74);
    }
    std::printf("same AppBar x100: new=%d positions=%d refits=%d\n", s.added, s.positions, s.refits);
    CHECK(s.added == 1 && s.positions == 1);
    t.SetFullscreenPaused(true);
    t.HandleTaskbarCreated();
    CHECK(s.added == 1);
    t.SetFullscreenPaused(false);
    CHECK(s.added == 2 && s.positions == 2);
    t.RestoreAll();
    CHECK(s.removed == 1 && !s.hooks && !s.enables && !s.restores);
    s = {};
    s.rejectNew = true;
    t.Apply(TaskbarMode::AppBar, true, sim::owner, sim::display, 70);
    s.rejectNew = false;
    t.EnforceHidden();
    CHECK(s.added == 2 && s.positions == 1);
    t.RestoreAll();
}


static void TestFullscreenReapply() {
    auto& s = sim::sim;
    s = {};
    TaskbarController t;
    t.Apply(TaskbarMode::AppBar, true, sim::owner, sim::display, 72);
    for (int i = 0; i < 100; ++i) {
        t.SetFullscreenPaused(true);
        t.Apply(TaskbarMode::AppBar, true, sim::owner, sim::display, 72);
        t.SetFullscreenPaused(false);
        t.EnforceHidden();
    }
    std::printf("fullscreen x100 unchanged: new=%d setpos=%d refits=%d\n", s.added, s.positions, s.refits);
    CHECK(s.added == 1 && s.positions == 1 && s.refits == 1);
    t.RestoreAll();
    CHECK(s.removed == 1);
}

static void TestReentry() {
    auto& s = sim::sim;
    s = {};
    TaskbarController t;
    s.onSet = [&]() { t.RestoreAll(); };
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    // A task switch during the externally pumped operation invalidates the hide request.
    CHECK(s.hooks == 0 && !t.IsSystemTaskbarHidden() && !TaskbarController::IsGlobalTaskbarSuppressed());
    CHECK(s.bits == ABS_ALWAYSONTOP);
    t.RestoreAll();
    CHECK(!s.hooks && s.bits == ABS_ALWAYSONTOP);
}

static void TestExternalSettings() {
    auto& s = sim::sim;
    s = {};
    s.bits = ABS_AUTOHIDE | ABS_ALWAYSONTOP;
    TaskbarController t;
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    // Original auto-hide belonged to the user. Changing it while docked is their decision.
    s.bits = ABS_ALWAYSONTOP;
    t.RestoreAll();
    CHECK(s.bits == ABS_ALWAYSONTOP && !s.applies);
    s = {};
    t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
    s.hung = true;
    t.RestoreAll();
    s.hung = false;
    t.EnforceHidden();
    CHECK(s.bits == ABS_ALWAYSONTOP && !s.hooks);
}


static void TestBootGuard() {
    auto& s = sim::sim;
    for (bool available : {false, true}) {
        s = {};
        s.ready = available;
        TaskbarController t;
        t.PrepareHiddenStartup();
        t.PrepareHiddenStartup();
        CHECK(s.hides == static_cast<int>(available) && s.queries == 0 && s.applies == 0);
        CHECK(s.hooks == 1 && s.positions == 0 && !s.refits);
        std::printf("boot available=%d prepared_hide=%d before_first_frame state_writes=%d hooks=%d\n",
                    available, s.hides, s.applies, s.hooks);
        s.ready = true;
        t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 70);
        CHECK(s.hides >= 1 && !s.regions && s.applies == 1 && s.hooks == 1);
        t.RestoreAll();
        CHECK(s.bits == ABS_ALWAYSONTOP && !s.hooks && s.restores == 1);
    }
}

void TestOwnership() {
    auto& s = sim::sim;
    for (int i=0; i<100;++i) {
        s = {};
        s.hiddenPrimary = true;
        s.secondary = {sim::a};
        TaskbarController t;
        t.Apply(TaskbarMode::Hide, false, sim::owner, nullptr, 71);
        CHECK(s.hides == 1);
        t.RestoreAll();
        CHECK(s.restores == 1 && s.secondaryShow && !s.firstShow);

        s = {};
        s.ready = false;
        t.PrepareHiddenStartup();
        s.ready = true;   // A taskbar appeared, but we never hid it.
        t.RestoreAll();
        CHECK(!s.restores && !s.applies);

        s = {};
        t.PrepareHiddenStartup();
        ++s.generation;  // HWND reuse after Explorer restart.
        t.RestoreAll();
        CHECK(!s.restores);

        s = {};
        s.denyHide = true;
        t.PrepareHiddenStartup();
        t.RestoreAll();
        CHECK(!s.hides && !s.restores);
    }
}

static void TestFailedRestoreAndOtherOwners() {
    namespace journal=desktop_recovery;
    auto& s=sim::sim;
    for(int pass=0;pass!=100;++pass) {
        {
            s={};journal::state={};
            TaskbarController t;
            t.Apply(TaskbarMode::Hide,false,sim::owner,nullptr,72);
            s.denyShow=true;t.RestoreAll();
            CHECK(s.showAttempts>0 && !s.restores);
            s.denyShow=false;t.RestoreAll();
            CHECK(s.restores==1);
            t.RestoreAll();CHECK(s.restores==1);
        }
        {
            s={};journal::state={};
            const RECT original=s.work={63,12,1850,1080};
            TaskbarController t;
            t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,72);
            CHECK(s.work.left==63 && s.work.top==12 && s.work.right==1850 && s.work.bottom==1008);
            t.RestoreAll();
            CHECK(journal::SameRect(s.work,original) && !journal::Snapshot().area.owned);
            const auto adds=s.added;
            t.HandleTaskbarCreated();
            CHECK(s.added==adds && !s.hooks);
        }
        {
            s={};journal::state={};
            TaskbarController t;
            t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,72);
            const RECT external=s.work={140,45,1900,959};
            s.hung=true;
            t.RestoreAll();
            CHECK(!s.hungCalls && journal::SameRect(s.work,external));
            s.hung=false;
            t.EnforceHidden();
            CHECK(journal::SameRect(s.work,external));
        }
        {
            s={};journal::state={};
            const RECT original=s.work, desired{0,44,1920,1080};
            AcquireSRWLockExclusive(&journal::lock);
            const bool changed=journal::SetPrimaryArea(desired);
            ReleaseSRWLockExclusive(&journal::lock);
            CHECK(!changed && journal::SameRect(s.work,original) && !s.areaSets);
            s.work=original;
            bool protectedAtCall=false;
            s.onArea=[&]{ protectedAtCall=journal::Snapshot().area.owned; };
            s.denyArea=true;
            CHECK(!journal::SetPrimaryArea(desired) && protectedAtCall &&
                  !journal::Snapshot().area.owned && journal::SameRect(s.work,original));
            s.denyArea=false;
            CHECK(journal::SetPrimaryArea(desired));
            const auto held=journal::Snapshot().area;
            CHECK(held.owned && journal::SameRect(held.original,original));
            s.denyArea=true;
            CHECK(!journal::RestoreArea(held) && journal::Snapshot().area.owned);
            s.denyArea=false;
            CHECK(journal::RestoreArea(held) && !journal::Snapshot().area.owned &&
                  journal::SameRect(s.work,original));
        }
    }
    s={};journal::state={};
}
static void TestManualReentry() {
    namespace journal=desktop_recovery;
    auto& s=sim::sim;
    for(int pass=0;pass<100;++pass) {
        for (bool second:{false,true}) {
            s={};journal::state={};
            const RECT original=s.work={15,12,1900,1080};
            TaskbarController t;
            if(second) t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,72);
            s.onArea=[&]{t.RestoreAll();};
            t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,92);
            CHECK(t.Mode()==TaskbarMode::Keep && !s.registration && !s.hooks);
            CHECK(journal::SameRect(original,s.work) && !journal::Snapshot().area.owned);
            t.EnforceHidden();
            CHECK(journal::SameRect(original,s.work));
        }
        s={};journal::state={};
        TaskbarController t;
        const RECT original=s.work;
        t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,75);
        s.onArea=[&]{t.Apply(TaskbarMode::Hide,true,sim::owner,sim::display,88);};
        t.RestoreAll();
        t.EnforceHidden();
        CHECK(s.work.bottom==992 && t.Mode()==TaskbarMode::Hide && journal::Snapshot().area.owned);
        t.RestoreAll();
        CHECK(journal::SameRect(original,s.work) && !journal::Snapshot().area.owned && !s.hooks);
    }
    s={};journal::state={};
}
#endif
static void TestAppBarTransactions() {
    auto& s=sim::sim;
    for (int iteration=0;iteration<100;++iteration) {
        for (DWORD stage:{ABM_NEW,ABM_QUERYPOS,ABM_SETPOS}) {
            s={};
            TaskbarController t;
            auto apply=[&](HWND w){ t.Apply(TaskbarMode::AppBar,true,w,sim::display,74); };
            s.intercept=stage;
            s.onBar=[&]{ t.RestoreAll(); };
            apply(sim::owner);
            CHECK(t.Mode()==TaskbarMode::Keep && !s.registration && s.removed==1);
            CHECK(s.positions==(stage==ABM_SETPOS?1:0) && !s.badOwners);
            t.EnforceHidden();
            CHECK(s.added==1 && !s.registration);
            t.RestoreAll();

            s={};
            s.intercept=stage;
            s.onBar=[&]{ ++s.generation;s.registration=nullptr;t.HandleTaskbarCreated(); };
            apply(sim::owner);
            t.EnforceHidden();
            CHECK(s.added==2 && s.registration==sim::owner && !s.badOwners);
            CHECK(s.positions==(stage==ABM_SETPOS?2:1));
            t.RestoreAll();
            CHECK(!s.registration && s.removed==1);

            s={};
            s.intercept=stage;
            s.onBar=[&]{ apply(sim::a); };
            apply(sim::owner);
            t.EnforceHidden();
            CHECK(s.registration==sim::a && !s.badOwners && !s.doubleNew && s.removed==1);
            t.RestoreAll();
            CHECK(!s.registration && s.removed==2);

            s={};
            s.intercept=stage;
            s.onBar=[&]{ s.hung=true; };
            apply(sim::owner);
            CHECK(!s.hungCalls);
            s.hung=false;
            t.EnforceHidden();
            CHECK(s.registration==sim::owner && !s.doubleNew && s.positions>=1);
            t.RestoreAll();
        }
        s={};
        TaskbarController t;
        auto claim=[&]{t.Apply(TaskbarMode::AppBar,true,sim::owner,sim::display,74);};
        s.rejectDuplicate=true;
        claim();
        ++s.generation;s.registration=nullptr;
#if __has_include("shell/AppBarExplorer.h")
        t.CheckAppBarHost();
#else
        claim();
#endif
        t.HandleTaskbarCreated();
        t.EnforceHidden();
        CHECK(s.added==4 && s.removed==1 && s.registration==sim::owner && s.positions==3);
        t.RestoreAll();
        CHECK(s.removed==2 && !s.registration);
        s={};
        s.rejectNew=true;
        claim();t.EnforceHidden();
        CHECK(!s.removed && !s.registration);
        s.rejectNew=false;t.EnforceHidden();t.RestoreAll();
        s={};
        s.normalize=true;
        for (int j=0;j<100;++j) claim();
        CHECK(s.barQueries==1 && s.positions==1 && s.refits==1);
        s.hung=true;
        t.Apply(TaskbarMode::Keep,false,sim::owner,sim::display,74);
        CHECK(!s.hungCalls && s.registration==sim::owner);
        s.hung=false;
        t.EnforceHidden();
        CHECK(!s.registration && s.removed==1);
        s={};
        claim();
        s.rejectRemove=true;
        t.Apply(TaskbarMode::Keep,false,sim::owner,sim::display,74);
        s.rejectRemove=false;
        t.EnforceHidden();
        CHECK(s.removed==2 && !s.registration);
        s={};
        claim();
        s.intercept=ABM_REMOVE;
        s.onBar=[&]{claim();};
        t.Apply(TaskbarMode::Keep,false,sim::owner,sim::display,74);
        t.EnforceHidden();
        CHECK(t.Mode()==TaskbarMode::AppBar && s.registration==sim::owner && s.added==2);
        t.RestoreAll();
        s={};
        s.intercept=ABM_QUERYPOS;
        s.onBar=[&]{t.SetFullscreenPaused(true);};
        claim();
        CHECK(!s.positions);
        t.SetFullscreenPaused(false);
        CHECK(s.positions==1 && s.added==1);
        t.RestoreAll();
        s={};
        claim();
        ++s.generation;s.registration=nullptr;
        claim();
        CHECK(s.added==2 && s.positions==2 && s.registration==sim::owner && !s.badOwners);
        t.RestoreAll();
        s={};
        claim();
        s.failQuery=true;
        t.HandleAppBarCallback(ABN_POSCHANGED,0);
        s.failQuery=false;
        s.normalize=true;
        t.EnforceHidden();
        CHECK(s.barQueries==3 && s.positions==2);
        t.RestoreAll();
        s={};
        s.failQuery=true;
        claim();
        CHECK(!s.positions);
        s.failQuery=false;
        s.failPosition=true;
        t.EnforceHidden();
        CHECK(s.positions==1 && s.refits==0);
        s.failPosition=false;
        t.EnforceHidden();
        CHECK(s.positions==2 && s.refits==1);
        t.RestoreAll();
    }
}

static void TestRefitOwnership() {
    auto& s=sim::sim;
    for(int pass=0;pass<100;++pass) {
        for(int kind=0;kind<=15;++kind) {
            s={};s.refitApp=true;s.work.bottom=979;
            s.generation=GetCurrentProcessId()+33;
            if(kind==1)s.unknownClass=true;
            if(kind==2)s.emptyBounds=true;
            if(kind==3)s.cloaked=true;
            if(kind==4)s.stylePopup=true;
            if(kind==5)s.failBounds=true;
            if(kind==6)s.generation=GetCurrentProcessId();
            s.onBounds=[&] {
                switch(kind) {
                    case 7:++s.generation;break;
                    case 8:++s.appTid;break;
                    case 9:s.moved=true;break;
                    case 10:s.max=false;break;
                    case 11:s.invisible=true;break;
                    case 12:s.hung=true;break;
                    case 13:s.alternateClass=true;break;
                    case 14:++s.before.left;break;
                    case 15:s.work.bottom=792;break;
                }
            };
            TaskbarController::RefitMaximizedWindowsToWorkArea(sim::display);
            CHECK(s.moves==(kind==0 || kind==5 ? 1 : 0));
        }
    }
    s={};
}

int main() {
    TestRefitOwnership();
    TestAppBarTransactions();
#if __has_include("shell/DesktopRecovery.h")
    TestManualReentry();
    for(int n=0;n<100;++n) for (bool retired:{false,true}) {
        auto& s=sim::sim;s={};desktop_recovery::state={};
        TaskbarController t;
        s.onQuery=[&]{if(retired) ++s.generation;else s.hung=true;};
        t.Apply(TaskbarMode::Hide,false,sim::owner,nullptr,76);
        CHECK(!s.applies && !s.hungCalls);
        s.hung=false;t.EnforceHidden();
        CHECK(s.applies==1 && (s.bits&ABS_AUTOHIDE));
        t.RestoreAll();
        CHECK(!(s.bits&ABS_AUTOHIDE) && !s.hooks);
    }
    TestFailedRestoreAndOtherOwners();
    TestOwnership();
    TestBootGuard();
    TestUnavailableAndSlowExplorer();
    TestSnapshot();
    TestFlagsAndRescan();
    TestMonitorHandoff();
    TestAppBar();
    TestFullscreenReapply();
    TestReentry();
    TestExternalSettings();
#endif
    std::printf("TaskbarTests checks=%d failures=%d\n", sim::checks, sim::failures);
    return sim::failures ? 1 : 0;
}
