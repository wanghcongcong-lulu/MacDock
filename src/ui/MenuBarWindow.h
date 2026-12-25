#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/DeviceRefreshQueue.h"
#include "shell/AppBarExplorer.h"
#include "shell/SystemAudio.h"
#include "shell/TrayBridge.h"
#include "shell/UserProfile.h"
#include "ui/ControlCenterWindow.h"
#include "ui/MenuBarClockLogic.h"

class CompositionHost;
class ContextMenuWindow;
class GraphicsDevice;

// 1:1 仿 macOS / iOS 26 液态玻璃顶部菜单栏（28 DIP · v3.2 升级）：
// • 左侧：当前 Windows 登录账户真实头像与用户名菜单 + 当前活动应用名 + 「窗口」菜单 + 「前往」菜单
// • 右侧：真实后台常驻应用【原色高清图标】完整展示 + 一键收缩/展开按钮 (‹ / ›) + 右键固定常用后台到菜单栏 +
//         托盘抽屉（点击在正下方弹出！）+ Wi-Fi + 蓝牙 + 亮度 + 音量 + 内嵌电量百分比电池 + Spotlight 搜索 + 控制中心 + 时钟通知
class MenuBarWindow {
public:
    struct Callbacks {
        std::function<void()> onOpenPreferences;
        std::function<void(int tabIndex)> onOpenPreferencesTab;
        std::function<void()> onOpenIPhoneMirror;
        std::function<void()> onHideMenuBar;
        std::function<void(ControlPanelMode mode, int anchorScreenX, int anchorScreenY)> onOpenControlPanel;
        std::function<void()> onToggleNotificationCenter;
        std::function<void()> onToggleSpotlight;
        std::function<void()> onToggleLaunchpad;
        std::function<void()> onToggleMissionControl;
        std::function<void()> onToggleStageManager;
        std::function<void()> onToggleDesktopBoxes;
        std::function<void()> onToggleDesktopIcons;
        std::function<void()> onToggleNativeTaskbar;
        std::function<void(int anchorScreenX, int anchorScreenY)> onOpenTrayDrawer;
        std::function<void(bool collapsed)> onSetTrayCollapsed;
        std::function<void(const std::wstring& pinKey)> onTogglePinTrayApp;
        std::function<void(bool autoHide)> onSetAutoHide;
        std::function<void(const std::wstring& style)> onSetBarStyle;
        std::function<void(float scale)> onSetScale;
        std::function<void(const std::wstring& pos)> onSetPosition;
        std::function<void(const std::wstring& itemKey)> onToggleSystemItem;
        std::function<void()> onResetSystemItems;
        std::function<bool()> isNativeTaskbarHidden;
        std::function<bool()> isStageManagerEnabled;
        std::function<bool()> isDesktopBoxesEnabled;
        std::function<bool()> isHideOnMaximized;
        std::function<void(bool)> onSetHideOnMaximized;
        std::function<bool()> isDockHideOnMaximized;
        std::function<void(bool)> onSetDockHideOnMaximized;
        std::function<size_t()> getUnreadNotificationCount;
        std::function<HWND()> getForegroundWindow;
        std::function<HWND()> getRestorableWindow;
        std::function<bool(const BackgroundTrayApp&)> onTryRestoreBackgroundApp;
        std::function<void(HWND)> onRestoreWindow;
        std::function<void(HWND)> onMinimizeWindow;
        std::function<int()> getActiveControlPanelMode;
        std::function<bool()> isNotificationCenterOpen;
        std::function<bool()> isTrayDrawerOpen;
        std::function<void()> onQuit;
    };

