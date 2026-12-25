#include "pch.h"

#include "core/MathUtil.h"
#include "dock/SecondaryDockWindow.h"
#include "dock/DockDisplayLogic.h"
#include "shell/ActivationClick.h"
#include "shell/FullscreenDetector.h"
#include "shell/WorkAreaLogic.h"
#include "shell/TaskbarController.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kSecRenderClass[] = L"MacDockSecondaryRenderWnd";
constexpr wchar_t kSecInputClass[] = L"MacDockSecondaryInputWnd";
constexpr UINT kSecAppBarMsg = WM_APP + 39;

float ComputeSecContainerThicknessDip(const DockConfig& cfg) {
    const float maxIcon = cfg.iconSize * std::max(1.0f, cfg.magnification);
    return std::max(168.0f, maxIcon + cfg.paddingY * 2.0f + cfg.bottomMargin + 68.0f);
}

void EnableSecondaryHostBackdrop(HWND hwnd) {
    if (!hwnd) return;
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    const BOOL hostBackdrop = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &hostBackdrop, sizeof(hostBackdrop)))) {
        return;
    }

    struct AccentPolicy {
        int AccentState;
        int AccentFlags;
        uint32_t GradientColor;
        int AnimationId;
    };
    struct WinCompAttrData {
        int Attribute;
        PVOID Data;
        SIZE_T SizeOfData;
    };
    using SetWcaFn = BOOL(WINAPI*)(HWND, WinCompAttrData*);
    static SetWcaFn fn = []() -> SetWcaFn {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        return u32 ? reinterpret_cast<SetWcaFn>(GetProcAddress(u32, "SetWindowCompositionAttribute")) : nullptr;
    }();
    if (fn) {
        AccentPolicy policy{5 /* ACCENT_ENABLE_HOSTBACKDROP */, 2, 0, 0};
        WinCompAttrData data{19 /* WCA_ACCENT_POLICY */, &policy, sizeof(policy)};
        fn(hwnd, &data);
    }
}

}  // namespace

static DWORD QuerySecTokenIntegrityRid(HANDLE hProc) {
    if (!hProc) return 0;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &tok) || !tok) return 0;
    DWORD len = 0;
    GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
        if (GetTokenInformation(tok, TokenIntegrityLevel, til, len, &len) && til->Label.Sid) {
            const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
            if (subCnt > 0) rid = *GetSidSubAuthority(til->Label.Sid, subCnt - 1);
        }
    }
    CloseHandle(tok);
    return rid;
}

static bool IsSecIntegrityHigherThanExplorer() {
    const DWORD selfRid = QuerySecTokenIntegrityRid(GetCurrentProcess());
    if (selfRid == 0) return false;
    HWND shellHwnd = GetShellWindow();
    DWORD shellPid = 0;
    if (shellHwnd) GetWindowThreadProcessId(shellHwnd, &shellPid);
    if (shellPid == 0) return false;
    DWORD shellRid = 0;
    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid)) {
        shellRid = QuerySecTokenIntegrityRid(hp);
        CloseHandle(hp);
    }
    return (shellRid != 0) && (selfRid > shellRid);
}

SecondaryDockWindow::~SecondaryDockWindow() {
    Shutdown();
}

void SecondaryDockWindow::Shutdown() {
    UnregisterSecondaryAppBar();
    ++m_appBarEpoch;
    m_appBarRegistered = false;
    m_appBarExplorer = {};
    m_appBarOwner = nullptr;
    m_recoverDuplicate = false;
    m_lastAppBarRect = {};
    m_lastAppBarCallbackMs = 0;
    m_pendingAppBarUpdate = false;
    m_appBarFullscreenPaused = false;
    if (m_dropTarget) {
        m_dropTarget->Detach();
        if (m_inputHwnd) RevokeDragDrop(m_inputHwnd);
        m_dropTarget->Release();
        m_dropTarget = nullptr;
    }
    m_extDropActive = false;
    m_extDropStaleSec = 0.0f;
    m_inputSuspended = false;
    m_displayAvailable = false;
    m_resumeDisplayPending = false;
    m_settingGeometry = false;
    m_pointerInside = m_trackingLeave = m_wasInsideIcons = false;
    m_occludedHide = m_fullscreenActive = m_externalPreviewVisible = false;
    m_tempTaskbarVisible = m_screenshotPassThrough = false;
    m_screenshotOverlayHwnd = nullptr;
    m_pressedIndex = -1;
    m_pressedId = m_middlePressedId = m_rightPressedId = 0;
    m_rightDown = false;
    m_pendingDrop = {};
    m_revealState = {};
    m_lastInputInsertAfter = nullptr;
    m_lastInputRectPx = {};
    m_lastReportedHoverToken = -1;
    m_slots.clear();
    m_target = nullptr;
    m_root = nullptr;
    m_dockStage = nullptr;
    m_reflectionsLayer = nullptr;
    m_reflectionClipGeo = nullptr;
    m_itemsLayer = nullptr;
    if (m_inputHwnd) {
        DestroyWindow(m_inputHwnd);
        m_inputHwnd = nullptr;
    }
    if (m_renderHwnd) {
        DestroyWindow(m_renderHwnd);
        m_renderHwnd = nullptr;
    }
}

