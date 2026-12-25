#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "core/Spring.h"
#include "dock/DockEffects.h"
#include "dock/DockDisplayLogic.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "dock/DockLayout.h"
#include "dock/DockTooltip.h"
#include "render/CompositionHost.h"
#include "render/GlassPlate.h"
#include "shell/AppBarExplorer.h"
#include "shell/DropTarget.h"

struct SecondaryDockSlotView {
    DockSlotKind kind = DockSlotKind::Pinned;
    uint64_t activationId = 0;
    int sourceToken = -1;  // >=0: 主 Dock m_items 索引; <=-2: m_offPrimaryItems[-(token+2)]
    std::wstring name;
    bool running = false;
    bool needsAttention = false;
    int unreadCount = 0;
    float badgeWidthDip = 0.0f;
    float badgeHeightDip = 0.0f;
    float customWidthDip = 0.0f;
    wuc::CompositionDrawingSurface iconSurface{nullptr};
    wuc::CompositionDrawingSurface badgeSurface{nullptr};
};

// 副屏独立常驻程序坞（用于「主副屏都显示」模式）：
// 零重提图标、零重复显存（直接共享主 Dock 的 DirectComposition GPU 绘制表面），
// 各自固定在所属副显示器，支持同款液态毛玻璃、高斯鱼眼弹簧放大、悬停实时预览、独立多屏应用过滤与防秒收触边滑出。
class SecondaryDockWindow {
public:
    struct Callbacks {
        std::function<void(int sourceToken, uint64_t activationId, int centerScreenX, int anchorScreenY, HMONITOR mon)> onLeftClick;
        std::function<void(int sourceToken, uint64_t activationId, HMONITOR mon)> onMiddleClick;
        std::function<void(int sourceToken, uint64_t activationId, int screenX, int screenY, HMONITOR mon)> onRightClick;
        std::function<void(int screenX, int screenY)> onGlobalRightClick;
        std::function<bool(POINT screenPt, const std::vector<std::wstring>& paths, int hitSourceToken,
                           uint64_t activationId, HMONITOR mon)>
            onFilesDropped;
        std::function<void(HMONITOR mon, int sourceToken, int anchorX, int anchorY, int sideMode, float dpiScale)>
            onHoverSlotChanged;
        std::function<void()> onWake;
    };

