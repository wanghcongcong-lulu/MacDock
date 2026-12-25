#include "pch.h"

#include "core/Log.h"
#include "shell/TaskbarController.h"
#include "shell/TaskbarSnapshot.h"
#include "shell/DesktopRecovery.h"
#include "shell/TrayBridge.h"
#include "shell/WorkAreaLogic.h"

namespace {

constexpr wchar_t kGuardClass[] = L"MacDockTaskbarGuard";

std::atomic<bool> g_taskbarHidden{false};
std::atomic<bool> g_restorePending{false};
std::atomic<bool> g_savedAutoHideValid{false};
std::atomic<bool> g_autoHideApplied{false};
std::atomic<bool> g_autoHideOwned{false};
std::atomic<UINT> g_savedAutoHideState{0};
std::atomic<bool> g_loggedUipiDeny{false};

bool IsSystemTaskbarClass(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return false;
    return wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

bool IsWindows10OrOlder() {
    static const bool s_isWin10 = []() -> bool {
        struct RtlOsVersionInfoExW {
            ULONG dwOSVersionInfoSize;
            ULONG dwMajorVersion;
            ULONG dwMinorVersion;
            ULONG dwBuildNumber;
            ULONG dwPlatformId;
            WCHAR szCSDVersion[128];
        };
        using FnRtlGetVersion = LONG(WINAPI*)(RtlOsVersionInfoExW*);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        auto fn = ntdll ? reinterpret_cast<FnRtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
        RtlOsVersionInfoExW osvi{};
        osvi.dwOSVersionInfoSize = sizeof(osvi);
        if (fn && fn(&osvi) == 0) {
            return osvi.dwMajorVersion < 10 || (osvi.dwMajorVersion == 10 && osvi.dwBuildNumber < 22000);
        }
        return false;
    }();
    return s_isWin10;
}

int QueryMonitorGuardThicknessPx(HMONITOR mon) {
    // Win11 XAML 任务栏自动隐藏唤醒仅探测底边 1px；
    // Win10 / Win10 IoT Enterprise LTSC 传统 CTray 的 ABS_AUTOHIDE 唤醒热区为 2 * SM_CYBORDER（2~4px），
    // 1px 防护条会被鼠标穿透触发原生任务栏弹出（BUG-15 4.0.6 回归根因 ①）！
    if (!IsWindows10OrOlder()) return 1;
    UINT dpiX = 96, dpiY = 96;
    if (!mon || FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) || dpiX == 0) {
        dpiX = 96;
    }
    const float scale = static_cast<float>(dpiX) / 96.0f;
    return std::max(2, static_cast<int>(std::ceil(2.0f * scale)));
}

void SuppressSingleTaskbar(HWND hwnd, bool edge = false) {
    if (!IsWindowVisible(hwnd) || !desktop_recovery::IsTrayClass(hwnd, edge)) return;
    const auto identity = desktop_recovery::Window::Of(hwnd);
    const auto claim = desktop_recovery::ClaimVisibleWindow(identity);
    if (claim == desktop_recovery::Claim::Failed) return;
    // Async only. Never modify the region, enabled state or Z order of a
    // foreign shell window. Record intent before the first OS request.
    SetLastError(0);
    const BOOL hidePosted = identity.Current() && ShowWindowAsync(hwnd, SW_HIDE);
    const DWORD hideErr = hidePosted ? ERROR_SUCCESS : GetLastError();
    if (!hidePosted && hideErr == ERROR_ACCESS_DENIED && !g_loggedUipiDeny.exchange(true)) {
        LOG(L"TaskbarController: Explorer rejected hide request (err=5)");
    }
    BOOL positioned = FALSE;
    if (!edge && (hidePosted || hideErr != ERROR_ACCESS_DENIED) && identity.Current()) {
        positioned = SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                                   SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
    }
    if (!hidePosted && !positioned && claim == desktop_recovery::Claim::New) {
        desktop_recovery::ForgetWindow(identity);
    }
}

void SetExplorerAutoHideState(bool enableAutoHide) {
    if (!enableAutoHide && !g_savedAutoHideValid.load()) return;
    const auto shell = AppBarExplorer::Current();
    if (!shell.Ready()) return;
    const HWND primary = shell.hwnd;

    // Shell calls may reenter the host. Never publish an uninitialized snapshot.
    static std::atomic_flag busy{};
    if (busy.test_and_set()) return;
    struct ReleaseFlag {
        std::atomic_flag& flag;
        ~ReleaseFlag() { flag.clear(); }
    } unlock{busy};
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = primary;
    const UINT current = static_cast<UINT>(SHAppBarMessage(ABM_GETSTATE, &abd));
    if (enableAutoHide != g_taskbarHidden.load() || !shell.Ready() ||
        !IsSystemTaskbarClass(primary)) return;
    if (enableAutoHide) {
        if (!g_savedAutoHideValid.load()) {
            g_savedAutoHideState.store(current);
            g_savedAutoHideValid.store(true);
        }
        if ((current & ABS_AUTOHIDE) == 0) {
            abd.lParam = current | ABS_AUTOHIDE;
            const bool newlyOwned = !g_autoHideOwned.load() && !(g_savedAutoHideState.load() & ABS_AUTOHIDE);
            if (newlyOwned) desktop_recovery::OwnAutoHide(true);
            if (!SHAppBarMessage(ABM_SETSTATE, &abd)) {
                if (newlyOwned) desktop_recovery::OwnAutoHide(false);
                g_autoHideApplied.store(false);
                return;
            }
            g_autoHideOwned.store(true);
        }
        g_autoHideApplied.store(shell.Ready());
    } else {
        // Restore only the flag this instance changed. Other settings may have
        // independently changed since startup, and must not be overwritten.
        const UINT restore = (current & ~static_cast<UINT>(ABS_AUTOHIDE)) |
                             (g_savedAutoHideState.load() & ABS_AUTOHIDE);
        const bool change = current != restore && g_autoHideOwned.load();
        if (change) {
            abd.lParam = restore;
            if (!SHAppBarMessage(ABM_SETSTATE, &abd) || !shell.Ready()) return;
        }
        g_autoHideOwned.store(false);
        desktop_recovery::OwnAutoHide(false);
        g_autoHideApplied.store(false);
        g_savedAutoHideValid.store(false);
    }
}

void SetAllTaskbarWindowsVisible(bool visible) {
    const bool wasHidden = g_taskbarHidden.exchange(!visible);
    if (visible && !wasHidden && !g_savedAutoHideValid.load() && !g_restorePending.load()) return;
    SetExplorerAutoHideState(!visible);
    if (visible == g_taskbarHidden.load()) {
        // Complete the latest transition once if SHAppBarMessage reentered RestoreAll/Apply.
        SetExplorerAutoHideState(g_taskbarHidden.load());
        return;
    }
    if (visible) {
        g_restorePending.store(!desktop_recovery::RestoreOwnedWindows());
        return;
    }
    if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr)) SuppressSingleTaskbar(primary);
    taskbar_snapshot::ForEach(L"Shell_SecondaryTrayWnd", [](HWND hwnd){ SuppressSingleTaskbar(hwnd); });
}

}  // namespace