void SecondaryDockWindow::Initialize(HINSTANCE hInst, CompositionHost& comp, GraphicsDevice& gfx,
                                     HMONITOR monitor, const DockConfig& config, const Theme& theme,
                                     Callbacks callbacks, int topMenuReservePx) {
    Shutdown();
    m_hInst = hInst;
    m_comp = &comp;
    m_gfx = &gfx;
    m_monitor = monitor;
    m_config = config;
    m_theme = theme;
    m_callbacks = std::move(callbacks);
    m_topMenuReservePx = topMenuReservePx;

    WNDCLASSEXW rwc{};
    rwc.cbSize = sizeof(rwc);
    rwc.hInstance = hInst;
    rwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    rwc.lpfnWndProc = &SecondaryDockWindow::RenderWndProc;
    rwc.lpszClassName = kSecRenderClass;
    RegisterClassExW(&rwc);

    WNDCLASSEXW iwc{};
    iwc.cbSize = sizeof(iwc);
    iwc.hInstance = hInst;
    iwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    iwc.lpfnWndProc = &SecondaryDockWindow::InputWndProc;
    iwc.lpszClassName = kSecInputClass;
    RegisterClassExW(&iwc);

    // 副屏渲染层严格对齐主屏：绝不对 WS_EX_NOREDIRECTIONBITMAP 窗口调用 SetLayeredWindowAttributes（会破坏副屏 DWM MPO / 硬件指针合成平面）
    m_renderHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
            WS_EX_NOACTIVATE,
        kSecRenderClass, L"MacDockSecondaryRender", WS_POPUP, 0, 0, 400, 160, nullptr, nullptr, hInst, this);
    if (!m_renderHwnd) return;
    EnableSecondaryHostBackdrop(m_renderHwnd);

    m_inputHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kSecInputClass, L"MacDockSecondaryInput", WS_POPUP, 0, 0, 200, 48, nullptr, nullptr, hInst, this);
    if (m_inputHwnd) {
        SetLayeredWindowAttributes(m_inputHwnd, 0, 1, LWA_ALPHA);
        // 放行 UIPI 跨权限拖放消息并允许从桌面/文件夹/磁盘直接拖入文件到副屏 Dock！
        ChangeWindowMessageFilterEx(m_inputHwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(m_inputHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(m_inputHwnd, 0x0049 /*WM_COPYGLOBALDATA*/, MSGFLT_ALLOW, nullptr);
        DragAcceptFiles(m_inputHwnd, TRUE);
        if (!IsSecIntegrityHigherThanExplorer()) {
            DropCallbacks cbs;
            cbs.onDragOver = [this](POINT pt, const std::vector<std::wstring>&) -> DWORD {
                m_pendingDrop = {};
                if (!AllowsHoverPopup()) return DROPEFFECT_NONE;
                m_pointerDipX = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
                m_pointerDipY = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
                m_pointerInside = true;
                m_extDropActive = true;
                m_extDropStaleSec = 0.0f;
                m_revealState.revealActive = true;
                m_revealState.hideCooldownSec = 0.0f;
                m_pendingDrop = QueryFileTarget(pt);
                const DWORD effect = m_pendingDrop.effect;
                if (m_callbacks.onWake) m_callbacks.onWake();
                return effect;
            };
            cbs.onDragLeave = [this]() {
                m_pendingDrop = {};
                m_extDropActive = false;
                m_extDropStaleSec = 0.0f;
                m_pointerInside = false;
                if (m_callbacks.onWake) m_callbacks.onWake();
            };
            cbs.onCopy = [this](POINT pt, const std::vector<std::wstring>& paths) {
                m_extDropActive = false;
                m_extDropStaleSec = 0.0f;
                m_pointerInside = false;
                return DispatchFileDrop(pt, paths, DROPEFFECT_COPY);
            };
            cbs.onMove = [this](POINT pt, const std::vector<std::wstring>& paths) {
                m_extDropActive = false;
                m_extDropStaleSec = 0.0f;
                m_pointerInside = false;
                return DispatchFileDrop(pt, paths, DROPEFFECT_MOVE);
            };
            m_dropTarget = new DockDropTarget(std::move(cbs));
            if (FAILED(RegisterDragDrop(m_inputHwnd, m_dropTarget))) {
                m_dropTarget->Release();
                m_dropTarget = nullptr;
            }
        }
    }

    auto compositor = m_comp->GetCompositor();
    m_target = m_comp->CreateWindowTarget(m_renderHwnd, true);
    m_root = compositor.CreateContainerVisual();
    m_root.RelativeSizeAdjustment({1.0f, 1.0f});
    m_target.Root(m_root);

    m_dockStage = compositor.CreateContainerVisual();
    m_dockStage.RelativeSizeAdjustment({1.0f, 1.0f});
    m_root.Children().InsertAtTop(m_dockStage);

    m_plate.Initialize(*m_comp);
    m_dockStage.Children().InsertAtTop(m_plate.Root());

    m_reflectionsLayer = compositor.CreateContainerVisual();
    m_reflectionsLayer.RelativeSizeAdjustment({1.0f, 1.0f});
    m_reflectionClipGeo = compositor.CreateRoundedRectangleGeometry();
    m_reflectionsLayer.Clip(compositor.CreateGeometricClip(m_reflectionClipGeo));
    m_dockStage.Children().InsertAtTop(m_reflectionsLayer);

    m_itemsLayer = compositor.CreateContainerVisual();
    m_itemsLayer.RelativeSizeAdjustment({1.0f, 1.0f});
    m_dockStage.Children().InsertAtTop(m_itemsLayer);

    UpdateMonitorGeometry();
    const Theme effSecTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_effects.Initialize(*m_comp, m_dpiScale, effSecTheme);
    m_effects.SetIndicatorStyle(m_config.indicatorStyle);
    RebuildPlate();
    m_tooltip.Initialize(*m_comp, *m_gfx, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_root.Children().InsertAtTop(m_tooltip.Root());
    // Wait for SyncSlots to present a complete layout and a matching input rectangle.
    RegisterSecondaryAppBar();
}

void SecondaryDockWindow::CancelHoverAndPress() {
    ++m_inputEpoch;
    m_inputSurface.passive = {};
    m_pressedIndex = -1;
    m_pressedId = 0;
    m_middlePressedId = m_rightPressedId = 0;
    m_rightDown = false;
    CancelFileDrag();
    m_pressStaleSec = 0.0f;
    if (m_inputHwnd && GetCapture() == m_inputHwnd) ReleaseCapture();
    m_pointerInside = m_trackingLeave = m_wasInsideIcons = false;
    m_revealState = {};
    m_externalPreviewVisible = false;
    if (m_lastReportedHoverToken != -1 && m_callbacks.onHoverSlotChanged) {
        m_callbacks.onHoverSlotChanged(m_monitor, -1, 0, 0, 0, m_dpiScale);
    }
    m_lastReportedHoverToken = -1;
    m_tooltip.HideImmediately();
}

void SecondaryDockWindow::CancelFileDrag() {
    // Abort the negotiation itself, not just the visuals. A late DragOver/Drop
    // from before a screen transition must not acquire a different target.
    if (m_dropTarget) m_dropTarget->CancelDragSession();
    m_pendingDrop = {};
    if (m_extDropActive) {
        m_extDropActive = false;
        m_extDropStaleSec = 0.0f;
        m_pointerInside = false;
        m_forceLayoutPass = true;
    }
}

void SecondaryDockWindow::SuspendDisplay(bool detached) {
    // A failed move can leave a transparent input HWND on the old monitor.
    // Geometry recovery and showing the pair are separate: WM_DPICHANGED may
    // arrive first, or a screen capture may need to defer the actual show.
    const bool wasAvailable = m_displayAvailable;
    m_displayAvailable = false;
    m_resumeDisplayPending = true;
    if (wasAvailable) {
        CancelHoverAndPress();
        m_lastInputRectPx = {};
        m_lastInputInsertAfter = nullptr;
        if (m_inputHwnd) ShowWindow(m_inputHwnd, SW_HIDE);
        if (m_renderHwnd) ShowWindow(m_renderHwnd, SW_HIDE);
        if (m_callbacks.onWake) m_callbacks.onWake();
    }
    if (detached && m_appBarRegistered) UnregisterSecondaryAppBar();
}

void SecondaryDockWindow::UpdateMonitorGeometry() {
    if (!m_monitor || !m_renderHwnd) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(m_monitor, &mi) || IsRectEmpty(&mi.rcMonitor)) {
        SuspendDisplay(true);
        return;
    }

    UINT dpiX = 96, dpiY = 96;
    if (FAILED(GetDpiForMonitor(m_monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) || dpiX == 0) {
        dpiX = static_cast<UINT>(std::lround(96.0f * m_dpiScale));
    }
    const RECT previous{m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx};
    const float nextScale = static_cast<float>(dpiX) / 96.0f;
    if (m_displayAvailable && (nextScale != m_dpiScale || !EqualRect(&previous, &mi.rcMonitor))) {
        CancelHoverAndPress();
    }
    m_dpiScale = nextScale;

    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    m_monRightPx = mi.rcMonitor.right;
    m_monBottomPx = mi.rcMonitor.bottom;
    const int monW = std::max(320, m_monRightPx - m_monLeftPx);
    const int monH = std::max(240, m_monBottomPx - m_monTopPx);

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const float thickDip = ComputeSecContainerThicknessDip(m_config);
    const int thickPx = std::max(120, static_cast<int>(std::ceil(thickDip * m_dpiScale)));

    if (ori == DockOrientation::Bottom) {
        m_winLeftPx = m_monLeftPx;
        m_winWidthPx = monW;
        m_winHeightPx = std::min(monH, thickPx);
        m_winTopPx = m_monBottomPx - m_winHeightPx;
    } else if (ori == DockOrientation::Top) {
        const int topOff = (m_config.menuBarEnabled && !m_config.menuBarAutoHide)
                               ? (m_topMenuReservePx > 0 ? m_topMenuReservePx
                                                         : static_cast<int>(std::ceil(28.0f * m_dpiScale)))
                               : 0;
        m_winLeftPx = m_monLeftPx;
        m_winWidthPx = monW;
        m_winHeightPx = std::min(monH, thickPx);
        m_winTopPx = m_monTopPx + topOff;
    } else if (ori == DockOrientation::Left) {
        m_winLeftPx = m_monLeftPx;
        m_winTopPx = m_monTopPx;
        m_winWidthPx = std::min(monW, thickPx);
        m_winHeightPx = monH;
    } else {
        m_winWidthPx = std::min(monW, thickPx);
        m_winLeftPx = m_monRightPx - m_winWidthPx;
        m_winTopPx = m_monTopPx;
        m_winHeightPx = monH;
    }

    m_containerDipW = static_cast<float>(m_winWidthPx) / m_dpiScale;
    m_containerDipH = static_cast<float>(m_winHeightPx) / m_dpiScale;
    RECT current{};
    const RECT desired{m_winLeftPx, m_winTopPx, m_winLeftPx + m_winWidthPx, m_winTopPx + m_winHeightPx};
    if (!GetWindowRect(m_renderHwnd, &current) || !EqualRect(&current, &desired)) {
        // Moving a per-monitor-aware HWND can synchronously deliver WM_DPICHANGED.
        m_settingGeometry = true;
        const BOOL moved = SetWindowPos(m_renderHwnd, nullptr, m_winLeftPx, m_winTopPx,
                                        m_winWidthPx, m_winHeightPx, SWP_NOACTIVATE | SWP_NOZORDER);
        m_settingGeometry = false;
        if (!moved) {
            SuspendDisplay(false);
            return;
        }
        m_lastInputRectPx = {};
    }
    m_displayAvailable = true;
    m_forceLayoutPass = true;
    // 立即计算并提交首帧布局与副屏输入窗位置，确保即使主消息循环处于低功耗休眠态，副屏程序坞与点击热区也 100% 即刻可见可点！
    if (!m_slots.empty() && m_containerDipW > 32.0f && m_containerDipH > 32.0f) {
        m_stepInputs.assign(m_slots.size(), DockSlotInput{});
        for (size_t i = 0; i < m_slots.size(); ++i) {
            m_stepInputs[i].kind = m_slots[i].kind;
            m_stepInputs[i].scale = std::max(0.5f, m_slots[i].scale.value);
            m_stepInputs[i].appearance = 1.0f;
            m_stepInputs[i].customWidth = m_slots[i].customWidthDip;
            m_slots[i].indicatorOpacity.Snap(m_slots[i].running ? 1.0f : 0.0f);
            m_slots[i].badgeOpacity.Snap(m_slots[i].needsAttention ? 1.0f : 0.0f);
        }
        m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config);
        ApplyLayout(m_layout);
        SyncInputBounds(m_layout);
    }
    if (m_callbacks.onWake) m_callbacks.onWake();
}

void SecondaryDockWindow::RebuildPlate() {
    if (!m_comp || !m_gfx || !m_displayAvailable) return;
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    PlateMetrics pm;
    pm.vertical = DockLayout::IsVertical(ori);
    pm.thickness = static_cast<int>(std::lround((m_config.iconSize + m_config.paddingY * 2.0f) * m_dpiScale));
    pm.radius = std::round(m_config.cornerRadius * m_dpiScale);
    pm.blurSigma = m_config.blurRadius * m_dpiScale;
    pm.shadowSigma = std::max(3.0f, 7.2f * m_dpiScale);
    pm.shadowOffsetY = std::round(3.0f * m_dpiScale);
    pm.hairline = std::max(1, static_cast<int>(std::lround(1.0f * m_dpiScale)));
    pm.maxLength = pm.vertical ? m_winHeightPx : m_winWidthPx;
    pm.glassEnabled = m_config.dockGlassEnabled;
    pm.tintStyle = m_config.dockTintStyle;
    pm.stylePreset = m_config.dockTheme;
    m_plate.Rebuild(pm, m_theme.WithGlassOpacity(m_config.glassOpacity));
    const Theme effSecTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_effects.RebuildResources(m_dpiScale, effSecTheme);
    m_effects.SetIndicatorStyle(m_config.indicatorStyle);
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_forceLayoutPass = true;
    // 立即计算并提交首帧布局与副屏输入窗位置，确保即使主消息循环处于低功耗休眠态，副屏程序坞与点击热区也 100% 即刻可见可点！
    if (!m_slots.empty() && m_containerDipW > 32.0f && m_containerDipH > 32.0f) {
        m_stepInputs.assign(m_slots.size(), DockSlotInput{});
        for (size_t i = 0; i < m_slots.size(); ++i) {
            m_stepInputs[i].kind = m_slots[i].kind;
            m_stepInputs[i].scale = std::max(0.5f, m_slots[i].scale.value);
            m_stepInputs[i].appearance = 1.0f;
            m_stepInputs[i].customWidth = m_slots[i].customWidthDip;
            m_slots[i].indicatorOpacity.Snap(m_slots[i].running ? 1.0f : 0.0f);
            m_slots[i].badgeOpacity.Snap(m_slots[i].needsAttention ? 1.0f : 0.0f);
        }
        m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config);
        ApplyLayout(m_layout);
        SyncInputBounds(m_layout);
    }
    if (m_callbacks.onWake) m_callbacks.onWake();
}

void SecondaryDockWindow::UpdateConfigAndTheme(const DockConfig& config, const Theme& theme,
                                               int topMenuReservePx) {
    m_config = config;
    m_theme = theme;
    m_topMenuReservePx = topMenuReservePx;
    UpdateMonitorGeometry();
    RebuildPlate();
    for (auto& s : m_slots) {
        if (s.kind == DockSlotKind::Separator && s.separatorBrush) {
            s.separatorBrush.Color(m_theme.separator.ToWinRT());
        }
    }
    RegisterSecondaryAppBar();
    // Item 18：配置变更（如开启/关闭自动隐藏、智能避让、最大化隐藏）后立即重算副屏遮挡与隐藏状态并唤醒帧钟
    CheckOcclusion(false, m_tempTaskbarVisible,
                   m_monitor ? workarea_logic::FindActiveScreenshotOverlayWindow(m_monitor) : nullptr);
    if (m_callbacks.onWake) m_callbacks.onWake();
}

