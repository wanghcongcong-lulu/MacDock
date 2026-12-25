#pragma once

// No desktop access. The executable links only KERNEL32 and its static CRT.
// Each entry is a synthetic target, not a program name fetched from an actual machine.
#include <windows.h>
#include <dwmapi.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <optional>
#include <deque>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>
#include <utility>
#include "shell/Launcher.h"
#include "shell/ActivationTray.h"
#include "shell/GameWindowLogic.h"
#include "shell/CompatRules.h"
#include "core/StringUtil.h"

namespace test421 {
struct Window {
    DWORD pid{}, tid{};
    bool visible{}, enabled{true}, iconic{}, cloaked{}, hung{}, elevated{};
    HWND owner{}, popup{};
    LONG_PTR style{WS_SYSMENU | WS_MINIMIZEBOX}, ex{};
    std::wstring name{L"OfflineWindow"}, title{L"App"};
    int focus{}, close{}, restore{}, denied{};
};
HWND hwnd(int id) { return reinterpret_cast<HWND>(uintptr_t(id)); }
const HWND dock = hwnd(1), initial = hwnd(2), A = hwnd(3), B = hwnd(4), modal = hwnd(5);
std::array<Window, 12> desk;
Window& win(HWND h) { return desk.at(reinterpret_cast<uintptr_t>(h)); }
HWND foreground{};
bool inputValid{}, acceptFocus{}, acceptClose{}, slowRestore{}, swapWhileLookingUp{};
DWORD inputTime{}, lastError{};
ULONGLONG tick{};
std::vector<DWORD> errors;
int pending{}, invalidCalls{};
struct Wire {
    unsigned shells{}, trays{}, sent{}, wrong{};
};
Wire wire;
void reset() {
    desk = {};
    for (unsigned n = 1; n <= 5; ++n) {
        desk[n].pid = n == 5 ? 103 : 100 + n;
        desk[n].tid = 200 + n;
        desk[n].visible = n != 5;
    }
    win(modal).owner = A;
    win(A).popup = modal;
    foreground = initial;
    inputValid = acceptFocus = acceptClose = true;
    slowRestore = swapWhileLookingUp = false;
    tick = inputTime = 4000;
    lastError = ERROR_SUCCESS;
    errors.clear();
    pending = invalidCalls = 0;
    wire = {};
    Launcher::SetActivationOwner(dock);
}
DWORD tid(HWND h, DWORD* pid) {
    if (pid) *pid = win(h).pid;
    return win(h).tid;
}
int cls(HWND h, wchar_t* name, size_t count) {
    if (swapWhileLookingUp) { swapWhileLookingUp = false; ++win(h).tid; }
    wcsncpy_s(name,count,win(h).name.c_str(),_TRUNCATE);
    return static_cast<int>(wcslen(name));
}
BOOL restore(HWND h) {
    ++win(h).restore;
    if (!slowRestore) win(h).iconic = false;
    return TRUE;
}
BOOL focus(HWND h) {
    auto& w = win(h);
    ++w.focus;
    if (!acceptFocus || !w.visible || w.cloaked || w.iconic || !w.enabled) return FALSE;
    foreground = h;
    return TRUE;
}
BOOL post(HWND h,UINT msg,WPARAM wp,LPARAM) {
    if (h == dock && msg == Launcher::kLaunchFailed) { errors.push_back(DWORD(wp)); return TRUE; }
    if (h == dock && msg == Launcher::kActivationReceipt) { ++pending; return TRUE; }
    if ((msg == WM_SYSCOMMAND && wp == SC_CLOSE) || msg == WM_CLOSE) {
        if (!acceptClose) { ++win(h).denied; lastError = ERROR_ACCESS_DENIED; return FALSE; }
        ++win(h).close;
        return TRUE;
    }
    if (msg == WM_SYSCOMMAND && (wp == SC_RESTORE || wp == SC_MAXIMIZE)) return restore(h);
    ++invalidCalls;
    return FALSE;
}
int failed{}, total{};
template<class Fn>
void run(const char* name, bool injected, Fn scenario) {
    std::array<long long, 100> samples{};
    int pass = 0, wrong = 0, repeat = 0, notify = 0, timeouts = 0;
    unsigned calls = 0, routes = 0, delivered = 0, foregroundA = 0, focusA = 0, closeA = 0, invalid = 0;
    ULONGLONG simulatedMax = 0;
    for (auto& elapsed : samples) {
        reset();
        const auto start = std::chrono::steady_clock::now();
        const bool ok = scenario();
        elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count();
        invalid += invalidCalls;
        calls += wire.shells;
        routes += wire.trays;
        delivered += wire.sent;
        focusA += win(A).focus;
        closeA += win(A).close;
        foregroundA += foreground == A && win(A).visible && !win(A).iconic && !win(A).cloaked;
        if (tick >= 4000) simulatedMax = std::max(simulatedMax,tick - 4000);
        const bool other = wire.wrong || win(B).focus || win(B).restore || win(B).close || win(B).denied;
        const bool duplicate = wire.shells + wire.trays > 1 || wire.sent > 1 ||
                               win(A).focus > 1 || win(A).restore > 1 || win(A).close > 1 ||
                               win(A).denied > 1 || errors.size() > 1;
        wrong += other;
        repeat += duplicate;
        notify += !errors.empty();
        timeouts += elapsed > 1000000000;
        if (ok && !other && !duplicate && !invalidCalls && elapsed <= 1000000000) ++pass;
    }
    std::sort(samples.begin(),samples.end());
    std::printf("%s %-30s pass=%d/100 other=%d repeat=%d notice=%d >1s=%d ns=%lld/%lld/%lld "
                "invalid=%u shell=%u tray=%u delivered=%u focusA=%u closeA=%u visibleFGA=%u virtual_ms_max=%llu\n",
                injected ? "fault" : "clean",name,pass,wrong,repeat,notify,timeouts,
                samples[49],samples[94],samples.back(),invalid,calls,routes,delivered,focusA,closeA,foregroundA,simulatedMax);
    total += 100;
    failed += 100 - pass;
}
int finish() {
    std::printf("TOTAL=%d PASS=%d FAIL=%d\n", total,total-failed,failed);
    return failed != 0;
}
}
#if defined(WAKE421_DESKTOP)
bool Launcher::IsElevatedWindow(HWND h) { return !isolated::owns(h); }
#else
bool Launcher::IsElevatedWindow(HWND h) { return test421::win(h).elevated; }
#endif
bool Launcher::IsWindowFullscreenOnMonitor(HWND) { return false; }
bool Launcher::MoveWindowToMonitorWorkArea(HWND, HMONITOR) { ++test421::invalidCalls; return false; }
CompatDecision CompatRules::EvaluateHwnd(HWND,const std::wstring&) { return {}; }