TaskbarController::~TaskbarController() {
    RestoreAll();
    DestroyAllGuardWindows();
}

void TaskbarController::EmergencyRestoreTaskbar() {
    SetAllTaskbarWindowsVisible(true);
}

void TaskbarController::RestoreSystemTaskbarPermanent() {
    m_tempTaskbarVisible = false;
    RestoreAll();
    SetAllTaskbarWindowsVisible(true);
}

bool TaskbarController::IsGlobalTaskbarSuppressed() {
    return g_taskbarHidden.load(std::memory_order_acquire);
}

void TaskbarController::SuppressTaskbarsIfHidden() {
    if (!g_taskbarHidden.load(std::memory_order_acquire)) return;
    if (TrayBridge::IsExplorerTrayProxyActive()) return;
    if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        if (IsWindowVisible(primary)) {
            SuppressSingleTaskbar(primary);
        }
    }
    taskbar_snapshot::ForEach(L"Shell_SecondaryTrayWnd", [](HWND hwnd) {
        if (IsWindowVisible(hwnd)) SuppressSingleTaskbar(hwnd);
    });
}

void TaskbarController::EnsureGuardClassRegistered() {
    if (m_guardClassRegistered || !m_hInst) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = m_hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &TaskbarController::GuardWndProc;
    wc.lpszClassName = kGuardClass;
    RegisterClassExW(&wc);
    m_guardClassRegistered = true;
}

HWND TaskbarController::CreateSingleGuardWindow() {
    EnsureGuardClassRegistered();
    if (!m_hInst) return nullptr;
    // 关键兼容性修复：无 DComp 视觉树的隐形防唤起边缘窗口必须采用 WS_EX_LAYERED (alpha=1)，
    // 禁止使用空 WS_EX_NOREDIRECTIONBITMAP，彻底消除 Intel Arc / 双显卡 MPO 翻转闪屏！
    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kGuardClass, L"MacDockTaskbarGuard", WS_POPUP, 0, 0, 100, 1, nullptr, nullptr, m_hInst, this);
    if (hwnd) {
        SetLayeredWindowAttributes(hwnd, 0, 1, LWA_ALPHA);
    }
    return hwnd;
}

void TaskbarController::DestroyAllGuardWindows() {
    for (auto& g : m_guardWindows) {
        if (g.hwnd && IsWindow(g.hwnd)) {
            DestroyWindow(g.hwnd);
        }
        g.hwnd = nullptr;
    }
    m_guardWindows.clear();
}

void TaskbarController::Initialize(HINSTANCE hInst, HWND dockInputHwnd) {
    m_hInst = hInst;
    m_dockInputHwnd = dockInputHwnd;
    if (!hInst) return;
    EnsureGuardClassRegistered();
}

void TaskbarController::PrepareHiddenStartup() {
    // The dock's HWNDs and compositor are valid at this point. Prime only the
    // asynchronous hide request; do not query or mutate Explorer policy here.
    if (m_hiddenByUs || m_mode != TaskbarMode::Keep || m_tempTaskbarVisible) return;
    ++m_modeEpoch;
    m_mode = TaskbarMode::Hide;
    m_reserveWorkArea = false;
    m_hiddenByUs = true;
    g_taskbarHidden.store(true);
    InstallWatchdog();
    SuppressTaskbarsIfHidden();
}

