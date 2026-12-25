#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "app/Config.h"
#include "dock/UndoPin.h"
#include "dock/DividerGesture.h"
#include "dock/ConfigSaveFeedback.h"
#include "app/Theme.h"
#include "core/Spring.h"
#include "dock/DockCalendarPopupWindow.h"
#include "dock/DockEffects.h"
#include "dock/TrashImage.h"
#include "dock/DockDisplayLogic.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "dock/DockLayout.h"
#include "dock/DockMusicPopupWindow.h"
#include "dock/DockPreviewWindow.h"
#include "dock/DockTooltip.h"
#include "dock/DockTrayPopupWindow.h"
#include "dock/SecondaryDockWindow.h"
#include "dock/StackPopupWindow.h"
#include "ui/DockFloatingTipWindow.h"
#include "render/CompositionHost.h"
#include "render/GlassPlate.h"
#include "render/GraphicsDevice.h"
#include "shell/AppResolver.h"
#include "shell/AudioPulseWatch.h"
#include "shell/BugReportService.h"
#include "shell/ClipboardService.h"
#include "shell/DoubleCtrlMonitor.h"
#include "shell/DropTarget.h"
#include "shell/FileIndexEngine.h"
#include "shell/FullscreenDetector.h"
#include "shell/HotkeyManager.h"
#include "shell/IconExtractor.h"
#include "shell/IslandHubService.h"
#include "shell/IslandProcessController.h"
#include "shell/MediaSession.h"
#include "shell/NotificationFeed.h"
#include "shell/RecycleBin.h"
#include "shell/TaskbarController.h"
#include "shell/TrayNotification.h"
#include "shell/UpdateChecker.h"
#include "shell/WallpaperManager.h"
#include "shell/WeatherService.h"
#include "shell/WindowTracker.h"
#include "stage/StageManager.h"
#include "stage/StageSwitcherOverlay.h"
#include "ui/ContextMenuWindow.h"
#include "ui/ControlCenterWindow.h"
#include "ui/DesktopBoxesWindow.h"
#include "ui/DesktopWidgetsWindow.h"
#include "ui/GenieMinimizeOverlay.h"
#include "ui/IPhoneMirrorWindow.h"
#include "ui/LaunchpadWindow.h"
#include "ui/MenuBarWindow.h"
#include "ui/MissionControlWindow.h"
#include "ui/NotificationCenterWindow.h"
#include "ui/NotificationLayout.h"
#include "ui/OnboardingWindow.h"
#include "ui/QuickSearchWindow.h"
#include "ui/SettingsWindow.h"
#include "ui/SnapPopupWindow.h"
#include "ui/SpotlightWindow.h"

class DockWindow {
public:
    using WakeCallback = std::function<void()>;

    DockWindow() = default;
#ifdef MACDOCK_INTERNAL_VERIFY
    struct OfflineClientTag {};
    explicit DockWindow(OfflineClientTag)
        : m_internalProbe(true),
          m_mediaSession(MediaSession::OfflineOnly{}),
          m_notificationFeed(NotificationFeed::OfflineOnly{}) {}
#endif
    DockWindow(const DockWindow&) = delete;
    DockWindow& operator=(const DockWindow&) = delete;
    ~DockWindow();

    void Create(HINSTANCE hInst, const DockConfig& config, WakeCallback onWake);
    void ReloadConfig(const DockConfig& config);
    void HandleDeviceLost();

    // 推进一帧动画并应用到 Composition 视觉树（含 Dock、120Hz 灵动岛、120Hz 3D 台前调度），返回是否仍有动画在运行。
    bool Step(float dt);

