#include "pch.h"

#include "core/FrameClock.h"
#include "core/Log.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {

int QueryMaxActiveDisplayRefreshHz() {
    DWORD bestHz = 0;
    auto enumMon = [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* maxHzPtr = reinterpret_cast<DWORD*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0) &&
                dm.dmDisplayFrequency > *maxHzPtr && dm.dmDisplayFrequency <= 480) {
                *maxHzPtr = dm.dmDisplayFrequency;
            }
        }
        return TRUE;
    };
    EnumDisplayMonitors(nullptr, nullptr, enumMon, reinterpret_cast<LPARAM>(&bestHz));
    if (bestHz < 60) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(nullptr, ENUM_CURRENT_SETTINGS, &dm, 0) && dm.dmDisplayFrequency >= 60) {
            bestHz = dm.dmDisplayFrequency;
        }
    }
    return frame_clock_logic::ClampDisplayRefreshHz(bestHz);
}

}  // namespace

FrameClock::~FrameClock() {
    SetHighRefreshBoost(false);
    SetLegacyTimerPeriod(false);
    if (m_dcompMod) FreeLibrary(m_dcompMod);
    if (m_highResTimer) {
        CloseHandle(m_highResTimer);
        m_highResTimer = nullptr;
    }
    if (m_winmmMod) {
        FreeLibrary(m_winmmMod);
        m_winmmMod = nullptr;
    }
}

void FrameClock::Initialize() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // QPC only in LayoutTests. No monitor or global timer/boost changes.
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    m_invFrequency = 1.0 / static_cast<double>(frequency.QuadPart);
    m_targetRefreshHz = 120;
#else
    if (m_invFrequency > 0.0) {
        RefreshDisplayHzIfNeeded(Now(), true);
        return;
    }
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    m_invFrequency = 1.0 / static_cast<double>(freq.QuadPart);

    m_dcompMod = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m_dcompMod) {
        m_waitForClock = reinterpret_cast<WaitForClockFn>(
            reinterpret_cast<void*>(GetProcAddress(m_dcompMod, "DCompositionWaitForCompositorClock")));
        m_boostClock = reinterpret_cast<BoostClockFn>(
            reinterpret_cast<void*>(GetProcAddress(m_dcompMod, "DCompositionBoostCompositorClock")));
    }

    m_highResTimer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (m_highResTimer) {
        m_isHighResTimer = true;
    } else {
        m_highResTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        // 极老版本 Win10（<1803）不支持高精度等待定时器时，按需动态加载 winmm.dll 在动画期临时提精度
        m_winmmMod = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m_winmmMod) {
            m_timeBeginPeriod = reinterpret_cast<TimePeriodFn>(
                reinterpret_cast<void*>(GetProcAddress(m_winmmMod, "timeBeginPeriod")));
            m_timeEndPeriod = reinterpret_cast<TimePeriodFn>(
                reinterpret_cast<void*>(GetProcAddress(m_winmmMod, "timeEndPeriod")));
        }
    }

    RefreshDisplayHzIfNeeded(Now(), true);
    LOG(L"FrameClock: %s (highRefreshBoost=%d, targetHz=%d, highResTimer=%d)",
        m_waitForClock ? L"DCompositionWaitForCompositorClock" : L"DwmFlush", m_boostClock ? 1 : 0,
        m_targetRefreshHz, m_isHighResTimer ? 1 : 0);
#endif
}

void FrameClock::SetLegacyTimerPeriod(bool active) {
    if (m_isHighResTimer || m_mmPeriodActive == active) return;
    if (active && m_timeBeginPeriod) {
        if (m_timeBeginPeriod(1) == 0) m_mmPeriodActive = true;
    } else if (!active && m_timeEndPeriod && m_mmPeriodActive) {
        m_timeEndPeriod(1);
        m_mmPeriodActive = false;
    }
}

void FrameClock::RefreshDisplayHzIfNeeded(double nowSec, bool force) {
    if (!force && (nowSec - m_lastHzRefreshSec) < 10.0) return;
    m_lastHzRefreshSec = nowSec;
    m_targetRefreshHz = QueryMaxActiveDisplayRefreshHz();
}

void FrameClock::SetHighRefreshBoost(bool active) {
    if (!m_boostClock || m_boosted == active) return;
    if (active && m_timerPacingActive) return;
    if (m_boostClock(active ? TRUE : FALSE) == ERROR_SUCCESS || !active) {
        m_boosted = active;
    }
}

void FrameClock::TouchBoostActivity(double nowSec) {
    if (m_timerPacingActive) {
        if (m_boosted) SetHighRefreshBoost(false);
        return;
    }
    m_boostHoldUntilSec = nowSec + frame_clock_logic::kBoostHoldCooldownSec;
    SetHighRefreshBoost(true);
}