void SecondaryDockWindow::RegisterSecondaryAppBar() {
    if (m_inAppBarUpdate) {
        m_pendingAppBarUpdate = true;
        return;
    }
    if (!m_renderHwnd || !m_monitor || !m_displayAvailable) return;
    const bool effDockHideMax = dock_hide_logic::EffectiveDockHideOnMaximized(
        m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool wantReserve =
        ((m_config.taskbarMode == L"appbar") || m_config.dockReserveWorkArea) && !m_config.alwaysAutoHide &&
        !m_config.smartHide && !effDockHideMax;
    if (!wantReserve) {
        UnregisterSecondaryAppBar();
        return;
    }
    // A display mode change while gaming must not remove/re-add the AppBar
    // and cause maximized windows or desktop icons to shuffle.
    m_pendingAppBarUpdate = true;
    if (m_fullscreenActive || m_appBarFullscreenPaused) return;

    // LOCAL-315: Explorer owns registrations. A restart can be dispatched
    // inside any SHAppBarMessage; never commit the previous shell's result.
    const auto shell = AppBarExplorer::Current();
    if (!shell.Ready()) return;
    if ((m_appBarRegistered || m_recoverDuplicate) &&
        (m_appBarExplorer != shell || m_appBarOwner != m_renderHwnd)) {
        m_appBarRegistered = false;
        m_appBarExplorer = {};
        m_appBarOwner = nullptr;
        m_recoverDuplicate = false;
        m_lastAppBarRect = {};
    }
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(m_monitor, &mi) || IsRectEmpty(&mi.rcMonitor)) return;

    m_inAppBarUpdate = true;
    m_pendingAppBarUpdate = false;
    struct FinishUpdate {
        bool& active;
        bool& retry;
        bool completed = false;
        ~FinishUpdate() { active = false; if (!completed) retry = true; }
    } update{m_inAppBarUpdate, m_pendingAppBarUpdate};
    const auto epoch = m_appBarEpoch;
    const HWND owner = m_renderHwnd;
    const auto ready = [&] {
        return epoch == m_appBarEpoch && owner == m_renderHwnd && !m_pendingAppBarUpdate &&
               m_displayAvailable && !m_fullscreenActive && !m_appBarFullscreenPaused && shell.Ready();
    };
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = m_renderHwnd;
    abd.uCallbackMessage = kSecAppBarMsg;
    if (!m_appBarRegistered) {
        if (!ready()) return;
        if (!SHAppBarMessage(ABM_NEW, &abd)) {
            // A late TaskbarCreated can invalidate a just-established registration.
            // Never assume NEW failed because of duplication. A single cleanup
            // attempt requires proof of our own prior NEW in this same shell.
            if (m_recoverDuplicate && m_appBarOwner == owner && m_appBarExplorer == shell && ready()) {
                m_recoverDuplicate = false;
                APPBARDATA stale{};
                stale.cbSize = sizeof(stale);
                stale.hWnd = owner;
                if (!SHAppBarMessage(ABM_REMOVE, &stale) || !ready()) return;
                m_appBarOwner = nullptr;
                m_appBarExplorer = {};
            }
            return;  // normal idle check retries NEW
        }
        if (owner != m_renderHwnd) return;
        if (epoch != m_appBarEpoch) {
            // A delayed TaskbarCreated can reenter the very first successful
            // NEW. Keep only its receipt: on the next pass both HWND and
            // Explorer identity must still match before duplicate repair.
            m_recoverDuplicate = true;
            m_appBarExplorer = shell;
            m_appBarOwner = owner;
            return;
        }
        m_recoverDuplicate = false;
        m_appBarRegistered = true;
        m_appBarExplorer = shell;
        m_appBarOwner = owner;
    }

    const int reservePx = static_cast<int>(
        std::ceil((m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 4.0f) * m_dpiScale));
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    RECT rc = mi.rcMonitor;
    if (ori == DockOrientation::Bottom) {
        abd.uEdge = ABE_BOTTOM;
        rc.top = rc.bottom - reservePx;
    } else if (ori == DockOrientation::Top) {
        abd.uEdge = ABE_TOP;
        rc.top = mi.rcMonitor.top + m_topMenuReservePx;
        rc.bottom = rc.top + reservePx;
    } else if (ori == DockOrientation::Left) {
        abd.uEdge = ABE_LEFT;
        rc.right = rc.left + reservePx;
    } else {
        abd.uEdge = ABE_RIGHT;
        rc.left = rc.right - reservePx;
    }
    abd.rc = rc;
    if (!ready() || !SHAppBarMessage(ABM_QUERYPOS, &abd) || !ready()) return;
    if (abd.uEdge == ABE_BOTTOM) abd.rc.top = abd.rc.bottom - reservePx;
    else if (abd.uEdge == ABE_TOP) abd.rc.bottom = abd.rc.top + reservePx;
    else if (abd.uEdge == ABE_LEFT) abd.rc.right = abd.rc.left + reservePx;
    else abd.rc.left = abd.rc.right - reservePx;
    // Compare like with like: the Shell can offset the proposed edge around another AppBar.
    const RECT adjusted = abd.rc;
    if (!EqualRect(&adjusted, &m_lastAppBarRect)) {
        if (!SHAppBarMessage(ABM_SETPOS, &abd) || !ready()) return;
        m_lastAppBarRect = adjusted;
        TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
    }
    update.completed = true;
}

void SecondaryDockWindow::UnregisterSecondaryAppBar() {
    if (m_inAppBarUpdate) {
        m_pendingAppBarUpdate = true;
        return;
    }
    m_pendingAppBarUpdate = false;
    if ((!m_appBarRegistered && !m_recoverDuplicate) || !m_renderHwnd) return;
    const auto shell = AppBarExplorer::Current();
    if (!shell.Ready()) {
        // Keep an unacknowledged removal retryable for the next normal occlusion check.
        m_pendingAppBarUpdate = true;
        return;
    }

    m_inAppBarUpdate = true;
    struct Reset { bool& active; ~Reset() { active = false; } } reset{m_inAppBarUpdate};
    const bool owned = (m_appBarExplorer == shell && m_appBarOwner == m_renderHwnd);
    if (owned) {
        const auto epoch = m_appBarEpoch;
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = m_renderHwnd;
        if (!SHAppBarMessage(ABM_REMOVE, &abd) || epoch != m_appBarEpoch || m_appBarOwner != m_renderHwnd) {
            m_pendingAppBarUpdate = true;
            return;
        }
    }
    m_appBarRegistered = false;
    m_appBarExplorer = {};
    m_appBarOwner = nullptr;
    m_recoverDuplicate = false;
    m_lastAppBarRect = {};
    if (owned && m_monitor && m_displayAvailable && shell.Ready()) {
        TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
    }
}

void SecondaryDockWindow::SyncSlots(const std::vector<SecondaryDockSlotView>& slots) {
    if (!m_comp || !m_itemsLayer || !m_reflectionsLayer) return;
    auto compositor = m_comp->GetCompositor();

    const bool firstLayout = m_slots.empty() && !slots.empty();
    const bool countChanged = (m_slots.size() != slots.size());
    bool kindMismatch = countChanged;
    if (!kindMismatch) {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (m_slots[i].kind != slots[i].kind) {
                kindMismatch = true;
                break;
            }
        }
    }

    if (kindMismatch) {
        m_itemsLayer.Children().RemoveAll();
        m_reflectionsLayer.Children().RemoveAll();
        m_slots.clear();
        m_slots.resize(slots.size());
        for (size_t i = 0; i < slots.size(); ++i) {
            auto& dst = m_slots[i];
            dst.kind = slots[i].kind;
            dst.visual = compositor.CreateSpriteVisual();
            if (dst.kind == DockSlotKind::Separator) {
                dst.separatorBrush = compositor.CreateColorBrush(m_theme.separator.ToWinRT());
                dst.visual.Brush(dst.separatorBrush);
                m_itemsLayer.Children().InsertAtTop(dst.visual);
            } else {
                dst.brush = compositor.CreateSurfaceBrush();
                dst.brush.Stretch(wuc::CompositionStretch::Fill);
                dst.brush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
                dst.visual.Brush(dst.brush);

                dst.reflectionVisual = compositor.CreateSpriteVisual();
                dst.reflectionVisual.Brush(dst.brush);
                dst.reflectionVisual.IsVisible(false);
                m_reflectionsLayer.Children().InsertAtTop(dst.reflectionVisual);

                dst.indicatorVisual = compositor.CreateSpriteVisual();
                dst.indicatorVisual.Brush(m_effects.IndicatorBrush());
                dst.indicatorVisual.IsVisible(false);
                dst.badgeVisual = compositor.CreateSpriteVisual();
                dst.badgeVisual.Brush(m_effects.AttentionBadgeBrush());
                dst.badgeVisual.IsVisible(false);

                m_itemsLayer.Children().InsertAtTop(dst.visual);
                m_itemsLayer.Children().InsertAtTop(dst.indicatorVisual);
                m_itemsLayer.Children().InsertAtTop(dst.badgeVisual);
            }
        }
    }

    if (slots.empty()) {
        // A disappearing last item must clear the hover and old hit area even without another Step.
        m_layout = {};
        CancelHoverAndPress();
        m_lastInputRectPx = {};
        if (m_inputHwnd && IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
        if (m_renderHwnd && IsWindowVisible(m_renderHwnd)) ShowWindow(m_renderHwnd, SW_HIDE);
        return;
    }

    for (size_t i = 0; i < slots.size(); ++i) {
        auto& dst = m_slots[i];
        const auto& src = slots[i];
        dst.sourceToken = src.sourceToken;
        dst.activationId = src.activationId;
        dst.name = src.name;
        dst.running = src.running;
        dst.needsAttention = src.needsAttention;
        dst.unreadCount = src.unreadCount;
        dst.badgeWidthDip = src.badgeWidthDip;
        dst.badgeHeightDip = src.badgeHeightDip;
        dst.customWidthDip = src.customWidthDip;

        if (dst.kind != DockSlotKind::Separator) {
            if (dst.srcSurface != src.iconSurface) {
                dst.srcSurface = src.iconSurface;
                dst.brush.Surface(dst.srcSurface);
            }
            if (src.badgeSurface && src.unreadCount > 0) {
                if (!dst.badgeBrush) {
                    dst.badgeBrush = compositor.CreateSurfaceBrush(src.badgeSurface);
                    dst.badgeBrush.Stretch(wuc::CompositionStretch::Fill);
                    dst.badgeBrush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
                } else if (dst.srcBadgeSurface != src.badgeSurface) {
                    dst.badgeBrush.Surface(src.badgeSurface);
                }
                dst.srcBadgeSurface = src.badgeSurface;
                dst.badgeVisual.Brush(dst.badgeBrush);
            } else if (dst.badgeVisual) {
                dst.badgeVisual.Brush(m_effects.AttentionBadgeBrush());
            }
        }
    }
    m_forceLayoutPass = true;
    // 立即计算并提交首帧布局与副屏输入窗位置，确保即使主消息循环处于低功耗休眠态，副屏程序坞与点击热区也 100% 即刻可见可点！
    if (!m_slots.empty() && m_containerDipW > 32.0f && m_containerDipH > 32.0f) {
        m_stepInputs.assign(m_slots.size(), DockSlotInput{});
        for (size_t i = 0; i < m_slots.size(); ++i) {
            m_stepInputs[i].kind = m_slots[i].kind;
            m_stepInputs[i].scale = std::max(0.5f, m_slots[i].scale.value);
            m_stepInputs[i].appearance = 1.0f;
            m_stepInputs[i].customWidth = m_slots[i].customWidthDip;
            m_slots[i].indicatorOpacity.Snap(m_slots[i].running ? 1.0f : 0.0f);
            m_slots[i].badgeOpacity.Snap(m_slots[i].needsAttention ? 1.0f : 0.0f);
        }
        m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config);
        ApplyLayout(m_layout);
        SyncInputBounds(m_layout);
        if (firstLayout && m_displayAvailable && !m_resumeDisplayPending && m_renderHwnd) {
            ShowWindow(m_renderHwnd, SW_SHOWNOACTIVATE);
        }
    }
    if (m_renderHwnd && m_callbacks.onWake) m_callbacks.onWake();
}