    HWND RenderHwnd() const { return m_renderHwnd; }
    HWND InputHwnd() const { return m_inputHwnd; }
    HANDLE DeviceRemovedEvent() const { return m_gfx.DeviceRemovedEvent(); }

private:
#ifdef MACDOCK_INTERNAL_VERIFY
    friend struct MacDockOfflineProbe;
    bool m_internalProbe = false;
    POINT m_probeCursor{};
    bool m_probeButtonDown = false;
    uint64_t m_probeLastHit = 0;
    unsigned m_probeClickCount = 0;
    unsigned m_probeMenuCount = 0;
    uint64_t m_probeMenuHit = 0;
#endif
    struct ItemEntry {
        uint64_t activationId = 0;
        int displayedIndex = -1;
        DockSlotKind kind = DockSlotKind::Pinned;
        DockItemConfig config;
        ResolvedAppIdentity identity;
        std::wstring recentKey;
        HWND minimizedHwnd = nullptr;
        HMONITOR ownedMonitor = nullptr;  // Item 8(b): 副屏独立槽位归属显示器
        std::vector<TrackedWindow> windows;
        std::vector<TrackedWindow> allWindows;  // Item 8(b): 跨屏全量窗口（Pinned 在独立模式下 windows 仅存主屏窗口）
        std::vector<DWORD> pids;

        IconBitmap bitmap;
        wuc::SpriteVisual visual{nullptr};
        wuc::SpriteVisual reflectionVisual{nullptr};
        wuc::SpriteVisual badgeVisual{nullptr};
        wuc::CompositionSurfaceBrush brush{nullptr};
        wuc::CompositionDrawingSurface surface{nullptr};
        wuc::CompositionColorBrush separatorBrush{nullptr};
        wuc::SpriteVisual indicatorVisual{nullptr};

        Spring scale{1.0f, 0.0f, 1.0f};
        Spring pressDim{1.0f, 0.0f, 1.0f};
        Spring appearance{1.0f, 0.0f, 1.0f};
        Spring shiftX{0.0f, 0.0f, 0.0f};
        Spring indicatorOpacity{0.0f, 0.0f, 0.0f};
        Spring badgeOpacity{0.0f, 0.0f, 0.0f};

        bool running = false;
        bool backgroundAlive = false;
        uint64_t lastActiveTickMs = 0;
        bool needsAttention = false;
        int unreadCount = 0;
        HWND lastAttentionHwnd = nullptr;
        std::wstring lastAttentionSession;
        int renderedBadgeCount = -1;
        float badgeWidthDip = 20.0f;
        float badgeHeightDip = 20.0f;
        wuc::CompositionDrawingSurface badgeSurface{nullptr};
        wuc::CompositionSurfaceBrush badgeSurfaceBrush{nullptr};
        uint64_t nextAttentionBounceTickMs = 0;
        float attentionCooldownSec = 0.0f;
        int bouncesRemaining = 0;
        float bounceElapsed = -1.0f;
        float prevLayoutX = 0.0f;
        bool hasPrevLayoutX = false;
        bool visCacheInit = false;
        bool cachedReflVis = false;
        bool cachedIndVis = false;
        bool cachedBadgeVis = false;
        float cachedVisualOpacity = -1.0f;
    };

    enum class DragPhase { None, Pending, Active };