inline void OfflineTrace(const wchar_t*,...) {}
#define LOG(...) OfflineTrace(__VA_ARGS__)
#if defined(WAKE421_DESKTOP)
#define GetForegroundWindow() isolated::foreground()
#define SetForegroundWindow isolated::requestFocus
#define GetLastInputInfo(li) (((li)->dwTime = test421::inputTime), test421::inputValid)
#define DwmGetWindowAttribute(h,a,d,n) ((*(d)=0ul),S_OK)
#define ShowWindowAsync isolated::rejectShow
#define PostMessageW isolated::post
#define TrySubmitThreadpoolCallback isolated::enqueue
#else
#define GetWindowThreadProcessId test421::tid
#define GetCurrentProcessId() 101ul
#define GetForegroundWindow() test421::foreground
#define SetForegroundWindow test421::focus
#define GetLastInputInfo(li) (((li)->dwTime = test421::inputTime), test421::inputValid)
#define GetTickCount64() test421::tick
#define GetAncestor(h,mode) (test421::win(h).owner ? test421::win(h).owner : (h))
#define GetLastActivePopup(h) test421::win(h).popup
#define GetClassNameW test421::cls
#define GetWindow(h,mode) test421::win(h).owner
#define GetWindowLongPtrW(h,x) ((x)==GWL_EXSTYLE ? test421::win(h).ex : test421::win(h).style)
#define IsWindowVisible(h) test421::win(h).visible
#define IsWindowEnabled(h) test421::win(h).enabled
#define IsIconic(h) test421::win(h).iconic
#define IsZoomed(h) FALSE
#define IsHungAppWindow(h) test421::win(h).hung
#define DwmGetWindowAttribute(h,a,d,n) ((*(d) = test421::win(h).cloaked ? 1ul : 0ul), S_OK)
#define GetWindowPlacement(h,wp) (((wp)->rcNormalPosition = RECT{0,0,900,600}), TRUE)
#define ShowWindowAsync(h,cmd) test421::restore(h)
#define PostMessageW test421::post
#define TrySubmitThreadpoolCallback(...) (++test421::invalidCalls, FALSE)
#endif
#define GetLastError() test421::lastError
#define SetLastError(error) (test421::lastError = (error))

#include "Wake421Core.inc"