void FrameClock::ReleaseBoostIfIdle(double nowSec) {
    SetLegacyTimerPeriod(false);
    if (frame_clock_logic::ShouldReleaseHighRefreshBoost(m_boosted, false, nowSec, m_boostHoldUntilSec)) {
        SetHighRefreshBoost(false);
    }
}

DWORD FrameClock::RemainingBoostHoldMs(double nowSec) const {
    return frame_clock_logic::ComputeRemainingBoostHoldMs(m_boosted, nowSec, m_boostHoldUntilSec);
}

double FrameClock::Now() const {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * m_invFrequency;
}

void FrameClock::ResetBurstDeadline(double nowSec) {
    m_nextFrameDeadlineSec = nowSec;
    m_lastClockReturnSec = 0.0;
}

void FrameClock::WaitHighResTimer(double nowSec) {
    SetLegacyTimerPeriod(true);
    RefreshDisplayHzIfNeeded(nowSec, false);
    const double periodSec = 1.0 / static_cast<double>(std::clamp(m_targetRefreshHz, 60, 240));
    m_nextFrameDeadlineSec = frame_clock_logic::ComputeNextFrameDeadline(nowSec, m_nextFrameDeadlineSec, periodSec);
    const double sleepSec = m_nextFrameDeadlineSec - nowSec;
    if (sleepSec <= 0.0004) return;

    if (m_highResTimer) {
        LARGE_INTEGER due{};
        // 预留 0.25ms 内核唤醒调度余量，避免系统轻度过睡拉低 144Hz 实际帧率
        const double targetSleep = std::max(0.0005, sleepSec - 0.00025);
        due.QuadPart = -static_cast<LONGLONG>(targetSleep * 10000000.0);
        if (SetWaitableTimerEx(m_highResTimer, &due, 0, nullptr, nullptr, nullptr, 0)) {
            WaitForSingleObject(m_highResTimer, 25);
            return;
        }
    }
    Sleep(std::max<DWORD>(1, static_cast<DWORD>(sleepSec * 1000.0)));
}