    static LRESULT CALLBACK RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK InputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT HandleRenderMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleInputMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void UpdateMonitorMetrics(HMONITOR preferredMonitor = nullptr);
    void RefreshDisplayTopology();
    void ApplyTaskbarMode();
    bool SyncScreenshotPassThrough(HWND candidate, bool temporaryTaskbar, bool patrol);
    void ApplySuiteModules(uint32_t mask = 0xFFFFFFFFu);
    bool ApplyLiveConfig(const DockConfig& updated, bool persist, bool importingPreset = false);
    void RebuildPlate();
    void RebuildVisuals();
    void ReconcileVisualTree();
    IconBitmap ExtractItemIcon(const DockItemConfig& cfg, int extractPx);
    std::unique_ptr<ItemEntry> CreateIconEntry(DockSlotKind kind, const DockItemConfig& cfg, IconBitmap bmp);
    std::unique_ptr<ItemEntry> CreateSeparatorEntry();
    void EnsureSeparator();
    void UploadItemSurface(ItemEntry& item);
    void UpdateItemUnreadBadgeSurface(ItemEntry& item);
    void RenderBuiltinIconSurface(ItemEntry& item);
    float CurrentMusicSlotWidthDip() const;
    void RenderMusicSlotSurface(ItemEntry& item, const MediaSnapshot& snap);
    void RefreshMusicSlotIfChanged();
    IconBitmap PrepareTrashIcon(bool hasItems, int extractPx);
    void CollectTrashIcon();
    void RefreshTrashIcon(bool hasItems);
    void SyncRunningApps();
    bool AllowsDiagnosticMutation(HWND hwnd) const;
    void CheckOcclusion();
    bool ApplyDockHideState(bool wantHide, bool effectiveFullscreen, const RECT& dockVisualRect);
    bool ReadDockCursor(POINT& cursor) const;
    bool ReadDockButton(int vk) const;
    bool ReadPrimaryButton() const;
    bool CanWakeDockAtEdge() const;
    void WakeDockAtEdge(const POINT* queuedOrigin);
    void SetEdgePolling(bool enabled);
    void RefreshEdgePolling();
    struct HotkeyTransitionScope {
        DockWindow& dock;
        explicit HotkeyTransitionScope(DockWindow& owner) : dock(owner) { ++dock.m_hotkeyTransitionDepth; }
        HotkeyTransitionScope(const HotkeyTransitionScope&) = delete;
        HotkeyTransitionScope& operator=(const HotkeyTransitionScope&) = delete;
        ~HotkeyTransitionScope() { dock.EndHotkeyTransition(); }
    };
    void EndHotkeyTransition();
    void ResetInteractionAfterTransition(bool preserveOtherPreview = false);
    bool InputSuppressed() const;
    bool HotkeyInputSuppressed() const;
    bool CanDeliverQueuedHotkey(HWND hwnd, DWORD queuedAt) const;
    void SyncMultiMonitorTopology();
    void RefreshSecondaryDockConfig();
    void ShutdownSecondaryDisplays();
    void SyncSecondaryDockSlots();
    int QuerySecondaryTopMenuReservePx(HMONITOR secMon) const;
    void EnqueueConfigSave(const DockConfig& cfg);
    bool SaveConfigSync(const DockConfig& cfg);
    void ShutdownConfigSaveThread();
    MenuBarWindow::Callbacks MakeMenuBarCallbacks();
    HMONITOR ResolveActiveCursorMonitor(float& outDpiScale) const;
    void HandleSlotLeftClick(size_t hit, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor);
    void HandleItemEntryLeftClick(ItemEntry& item, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor);
    ItemEntry* ResolveItemBySlotToken(int token);
    const ItemEntry* ResolveItemBySlotToken(int token) const;
    void ShowItemContextMenuForEntry(ItemEntry& item, int primaryIndexOrNeg, int anchorScreenX, int anchorScreenY,
                                     HMONITOR clickMonitor);
    void PollBackgroundFeeds();
    void QueueExplorerRebind();
    void FlushExplorerChanges();
    void DispatchPendingNotifications();
    void ActivateNotificationSource(const SystemNotificationItem& item);
    void TriggerAttentionForApp(const std::wstring& appName, const std::wstring& appId, int unreadHint = 0,
                                HWND targetHwnd = nullptr, const std::wstring& sessionHint = L"",
                                const std::wstring& notifTitle = L"", const std::wstring& notifBody = L"");
    void TriggerAttentionForHwndOrPid(HWND hwnd, DWORD pid, bool isShake = false, bool fromShellFlash = false);
    void ClearAttentionForHwndOrPid(HWND hwnd, DWORD pid);
    void ClearAttentionForItem(ItemEntry& item);
    void ReconcileRemoteReadAttention();
    void ShowOnboardingGuide(int mode = 1);
    bool IsBackgroundTrayAliveForIdentity(const ResolvedAppIdentity& identity) const;
    bool TryWakeBackgroundTrayApp(const ItemEntry& item);
    void ApplyLayout(const DockLayoutResult& layout);
    void SyncInputWindowBounds(const DockLayoutResult& layout);
    void ApplyTheme(const Theme& theme);
    void Wake();