    SecondaryDockWindow() = default;
    SecondaryDockWindow(const SecondaryDockWindow&) = delete;
    SecondaryDockWindow& operator=(const SecondaryDockWindow&) = delete;
    ~SecondaryDockWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& comp, GraphicsDevice& gfx, HMONITOR monitor,
                    const DockConfig& config, const Theme& theme, Callbacks callbacks,
                    int topMenuReservePx = 0);
    void Shutdown();

    HMONITOR Monitor() const { return m_monitor; }
    float DpiScale() const { return m_dpiScale; }
    void UpdateConfigAndTheme(const DockConfig& config, const Theme& theme, int topMenuReservePx);
    void SyncSlots(const std::vector<SecondaryDockSlotView>& slots);
    void CheckOcclusion(bool globalGameMode, bool tempTaskbarVisible = false, HWND screenshotOverlay = nullptr);
    void PollEdgeReveal();
    bool ScreenshotPassThrough() const { return m_screenshotPassThrough; }
    bool NeedsEdgePoll() const {
        return AllowsHoverPopup() && !m_tempTaskbarVisible && m_occludedHide &&
               !m_revealState.revealActive && m_hideProgress.value > 0.45f;
    }
    void EnsureIndicatorHealthy() { m_effects.EnsureSurfacesHealthy(true); }
    bool Step(float dt, bool blockingPopup);
    void ResetInteractionAfterTransition(bool suspended) {
        if (m_inputSuspended == suspended) return;
        m_inputSuspended = suspended;
        CancelHoverAndPress();
        m_lastInputRectPx = {};
        if (suspended && m_inputHwnd && IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
        m_forceLayoutPass = true;
    }
    bool AllowsHoverPopup() const {
        return !m_inputSuspended && m_renderHwnd && m_displayAvailable && !m_resumeDisplayPending &&
               !m_slots.empty() &&
               !m_fullscreenActive && !m_screenshotPassThrough;
    }
    bool AllowsClick() const {
        return AllowsHoverPopup() && !IsRectEmpty(&m_lastInputRectPx) &&
               !m_inputSurface.shape.collapsed;
    }
    void SetExternalPreviewVisible(bool vis);
    bool IsPointInInteractiveZone(POINT screenPt) const;
    bool GetSlotScreenCenterByToken(int sourceToken, int& outX, int& outY) const;
    bool GetPlateScreenCenter(int& outX, int& outY) const;

private:
    struct MirrorSlotVisual {
        DockSlotKind kind = DockSlotKind::Pinned;
        uint64_t activationId = 0;
        int sourceToken = -1;
        std::wstring name;
        bool running = false;
        bool needsAttention = false;
        int unreadCount = 0;
        float badgeWidthDip = 0.0f;
        float badgeHeightDip = 0.0f;
        float customWidthDip = 0.0f;

        wuc::CompositionDrawingSurface srcSurface{nullptr};
        wuc::CompositionSurfaceBrush brush{nullptr};
        wuc::SpriteVisual visual{nullptr};
        wuc::SpriteVisual reflectionVisual{nullptr};
        wuc::SpriteVisual indicatorVisual{nullptr};
        wuc::SpriteVisual badgeVisual{nullptr};
        wuc::CompositionDrawingSurface srcBadgeSurface{nullptr};
        wuc::CompositionSurfaceBrush badgeBrush{nullptr};
        wuc::CompositionColorBrush separatorBrush{nullptr};

        Spring scale{1.0f, 0.0f, 1.0f};
        Spring pressDim{1.0f, 0.0f, 1.0f};
        Spring indicatorOpacity{0.0f, 0.0f, 0.0f};
        Spring badgeOpacity{0.0f, 0.0f, 0.0f};
    };

    static LRESULT CALLBACK RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK InputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleInputMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    struct FileTarget {
        int token = -1;
        uint64_t id = 0;
        DWORD effect = 0;
        bool operator==(const FileTarget&) const = default;
    };
    FileTarget QueryFileTarget(POINT pt) const;
    bool DispatchFileDrop(POINT pt, const std::vector<std::wstring>& paths, DWORD advertised);
    void CancelHoverAndPress();
    void CancelFileDrag();
    void SuspendDisplay(bool detached);
    void UpdateMonitorGeometry();
    void RebuildPlate();
    void ApplyLayout(const DockLayoutResult& layout);
    void SyncInputBounds(const DockLayoutResult& layout);
    void RegisterSecondaryAppBar();
    void UnregisterSecondaryAppBar();

    HINSTANCE m_hInst = nullptr;
    CompositionHost* m_comp = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    HMONITOR m_monitor = nullptr;
    DockConfig m_config;
    Theme m_theme;
    Callbacks m_callbacks;
    int m_topMenuReservePx = 0;

    HWND m_renderHwnd = nullptr;
    HWND m_inputHwnd = nullptr;
    wuc::Desktop::DesktopWindowTarget m_target{nullptr};
    wuc::ContainerVisual m_root{nullptr};
    wuc::ContainerVisual m_dockStage{nullptr};
    wuc::ContainerVisual m_reflectionsLayer{nullptr};
    wuc::CompositionRoundedRectangleGeometry m_reflectionClipGeo{nullptr};
    wuc::ContainerVisual m_itemsLayer{nullptr};

    GlassPlate m_plate;
    DockEffects m_effects;
    DockTooltip m_tooltip;

    std::vector<MirrorSlotVisual> m_slots;
    std::vector<DockSlotKind> m_stepKinds;
    std::vector<float> m_stepCustomWidths;
    std::vector<float> m_stepCenters;
    std::vector<DockSlotInput> m_stepInputs;
    DockLayoutResult m_layout{};

    float m_dpiScale = 1.0f;
    int m_monLeftPx = 0;
    int m_monTopPx = 0;
    int m_monRightPx = 1920;
    int m_monBottomPx = 1080;
    int m_winLeftPx = 0;
    int m_winTopPx = 860;
    int m_winWidthPx = 1920;
    int m_winHeightPx = 220;
    float m_containerDipW = 1920.0f;
    float m_containerDipH = 220.0f;

    bool m_pointerInside = false;
    bool m_trackingLeave = false;
    float m_pointerDipX = 0.0f;
    float m_pointerDipY = 0.0f;
    int m_pressedIndex = -1;
    uint64_t m_pressedId = 0;
    uint64_t m_middlePressedId = 0;
    uint64_t m_rightPressedId = 0;
    bool m_rightDown = false;
    float m_pressStaleSec = 0.0f;
    bool m_wasInsideIcons = false;
    bool m_forceLayoutPass = true;
    bool m_externalPreviewVisible = false;
    int m_lastReportedHoverToken = -1;
    dock_display::InputSurface m_inputSurface;
    RECT m_lastInputRectPx{};
    HWND m_lastInputInsertAfter = nullptr;
    bool m_settingGeometry = false;
    bool m_inputSuspended = false;
    uint64_t m_inputEpoch = 0;
    bool m_displayAvailable = false;
    bool m_resumeDisplayPending = false;

    bool m_appBarRegistered = false;
    bool m_appBarFullscreenPaused = false;
    bool m_inAppBarUpdate = false;
    bool m_pendingAppBarUpdate = false;
    uint64_t m_appBarEpoch = 0;
    AppBarExplorer m_appBarExplorer{};
    HWND m_appBarOwner = nullptr;
    bool m_recoverDuplicate = false;
    ULONGLONG m_lastAppBarCallbackMs = 0;
    RECT m_lastAppBarRect{};

    bool m_occludedHide = false;
    bool m_fullscreenActive = false;
    bool m_tempTaskbarVisible = false;
    bool m_screenshotPassThrough = false;
    HWND m_screenshotOverlayHwnd = nullptr;
    FileTarget m_pendingDrop{};
    bool m_extDropActive = false;
    float m_extDropStaleSec = 0.0f;
    DockDropTarget* m_dropTarget = nullptr;
    dock_hide_logic::DockRevealState m_revealState{};
    Spring m_hideProgress{0.0f, 0.0f, 0.0f};
};
