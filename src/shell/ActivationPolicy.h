#pragma once

#include <cstdint>

// Policy is deliberately independent from HWND APIs: tests do not need input,
// foreground ownership, a particular desktop or a particular integrity level.
namespace activation_policy {
struct WindowKey {
    uintptr_t hwnd = 0;
    uint32_t pid = 0;  // Actual top-level host, not a UWP content process.
    uint32_t tid = 0;
    uint32_t epoch = 0;
    explicit operator bool() const { return hwnd && pid && tid; }
};

inline bool Same(WindowKey a, WindowKey b) {
    return a && a.hwnd == b.hwnd && a.pid == b.pid && a.tid == b.tid && a.epoch == b.epoch;
}

inline bool OwnsFocus(WindowKey target, WindowKey foreground, WindowKey rootOwner) {
    return Same(target, foreground) ||
           (foreground && foreground.pid == target.pid && Same(target, rootOwner));
}

inline bool CanCollapse(WindowKey target, WindowKey foreground, WindowKey rootOwner, bool iconic) {
    return !iconic && OwnsFocus(target, foreground, rootOwner);
}

struct Intent {
    uint64_t serial = 0;
    uint32_t lastInput = 0;
    bool validInput = false;
    WindowKey foreground;
};

inline bool Fresh(const Intent& intent, uint64_t serial, uint32_t lastInput, bool validInput) {
    return intent.serial == serial && validInput && intent.validInput && intent.lastInput == lastInput;
}

enum class Receipt { Waiting, Confirmed, Failed, Superseded };

inline Receipt Observe(bool currentRequest, bool validWindow, bool hiddenOrIconic, bool hasFocus,
                       bool deadlineReached) {
    if (!currentRequest) return Receipt::Superseded;
    if (!validWindow) return Receipt::Failed;
    if (!hiddenOrIconic && hasFocus) return Receipt::Confirmed;
    return deadlineReached ? Receipt::Failed : Receipt::Waiting;
}

inline bool WatchNewWindow(bool hasIdentity, bool explorer, bool browser, bool moving) {
    return (moving && explorer) || (hasIdentity && (moving || browser));
}
}  // namespace activation_policy
