#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "core/Spring.h"
#include "dock/DockCalendarPopupWindow.h"
#include "dock/DockEffects.h"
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
#include "ui/QuickSearchWindow.h"
#include "ui/SettingsWindow.h"
#include "ui/OneDriveBackupActions.h"
#include "ui/WidgetGalleryWindow.h"
#include "widgets/ProviderStore.h"
#include "ui/SnapPopupWindow.h"
#include "ui/SpotlightWindow.h"

class DockWindow {
public:
    using WakeCallback = std::function<void()>;

    DockWindow() = default;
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
    struct ItemEntry {
        DockSlotKind kind = DockSlotKind::Pinned;
        DockItemConfig config;
        ResolvedAppIdentity identity;
        std::wstring recentKey;
        HWND minimizedHwnd = nullptr;
        std::vector<TrackedWindow> windows;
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
    void ApplyTaskbarMode();
    void ApplySuiteModules(uint32_t mask = 0xFFFFFFFFu);
    void ApplyLiveConfig(const DockConfig& updated, bool persist);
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
    void RefreshTrashIcon(bool hasItems);
    void SyncRunningApps();
    void CheckOcclusion();
    void SyncMultiMonitorTopology();
    void SyncSecondaryDockSlots();
    int QuerySecondaryTopMenuReservePx(HMONITOR secMon) const;
    void EnqueueConfigSave(const DockConfig& cfg);
    void SaveConfigSync(const DockConfig& cfg);
    void ShutdownConfigSaveThread();
    MenuBarWindow::Callbacks MakeMenuBarCallbacks();
    HMONITOR ResolveActiveCursorMonitor(float& outDpiScale) const;
    void HandleSlotLeftClick(size_t hit, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor);
    void PollBackgroundFeeds();
    void DispatchPendingNotifications();
    void ActivateNotificationSource(const SystemNotificationItem& item);
    void TriggerAttentionForApp(const std::wstring& appName, const std::wstring& appId, int unreadHint = 0,
                                HWND targetHwnd = nullptr, const std::wstring& sessionHint = L"");
    void TriggerAttentionForHwndOrPid(HWND hwnd, DWORD pid, bool isShake = false);
    void ClearAttentionForHwndOrPid(HWND hwnd, DWORD pid);
    void ClearAttentionForItem(ItemEntry& item);
    void ReconcileRemoteReadAttention();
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
    void MinimizeHwndToDockWithGenie(HWND hwnd);
    void RestoreOrActivateWindow(HWND hwnd, int anchorCenterX = 0, int anchorEdgeY = 0,
                                 HMONITOR clickMonitor = nullptr, const std::wstring& appKey = {});
    void TriggerMinimizeTrailForHwnd(HWND hwnd);
    void TriggerMinimizeTrailForSlot(size_t slotIndex, HWND hwnd);

    // 内部拖拽重排 & 拖出移除（支持固定应用、运行中应用与右侧功能模块）
    void BeginDragFrom(size_t index, float dipX, float dipY);
    void UpdateDrag(float dipX, float dipY);
    void FinishDrag(bool commit);
    void CancelDrag();
    void SyncPinnedToConfig();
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
    void HandleExternalDrop(POINT screenPt, const std::vector<std::wstring>& paths);

    // 右键毛玻璃菜单、添加项目、音乐软件关联、启动台固定切换与自定义图标
    void ShowItemContextMenu(size_t index, int anchorScreenX, int anchorScreenY);
    void ShowGlobalContextMenu(int anchorScreenX, int anchorScreenY);
    void ShowPowerMenu(int anchorScreenX, int anchorScreenY);
    void PinRecentItem(size_t index);
    void UnpinItem(size_t index, bool withPuff, bool suppressRecent = false);
    void HideRecentItem(size_t index, bool withPuff);
    bool IsTargetPinned(const std::wstring& target) const;
    bool TogglePinFromLaunchpad(const DockItemConfig& cfg);
    void ChooseAndAddDockItem();
    void OpenAssociatedMusicPlayer();
    void AddWidgetFromGallery(const widget_gallery::WidgetDescriptor& descriptor,
                              widget_gallery::WidgetSize size, bool toDesktop);
    void ChoosePreferredMusicApp();
    void ResetPreferredMusicApp();
    void ChooseCustomIcon(const std::wstring& pinnedTarget);
    void ClearCustomIcon(const std::wstring& pinnedTarget);