void SecondaryDockWindow::CheckOcclusion(bool globalGameMode, bool tempTaskbarVisible, HWND screenshotOverlay) {
    if (!m_monitor || m_slots.empty()) return;
    MONITORINFO live{};
    live.cbSize = sizeof(live);
    if (!GetMonitorInfoW(m_monitor, &live) || IsRectEmpty(&live.rcMonitor)) {
        SuspendDisplay(true);
        return;
    }
    const RECT oldMonitor{m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx};
    UINT liveDpiX = 0, liveDpiY = 0;
    const bool dpiChanged = SUCCEEDED(GetDpiForMonitor(m_monitor, MDT_EFFECTIVE_DPI, &liveDpiX, &liveDpiY)) &&
                            liveDpiX > 0 && std::fabs(static_cast<float>(liveDpiX) / 96.0f - m_dpiScale) > 0.01f;
    const bool restored = !m_displayAvailable;
    if (restored || dpiChanged || !EqualRect(&oldMonitor, &live.rcMonitor)) {
        UpdateMonitorGeometry();
        if (!m_displayAvailable) return;
        RebuildPlate();
        if (m_appBarRegistered) RegisterSecondaryAppBar();
    }
    const bool screenshotNow = screenshotOverlay && IsWindow(screenshotOverlay);
    const HWND overlay = screenshotNow ? screenshotOverlay : nullptr;
    if (tempTaskbarVisible != m_tempTaskbarVisible || overlay != m_screenshotOverlayHwnd) {
        m_tempTaskbarVisible = tempTaskbarVisible;
        m_screenshotPassThrough = screenshotNow;
        m_screenshotOverlayHwnd = overlay;
        if (screenshotNow) CancelHoverAndPress();
        SyncInputBounds(m_layout);
        if (m_callbacks.onWake) m_callbacks.onWake();
    } else if (tempTaskbarVisible) {
        // Also refresh clipping if Explorer moved/recreated the tray without changing the mode.
        SyncInputBounds(m_layout);
    }
    if (screenshotNow) {
        dock_display::RepairDockLayer(m_renderHwnd, overlay, true);
        dock_display::RepairDockLayer(m_inputHwnd, overlay, true);
        return;
    }
    const int plateThick =
        static_cast<int>(std::ceil((m_config.iconSize + m_config.paddingY * 2.0f) * m_dpiScale));
    const int margin = static_cast<int>(std::ceil(m_config.bottomMargin * m_dpiScale));
    const int proximityPx = std::max(14, static_cast<int>(std::lround(20.0f * m_dpiScale)));
    const int sidePadPx = std::max(8, static_cast<int>(std::lround(12.0f * m_dpiScale)));
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const bool hasPlate = (m_layout.plateWidth >= 16.0f && m_layout.plateHeight >= 16.0f);
    RECT dockRect{};
    if (ori == DockOrientation::Bottom) {
        const int l = hasPlate ? (m_winLeftPx + static_cast<int>(std::floor(m_layout.plateX * m_dpiScale))) : m_monLeftPx;
        const int r = hasPlate ? (m_winLeftPx + static_cast<int>(std::ceil((m_layout.plateX + m_layout.plateWidth) * m_dpiScale))) : m_monRightPx;
        dockRect = {std::max<LONG>(m_monLeftPx, l - sidePadPx),
                    std::max<LONG>(m_monTopPx, m_monBottomPx - margin - plateThick - proximityPx),
                    std::min<LONG>(m_monRightPx, r + sidePadPx), m_monBottomPx};
    } else if (ori == DockOrientation::Top) {
        const int l = hasPlate ? (m_winLeftPx + static_cast<int>(std::floor(m_layout.plateX * m_dpiScale))) : m_monLeftPx;
        const int r = hasPlate ? (m_winLeftPx + static_cast<int>(std::ceil((m_layout.plateX + m_layout.plateWidth) * m_dpiScale))) : m_monRightPx;
        dockRect = {std::max<LONG>(m_monLeftPx, l - sidePadPx), m_winTopPx,
                    std::min<LONG>(m_monRightPx, r + sidePadPx),
                    std::min<LONG>(m_monBottomPx, m_winTopPx + margin + plateThick + proximityPx)};
    } else if (ori == DockOrientation::Left) {
        const int t = hasPlate ? (m_winTopPx + static_cast<int>(std::floor(m_layout.plateY * m_dpiScale))) : m_monTopPx;
        const int b = hasPlate ? (m_winTopPx + static_cast<int>(std::ceil((m_layout.plateY + m_layout.plateHeight) * m_dpiScale))) : m_monBottomPx;
        dockRect = {m_monLeftPx, std::max<LONG>(m_monTopPx, t - sidePadPx),
                    std::min<LONG>(m_monRightPx, m_monLeftPx + margin + plateThick + proximityPx),
                    std::min<LONG>(m_monBottomPx, b + sidePadPx)};
    } else {
        const int t = hasPlate ? (m_winTopPx + static_cast<int>(std::floor(m_layout.plateY * m_dpiScale))) : m_monTopPx;
        const int b = hasPlate ? (m_winTopPx + static_cast<int>(std::ceil((m_layout.plateY + m_layout.plateHeight) * m_dpiScale))) : m_monBottomPx;
        dockRect = {std::max<LONG>(m_monLeftPx, m_monRightPx - margin - plateThick - proximityPx),
                    std::max<LONG>(m_monTopPx, t - sidePadPx), m_monRightPx,
                    std::min<LONG>(m_monBottomPx, b + sidePadPx)};
    }

    const bool effDockHideMax = dock_hide_logic::EffectiveDockHideOnMaximized(
        m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const OcclusionState st =
        FullscreenDetector::Detect(m_monitor, dockRect, m_config.smartHide, effDockHideMax);
    const bool effFull = st.fullscreen || ((m_config.gameModeAutoDetect || globalGameMode) && st.gameMode);
    // The primary monitor alone cannot tell us whether a game owns this display.
    const bool suppressEdge = (m_config.gameModeAutoDetect || globalGameMode) && st.gameMode;
    const bool wantHide = dock_hide_logic::ShouldHideDockForState(
        m_config.alwaysAutoHide, m_config.hideOnFullscreen, effDockHideMax, m_config.smartHide,
        suppressEdge, effFull, st.hasMaximized, st.occluded);

    if (suppressEdge != m_fullscreenActive || restored || m_resumeDisplayPending) {
        m_resumeDisplayPending = false;
        m_fullscreenActive = suppressEdge;
        m_lastInputRectPx = {};
        if (m_fullscreenActive) {
            CancelHoverAndPress();
            if (m_inputHwnd && IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
        }
        m_forceLayoutPass = true;
        if (m_callbacks.onWake) m_callbacks.onWake();
    }
    // A failed input move must be retryable even while the renderer is idle.
    const RECT render{m_winLeftPx, m_winTopPx, m_winLeftPx + m_winWidthPx, m_winTopPx + m_winHeightPx};
    if (m_inputHwnd && !m_fullscreenActive && !m_inputSuspended &&
        (!m_inputSurface.Healthy(m_inputHwnd, m_lastInputRectPx, m_screenshotPassThrough || m_inputSurface.shape.collapsed) ||
         !dock_display::MatchesPlacement(m_renderHwnd, render))) {
        SyncInputBounds(m_layout);
    }
    const bool wantReserveBase =
        ((m_config.taskbarMode == L"appbar") || m_config.dockReserveWorkArea) && !m_config.alwaysAutoHide &&
        !m_config.smartHide && !effDockHideMax;
    const bool resumeBar = m_appBarFullscreenPaused && !effFull;
    m_appBarFullscreenPaused = effFull;
    if (!effFull && wantReserveBase &&
        (resumeBar || !m_appBarRegistered || m_pendingAppBarUpdate || m_appBarOwner != m_renderHwnd ||
         m_appBarExplorer != AppBarExplorer::Current())) {
        RegisterSecondaryAppBar();
    } else if (!wantReserveBase && (m_appBarRegistered || m_pendingAppBarUpdate)) {
        UnregisterSecondaryAppBar();
    }
    if (m_fullscreenActive) {
        m_revealState = {};
        m_pointerInside = false;
    }

    const dock_hide_logic::DockScreenMetrics sm{
        ori, m_dpiScale, m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx, m_winLeftPx, m_winTopPx};
    POINT curPt{};
    const bool hasCur = (GetCursorPos(&curPt) != FALSE);

    // Item 18 核心修复 ①：帧钟休眠期间若鼠标跨屏移走漏发 WM_MOUSELEAVE，先在 220ms 巡检清理残留 m_pointerInside！
    if (m_pointerInside && hasCur) {
        const float cDipX = static_cast<float>(curPt.x - m_winLeftPx) / m_dpiScale;
        const float cDipY = static_cast<float>(curPt.y - m_winTopPx) / m_dpiScale;
        const bool inHoverZone =
            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
            cDipX >= m_layout.interactiveLeft - 20.0f && cDipX <= m_layout.interactiveRight + 20.0f &&
            cDipY >= m_layout.interactiveTop - 20.0f && cDipY <= m_layout.interactiveBottom + 20.0f;
        const bool atEdge = dock_hide_logic::IsPointAtDockWakeEdge(curPt, sm);
        if ((!dock_display::Contains(live.rcMonitor, curPt) || (!inHoverZone && !atEdge)) &&
            (!m_inputHwnd || GetCapture() != m_inputHwnd)) {
            m_pointerInside = false;
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (m_callbacks.onWake) m_callbacks.onWake();
        }
    }

    // 副屏隐藏态 GetCursorPos 触边唤醒兜底（免受任何 Z-Order / 透明输入窗丢失影响）
    bool edgeRaised = false;
    if (wantHide && !m_fullscreenActive && !m_tempTaskbarVisible && !m_revealState.revealActive &&
        m_hideProgress.value > 0.50f && hasCur && dock_hide_logic::IsPointAtDockWakeEdge(curPt, sm)) {
        m_pointerDipX = static_cast<float>(curPt.x - m_winLeftPx) / m_dpiScale;
        m_pointerDipY = static_cast<float>(curPt.y - m_winTopPx) / m_dpiScale;
        m_pointerInside = true;
        edgeRaised = !m_revealState.revealPending;
        m_revealState.revealPending = true;
        if (m_callbacks.onWake) m_callbacks.onWake();
    }

    // #516: repair only a real local inversion, not every unrelated tray refresh.
    if (!m_fullscreenActive && !m_inputSuspended && m_renderHwnd && !IsRectEmpty(&m_lastInputRectPx) &&
        (edgeRaised || m_hideProgress.value < 0.95f)) {
        const HWND tray = dock_display::TrayOnDockMonitor(m_monitor);
        dock_display::RepairDockLayer(m_renderHwnd, tray, m_tempTaskbarVisible, edgeRaised);
        dock_display::RepairDockLayer(m_inputHwnd, tray, m_tempTaskbarVisible, edgeRaised);
        if (!dock_display::PairedZ(m_inputHwnd, m_renderHwnd)) SyncInputBounds(m_layout);
    }

    const bool inComfortNow =
        m_pointerInside || (hasCur && dock_hide_logic::IsPointInDockComfortZone(curPt, m_layout, sm));

    if (wantHide != m_occludedHide) {
        m_occludedHide = wantHide;
        if (!wantHide) {
            m_revealState = {};
        } else if (!inComfortNow) {
            m_pointerInside = false;
            m_revealState = {};
        }
        if (m_callbacks.onWake) m_callbacks.onWake();
    } else if (m_occludedHide && !m_extDropActive &&
               (m_revealState.revealActive || m_hideProgress.value < 0.98f) && !inComfortNow) {
        // Item 18 核心修复 ②：副屏隐藏态自愈唤醒——当鼠标离开外接显示器舒适区但副屏 Dock 仍未收起时，主动唤醒帧钟执行平滑隐藏！
        if (m_callbacks.onWake) m_callbacks.onWake();
    }
}

void SecondaryDockWindow::PollEdgeReveal() {
    if (!AllowsHoverPopup() || m_tempTaskbarVisible) return;
    if (!m_occludedHide) return;
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const dock_hide_logic::DockScreenMetrics sm{
        ori, m_dpiScale, m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx, m_winLeftPx, m_winTopPx};
    POINT curPt{};
    if (!GetCursorPos(&curPt)) return;

    if (NeedsEdgePoll()) {
        if (dock_hide_logic::IsPointAtDockWakeEdge(curPt, sm)) {
            if (!m_revealState.revealPending && !IsRectEmpty(&m_lastInputRectPx)) {
                dock_display::RepairDockLayer(m_renderHwnd, nullptr, false, true);
                dock_display::RepairDockLayer(m_inputHwnd, nullptr, false, true);
            }
            m_pointerDipX = static_cast<float>(curPt.x - m_winLeftPx) / m_dpiScale;
            m_pointerDipY = static_cast<float>(curPt.y - m_winTopPx) / m_dpiScale;
            m_pointerInside = true;
            m_revealState.revealPending = true;
            if (m_callbacks.onWake) m_callbacks.onWake();
        }
    } else if (m_revealState.revealActive || m_hideProgress.value < 0.98f) {
        if (!m_pointerInside && !dock_hide_logic::IsPointInDockComfortZone(curPt, m_layout, sm) &&
            !m_extDropActive) {
            if (m_callbacks.onWake) m_callbacks.onWake();
        }
    }
}

bool SecondaryDockWindow::Step(float dt, bool blockingPopup) {
    if (m_inputSuspended || !m_renderHwnd || !m_displayAvailable || m_slots.empty()) return false;
    bool anim = false;

    const int primaryVk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    const bool primaryDown = (GetAsyncKeyState(primaryVk) & 0x8000) != 0;
    const bool hasCapture = (m_inputHwnd && GetCapture() == m_inputHwnd);
    if (m_pressedIndex >= 0 && !primaryDown) {
        m_pressStaleSec += dt;
        // 严禁在首帧用瞬时 GetAsyncKeyState 抢先清零 m_pressedIndex 吞掉队列中的 WM_LBUTTONUP！
        if (!hasCapture && m_pressStaleSec >= 0.25f) {
            m_pressedIndex = -1;
            m_pressedId = 0;
            m_pressStaleSec = 0.0f;
            m_forceLayoutPass = true;
        }
    } else {
        m_pressStaleSec = 0.0f;
    }

    if (m_extDropActive) {
        const bool anyMouseDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                  ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        if (!anyMouseDown) {
            m_extDropStaleSec += dt;
            if (m_extDropStaleSec >= 0.30f) CancelFileDrag();
        } else {
            m_extDropStaleSec = 0.0f;
        }
    } else {
        m_extDropStaleSec = 0.0f;
    }

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const bool vertical = DockLayout::IsVertical(ori);
    const dock_hide_logic::DockScreenMetrics sm{
        ori, m_dpiScale, m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx, m_winLeftPx, m_winTopPx};

    // 副屏实时光标离场兜底：彻底防止 WM_MOUSELEAVE 漏发导致副屏 Dock 图标持续保持放大态
    POINT liveCurPt{};
    const bool hasLiveCur = (GetCursorPos(&liveCurPt) != FALSE);
    // A hidden future icon is not a continuation of an edge contact.
    // Cancel if the cursor moved inward before the configured dwell elapsed.
    if (m_revealState.revealPending && m_inputSurface.shape.collapsed &&
        (!hasLiveCur || !dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, sm))) {
        m_revealState.revealPending = false;
        m_revealState.revealHoldSec = 0.0f;
        m_pointerInside = false;
    }
    if (hasLiveCur && m_pointerInside) {
        const float liveDipX = static_cast<float>(liveCurPt.x - m_winLeftPx) / m_dpiScale;
        const float liveDipY = static_cast<float>(liveCurPt.y - m_winTopPx) / m_dpiScale;
        RECT inputRc{};
        const bool inInputHwnd =
            m_inputHwnd && IsWindowVisible(m_inputHwnd) && GetWindowRect(m_inputHwnd, &inputRc) &&
            PtInRect(&inputRc, liveCurPt);
        const bool inHoverZone =
            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
            liveDipX >= m_layout.interactiveLeft - 20.0f && liveDipX <= m_layout.interactiveRight + 20.0f &&
            liveDipY >= m_layout.interactiveTop - 20.0f && liveDipY <= m_layout.interactiveBottom + 20.0f;
        const bool atWakeEdge =
            m_occludedHide && (m_revealState.revealPending || m_revealState.revealActive) &&
            dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, sm);
        const RECT monitorBounds{m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx};
        if (!dock_display::Contains(monitorBounds, liveCurPt) || (!inInputHwnd && !inHoverZone && !atWakeEdge)) {
            m_pointerInside = false;
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (!hasCapture) m_pressedIndex = -1;
        } else {
            m_pointerDipX = liveDipX;
            m_pointerDipY = liveDipY;
        }
    }

    bool inComfort = m_pointerInside;
    if (m_occludedHide && hasLiveCur &&
        (m_revealState.revealActive || (!m_inputSurface.shape.collapsed && m_hideProgress.value < 0.85f))) {
        if (dock_hide_logic::IsPointInDockComfortZone(liveCurPt, m_layout, sm) ||
            (m_revealState.revealActive && dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, sm))) {
            inComfort = true;
        }
    }

    const bool popupLock = !m_fullscreenActive && (blockingPopup || m_externalPreviewVisible);
    anim |= dock_hide_logic::StepDockRevealTimers(
        m_revealState, dt, m_occludedHide, std::max(0.0f, m_config.hideRevealDelayMs * 0.001f),
        inComfort, popupLock, m_hideProgress.value);

    const bool keepVisible = !m_fullscreenActive &&
                             (!m_occludedHide || m_revealState.revealActive || popupLock || m_extDropActive);
    m_hideProgress.target = keepVisible ? 0.0f : 1.0f;
    anim |= m_hideProgress.Step(dt, SpringParams::FromResponse(0.24f, 0.90f), 0.002f);

    const size_t n = m_slots.size();
    const float halfAxis = (vertical ? m_containerDipH : m_containerDipW) * 0.5f;
    m_stepKinds.resize(n);
    m_stepCustomWidths.assign(n, 0.0f);
    m_stepCenters.assign(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
        m_stepKinds[i] = m_slots[i].kind;
        if (!vertical && m_slots[i].customWidthDip > 0.0f) {
            m_stepCustomWidths[i] = m_slots[i].customWidthDip;
        }
        if (m_layout.items.size() == n) {
            m_stepCenters[i] = (vertical ? m_layout.items[i].centerY : m_layout.items[i].centerX) - halfAxis;
        }
    }
    if (m_layout.items.size() != n) {
        m_stepCenters = DockLayout::ComputeRestCenters(m_stepKinds, m_config, m_stepCustomWidths);
    }

    const bool dockVisibleForHover = AllowsHoverPopup() && m_hideProgress.value < 0.25f;
    const float topInnerPad = (ori == DockOrientation::Bottom) ? 4.0f : 10.0f;
    const float botInnerPad = (ori == DockOrientation::Top) ? 4.0f : 10.0f;
    const float leftInnerPad = (ori == DockOrientation::Right) ? 4.0f : 10.0f;
    const float rightInnerPad = (ori == DockOrientation::Left) ? 4.0f : 10.0f;
    const bool insideIcons =
        dockVisibleForHover && !blockingPopup && m_pointerInside &&
        m_pointerDipY >= m_layout.interactiveTop - topInnerPad &&
        m_pointerDipY <= m_layout.interactiveBottom + botInnerPad &&
        m_pointerDipX >= m_layout.interactiveLeft - leftInnerPad &&
        m_pointerDipX <= m_layout.interactiveRight + rightInnerPad;

    const float pointerAxis = (vertical ? m_pointerDipY : m_pointerDipX) - halfAxis;
    auto targets = DockLayout::ComputeTargetScales(m_stepKinds, m_stepCenters, pointerAxis, insideIcons, m_config);

    const SpringParams scaleParams = SpringParams::FromResponse(m_config.springResponse, m_config.springDamping);
    const SpringParams pressParams = SpringParams::FromResponse(0.10f, 1.0f);
    const SpringParams fadeParams = SpringParams::FromResponse(0.16f, 0.95f);

    m_stepInputs.assign(n, DockSlotInput{});
    for (size_t i = 0; i < n; ++i) {
        auto& s = m_slots[i];
        if (s.kind == DockSlotKind::Separator) {
            m_stepInputs[i].kind = DockSlotKind::Separator;
            continue;
        }
        s.scale.target = targets[i];
        anim |= s.scale.Step(dt, scaleParams, 0.0005f);
        s.pressDim.target = (static_cast<int>(i) == m_pressedIndex) ? 0.68f : 1.0f;
        anim |= s.pressDim.Step(dt, pressParams, 0.002f);
        s.indicatorOpacity.target = s.running ? 1.0f : 0.0f;
        anim |= s.indicatorOpacity.Step(dt, fadeParams, 0.003f);
        s.badgeOpacity.target = s.needsAttention ? 1.0f : 0.0f;
        anim |= s.badgeOpacity.Step(dt, fadeParams, 0.003f);

        m_stepInputs[i].kind = s.kind;
        m_stepInputs[i].scale = std::max(0.5f, s.scale.value);
        m_stepInputs[i].appearance = 1.0f;
        m_stepInputs[i].customWidth = m_stepCustomWidths[i];
    }

    if (anim || m_forceLayoutPass || insideIcons || m_wasInsideIcons || m_layout.items.size() != n) {
        m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config);
        ApplyLayout(m_layout);
        // Item 1 致命时序修复：先更新 m_forceLayoutPass 再同步输入窗，杜绝膨胀热区永久滞留
        m_forceLayoutPass = anim;
        m_wasInsideIcons = insideIcons;
        SyncInputBounds(m_layout);
        if (!m_renderHwnd || !m_displayAvailable) return false;
    }

    int hoverIdx = -1;
    if (insideIcons && !m_extDropActive) hoverIdx = DockLayout::HitTest(m_layout, m_pointerDipX, m_pointerDipY);

    // Item 8(a): 上报副屏 Dock 图标悬停状态与屏幕锚点，驱动共享 DockPreviewWindow 在副屏显示实时窗口预览！
    const int hoverToken =
        (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_slots.size()) ? m_slots[hoverIdx].sourceToken : -1;
    if (m_callbacks.onHoverSlotChanged) {
        if (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_layout.items.size()) {
            const int sideMode = (ori == DockOrientation::Top) ? 1
                               : (ori == DockOrientation::Left) ? 2
                               : (ori == DockOrientation::Right) ? 3 : 0;
            const auto& lay = m_layout.items[hoverIdx];
            const float axDip = (ori == DockOrientation::Left) ? (lay.x + lay.width)
                              : (ori == DockOrientation::Right) ? lay.x : lay.centerX;
            const float ayDip = (ori == DockOrientation::Top) ? (lay.y + lay.height)
                              : (ori == DockOrientation::Bottom) ? lay.y : lay.centerY;
            const int anchorX = m_winLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
            const int anchorY = m_winTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
            m_lastReportedHoverToken = hoverToken;
            m_callbacks.onHoverSlotChanged(m_monitor, hoverToken, anchorX, anchorY, sideMode, m_dpiScale);
        } else if (m_lastReportedHoverToken != -1) {
            m_lastReportedHoverToken = -1;
            m_callbacks.onHoverSlotChanged(m_monitor, -1, 0, 0, 0, m_dpiScale);
        }
    }

    const bool isMusicHover =
        (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_slots.size() && m_slots[hoverIdx].kind == DockSlotKind::Music);
    const bool isTopDock = (ori == DockOrientation::Top);
    if (m_config.enableTooltip && !m_externalPreviewVisible && hoverIdx >= 0 && !isMusicHover &&
        static_cast<size_t>(hoverIdx) < m_slots.size() && static_cast<size_t>(hoverIdx) < m_layout.items.size()) {
        const auto& lay = m_layout.items[hoverIdx];
        const float anchorDipY = isTopDock ? (lay.y + lay.height) : lay.y;
        m_tooltip.SetTarget(true, m_slots[hoverIdx].name, lay.centerX, anchorDipY, m_containerDipW,
                            m_config.tooltipDelayMs, isTopDock);
    } else {
        m_tooltip.SetTarget(false, L"", 0.0f, 0.0f, m_containerDipW, m_config.tooltipDelayMs, isTopDock);
    }
    anim |= m_tooltip.Step(dt);
    anim |= m_effects.Step(dt);
    return anim;
}

