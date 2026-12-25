#pragma once

#include "shell/AppBarExplorer.h"

enum class TaskbarMode {
    Keep,    // 保留原生任务栏共存
    Hide,    // 彻底隐藏原生任务栏并禁止鼠标触底唤起（退出/崩溃自动恢复）
    AppBar,  // 保留任务栏或单独注册 AppBar
};

class TaskbarController {
public:
    TaskbarController() = default;
    TaskbarController(const TaskbarController&) = delete;
    TaskbarController& operator=(const TaskbarController&) = delete;
    ~TaskbarController();

    void Initialize(HINSTANCE hInst, HWND dockInputHwnd);
    void PrepareHiddenStartup();
    void Apply(TaskbarMode mode, bool reserveWorkArea, HWND ownerHwnd, HMONITOR monitor, int reserveExtentPx,
               UINT edge = ABE_BOTTOM, int menuReservePx = 0, UINT menuEdge = ABE_TOP);
    void EnforceHidden();
    void SetFullscreenPaused(bool fullscreen);
    void RestoreAll();
    void HandleTaskbarCreated();
    void CheckAppBarHost();
    void InvalidateExplorerRegistration();
    void ReapplyExplorerRegistration();
    // Release the old main Dock reservation before another Dock claims it.
    bool ReleaseForMonitorMove(HMONITOR next);
    void HandleAppBarCallback(WPARAM wParam, LPARAM lParam);

    // 将目标显示器上已处于最大化状态的外部窗口（如 Chrome / Edge 浏览器）重新贴合最新工作区，防止顶部/底部内容被遮挡
    static void RefitMaximizedWindowsToWorkArea(HMONITOR monitor);

    bool IsSystemTaskbarHidden() const { return m_hiddenByUs; }
    bool IsSystemTaskbarTemporaryVisible() const { return m_tempTaskbarVisible; }
    void SetSystemTaskbarTemporaryVisible(bool visible);
    void RestoreSystemTaskbarPermanent();

    TaskbarMode Mode() const { return m_mode; }
    UINT TaskbarCreatedMessage() const { return m_taskbarCreatedMsg; }
    static UINT AppBarCallbackMessage() { return WM_APP + 20; }
    static UINT EdgeGuardHoverMessage() { return WM_APP + 21; }

    static void EmergencyRestoreTaskbar();
    static bool IsGlobalTaskbarSuppressed();
    static void SuppressTaskbarsIfHidden();
    void RefreshEdgeGuardOrder();

private:
    struct GuardWindow {
        HWND hwnd = nullptr;
        HMONITOR monitor = nullptr;
        RECT lastRect{};
        HWND lastAfter = nullptr;
        bool lastVisible = false;
    };

    static void CALLBACK TaskbarWatchdogProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                                             LONG idChild, DWORD eventThread, DWORD eventTime);
    static LRESULT CALLBACK GuardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void SetSystemTaskbarsVisible(bool visible);
    void InstallWatchdog();
    void UninstallWatchdog();
    void EnsureGuardClassRegistered();
    HWND CreateSingleGuardWindow();
    void DestroyAllGuardWindows();
    void UpdateEdgeGuard();
    bool SyncWorkAreaAsync(const RECT& desired);
    void ReleaseManualArea();
    void RegisterAppBar(bool fromCallback = false);
    void UnregisterAppBar();
    void ForgetAppBar();
    bool WantsAppBar() const {
        return m_ownerHwnd && m_monitor && (m_mode == TaskbarMode::AppBar || m_reserveWorkArea);
    }

    HINSTANCE m_hInst = nullptr;
    HWND m_dockInputHwnd = nullptr;
    bool m_guardClassRegistered = false;
    std::vector<GuardWindow> m_guardWindows;
    HWINEVENTHOOK m_watchdogHook = nullptr;

    uint64_t m_modeEpoch = 0;
    TaskbarMode m_mode = TaskbarMode::Keep;
    bool m_reserveWorkArea = true;
    HWND m_ownerHwnd = nullptr;
    HMONITOR m_monitor = nullptr;
    int m_reserveExtentPx = 76;
    int m_menuReservePx = 0;
    UINT m_menuEdge = ABE_TOP;
    UINT m_edge = ABE_BOTTOM;
    bool m_appBarRegistered = false;
    bool m_hiddenByUs = false;
    bool m_manualArea = false;
    bool m_inAreaUpdate = false;
    bool m_pendingManualSync = false;
    bool m_tempTaskbarVisible = false;
    bool m_fullscreenPaused = false;
    bool m_pendingAppBarReregister = false;
    bool m_inAppBarUpdate = false;
    uint64_t m_lastAppBarCallbackMs = 0;
    uint64_t m_shellGeneration = 0;
    AppBarExplorer m_registeredExplorer{};
    HWND m_registeredOwner = nullptr;
    HMONITOR m_registeredMonitor = nullptr;
    RECT m_lastAppBarRequest{};
    RECT m_lastAppBarRect{};
    UINT m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
};
