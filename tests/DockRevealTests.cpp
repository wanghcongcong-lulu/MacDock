// Replays boundary, delayed edge, and idle transitions using the production state logic.
// The monitor rectangle is half open, including when a second monitor starts at x/y == 0.
#include "pch.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "shell/DesktopLayer.h"
#include "shell/FullscreenSignals.h"
#include <cstdio>

namespace {
using namespace dock_hide_logic;
int checks{}, failures{};
void Check(bool ok, const char* what, int line) {
    ++checks;
    if (!ok && ++failures <= 12) std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(x) Check(!!(x), #x, __LINE__)

void Edge(DockOrientation edge, float dpi, LONG x, LONG y) {
    const DockScreenMetrics sm{edge, dpi, x - 1920, y - 1080, x, y, x - 1920, y - 1080};
    const POINT mid{x - 960, y - 540};
    const LONG strip = static_cast<LONG>(std::lround(6.0f * dpi));
    LONG accepted = 0;
    for (LONG d = -4; d <= strip + 4; ++d) {
        POINT at = mid;
        if (edge == DockOrientation::Bottom) at.y = y - 1 - d;
        if (edge == DockOrientation::Top) at.y = sm.monTopPx + d;
        if (edge == DockOrientation::Right) at.x = x - 1 - d;
        if (edge == DockOrientation::Left) at.x = sm.monLeftPx + d;
        if (IsPointAtDockWakeEdge(at, sm)) ++accepted;
        CHECK(IsPointAtDockWakeEdge(at, sm) == (d >= 0 && d < strip));
    }
    CHECK(accepted == strip);
    DockLayoutResult layout{};
    layout.interactiveLeft = 0; layout.interactiveTop = 0;
    layout.interactiveRight = 1920.0f / dpi; layout.interactiveBottom = 1080.0f / dpi;
    CHECK(!IsPointInDockComfortZone({x, mid.y}, layout, sm));
    CHECK(!IsPointInDockComfortZone({mid.x, y}, layout, sm));
    CHECK(!IsPointInDockComfortZone({sm.monLeftPx - 1, mid.y}, layout, sm));
    CHECK(!IsPointInDockComfortZone({mid.x, sm.monTopPx - 1}, layout, sm));
    CHECK(IsPointInDockComfortZone({x - 1, y - 1}, layout, sm));
    const RECT collapsed = ComputeDockInputBoundsPx(layout, sm, true);
    CHECK(collapsed.left >= sm.monLeftPx && collapsed.top >= sm.monTopPx &&
          collapsed.right <= sm.monRightPx && collapsed.bottom <= sm.monBottomPx &&
          collapsed.left < collapsed.right && collapsed.top < collapsed.bottom);
}

void RepeatedEvents() {
    int reveals = 0, hides = 0;
    DockRevealState state{};
    for (int loop = 0; loop < 100; ++loop) {
        // Hover cancelled by a missing capture / screen change before the delay.
        state.revealPending = true;
        CHECK(StepDockRevealTimers(state, 0.04f, true, 0.15f, true, false, 1.f));
        CHECK(!StepDockRevealTimers(state, 0.2f, true, 0.15f, false, false, 1.f));
        CHECK(!state.revealActive && !state.revealPending && state.revealHoldSec == 0.f);
        state = {};
        state.revealPending = true;
        for (int frame = 0; frame < 12; ++frame) {
            const bool last = state.revealActive;
            StepDockRevealTimers(state, 0.016f, true, 0.15f, true, false, 1.f);
            reveals += state.revealActive && !last;
        }
        CHECK(state.revealActive && !state.revealPending);
        // Popup crossing / context menu lock must stay awake but not spin.
        for (int frame = 0; frame < 80; ++frame)
            StepDockRevealTimers(state, 0.016f, true, 0.15f, false, true, 0.f);
        CHECK(!StepDockRevealTimers(state, 0.016f, true, 0.15f, false, true, 0.f));
        CHECK(state.revealActive);
        for (int frame = 0; frame < 100; ++frame) {
            const bool last = state.revealActive;
            const bool tick = StepDockRevealTimers(state, 0.016f, true, 0.15f, false, false, 0.f);
            if (!state.revealActive && last) ++hides;
            if (frame > 55) CHECK(!tick && !state.revealActive);
        }
        // No stale dwell survives leaving auto-hide mode.
        state.revealPending = true;
        CHECK(!StepDockRevealTimers(state, 0.016f, false, 0.15f, true, false, 0.f));
        CHECK(!state.revealActive && !state.revealPending);
    }
    CHECK(reveals == 100 && hides == 100);
    std::printf("cycles=100 reveals=%d hides=%d\n", reveals, hides);
}

void FullscreenHints() {
    using namespace fullscreen_signals;
    const auto hwnd = [](UINT_PTR n) { return reinterpret_cast<HWND>(n); };
    const Target app{hwnd(1), reinterpret_cast<HMONITOR>(11), 54, 76};
    Target other = app;
    ++other.tid;
    int visits = 0;
    auto hasNone = [](HWND) { return false; };
    auto next = [&](HWND cur) { ++visits; return cur == hwnd(1) ? hwnd(2) : hwnd(1); };
    CHECK(desktop_layer::FindHost(hwnd(20), next, hasNone) == hwnd(20));
    CHECK(visits == 3);
    CHECK(desktop_layer::FindHost(nullptr, next, [&](HWND h) { return h == hwnd(2); }) == hwnd(2));
    visits = 0;
    CHECK(!desktop_layer::FindHost(nullptr, [&](HWND) { return hwnd(++visits); }, hasNone));
    CHECK(visits == 128);
    for (uint64_t now = 1000; now <= 100000; now += 1000) {
        Sampler sample;
        CHECK(!sample.Start(now));
        sample.Observe(app);
        CHECK(sample.Start(now));
        CHECK(!sample.Start(now + 1));
        sample.Observe(other);
        sample.Observe(app);
        CHECK(!sample.Current());
        sample.Complete(Hint::Game, now + 10);
        CHECK(sample.Read(now + 11) == Hint::None);
        CHECK(sample.Start(now + 12));
        sample.Complete(Hint::Presentation, now + 13);
        CHECK(!sample.Start(now + 14));
        CHECK(sample.Read(now + 15) == Hint::Presentation);
        CHECK(sample.Read(now + 12 + Sampler::kMaxAgeMs + 1) == Hint::None);
        CHECK(sample.Start(now + 1000));
        sample.Complete(Hint::Game, now + 1001 + Sampler::kMaxAgeMs);
        CHECK(sample.Read(now + 1002 + Sampler::kMaxAgeMs) == Hint::None);

        // 220ms timer, heavy reads at 0 and 1100ms. Only the skipped polls
        // may renew; no extra work when no foreground was previously eligible.
        Sampler hovered;
        hovered.Observe(app);
        CHECK(!hovered.Start(now, true));
        CHECK(hovered.Start(now));
        hovered.Complete(Hint::Presentation, now + 8);
        CHECK(!hovered.Start(now + 220, true));
        CHECK(hovered.Start(now + 440, true));
        hovered.Complete(Hint::Game, now + 445);
        CHECK(!hovered.Start(now + 880, true));
        CHECK(hovered.Read(now + 1100) == Hint::Game);
        CHECK(hovered.Read(now + 440 + Sampler::kMaxAgeMs + 1) == Hint::None);
        CHECK(hovered.Start(now + 1320));
        hovered.Observe(other);
        hovered.Complete(Hint::Game, now + 1330);
        CHECK(!hovered.Start(now + 1760, true));
        CHECK(hovered.Read(now + 1760) == Hint::None);
    }
}
}
int main() {
    FullscreenHints();
    for (auto edge : {DockOrientation::Bottom, DockOrientation::Top, DockOrientation::Right,
                      DockOrientation::Left})
        for (float dpi : {1.f, 1.25f, 1.5f, 1.75f, 2.f})
            for (auto pt : {POINT{0,0}, POINT{1920,1080}, POINT{3840,1080}, POINT{0,2160}})
                Edge(edge, dpi, pt.x, pt.y);
    std::printf("edge cases=80 failed boundary checks=%d\n", failures);
    RepeatedEvents();
    std::printf("DockRevealTests checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