    // 悬停预览 & 音乐悬停控台 & 神奇最小化吸入动画
    void UpdateWindowPreviewHover(int hoverIdx, float dt);
    void UpdateMusicPopupHover(int hoverIdx, float dt);
    void GetDockTargetScreenPointForHwnd(HWND hwnd, int& outScreenX, int& outScreenY) const;
    bool ResolveDockTargetForHwnd(HWND hwnd, HMONITOR& outMonitor, int& outScreenX, int& outScreenY) const;
    void MinimizeHwndToDockWithGenie(HWND hwnd);
    void RestoreOrActivateWindow(HWND hwnd, int anchorCenterX = 0, int anchorEdgeY = 0,
                                 HMONITOR clickMonitor = nullptr, const std::wstring& appKey = {});
    void TriggerMinimizeTrailForHwnd(HWND hwnd);
    void TriggerMinimizeTrailForSlot(size_t slotIndex, HWND hwnd);

    // 内部拖拽重排 & 拖出移除（支持固定应用、运行中应用与右侧功能模块）
    void BeginDragFrom(size_t index, float dipX, float dipY);
    void UpdateDrag(float dipX, float dipY, bool notifyWake = true);
    void FinishDrag(bool commit);
    void CancelDrag();
    void SyncPinnedToConfig();
    void RememberRemoval(const DockItemConfig& item, size_t slot);
    void RestoreRemoval(uint64_t timestamp);
    std::optional<dock_undo::Removed> m_lastRemoval;
    std::optional<divider::Drag> m_sizeDrag;
    uint64_t m_dividerTap=0;
    POINT m_dividerTapPoint{};
    bool OnDivider(float x, float y) const;
    void SyncRightModulesToConfig();
    void MoveRightModule(DockSlotKind kind, int delta);
    void SetRightModuleVisible(DockSlotKind kind, bool visible);
    void ChooseDownloadsStackFolder();
    void ChooseModuleCustomIcon(const std::wstring& moduleId);
    void ClearModuleCustomIcon(const std::wstring& moduleId);
    void ImportWallpapersInteractive();
    size_t FirstPinnedIndex() const;
    size_t PinnedCount() const;
    int FindRightAnchorIndex() const;
    int FindTrashIndex() const;
    int FindMusicIndex() const;
    int FindTrayIndex() const;
    float CurrentClockSlotWidthDip() const;
    void RenderClockSlotSurface(ItemEntry& item);
    void RefreshDockClockSurfaceIfNeeded(bool force = false);

    // 外部 OLE 拖放（拖入固定 / 拖入回收站）
    void RegisterExternalDropTarget();
    void RevokeExternalDropTarget();
    DWORD HandleExternalDragOver(POINT screenPt, const std::vector<std::wstring>& paths);
    void HandleExternalDragLeave();
    enum class ExternalDropKind { Native, Copy, Move };
    int ExternalDropHit(float dipX, float dipY, bool allowAppAssist) const;
    bool ExactDropIcon(int hit, POINT screenPt) const;
    bool HandleExternalDrop(POINT screenPt, const std::vector<std::wstring>& paths,
                            ExternalDropKind kind = ExternalDropKind::Native);
    bool PinDroppedItems(const std::vector<std::wstring>& paths, int insertAt);
    void BounceIfStillCurrent(uint64_t activationId, int count);