void TaskbarController::Apply(TaskbarMode mode, bool reserveWorkArea, HWND ownerHwnd, HMONITOR monitor,
                              int reserveExtentPx, UINT edge, int menuReservePx, UINT menuEdge) {
    const auto epoch = ++m_modeEpoch;
    const bool changedOwner = m_ownerHwnd && m_ownerHwnd != ownerHwnd;
    if (changedOwner || m_monitor != monitor || m_edge != edge || m_mode != mode ||
        m_menuReservePx != menuReservePx || m_menuEdge != menuEdge) {
        m_lastAppBarRequest = {};
        m_lastAppBarRect = {};
    }
    m_ownerHwnd = ownerHwnd;
    m_monitor = monitor;
    m_reserveExtentPx = std::max(32, reserveExtentPx);
    m_menuReservePx = std::max(0, menuReservePx);
    m_menuEdge = menuEdge;
    m_edge = edge;

    const bool wantHideSystemTaskbar = (mode == TaskbarMode::Hide);
    m_mode = mode;
    m_reserveWorkArea = reserveWorkArea;
    const bool wantAppBar = WantsAppBar();

    if (!wantAppBar) m_pendingAppBarReregister = false;
    if (!wantAppBar && m_appBarRegistered) {
        UnregisterAppBar();
        if (epoch != m_modeEpoch) return;
    }
    if (!wantHideSystemTaskbar) {
        m_tempTaskbarVisible = false;
        ReleaseManualArea();
        if (epoch != m_modeEpoch) return;
        if (m_hiddenByUs) {
            UninstallWatchdog();
            SetSystemTaskbarsVisible(true);
            if (epoch != m_modeEpoch) return;
        }
    }

    if (wantHideSystemTaskbar) {
        if (!m_tempTaskbarVisible) {
            if (!m_hiddenByUs || !g_autoHideApplied.load()) {
                SetSystemTaskbarsVisible(false);
            }
            if (epoch != m_modeEpoch) return;
            InstallWatchdog();
        }
    } else {
        UninstallWatchdog();
    }

    if (wantAppBar) {
        if (!m_fullscreenPaused) {
            RegisterAppBar();
        } else {
            // BUG-1 修复：全屏游戏期间收到 WM_DISPLAYCHANGE / 配置重算时标记待重注册，退出全屏立即按新分辨率恢复工作区！
            m_pendingAppBarReregister = true;
        }
    } else if (!m_appBarRegistered && m_hiddenByUs && m_monitor && !m_fullscreenPaused) {
        // 未预留 Dock 但顶部菜单栏可能仍需预留（或释放）工作区
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(m_monitor, &mi)) {
            if ((mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
                const RECT workRc =
                    workarea_logic::ComputeDesiredWorkArea(mi.rcMonitor, false, m_edge, 0, m_menuReservePx, m_menuEdge);
                if (!EqualRect(&workRc, &mi.rcWork)) {
                    if (SyncWorkAreaAsync(workRc)) RefitMaximizedWindowsToWorkArea(m_monitor);
                }
            } else if (m_manualArea) {
                ReleaseManualArea();
                if (HMONITOR primaryMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                    RefitMaximizedWindowsToWorkArea(primaryMon);
                }
            }
        }
    }

    UpdateEdgeGuard();
}

