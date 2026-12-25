// Drive the actual App::Run implementation using a deterministic private message queue.
// All file/config, clock, window and Shell operations are synthetic.
#include "pch.h"
#include "app/App.h"
#include "app/Config.h"
#include "core/Log.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "shell/IconCache.h"
#include <cstdio>
#include <deque>

namespace pump {
enum Case { Dispatch, FailedWait, WakeDuringStep, Quit, DuringFlush, LostEvent };
struct State {
    Case scenario{};
    int waits{}, ticks{}, idle{}, steps{}, failDelays{}, recover{}, clockWaits{};
    bool boosted{}, ui{}, released{}, exitQueued{};
    std::deque<MSG> queue;
    std::vector<UINT> routed;
    double now{};
} s;
void Push(UINT message, WPARAM param = 0) {
    MSG m{};
    m.hwnd = message == WM_QUIT ? nullptr : reinterpret_cast<HWND>(0x4311);
    m.message = message;
    m.wParam = param;
    s.queue.push_back(m);
}
void Stop() {
    if (!s.exitQueued) {
        Push(WM_QUIT, 74);
        s.exitQueued = true;
    }
}
BOOL WINAPI Peek(MSG* m, HWND h, UINT lo, UINT hi, UINT flags) {
    if (++s.ticks > 700) std::abort();
    for (auto i = s.queue.begin(); i != s.queue.end(); ++i) {
        if (i->message != WM_QUIT) {
            if (h && i->hwnd != h) continue;
            if ((lo || hi) && (i->message < lo || i->message > hi)) continue;
        }
        *m = *i;
        if (flags & PM_REMOVE) s.queue.erase(i);
        return TRUE;
    }
    return FALSE;
}
BOOL WINAPI Get(MSG* m, HWND, UINT, UINT) {
    ++s.idle;
    if (s.queue.empty()) Stop();
    if (!Peek(m,nullptr,0,0,PM_REMOVE)) return -1;
    return m->message == WM_QUIT ? FALSE : TRUE;
}
LRESULT WINAPI Route(const MSG* m) {
    s.routed.push_back(m->message);
    return 0;
}
BOOL WINAPI Trans(const MSG*) { return TRUE; }
DWORD WINAPI Wait(DWORD count, const HANDLE*, DWORD, DWORD, DWORD) {
    ++s.waits;
    if (s.waits > 80) std::abort();
    if (s.scenario == FailedWait && count && s.waits < 10) {
        SetLastError(ERROR_INVALID_HANDLE);
        if (s.waits == 1) { Push(WM_APP + 13); Stop(); }
        return WAIT_FAILED;
    }
    if (s.scenario == LostEvent && count && s.waits == 1) return WAIT_OBJECT_0;
    if (s.queue.empty()) Stop();
    return WAIT_OBJECT_0 + count;
}
void WINAPI Delay(DWORD) { ++s.failDelays; }
BOOL WINAPI Reset(HANDLE) { return TRUE; }
struct Clock {
    struct WaitResult { bool timedOut{}, usedFallback{}, usedTimerPacing{}; };
    void Initialize() {}
    double Now() { return (s.now += 0.0001); }
    void ResetBurstDeadline(double) {}
    void TouchBoostActivity(double) { s.boosted = true; }
    void SetHighRefreshBoost(bool b) { s.boosted = b; }
    void ReleaseBoostIfIdle(double) {}
    int TargetRefreshHz() const { return 120; }
    DWORD RemainingBoostHoldMs(double) { return 35; }
    WaitResult WaitForNextFrame() { ++s.clockWaits; return {}; }
};
struct Config {
    static Config LoadOrCreateDefault() { return {}; }
    bool runtimeConfigUnavailable{};
};
struct Dock {
    std::function<void()> wake;
    void Create(HINSTANCE, const Config&, const std::function<void()>& cb) {
        wake = cb;
        if (s.scenario == Quit) Stop();
        if (s.scenario == Dispatch) {
            Push(WM_MOUSEMOVE); Push(WM_LBUTTONDOWN); Push(WM_MOUSEMOVE,MK_LBUTTON);
            Push(WM_LBUTTONUP); Push(WM_MOUSEMOVE); Stop();
        }
    }
    bool Step(float) {
        if (++s.steps > 80) std::abort();
        if (s.scenario == WakeDuringStep && s.steps == 1) wake();
        if (s.scenario == WakeDuringStep && s.steps == 2) Stop();
        if (s.scenario == DuringFlush && s.steps == 1) {
            Push(WM_LBUTTONUP); Push(WM_APP + 10);
            return true;
        }
        return false;
    }
    HANDLE DeviceRemovedEvent() { return reinterpret_cast<HANDLE>(0x7612); }
    void HandleDeviceLost() { ++s.recover; }
};
struct Client {
    Clock m_clock;
    Dock m_dock;
    bool m_animating = true;
    int Run(HINSTANCE);
};
namespace Stats { void SetUiAnimating(bool value) { s.ui = value; } }
namespace Paths { std::wstring LocalDataDir() { return L"private"; } }
namespace Cache { void Init(const std::wstring&) {} }
}  // namespace pump
void Log::Init(const std::wstring&) {}
void Log::Write(const wchar_t*, ...) {}
#define App pump::Client
#define DockConfig pump::Config
#define FrameClock pump::Clock
#define perf_state pump::Stats
#define Str pump::Paths
#define IconCache pump::Cache
#define PeekMessageW pump::Peek
#define GetMessageW pump::Get
#define TranslateMessage pump::Trans
#define DispatchMessageW pump::Route
#define MsgWaitForMultipleObjectsEx pump::Wait
#define Sleep pump::Delay
#define ResetEvent pump::Reset
static int NoPrompt(HWND, LPCWSTR, LPCWSTR, UINT) { return IDCANCEL; }
#define MessageBoxW NoPrompt
#include "app/App.cpp"
#undef App
#undef DockConfig
#undef FrameClock
#undef perf_state
#undef Str
#undef IconCache