    // 配套 macOS 套件模块切换
    void ToggleControlCenter();
    void ToggleControlPanel(ControlPanelMode mode, int anchorScreenX = -1);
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
                           DockTrayPopupWindow::AnchorSource anchorSource = DockTrayPopupWindow::AnchorSource::Dock);
    bool IsTrayAppPinned(const std::wstring& pinKey) const;
    void TogglePinTrayApp(const std::wstring& pinKey);
    void SetTrayCollapsed(bool collapsed);
    void ToggleNativeTaskbarTemporary();
    void RestoreSystemTaskbarPermanent();
    void HandleHotkeyAction(HotkeyAction action);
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
    NOTIFYICONDATAW m_trayIcon{};
    bool m_trayAdded = false;
    bool m_trayIconOwned = false;
    UINT m_shellHookMsg = 0;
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
    WindowTracker m_windowTracker;
    TaskbarController m_taskbar;
    MediaSession m_mediaSession;
    NotificationFeed m_notificationFeed;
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
    std::unordered_map<const void*, uint64_t> m_itemLastWakeMs;
    IslandHubService m_islandHub;
    IslandProcessController m_islandProcess;
    bool m_lastIslandAlive = false;
    ContextMenuWindow m_contextMenu;
    SettingsWindow m_settings;
    OneDriveBackupActions m_oneDriveBackup;
    StageManager m_stageManager;
    StageSwitcherOverlay m_stageSwitcher;
    MenuBarWindow m_menuBar;
    std::vector<std::unique_ptr<MenuBarWindow>> m_secondaryMenuBars;
    std::vector<std::unique_ptr<SecondaryDockWindow>> m_secondaryDocks;
    IPhoneMirrorWindow m_iphoneMirror;
    SpotlightWindow m_spotlight;
    QuickSearchWindow m_quickSearch;
    GenieMinimizeOverlay m_genie;
    ControlCenterWindow m_controlCenter;
    MissionControlWindow m_missionControl;
    LaunchpadWindow m_launchpad;
    NotificationCenterWindow m_notificationCenter;
    DesktopWidgetsWindow m_desktopWidgets;
    WidgetGalleryWindow m_widgetGallery;
    widget_providers::ProviderStore m_providerStore;
    DesktopBoxesWindow m_desktopBoxes;
    SnapPopupWindow m_snapPopup;
    DockFloatingTipWindow m_floatingTip;
    HotkeyManager m_hotkeys;
    DockDropTarget* m_dropTarget = nullptr;

    winrt::com_ptr<IDWriteTextFormat> m_musicTitleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_musicLyricFmt;
    std::wstring m_lastMusicSig;
    uint32_t m_lastMusicArtRev = 0;
    int m_lastClockMinuteKey = -1;
    int m_bgPollTick = 0;
    uint64_t m_lastMonitorTopologySig = 0;

    wuc::ContainerVisual m_dockStage{nullptr};
    wuc::ContainerVisual m_reflectionsLayer{nullptr};
    wuc::CompositionRoundedRectangleGeometry m_reflectionClipGeo{nullptr};
    wuc::ContainerVisual m_itemsLayer{nullptr};
    wuc::ContainerVisual m_dragLayer{nullptr};
    std::vector<std::unique_ptr<ItemEntry>> m_items;
    std::unordered_set<std::wstring> m_suppressedRecentKeys;
    std::unordered_map<uintptr_t, uint64_t> m_hwndAlertCooldownMs;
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
    const ItemEntry* m_pressedItemPtr = nullptr;
    uint64_t m_pressDownMs = 0;
    float m_pressStaleSec = 0.0f;
    RECT m_lastInputRectPx{};
    DockLayoutResult m_layout{};

    // 悬停实时预览状态
    int m_previewCandidateIdx = -1;
    int m_previewShownIdx = -1;
    int m_previewSuppressedSlot = -1;
    float m_previewHoverSec = 0.0f;
    float m_previewGraceSec = 0.0f;

    // 拖入文件悬停 Spring-Loaded 窗口自动唤出状态
    int m_extDropHoverAppIdx = -1;
    int m_extDropHoverActivatedIdx = -1;
    uint64_t m_extDropHoverStartMs = 0;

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
    const ItemEntry* m_extDropTargetAppPtr = nullptr;
    float m_extDropStaleSec = 0.0f;
    HPOWERNOTIFY m_powerNotify = nullptr;
    HPOWERNOTIFY m_powerSchemeNotify = nullptr;
    bool m_wtsRegistered = false;
    int m_desktopIconHideRetries = 0;

    // Step(dt) 零堆分配复用缓冲与静止短路标记（#8 全功能满帧率优化）
    std::vector<DockSlotKind> m_stepKinds;
    std::vector<float> m_stepCustomWidths;
    std::vector<float> m_stepCenters;
    std::vector<DockSlotInput> m_stepInputs;
    bool m_dockForceLayoutPass = true;
    bool m_wasInsideIcons = false;

    // 智能隐藏 / 全屏避让 / LOL 游戏模式 / Genie 动画防顿挫状态
    bool m_occludedHide = false;
    std::atomic<bool> m_fullscreenActive{false};
    std::atomic<bool> m_gameModeActive{false};
    bool m_deferredWindowSyncWhileGenie = false;
    int m_deferredInteractivePollTicks = 0;
    std::atomic<bool> m_stopAudioPulseThread{false};
    std::thread m_audioPulseThread;
    std::mutex m_saveMutex;
    std::condition_variable m_saveCv;
    std::condition_variable m_saveDoneCv;
    std::optional<DockConfig> m_pendingSaveConfig;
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