    // 右键毛玻璃菜单、添加项目、音乐软件关联、启动台固定切换与自定义图标
    void ShowItemContextMenu(size_t index, int anchorScreenX, int anchorScreenY);
    void ShowGlobalContextMenu(int anchorScreenX, int anchorScreenY);
    void ShowPowerMenu(int anchorScreenX, int anchorScreenY);
    void PinRecentItem(size_t index);
    void UnpinItem(size_t index, bool withPuff, bool suppressRecent = false);
    void HideRecentItem(size_t index, bool withPuff);
    bool IsTargetPinned(const std::wstring& target, const std::wstring* args=nullptr) const;
    bool TogglePinFromLaunchpad(const DockItemConfig& cfg);
    void ChooseAndAddDockItem();
    void OpenAssociatedMusicPlayer();
    void ChoosePreferredMusicApp();
    void ResetPreferredMusicApp();
    void ChooseCustomIcon(const std::wstring& pinnedTarget);
    void ClearCustomIcon(const std::wstring& pinnedTarget);

    // 配套 macOS 套件模块切换
    void ToggleControlCenter();
    void ToggleControlPanel(ControlPanelMode mode, int anchorScreenX = -1, int anchorScreenY = -1);
    void ToggleNotificationCenter();
    void ToggleLaunchpad();
    void ToggleSpotlight();
    void ToggleQuickSearch(std::optional<file_search_logic::QuickSearchMode> forceMode = std::nullopt);
    void ToggleMissionControl();
    void ToggleStageManager();
    void ToggleDesktopBoxes();
    void RefreshAllTypography();
    void ToggleIPhoneMirror();
    void ToggleDesktopIcons();
    void ToggleTrayPopupAtSlot();
    void ToggleTrayPopupAt(int anchorScreenX, int anchorScreenY, bool dropFromTop,
                           DockTrayPopupWindow::AnchorSource anchorSource = DockTrayPopupWindow::AnchorSource::Dock,
                           int sideMode = -1);
    void ProcessPendingIslandPipeCommands();
    void UpdateClipboardCaptureGate();
    void HandleSecondInstanceWake();
    void RetireSecondInstanceWake();
    bool IsTrayAppPinned(const std::wstring& pinKey) const;
    void TogglePinTrayApp(const std::wstring& pinKey);
    void SetTrayCollapsed(bool collapsed);
    void ToggleNativeTaskbarTemporary();
    void RestoreSystemTaskbarPermanent();
    void HandleHotkeyAction(HotkeyAction action);
    void RefreshWinDigitTargets();
    void HandleWinDigitShortcut(int digit1Based, bool shiftHeld);
    void SyncIslandConfigFromDisk();
    void SnapForegroundWindow(int tileMode);

    void CreateTrayIcon();
    void RemoveTrayIcon();

    HINSTANCE m_hInst = nullptr;
    DockConfig m_config;
    Theme m_theme;
    WakeCallback m_onWake;

    HWND m_renderHwnd = nullptr;
    HWND m_inputHwnd = nullptr;
    HMONITOR m_monitor = nullptr;
    TrayNotification m_trayIcon;
    UINT m_shellHookMsg = 0;
    UINT m_secondInstanceWakeMsg = 0;
    bool m_secondInstanceWakePending = false;
    bool m_shellHookRegistered = false;
    bool m_startupUpgradeNotified = false;
    bool m_startupUpdateChecked = false;