void SecondaryDockWindow::SetExternalPreviewVisible(bool vis) {
    if (m_externalPreviewVisible != vis) {
        m_externalPreviewVisible = vis;
        if (vis) {
            m_tooltip.HideImmediately();
        }
    }
}

bool SecondaryDockWindow::IsPointInInteractiveZone(POINT screenPt) const {
    if (!AllowsClick()) return false;
    if (!dock_display::Contains({m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx}, screenPt)) return false;
    if (m_layout.interactiveRight <= m_layout.interactiveLeft) return false;
    const float dipX = static_cast<float>(screenPt.x - m_winLeftPx) / m_dpiScale;
    const float dipY = static_cast<float>(screenPt.y - m_winTopPx) / m_dpiScale;
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    return dipX >= m_layout.interactiveLeft - ((ori == DockOrientation::Right) ? 4.0f : 10.0f) &&
           dipX <= m_layout.interactiveRight + ((ori == DockOrientation::Left) ? 4.0f : 10.0f) &&
           dipY >= m_layout.interactiveTop - ((ori == DockOrientation::Bottom) ? 4.0f : 10.0f) &&
           dipY <= m_layout.interactiveBottom + ((ori == DockOrientation::Top) ? 4.0f : 10.0f);
}

bool SecondaryDockWindow::GetSlotScreenCenterByToken(int sourceToken, int& outX, int& outY) const {
    if (sourceToken == -1) return false;
    for (size_t i = 0; i < m_slots.size() && i < m_layout.items.size(); ++i) {
        if (m_slots[i].sourceToken == sourceToken) {
            outX = m_winLeftPx + static_cast<int>(std::lround(m_layout.items[i].centerX * m_dpiScale));
            outY = m_winTopPx + static_cast<int>(std::lround(m_layout.items[i].centerY * m_dpiScale));
            return true;
        }
    }
    return false;
}

