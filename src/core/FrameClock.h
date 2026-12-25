#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace frame_clock_logic {

inline constexpr double kBoostHoldCooldownSec = 2.0;
inline constexpr int kClockTimeoutFallbackThreshold = 2;
inline constexpr int kClockFastSpinThreshold = 4;
inline constexpr int kSlowDwmFlushThreshold = 2;
inline constexpr double kClockFallbackRetrySec = 15.0;
inline constexpr DWORD kStatusGraphicsPresentOccluded = 0xC01E0006UL;

// 高刷锁定滞回控制：动画静止后保持 2.0s 冷却再释放 DCompositionBoostCompositorClock(FALSE)，
// 彻底消除鼠标短暂停顿引发 TRUE<->FALSE 频繁切频导致的 DRR 掉帧卡顿！
inline bool ShouldReleaseHighRefreshBoost(bool boosted, bool animating, double nowSec, double holdUntilSec) {
    if (!boosted || animating) return false;
    return nowSec >= holdUntilSec;
}

inline DWORD ComputeRemainingBoostHoldMs(bool boosted, double nowSec, double holdUntilSec) {
    if (!boosted) return INFINITE;
    const double rem = holdUntilSec - nowSec;
    if (rem <= 0.001) return 1;
    return static_cast<DWORD>(std::clamp(std::ceil(rem * 1000.0), 1.0, 5000.0));
}

// 虚拟显示器 / 远程桌面 / 合盖副屏下 DCompositionWaitForCompositorClock 会立即返回
// STATUS_GRAPHICS_PRESENT_OCCLUDED (0xC01E0006) 或 WAIT_FAILED，必须立即切换高精度定时器锁频，
// 绝不可 0ms 疯狂空转撑爆 DWM，更不可落入耗时 45~91ms 的失效 DwmFlush！
inline bool IsOccludedOrErrorClockResult(DWORD result) {
    return result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT;
}

inline bool ShouldSwitchToDwmFlushFallback(int consecutiveTimeouts) {
    return consecutiveTimeouts >= kClockTimeoutFallbackThreshold;
}

inline bool ShouldSwitchToTimerPacing(DWORD clockResult, int consecutiveTimeouts, int fastSpinStreak) {
    return IsOccludedOrErrorClockResult(clockResult) ||
           consecutiveTimeouts >= kClockTimeoutFallbackThreshold ||
           fastSpinStreak >= kClockFastSpinThreshold;
}

inline bool ShouldSwitchToTimerPacingFromSlowDwmFlush(int slowDwmFlushStreak) {
    return slowDwmFlushStreak >= kSlowDwmFlushThreshold;
}

// 240Hz/360Hz 高刷屏保护：仅当单次等待 < 0.35ms 且整帧间隔 < 1.5ms（>666 FPS 失控空转）才计入异常空转，
// 避免 240Hz/360Hz 正常满帧渲染因剩余 VSync 余量 < 1.5ms 误切定时器！
inline bool IsCompositorClockFastSpin(double waitElapsedMs, double frameIntervalMs) {
    return waitElapsedMs < 0.35 && frameIntervalMs < 1.5;
}

inline bool ShouldRetryCompositorClock(double nowSec, double fallbackSinceSec) {
    return fallbackSinceSec > 0.0 && (nowSec - fallbackSinceSec) >= kClockFallbackRetrySec;
}

inline int ClampDisplayRefreshHz(DWORD rawHz) {
    if (rawHz < 50) return 120;
    if (rawHz > 240) return 240;
    return static_cast<int>(rawHz);
}

// 截止时间锚定步进：保证高精度内核定时器严格锁定目标刷新率（如 144Hz=6.944ms / 120Hz=8.333ms），
// 既无累积漂移，也不会在偶发卡顿后连续追帧连发。
inline double ComputeNextFrameDeadline(double nowSec, double prevDeadlineSec, double periodSec) {
    const double safePeriod = std::clamp(periodSec, 1.0 / 240.0, 1.0 / 60.0);
    if (prevDeadlineSec <= 0.0 || nowSec >= prevDeadlineSec + safePeriod * 1.5 ||
        prevDeadlineSec > nowSec + safePeriod * 2.0) {
        return nowSec + safePeriod;
    }
    double next = prevDeadlineSec + safePeriod;
    if (next <= nowSec + 0.0004) {
        next = nowSec + safePeriod;
    }
    return next;
}

}  // namespace frame_clock_logic

// 帧时钟：
//  - 物理屏健康态（Windows 11）：DCompositionWaitForCompositorClock，与 DWM 合成时钟严格对齐（60~240Hz / VRR）
//  - 虚拟显示器 / 远程桌面 / 合盖遮挡态（0xC01E0006）或慢速 DwmFlush：
//    自动切换 Windows 高精度内核等待定时器（CREATE_WAITABLE_TIMER_HIGH_RESOLUTION）严格锁定真实屏幕刷新率（120/144/240Hz），
//    零空转、零 DWM 阻塞，全场景丝滑满帧！
class FrameClock {
public:
    struct WaitResult {
        bool timedOut = false;
        bool usedFallback = false;
        bool usedTimerPacing = false;
    };

    FrameClock() = default;
    FrameClock(const FrameClock&) = delete;
    FrameClock& operator=(const FrameClock&) = delete;
    ~FrameClock();
    void Initialize();
    double Now() const;
    void ResetBurstDeadline(double nowSec);
    WaitResult WaitForNextFrame();
    // 动画激活期间调用 DCompositionBoostCompositorClock(TRUE) 锁定 Windows 11 DRR 最高原生刷新率（120/144/240Hz），
    // 并带 2.0s 静止冷却；虚拟屏遮挡态自动跳过以省去无谓内核切频开销。
    void SetHighRefreshBoost(bool active);
    void TouchBoostActivity(double nowSec);
    void ReleaseBoostIfIdle(double nowSec);
    DWORD RemainingBoostHoldMs(double nowSec) const;
    bool IsBoosted() const { return m_boosted; }
    int TargetRefreshHz() const { return m_targetRefreshHz; }
    bool HasCompositorClock() const { return m_waitForClock != nullptr; }
    bool HasRefreshBoost() const { return m_boostClock != nullptr; }

private:
    void RefreshDisplayHzIfNeeded(double nowSec, bool force = false);
    void WaitHighResTimer(double nowSec);
    void SetLegacyTimerPeriod(bool active);

    using WaitForClockFn = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
    using BoostClockFn = DWORD(WINAPI*)(BOOL);
    using TimePeriodFn = UINT(WINAPI*)(UINT);
    WaitForClockFn m_waitForClock = nullptr;
    BoostClockFn m_boostClock = nullptr;
    HMODULE m_dcompMod = nullptr;
    HMODULE m_winmmMod = nullptr;
    TimePeriodFn m_timeBeginPeriod = nullptr;
    TimePeriodFn m_timeEndPeriod = nullptr;
    HANDLE m_highResTimer = nullptr;
    bool m_isHighResTimer = false;
    bool m_mmPeriodActive = false;
    bool m_boosted = false;
    double m_boostHoldUntilSec = 0.0;
    int m_targetRefreshHz = 120;
    double m_lastHzRefreshSec = -100.0;
    double m_nextFrameDeadlineSec = 0.0;
    double m_lastClockReturnSec = 0.0;
    int m_consecutiveClockTimeouts = 0;
    int m_fastSpinStreak = 0;
    int m_slowDwmFlushStreak = 0;
    bool m_timerPacingActive = false;
    double m_timerPacingSinceSec = 0.0;
    bool m_loggedTimerPacingOnce = false;
    double m_invFrequency = 0.0;
};