    GraphicsDevice m_gfx;
    CompositionHost m_comp;
    GlassPlate m_plate;
    DockEffects m_effects;
    DockTooltip m_tooltip;
    DockPreviewWindow m_preview;
    DockMusicPopupWindow m_musicPopup;
    DockTrayPopupWindow m_trayPopup;
    DockCalendarPopupWindow m_calendarPopup;
    StackPopupWindow m_stackPopup;
    RecycleBin m_recycleBin;
    trash_image::Queue m_trashImages;
    uint64_t m_trashEpoch = 0;
    bool m_preparingTrashImage = false;
    WindowTracker m_windowTracker;
    TaskbarController m_taskbar;
    MediaSession m_mediaSession;
    bool m_pendingPlateCommit = false;
    bool m_pendingTaskbarCommit = false;
    bool m_pendingMenuScaleCommit = false;
    NotificationFeed m_notificationFeed;
    uint64_t m_wechatDetailUntil = 0;
    std::wstring m_lastWeChatTitle, m_lastWeChatBody;
    WeatherService m_weatherService;
    WallpaperManager m_wallpaperMgr;
    UpdateChecker m_updateChecker;
    std::mutex m_bugPushMutex;
    std::vector<BugReportEntry> m_pendingBugPushes;
    std::vector<BugReportEntry> m_pendingMyBugReplies;
    BugReportService m_bugService;
    ClipboardService m_clipboardService;
    FileIndexEngine m_fileIndex;
    DoubleCtrlMonitor m_doubleCtrl;
    std::unordered_map<std::wstring, uint64_t> m_itemLastWakeMs;
    bool m_quietHoursManuallyOverridden = false;
    bool m_lastPipeGameMode = false;
    std::wstring m_lastPipeMediaSig;
    ULONGLONG m_lastPipeMediaPushMs = 0;
    std::mutex m_islandPipeCmdMutex;
    std::vector<std::pair<std::wstring, bool>> m_pendingIslandBoolCmds;
    std::vector<std::pair<std::wstring, std::wstring>> m_pendingIslandStrCmds;
    IslandHubService m_islandHub;
    IslandProcessController m_islandProcess;
    bool m_lastIslandAlive = false;
    ContextMenuWindow m_contextMenu;
    SettingsWindow m_settings;
    OnboardingWindow m_onboarding;
    int m_onboardingDeferCount = 0;
    StageManager m_stageManager;
    StageSwitcherOverlay m_stageSwitcher;
    MenuBarWindow m_menuBar;
    std::vector<std::shared_ptr<MenuBarWindow>> m_secondaryMenuBars;
    std::vector<std::shared_ptr<SecondaryDockWindow>> m_secondaryDocks;
    IPhoneMirrorWindow m_iphoneMirror;
    SpotlightWindow m_spotlight;
    QuickSearchWindow m_quickSearch;
    GenieMinimizeOverlay m_genie;
    ControlCenterWindow m_controlCenter;
    MissionControlWindow m_missionControl;
    LaunchpadWindow m_launchpad;
    NotificationCenterWindow m_notificationCenter;
    DesktopWidgetsWindow m_desktopWidgets;
    DesktopBoxesWindow m_desktopBoxes;
    SnapPopupWindow m_snapPopup;
    DockFloatingTipWindow m_floatingTip;
    HotkeyManager m_hotkeys;
    std::array<uint64_t, 9> m_winDigitTargetIds{};
    DockDropTarget* m_dropTarget = nullptr;

    winrt::com_ptr<IDWriteTextFormat> m_musicTitleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_musicLyricFmt;
    std::wstring m_lastMusicSig;
    uint32_t m_lastMusicArtRev = 0;
    int m_lastClockMinuteKey = -1;
    int m_bgPollTick = 0;
    int m_workAreaRepairRetries = 0;
    std::unordered_map<HMONITOR, int> m_secondaryWorkAreaRepairRetries;
    uint64_t m_lastMonitorTopologySig = 0;

    wuc::ContainerVisual m_dockStage{nullptr};
    wuc::ContainerVisual m_reflectionsLayer{nullptr};
    wuc::CompositionRoundedRectangleGeometry m_reflectionClipGeo{nullptr};
    wuc::ContainerVisual m_itemsLayer{nullptr};
    wuc::ContainerVisual m_dragLayer{nullptr};
    std::vector<std::unique_ptr<ItemEntry>> m_items;
    std::vector<std::unique_ptr<ItemEntry>> m_offPrimaryItems;  // Item 8(b): 非主屏独立 Recent/Minimized 槽位（共享 GPU 表面，不挂入主屏视觉树）
    std::unordered_set<std::wstring> m_suppressedRecentKeys;
    std::unordered_map<uintptr_t, uint64_t> m_hwndAlertCooldownMs;
    std::unordered_set<uintptr_t> m_latchedFlashHwnds;
    std::unordered_map<std::wstring, notif_layout::RemoteReadWatchSnapshot> m_remoteReadWatches;