bool SecondaryDockWindow::GetPlateScreenCenter(int& outX, int& outY) const {
    if (!m_renderHwnd || m_layout.plateWidth <= 0.0f) return false;
    outX = m_winLeftPx + static_cast<int>(std::lround((m_layout.plateX + m_layout.plateWidth * 0.5f) * m_dpiScale));
    outY = m_winTopPx + static_cast<int>(std::lround((m_layout.plateY + m_layout.plateHeight * 0.5f) * m_dpiScale));
    return true;
}

void SecondaryDockWindow::ApplyLayout(const DockLayoutResult& layout) {
    const float hideDistPx =
        (m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 22.0f) * m_dpiScale;
    const auto stage = dock_display::StageMotion::For(
        layout.orientation, hideDistPx, m_hideProgress.value, m_fullscreenActive);
    m_inputSurface.stage = stage;
    m_dockStage.IsVisible(stage.visible);
    m_plate.Root().IsVisible(m_config.dockTheme != L"minimal_float");
    m_dockStage.Offset({stage.x, stage.y, 0.0f});

    const float pxLeft = std::round(layout.plateX * m_dpiScale);
    const float pxTop = std::round(layout.plateY * m_dpiScale);
    const float pxRight = std::round((layout.plateX + layout.plateWidth) * m_dpiScale);
    const float pxBottom = std::round((layout.plateY + layout.plateHeight) * m_dpiScale);
    const float plateW = std::max(1.0f, pxRight - pxLeft);
    const float plateH = std::max(1.0f, pxBottom - pxTop);
    m_plate.SetBounds(pxLeft, pxTop, plateW, plateH);

    if (m_reflectionClipGeo) {
        const float clipRad = std::min(std::round(m_config.cornerRadius * m_dpiScale), plateH * 0.48f);
        m_reflectionClipGeo.Offset({pxLeft, pxTop});
        m_reflectionClipGeo.Size({plateW, plateH});
        m_reflectionClipGeo.CornerRadius({clipRad, clipRad});
    }

    const bool alignPixels =
        m_hideProgress.value == 0.0f && !m_extDropActive &&
        std::all_of(m_slots.begin(), m_slots.end(), [](const auto& slot) {
            return slot.kind == DockSlotKind::Separator ||
                   (slot.scale.value == 1.0f && slot.scale.IsSettled(0.0f));
        });
    m_inputSurface.aligned = alignPixels;
    const float indHalfWPx = 0.5f * m_effects.IndicatorWidthDip() * m_dpiScale;
    const float indHalfHPx = 0.5f * m_effects.IndicatorHeightDip() * m_dpiScale;
    const float badgeSzPx = m_effects.AttentionBadgeSizeDip() * m_dpiScale;
    const bool indHidden = m_effects.IsIndicatorHidden();
    const bool showRefl = m_config.enableIconReflections && (layout.orientation == DockOrientation::Bottom) &&
                          (m_config.dockTheme != L"minimal_float");

    for (size_t i = 0; i < m_slots.size() && i < layout.items.size(); ++i) {
        auto& s = m_slots[i];
        const auto& l = layout.items[i];
        const auto icon = dock_display::PlaceSprite(s.visual, l.x * m_dpiScale, l.y * m_dpiScale,
                                                    l.width * m_dpiScale, l.height * m_dpiScale, alignPixels);
        if (s.kind == DockSlotKind::Separator) {
            const float opacity = std::min(1.0f, std::min(l.width, l.height) * m_dpiScale /
                                                      std::min(icon.w, icon.h));
            s.visual.Opacity(opacity);
            continue;
        }
        s.visual.Opacity(s.pressDim.value);
        const bool isWideMusic =
            ((s.kind == DockSlotKind::Music && m_config.musicSkin != L"minimal_icon") ||
             s.kind == DockSlotKind::Clock) &&
            !DockLayout::IsVertical(layout.orientation);
        if (s.reflectionVisual) {
            if (showRefl && !isWideMusic && l.height > 4.0f) {
                constexpr float kReflScaleY = 0.44f;
                const float iconBottomPx = alignPixels ? icon.y + icon.h : (l.y + l.height) * m_dpiScale;
                s.reflectionVisual.IsVisible(true);
                s.reflectionVisual.Size({icon.w, icon.h});
                s.reflectionVisual.Scale({1.0f, -kReflScaleY, 1.0f});
                s.reflectionVisual.Offset(
                    {icon.x, iconBottomPx + 1.5f * m_dpiScale + icon.h * kReflScaleY, 0.0f});
                s.reflectionVisual.Opacity(mathx::Clamp(0.28f * s.pressDim.value, 0.0f, 0.45f));
            } else {
                s.reflectionVisual.IsVisible(false);
            }
        }
        const bool showInd = !indHidden && !isWideMusic && (s.indicatorOpacity.value > 0.01f);
        s.indicatorVisual.IsVisible(showInd);
        if (showInd) {
            s.indicatorVisual.Opacity(mathx::Clamp(s.indicatorOpacity.value, 0.0f, 1.0f));
            dock_display::PlaceSprite(s.indicatorVisual, l.indicatorX * m_dpiScale - indHalfWPx,
                                      l.indicatorY * m_dpiScale - indHalfHPx, indHalfWPx * 2.0f,
                                      indHalfHPx * 2.0f, alignPixels);
        }
        if (s.badgeVisual) {
            const bool showBadge = (s.badgeOpacity.value > 0.01f);
            s.badgeVisual.IsVisible(showBadge);
            if (showBadge) {
                if (s.badgeBrush && s.unreadCount > 0 && s.badgeWidthDip > 1.0f) {
                    const float magRatio =
                        mathx::Clamp(l.height / std::max(24.0f, m_config.iconSize), 0.78f, 1.42f);
                    const float bwPx = s.badgeWidthDip * magRatio * m_dpiScale;
                    const float bhPx = s.badgeHeightDip * magRatio * m_dpiScale;
                    s.badgeVisual.Opacity(mathx::Clamp(s.badgeOpacity.value, 0.0f, 1.0f));
                    const float rightEdgePx = (l.x + l.width) * m_dpiScale + bhPx * 0.16f;
                    const float topEdgePx = l.y * m_dpiScale - bhPx * 0.15f;
                    dock_display::PlaceSprite(s.badgeVisual, rightEdgePx - bwPx, topEdgePx,
                                              bwPx, bhPx, alignPixels);
                } else {
                    s.badgeVisual.Opacity(mathx::Clamp(s.badgeOpacity.value, 0.0f, 1.0f));
                    dock_display::PlaceSprite(s.badgeVisual,
                                              (l.x + l.width) * m_dpiScale - badgeSzPx * 0.68f,
                                              l.y * m_dpiScale - badgeSzPx * 0.22f,
                                              badgeSzPx, badgeSzPx, alignPixels);
                }
            }
        }
    }
}

