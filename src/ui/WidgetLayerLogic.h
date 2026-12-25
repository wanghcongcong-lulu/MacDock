#pragma once

#include <windows.h>

namespace widget_layer {

struct Anchor {
    HWND after;
    bool move;
};

enum class Kind { App, Desktop, Companion, Topmost };

// A hidden, minimized or tool window can become visible without changing Z-order.
// Walk *from the desktop* only to the first app. Do not poll foreign DWM state.
template <typename Adjacent, typename Classify>
Anchor Locate(HWND self, HWND desktop, Adjacent adjacent, Classify classify) {
    constexpr int kWalkLimit = 1024;
    if (desktop && desktop != self) {
        bool insideBand = false;
        HWND cur = desktop;
        for (int step = 0; step < kWalkLimit; ++step) {
            const HWND up = adjacent(cur, GW_HWNDPREV);
            if (!up) return {HWND_TOP, !insideBand};  // confirmed top of the ordinary band
            if (up == cur || up == desktop) break;
            cur = up;
            if (cur == self) {
                insideBand = true;
                continue;
            }
            switch (classify(cur)) {
                case Kind::App: return {cur, !insideBand};
                case Kind::Topmost: return {HWND_TOP, !insideBand};
                case Kind::Desktop: insideBand = false; break;  // e.g. another wallpaper WorkerW
                case Kind::Companion: break;
            }
        }
    }

    // Explorer is rebuilding its HWNDs or the list changed under us. Never
    // promote here. Do not shuffle fellow widgets to the bottom every tick.
    HWND cur = self;
    for (int step = 0; step < kWalkLimit; ++step) {
        const HWND down = adjacent(cur, GW_HWNDNEXT);
        if (!down || down == cur || down == self) break;
        if (classify(down) == Kind::App) return {HWND_BOTTOM, true};
        cur = down;
    }
    return {HWND_BOTTOM, false};
}

}  // namespace widget_layer
