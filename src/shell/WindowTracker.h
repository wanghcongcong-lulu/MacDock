#pragma once

#include <array>
#include <atomic>
#include <string>
#include <vector>

#include "shell/ActivationPolicy.h"

struct TrackedWindow {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    std::wstring title;
    bool minimized = false;
    bool foreground = false;
    HMONITOR monitor = nullptr;  // Item 8: 记录窗口真实所在监视器（最小化窗从 rcNormalPosition 解析）
    activation_policy::WindowKey host{};
    // UWP only: remember the content window independently of the stable frame.
    // A detached frame with only its AUMID available uses host as the marker.
    activation_policy::WindowKey contentWindow{};
    // Per-window dispatch evidence; the group describes only its first window.
    std::wstring exePathLower;
    std::wstring aumidLower;
    bool IsCurrent() const;
};

struct TrackedApp {
    std::wstring key;                  // 聚合键（aumidLower 或 exePathLower）
    std::wstring displayName;          // 友好应用名
    std::wstring exePath;              // 原始 exe 路径
    std::wstring exePathLower;         // 小写 exe 路径
    std::wstring aumid;                // 原始 AUMID
    std::wstring aumidLower;           // 小写 AUMID
    std::wstring relaunchCommand;      // 窗口级 PKEY_AppUserModel_RelaunchCommand（Edge/Chrome PWA 精准启动指令）
    std::wstring relaunchIconResource; // 窗口级 PKEY_AppUserModel_RelaunchIconResource（Edge/Chrome PWA 原生 .ico 路径）
    bool isBrowserPwa = false;         // 是否为 Edge/Chrome 等独立网页应用（PWA）
    std::vector<TrackedWindow> windows;
    std::vector<DWORD> pids;

    bool HasForeground() const {
        for (const auto& w : windows) {
            if (w.foreground) return true;
        }
        return false;
    }

    HWND PrimaryHwnd() const { return windows.empty() ? nullptr : windows.front().hwnd; }
};

class WindowTracker {
public:
    WindowTracker() = default;
    WindowTracker(const WindowTracker&) = delete;
    WindowTracker& operator=(const WindowTracker&) = delete;
    ~WindowTracker();

    void Start(HWND notifyHwnd, UINT notifyMsg);
    void Stop();

    // 扫描当前系统顶层应用窗口并聚合为 TrackedApp 列表。
    void Refresh();

    const std::vector<TrackedApp>& Apps() const { return m_apps; }
    HWND ForegroundWindow() const;
    HWND LastMinimizedOrActiveWindow() const;
    std::wstring ForegroundAppName() const;
    HWND TakeLastMinimizedHwnd();
    HWND TakeWindowEvent(WPARAM kind, LPARAM ticket);
    void ScheduleRefresh(LPARAM ticket, UINT_PTR timer, UINT delay);

    // 线程退出且 OleUninitialize/CoUninitialize 前显式释放线程级 COM 缓存（IVirtualDesktopManager），杜绝退出期崩溃
    static void ReleaseThreadComCache();

private:
    static void CALLBACK WinEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                                      LONG idChild, DWORD eventThread, DWORD eventTime);
    void SignalDirty();
    void QueueWindowEvent(WPARAM kind, HWND hwnd);
    void CancelPendingMinimize(HWND hwnd);
    bool CanNotify() const;

    static WindowTracker* s_instance;

    HWND m_notifyHwnd = nullptr;
    UINT m_notifyMsg = 0;
    HWINEVENTHOOK m_hookSystem = nullptr;
    HWINEVENTHOOK m_hookObject = nullptr;
    HWINEVENTHOOK m_hookName = nullptr;
    HWINEVENTHOOK m_hookCloak = nullptr;
    std::atomic<bool> m_dirtyPosted{false};
    // WINEVENT_OUTOFCONTEXT runs on the installing message thread. Post an
    // opaque, single-use token, never a pointer or an unverified target HWND.
    struct PendingEvent {
        UINT_PTR ticket = 0;
        WPARAM kind = 0;
        TrackedWindow target{};
    };
    std::array<PendingEvent, 32> m_pending{};
    UINT_PTR m_lastMinimizeTicket = 0;
    UINT_PTR m_dirtyTicket = 0;
    ULONGLONG m_registeredMs = 0;
    uint64_t m_scanSerial = 0;
    TrackedWindow m_foreground{};
    TrackedWindow m_lastTrackedActive{};
    std::vector<TrackedApp> m_apps;
};