void TaskbarController::EnforceHidden() {
    if (m_pendingManualSync && !m_inAreaUpdate && !m_inAppBarUpdate && !m_fullscreenPaused) {
        m_pendingManualSync = false;
        if (m_mode == TaskbarMode::Hide)
            Apply(m_mode, m_reserveWorkArea, m_ownerHwnd, m_monitor, m_reserveExtentPx,
                  m_edge, m_menuReservePx, m_menuEdge);
    } else if (m_pendingAppBarReregister && !m_inAppBarUpdate) {
        if (!WantsAppBar()) UnregisterAppBar();
        else if (!m_fullscreenPaused) RegisterAppBar();
    }
    if (!m_hiddenByUs || m_tempTaskbarVisible) {
        if (!g_taskbarHidden.load() && (g_savedAutoHideValid.load() || g_restorePending.load()))
            SetAllTaskbarWindowsVisible(true);
        if (m_mode!=TaskbarMode::Hide && m_manualArea) ReleaseManualArea();
        return;
    }
    if (TrayBridge::IsExplorerTrayProxyActive() || (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) return;
    if (!g_autoHideApplied.load()) SetExplorerAutoHideState(true);
    SuppressTaskbarsIfHidden();
    UpdateEdgeGuard();
}

void TaskbarController::SetFullscreenPaused(bool fullscreen) {
    if (m_fullscreenPaused == fullscreen) return;
    m_fullscreenPaused = fullscreen;
    // UX-03：全屏视频/游戏本身铺满物理屏 rcMonitor（不受 rcWork 限制）；
    // 进出全屏时仅控制底部防唤起 EdgeGuard，严禁注销/重建 AppBar 或改动 SPI_SETWORKAREA 导致桌面图标反复重排！
    // 但若在全屏期间发生过 Explorer 重启（TaskbarCreated），退出全屏时必须立刻补注册 AppBar！
    if (!m_fullscreenPaused && m_pendingAppBarReregister) {
        if (WantsAppBar()) RegisterAppBar();
        else UnregisterAppBar();
    }
    UpdateEdgeGuard();
}

void TaskbarController::SetSystemTaskbarTemporaryVisible(bool visible) {
    const auto epoch = ++m_modeEpoch;
    m_tempTaskbarVisible = visible;
    if (visible) {
        UninstallWatchdog();
        SetSystemTaskbarsVisible(true);
    } else if (m_mode == TaskbarMode::Hide) {
        SetSystemTaskbarsVisible(false);
        if (epoch != m_modeEpoch) return;
        InstallWatchdog();
    }
    UpdateEdgeGuard();
}

void TaskbarController::RestoreAll() {
    const auto epoch = ++m_modeEpoch;
    UninstallWatchdog();
    m_tempTaskbarVisible = false;
    m_pendingAppBarReregister = false;
    m_pendingManualSync = false;
    const bool wasHidden = m_hiddenByUs || g_taskbarHidden.load(std::memory_order_acquire);
    m_mode = TaskbarMode::Keep;
    m_reserveWorkArea = false;
    if (m_appBarRegistered) UnregisterAppBar();
    if (epoch != m_modeEpoch) return;
    ReleaseManualArea();
    if (epoch != m_modeEpoch) return;
    if (wasHidden || g_savedAutoHideValid.load() || g_restorePending.load()) SetSystemTaskbarsVisible(true);
    if (epoch != m_modeEpoch) return;
    if (wasHidden) {
        if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            PostMessageW(primary, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
        }
    }
    UpdateEdgeGuard();
}

void TaskbarController::CheckAppBarHost() {
    if (!m_appBarRegistered || m_inAppBarUpdate || m_fullscreenPaused) return;
    const auto shell = AppBarExplorer::Current();
    if (shell.hwnd && shell != m_registeredExplorer) HandleTaskbarCreated();
}

void TaskbarController::HandleTaskbarCreated() {
    InvalidateExplorerRegistration();
    ReapplyExplorerRegistration();
}

void TaskbarController::InvalidateExplorerRegistration() {
    ++m_shellGeneration;
    // Invalidate placement even if the HWND was recycled. Preserve only
    // the previous successful NEW receipt for one late-broadcast recovery.
    m_appBarRegistered = false;
    m_lastAppBarRequest = {};
    m_lastAppBarRect = {};
    m_lastAppBarCallbackMs = 0;
    m_pendingAppBarReregister = WantsAppBar();
}

void TaskbarController::ReapplyExplorerRegistration() {
    const auto epoch = m_modeEpoch;
    LOG(L"TaskbarController: Explorer restarted, reapplying mode %d (reserve=%d, tempVis=%d, fs=%d)",
        static_cast<int>(m_mode), m_reserveWorkArea ? 1 : 0, m_tempTaskbarVisible ? 1 : 0,
        m_fullscreenPaused ? 1 : 0);
    if (m_mode == TaskbarMode::Hide && !m_tempTaskbarVisible) {
        SetSystemTaskbarsVisible(false);
        if (epoch != m_modeEpoch) return;
        InstallWatchdog();
    }
    if (WantsAppBar() && !m_fullscreenPaused) RegisterAppBar();
    UpdateEdgeGuard();
}

void TaskbarController::HandleAppBarCallback(WPARAM wParam, LPARAM) {
    if (wParam != ABN_POSCHANGED) return;
    const uint64_t nowMs = GetTickCount64();
    if (!workarea_logic::ShouldProcessAppBarPosChanged(m_appBarRegistered, m_inAppBarUpdate,
                                                       m_fullscreenPaused, nowMs, m_lastAppBarCallbackMs)) {
        return;
    }
    m_lastAppBarCallbackMs = nowMs;
    RegisterAppBar(true);
}

void TaskbarController::SetSystemTaskbarsVisible(bool visible) {
    m_hiddenByUs = !visible;
    SetAllTaskbarWindowsVisible(visible);
}

void TaskbarController::InstallWatchdog() {
    if (m_watchdogHook) return;
    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    m_watchdogHook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
                                     &TaskbarController::TaskbarWatchdogProc, 0, 0, flags);
}

void TaskbarController::UninstallWatchdog() {
    if (m_watchdogHook) {
        UnhookWinEvent(m_watchdogHook);
        m_watchdogHook = nullptr;
    }
}

void CALLBACK TaskbarController::TaskbarWatchdogProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                                                     LONG idChild, DWORD, DWORD) {
    if (!g_taskbarHidden.load() || !hwnd) return;
    if (TrayBridge::IsExplorerTrayProxyActive()) return;
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    if (event != EVENT_OBJECT_SHOW) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (IsWindowVisible(hwnd) && IsSystemTaskbarClass(hwnd)) {
        SuppressSingleTaskbar(hwnd);
    }
}