    float m_dpiScale = 1.0f;
    int m_monitorLeftPx = 0;
    int m_monitorTopPx = 0;
    int m_monitorRightPx = 1920;
    int m_monitorBottomPx = 1080;
    int m_windowLeftPx = 0;
    int m_windowTopPx = 860;
    int m_windowWidthPx = 1920;
    int m_windowHeightPx = 220;
    float m_containerDipW = 1920.0f;
    float m_containerDipH = 220.0f;

    bool m_pointerInside = false;
    bool m_trackingLeave = false;
    bool m_releasingCapture = false;
    float m_pointerDipX = 0.0f;
    float m_pointerDipY = 0.0f;
    int m_pressedIndex = -1;
    uint64_t m_nextActivationId = 0;
    uint64_t m_pressedId = 0;
    uint64_t m_middlePressedId = 0;
    uint64_t m_rightPressedId = 0;
    bool m_rightPressedBlank = false;

    uint64_t DisplayedActivationId(int index) const {
        if (index < 0 || static_cast<size_t>(index) >= m_items.size()) return 0;
        const auto& item = m_items[index];
        return item && item->displayedIndex == index ? item->activationId : 0;
    }
    uint64_t m_pressDownMs = 0;
    float m_pressStaleSec = 0.0f;
    dock_display::InputSurface m_inputSurface;
    RECT m_lastInputRectPx{};
    HWND m_lastInputInsertAfter = nullptr;
    uint64_t m_inputEpoch = 0;
    std::optional<uint64_t> m_hotkeyTransitionTick;
    unsigned m_hotkeyTransitionDepth = 0;
    DockLayoutResult m_layout{};

    // 悬停实时预览状态（支持主屏 + 任意副屏 Dock 统一共享预览窗）
    int m_previewCandidateIdx = -1;
    int m_previewShownIdx = -1;
    int m_previewSuppressedSlot = -1;
    HMONITOR m_previewSuppressedMon = nullptr;
    HMONITOR m_previewOwnerMon = nullptr;
    HMONITOR m_previewCandidateMon = nullptr;
    HMONITOR m_musicOwnerMon = nullptr;
    HMONITOR m_musicFailedMon = nullptr;
    float m_musicOwnerDpi = 1.0f;
    HMONITOR m_secHoverMon = nullptr;
    int m_secHoverToken = -1;
    int m_secHoverAnchorX = 0;
    int m_secHoverAnchorY = 0;
    int m_secHoverSideMode = 0;
    float m_secHoverDpi = 1.0f;
    float m_previewHoverSec = 0.0f;
    float m_previewGraceSec = 0.0f;

    // 拖入文件悬停 Spring-Loaded 窗口自动唤出状态
    int m_extDropHoverAppIdx = -1;
    int m_extDropHoverActivatedIdx = -1;
    uint64_t m_extDropHoverStartMs = 0;

    bool CanShowHoverPopup(HMONITOR mon) const;
    void DismissPreview(bool suppressUntilLeave = false);

    // 悬停音乐控制弹窗状态
    float m_musicHoverSec = 0.0f;
    float m_musicGraceSec = 0.0f;

    // 内部拖拽重排 / 拖出移除状态
    DragPhase m_dragPhase = DragPhase::None;
    std::unique_ptr<ItemEntry> m_draggedItem;
    float m_dragStartDipX = 0.0f;
    float m_dragStartDipY = 0.0f;
    float m_dragGrabOffsetX = 0.0f;
    float m_dragGrabOffsetY = 0.0f;
    float m_dragCurCenterDipX = 0.0f;
    float m_dragCurCenterDipY = 0.0f;
    float m_dragDrawSizeDip = 48.0f;
    float m_dragDrawWidthDip = 48.0f;
    float m_dragDrawHeightDip = 48.0f;
    int m_dragOriginalSlot = -1;
    int m_insertGapSlot = -1;
    bool m_dragDetached = false;
    bool m_draggingRightModule = false;
    bool m_draggingRecentItem = false;
    bool m_layoutStructureChanged = false;
    int m_lastRaisedHoverIdx = -1;
    Spring m_insertGapWidth{0.0f, 0.0f, 0.0f};
    Spring m_dragOpacity{1.0f, 0.0f, 1.0f};