    MenuBarWindow() = default;
    MenuBarWindow(const MenuBarWindow&) = delete;
    MenuBarWindow& operator=(const MenuBarWindow&) = delete;
    ~MenuBarWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    ContextMenuWindow& contextMenu, Callbacks callbacks);
    void Configure(bool enabled, bool reserveTop, HMONITOR monitor, float dpiScale, const Theme& theme,
                   bool trayCollapsed = false, const std::vector<std::wstring>& pinnedTrayApps = {},
                   float opacity = 0.16f, bool autoHide = false,
                   const std::wstring& barStyle = L"adaptive",
                   const std::vector<std::wstring>& hiddenSystemItems = {},
                   float sizeScale = 1.0f, const std::wstring& barPosition = L"top");
    void SyncTrayPreferences(bool trayCollapsed, const std::vector<std::wstring>& pinnedTrayApps);
    void SyncHiddenSystemItems(const std::vector<std::wstring>& hiddenSystemItems);
    void EnsureTopmostAboveNormalWindows();
    void SetCenterExclusion(float halfWidthDip);
    void SetOpacity(float opacity);
    void SetBarStyle(const std::wstring& barStyle);
    void SetScale(float sizeScale);
    void SetPosition(const std::wstring& barPosition);
    void SetVisualPersonalization(float blurRadiusDip, const std::wstring& textColorMode,
                                  const std::wstring& customTextColorHex, float borderOpacity);
    void SetClockFormat(const menu_clock::MenuBarClockOptions& opt);
    void RefreshAdaptiveColor(bool forceRedraw = false);
    void SetFullscreenHidden(bool hidden);
    void SetMaximizedAutoHide(bool active);
    void EnsureWorkAreaReserved();
    void HandleTaskbarCreated();
    void RetryPendingAppBar();
    void SetTemporaryInputPassThrough(bool passThrough, HWND belowOverlayHwnd = nullptr);
    bool TemporaryInputPassThrough() const { return m_tempPassThrough; }
    void ReleaseSurfaces() {
        m_avatarGpuBmp = nullptr;
        m_bgIconGpuCache.clear();
        m_bgIconDarkCache.clear();
        m_glass.ReleaseSurfaces();
    }
    void ApplyTheme(const Theme& theme);
    HMONITOR Monitor() const { return m_monitor; }
    void SetActiveAppName(const std::wstring& appName);
    void RefreshStatus(bool forceNetRefresh = false);
    void SyncVolumeState(float level, bool muted);
    void TriggerTrayAppAttention(const std::wstring& appName, const std::wstring& appId,
                                 const std::wstring& exeLower = {}, DWORD pid = 0);
    void ClearTrayAppAttention(const std::wstring& appName, const std::wstring& appId,
                               const std::wstring& exeLower = {}, DWORD pid = 0);
    void ClearTrayAppAttentionByPinKey(const std::wstring& pinKey);
    bool HasFlashingTrayApps() const { return !m_flashingPinKeys.empty(); }
    std::vector<std::pair<std::wstring, uint64_t>> FlashingPinStates() const;
    void Shutdown();

    bool IsEnabled() const { return m_enabled; }
    bool IsAutoHide() const { return m_autoHide; }
    bool IsVertical() const { return m_position == L"left" || m_position == L"right"; }
    const std::wstring& Position() const { return m_position; }
    float Scale() const { return m_sizeScale; }
    UINT Edge() const {
        return (m_position == L"left") ? ABE_LEFT : ((m_position == L"right") ? ABE_RIGHT : ABE_TOP);
    }
    bool EffectiveAutoHide() const { return m_autoHide || m_maximizedAutoHide; }
    bool ShouldOccupyWorkAreaWhenNotFullscreen() const {
        return m_enabled && m_reserveTop && !EffectiveAutoHide();
    }
    bool IsOccupyingWorkArea() const {
        return ShouldOccupyWorkAreaWhenNotFullscreen() && !m_fullscreenHidden;
    }
    bool IsOccupyingTopWorkArea() const {
        return IsOccupyingWorkArea() && (m_position == L"top");
    }
    bool HasRealUserAvatar() const { return !m_userProfile.avatarBitmap.Empty(); }
    size_t BackgroundAppCount() const { return m_bgApps.size(); }
    const std::vector<BackgroundTrayApp>& BackgroundApps() const { return m_bgApps; }
    const std::wstring& UserDisplayName() const { return m_userProfile.displayName; }
    HWND Hwnd() const { return m_hwnd; }
    int HeightPx() const { return m_heightPx; }
    int ThicknessPx() const { return IsVertical() ? m_widthPx : m_heightPx; }