void SecondaryDockWindow::SyncInputBounds(const DockLayoutResult& layout) {
    if (!m_inputHwnd) return;
    const RECT render{m_winLeftPx, m_winTopPx, m_winLeftPx + m_winWidthPx, m_winTopPx + m_winHeightPx};
    const dock_hide_logic::DockScreenMetrics sm{layout.orientation, m_dpiScale, m_monLeftPx, m_monTopPx,
                                                m_monRightPx, m_monBottomPx, m_winLeftPx, m_winTopPx};
    auto next = dock_display::ShapeForStage(layout, sm, render, m_inputSurface.stage, m_inputSurface.aligned,
                                            m_pressedIndex >= 0 || m_pointerInside);
    const bool suppressed = !m_displayAvailable || m_fullscreenActive || m_inputSuspended || m_resumeDisplayPending || m_slots.empty();
    const HWND overlay = !suppressed && m_screenshotPassThrough && m_screenshotOverlayHwnd &&
                         IsWindow(m_screenshotOverlayHwnd) ? m_screenshotOverlayHwnd : nullptr;
    const HWND tray = !suppressed && !overlay && m_tempTaskbarVisible
                          ? dock_display::TrayOnDockMonitor(m_monitor) : nullptr;
    const HWND after = overlay ? overlay : (tray ? tray : HWND_TOPMOST);
    RECT trayRect{};
    if (tray && GetWindowRect(tray, &trayRect) &&
        !workarea_logic::ClipDockInputRectAgainstNativeTaskbar(next.bounds, trayRect)) {
        next = {};
        next.bounds = dock_hide_logic::ComputeDockInputBoundsPx(layout, sm, true);
    }
    // Hide/through states reject button messages. Retire the press and
    // release capture first, or a late UP can stick or reach a future layout.
    if ((suppressed || next.collapsed || m_screenshotPassThrough) &&
        (m_pressedId || m_middlePressedId || m_rightPressedId || m_rightDown || GetCapture() == m_inputHwnd)) {
        const auto sequence = m_inputSurface.sequence;
        CancelHoverAndPress();
        if (!m_inputHwnd || sequence != m_inputSurface.sequence) return;
    }
    if (suppressed) {
        ++m_inputSurface.sequence;
        m_inputSurface.shape = {};
        m_lastInputRectPx = {};
        if (IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
        return;
    }
    const bool through = m_screenshotPassThrough || next.collapsed;
    const bool wasUsable = !IsRectEmpty(&m_lastInputRectPx) || GetCapture() == m_inputHwnd;
    const auto epoch = m_inputEpoch;
    const auto current = [&] {
        return epoch == m_inputEpoch && m_displayAvailable && !m_fullscreenActive && !m_inputSuspended && !m_resumeDisplayPending;
    };
    if (!m_inputSurface.Seat(m_inputHwnd, m_renderHwnd, after, render, std::move(next), through,
                             m_lastInputRectPx, m_lastInputInsertAfter, current)) {
        if (wasUsable) CancelHoverAndPress();
        // Do not leave a visible, unprotected icon or a stale transparent
        // blocker. The existing patrol retries only the affected pair.
        if (IsRectEmpty(&m_lastInputRectPx)) {
            if (IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
            if (m_renderHwnd && IsWindowVisible(m_renderHwnd)) ShowWindow(m_renderHwnd, SW_HIDE);
        }
    }
}

LRESULT CALLBACK SecondaryDockWindow::RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    auto* self = reinterpret_cast<SecondaryDockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    static const UINT kTaskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    if (self && kTaskbarCreatedMsg != 0 && msg == kTaskbarCreatedMsg) {
        ++self->m_appBarEpoch;
        const auto shell = AppBarExplorer::Current();
        self->m_recoverDuplicate = (self->m_appBarRegistered || self->m_recoverDuplicate) &&
                                   self->m_appBarOwner && self->m_appBarOwner == self->m_renderHwnd &&
                                   shell.hwnd && self->m_appBarExplorer == shell;
        self->m_appBarRegistered = false;
        if (!self->m_recoverDuplicate) {
            self->m_appBarOwner = nullptr;
            self->m_appBarExplorer = {};
        }
        self->m_pendingAppBarUpdate = true;
        self->m_lastAppBarRect = {};
        self->m_lastAppBarCallbackMs = 0;
        self->RegisterSecondaryAppBar();
        return 0;
    }
    if (self && msg == WM_DPICHANGED) {
        if (!self->m_renderHwnd || self->m_settingGeometry) return 0;
        self->UpdateMonitorGeometry();
        self->RebuildPlate();
        if (self->m_appBarRegistered) {
            self->m_lastAppBarRect = {};
            self->RegisterSecondaryAppBar();
        }
        return 0;
    }
    if (self && msg == kSecAppBarMsg && wParam == ABN_POSCHANGED) {
        const ULONGLONG now = GetTickCount64();
        if (!self->m_inAppBarUpdate && (now - self->m_lastAppBarCallbackMs >= 350ULL)) {
            self->m_lastAppBarCallbackMs = now;
            self->RegisterSecondaryAppBar();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SecondaryDockWindow::InputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* self = reinterpret_cast<SecondaryDockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->HandleInputMessage(hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

SecondaryDockWindow::FileTarget SecondaryDockWindow::QueryFileTarget(POINT pt) const {
    if (!AllowsClick() ||
        !dock_display::Contains({m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx}, pt)) return {};
    const float x = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
    const float y = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
    // An insertion in the empty space is not a drop onto the closest icon.
    const int hit = activation_click::ExactHit(m_layout, x, y);
    const FileTarget background{-1, 0, DROPEFFECT_COPY};
    if (hit < 0) return background;
    const auto slot = static_cast<size_t>(hit);
    if (slot >= m_slots.size() || slot >= m_layout.items.size()) return {};
    const auto& drawn = m_layout.items[slot];
    const auto& item = m_slots[slot];
    if (!item.activationId || item.sourceToken == -1 || item.kind != drawn.kind) return {};
    if (item.kind == DockSlotKind::Trash) {
        if (m_hideProgress.value != 0.0f) return {};
        // Require both the animated and settled hit boxes for a destructive drop.
        const auto px = dock_display::SpritePixels(drawn.x * m_dpiScale, drawn.y * m_dpiScale,
                                                   drawn.width * m_dpiScale, drawn.height * m_dpiScale, true);
        if (!px.Contains(static_cast<float>(pt.x - m_winLeftPx),
                         static_cast<float>(pt.y - m_winTopPx))) return {};
        return {item.sourceToken, item.activationId, DROPEFFECT_MOVE};
    }
    return {item.sourceToken, item.activationId, DROPEFFECT_COPY};
}

bool SecondaryDockWindow::DispatchFileDrop(POINT pt, const std::vector<std::wstring>& paths, DWORD advertised) {
    const FileTarget actual = QueryFileTarget(pt);
    // Classic WM_DROPFILES has no pre-negotiated OLE effect.
    const bool accepted = actual.effect != DROPEFFECT_NONE &&
                          (advertised == DROPEFFECT_NONE || (actual.effect == advertised && actual == m_pendingDrop));
    m_pendingDrop = {};
    const auto onDrop = m_callbacks.onFilesDropped;
    const HMONITOR monitor = m_monitor;
    if (m_callbacks.onWake) m_callbacks.onWake();
    if (accepted && onDrop && !paths.empty()) {
        return onDrop(pt, paths, actual.token, actual.id, monitor);  // can synchronously rebuild the mirror
    }
    return false;
}

LRESULT SecondaryDockWindow::HandleInputMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (!AllowsClick()) return HTTRANSPARENT;
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            return m_inputSurface.shape.ContainsPoint(pt) ? HTCLIENT : HTTRANSPARENT;
        }
        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            POINT pt{};
            if (!AllowsClick() || !DragQueryPoint(hDrop, &pt) || !ClientToScreen(hwnd, &pt)) {
                DragFinish(hDrop);
                return 0;
            }
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring buf(len + 1, L'\0');
                if (DragQueryFileW(hDrop, i, buf.data(), len + 1) > 0) {
                    buf.resize(wcslen(buf.c_str()));
                    if (!buf.empty()) paths.push_back(std::move(buf));
                }
            }
            DragFinish(hDrop);
            DispatchFileDrop(pt, paths, DROPEFFECT_NONE);
            return 0;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE: {
            if (!AllowsClick()) return 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            if (m_inputSurface.passive.id && (!mapped || !m_inputSurface.passive.Near(pt, m_dpiScale))) {
                m_inputSurface.passive = {};
                m_pressedId = 0;
                m_pressedIndex = -1;
            }
            if (!mapped) return 0;
            if (!m_trackingLeave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                m_trackingLeave = TrackMouseEvent(&tme) != FALSE;
            }
            m_pointerDipX = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
            m_pointerDipY = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
            m_pointerInside = true;
            if (m_occludedHide && !m_revealState.revealActive && !m_fullscreenActive) {
                m_revealState.revealPending = true;
            }
            if (m_callbacks.onWake) m_callbacks.onWake();
            return 0;
        }
        case WM_MOUSELEAVE:
            m_inputSurface.passive = {};
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            m_pointerInside = false;
            if (GetCapture() != hwnd) {
                m_pressedIndex = -1;
                m_pressedId = m_middlePressedId = m_rightPressedId = 0;
                m_rightDown = false;
            }
            if (m_callbacks.onWake) m_callbacks.onWake();
            return 0;
        case WM_LBUTTONDOWN: {
            m_inputSurface.passive = {};
            if (m_rightDown) return 0;
            const auto inputEpoch = m_inputEpoch;
            m_middlePressedId = 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!AllowsClick() || !ClientToScreen(hwnd, &pt)) {
                m_pressedIndex = -1;
                m_pressedId = 0;
                return 0;
            }
            const float dipX = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
            const int hit = m_inputSurface.Hit(m_layout, m_dpiScale, dipX, dipY);
            const uint64_t id = hit >= 0 && static_cast<size_t>(hit) < m_slots.size()
                                    ? m_slots[hit].activationId : 0;
            if (GetCapture() && GetCapture() != hwnd) return 0;
            const auto proof = dock_display::PassivePress::Observe(id, inputEpoch, hit, pt);
            // Arm before SetCapture: a synchronous capture-change callback may
            // cancel that very press. Never write it back after notification.
            m_pressedIndex = id ? hit : -1;
            m_pressedId = id;
            m_pressStaleSec = 0.0f;
            SetCapture(hwnd);
            if (inputEpoch != m_inputEpoch) return 0;
            const HWND captureOwner = GetCapture();
            if (!AllowsClick() || (captureOwner && captureOwner != hwnd)) {
                m_pressedIndex = -1;
                m_pressedId = 0;
                return 0;
            }
            if (id && m_pressedId != id) return 0;
            if (!captureOwner && !m_inputSurface.ArmPassive(hwnd, m_renderHwnd, m_layout, m_dpiScale,
                                                             proof, dipX, dipY, m_trackingLeave)) {
                m_pressedIndex = -1;
                m_pressedId = 0;
                return 0;
            }
            m_pointerDipX = dipX;
            m_pointerDipY = dipY;
            m_pointerInside = true;
            if (m_callbacks.onWake) m_callbacks.onWake();
            return 0;
        }
        case WM_LBUTTONUP: {
            const auto inputEpoch = m_inputEpoch;
            if (m_middlePressedId || m_rightDown) return 0;
            const auto passive = m_inputSurface.passive;
            m_inputSurface.passive = {};
            const int index = m_pressedIndex;
            const uint64_t pressed = index >= 0 ? m_pressedId : 0;
            m_pressedIndex = -1;
            m_pressedId = 0;
            m_pressStaleSec = 0.0f;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            const float dipX = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
            const HWND captureOwner = GetCapture();
            if (captureOwner && captureOwner != hwnd) return 0;
            if (captureOwner == hwnd) ReleaseCapture();
            if (passive.id) {
                if (captureOwner || !mapped || !passive.Fresh(pressed, inputEpoch, index, pt, m_dpiScale) ||
                    !m_inputSurface.ExactPoint(hwnd, m_renderHwnd, m_layout, m_dpiScale, pt, dipX, dipY, index)) return 0;
            } else if (captureOwner != hwnd) {
                return 0;
            }
            const HWND remainingCapture = GetCapture();
            if (inputEpoch != m_inputEpoch || (remainingCapture && remainingCapture != hwnd)) return 0;
            const int targetIdx = m_inputSurface.Release(
                m_layout, m_dpiScale, mapped && AllowsClick() ? pressed : 0, dipX, dipY, [this](int i) -> uint64_t {
                    return i >= 0 && static_cast<size_t>(i) < m_slots.size() ? m_slots[i].activationId : 0;
                });
            const auto onClick = m_callbacks.onLeftClick;
            const HMONITOR clickMonitor = m_monitor;
            int token = -1, cx = 0, ay = 0;
            if (targetIdx >= 0 && static_cast<size_t>(targetIdx) < m_layout.items.size() &&
                static_cast<size_t>(targetIdx) < m_slots.size() && onClick) {
                const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
                const auto& l = m_layout.items[targetIdx];
                const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                                  : (ori == DockOrientation::Right) ? l.x : l.centerX;
                const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                                  : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
                cx = m_winLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
                ay = m_winTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
                token = m_slots[targetIdx].sourceToken;
            }
            POINT curPt{};
            if (GetCursorPos(&curPt)) {
                const float cDipX = static_cast<float>(curPt.x - m_winLeftPx) / m_dpiScale;
                const float cDipY = static_cast<float>(curPt.y - m_winTopPx) / m_dpiScale;
                m_pointerDipX = cDipX;
                m_pointerDipY = cDipY;
                m_pointerInside =
                    (cDipX >= m_layout.interactiveLeft - 14.0f && cDipX <= m_layout.interactiveRight + 14.0f &&
                     cDipY >= m_layout.interactiveTop - 14.0f && cDipY <= m_layout.interactiveBottom + 14.0f);
            } else {
                m_pointerInside = false;
            }
            m_trackingLeave = false;
            if (m_callbacks.onWake) m_callbacks.onWake();
            // Dispatch last: opening an app/settings may rebuild the secondary windows.
            if (token != -1 && onClick) onClick(token, pressed, cx, ay, clickMonitor);
            return 0;
        }
        case WM_CANCELMODE:
            m_inputSurface.passive = {};
            CancelFileDrag();
            m_pressedIndex = -1;
            m_pressedId = m_middlePressedId = m_rightPressedId = 0;
            m_rightDown = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (m_callbacks.onWake) m_callbacks.onWake();
            return 0;
        case WM_CAPTURECHANGED: {
            m_inputSurface.passive = {};
            if (m_extDropActive) CancelFileDrag();
            m_pressedIndex = -1;
            m_pressedId = m_middlePressedId = m_rightPressedId = 0;
            m_rightDown = false;
            POINT curPt{};
            if (AllowsHoverPopup() && !IsRectEmpty(&m_lastInputRectPx) && GetCursorPos(&curPt)) {
                const float cDipX = static_cast<float>(curPt.x - m_winLeftPx) / m_dpiScale;
                const float cDipY = static_cast<float>(curPt.y - m_winTopPx) / m_dpiScale;
                m_pointerInside =
                    (cDipX >= m_layout.interactiveLeft - 14.0f && cDipX <= m_layout.interactiveRight + 14.0f &&
                     cDipY >= m_layout.interactiveTop - 14.0f && cDipY <= m_layout.interactiveBottom + 14.0f);
            } else {
                m_pointerInside = false;
            }
            m_trackingLeave = false;
            if (m_callbacks.onWake) m_callbacks.onWake();
            return 0;
        }
        case WM_MBUTTONDOWN: {
            m_middlePressedId = 0;
            if (m_pressedIndex >= 0 || m_rightDown || !AllowsClick()) return 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!ClientToScreen(hwnd, &pt)) return 0;
            const int hit = m_inputSurface.Hit(m_layout, m_dpiScale, static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale,
                                                  static_cast<float>(pt.y - m_winTopPx) / m_dpiScale);
            if (hit >= 0 && static_cast<size_t>(hit) < m_slots.size()) {
                m_middlePressedId = m_slots[hit].activationId;
                if (m_middlePressedId) {
                    const auto inputEpoch = m_inputEpoch;
                    SetCapture(hwnd);
                    const HWND captureOwner = GetCapture();
                    if (inputEpoch == m_inputEpoch && (!AllowsClick() || (captureOwner && captureOwner != hwnd))) {
                        m_middlePressedId = 0;
                    }
                }
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            const auto inputEpoch = m_inputEpoch;
            const uint64_t pressed = m_middlePressedId;
            if (!pressed) return 0;
            m_middlePressedId = 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            const HWND captureOwner = GetCapture();
            if (captureOwner && captureOwner != hwnd) return 0;
            if (captureOwner == hwnd) ReleaseCapture();
            const HWND remainingCapture = GetCapture();
            if (inputEpoch != m_inputEpoch || (remainingCapture && remainingCapture != hwnd)) return 0;
            if (!mapped || !AllowsClick()) return 0;
            const int hit = m_inputSurface.Release(
                m_layout, m_dpiScale, pressed, static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale,
                static_cast<float>(pt.y - m_winTopPx) / m_dpiScale, [this](int i) -> uint64_t {
                    return i >= 0 && static_cast<size_t>(i) < m_slots.size() ? m_slots[i].activationId : 0;
                });
            if (hit >= 0 && static_cast<size_t>(hit) < m_slots.size() && m_callbacks.onMiddleClick) {
                const auto onMiddleClick = m_callbacks.onMiddleClick;
                onMiddleClick(m_slots[hit].sourceToken, pressed, m_monitor);
            }
            return 0;
        }
        case WM_RBUTTONDOWN: {
            m_rightDown = false;
            m_rightPressedId = 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (m_pressedIndex >= 0 || m_middlePressedId || !AllowsClick() || !ClientToScreen(hwnd, &pt)) return 0;
            const int hit = m_inputSurface.Hit(m_layout, m_dpiScale, static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale,
                                                  static_cast<float>(pt.y - m_winTopPx) / m_dpiScale);
            if (hit >= 0) {
                if (static_cast<size_t>(hit) >= m_slots.size() || !m_slots[hit].activationId) return 0;
                m_rightPressedId = m_slots[hit].activationId;
            }
            m_rightDown = true;
            const auto inputEpoch = m_inputEpoch;
            SetCapture(hwnd);
            const HWND captureOwner = GetCapture();
            if (inputEpoch == m_inputEpoch && (!AllowsClick() || (captureOwner && captureOwner != hwnd))) {
                m_rightDown = false;
                m_rightPressedId = 0;
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const auto inputEpoch = m_inputEpoch;
            if (!m_rightDown) return 0;
            const uint64_t pressed = m_rightPressedId;
            m_rightDown = false;
            m_rightPressedId = 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            RECT client{};
            const bool mapped = GetClientRect(hwnd, &client) && PtInRect(&client, pt) && ClientToScreen(hwnd, &pt);
            const HWND captureOwner = GetCapture();
            if (captureOwner && captureOwner != hwnd) return 0;
            if (captureOwner == hwnd) ReleaseCapture();
            const HWND remainingCapture = GetCapture();
            if (inputEpoch != m_inputEpoch || (remainingCapture && remainingCapture != hwnd)) return 0;
            if (!mapped || !AllowsClick()) return 0;
            const float dipX = static_cast<float>(pt.x - m_winLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_winTopPx) / m_dpiScale;
            const int hit = m_inputSurface.Hit(m_layout, m_dpiScale, dipX, dipY);
            if (hit >= 0 && static_cast<size_t>(hit) < m_layout.items.size() &&
                static_cast<size_t>(hit) < m_slots.size() && m_callbacks.onRightClick &&
                activation_click::Matches(pressed, m_slots[hit].activationId)) {
                const bool isTop = (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
                const auto& l = m_layout.items[hit];
                const POINT anchor = m_inputSurface.MenuPoint(l, isTop, m_dpiScale, m_winLeftPx,
                    m_winTopPx, {m_monLeftPx, m_monTopPx, m_monRightPx, m_monBottomPx});
                const auto onRight = m_callbacks.onRightClick;
                onRight(m_slots[hit].sourceToken, pressed, anchor.x, anchor.y, m_monitor);
            } else if (hit < 0 && !pressed && m_callbacks.onGlobalRightClick) {
                const auto onGlobal = m_callbacks.onGlobalRightClick;
                onGlobal(pt.x, pt.y);
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
