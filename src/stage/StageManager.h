#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/Theme.h"
#include "core/Spring.h"
#include "shell/IconExtractor.h"
#include "shell/WindowTracker.h"
#include "stage/StageLogic.h"

class CompositionHost;
class GraphicsDevice;

// MacDock v3.3 120Hz~240Hz 原生高刷 3D 台前调度（Stage Manager）：
// • 直连 FrameClock VSync 主循环：卡片悬停 3D 回正放大、纵向重排顺滑位移、贴边抽屉弹性滑入滑出
// • 点击切换舞台时触发 120Hz~240Hz 全屏 GPU 3D 透视双向飞入飞出过渡动画（旧舞台侧倾退回左栏 + 新舞台展开飞入中央）
// • GPU ID2D1Bitmap1 纹理常驻缓存，单帧重绘 < 0.2ms；完整防死锁保护（IsHungAppWindow 守卫）
class StageManager {
public:
    StageManager() = default;
    StageManager(const StageManager&) = delete;
    StageManager& operator=(const StageManager&) = delete;
    ~StageManager();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    std::function<void()> onWakeAnimation = {});
    void Configure(bool enabled, bool autoHide, int maxGroups, HMONITOR monitor, float dpiScale,
                   const Theme& theme, bool menuBarVisible, bool useMacIcons = true);
    void ApplyTheme(const Theme& theme);
    void SetFullscreenHidden(bool hidden);
    // 问题 3 修复：当顶部菜单栏/右键菜单弹出时，严格让 3D 舞台退居菜单下方并柔化退让、禁止抢占 Z-order 或拦截点击
    void SetMenuOverlayActive(bool active, HWND menuHwnd);
    void ReleaseSurfaces();

    // 由 DockWindow::Step(dt) 以显示器原生 60~240Hz 驱动
    bool Step(float dt);

    void UpdateApps(const std::vector<TrackedApp>& apps);
    bool ActivateAppGroup(const std::wstring& appKey, bool addToStage = false, bool skipFlyAnim = false,
                          HWND preferredHwnd = nullptr);
    // Item 1：将左侧台前调度卡片拖入桌面后与当前前台应用合并同屏双窗并排显示（且不被自动最小化或右推）
    void MergeAndSnapCardWithForeground(const std::wstring& cardAppKey, bool placeDraggedOnLeft,
                                        activation_policy::WindowKey dragged,
                                        activation_policy::WindowKey foreground);
    // 注册已被快捷分屏贴靠的窗口，豁免台前调度 176 DIP 左避让右推
    void RegisterSnappedWindowExempt(HWND hwnd);
    void CheckAutoHide();
    void RestoreAllManagedWindows();

    bool IsEnabled() const { return m_enabled; }
    bool IsFlyAnimating() const { return m_fly.active; }
    bool WasRecentlyMinimizedByStage(HWND hwnd) const;
    static void EmergencyRestoreWindows();