int main() {
    int checks = 0, failed = 0;
    const auto check = [&](bool ok, const char* name) {
        ++checks;
        if (!ok && ++failed <= 8) std::printf("FAIL %s\n", name);
    };
    for (int n = 0; n < 100; ++n) {
        for (auto c : {pump::Dispatch, pump::FailedWait, pump::WakeDuringStep, pump::Quit,
                       pump::DuringFlush, pump::LostEvent}) {
            auto& s = pump::s;
            s = {};
            s.scenario = c;
            pump::Client app;
            check(app.Run(nullptr) == 74, "WM_QUIT exit status");
            check(!s.ui && !s.boosted, "animation and clock released");
            if (c == pump::Dispatch) {
                check(s.routed == std::vector<UINT>{WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_MOUSEMOVE,
                                                    WM_LBUTTONUP, WM_MOUSEMOVE}, "keep moves across button edges");
            }
            if (c == pump::FailedWait) {
                check(s.waits <= 2 && !s.failDelays, "never sleep-loop instead of dispatching");
                check(s.routed == std::vector<UINT>{WM_APP + 13}, "failed wait recovery");
            }
            if (c == pump::WakeDuringStep)
                check(s.steps == 2 && !s.waits, "reentrant wake survives Step return");
            if (c == pump::Quit) check(!s.steps && !s.waits, "exit before rendering");
            if (c == pump::DuringFlush)
                check(s.routed == std::vector<UINT>{WM_LBUTTONUP, WM_APP+10}, "posted click not bypassed by refresh");
            if (c == pump::LostEvent) check(s.recover == 1, "device-loss recovery");
            if (!n) std::printf("mode=%d waits=%d retry_sleeps=%d steps=%d messages=%zu\n",
                                c,s.waits,s.failDelays,s.steps,s.routed.size());
        }
    }
    std::printf("HostMessageLoopTests scenarios=600 checks=%d failures=%d\n", checks, failed);
    return failed ? 1 : 0;
}
