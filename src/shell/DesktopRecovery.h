#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>

// Shared between MacDock and its *own* crash helper. Only the main UI thread
// changes the journal. No user paths, profile information, or configuration.
namespace desktop_recovery {
struct Window {
    uint64_t handle{};
    DWORD pid{}, tid{};
    HWND Get() const { return reinterpret_cast<HWND>(static_cast<uintptr_t>(handle)); }
    explicit operator bool() const { return handle && pid && tid; }
    static Window Of(HWND h) {
        Window key{static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h))};
        if (h) key.tid = GetWindowThreadProcessId(h, &key.pid);
        return key;
    }
    bool operator==(const Window&) const = default;
    bool Current() const { return *this && *this == Of(Get()); }
};

struct WorkArea {
    bool owned{};
    RECT monitor{}, original{}, applied{};
    bool pending{};
    RECT previous{}; // last verified area while a new SPI write is in flight
};
struct State {
    // Include secondary trays, plus any Windows 10 edge windows actually hidden.
    std::array<Window, 260> hidden{};
    bool autoHideOwned{};
    WorkArea area{};
};
struct Channel {
    volatile LONG slot;
    State copies[2];
};
// The helper reads only after the parent is signalled. A parent which dies
// midway through copying leaves a complete previous snapshot in the other slot.
inline State SnapshotAfterExit(const Channel& channel) {
    const LONG current = channel.slot;
    MemoryBarrier();
    return current == 0 || current == 1 ? channel.copies[current] : State{};
}
inline State state{};
inline Channel* output = nullptr;
inline SRWLOCK lock = SRWLOCK_INIT;
struct Guard {
    // A crash handler can re-enter on the faulting thread. Never block there.
    bool acquired = TryAcquireSRWLockExclusive(&lock) != FALSE;
    ~Guard() { if (acquired) ReleaseSRWLockExclusive(&lock); }
    explicit operator bool() const { return acquired; }
};
inline void PublishLocked() {
    if (!output) return;
    const LONG next = output->slot == 1 ? 0 : 1;
    output->copies[next] = state;
    MemoryBarrier();
    InterlockedExchange(&output->slot, next);
}
inline void Connect(Channel* channel) {
    // Only normal initialization/teardown enters here; the critical section
    // consists solely of in-process POD assignments, never an OS callback.
    AcquireSRWLockExclusive(&lock);
    output = channel;
    PublishLocked();
    ReleaseSRWLockExclusive(&lock);
}
inline State Snapshot() {
    Guard g;
    return g ? state : State{};
}
enum class Claim { Failed, Existing, New };
inline Claim ClaimVisibleWindow(const Window& key) {
    if (!key) return Claim::Failed;
    Guard g;
    if (!g) return Claim::Failed;
    Window* available = nullptr;
    for (auto& item : state.hidden) {
        if (item == key) return Claim::Existing;
        if (item.handle == key.handle) { available = &item; break; }
        if (!item && !available) available = &item;
    }
    if (!available) return Claim::Failed;  // never hide an untracked HWND
    *available = key;
    PublishLocked();
    return Claim::New;
}
inline void ForgetWindow(const Window& key) {
    if (!key) return;
    Guard g;
    if (!g) return;
    for (auto& item : state.hidden) {
        if (item == key) {
            item = {};
            PublishLocked();
            return;
        }
    }
}
inline void OwnAutoHide(bool changedFromOff) {
    Guard g;
    if (!g || state.autoHideOwned == changedFromOff) return;
    state.autoHideOwned = changedFromOff;
    PublishLocked();
}
inline bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.right == b.right && a.top == b.top && a.bottom == b.bottom;
}
inline bool ValidRect(const RECT& m, const RECT& r) {
    return r.right > r.left && r.bottom > r.top && r.left >= m.left && r.top >= m.top &&
           r.right <= m.right && r.bottom <= m.bottom;
}
inline bool PrimaryInfo(MONITORINFO& mi) {
    mi.cbSize = sizeof(mi);
    const HMONITOR primary = MonitorFromPoint(POINT{0,0}, MONITOR_DEFAULTTOPRIMARY);
    return primary && GetMonitorInfoW(primary, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY) != 0 &&
           ValidRect(mi.rcMonitor, mi.rcWork);
}
inline bool Matches(const WorkArea& a,const WorkArea& b) {
    return a.owned==b.owned && a.pending==b.pending && SameRect(a.monitor,b.monitor) &&
           SameRect(a.original,b.original) && SameRect(a.applied,b.applied) &&
           SameRect(a.previous,b.previous);
}
inline void ForgetArea(const WorkArea& expected) {
    Guard g;
    if (g && Matches(state.area,expected)) {
        state.area={};
        PublishLocked();
    }
}
inline bool OwnsArea(const WorkArea& area,const MONITORINFO& mi) {
    return area.owned && SameRect(mi.rcMonitor,area.monitor) &&
        (SameRect(mi.rcWork,area.applied) || (area.pending && SameRect(mi.rcWork,area.previous)));
}
inline bool SetPrimaryArea(const RECT& desired) {
    MONITORINFO mi{};
    if (!PrimaryInfo(mi) || !ValidRect(mi.rcMonitor,desired)) return false;
    if (SameRect(mi.rcWork,desired)) return true;

    // Arm the crash helper before a synchronous shell call, not after it.
    // If this process exits during the call, either the previous rectangle or
    // the requested one is still traceable to the same original reservation.
    WorkArea previous{},claim{};
    {
        Guard g;
        if (!g || state.area.pending) return false;
        previous=state.area;
        const RECT original=OwnsArea(previous,mi)?previous.original:mi.rcWork;
        claim={true,mi.rcMonitor,original,desired,true,mi.rcWork};
        state.area=claim;
        PublishLocked();
    }
    RECT target=desired;
    const bool committed=SystemParametersInfoW(SPI_SETWORKAREA,0,&target,0)!=FALSE;
    {
        Guard g;
        if (g && Matches(state.area,claim)) {
            if (!committed) state.area=previous;
            else if (SameRect(claim.original,desired)) state.area={};
            else state.area={true,mi.rcMonitor,claim.original,desired};
            PublishLocked();
        }
    }
    return committed;
}
inline bool RestoreArea(const WorkArea& area) {
    if (!area.owned || !ValidRect(area.monitor,area.original)) return false;
    MONITORINFO mi{};
    // Another shell, appbar or display change owns any different work area.
    if (!PrimaryInfo(mi) || !OwnsArea(area,mi)) return false;
    RECT target=area.original;
    if (!SameRect(mi.rcWork,target) && !SystemParametersInfoW(SPI_SETWORKAREA,0,&target,0)) return false;
    ForgetArea(area);
    SendNotifyMessageW(HWND_BROADCAST,WM_SETTINGCHANGE,SPI_SETWORKAREA,0);
    return true;
}
inline bool IsTrayClass(HWND h, bool edge) {
    wchar_t cls[64]{};
    if (!GetClassNameW(h, cls, ARRAYSIZE(cls))) return false;
    if (edge && wcscmp(cls, L"EdgeUiInputTopWndClass") == 0) return true;
    return wcscmp(cls,L"Shell_TrayWnd") == 0 || wcscmp(cls,L"Shell_SecondaryTrayWnd") == 0;
}
inline bool RestoreWindow(const Window& key) {
    if (!key.Current() || !IsTrayClass(key.Get(), true)) return true;  // obsolete or reused
    const BOOL requested = ShowWindowAsync(key.Get(), SW_SHOWNA);
    if (!key.Current()) return true;
    const BOOL positioned = SetWindowPos(key.Get(), nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW |
        SWP_ASYNCWINDOWPOS | SWP_NOZORDER | SWP_NOOWNERZORDER);
    return requested || positioned;
}
inline bool RestoreOwnedWindows() {
    const auto snapshot=Snapshot();
    bool done=true;
    for (const auto& key:snapshot.hidden) {
        if (!key) continue;
        if (RestoreWindow(key)) ForgetWindow(key);
        else done=false;
    }
    return done;
}
}  // namespace desktop_recovery