LRESULT CALLBACK TaskbarController::GuardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_MOUSEMOVE) {
        // 关键修复：防止主屏 3px 防任务栏唤起条静默吞噬底边鼠标移动导致自动隐藏 Dock 无法唤出！
        // 继续拦截原生 Windows 任务栏的同时，即时向 m_dockInputHwnd 转发底边触碰唤醒信号！
        auto* self = reinterpret_cast<TaskbarController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && self->m_dockInputHwnd && IsWindow(self->m_dockInputHwnd)) {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &pt);
            PostMessageW(self->m_dockInputHwnd, EdgeGuardHoverMessage(), static_cast<WPARAM>(pt.x),
                         static_cast<LPARAM>(pt.y));
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_CONTEXTMENU) {
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TaskbarController::RefreshEdgeGuardOrder() {
    for (auto& g : m_guardWindows) {
        g.lastAfter = nullptr;
    }
    UpdateEdgeGuard();
}

void TaskbarController::UpdateEdgeGuard() {
    if (!m_hInst) return;
    if (!m_hiddenByUs || m_fullscreenPaused || m_tempTaskbarVisible) {
        for (auto& g : m_guardWindows) {
            if (g.hwnd && IsWindow(g.hwnd) && g.lastVisible) {
                ShowWindow(g.hwnd, SW_HIDE);
                g.lastVisible = false;
            }
        }
        return;
    }

    // 多屏全覆盖：为所有已连接显示器（含全部副屏）分别维护底边 1px 防原生任务栏唤起条！
    struct MonRect {
        HMONITOR mon = nullptr;
        RECT rc{};
    };
    std::vector<MonRect> monitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hMon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* out = reinterpret_cast<std::vector<MonRect>*>(lp);
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(hMon, &mi)) {
                out->push_back(MonRect{hMon, mi.rcMonitor});
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&monitors));

    if (monitors.empty()) {
        HMONITOR fallback = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{sizeof(mi)};
        if (fallback && GetMonitorInfoW(fallback, &mi)) {
            monitors.push_back(MonRect{fallback, mi.rcMonitor});
        }
    }

    // 移除已断开显示器对应的冗余防唤起窗
    for (auto it = m_guardWindows.begin(); it != m_guardWindows.end();) {
        const bool stillPresent = std::any_of(monitors.begin(), monitors.end(),
                                              [&](const MonRect& mr) { return mr.mon == it->monitor; });
        if (!stillPresent || !it->hwnd || !IsWindow(it->hwnd)) {
            if (it->hwnd && IsWindow(it->hwnd)) DestroyWindow(it->hwnd);
            it = m_guardWindows.erase(it);
        } else {
            ++it;
        }
    }

    const HMONITOR dockMon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);

    // Win10 LTSC 同步压制 EdgeUiInputTopWndClass 边缘热区窗，防止其抢在防唤起条上方唤醒原生任务栏
    if (IsWindows10OrOlder()) {
        taskbar_snapshot::ForEach(L"EdgeUiInputTopWndClass", [](HWND edgeWnd) {
            SuppressSingleTaskbar(edgeWnd, true);
        });
    }

    for (const auto& mr : monitors) {
        auto it = std::find_if(m_guardWindows.begin(), m_guardWindows.end(),
                               [&](const GuardWindow& g) { return g.monitor == mr.mon; });
        if (it == m_guardWindows.end()) {
            HWND hwnd = CreateSingleGuardWindow();
            if (!hwnd) continue;
            GuardWindow gw;
            gw.hwnd = hwnd;
            gw.monitor = mr.mon;
            m_guardWindows.push_back(gw);
            it = std::prev(m_guardWindows.end());
        }

        const int guardHeight = QueryMonitorGuardThicknessPx(mr.mon);
        const int width = std::max(320, static_cast<int>(mr.rc.right - mr.rc.left));
        const RECT nextRc{mr.rc.left, mr.rc.bottom - guardHeight, mr.rc.left + width, mr.rc.bottom};
        const HWND insertAfter =
            (mr.mon == dockMon && m_dockInputHwnd && IsWindow(m_dockInputHwnd)) ? m_dockInputHwnd : HWND_TOPMOST;

        // 脏检查：如果防唤起条矩形与层级未变化，跳过 SetWindowPos，杜绝 260ms 周期性 DWM MPO 闪烁！
        if (it->lastVisible && EqualRect(&nextRc, &it->lastRect) && insertAfter == it->lastAfter) {
            continue;
        }

        it->lastRect = nextRc;
        it->lastAfter = insertAfter;
        it->lastVisible = true;
        SetWindowPos(it->hwnd, insertAfter, nextRc.left, nextRc.top, width, guardHeight,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

bool TaskbarController::SyncWorkAreaAsync(const RECT& desired) {
    if (m_inAreaUpdate) {
        m_pendingManualSync = true;
        return false;
    }
    MONITORINFO mi{};
    if (!desktop_recovery::PrimaryInfo(mi)) return false;
    const auto area=desktop_recovery::Snapshot().area;
    const RECT base=desktop_recovery::OwnsArea(area,mi) ? area.original : mi.rcWork;
    // Never expand over another appbar's reservation. Explorer normally
    // releases its own edge after accepting the auto-hide flag.
    const RECT target{std::max(base.left,desired.left),std::max(base.top,desired.top),
                      std::min(base.right,desired.right),std::min(base.bottom,desired.bottom)};
    if (desktop_recovery::SameRect(target,mi.rcWork)) return false;

    // SPI and WM_SETTINGCHANGE may reenter Apply/RestoreAll before the OS
    // commits the area. Never roll back an in-flight (previous) rectangle.
    const auto epoch = m_modeEpoch;
    m_inAreaUpdate = true;
    const bool changed = desktop_recovery::SetPrimaryArea(target);
    if (changed) {
        m_manualArea = desktop_recovery::Snapshot().area.owned;
        if (epoch == m_modeEpoch)
            SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
    }
    m_inAreaUpdate = false;
    if (epoch != m_modeEpoch) {
        if (m_mode == TaskbarMode::Hide) m_pendingManualSync = true;
        else ReleaseManualArea();
        return false;
    }
    return changed;
}

void TaskbarController::ReleaseManualArea() {
    if (!m_manualArea || m_inAreaUpdate) return;
    const auto owned = desktop_recovery::Snapshot().area;
    if (owned.pending) return;
    const auto epoch = m_modeEpoch;
    m_inAreaUpdate = true;
    if (!owned.owned || desktop_recovery::RestoreArea(owned)) {
        m_manualArea = false;
    } else {
        MONITORINFO now{};
        if (desktop_recovery::PrimaryInfo(now) && !desktop_recovery::OwnsArea(owned,now)) {
            desktop_recovery::ForgetArea(owned);
            m_manualArea = false;
        }
    }
    m_inAreaUpdate = false;
    if (epoch != m_modeEpoch && m_mode == TaskbarMode::Hide) m_pendingManualSync = true;
}

bool TaskbarController::ReleaseForMonitorMove(HMONITOR next) {
    if (!next || !m_appBarRegistered || m_registeredMonitor == next) return true;
    if (m_inAppBarUpdate || m_inAreaUpdate) return false;
    const auto epoch=m_modeEpoch, generation=m_shellGeneration;
    UnregisterAppBar();
    if (m_appBarRegistered || epoch!=m_modeEpoch || generation!=m_shellGeneration) return false;
    // The subsequent Apply commits the new monitor and menu geometry. A
    // nested occlusion tick must not register the old location in between.
    m_pendingAppBarReregister=false;
    return true;
}

void TaskbarController::ForgetAppBar() {
    m_appBarRegistered = false;
    m_registeredOwner = nullptr;
    m_registeredMonitor = nullptr;
    m_registeredExplorer = {};
    m_lastAppBarRequest = {};
    m_lastAppBarRect = {};
    m_lastAppBarCallbackMs = 0;
}

void TaskbarController::RegisterAppBar(bool fromCallback) {
    if (m_inAppBarUpdate) {
        m_pendingAppBarReregister = true;
        return;
    }
    if (!WantsAppBar()) {
        UnregisterAppBar();
        return;
    }
    const auto epoch = m_modeEpoch, generation = m_shellGeneration;
    const auto shell = AppBarExplorer::Current();
    m_pendingAppBarReregister = true;
    if (m_fullscreenPaused || !shell.hwnd || IsHungAppWindow(shell.hwnd)) return;
    if (m_appBarRegistered && shell != m_registeredExplorer) ForgetAppBar();
    if (m_appBarRegistered && (m_ownerHwnd != m_registeredOwner || m_monitor != m_registeredMonitor)) {
        UnregisterAppBar();
        if (m_appBarRegistered || epoch != m_modeEpoch || generation != m_shellGeneration) return;
        m_pendingAppBarReregister = true;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(m_monitor, &mi) || IsRectEmpty(&mi.rcMonitor)) return;

    // SHAppBarMessage can pump synchronous messages. A nested Apply or
    // RestoreAll wins. Record a successful NEW on its original owner even
    // when superseded, so its reservation can be withdrawn after unwinding.
    m_inAppBarUpdate = true;
    m_pendingAppBarReregister = false;
    const auto ready = [&] {
        return epoch == m_modeEpoch && generation == m_shellGeneration &&
               WantsAppBar() && !m_fullscreenPaused && !m_pendingAppBarReregister &&
               shell.Ready();
    };
    const auto update = [&]() -> bool {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = m_ownerHwnd;
        abd.uCallbackMessage = AppBarCallbackMessage();
        if (!ready()) return false;
        if (!m_appBarRegistered) {
            const HMONITOR requestedMonitor=m_monitor;
            const bool added = SHAppBarMessage(ABM_NEW, &abd) != 0;
            if (added) {
                m_appBarRegistered = generation == m_shellGeneration;
                m_registeredOwner = abd.hWnd;
                m_registeredMonitor = requestedMonitor;
                m_registeredExplorer = shell;
            } else if (m_registeredOwner == abd.hWnd && m_registeredExplorer == shell && ready()) {
                // A delayed TaskbarCreated after a successful silent rebind
                // can make NEW fail as a duplicate. Never treat failure as
                // success or remove an unconfirmed owner's reservation.
                ForgetAppBar();
                if (!SHAppBarMessage(ABM_REMOVE, &abd))
                    LOG(L"TaskbarController: duplicate AppBar cleanup refused");
            }
            if (!added || !ready()) return false;
        }

        abd.uEdge = m_edge;
        abd.rc = mi.rcMonitor;
        const int sameEdgeOffset = (m_edge == m_menuEdge) ? std::max(0, m_menuReservePx) : 0;
        auto initEdgeRect = [&]() {
            if (m_edge == ABE_LEFT) {
                abd.rc.left = mi.rcMonitor.left + sameEdgeOffset;
                abd.rc.right = abd.rc.left + m_reserveExtentPx;
            } else if (m_edge == ABE_RIGHT) {
                abd.rc.right = mi.rcMonitor.right - sameEdgeOffset;
                abd.rc.left = abd.rc.right - m_reserveExtentPx;
            } else if (m_edge == ABE_TOP) {
                abd.rc.top = mi.rcMonitor.top + sameEdgeOffset;
                abd.rc.bottom = abd.rc.top + m_reserveExtentPx;
            } else {
                abd.rc.bottom = mi.rcMonitor.bottom - sameEdgeOffset;
                abd.rc.top = abd.rc.bottom - m_reserveExtentPx;
            }
        };
        // BUG-15 修复：当 m_hiddenByUs 为 false（如 TaskbarMode::AppBar 与原生任务栏共存）时，保留 ABM_QUERYPOS 避让出的外边坐标；
        // 但当 m_hiddenByUs 为 true（原生任务栏已由我们彻底接管隐藏）时，在部分锁死 ABS_AUTOHIDE 策略的 Win10 IoT LTSC 上，
        // ABM_QUERYPOS 仍会把 abd.rc 外边垫高 40px 并导致 ABM_SETPOS 触发 Win10 CTray::_AppBarNotifyAll 重新显示原生任务栏！
        // 因此 m_hiddenByUs 态下外边必须锚定回物理屏边缘（同边菜单栏仅保留 sameEdgeOffset）。
        auto adjustExtentAfterQuery = [&]() {
            if (m_hiddenByUs) {
                initEdgeRect();
                return;
            }
            if (m_edge == ABE_LEFT) {
                abd.rc.right = abd.rc.left + m_reserveExtentPx;
            } else if (m_edge == ABE_RIGHT) {
                abd.rc.left = abd.rc.right - m_reserveExtentPx;
            } else if (m_edge == ABE_TOP) {
                abd.rc.bottom = abd.rc.top + m_reserveExtentPx;
            } else {
                abd.rc.top = abd.rc.bottom - m_reserveExtentPx;
            }
        };
        initEdgeRect();
        bool positioned = false;
        const RECT request = abd.rc;
        if (fromCallback || !EqualRect(&request, &m_lastAppBarRequest)) {
            if (!SHAppBarMessage(ABM_QUERYPOS, &abd) || !ready()) {
                m_lastAppBarRequest = {}; // a failed callback still needs its query retried
                return false;
            }
            adjustExtentAfterQuery();
            const RECT adjusted = abd.rc;
            if (!EqualRect(&adjusted, &m_lastAppBarRect)) {
                if (!SHAppBarMessage(ABM_SETPOS, &abd) || !ready()) {
                    m_lastAppBarRect = {};
                    m_lastAppBarRequest = {};
                    return false;
                }
                // SETPOS may normalize the returned rectangle. Compare the
                // next query against what we actually asked it to position.
                m_lastAppBarRect = adjusted;
                positioned = true;
            }
            m_lastAppBarRequest = request;
        }

        if (!fromCallback) {
            MONITORINFO miAfter{};
            miAfter.cbSize = sizeof(miAfter);
            if (GetMonitorInfoW(m_monitor, &miAfter)) {
                if (m_hiddenByUs && (miAfter.dwFlags & MONITORINFOF_PRIMARY) != 0) {
                    const RECT desired = workarea_logic::ComputeDesiredWorkArea(
                        miAfter.rcMonitor, true, m_edge, m_reserveExtentPx, m_menuReservePx, m_menuEdge);
                    if (!EqualRect(&desired, &miAfter.rcWork)) {
                        if (SyncWorkAreaAsync(desired)) positioned = true;
                    }
                }
                if (!ready()) return false;
                if (positioned) RefitMaximizedWindowsToWorkArea(m_monitor);
            }
        }

        return ready();
    };
    const bool completed = update();
    m_inAppBarUpdate = false;
    m_pendingAppBarReregister = !completed && WantsAppBar();
    if (m_appBarRegistered && (!WantsAppBar() || m_registeredOwner != m_ownerHwnd || m_registeredMonitor != m_monitor))
        UnregisterAppBar();
}

void TaskbarController::UnregisterAppBar() {
    if (m_inAppBarUpdate) {
        m_pendingAppBarReregister = true;
        return;
    }
    m_pendingAppBarReregister = WantsAppBar();
    if (!m_appBarRegistered) return;
    const auto shell = AppBarExplorer::Current();
    if (!shell.hwnd || IsHungAppWindow(shell.hwnd)) {
        m_pendingAppBarReregister = true;
        return;
    }
    if (m_registeredExplorer != shell) {
        ForgetAppBar();
        return;
    }
    const auto epoch = m_modeEpoch, generation = m_shellGeneration;
    m_inAppBarUpdate = true;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = m_registeredOwner;
    const bool removed = SHAppBarMessage(ABM_REMOVE, &abd) != 0;
    m_inAppBarUpdate = false;
    if (generation != m_shellGeneration) return;
    if (!removed) {
        m_pendingAppBarReregister = true;
        return;
    }
    ForgetAppBar();
    m_pendingAppBarReregister = WantsAppBar();
    // Release only our own manual SPI change, never invent a fresh monitor rectangle.
    if (m_monitor && epoch == m_modeEpoch && shell == AppBarExplorer::Current())
        RefitMaximizedWindowsToWorkArea(m_monitor);
}

void TaskbarController::RefitMaximizedWindowsToWorkArea(HMONITOR monitor) {
    if (!monitor) return;
    if (HWND fg = GetForegroundWindow(); fg && workarea_logic::IsLiveScreenshotOverlayWindow(fg)) {
        return;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi) || !desktop_recovery::ValidRect(mi.rcMonitor, mi.rcWork)) return;

    struct RefitCtx {
        HMONITOR mon;
        RECT work;
        RECT monRc;
        DWORD selfPid;
    } ctx{monitor, mi.rcWork, mi.rcMonitor, GetCurrentProcessId()};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            const auto* c = reinterpret_cast<const RefitCtx*>(lp);
            if (!IsWindowVisible(hwnd) || !IsZoomed(hwnd) || IsHungAppWindow(hwnd)) return TRUE;

            const auto target = desktop_recovery::Window::Of(hwnd);
            if (!target || target.pid == c->selfPid) return TRUE;

            if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != c->mon) return TRUE;

            wchar_t cls[96]{};
            const int classLength = GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
            if (classLength <= 0 || classLength >= static_cast<int>(ARRAYSIZE(cls)) - 1) return TRUE;
            if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                wcsncmp(cls, L"MacDock", 7) == 0 || workarea_logic::IsScreenshotWindowClass(cls) ||
                // 需求 4 防线：Electron (VS Code / ChatGPT / 飞书 / 豆包)、UWP/MSIX 与 Qt/WPS 自绘标题栏最大化窗口
                // 严禁被周期性跨进程 SetWindowPos 强改尺寸，防止周期闪黑、界面错位或 GPU 异常崩溃！
                wcscmp(cls, L"Chrome_WidgetWin_0") == 0 ||
                wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
                wcscmp(cls, L"Chrome_WidgetWin_2") == 0 ||
                wcscmp(cls, L"ApplicationFrameWindow") == 0 ||
                wcscmp(cls, L"OpusApp") == 0 ||
                wcscmp(cls, L"XLMAIN") == 0 ||
                wcscmp(cls, L"PPTFrameClass") == 0 ||
                wcsncmp(cls, L"Qt", 2) == 0 ||
                wcsncmp(cls, L"KSO", 3) == 0 ||
                wcsstr(cls, L"WPS") != nullptr) {
                return TRUE;
            }
            if (workarea_logic::IsLiveScreenshotOverlayWindow(hwnd)) return TRUE;

            RECT winRc{};
            if (!GetWindowRect(hwnd, &winRc) || IsRectEmpty(&winRc)) return TRUE;
            RECT extRc{};
            if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extRc, sizeof(extRc))))
                extRc = winRc;
            if (IsRectEmpty(&extRc)) return TRUE;

            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            if (!workarea_logic::ShouldRefitMaximizedWindow(extRc, c->monRc, c->work, style)) {
                return TRUE;
            }

            const int padL = std::max<LONG>(0, extRc.left - winRc.left);
            const int padT = std::max<LONG>(0, extRc.top - winRc.top);
            const int padR = std::max<LONG>(0, winRc.right - extRc.right);
            const int padB = std::max<LONG>(0, winRc.bottom - extRc.bottom);

            const int newX = c->work.left - padL;
            const int newY = c->work.top - padT;
            const int newW = (c->work.right - c->work.left) + padL + padR;
            const int newH = (c->work.bottom - c->work.top) + padT + padB;
            if (newW > 200 && newH > 150) {
                // A DWM call can outlive the queried window or the monitor's
                // work area. Do not refit a replacement, another desktop, or
                // a window the user has already moved or restored.
                DWORD cloaked{};
                if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
                    cloaked) return TRUE;
                MONITORINFO liveMonitor{sizeof(liveMonitor)};
                RECT liveRect{};
                wchar_t liveClass[ARRAYSIZE(cls)]{};
                if (!GetMonitorInfoW(c->mon, &liveMonitor) ||
                    !EqualRect(&liveMonitor.rcWork, &c->work) ||
                    !EqualRect(&liveMonitor.rcMonitor, &c->monRc) ||
                    !IsWindowVisible(hwnd) || !IsZoomed(hwnd) || IsHungAppWindow(hwnd) ||
                    MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != c->mon ||
                    !GetWindowRect(hwnd, &liveRect) || !EqualRect(&liveRect, &winRc) ||
                    GetClassNameW(hwnd, liveClass, ARRAYSIZE(liveClass)) != classLength ||
                    wcscmp(cls, liveClass) != 0 || GetWindowLongPtrW(hwnd, GWL_STYLE) != style ||
                    !target.Current()) return TRUE;
                // 移除 SWP_FRAMECHANGED：避免破坏微信 Qt / 网易云 CEF 自绘标题栏窗口的客户区按钮热区映射！
                SetWindowPos(hwnd, nullptr, newX, newY, newW, newH,
                             SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}