FrameClock::WaitResult FrameClock::WaitForNextFrame() {
    WaitResult out{};
    const double startSec = Now();

    if (m_timerPacingActive) {
        // 每 15s 自动重探一次原生 VSync（Win11 重探硬件合成时钟 / Win10 重探 DwmFlush）
        if (frame_clock_logic::ShouldRetryCompositorClock(startSec, m_timerPacingSinceSec)) {
            if (m_waitForClock) {
                const DWORD probeRes = m_waitForClock(0, nullptr, 20);
                const double probeEnd = Now();
                const double probeMs = (probeEnd - startSec) * 1000.0;
                const double expectedPeriodMs = 1000.0 / static_cast<double>(std::max(50, m_targetRefreshHz));
                const double minValidProbeMs = std::max(1.5, expectedPeriodMs * 0.45);
                if (probeRes == WAIT_OBJECT_0 && probeMs >= minValidProbeMs && probeMs <= 20.0) {
                    m_timerPacingActive = false;
                    m_loggedTimerPacingOnce = false;
                    m_consecutiveClockTimeouts = 0;
                    m_fastSpinStreak = 0;
                    m_slowDwmFlushStreak = 0;
                    m_lastClockReturnSec = probeEnd;
                    SetLegacyTimerPeriod(false);
                    LOG(L"FrameClock: hardware compositor clock recovered (%.2fms), resuming native VSync", probeMs);
                    return out;
                }
                m_timerPacingSinceSec = probeEnd;
            } else {
                const HRESULT hr = DwmFlush();
                const double probeEnd = Now();
                const double probeMs = (probeEnd - startSec) * 1000.0;
                if (SUCCEEDED(hr) && probeMs >= 1.5 && probeMs <= 20.0) {
                    m_timerPacingActive = false;
                    m_slowDwmFlushStreak = 0;
                    SetLegacyTimerPeriod(false);
                    LOG(L"FrameClock: Win10 DwmFlush recovered (%.2fms), resuming native VSync", probeMs);
                    out.usedFallback = true;
                    return out;
                }
                m_timerPacingSinceSec = probeEnd;
            }
        }
        out.usedTimerPacing = true;
        WaitHighResTimer(Now());
        return out;
    }

    if (m_waitForClock) {
        // 20ms 超时上限（>= 60Hz 单帧 16.7ms，绝不因 50ms 死等锁死 20 FPS）
        const DWORD result = m_waitForClock(0, nullptr, 20);
        const double endSec = Now();
        const double elapsedMs = (endSec - startSec) * 1000.0;
        const double frameIntervalMs =
            (m_lastClockReturnSec > 0.0) ? ((endSec - m_lastClockReturnSec) * 1000.0) : 100.0;
        m_lastClockReturnSec = endSec;

        if (result == WAIT_OBJECT_0) {
            m_consecutiveClockTimeouts = 0;
            if (frame_clock_logic::IsCompositorClockFastSpin(elapsedMs, frameIntervalMs)) {
                ++m_fastSpinStreak;
            } else {
                m_fastSpinStreak = 0;
                return out;
            }
            if (!frame_clock_logic::ShouldSwitchToTimerPacing(result, m_consecutiveClockTimeouts,
                                                              m_fastSpinStreak)) {
                return out;
            }
        } else if (result == WAIT_TIMEOUT) {
            out.timedOut = true;
            ++m_consecutiveClockTimeouts;
            m_fastSpinStreak = 0;
            if (!frame_clock_logic::ShouldSwitchToTimerPacing(result, m_consecutiveClockTimeouts,
                                                              m_fastSpinStreak)) {
                return out;
            }
        }

        // 0xC01E0006 (STATUS_GRAPHICS_PRESENT_OCCLUDED) / WAIT_FAILED / 连续超时 / 0ms 空转：
        // 立即切换高精度内核定时器锁频（彻底绕过阻塞 45~91ms 的虚拟屏 DwmFlush 与 0ms 洪峰空转！）
        m_timerPacingActive = true;
        m_timerPacingSinceSec = endSec;
        if (m_boosted) SetHighRefreshBoost(false);
        RefreshDisplayHzIfNeeded(endSec, true);
        if (!m_loggedTimerPacingOnce) {
            m_loggedTimerPacingOnce = true;
            LOG(L"FrameClock: compositor clock returned 0x%08X (elapsed=%.2fms, timeouts=%d, spin=%d), "
                L"switching to HighResTimer @ %d Hz",
                static_cast<unsigned>(result), elapsedMs, m_consecutiveClockTimeouts, m_fastSpinStreak,
                m_targetRefreshHz);
        }
        out.usedTimerPacing = true;
        WaitHighResTimer(endSec);
        return out;
    }

    // Windows 10 回退路径：先走 DwmFlush，若检测到异常阻塞 (>22ms) 或 0ms 失控空转 (<0.35ms / 帧距 <1.5ms)，
    // 立即无缝切换高精度内核定时器锁频（Item 19：根治 Win10 下 DwmFlush 空转锁死 UI 线程！）。
    out.usedFallback = true;
    const HRESULT hr = DwmFlush();
    const double endSec = Now();
    const double flushMs = (endSec - startSec) * 1000.0;
    const double frameIntervalMs =
        (m_lastClockReturnSec > 0.0) ? ((endSec - m_lastClockReturnSec) * 1000.0) : 100.0;
    m_lastClockReturnSec = endSec;

    if (FAILED(hr) || flushMs > 22.0) {
        ++m_slowDwmFlushStreak;
        m_fastSpinStreak = 0;
        if (FAILED(hr) || frame_clock_logic::ShouldSwitchToTimerPacingFromSlowDwmFlush(m_slowDwmFlushStreak)) {
            m_timerPacingActive = true;
            m_timerPacingSinceSec = endSec;
            RefreshDisplayHzIfNeeded(endSec, true);
            if (!m_loggedTimerPacingOnce) {
                m_loggedTimerPacingOnce = true;
                LOG(L"FrameClock: Win10 DwmFlush slow/failed (hr=0x%08X, %.1fms), switching to HighResTimer @ %d Hz",
                    static_cast<unsigned>(hr), flushMs, m_targetRefreshHz);
            }
            out.usedTimerPacing = true;
            WaitHighResTimer(endSec);
        }
    } else if (frame_clock_logic::IsCompositorClockFastSpin(flushMs, frameIntervalMs)) {
        m_slowDwmFlushStreak = 0;
        ++m_fastSpinStreak;
        if (m_fastSpinStreak >= frame_clock_logic::kClockFastSpinThreshold) {
            m_timerPacingActive = true;
            m_timerPacingSinceSec = endSec;
            RefreshDisplayHzIfNeeded(endSec, true);
            if (!m_loggedTimerPacingOnce) {
                m_loggedTimerPacingOnce = true;
                LOG(L"FrameClock: Win10 DwmFlush fast-spin (%.2fms, interval=%.2fms, streak=%d), "
                    L"switching to HighResTimer @ %d Hz",
                    flushMs, frameIntervalMs, m_fastSpinStreak, m_targetRefreshHz);
            }
            out.usedTimerPacing = true;
            WaitHighResTimer(endSec);
        }
    } else {
        m_slowDwmFlushStreak = 0;
        m_fastSpinStreak = 0;
    }
    return out;
}