    // 外部 OLE 拖放状态
    bool m_extDropActive = false;
    bool m_extDropOverTrash = false;
    int m_extDropTargetAppIdx = -1;
    uint64_t m_extDropTargetId = 0;
    float m_extDropStaleSec = 0.0f;
    HPOWERNOTIFY m_powerNotify = nullptr;
    HPOWERNOTIFY m_powerSchemeNotify = nullptr;
    bool m_wtsRegistered = false;
    int m_desktopIconHideRetries = 0;
    bool m_shellCallbacksReady = false;
    bool m_edgePollArmed = false;
    bool m_sessionLocked = false;
    bool m_systemSleeping = false;
    bool m_checkingOcclusion = false;
    bool m_syncingTopology = false;
    bool m_closingDisplays = false;
    bool m_routingScreenshots = false;
    bool m_recoveringDevice = false;
    bool m_shellRebindPending = false;
    bool m_shellMaintenancePending = false;
    bool m_flushingShell = false;
    uint64_t m_explorerGeneration = 0;
    bool m_displayRefreshPending = false;
    bool m_displayAvailable = true;
    bool m_updatingMonitor = false;
    bool m_changingDisplays = false;
    bool m_bootShellReady = true;
    int m_bootShellWaitTicks = 0;

    // Step(dt) 零堆分配复用缓冲与静止短路标记（#8 全功能满帧率优化）
    std::vector<DockSlotKind> m_stepKinds;
    std::vector<float> m_stepCustomWidths;
    std::vector<float> m_stepCenters;
    std::vector<DockSlotInput> m_stepInputs;
    bool m_dockForceLayoutPass = true;
    bool m_wasInsideIcons = false;

    // 智能隐藏 / 全屏避让 / LOL 游戏模式 / Genie 动画防顿挫状态
    bool m_occludedHide = false;
    bool m_screenshotPassThroughActive = false;
    HWND m_screenshotOverlayHwnd = nullptr;
    std::atomic<bool> m_fullscreenActive{false};
    std::atomic<bool> m_gameModeActive{false};
    bool m_deferredWindowSyncWhileGenie = false;
    int m_deferredInteractivePollTicks = 0;
    std::shared_ptr<audio_pulse::Watch> m_audioPulseWatch;
    void StartAudioPulseWatch();
    void PauseAudioPulseIfNeeded();
    void StopAudioPulseWatch();
    config_save_receipt::Warnings<DockConfig> m_saveWarnings;
    config_save_receipt::Throttle m_saveWarningThrottle;
    void PublishConfigSaveFailure(HWND hwnd,unsigned long error,
                                  config_save_receipt::Warnings<DockConfig>::Ticket attempt,
                                  const DockConfig& cfg);
    std::mutex m_saveMutex;
    std::condition_variable m_saveCv;
    std::condition_variable m_saveDoneCv;
    std::optional<DockConfig> m_pendingSaveConfig;
    uint64_t m_saveEpoch = 0;  // protected by m_saveMutex
    unsigned m_islandSyncBudget = 0;  // UI thread only
    bool m_saveInFlight = false;
    bool m_saveStop = false;
    std::thread m_saveThread;
    dock_hide_logic::DockRevealState m_revealState{};
    Spring m_hideProgress{0.0f, 0.0f, 0.0f};
    float m_measuredAnimFps = 0.0f;
    ULONGLONG m_lastHoverBgPollMs = 0;
    ULONGLONG m_windowSyncDeferStartMs = 0;
    bool m_deferredWindowSyncWhileHover = false;
    bool m_lastStageVisible = true;
    bool m_lastReflLayerVisible = true;
    bool m_stageVisCacheInit = false;
};