private:
    enum class BarItemId {
        None,
        Logo,
        ActiveApp,
        WindowMenu,
        GoMenu,
        BgApp,
        BgCollapse,
        TrayQuick,
        ExternalDrive,
        NetSpeed,
        Wifi,
        Bluetooth,
        Display,
        Volume,
        Battery,
        InputMethod,
        Search,
        ControlCenter,
        Clock,
    };

    struct BarHitItem {
        BarItemId id = BarItemId::None;
        int bgIndex = -1;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 0.0f;
        float hDip = 28.0f;
        std::wstring text;
    };

    struct BarBinding {
        HMONITOR monitor{};
        std::wstring position;
        int left{}, top{}, width{}, height{};
        float dpi{};
        int slot = -1;
        BarItemId id = BarItemId::None;
        float x{}, y{}, w{}, h{};
        bool toggle{};
        std::wstring app;
        bool operator==(const BarBinding&) const = default;
    };
    BarBinding BindBar(int hit) const;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool IsTrayAppPinned(const std::wstring& pinKey) const;
    bool IsSystemItemHidden(const wchar_t* key) const;
    void ShowSystemItemManageMenu(int screenX, int screenY, const wchar_t* focusKey = nullptr,
                                  const wchar_t* focusTitle = nullptr);
    void RegisterTopAppBar();
    void UnregisterTopAppBar();
    void TickAutoHide();
    void RebuildLayout();
    void Redraw();
    int HitTest(float dipX, float dipY) const;
    void HandleItemClick(const BarHitItem& item, bool rightClick);
    void CancelTrayMenuRequest();
    void ShowTrayFallback(const BackgroundTrayApp& bgCopy, int anchorX, int anchorY);
    void RefreshTrayAsync(bool forceRefresh);
    void ScheduleTrayRefresh();
    int m_trayRefreshStage = 0;
    void ShowLogoMenu(int screenX, int screenY);
    void ShowAppMenu(int screenX, int screenY);
    void ShowWindowMenu(int screenX, int screenY);
    void ShowGoMenu(int screenX, int screenY);
    void ShowInputMethodMenu(int screenX, int screenY);
    void ShowExternalDriveMenu(int screenX, int screenY, bool includeManage = false);
    void RefreshExternalDrivesAsync();
    void RefreshNetworkAsync(bool force);
    void EjectExternalDriveAsync(wchar_t driveLetter, const std::wstring& label);
    void PollNetworkSpeedFast();
    void PollInputMethodFast();
    void RefreshClockOnlyFast();
    void SyncClockSecondTimer();
    void ApplyAdaptiveVisualState(bool wantBlur, RgbaColor wantTint, bool wantDark, bool hideScrim, bool forceRedraw);

    HWND m_hwnd = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    ContextMenuWindow* m_contextMenu = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;
    UserAccountProfile m_userProfile;

    winrt::com_ptr<IDWriteTextFormat> m_boldFmt;
    winrt::com_ptr<IDWriteTextFormat> m_menuItemFmt;
    winrt::com_ptr<IDWriteTextFormat> m_regFmt;
    winrt::com_ptr<IDWriteTextFormat> m_batInsideFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallBadgeFmt;
    winrt::com_ptr<IDWriteTextFormat> m_imeKeycapFmt;
    winrt::com_ptr<IDWriteTextFormat> m_netSpeedFmt;

    bool m_enabled = false;
    bool m_reserveTop = true;
    bool m_autoHide = false;
    bool m_maximizedAutoHide = false;
    bool m_autoHideRevealed = true;
    bool m_waitCursorLeaveTopBeforeReveal = false;
    ULONGLONG m_topEdgeHoverSinceMs = 0;
    float m_autoHideSlide = 0.0f;  // 0.0 = 完全展开显示，1.0 = 完全向上收起隐藏
    ULONGLONG m_autoHideLeaveMs = 0;
    float m_centerExclusionHalfDip = 0.0f;
    bool m_fullscreenHidden = false;
    bool m_pendingAppBarRemoval = false;
    unsigned m_appBarRetryCount = 0;
    uint64_t m_appBarRevision = 0;
    AppBarExplorer m_registeredExplorer{};
    HWND m_registeredOwner = nullptr;
    bool m_pendingAppBarReregister = false;
    bool m_tempPassThrough = false;
    bool m_dropStaleUntilPress = false;
    bool m_appBarRegistered = false;
    bool m_inAppBarUpdate = false;
    bool m_manualWorkAreaApplied = false;
    UINT m_manualWorkAreaEdge = ABE_TOP;
    LONG m_manualBefore = 0, m_manualAfter = 0;
    RECT m_manualMonitor{};
    uint64_t m_appBarEpoch = 0;
    uint64_t m_lastAppBarCallbackMs = 0;
    RECT m_lastAppBarRect{};
    std::wstring m_barStyle = L"adaptive";
    std::wstring m_position = L"top";
    float m_sizeScale = 1.0f;
    float m_barOpacity = 0.16f;
    float m_customBlurRadiusDip = 28.0f;
    std::wstring m_textColorMode = L"auto";
    std::wstring m_customTextColorHex = L"#FFFFFF";
    float m_borderOpacity = 0.0f;
    bool m_effectiveDark = true;
    bool m_hideScrimAndSep = true;
    RgbaColor m_lastAppliedTint{0, 0, 0, 0};
    bool m_lastAppliedBlur = false;
    float m_lastAppliedOpacity = -1.0f;
    float m_lastAppliedBlurSigma = -1.0f;
    bool m_lastAppliedTransparency = true;
    uint64_t m_lastAdaptiveSampleMs = 0;
    HWND m_lastAdaptiveFgHwnd = nullptr;
    HMONITOR m_monitor = nullptr;
    float m_dpiScale = 1.0f;
    Theme m_theme{};
    int m_monLeftPx = 0;
    int m_monTopPx = 0;
    int m_monRightPx = 1920;
    int m_monBottomPx = 1080;
    int m_barLeftPx = 0;
    int m_barTopPx = 0;
    int m_widthPx = 1920;
    int m_heightPx = 28;
    float m_widthDip = 1920.0f;
    float m_heightDip = 28.0f;

    winrt::com_ptr<ID2D1Bitmap1> m_avatarGpuBmp;
    std::unordered_map<std::wstring, winrt::com_ptr<ID2D1Bitmap1>> m_bgIconGpuCache;
    std::unordered_map<std::wstring, bool> m_bgIconDarkCache;

    std::wstring m_activeAppName = L"桌面";
    menu_clock::MenuBarClockOptions m_clockOptions{};
    std::wstring m_clockText;
    std::wstring m_imeGlyph = L"中";
    std::wstring m_imeDescription = L"中文（简体）输入法 · 中文模式";
    ULONGLONG m_imeRefreshAt = 0;
    void RequestImeRefresh();
    void CancelImeRefresh();
    bool m_imeNativeMode = true;
    bool m_imeCapsLock = false;
    HKL m_imeHkl = nullptr;
    HWND m_lastImeUserHwnd = nullptr;
    DeviceRefreshQueue<NetworkStatusInfo> m_asyncNetwork;
    ULONGLONG m_lastNetworkRequestMs = 0;
    NetworkStatusInfo m_netStatus{};
    std::wstring m_netSpeedUpText = L"0 K/s";
    std::wstring m_netSpeedDownText = L"0 K/s";
    std::vector<ExternalDriveInfo> m_externalDrives;
    DeviceRefreshQueue<std::vector<ExternalDriveInfo>> m_asyncDrives;
    float m_volumeLevel = 0.6f;
    bool m_volumeMuted = false;
    BatteryInfo m_battery{};
    size_t m_unreadNotifs = 0;
    int m_bgRefreshCounter = 0;
    bool m_trayCollapsed = false;
    size_t m_hiddenBgCount = 0;
    std::vector<std::wstring> m_pinnedTrayApps;
    std::unordered_set<std::wstring> m_hiddenSystemItems;
    BarBinding m_barPress;
    TrayBridge::TrayPress m_trayPress;
    TrayBridge::TrayClicks m_trayClicks;
    TrayBridge::NativeMenuRequest m_trayMenuRequest;
    std::shared_ptr<std::atomic<bool>> m_trayLifetime = std::make_shared<std::atomic<bool>>(false);
    uint64_t m_trayPressEpoch = 0;
    bool m_releasingTrayCapture = false;
    std::vector<BackgroundTrayApp> m_bgApps;
    std::shared_ptr<std::mutex> m_asyncBgMutex = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<BackgroundTrayApp>> m_asyncBgPending =
        std::make_shared<std::vector<BackgroundTrayApp>>();
    std::shared_ptr<std::atomic<bool>> m_asyncBgBusy = std::make_shared<std::atomic<bool>>(false);

    struct AdaptiveSampleResult {
        uint64_t gen = 0;
        bool valid = false;
        bool wantBlur = false;
        RgbaColor wantTint{0, 0, 0, 0};
        bool wantDark = true;
        bool hideScrim = true;
        bool forceRedraw = false;
    };
    std::shared_ptr<std::mutex> m_asyncColorMutex = std::make_shared<std::mutex>();
    std::shared_ptr<AdaptiveSampleResult> m_asyncColorPending = std::make_shared<AdaptiveSampleResult>();
    std::shared_ptr<std::atomic<bool>> m_asyncColorBusy = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<uint64_t>> m_asyncColorGen = std::make_shared<std::atomic<uint64_t>>(0);
    bool m_adaptiveColorRetryPending = false;

    std::vector<BarHitItem> m_items;
    int m_hoverIndex = -1;
    int m_pressedHitIndex = -1;
    BarItemId m_openDropdownItem = BarItemId::None;
    bool m_suppressNextClickUp = false;
    int m_pressedBgItemIdx = -1;
    std::wstring m_pressedBgPinKey;
    POINT m_pressStartPt{};
    ULONGLONG m_pressStartMs = 0;
    bool m_bgDragDetached = false;
    std::unordered_set<std::wstring> m_flashingPinKeys;
    std::unordered_map<std::wstring, uint64_t> m_flashingSinceMs;
    bool m_blinkPhaseOn = true;
};