private:
    struct CardAnimState {
        Spring yDip{10.0f, 0.0f, 10.0f};
        Spring hover{0.0f, 0.0f, 0.0f};   // 0 -> 1 悬停前探与 3D 透视微回正
        Spring appear{0.0f, 0.0f, 1.0f};  // 新卡片入场弹性缩放
        bool initialized = false;
    };

    struct GroupCard {
        std::wstring appKey;
        std::vector<std::wstring> memberKeys;
        std::wstring appName;
        std::wstring exePath;
        std::wstring aumid;
        std::vector<HWND> hwnds;
        activation_policy::WindowKey primary{};
        IconBitmap windowSnap;
        IconBitmap backWindowSnap;
        IconBitmap appIcon;
        IconBitmap secondaryAppIcon;
        winrt::com_ptr<ID2D1Bitmap1> gpuWinBmp;
        winrt::com_ptr<ID2D1Bitmap1> gpuBackBmp;
        winrt::com_ptr<ID2D1Bitmap1> gpuIconBmp;
        winrt::com_ptr<ID2D1Bitmap1> gpuSecIconBmp;
        uint64_t winSnapRev = 0;
        uint64_t backSnapRev = 0;
        uint64_t iconEpoch = 0;
        float xDip = 0.0f;
        float targetYDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 148.0f;
        float hDip = 112.0f;
        float hoverVal = 0.0f;
        float appearVal = 1.0f;
    };

    struct FlySwapAnim {
        bool active = false;
        bool restoreTriggered = false;
        bool waitingRestoreCommit = false;
        ULONGLONG restoreCommitStartMs = 0;
        float handoffFade = 1.0f;  // 1 -> 0 在真窗口已完全恢复后 45ms 内柔化淡出，零闪屏！
        Spring progress{0.0f, 0.0f, 1.0f};
        IconBitmap outSnap;
        IconBitmap inSnap;
        winrt::com_ptr<ID2D1Bitmap1> outGpuBmp;
        winrt::com_ptr<ID2D1Bitmap1> inGpuBmp;
        D2D1_RECT_F outStartPx{};
        D2D1_RECT_F outEndPx{};
        D2D1_RECT_F inStartPx{};
        D2D1_RECT_F inEndPx{};
        std::vector<HWND> pendingRestoreHwnds;
        std::vector<activation_policy::WindowKey> pendingKeys;
        activation_policy::Intent intent;
        std::wstring pendingTargetKey;
        std::wstring launchingKey;
    };

    static LRESULT CALLBACK StripWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK TriggerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK FlyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT HandleStripMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleTriggerMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool IsForegroundCompanionOfActiveStage(const TrackedApp& fgApp) const;
    void HandleDesktopBlankClickCheck();
    void CaptureLiveStageSnapshots();
    void RefreshExistingCardSnapshotsInPlace();
    void NudgeActiveStageWindowsAwayFromStrip();
    void SuppressDwmTransitionFor(HWND hwnd);
    void RestoreAllDwmTransitions();
    void CommitPendingWindows();
    void FinishFlySwapAndCommit();
    void RebuildCards();
    void ApplyStageVisibility();
    bool StartFlySwapTransition(const GroupCard& clickedCard, const TrackedApp& targetApp,
                                HWND preferredHwnd = nullptr);
    void Redraw();
    void RedrawFlyOverlay();
    void UpdateStripPlacement();
    void RequestWake();
    int HitTestCard(float lx, float ly) const;

    HWND m_stripHwnd = nullptr;
    HWND m_triggerHwnd = nullptr;
    HWND m_flyHwnd = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    std::function<void()> m_onWake;

    wuc::Desktop::DesktopWindowTarget m_target{nullptr};
    wuc::ContainerVisual m_root{nullptr};
    wuc::SpriteVisual m_canvas{nullptr};
    wuc::CompositionDrawingSurface m_surface{nullptr};

    wuc::Desktop::DesktopWindowTarget m_flyTarget{nullptr};
    wuc::ContainerVisual m_flyRoot{nullptr};
    wuc::SpriteVisual m_flyCanvas{nullptr};
    wuc::CompositionDrawingSurface m_flySurface{nullptr};
    int m_flyW = 0;
    int m_flyH = 0;
    int m_monLeftPx = 0;
    int m_monTopPx = 0;

    winrt::com_ptr<IDWriteTextFormat> m_badgeFmt;
    winrt::com_ptr<IDWriteTextFormat> m_tipFmt;

    bool m_enabled = false;
    bool m_fullscreenHidden = false;
    bool m_autoHide = true;
    bool m_useMacIcons = true;
    int m_maxGroups = 5;
    bool m_menuBarVisible = true;
    HMONITOR m_monitor = nullptr;
    float m_dpiScale = 1.0f;
    Theme m_theme{};
    int m_winW = 196;
    int m_winH = 560;
    float m_canvasHDip = 560.0f;
    float m_textFmtDpi = 0.0f;
    int m_surfaceW = 0;
    int m_surfaceH = 0;
    int m_flySurfaceW = 0;
    int m_flySurfaceH = 0;
    int m_stripScreenX = 0;
    int m_stripScreenY = 0;
    bool m_deferredUpdateAfterFly = false;
    std::vector<HWND> m_dwmSuppressedHwnds;

    bool m_stripHiddenByAutoHide = false;
    Spring m_stripHideProgress{0.0f, 0.0f, 0.0f};  // 0=完全展开, 1=平滑向左收起隐藏
    bool m_menuOverlayActive = false;
    HWND m_menuOverlayHwnd = nullptr;
    Spring m_menuDimOpacity{1.0f, 0.0f, 1.0f};     // 菜单栏下拉时柔和降至 0.42，视觉让位不抢焦
    uint64_t m_snapshotRev = 0;
    uint64_t m_iconEpoch = 1;
    std::wstring m_lastCardsSig;
    int m_lastStripX = 0;
    int m_lastStripY = 0;
    int m_lastStripW = 0;
    int m_lastStripH = 0;
    bool m_stripShownOnce = false;
    bool m_pointerOverStrip = false;
    ULONGLONG m_stripLeaveGraceUntilMs = 0;
    int m_hoverIndex = -1;
    int m_pressedCardIdx = -1;
    bool m_wasDesktopShellFg = false;
    bool m_desktopPrevLeftDown = false;
    bool m_desktopArmedLeftClick = false;

    StageSelectionLogic m_logic;
    std::vector<TrackedApp> m_apps;
    std::vector<GroupCard> m_cards;
    std::unordered_map<std::wstring, CardAnimState> m_cardAnims;
    std::unordered_map<std::wstring, ULONGLONG> m_cardAnimMissingSinceMs;
    FlySwapAnim m_fly;
    std::unordered_map<HWND, IconBitmap> m_liveWindowSnapshots;
    std::unordered_map<HWND, uint64_t> m_liveWindowSnapshotRevs;
    std::unordered_map<std::wstring, IconBitmap> m_iconCache;
    std::unordered_set<HWND> m_minimizedByUs;
    std::unordered_map<HWND,activation_policy::WindowKey> m_snappedBypassNudgeHwnds;
    std::unordered_map<HWND, ULONGLONG> m_recentlyMinimizedByStageMs;
    ULONGLONG m_lastCaptureMs = 0;
    ULONGLONG m_activationGraceUntilMs = 0;
    std::wstring m_pendingActiveKey;
    std::wstring m_prevActiveKey;

    // 拖拽台前调度卡片到桌面左右半屏双窗并排状态
    bool m_dragCardDown = false;
    bool m_draggingCard = false;
    int m_dragCardIdx = -1;
    std::wstring m_dragCardKey;
    activation_policy::WindowKey m_dragCardOwner{}, m_dragForeground{};
    POINT m_dragStartPt{};
};
