#include "pch.h"
#include "ui/PanelFit.h"

#include <system_error>
#include <utility>

#include "shell/ClipboardIO.h"

#include "core/MathUtil.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/Launcher.h"
#include "shell/BluetoothSnapshot.h"
#include "ui/ControlCenterWindow.h"
#include "ui/MacIcons.h"
#include "ui/TextEditLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kControlCenterClass[] = L"MacDockControlCenter";
constexpr float kPanelWidth = 348.0f;
constexpr float kShadowPad = 14.0f;
constexpr float kPanelCorner = 18.0f;
constexpr UINT_PTR kTimerRefresh = 501;
constexpr UINT_PTR kTimerAudioSwitchSync = 502;
constexpr UINT kMsgHotspotUpdated = WM_APP + 91;
constexpr UINT kMsgBtUpdated = WM_APP + 92;
constexpr UINT kMsgLiveValuesReady = WM_APP + 93;

int SignalToBars(int quality) {
    if (quality >= 70) return 3;
    if (quality >= 38) return 2;
    if (quality > 0) return 1;
    return 0;
}

// A compound row shares the panel background. Only the pointer target
// changes tone, so a slider or toggle never sits in a second glass frame.
void DrawRowFeedback(ID2D1DeviceContext* ctx, D2D1_RECT_F rc, bool hovered, bool pressed, bool dark, float s) {
    if (!hovered && !pressed) return;
    LiquidGlass::lens::Fill(ctx, rc, 12.0f * s,
        dark ? D2D1::ColorF(1, 1, 1, pressed ? 0.14f : 0.075f)
             : D2D1::ColorF(0.05f, 0.1f, 0.2f, pressed ? 0.11f : 0.055f));
}

void DrawMacSwitch(ID2D1DeviceContext* ctx, float x, float y, float w, float h, bool on,
                   ID2D1SolidColorBrush* onBg, bool dark) {
    const D2D1_COLOR_F accent =
        onBg ? onBg->GetColor() : D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.98f);
    LiquidGlass::DrawGlassSwitch(ctx, D2D1::RectF(x, y, x + w, y + h), on, false, accent, dark,
                                 std::max(1.0f, h / 22.0f));
}

void DrawLiquidSliderTrack(ID2D1DeviceContext* ctx, float x0, float y0, float w, float h, float ratio,
                           ID2D1Brush* trackB, ID2D1Brush* fillB,
                           ID2D1Brush* glyphBrush, bool isBrightness, bool muted, float s,
                           bool drawInnerIcon = true, bool dark = true, bool hovered = false, bool dragging = false) {
    if (!ctx || h <= 0 || w < h || !trackB || !fillB) return;
    const float r = h * 0.5f;
    const D2D1_RECT_F fullRc = D2D1::RectF(x0, y0, x0 + w, y0 + h);
    ctx->FillRoundedRectangle(D2D1::RoundedRect(fullRc, r, r), trackB);
    const float clamped = mathx::Clamp(ratio, 0.0f, 1.0f);
    const float fillW = std::max(h, w * clamped);
    const D2D1_RECT_F fillRc = D2D1::RectF(x0, y0, x0 + fillW, y0 + h);

    // Item 16（图4）：浅色模式下填充条采用高辨识度苹果蓝渐变（避免纯白填充与浅色底板混成空白），深色模式下保持高对比白冰填充
    const D2D1_GRADIENT_STOP fStops[2] = {
        {0.0f, dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, dragging ? 1.0f : 0.96f)
                    : D2D1::ColorF(0.12f, 0.58f, 1.0f, dragging ? 1.0f : 0.94f)},
        {1.0f, dark ? D2D1::ColorF(0.90f, 0.95f, 1.0f, 0.90f)
                    : D2D1::ColorF(0.04f, 0.48f, 0.98f, 0.92f)},
    };
    if (auto fGrad = LiquidGlass::detail::CachedLinearBrush(ctx, {x0, y0}, {x0, y0 + h}, fStops, 2)) {
        ctx->FillRoundedRectangle(D2D1::RoundedRect(fillRc, r, r), fGrad.get());
    } else {
        ctx->FillRoundedRectangle(D2D1::RoundedRect(fillRc, r, r), fillB);
    }

    const float knobCx = std::clamp(x0 + fillW - h * 0.5f, x0 + h * 0.5f, x0 + w - h * 0.5f);
    const float open = dragging ? 1.0f : (hovered ? 0.60f : 0.12f);
    const float knobR = h * (0.44f + 0.11f * open);
    LiquidGlass::lens::Thumb(ctx, knobCx, y0 + r, knobR * (1.04f + open * 0.15f), knobR, s,
                              open, fStops[0].color, dark);
    winrt::com_ptr<ID2D1SolidColorBrush> knobWhite;
    if (!dark && drawInnerIcon) ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), knobWhite.put());

    if (drawInnerIcon) {
        const float iconCx = x0 + h * 0.54f;
        const float iconCy = y0 + h * 0.5f;
        const float iconSz = h * 0.62f;
        ID2D1Brush* effGlyph = (!dark && knobWhite && clamped > 0.14f) ? knobWhite.get() : glyphBrush;
        if (isBrightness) {
            MacIcons::DrawSun(ctx, iconCx, iconCy, iconSz, effGlyph);
        } else {
            MacIcons::DrawSpeaker(ctx, iconCx, iconCy, iconSz, effGlyph, effGlyph, clamped, muted);
        }
    }
}

}  // namespace

ControlCenterWindow::~ControlCenterWindow() {
    if (m_asyncRefresh) {
        std::lock_guard<std::mutex> lock(m_asyncRefresh->mu);
        m_asyncRefresh->shuttingDown.store(true);
    }
    if (m_hwnd) {
        SystemControl::CancelBluetoothNotifications(m_hwnd);
        SystemControl::CancelHotspotNotifications(m_hwnd);
    }
    ClearWifiPasswordBuffer();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerRefresh);
        KillTimer(m_hwnd, kTimerAudioSwitchSync);
        DestroyWindow(m_hwnd);
    }
}

void ControlCenterWindow::ClearWifiPasswordBuffer() {
    if (!m_pwdInput.empty()) {
        SecureZeroMemory(m_pwdInput.data(), m_pwdInput.size() * sizeof(wchar_t));
        m_pwdInput.clear();
        m_pwdInput.shrink_to_fit();
    }
}

void ControlCenterWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                     MediaSession& media, Callbacks callbacks) {
    m_gfx = &gfx;
    m_media = &media;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &ControlCenterWindow::WndProc;
    wc.lpszClassName = kControlCenterClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                             kControlCenterClass, L"MacDockControlCenter", WS_POPUP, 0, 0, 380, 520,
                             nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void ControlCenterWindow::RefreshLiveValues() {
    // UI 线程仅刷新极轻量的内存缓存快照，所有阻塞硬件/WMI/WLAN/CoreAudio/网络枚举全交后台 RefreshLiveValuesAsync！
    if (m_mode == ControlPanelMode::Bluetooth || m_mode == ControlPanelMode::Main) {
        SystemControl::RequestBluetoothRefresh(m_hwnd, kMsgBtUpdated);
        m_bt = SystemControl::QueryBluetoothState(m_hwnd, kMsgBtUpdated);
    }
    if (m_mode == ControlPanelMode::Main) {
        m_hotspot = SystemControl::QueryHotspotState();
        SystemControl::RequestHotspotRefresh(m_hwnd, kMsgHotspotUpdated);
    }
    if (m_media) {
        m_media->RequestRefresh();
        m_mediaSnap = m_media->Snapshot();
    }
    RefreshLiveValuesAsync(false);
}

void ControlCenterWindow::RefreshLiveValuesAsync(bool forceWifiRefresh) {
    if (!m_asyncRefresh || m_asyncRefresh->shuttingDown.load() || !m_hwnd) return;
    if (forceWifiRefresh) {
        ++m_wifiRevision;
        m_forceWifiPending = true;
    }
    bool expected = false;
    if (!m_asyncRefresh->busy.compare_exchange_strong(expected, true)) return;
    forceWifiRefresh = m_mode != ControlPanelMode::NetSpeed && std::exchange(m_forceWifiPending, false);

    auto state = m_asyncRefresh;
    const HWND targetHwnd = m_hwnd;
    const ControlPanelMode mode = m_mode;
    const HMONITOR mon = m_monitor;
    const int icoPx = std::clamp(static_cast<int>(std::lround(28.0f * m_dpiScale)), 28, 64);
    std::unordered_set<std::wstring> existingIconPaths;
    if (mode == ControlPanelMode::NetSpeed) {
        for (const auto& [k, v] : m_netAppIcons) existingIconPaths.insert(k);
    }

    auto read = [state = std::move(state), targetHwnd, mode, mon, icoPx, forceWifiRefresh,
                 wifiRevision = m_wifiRevision, existingIconPaths = std::move(existingIconPaths)]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        AsyncLiveBundle bundle{};
        bundle.mode = mode;
        bundle.wifiRevision = wifiRevision;

        try {
            if (mode == ControlPanelMode::NetSpeed) {
                bundle.netUsage = SystemAudio::SampleAppNetworkUsage();
                for (const auto& app : bundle.netUsage.apps) {
                    if (!app.exePath.empty() && existingIconPaths.count(app.exePath) == 0 &&
                        bundle.newIcons.find(app.exePath) == bundle.newIcons.end()) {
                        bundle.newIcons[app.exePath] = IconExtractor::Extract(app.exePath, icoPx);
                    }
                }
                bundle.hasNetUsage = true;
                bundle.valid = true;
            } else {
                bundle.wifi = SystemControl::QueryWifiState(forceWifiRefresh);
                bundle.display = SystemControl::QueryDisplayState(mon);
                bundle.battery = SystemAudio::QueryBattery();
                bundle.desktopIconsVisible = SystemControl::AreDesktopIconsVisible();
                bundle.audioDevices = SystemAudio::EnumerateOutputDevices();
                bundle.hasHardware = true;
                bundle.valid = true;
            }
        } catch (...) {
            // Keep last valid UI values; a waiting explicit request still needs a completion.
            bundle.valid = false;
        }

        if (SUCCEEDED(hrCo)) CoUninitialize();

        std::lock_guard<std::mutex> lock(state->mu);
        state->busy.store(false);
        if (state->shuttingDown.load()) return;
        DWORD pid = 0;
        if (!GetWindowThreadProcessId(targetHwnd, &pid) || pid != GetCurrentProcessId()) return;
        if (bundle.valid) state->pending = std::move(bundle);
        PostMessageW(targetHwnd, kMsgLiveValuesReady, 0, 0);
    };
    try {
        std::thread(std::move(read)).detach();
    } catch (const std::system_error&) {
        m_asyncRefresh->busy.store(false);
        m_forceWifiPending |= forceWifiRefresh;  // retry at the next refresh
    }
}

void ControlCenterWindow::ConfigurePanelSizeAndPosition() {
    m_panelW = kPanelWidth;
    switch (m_mode) {
        case ControlPanelMode::Main:
            m_panelH = m_display.hardwareBrightnessSupported ? 488.0f : 474.0f;
            break;
        case ControlPanelMode::Wifi:
            m_panelH = !m_wifi.hasAdapter ? 248.0f : (m_enteringWifiPwd ? 454.0f : 430.0f);
            break;
        case ControlPanelMode::Bluetooth:
            m_panelH = 388.0f;
            break;
        case ControlPanelMode::Display:
            m_panelH = m_display.hardwareBrightnessSupported ? 416.0f : 344.0f;
            break;
        case ControlPanelMode::Sound: {
            const size_t visDevs = std::clamp<size_t>(m_audioDevices.size(), 1, 4);
            const float devCardH = 34.0f + static_cast<float>(visDevs) * 38.0f + 8.0f;
            m_panelH = 166.0f + devCardH + 10.0f + 64.0f + 14.0f;
            break;
        }
        case ControlPanelMode::Battery:
            m_panelH = 314.0f;
            break;
        case ControlPanelMode::NetSpeed:
            m_panelH = 448.0f;
            break;
    }

    const auto area=panel_fit::Monitor(m_monitor).rcWork;
    m_dpiScale=panel_fit::Scale(area,panel_fit::Dpi(m_monitor,m_dpiScale),{m_panelW,m_panelH,kShadowPad});
    m_glass.ConfigureCard(m_panelW, m_panelH, kShadowPad, kPanelCorner, m_dpiScale, m_theme, 34.0f,
                          LiquidGlass::ContentTint(m_theme.dark));
    m_headerFmt =
        m_glass.CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bigPctFmt =
        m_glass.CreateTextFormat(30.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    m_titleFmt =
        m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_subFmt =
        m_glass.CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_centerFmt =
        m_glass.CreateTextFormat(11.6f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_rightFmt =
        m_glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_TRAILING, true);
    m_smallFmt =
        m_glass.CreateTextFormat(10.2f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    if (m_gfx && m_gfx->DWriteFactory()) {
        m_appleHeaderFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 13.5f * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_appleSpeedFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 17.5f * m_dpiScale, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING, false);
        m_appleTitleFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 11.8f * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_appleSubFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 9.8f * m_dpiScale, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_appleRightFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 10.6f * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_TRAILING, false);
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(m_monitor, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const int padPx = static_cast<int>(m_glass.ShadowPadPx());
    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int gapPx = static_cast<int>(6.0f * m_dpiScale);
    // Negative screen coordinates are normal on a monitor to the left or
    // above the primary. Only the pair (-1,-1) denotes the keyboard shortcut.
    const bool anchored=m_anchorScreenX!=-1 || m_anchorScreenY!=-1;
    int left = static_cast<int>(mi.rcMonitor.right) - winW + padPx - static_cast<int>(10.0f * m_dpiScale);
    int top = static_cast<int>(mi.rcMonitor.top) + static_cast<int>(34.0f * m_dpiScale) - padPx;

    // 模块5 #2：左/右停靠菜单栏弹出控制中心紧贴侧栏水平展开，绝不再飞回屏幕顶部或压盖侧栏！
    if (m_barPosition == L"left" && anchored) {
        left = m_anchorScreenX + gapPx - padPx;
        top = (m_anchorScreenY != -1) ? (m_anchorScreenY - winH / 2) : top;
    } else if (m_barPosition == L"right" && anchored) {
        left = m_anchorScreenX - winW + padPx - gapPx;
        top = (m_anchorScreenY != -1) ? (m_anchorScreenY - winH / 2) : top;
    } else if (anchored) {
        left = m_anchorScreenX - winW / 2;
        if (m_anchorScreenY != -1) {
            top = m_anchorScreenY + static_cast<int>(2.0f * m_dpiScale) - padPx;
        }
    }
    const auto pos=panel_fit::Place(area,winW,winH,left,top);
    SetWindowPos(m_hwnd, HWND_TOPMOST, pos.x, pos.y, winW, winH, SWP_SHOWWINDOW);
}

void ControlCenterWindow::ToggleMode(ControlPanelMode mode, HMONITOR monitor, float dpiScale,
                                     const Theme& theme, const State& state, int anchorScreenX,
                                     int anchorScreenY, const std::wstring& barPosition) {
    // Item 10：面板已展开时再次点击对应顶部栏入口（含已钻取子面板后点击控制中心图标）直接关闭，不再无响应或重开
    if (m_visible && (m_mode == mode || (mode == ControlPanelMode::Main && m_drilledFromMain))) {
        Hide();
        return;
    }
    if (!m_visible && m_lastHideTickMs != 0 && m_lastHideMode == mode &&
        (GetTickCount64() - m_lastHideTickMs) < 220) {
        return;
    }
    if (!m_hwnd) return;

    m_mode = mode;
    m_drilledFromMain = false;
    m_anchorScreenX = anchorScreenX;
    m_anchorScreenY = anchorScreenY;
    m_barPosition = (barPosition == L"left" || barPosition == L"right") ? barPosition : L"top";
    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    float targetDpiScale = std::max(1.0f, dpiScale);
    UINT monDpiX = 96, monDpiY = 96;
    if (m_monitor && SUCCEEDED(GetDpiForMonitor(m_monitor, MDT_EFFECTIVE_DPI, &monDpiX, &monDpiY)) && monDpiX > 0) {
        targetDpiScale = std::max(1.0f, static_cast<float>(monDpiX) / 96.0f);
    }
    m_dpiScale = targetDpiScale;
    m_theme = theme;
    m_state = state;
    m_hoverZone = -1;
    CancelInput();
    m_listScrollDip = 0.0f;
    m_statusHint.clear();
    m_enteringWifiPwd = false;
    m_pwdTargetSsid.clear();
    ClearWifiPasswordBuffer();

    // 极速快读轻量本地状态首帧立即上屏，耗时的硬件/WLAN/CoreAudio 枚举完全交由后台线程无卡顿回填
    m_battery = SystemAudio::QueryBattery();
    SystemAudio::GetVolume(m_volume, m_muted);
    m_visible = true;
    ConfigurePanelSizeAndPosition();
    RebuildZones();
    Redraw();
    RefreshLiveValues();

    SetForegroundWindow(m_hwnd);
    SetTimer(m_hwnd, kTimerRefresh, (mode == ControlPanelMode::NetSpeed) ? 1000 : 2200, nullptr);
}

void ControlCenterWindow::Hide() {
    if (!m_visible) return;
    m_visible = false;
    m_lastHideTickMs = GetTickCount64();
    m_lastHideMode = m_mode;
    CancelInput();
    m_enteringWifiPwd = false;
    m_pwdTargetSsid.clear();
    ClearWifiPasswordBuffer();
    KillTimer(m_hwnd, kTimerRefresh);
    KillTimer(m_hwnd, kTimerAudioSwitchSync);
    ShowWindow(m_hwnd, SW_HIDE);
    ReleaseSurfaces();
}

void ControlCenterWindow::ReleaseSurfaces() {
    m_glass.ReleaseSurfaces();
    m_headerFmt = nullptr;
    m_bigPctFmt = nullptr;
    m_titleFmt = nullptr;
    m_subFmt = nullptr;
    m_centerFmt = nullptr;
    m_rightFmt = nullptr;
    m_smallFmt = nullptr;
    m_appleHeaderFmt = nullptr;
    m_appleSpeedFmt = nullptr;
    m_appleTitleFmt = nullptr;
    m_appleSubFmt = nullptr;
    m_appleRightFmt = nullptr;
}

void ControlCenterWindow::RefreshBatteryState() {
    m_battery = SystemAudio::QueryBattery();
    if (m_visible && m_mode == ControlPanelMode::Battery) {
        Redraw();
    }
}

void ControlCenterWindow::ClampListScroll() {
    float maxScroll = 0.0f;
    if (m_mode == ControlPanelMode::Wifi) {
        size_t availWifi = 0;
        for (const auto& n : m_wifi.networks) {
            if (!n.connected) ++availWifi;
        }
        maxScroll = std::max(0.0f, static_cast<float>(availWifi) * 40.0f - 220.0f);
    } else if (m_mode == ControlPanelMode::Bluetooth) {
        maxScroll = std::max(0.0f, static_cast<float>(m_bt.devices.size()) * 48.0f - 240.0f);
    } else if (m_mode == ControlPanelMode::Sound) {
        maxScroll = std::max(0.0f, static_cast<float>(m_audioDevices.size()) * 38.0f - 152.0f);
    } else if (m_mode == ControlPanelMode::NetSpeed) {
        maxScroll = std::max(0.0f, static_cast<float>(m_netUsage.apps.size()) * 46.0f - 252.0f);
    }
    m_listScrollDip = mathx::Clamp(m_listScrollDip, 0.0f, maxScroll);
}

void ControlCenterWindow::SubmitWifiPassword() {
    if (m_pwdTargetSsid.empty()) return;
    const bool ok = SystemControl::ConnectWifiProfile(m_pwdTargetSsid, L"", m_pwdInput);
    m_statusHint = ok ? (L"正在连接 " + m_pwdTargetSsid + L"…") : L"连接请求失败，请检查密码";
    m_enteringWifiPwd = false;
    ClearWifiPasswordBuffer();
    ConfigurePanelSizeAndPosition();
    RebuildZones();
    Redraw();
    RefreshLiveValuesAsync(true);
    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
}

void ControlCenterWindow::RebuildZones() {
    ClampListScroll();
    m_zones.clear();
    m_activeBriTrack = {};
    m_activeVolTrack = {};

    if (m_mode == ControlPanelMode::Main) {
        // 1. 左上三枚独立液态胶囊：Wi-Fi（无网卡时整颗合并为有线网络入口）/ 蓝牙 / 原生任务栏
        if (m_wifi.hasAdapter) {
            m_zones.push_back({HitKind::WifiToggleCircle, 0, {18.0f, 18.0f, 34.0f, 34.0f}});
            m_zones.push_back({HitKind::WifiOpenSub, 0, {54.0f, 14.0f, 118.0f, 44.0f}});
        } else {
            m_zones.push_back({HitKind::WifiOpenSub, 0, {14.0f, 14.0f, 158.0f, 44.0f}});
        }

        m_zones.push_back({HitKind::BtToggleCircle, 0, {18.0f, 68.0f, 34.0f, 34.0f}});
        m_zones.push_back({HitKind::BtOpenSub, 0, {54.0f, 64.0f, 118.0f, 44.0f}});

        m_zones.push_back({HitKind::TaskbarRow, 0, {14.0f, 114.0f, 158.0f, 44.0f}});

        // 2. 右上液态玻璃大号音乐方卡（156 x 144）
        m_zones.push_back({HitKind::MediaOpenPlayer, 0, {180.0f, 14.0f, 154.0f, 96.0f}});
        m_zones.push_back({HitKind::MediaPrev, 0, {194.0f, 116.0f, 36.0f, 34.0f}});
        m_zones.push_back({HitKind::MediaPlay, 0, {239.0f, 116.0f, 36.0f, 34.0f}});
        m_zones.push_back({HitKind::MediaNext, 0, {284.0f, 116.0f, 36.0f, 34.0f}});

        // 3. 中上行：台前调度双宽胶囊 + 桌面收纳框圆球 + 桌面图标圆球
        m_zones.push_back({HitKind::StageTile, 0, {14.0f, 168.0f, 158.0f, 52.0f}});
        m_zones.push_back({HitKind::DesktopBoxesOrb, 0, {184.0f, 168.0f, 70.0f, 52.0f}});
        m_zones.push_back({HitKind::DesktopIconsOrb, 0, {264.0f, 168.0f, 70.0f, 52.0f}});

        // 4. 中下行：5 枚液态水晶圆钮矩阵（电脑热点 / 深色模式 / 夜览护眼 / 自动隐藏 / 桌面组件）
        const float orbGap = 8.0f;
        const float orbW = (m_panelW - 28.0f - orbGap * 4.0f) / 5.0f;
        m_zones.push_back({HitKind::HotspotTile, 0, {14.0f, 230.0f, orbW, 64.0f}});
        m_zones.push_back({HitKind::DarkModeTile, 0, {14.0f + (orbW + orbGap), 230.0f, orbW, 64.0f}});
        m_zones.push_back({HitKind::NightShiftTile, 0, {14.0f + (orbW + orbGap) * 2.0f, 230.0f, orbW, 64.0f}});
        m_zones.push_back({HitKind::IslandOrb, 0, {14.0f + (orbW + orbGap) * 3.0f, 230.0f, orbW, 64.0f}});
        m_zones.push_back({HitKind::WidgetsOrb, 0, {14.0f + (orbW + orbGap) * 4.0f, 230.0f, orbW, 64.0f}});

        // 5. 声音液态胶囊滑块（UX-17：静音图标与音量轨道物理分离，点击最左低音量绝不误触静音）
        const float volY = 304.0f;
        m_zones.push_back({HitKind::SoundOpenSub, 0, {14.0f, volY, 320.0f, 26.0f}});
        m_zones.push_back({HitKind::VolumeMute, 0, {24.0f, volY + 28.0f, 26.0f, 22.0f}});
        m_activeVolTrack = {56.0f, volY + 28.0f, 266.0f, 22.0f};
        m_zones.push_back({HitKind::VolumeSlider, 0, m_activeVolTrack});

        // 6. 显示器液态胶囊滑块（图2倒数第一条）
        const float dispY = 374.0f;
        const float dispH = m_display.hardwareBrightnessSupported ? 62.0f : 48.0f;
        if (m_display.hardwareBrightnessSupported) {
            m_zones.push_back({HitKind::DisplayOpenSub, 0, {14.0f, dispY, 320.0f, 26.0f}});
            m_activeBriTrack = {26.0f, dispY + 28.0f, 296.0f, 22.0f};
            m_zones.push_back({HitKind::BrightnessSlider, 0, m_activeBriTrack});
        } else {
            m_zones.push_back({HitKind::DisplayOpenSub, 0, {14.0f, dispY, 320.0f, dispH}});
        }

        // 7. 最底部「编辑控制」胶囊按钮（对应图2「下方的编辑控制」）
        const float editY = dispY + dispH + 10.0f;
        m_zones.push_back({HitKind::EditControlsBtn, 0, {114.0f, editY, 120.0f, 28.0f}});
        return;
    }

    if (m_drilledFromMain) {
        m_zones.push_back({HitKind::BackToMain, 0, {12.0f, 12.0f, 28.0f, 28.0f}});
    }

    if (m_mode == ControlPanelMode::Wifi) {
        if (!m_wifi.hasAdapter) {
            m_zones.push_back({HitKind::SubRefresh, 0, {m_panelW - 42.0f, 14.0f, 26.0f, 24.0f}});
            m_zones.push_back({HitKind::OpenNetworkSettings, 0, {14.0f, 196.0f, m_panelW - 28.0f, 36.0f}});
        } else {
            m_zones.push_back({HitKind::SubRefresh, 0, {m_panelW - 92.0f, 14.0f, 26.0f, 24.0f}});
            m_zones.push_back({HitKind::SubMasterToggle, 0, {m_panelW - 58.0f, 15.0f, 42.0f, 22.0f}});

            if (m_wifi.radioOn) {
                float y = 56.0f;
                if (m_wifi.connected) {
                    m_zones.push_back({HitKind::WifiDisconnect, 0, {m_panelW - 84.0f, y + 12.0f, 60.0f, 26.0f}});
                    y += 62.0f;
                }
                if (m_enteringWifiPwd) {
                    m_zones.push_back({HitKind::WifiPwdCancel, 0, {24.0f, y + 60.0f, 136.0f, 28.0f}});
                    // 与绘制矩形 [172, m_panelW-24] 100% 像素对齐，消除右侧 14 DIP 点击死区
                    m_zones.push_back({HitKind::WifiPwdConnect, 0, {172.0f, y + 60.0f, m_panelW - 196.0f, 28.0f}});
                    y += 104.0f;
                }
                y += 22.0f;
                const float listTop = y;
                const float listBot = m_panelH - 32.0f;
                bool hasOtherNetworks = false;
                for (const auto& n : m_wifi.networks) {
                    if (!n.connected) {
                        hasOtherNetworks = true;
                        break;
                    }
                }
                if (m_wifi.locationPermissionDenied && !hasOtherNetworks) {
                    m_zones.push_back({HitKind::OpenLocationSettings, 0,
                                       {24.0f, listTop + 56.0f, m_panelW - 48.0f, 32.0f}});
                }
                float rowY = listTop - m_listScrollDip;
                for (size_t i = 0; i < m_wifi.networks.size(); ++i) {
                    if (m_wifi.networks[i].connected) continue;
                    const float clipTop = std::max(rowY, listTop);
                    const float clipBot = std::min(rowY + 36.0f, listBot);
                    if (clipBot > clipTop + 1.0f) {
                        m_zones.push_back({HitKind::WifiNetworkRow, static_cast<int>(i),
                                           {14.0f, clipTop, m_panelW - 28.0f, clipBot - clipTop}});
                    }
                    rowY += 40.0f;
                }
            }
        }
    } else if (m_mode == ControlPanelMode::Bluetooth) {
        m_zones.push_back({HitKind::SubRefresh, 0, {m_panelW - 92.0f, 14.0f, 26.0f, 24.0f}});
        m_zones.push_back({HitKind::SubMasterToggle, 0, {m_panelW - 58.0f, 15.0f, 42.0f, 22.0f}});
        if (bluetooth_snapshot::ShowDeviceList(m_bt) && !m_bt.devices.empty()) {
            const float listTop = 80.0f;
            const float listBot = m_panelH - 18.0f;
            float rowY = listTop - m_listScrollDip;
            for (size_t i = 0; i < m_bt.devices.size(); ++i) {
                const float clipTop = std::max(rowY, listTop);
                const float clipBot = std::min(rowY + 44.0f, listBot);
                if (clipBot > clipTop + 1.0f) {
                    m_zones.push_back({HitKind::BluetoothDeviceRow, static_cast<int>(i),
                                       {14.0f, clipTop, m_panelW - 28.0f, clipBot - clipTop}});
                }
                rowY += 48.0f;
            }
        }
    } else if (m_mode == ControlPanelMode::Display) {
        float y = 56.0f;
        if (m_display.hardwareBrightnessSupported) {
            m_activeBriTrack = {26.0f, y + 32.0f, 296.0f, 24.0f};
            m_zones.push_back({HitKind::BrightnessSlider, 0, m_activeBriTrack});
            y += 74.0f;
        }

        const float modeW = (m_panelW - 44.0f) / 3.0f;
        m_zones.push_back({HitKind::DarkModeTile, 0, {14.0f, y, modeW, 74.0f}});
        m_zones.push_back({HitKind::NightShiftTile, 0, {14.0f + modeW + 8.0f, y, modeW, 74.0f}});
        m_zones.push_back({HitKind::TrueToneTile, 0, {14.0f + (modeW + 8.0f) * 2.0f, y, modeW, 74.0f}});
        y += 86.0f;

        if (!m_display.availableRefreshRates.empty()) {
            const size_t nHz = m_display.availableRefreshRates.size();
            const float gap = 6.0f;
            const float pillW = (m_panelW - 44.0f - gap * static_cast<float>(nHz - 1)) / static_cast<float>(nHz);
            for (size_t i = 0; i < nHz; ++i) {
                m_zones.push_back({HitKind::DisplayHzPill, static_cast<int>(i),
                                   {22.0f + i * (pillW + gap), y + 28.0f, pillW, 28.0f}});
            }
            y += 72.0f;
        }

        for (size_t i = 0; i < m_display.resolutionOptions.size() && i < 3; ++i) {
            m_zones.push_back({HitKind::DisplayResRow, static_cast<int>(i),
                               {18.0f, y + 26.0f + static_cast<float>(i) * 30.0f, m_panelW - 36.0f, 28.0f}});
        }
    } else if (m_mode == ControlPanelMode::Sound) {
        m_zones.push_back({HitKind::SubRefresh, 0, {m_panelW - 44.0f, 12.0f, 28.0f, 26.0f}});
        // UX-17：静音按钮与音量滑动轨道彻底分离，拖到最左低音量不误触静音
        m_zones.push_back({HitKind::VolumeMute, 0, {24.0f, 84.0f, 26.0f, 24.0f}});
        m_activeVolTrack = {56.0f, 84.0f, 266.0f, 24.0f};
        m_zones.push_back({HitKind::VolumeSlider, 0, m_activeVolTrack});
        m_zones.push_back({HitKind::SoundPresetMute, 0, {24.0f, 118.0f, 94.0f, 26.0f}});
        m_zones.push_back({HitKind::SoundPreset50, 0, {127.0f, 118.0f, 94.0f, 26.0f}});
        m_zones.push_back({HitKind::SoundPreset100, 0, {230.0f, 118.0f, 94.0f, 26.0f}});

        // 音频输出设备一键切换列表（位于音量与媒体卡片之间，隐藏 Dock 时也可从 Finder 栏一键查看和切换设备！）
        const size_t visDevs = std::clamp<size_t>(m_audioDevices.size(), 1, 4);
        const float devCardTop = 166.0f;
        const float devCardH = 34.0f + static_cast<float>(visDevs) * 38.0f + 8.0f;
        const float listTop = devCardTop + 32.0f;
        const float listBottom = devCardTop + devCardH - 6.0f;
        for (size_t i = 0; i < m_audioDevices.size(); ++i) {
            const float ry = listTop + static_cast<float>(i) * 38.0f - m_listScrollDip;
            const float clipTop = std::max(ry, listTop);
            const float clipBot = std::min(ry + 34.0f, listBottom);
            if (clipBot <= clipTop + 1.0f) continue;
            m_zones.push_back({HitKind::AudioDeviceRow, static_cast<int>(i),
                               {20.0f, clipTop, m_panelW - 40.0f, clipBot - clipTop}});
        }

        const float mediaTop = devCardTop + devCardH + 10.0f;
        m_zones.push_back({HitKind::MediaPrev, 0, {230.0f, mediaTop + 16.0f, 30.0f, 30.0f}});
        m_zones.push_back({HitKind::MediaPlay, 0, {262.0f, mediaTop + 16.0f, 30.0f, 30.0f}});
        m_zones.push_back({HitKind::MediaNext, 0, {294.0f, mediaTop + 16.0f, 30.0f, 30.0f}});
    } else if (m_mode == ControlPanelMode::Battery) {
        m_zones.push_back({HitKind::BatteryPowerSaverToggle, 0, {14.0f, 204.0f, m_panelW - 28.0f, 52.0f}});
        m_zones.push_back({HitKind::EditControlsBtn, 0, {14.0f, 264.0f, m_panelW - 28.0f, 34.0f}});
    } else if (m_mode == ControlPanelMode::NetSpeed) {
        m_zones.push_back({HitKind::NetSpeedReset, 0, {m_panelW - 104.0f, 13.0f, 58.0f, 24.0f}});
        m_zones.push_back({HitKind::SubRefresh, 0, {m_panelW - 42.0f, 13.0f, 26.0f, 24.0f}});
    }
}

void ControlCenterWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(kPanelCorner * s);

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        switch (m_mode) {
            case ControlPanelMode::Main: DrawMainView(ctx, s); break;
            case ControlPanelMode::Wifi: DrawWifiView(ctx, s); break;
            case ControlPanelMode::Bluetooth: DrawBluetoothView(ctx, s); break;
            case ControlPanelMode::Display: DrawDisplayView(ctx, s); break;
            case ControlPanelMode::Sound: DrawSoundView(ctx, s); break;
            case ControlPanelMode::Battery: DrawBatteryView(ctx, s); break;
            case ControlPanelMode::NetSpeed: DrawNetSpeedView(ctx, s); break;
        }
    });
}

void ControlCenterWindow::DrawMainView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> glassHover, glassPress, accentB, accentPressB,
        amberB, pinkB, greenB, textB, subB, whiteB, darkGlyphB, trackB, iconHoverBg;
    // Item 16（参考图4）：深色模式用通透微白叠层，浅色模式改用高辨识度冷灰叠层与苹果蓝选中态，彻底消除“白底白按钮无区分”！
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.23f) : D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.120f), glassHover.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.33f) : D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.185f), glassPress.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.42f, 0.88f, 0.98f), accentPressB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.96f), amberB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.26f, 0.44f, 0.95f), pinkB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), greenB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.76f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.18f, 0.22f, 0.92f), darkGlyphB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(0, 0, 0, 0.32f) : D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.135f), trackB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.28f) : D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.175f), iconHoverBg.put());

    auto isHovered = [&](HitKind k) {
        return m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
               m_zones[m_hoverZone].kind == k;
    };
    auto isPressed = [&](HitKind k) {
        return m_pressedZone >= 0 && static_cast<size_t>(m_pressedZone) < m_zones.size() &&
               m_zones[m_pressedZone].kind == k;
    };
    winrt::com_ptr<ID2D1SolidColorBrush> groupB,edgeB;
    ctx->CreateSolidColorBrush(m_theme.dark ? D2D1::ColorF(1,1,1,.082f)
                                             : D2D1::ColorF(1,1,1,.63f),groupB.put());
    ctx->CreateSolidColorBrush(m_theme.dark ? D2D1::ColorF(1,1,1,.115f)
                                             : D2D1::ColorF(.06f,.13f,.24f,.075f),edgeB.put());
    auto drawButton = [&](float x, float y, float w, float h, bool hov, bool prs, bool sel) {
        const auto rc=D2D1::RectF(x*s,y*s,(x+w)*s,(y+h)*s);
        const float radius=std::min(h*.5f,15.f)*s;
        const auto shape=D2D1::RoundedRect(rc,radius,radius);
        if(sel) LiquidGlass::DrawVibrantSelectionRow(ctx,rc,radius,false,s);
        else {
            ctx->FillRoundedRectangle(shape,groupB.get());
            ctx->DrawRoundedRectangle(shape,edgeB.get(),std::max(1.f,s*.75f));
        }
        if(hov || prs) ctx->FillRoundedRectangle(shape,prs ? glassPress.get() : glassHover.get());
    };
    // Two peer groups, with no extra opaque plate behind the individual rows.
    drawButton(12,12,160,146,false,false,false);
    drawButton(182,12,154,146,false,false,false);
    for(float y:{61.f,111.f}) ctx->DrawLine({56*s,y*s},{160*s,y*s},edgeB.get(),std::max(1.f,s*.65f));

    // Connection toggles and their disclosure regions have separate hit targets.
    auto drawConnPill = [&](float yDip, bool active, const wchar_t* title, const std::wstring& sub,
                            int iconType, bool hovRow, bool prsRow, bool hovCircle, bool prsCircle) {
        DrawRowFeedback(ctx, D2D1::RectF(55 * s, yDip * s, 172 * s, (yDip + 44) * s),
                        hovRow, prsRow, m_theme.dark, s);
        const float cx = 36.0f * s;
        const float cy = (yDip + 22.0f) * s;
        const float cr = (prsCircle ? 14.2f : 15.0f) * s;
        LiquidGlass::DrawGlassOrb(ctx, cx, cy, cr, hovCircle, active, D2D1::ColorF(0x0878fc),
                                  m_theme.dark, s, prsCircle);
        ID2D1Brush* glyph = active ? whiteB.get() : textB.get();
        if (iconType == 0) {
            if (ResolveNetworkIconKind(m_wifi.hasAdapter) == NetworkIconKind::WiredNetwork) {
                MacIcons::DrawEthernetNetwork(ctx, cx, cy, 14.5f * s, glyph, active ? whiteB.get() : subB.get(),
                                              !m_wifi.ethernetConnected);
            } else {
                MacIcons::DrawWifi(ctx, cx, cy, 14.5f * s, glyph, active ? whiteB.get() : subB.get(),
                                   m_wifi.connected ? SignalToBars(m_wifi.connectedSignal) : 3, !m_wifi.radioOn);
            }
        } else if (iconType == 1) {
            MacIcons::DrawBluetooth(ctx, cx, cy, 15.0f * s, glyph, !m_bt.radioOn);
        } else {
            MacIcons::DrawTaskbarGlyph(ctx, cx, cy, 14.5f * s, glyph);
        }
        if (m_titleFmt) {
            ctx->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_titleFmt.get(),
                           D2D1::RectF(56.0f * s, (yDip + 5.0f) * s, 148.0f * s, (yDip + 23.0f) * s),
                           textB.get());
        }
        if (m_subFmt) {
            ctx->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_subFmt.get(),
                           D2D1::RectF(56.0f * s, (yDip + 22.0f) * s, 148.0f * s, (yDip + 39.0f) * s),
                           subB.get());
        }
        if (iconType != 2) {
            MacIcons::DrawChevron(ctx, 158.0f * s, (yDip + 22.0f) * s, 9.5f * s, subB.get(), true);
        }
    };

    if (ResolveNetworkIconKind(m_wifi.hasAdapter) == NetworkIconKind::WiredNetwork) {
        const std::wstring wiredSub =
            m_wifi.ethernetConnected ? (!m_wifi.ethernetName.empty() ? m_wifi.ethernetName : L"已连接") : L"未连接";
        drawConnPill(14.0f, m_wifi.ethernetConnected, L"有线网络", wiredSub, 0,
                     isHovered(HitKind::WifiOpenSub), isPressed(HitKind::WifiOpenSub), false, false);
    } else {
        drawConnPill(14.0f, m_wifi.radioOn, L"Wi-Fi",
                     m_wifi.connected ? m_wifi.connectedSsid : (m_wifi.radioOn ? L"未连接" : L"已关闭"), 0,
                     isHovered(HitKind::WifiOpenSub), isPressed(HitKind::WifiOpenSub),
                     isHovered(HitKind::WifiToggleCircle), isPressed(HitKind::WifiToggleCircle));
    }
    drawConnPill(64.0f, m_bt.radioOn, L"蓝牙",
                 m_bt.radioOn ? (!m_bt.primaryConnectedName.empty() ? m_bt.primaryConnectedName : L"打开")
                              : (m_bt.radioKnown ? (m_bt.hasAdapter ? L"已关闭" : L"未检测到适配器")
                                                 : (m_bt.listState == BluetoothListState::Loading ? L"正在读取…" : L"状态未知")),
                 1, isHovered(HitKind::BtOpenSub), isPressed(HitKind::BtOpenSub),
                 isHovered(HitKind::BtToggleCircle), isPressed(HitKind::BtToggleCircle));
    drawConnPill(114.0f, m_state.nativeTaskbarHidden, L"原生任务栏",
                 m_state.nativeTaskbarHidden ? L"已隐藏" : L"已显示", 2,
                 isHovered(HitKind::TaskbarRow), isPressed(HitKind::TaskbarRow),
                 isHovered(HitKind::TaskbarRow), isPressed(HitKind::TaskbarRow));

    // Music shares the same surface. Give only the player link hover feedback.
    DrawRowFeedback(ctx, D2D1::RectF(184 * s, 18 * s, 334 * s, 109 * s),
                    isHovered(HitKind::MediaOpenPlayer), isPressed(HitKind::MediaOpenPlayer), m_theme.dark, s);
    {
        const D2D1_RECT_F artRc = D2D1::RectF(194.0f * s, 26.0f * s, 232.0f * s, 64.0f * s);
        const D2D1_ROUNDED_RECT artRR = D2D1::RoundedRect(artRc, 9.0f * s, 9.0f * s);
        bool drewArt = false;
        if (!m_mediaSnap.albumArt.Empty()) {
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            winrt::com_ptr<ID2D1Bitmap1> bmp;
            if (SUCCEEDED(ctx->CreateBitmap(
                    D2D1::SizeU(static_cast<UINT32>(m_mediaSnap.albumArt.width),
                                static_cast<UINT32>(m_mediaSnap.albumArt.height)),
                    m_mediaSnap.albumArt.bgra.data(), static_cast<UINT32>(m_mediaSnap.albumArt.width) * 4,
                    props, bmp.put())) &&
                bmp) {
                winrt::com_ptr<ID2D1BitmapBrush1> bb;
                if (SUCCEEDED(ctx->CreateBitmapBrush(bmp.get(), bb.put())) && bb) {
                    bb->SetTransform(
                        D2D1::Matrix3x2F::Scale(38.0f * s / m_mediaSnap.albumArt.width,
                                                38.0f * s / m_mediaSnap.albumArt.height) *
                        D2D1::Matrix3x2F::Translation(artRc.left, artRc.top));
                    bb->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    ctx->FillRoundedRectangle(artRR, bb.get());
                    drewArt = true;
                }
            }
        }
        if (!drewArt) {
            ctx->FillRoundedRectangle(artRR, pinkB.get());
            MacIcons::DrawSpeaker(ctx, 213.0f * s, 45.0f * s, 16.0f * s, whiteB.get(), whiteB.get(), 0.8f,
                                  false);
        }

        const std::wstring mTitle =
            (m_mediaSnap.hasSession && !m_mediaSnap.title.empty()) ? m_mediaSnap.title : L"尚未播放";
        const std::wstring mSub =
            !m_mediaSnap.currentLyric.empty()
                ? m_mediaSnap.currentLyric
                : (m_mediaSnap.hasSession
                       ? (!m_mediaSnap.artist.empty() ? m_mediaSnap.artist : m_mediaSnap.sourceApp)
                       : L"打开播放器");
        if (m_titleFmt) {
            ctx->DrawTextW(mTitle.c_str(), static_cast<UINT32>(mTitle.size()), m_titleFmt.get(),
                           D2D1::RectF(194.0f * s, 70.0f * s, 322.0f * s, 90.0f * s), textB.get());
        }
        if (m_subFmt) {
            ctx->DrawTextW(mSub.c_str(), static_cast<UINT32>(mSub.size()), m_subFmt.get(),
                           D2D1::RectF(194.0f * s, 90.0f * s, 322.0f * s, 108.0f * s),
                           m_mediaSnap.hasSyncedLyrics ? pinkB.get() : subB.get());
        }

        auto drawMediaBtn = [&](HitKind hk, float cxDip) {
            const float cx = cxDip * s;
            const float cy = 133.0f * s;
            const bool hov = isHovered(hk);
            const bool prs = isPressed(hk);
            if (hov || prs) {
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), (prs ? 13.2f : 14.0f) * s,
                                               (prs ? 13.2f : 14.0f) * s),
                                 prs ? glassPress.get() : glassHover.get());
            }
            if (hk == HitKind::MediaPrev) MacIcons::DrawMediaPrev(ctx, cx, cy, 13.5f * s, textB.get());
            else if (hk == HitKind::MediaNext) MacIcons::DrawMediaNext(ctx, cx, cy, 13.5f * s, textB.get());
            else if (m_mediaSnap.playing) MacIcons::DrawMediaPause(ctx, cx, cy, 15.0f * s, textB.get());
            else MacIcons::DrawMediaPlay(ctx, cx, cy, 15.0f * s, textB.get());
        };
        drawMediaBtn(HitKind::MediaPrev, 212.0f);
        drawMediaBtn(HitKind::MediaPlay, 257.0f);
        drawMediaBtn(HitKind::MediaNext, 302.0f);
    }

    // ---- 3. 中上行：台前调度胶囊 + 桌面收纳胶囊 + 桌面图标胶囊（选中态统一采用高对比苹果蓝 + 亮白前景）----
    {
        const bool sel = m_state.stageManagerEnabled;
        const bool hov = isHovered(HitKind::StageTile);
        const bool prs = isPressed(HitKind::StageTile);
        drawButton(14, 168, 158, 52, hov, prs, sel);
        MacIcons::DrawStageManager(ctx, 40.0f * s, 194.0f * s, 17.5f * s, sel ? whiteB.get() : textB.get());
        if (m_titleFmt) {
            ctx->DrawTextW(L"台前调度", 4, m_titleFmt.get(),
                           D2D1::RectF(62.0f * s, 175.0f * s, 162.0f * s, 195.0f * s),
                           sel ? whiteB.get() : textB.get());
        }
        if (m_subFmt) {
            const wchar_t* ss = sel ? L"已开启" : L"已关闭";
            ctx->DrawTextW(ss, static_cast<UINT32>(wcslen(ss)), m_subFmt.get(),
                           D2D1::RectF(62.0f * s, 194.0f * s, 162.0f * s, 212.0f * s),
                           sel ? whiteB.get() : subB.get());
        }
    }

    // 桌面文件夹收纳框开关胶囊圆钮
    {
        const bool sel = m_state.desktopBoxesEnabled;
        const bool hov = isHovered(HitKind::DesktopBoxesOrb);
        const bool prs = isPressed(HitKind::DesktopBoxesOrb);
        drawButton(184, 168, 70, 52, hov, prs, sel);
        ID2D1Brush* fgB = sel ? whiteB.get() : textB.get();
        const D2D1_ROUNDED_RECT folderRR =
            D2D1::RoundedRect(D2D1::RectF(210.5f * s, 178.5f * s, 227.5f * s, 191.5f * s), 2.8f * s, 2.8f * s);
        ctx->DrawRoundedRectangle(folderRR, fgB, 1.4f * s);
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(211.5f * s, 176.2f * s, 219.5f * s, 180.0f * s), 1.6f * s, 1.6f * s),
            fgB);
        if (m_centerFmt) {
            ctx->DrawTextW(L"桌面收纳", 4, m_centerFmt.get(),
                           D2D1::RectF(184.0f * s, 196.0f * s, 254.0f * s, 216.0f * s),
                           sel ? whiteB.get() : textB.get());
        }
    }

    // 纯净桌面图标隐藏钮
    {
        const bool sel = !m_desktopIconsVisible;
        const bool hov = isHovered(HitKind::DesktopIconsOrb);
        const bool prs = isPressed(HitKind::DesktopIconsOrb);
        drawButton(264, 168, 70, 52, hov, prs, sel);
        MacIcons::DrawDisplay(ctx, 299.0f * s, 184.0f * s, 14.5f * s, sel ? whiteB.get() : textB.get());
        if (m_centerFmt) {
            const wchar_t* dlbl = m_desktopIconsVisible ? L"桌面图标" : L"纯净桌面";
            ctx->DrawTextW(dlbl, static_cast<UINT32>(wcslen(dlbl)), m_centerFmt.get(),
                           D2D1::RectF(264.0f * s, 196.0f * s, 334.0f * s, 216.0f * s),
                           sel ? whiteB.get() : textB.get());
        }
    }

    // ---- 4. 中下行：5 枚液态水晶圆球按钮（电脑热点 / 深色 / 夜览 / 自动隐藏 / 小组件）----
    const float orbGap = 8.0f;
    const float orbW = (m_panelW - 28.0f - orbGap * 4.0f) / 5.0f;
    auto drawCrystalOrb = [&](int idx, HitKind hk, bool active, D2D1_COLOR_F activeCol, const wchar_t* label) {
        const float xDip = 14.0f + idx * (orbW + orbGap);
        const float cx = (xDip + orbW * 0.5f) * s;
        const float cy = 251.0f * s;
        const float rad = 18.5f * s;
        LiquidGlass::DrawGlassOrb(ctx, cx, cy, rad, isHovered(hk), active, activeCol, m_theme.dark, s, isPressed(hk));

        ID2D1Brush* gb = active ? whiteB.get() : textB.get();
        if (idx == 0) MacIcons::DrawPersonalHotspot(ctx, cx, cy, 15.5f * s, gb);
        else if (idx == 1) MacIcons::DrawDarkMode(ctx, cx, cy, 15.0f * s, gb);
        else if (idx == 2) MacIcons::DrawNightShift(ctx, cx, cy, 15.5f * s, gb);
        else if (idx == 3) MacIcons::DrawControlCenter(ctx, cx, cy, 14.5f * s, gb, gb);
        else MacIcons::DrawDisplay(ctx, cx, cy, 14.5f * s, gb);

        if (m_centerFmt) {
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_centerFmt.get(),
                           D2D1::RectF((xDip - 3.0f) * s, 274.0f * s, (xDip + orbW + 3.0f) * s, 294.0f * s),
                           textB.get());
        }
    };
    const std::wstring hotspotLbl =
        m_hotspot.transitioning
            ? std::wstring(L"切换中")
            : (m_hotspot.enabled
                   ? (m_hotspot.clientCount > 0 ? (L"热点·" + std::to_wstring(m_hotspot.clientCount))
                                                : std::wstring(L"热点已开"))
                   : std::wstring(L"移动热点"));
    drawCrystalOrb(0, HitKind::HotspotTile, m_hotspot.enabled || m_hotspot.transitioning,
                   m_hotspot.transitioning ? D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.96f)
                                           : D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f),
                   hotspotLbl.c_str());
    drawCrystalOrb(1, HitKind::DarkModeTile, m_state.darkMode, D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f),
                   m_state.darkMode ? L"深色" : L"浅色");
    drawCrystalOrb(2, HitKind::NightShiftTile, m_display.nightShiftEnabled,
                   D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.96f), L"夜览");
    drawCrystalOrb(3, HitKind::IslandOrb, m_state.smartHideEnabled,
                   D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), L"自动隐藏");
    drawCrystalOrb(4, HitKind::WidgetsOrb, m_state.desktopWidgetsEnabled,
                   D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), L"小组件");

    // Audio and display are full-width controls below the five quick toggles.
    drawButton(12,302,324,64,false,false,false);
    drawButton(12,374,324,m_display.hardwareBrightnessSupported ? 62.f : 48.f,false,false,false);
    // ---- 5. 声音 ----
    const float volY = 304.0f;
    const bool volSubHov = isHovered(HitKind::SoundOpenSub);
    const bool volSubPrs = isPressed(HitKind::SoundOpenSub);
    DrawRowFeedback(ctx, D2D1::RectF(14 * s, volY * s, 334 * s, (volY + 28) * s),
                    volSubHov, volSubPrs, m_theme.dark, s);
    if (m_titleFmt) {
        const std::wstring soundHdr =
            m_defaultAudioName.empty() ? L"声音" : (L"声音　" + m_defaultAudioName);
        ctx->DrawTextW(soundHdr.c_str(), static_cast<UINT32>(soundHdr.size()), m_titleFmt.get(),
                       D2D1::RectF(28.0f * s, (volY + 6.0f) * s, 204.0f * s, (volY + 25.0f) * s), textB.get(),
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    if (m_rightFmt) {
        const std::wstring vtxt =
            (m_audioDevices.size() > 1 ? L"切换设备 · " : L"") +
            (m_muted ? std::wstring(L"静音")
                     : (std::to_wstring(static_cast<int>(std::lround(m_volume * 100.0f))) + L"%"));
        ctx->DrawTextW(vtxt.c_str(), static_cast<UINT32>(vtxt.size()), m_rightFmt.get(),
                       D2D1::RectF(210.0f * s, (volY + 6.0f) * s, 304.0f * s, (volY + 25.0f) * s),
                       volSubHov ? textB.get() : subB.get());
    }
    MacIcons::DrawChevron(ctx, 316.0f * s, (volY + 15.0f) * s, 10.5f * s,
                          volSubHov ? textB.get() : subB.get(), true);
    // 独立静音圆钮 + 音量滑块轨道（UX-17：视觉图标与点击区域 100% 物理分离）
    {
        const float muteCx = 37.0f * s;
        const float muteCy = (volY + 39.0f) * s;
        const bool muteHov = isHovered(HitKind::VolumeMute);
        const bool mutePrs = isPressed(HitKind::VolumeMute);
        const float muteR = (mutePrs ? 10.2f : 11.0f) * s;
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(muteCx, muteCy), muteR, muteR),
                         m_muted ? (mutePrs ? accentPressB.get() : accentB.get())
                                 : (mutePrs ? glassPress.get() : (muteHov ? iconHoverBg.get() : trackB.get())));
        MacIcons::DrawSpeaker(ctx, muteCx, muteCy, 13.0f * s,
                              m_muted ? whiteB.get() : textB.get(),
                              m_muted ? whiteB.get() : textB.get(),
                              m_muted ? 0.0f : m_volume, m_muted);
    }
    DrawLiquidSliderTrack(ctx, m_activeVolTrack.x * s, m_activeVolTrack.y * s, m_activeVolTrack.w * s,
                          m_activeVolTrack.h * s, m_muted ? 0.0f : m_volume, trackB.get(), whiteB.get(),
                          darkGlyphB.get(), false, m_muted, s, false, m_theme.dark,
                          isHovered(HitKind::VolumeSlider), m_dragSlider == HitKind::VolumeSlider);

    // ---- 6. 显示器 ----
    const float dispY = 374.0f;
    const float dispH = m_display.hardwareBrightnessSupported ? 62.0f : 48.0f;
    const bool dispHov = isHovered(HitKind::DisplayOpenSub);
    const bool dispPrs = isPressed(HitKind::DisplayOpenSub);
    DrawRowFeedback(ctx, D2D1::RectF(14 * s, dispY * s, 334 * s,
                    (dispY + (m_display.hardwareBrightnessSupported ? 28.0f : dispH)) * s),
                    dispHov, dispPrs, m_theme.dark, s);
    if (m_display.hardwareBrightnessSupported) {
        if (m_titleFmt) {
            ctx->DrawTextW(L"显示器", 3, m_titleFmt.get(),
                           D2D1::RectF(28.0f * s, (dispY + 6.0f) * s, 170.0f * s, (dispY + 25.0f) * s),
                           textB.get());
        }
        if (m_rightFmt) {
            const std::wstring pct =
                std::to_wstring(static_cast<int>(std::lround(m_display.brightness * 100.0f))) + L"%";
            ctx->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), m_rightFmt.get(),
                           D2D1::RectF(210.0f * s, (dispY + 6.0f) * s, 304.0f * s, (dispY + 25.0f) * s),
                           dispHov ? textB.get() : subB.get());
        }
        MacIcons::DrawChevron(ctx, 316.0f * s, (dispY + 15.0f) * s, 10.5f * s,
                              dispHov ? textB.get() : subB.get(), true);
        DrawLiquidSliderTrack(ctx, m_activeBriTrack.x * s, m_activeBriTrack.y * s, m_activeBriTrack.w * s,
                              m_activeBriTrack.h * s, m_display.brightness, trackB.get(), whiteB.get(),
                              darkGlyphB.get(), true, false, s, true, m_theme.dark,
                              isHovered(HitKind::BrightnessSlider), m_dragSlider == HitKind::BrightnessSlider);
    } else {
        MacIcons::DrawDisplay(ctx, 38.0f * s, (dispY + dispH * 0.5f) * s, 16.0f * s, textB.get());
        if (m_titleFmt) {
            wchar_t dsub[80]{};
            swprintf_s(dsub, L"显示器　%d × %d　%d Hz", m_display.currentWidth, m_display.currentHeight,
                       m_display.currentHz);
            ctx->DrawTextW(dsub, static_cast<UINT32>(wcslen(dsub)), m_titleFmt.get(),
                           D2D1::RectF(58.0f * s, dispY * s, 302.0f * s, (dispY + dispH) * s), textB.get());
        }
        MacIcons::DrawChevron(ctx, 316.0f * s, (dispY + dispH * 0.5f) * s, 11.0f * s,
                              dispHov ? textB.get() : subB.get(), true);
    }

    // ---- 7. 底部「编辑控制」液态胶囊 ----
    const float editY = dispY + dispH + 10.0f;
    const bool editHov = isHovered(HitKind::EditControlsBtn);
    const bool editPrs = isPressed(HitKind::EditControlsBtn);
    drawButton(114, editY, 120, 28, editHov, editPrs, false);
    if (m_centerFmt) {
        ctx->DrawTextW(L"编辑控制…", 5, m_centerFmt.get(),
                       D2D1::RectF(114.0f * s, editY * s, 234.0f * s, (editY + 28.0f) * s), textB.get());
    }
}

void ControlCenterWindow::DrawBatteryView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> sepB, greenB, accentB, amberB, amberTextB, redB,
        textB, subB, trackB;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), greenB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 196 / 255.0f, 0.0f, 0.98f), amberB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1.0f, 196 / 255.0f, 0.0f, 0.98f)
                     : D2D1::ColorF(0xB2 / 255.0f, 0x6A / 255.0f, 0.0f, 1.0f),
        amberTextB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.96f), redB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.66f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(0, 0, 0, 0.14f), trackB.put());

    if (m_headerFmt) {
        ctx->DrawTextW(L"电池与充电状态", 7, m_headerFmt.get(),
                       D2D1::RectF(18.0f * s, 13.0f * s, 200.0f * s, 39.0f * s), textB.get());
    }
    if (m_rightFmt) {
        const wchar_t* src =
            m_battery.powerSaver ? L"省电模式已开启" : (m_battery.acConnected ? L"电源适配器" : L"电池供电");
        ctx->DrawTextW(src, static_cast<UINT32>(wcslen(src)), m_rightFmt.get(),
                       D2D1::RectF(180.0f * s, 14.0f * s, (m_panelW - 18.0f) * s, 38.0f * s),
                       m_battery.powerSaver ? amberTextB.get() : (m_battery.acConnected ? greenB.get() : subB.get()));
    }
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    // 主电量与预计充满所需时间卡片

    const std::wstring pctStr = std::to_wstring(m_battery.percent) + L"%";
    if (m_bigPctFmt) {
        ctx->DrawTextW(pctStr.c_str(), static_cast<UINT32>(pctStr.size()), m_bigPctFmt.get(),
                       D2D1::RectF(26.0f * s, 66.0f * s, 160.0f * s, 110.0f * s), textB.get());
    }

    // 预计充满所需时间 / 预计剩余续航核心展示
    const std::wstring timeSummary = SystemAudio::FormatBatteryTimeSummary(m_battery);
    if (m_titleFmt) {
        ctx->DrawTextW(timeSummary.c_str(), static_cast<UINT32>(timeSummary.size()), m_titleFmt.get(),
                       D2D1::RectF(26.0f * s, 114.0f * s, (m_panelW - 26.0f) * s, 138.0f * s),
                       m_battery.powerSaver ? amberTextB.get() : (m_battery.charging ? greenB.get() : accentB.get()));
    }

    // 电量进度条（省电模式同步呈现 macOS 琥珀黄）
    const float bx0 = 26.0f * s;
    const float bx1 = (m_panelW - 26.0f) * s;
    const float by = 145.0f * s;
    const float bh = 10.0f * s;
    ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, by, bx1, by + bh), bh * 0.5f, bh * 0.5f),
                              trackB.get());
    const float fw = std::max(bh, (bx1 - bx0) * (m_battery.percent / 100.0f));
    ID2D1SolidColorBrush* barB =
        m_battery.powerSaver
            ? amberB.get()
            : (m_battery.charging ? greenB.get() : (m_battery.percent <= 20 ? redB.get() : accentB.get()));
    ctx->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, by, bx0 + fw, by + bh), bh * 0.5f, bh * 0.5f),
                              barB);

    // 实时功率与电池容量参数
    if (m_subFmt) {
        wchar_t detail[128]{};
        if (m_battery.maxMwh > 0 && m_battery.powerWatts > 0.1f) {
            swprintf_s(detail, L"实时功率 %.1f W  ·  当前容量 %d / %d mWh", m_battery.powerWatts,
                       m_battery.remainingMwh, m_battery.maxMwh);
        } else if (m_battery.maxMwh > 0) {
            swprintf_s(detail, L"当前电池容量 %d / %d mWh", m_battery.remainingMwh, m_battery.maxMwh);
        } else {
            wcscpy_s(detail, L"智能电源监控已激活 · 自动优化后台功耗");
        }
        ctx->DrawTextW(detail, static_cast<UINT32>(wcslen(detail)), m_subFmt.get(),
                       D2D1::RectF(26.0f * s, 164.0f * s, (m_panelW - 26.0f) * s, 186.0f * s), subB.get());
    }

    // 省电模式一键切换卡片（与 Windows 系统节电/最佳能效及桌面电池小组件实时双向同步）
    const bool psHov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                        m_zones[m_hoverZone].kind == HitKind::BatteryPowerSaverToggle);
    DrawRowFeedback(ctx, D2D1::RectF(14 * s, 204 * s, (m_panelW - 14) * s, 256 * s),
                    psHov, false, m_theme.dark, s);
    if (m_titleFmt) {
        ctx->DrawTextW(L"省电模式", 4, m_titleFmt.get(),
                       D2D1::RectF(26.0f * s, 211.0f * s, (m_panelW - 80.0f) * s, 231.0f * s), textB.get());
    }
    if (m_subFmt) {
        const wchar_t* psSub = m_battery.powerSaver ? L"已开启 · 降低系统能耗并同步桌面小组件"
                                                    : L"降低处理器与后台能耗以延长续航时间";
        ctx->DrawTextW(psSub, static_cast<UINT32>(wcslen(psSub)), m_subFmt.get(),
                       D2D1::RectF(26.0f * s, 232.0f * s, (m_panelW - 80.0f) * s, 249.0f * s),
                       m_battery.powerSaver ? amberTextB.get() : subB.get());
    }
    DrawMacSwitch(ctx, (m_panelW - 64.0f) * s, 219.0f * s, 42.0f * s, 22.0f * s, m_battery.powerSaver,
                  amberB.get(), m_theme.dark);

    // 底部按钮
    const D2D1_RECT_F bRc =
        D2D1::RectF(14.0f * s, 264.0f * s, (m_panelW - 14.0f) * s, 298.0f * s);
    LiquidGlass::DrawGlassPill(ctx, bRc, 17 * s, false, false, {}, m_theme.dark, s);
    if (m_centerFmt) {
        const wchar_t* bt = L"添加桌面「电池」小组件或管理设置…";
        ctx->DrawTextW(bt, static_cast<UINT32>(wcslen(bt)), m_centerFmt.get(), bRc, textB.get());
    }
}

void ControlCenterWindow::DrawWifiView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> cardHover, sepB, accentB, textB, subB, whiteB, trackB,
        iconIdleBg;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.17f) : D2D1::ColorF(0, 0, 0, 0.105f), cardHover.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.62f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.22f) : D2D1::ColorF(0, 0, 0, 0.16f), trackB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.09f), iconIdleBg.put());

    float titleX = 18.0f;
    if (m_drilledFromMain) {
        MacIcons::DrawChevron(ctx, 24.0f * s, 26.0f * s, 13.0f * s, textB.get(), false);
        titleX = 40.0f;
    }
    if (m_headerFmt) {
        const wchar_t* hdr = m_wifi.hasAdapter ? L"Wi-Fi" : L"有线网络";
        ctx->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_headerFmt.get(),
                       D2D1::RectF(titleX * s, 13.0f * s, 220.0f * s, 39.0f * s), textB.get());
    }
    if (!m_wifi.hasAdapter) {
        MacIcons::DrawRefresh(ctx, (m_panelW - 29.0f) * s, 26.0f * s, 14.5f * s, subB.get());
        ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                      sepB.get(), std::max(1.0f, 1.0f * s));
        const float y = 58.0f;
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(m_panelW * 0.5f * s, (y + 38.0f) * s), 20.0f * s, 20.0f * s),
                         m_wifi.ethernetConnected ? accentB.get() : iconIdleBg.get());
        MacIcons::DrawEthernetNetwork(ctx, m_panelW * 0.5f * s, (y + 38.0f) * s, 20.0f * s,
                                      m_wifi.ethernetConnected ? whiteB.get() : subB.get(), subB.get(),
                                      !m_wifi.ethernetConnected);
        if (m_centerFmt) {
            const std::wstring name =
                !m_wifi.ethernetName.empty() ? m_wifi.ethernetName : L"有线以太网";
            const std::wstring line1 = m_wifi.ethernetConnected
                ? name + L" · " + network_route::WiredStatus(m_wifi.ethernetAccess) : L"未检测到有线连接";
            ctx->DrawTextW(line1.c_str(), static_cast<UINT32>(line1.size()), m_centerFmt.get(),
                           D2D1::RectF(20.0f * s, (y + 68.0f) * s, (m_panelW - 20.0f) * s, (y + 92.0f) * s),
                           textB.get());
        }
        if (m_subFmt) {
            const wchar_t* desc = m_wifi.ethernetConnected
                                      ? L"本机未配备 Wi-Fi 无线网卡，当前有线链路已连接"
                                      : L"本机未配备 Wi-Fi 无线网卡，请检查网线或网络适配器状态";
            ctx->DrawTextW(desc, static_cast<UINT32>(wcslen(desc)), m_subFmt.get(),
                           D2D1::RectF(24.0f * s, (y + 94.0f) * s, (m_panelW - 24.0f) * s, (y + 118.0f) * s),
                           subB.get());
        }
        const D2D1_RECT_F btnRc = D2D1::RectF(14.0f * s, 196.0f * s, (m_panelW - 14.0f) * s, 232.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(btnRc, 10.0f * s, 10.0f * s), cardHover.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"打开系统网络设置…", 9, m_centerFmt.get(), btnRc, textB.get());
        }
        return;
    }
    MacIcons::DrawRefresh(ctx, (m_panelW - 79.0f) * s, 26.0f * s, 14.5f * s, subB.get());
    DrawMacSwitch(ctx, (m_panelW - 58.0f) * s, 15.0f * s, 42.0f * s, 22.0f * s, m_wifi.radioOn,
                  accentB.get(), m_theme.dark);
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    float y = 56.0f;
    if (!m_wifi.radioOn) {
        MacIcons::DrawWifi(ctx, m_panelW * 0.5f * s, (y + 38.0f) * s, 26.0f * s, subB.get(), trackB.get(), 0,
                           true);
        if (m_centerFmt) {
            const wchar_t* off = L"Wi-Fi 已关闭 · 点击右上角开关开启";
            ctx->DrawTextW(off, static_cast<UINT32>(wcslen(off)), m_centerFmt.get(),
                           D2D1::RectF(20.0f * s, (y + 68.0f) * s, (m_panelW - 20.0f) * s, (y + 92.0f) * s),
                           subB.get());
        }
        return;
    }

    if (m_wifi.connected) {
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(38.0f * s, (y + 26.0f) * s), 13.5f * s, 13.5f * s),
                         accentB.get());
        MacIcons::DrawWifi(ctx, 38.0f * s, (y + 26.0f) * s, 14.5f * s, whiteB.get(), subB.get(),
                           SignalToBars(m_wifi.connectedSignal), false);
        if (m_titleFmt) {
            ctx->DrawTextW(m_wifi.connectedSsid.c_str(), static_cast<UINT32>(m_wifi.connectedSsid.size()),
                           m_titleFmt.get(),
                           D2D1::RectF(58.0f * s, (y + 8.0f) * s, (m_panelW - 90.0f) * s, (y + 26.0f) * s),
                           textB.get());
        }
        if (m_subFmt) {
            const std::wstring sub =
                L"已连接 · 信号 " + std::to_wstring(m_wifi.connectedSignal) + L"%";
            ctx->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_subFmt.get(),
                           D2D1::RectF(58.0f * s, (y + 27.0f) * s, (m_panelW - 90.0f) * s, (y + 44.0f) * s),
                           accentB.get());
        }
        const D2D1_RECT_F discRc =
            D2D1::RectF((m_panelW - 84.0f) * s, (y + 13.0f) * s, (m_panelW - 24.0f) * s, (y + 39.0f) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(discRc, 8.0f * s, 8.0f * s), cardHover.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"断开", 2, m_centerFmt.get(), discRc, textB.get());
        }
        y += 62.0f;
    }

    if (m_enteringWifiPwd) {
        if (m_titleFmt) {
            const std::wstring pt = L"输入「" + m_pwdTargetSsid + L"」密码";
            ctx->DrawTextW(pt.c_str(), static_cast<UINT32>(pt.size()), m_titleFmt.get(),
                           D2D1::RectF(24.0f * s, (y + 6.0f) * s, (m_panelW - 24.0f) * s, (y + 24.0f) * s),
                           textB.get());
        }
        const D2D1_RECT_F boxRc =
            D2D1::RectF(24.0f * s, (y + 26.0f) * s, (m_panelW - 24.0f) * s, (y + 52.0f) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(boxRc, 7.0f * s, 7.0f * s), iconIdleBg.get());
        ctx->DrawRoundedRectangle(D2D1::RoundedRect(boxRc, 7.0f * s, 7.0f * s), accentB.get(), 1.2f * s);
        if (m_titleFmt) {
            std::wstring masked(m_pwdInput.size(), L'•');
            masked += L"|";
            ctx->DrawTextW(masked.c_str(), static_cast<UINT32>(masked.size()), m_titleFmt.get(),
                           D2D1::RectF(32.0f * s, (y + 26.0f) * s, (m_panelW - 32.0f) * s, (y + 52.0f) * s),
                           textB.get());
        }
        const D2D1_RECT_F cBtn =
            D2D1::RectF(24.0f * s, (y + 60.0f) * s, 160.0f * s, (y + 88.0f) * s);
        const D2D1_RECT_F okBtn =
            D2D1::RectF(172.0f * s, (y + 60.0f) * s, (m_panelW - 24.0f) * s, (y + 88.0f) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(cBtn, 8.0f * s, 8.0f * s), cardHover.get());
        ctx->FillRoundedRectangle(D2D1::RoundedRect(okBtn, 8.0f * s, 8.0f * s), accentB.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"取消", 2, m_centerFmt.get(), cBtn, textB.get());
            ctx->DrawTextW(L"加入网络", 4, m_centerFmt.get(), okBtn, whiteB.get());
        }
        y += 104.0f;
    }

    if (m_smallFmt) {
        const wchar_t* sec = L"其他网络（滚轮滚动，点击直连）";
        ctx->DrawTextW(sec, static_cast<UINT32>(wcslen(sec)), m_smallFmt.get(),
                       D2D1::RectF(18.0f * s, y * s, (m_panelW - 18.0f) * s, (y + 18.0f) * s), subB.get());
    }
    y += 22.0f;

    const float listBot = m_panelH - 32.0f;
    bool hasOtherNetworks = false;
    for (const auto& n : m_wifi.networks) {
        if (!n.connected) {
            hasOtherNetworks = true;
            break;
        }
    }
    if (m_wifi.locationPermissionDenied && !hasOtherNetworks) {
        if (m_subFmt) {
            const wchar_t* locMsg = L"Windows 11 需要开启「位置服务」权限才允许扫描附近 Wi-Fi 列表";
            ctx->DrawTextW(locMsg, static_cast<UINT32>(wcslen(locMsg)), m_subFmt.get(),
                           D2D1::RectF(24.0f * s, (y + 12.0f) * s, (m_panelW - 24.0f) * s, (y + 48.0f) * s),
                           textB.get());
        }
        const D2D1_RECT_F locBtn =
            D2D1::RectF(24.0f * s, (y + 56.0f) * s, (m_panelW - 24.0f) * s, (y + 88.0f) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(locBtn, 8.0f * s, 8.0f * s), accentB.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"打开系统位置权限设置…", 11, m_centerFmt.get(), locBtn, whiteB.get());
        }
    }
    ctx->PushAxisAlignedClip(D2D1::RectF(12.0f * s, y * s, (m_panelW - 12.0f) * s, listBot * s),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    float rowY = y - m_listScrollDip;
    for (size_t i = 0; i < m_wifi.networks.size(); ++i) {
        const auto& n = m_wifi.networks[i];
        if (n.connected) continue;
        if (rowY + 38.0f >= y && rowY <= listBot) {
            bool hov = false;
            if (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size()) {
                const auto& z = m_zones[m_hoverZone];
                hov = (z.kind == HitKind::WifiNetworkRow && z.index == static_cast<int>(i));
            }
            const D2D1_RECT_F rr =
                D2D1::RectF(14.0f * s, rowY * s, (m_panelW - 14.0f) * s, (rowY + 36.0f) * s);
            DrawRowFeedback(ctx, rr, hov, false, m_theme.dark, s);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(34.0f * s, (rowY + 18.0f) * s), 11.5f * s,
                                           11.5f * s),
                             iconIdleBg.get());
            MacIcons::DrawWifi(ctx, 34.0f * s, (rowY + 18.0f) * s, 13.0f * s, textB.get(), subB.get(),
                               SignalToBars(n.signalQuality), false);
            if (m_titleFmt) {
                ctx->DrawTextW(n.ssid.c_str(), static_cast<UINT32>(n.ssid.size()), m_titleFmt.get(),
                               D2D1::RectF(52.0f * s, rowY * s, (m_panelW - 86.0f) * s, (rowY + 36.0f) * s),
                               textB.get());
            }
            if (n.hasProfile && m_rightFmt) {
                ctx->DrawTextW(L"已知", 2, m_rightFmt.get(),
                               D2D1::RectF((m_panelW - 84.0f) * s, rowY * s, (m_panelW - 40.0f) * s,
                                           (rowY + 36.0f) * s),
                               subB.get());
            }
            if (n.secured) {
                MacIcons::DrawLock(ctx, (m_panelW - 28.0f) * s, (rowY + 18.0f) * s, 11.5f * s, subB.get());
            }
        }
        rowY += 40.0f;
    }
    ctx->PopAxisAlignedClip();

    if (m_smallFmt) {
        const std::wstring hint = m_statusHint.empty() ? L"原生 WLAN 直连引擎 · 无需系统弹窗" : m_statusHint;
        ctx->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), m_smallFmt.get(),
                       D2D1::RectF(18.0f * s, (m_panelH - 26.0f) * s, (m_panelW - 18.0f) * s,
                                   (m_panelH - 8.0f) * s),
                       subB.get());
    }
}

void ControlCenterWindow::DrawBluetoothView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> sepB, accentB, textB, subB, whiteB, iconIdleBg;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.62f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.09f), iconIdleBg.put());

    float titleX = 18.0f;
    if (m_drilledFromMain) {
        MacIcons::DrawChevron(ctx, 24.0f * s, 26.0f * s, 13.0f * s, textB.get(), false);
        titleX = 40.0f;
    }
    if (m_headerFmt) {
        ctx->DrawTextW(L"蓝牙", 2, m_headerFmt.get(),
                       D2D1::RectF(titleX * s, 13.0f * s, 220.0f * s, 39.0f * s), textB.get());
    }
    MacIcons::DrawRefresh(ctx, (m_panelW - 79.0f) * s, 26.0f * s, 14.5f * s, subB.get());
    DrawMacSwitch(ctx, (m_panelW - 58.0f) * s, 15.0f * s, 42.0f * s, 22.0f * s, m_bt.radioOn, accentB.get(), m_theme.dark);
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    float y = 58.0f;
    if (!bluetooth_snapshot::ShowDeviceList(m_bt)) {
        MacIcons::DrawBluetooth(ctx, m_panelW * 0.5f * s, (y + 38.0f) * s, 26.0f * s, subB.get(), true);
        if (m_centerFmt) {
            const wchar_t* off = bluetooth_snapshot::PanelText(m_bt);
            ctx->DrawTextW(off, static_cast<UINT32>(wcslen(off)), m_centerFmt.get(),
                           D2D1::RectF(20.0f * s, (y + 68.0f) * s, (m_panelW - 20.0f) * s, (y + 92.0f) * s),
                           subB.get());
        }
        return;
    }

    if (m_smallFmt) {
        const std::wstring hdr = m_bt.listState == BluetoothListState::Ready
            ? L"我的设备（" + std::to_wstring(m_bt.devices.size()) + L" 台已配对）"
            : m_bt.listState == BluetoothListState::Partial ? L"我的设备（列表可能不完整）" : L"我的设备";
        ctx->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_smallFmt.get(),
                       D2D1::RectF(18.0f * s, y * s, (m_panelW - 18.0f) * s, (y + 18.0f) * s), subB.get());
    }
    y += 22.0f;

    if (m_bt.devices.empty()) {
        if (m_centerFmt) {
            const wchar_t* em = bluetooth_snapshot::PanelText(m_bt);
            ctx->DrawTextW(em, static_cast<UINT32>(wcslen(em)), m_centerFmt.get(),
                           D2D1::RectF(20.0f * s, (y + 32.0f) * s, (m_panelW - 20.0f) * s, (y + 58.0f) * s),
                           subB.get());
        }
        return;
    }

    const float listBot = m_panelH - 18.0f;
    ctx->PushAxisAlignedClip(D2D1::RectF(12.0f * s, y * s, (m_panelW - 12.0f) * s, listBot * s),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    float rowY = y - m_listScrollDip;
    for (size_t i = 0; i < m_bt.devices.size(); ++i) {
        const auto& d = m_bt.devices[i];
        if (rowY + 46.0f >= y && rowY <= listBot) {
            const bool hov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                              m_zones[m_hoverZone].kind == HitKind::BluetoothDeviceRow &&
                              m_zones[m_hoverZone].index == static_cast<int>(i));
            DrawRowFeedback(ctx, D2D1::RectF(14 * s, rowY * s, (m_panelW - 14) * s, (rowY + 44) * s),
                            hov, false, m_theme.dark, s);
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(36.0f * s, (rowY + 22.0f) * s), 13.0f * s,
                                           13.0f * s),
                             d.connected ? accentB.get() : iconIdleBg.get());
            MacIcons::DrawDeviceIcon(ctx, 36.0f * s, (rowY + 22.0f) * s, 14.5f * s,
                                     d.connected ? whiteB.get() : textB.get(), d.deviceKind);
            if (m_titleFmt) {
                ctx->DrawTextW(d.name.c_str(), static_cast<UINT32>(d.name.size()), m_titleFmt.get(),
                               D2D1::RectF(56.0f * s, (rowY + 6.0f) * s, (m_panelW - 22.0f) * s,
                                           (rowY + 24.0f) * s),
                               textB.get());
            }
            if (m_subFmt) {
                const wchar_t* st = d.cached ? L"上次列表 · 点击打开系统蓝牙设置" :
                    d.connected ? L"已连接 · 点击打开系统蓝牙设置" : L"已配对 · 点击打开系统蓝牙连接设置";
                ctx->DrawTextW(st, static_cast<UINT32>(wcslen(st)), m_subFmt.get(),
                               D2D1::RectF(56.0f * s, (rowY + 23.0f) * s, (m_panelW - 22.0f) * s,
                                           (rowY + 40.0f) * s),
                               d.connected ? accentB.get() : subB.get());
            }
        }
        rowY += 48.0f;
    }
    ctx->PopAxisAlignedClip();
}

void ControlCenterWindow::DrawDisplayView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> cardHover, sepB, accentB, amberB, cyanB, textB, subB,
        whiteB, darkGlyphB, trackB;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.17f) : D2D1::ColorF(0, 0, 0, 0.105f), cardHover.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.96f), amberB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.78f, 0.98f, 0.96f), cyanB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.62f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.22f, 0.26f, 0.90f), darkGlyphB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(0, 0, 0, 0.28f) : D2D1::ColorF(0, 0, 0, 0.12f), trackB.put());

    float titleX = 18.0f;
    if (m_drilledFromMain) {
        MacIcons::DrawChevron(ctx, 24.0f * s, 26.0f * s, 13.0f * s, textB.get(), false);
        titleX = 40.0f;
    }
    if (m_headerFmt) {
        ctx->DrawTextW(L"显示器", 3, m_headerFmt.get(),
                       D2D1::RectF(titleX * s, 13.0f * s, 160.0f * s, 39.0f * s), textB.get());
    }
    if (m_rightFmt) {
        wchar_t spec[64]{};
        swprintf_s(spec, L"%d×%d · %dHz", m_display.currentWidth, m_display.currentHeight,
                   m_display.currentHz);
        ctx->DrawTextW(spec, static_cast<UINT32>(wcslen(spec)), m_rightFmt.get(),
                       D2D1::RectF(150.0f * s, 14.0f * s, (m_panelW - 18.0f) * s, 38.0f * s), subB.get());
    }
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    float y = 56.0f;

    if (m_display.hardwareBrightnessSupported) {
        if (m_titleFmt) {
            ctx->DrawTextW(L"亮度", 2, m_titleFmt.get(),
                           D2D1::RectF(26.0f * s, (y + 6.0f) * s, 140.0f * s, (y + 26.0f) * s), textB.get());
        }
        if (m_rightFmt) {
            const std::wstring pct =
                std::to_wstring(static_cast<int>(std::lround(m_display.brightness * 100.0f))) + L"%";
            ctx->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), m_rightFmt.get(),
                           D2D1::RectF(210.0f * s, (y + 6.0f) * s, (m_panelW - 26.0f) * s, (y + 26.0f) * s),
                           subB.get());
        }
        const bool briHov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                             m_zones[m_hoverZone].kind == HitKind::BrightnessSlider);
        DrawLiquidSliderTrack(ctx, m_activeBriTrack.x * s, m_activeBriTrack.y * s, m_activeBriTrack.w * s,
                              m_activeBriTrack.h * s, m_display.brightness, trackB.get(), whiteB.get(),
                              darkGlyphB.get(), true, false, s, true, m_theme.dark,
                              briHov, m_dragSlider == HitKind::BrightnessSlider);
        y += 74.0f;
    }

    const float modeW = (m_panelW - 44.0f) / 3.0f;
    auto drawModeCard = [&](int idx, HitKind hk, float xDip, bool active, ID2D1SolidColorBrush* activeB, const wchar_t* lbl) {
        const bool hov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                          m_zones[m_hoverZone].kind == hk);
        const bool prs = (m_pressedZone >= 0 && static_cast<size_t>(m_pressedZone) < m_zones.size() &&
                          m_zones[m_pressedZone].kind == hk);
        const float cx = (xDip + modeW * 0.5f) * s;
        const float cy = (y + 27.0f) * s;
        LiquidGlass::DrawGlassOrb(ctx, cx, cy, 15.0f * s, hov, active,
                                  activeB ? activeB->GetColor() : D2D1_COLOR_F{}, m_theme.dark, s, prs);
        ID2D1Brush* gb = active ? whiteB.get() : textB.get();
        if (idx == 0) MacIcons::DrawDarkMode(ctx, cx, cy, 15.5f * s, gb);
        else if (idx == 1) MacIcons::DrawNightShift(ctx, cx, cy, 16.0f * s, gb);
        else MacIcons::DrawTrueTone(ctx, cx, cy, 16.0f * s, gb);
        if (m_centerFmt) {
            ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_centerFmt.get(),
                           D2D1::RectF(xDip * s, (y + 48.0f) * s, (xDip + modeW) * s, (y + 68.0f) * s),
                           textB.get());
        }
    };
    drawModeCard(0, HitKind::DarkModeTile, 14.0f, m_state.darkMode, accentB.get(), L"深色模式");
    drawModeCard(1, HitKind::NightShiftTile, 14.0f + modeW + 8.0f, m_display.nightShiftEnabled, amberB.get(), L"夜览模式");
    drawModeCard(2, HitKind::TrueToneTile, 14.0f + (modeW + 8.0f) * 2.0f, m_display.trueToneEnabled, cyanB.get(), L"原彩柔和");
    y += 86.0f;

    if (!m_display.availableRefreshRates.empty()) {
        if (m_smallFmt) {
            ctx->DrawTextW(L"刷新率", 3, m_smallFmt.get(),
                           D2D1::RectF(24.0f * s, (y + 7.0f) * s, 160.0f * s, (y + 23.0f) * s), subB.get());
        }
        const size_t nHz = m_display.availableRefreshRates.size();
        const float gap = 6.0f;
        const float pillW = (m_panelW - 44.0f - gap * static_cast<float>(nHz - 1)) / static_cast<float>(nHz);
        for (size_t i = 0; i < nHz; ++i) {
            const int hz = m_display.availableRefreshRates[i];
            const bool cur = (hz == m_display.currentHz);
            const bool hovHz = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                                m_zones[m_hoverZone].kind == HitKind::DisplayHzPill &&
                                m_zones[m_hoverZone].index == static_cast<int>(i));
            const D2D1_RECT_F pr = D2D1::RectF((22.0f + i * (pillW + gap)) * s, (y + 28.0f) * s,
                                               (22.0f + i * (pillW + gap) + pillW) * s, (y + 56.0f) * s);
            if (cur || hovHz) LiquidGlass::DrawGlassPill(ctx, pr, 14 * s, hovHz, cur, D2D1::ColorF(0x0878fc),
                                                          m_theme.dark, s);
            if (m_centerFmt) {
                const std::wstring t = std::to_wstring(hz) + L" Hz";
                ctx->DrawTextW(t.c_str(), static_cast<UINT32>(t.size()), m_centerFmt.get(), pr,
                               cur ? whiteB.get() : textB.get());
            }
        }
        y += 72.0f;
    }

    if (m_smallFmt) {
        const wchar_t* rl = L"缩放与分辨率（点击直接切换）";
        ctx->DrawTextW(rl, static_cast<UINT32>(wcslen(rl)), m_smallFmt.get(),
                       D2D1::RectF(24.0f * s, (y + 7.0f) * s, (m_panelW - 24.0f) * s, (y + 23.0f) * s),
                       subB.get());
    }
    for (size_t i = 0; i < m_display.resolutionOptions.size() && i < 3; ++i) {
        const auto& opt = m_display.resolutionOptions[i];
        const float ry = y + 26.0f + static_cast<float>(i) * 30.0f;
        bool hov = false;
        if (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size()) {
            hov = (m_zones[m_hoverZone].kind == HitKind::DisplayResRow &&
                   m_zones[m_hoverZone].index == static_cast<int>(i));
        }
        if (hov) {
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(18.0f * s, ry * s, (m_panelW - 18.0f) * s, (ry + 28.0f) * s),
                                  7.0f * s, 7.0f * s),
                cardHover.get());
        }
        wchar_t rbuf[64]{};
        swprintf_s(rbuf, L"%d × %d%s", opt.width, opt.height, (i == 0 ? L"（原生默认）" : L""));
        if (m_titleFmt) {
            ctx->DrawTextW(rbuf, static_cast<UINT32>(wcslen(rbuf)), m_titleFmt.get(),
                           D2D1::RectF(28.0f * s, ry * s, (m_panelW - 46.0f) * s, (ry + 28.0f) * s),
                           opt.current ? accentB.get() : textB.get());
        }
        if (opt.current) {
            MacIcons::DrawCheckmark(ctx, (m_panelW - 32.0f) * s, (ry + 14.0f) * s, 12.5f * s, accentB.get());
        }
    }
}

void ControlCenterWindow::DrawSoundView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> cardBg, cardHoverBg, sepB, accentB, pinkB, textB, subB, whiteB, darkGlyphB,
        trackB, iconIdleBg;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.095f) : D2D1::ColorF(0, 0, 0, 0.055f), cardBg.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.09f), cardHoverBg.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.24f, 0.42f, 0.95f), pinkB.put());
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.62f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.22f, 0.26f, 0.90f), darkGlyphB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(0, 0, 0, 0.28f) : D2D1::ColorF(0, 0, 0, 0.12f), trackB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.15f) : D2D1::ColorF(0, 0, 0, 0.09f), iconIdleBg.put());

    float titleX = 18.0f;
    if (m_drilledFromMain) {
        MacIcons::DrawChevron(ctx, 24.0f * s, 26.0f * s, 13.0f * s, textB.get(), false);
        titleX = 40.0f;
    }
    if (m_headerFmt) {
        ctx->DrawTextW(L"声音", 2, m_headerFmt.get(),
                       D2D1::RectF(titleX * s, 13.0f * s, 160.0f * s, 39.0f * s), textB.get());
    }
    if (m_rightFmt) {
        const std::wstring pct =
            m_muted ? L"已静音" : (std::to_wstring(static_cast<int>(std::lround(m_volume * 100.0f))) + L"%");
        ctx->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), m_rightFmt.get(),
                       D2D1::RectF(160.0f * s, 14.0f * s, (m_panelW - 48.0f) * s, 38.0f * s), subB.get());
    }
    // 右上角刷新音频设备微钮
    {
        const bool hovRef = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                             m_zones[m_hoverZone].kind == HitKind::SubRefresh);
        const D2D1_RECT_F rRc{(m_panelW - 42.0f) * s, 13.0f * s, (m_panelW - 18.0f) * s, 37.0f * s};
        if (hovRef) ctx->FillRoundedRectangle(D2D1::RoundedRect(rRc, 8.0f * s, 8.0f * s), cardHoverBg.get());
        if (m_centerFmt) ctx->DrawTextW(L"↻", 1, m_centerFmt.get(), rRc, subB.get());
    }
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    // 1. 输出音量
    if (m_smallFmt) {
        const wchar_t* ol = L"输出音量（点击左侧喇叭图标可静音）";
        ctx->DrawTextW(ol, static_cast<UINT32>(wcslen(ol)), m_smallFmt.get(),
                       D2D1::RectF(26.0f * s, 63.0f * s, (m_panelW - 26.0f) * s, 80.0f * s), subB.get());
    }
    // 独立静音圆钮 + 音量滑块轨道（UX-17）
    {
        const bool hovMute = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                              m_zones[m_hoverZone].kind == HitKind::VolumeMute);
        const float muteCx = 37.0f * s;
        const float muteCy = 96.0f * s;
        const float muteR = 12.0f * s;
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(muteCx, muteCy), muteR, muteR),
                         m_muted ? accentB.get() : (hovMute ? cardHoverBg.get() : trackB.get()));
        MacIcons::DrawSpeaker(ctx, muteCx, muteCy, 13.5f * s,
                              m_muted ? whiteB.get() : textB.get(),
                              m_muted ? whiteB.get() : textB.get(),
                              m_muted ? 0.0f : m_volume, m_muted);
    }
    const bool volHov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                         m_zones[m_hoverZone].kind == HitKind::VolumeSlider);
    DrawLiquidSliderTrack(ctx, m_activeVolTrack.x * s, m_activeVolTrack.y * s, m_activeVolTrack.w * s,
                          m_activeVolTrack.h * s, m_muted ? 0.0f : m_volume, trackB.get(), whiteB.get(),
                          darkGlyphB.get(), false, m_muted, s, false, m_theme.dark,
                          volHov, m_dragSlider == HitKind::VolumeSlider);

    auto drawPreset = [&](HitKind hk, float xDip, const wchar_t* lbl, bool active) {
        const bool hov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                          m_zones[m_hoverZone].kind == hk);
        const D2D1_RECT_F pr = D2D1::RectF(xDip * s, 118.0f * s, (xDip + 94.0f) * s, 144.0f * s);
        if (active || hov) LiquidGlass::DrawGlassPill(ctx, pr, 13 * s, hov, active, D2D1::ColorF(0x0878fc),
                                                      m_theme.dark, s);
        if (m_centerFmt) {
            ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_centerFmt.get(), pr,
                           active ? whiteB.get() : textB.get());
        }
    };
    drawPreset(HitKind::SoundPresetMute, 24.0f, L"静音", m_muted || m_volume < 0.01f);
    drawPreset(HitKind::SoundPreset50, 127.0f, L"50%", !m_muted && std::fabs(m_volume - 0.5f) < 0.06f);
    drawPreset(HitKind::SoundPreset100, 230.0f, L"100%", !m_muted && m_volume > 0.94f);

    // 2. macOS 风格「输出设备」一键切换列表卡（隐藏 Dock 后在 Finder 栏也能直接切换耳机/扬声器/显示器音频！）
    const size_t visDevs = std::clamp<size_t>(m_audioDevices.size(), 1, 4);
    const float devCardTop = 166.0f;
    const float devCardH = 34.0f + static_cast<float>(visDevs) * 38.0f + 8.0f;
    if (m_smallFmt) {
        const std::wstring hdr =
            m_audioDevices.size() > 4
                ? (L"输出设备（" + std::to_wstring(m_audioDevices.size()) + L" 台 · 滚轮查看更多）")
                : L"输出设备（点击一键切换）";
        ctx->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_smallFmt.get(),
                       D2D1::RectF(26.0f * s, (devCardTop + 9.0f) * s, (m_panelW - 26.0f) * s,
                                   (devCardTop + 27.0f) * s),
                       subB.get());
    }

    const float listTop = devCardTop + 32.0f;
    const float listBottom = devCardTop + devCardH - 6.0f;
    ctx->PushAxisAlignedClip(
        D2D1::RectF(16.0f * s, listTop * s, (m_panelW - 16.0f) * s, listBottom * s),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (m_audioDevices.empty()) {
        if (m_subFmt) {
            const wchar_t* noneTxt = L"未检测到可用的音频输出设备";
            ctx->DrawTextW(noneTxt, static_cast<UINT32>(wcslen(noneTxt)), m_subFmt.get(),
                           D2D1::RectF(26.0f * s, (listTop + 8.0f) * s, (m_panelW - 26.0f) * s,
                                       (listTop + 30.0f) * s),
                           subB.get());
        }
    } else {
        for (size_t i = 0; i < m_audioDevices.size(); ++i) {
            const float ry = listTop + static_cast<float>(i) * 38.0f - m_listScrollDip;
            if (ry + 34.0f < listTop || ry > listBottom) continue;
            const auto& dev = m_audioDevices[i];
            const bool hov = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                              m_zones[m_hoverZone].kind == HitKind::AudioDeviceRow &&
                              m_zones[m_hoverZone].index == static_cast<int>(i));
            const D2D1_RECT_F rowRc{20.0f * s, ry * s, (m_panelW - 20.0f) * s, (ry + 34.0f) * s};
            if (hov || dev.isDefault) {
                ctx->FillRoundedRectangle(D2D1::RoundedRect(rowRc, 10.0f * s, 10.0f * s),
                                          hov ? cardHoverBg.get() : cardBg.get());
            }
            const float orbCx = 38.0f * s;
            const float orbCy = (ry + 17.0f) * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(orbCx, orbCy), 12.5f * s, 12.5f * s),
                             dev.isDefault ? accentB.get() : iconIdleBg.get());
            ID2D1Brush* glyphB = dev.isDefault ? whiteB.get() : textB.get();
            if (dev.deviceKind == 1) {
                MacIcons::DrawDeviceIcon(ctx, orbCx, orbCy, 13.5f * s, glyphB, 0);
            } else if (dev.deviceKind == 2) {
                MacIcons::DrawDisplay(ctx, orbCx, orbCy, 13.0f * s, glyphB);
            } else {
                MacIcons::DrawSpeaker(ctx, orbCx, orbCy, 13.5f * s, glyphB, glyphB, 0.8f, false);
            }
            if (m_titleFmt) {
                ctx->DrawTextW(dev.name.c_str(), static_cast<UINT32>(dev.name.size()), m_titleFmt.get(),
                               D2D1::RectF(58.0f * s, (ry + 7.0f) * s, (m_panelW - 44.0f) * s, (ry + 27.0f) * s),
                               textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (dev.isDefault) {
                MacIcons::DrawCheckmark(ctx, (m_panelW - 32.0f) * s, orbCy, 12.5f * s, accentB.get());
            }
        }
    }
    ctx->PopAxisAlignedClip();

    // 3. 底部媒体播放卡片
    const float mediaTop = devCardTop + devCardH + 10.0f;
    ctx->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(24.0f * s, (mediaTop + 14.0f) * s, 60.0f * s, (mediaTop + 50.0f) * s),
                          9.0f * s, 9.0f * s),
        pinkB.get());
    MacIcons::DrawSpeaker(ctx, 42.0f * s, (mediaTop + 32.0f) * s, 16.0f * s, whiteB.get(), whiteB.get(), 0.8f, false);
    const std::wstring mTitle =
        (m_mediaSnap.hasSession && !m_mediaSnap.title.empty()) ? m_mediaSnap.title : L"系统媒体播放";
    const std::wstring mSub =
        m_mediaSnap.hasSession ? (!m_mediaSnap.artist.empty() ? m_mediaSnap.artist : L"控制切歌与暂停")
                               : L"暂无活跃媒体";
    if (m_titleFmt) {
        ctx->DrawTextW(mTitle.c_str(), static_cast<UINT32>(mTitle.size()), m_titleFmt.get(),
                       D2D1::RectF(68.0f * s, (mediaTop + 15.0f) * s, 224.0f * s, (mediaTop + 33.0f) * s),
                       textB.get());
    }
    if (m_subFmt) {
        ctx->DrawTextW(mSub.c_str(), static_cast<UINT32>(mSub.size()), m_subFmt.get(),
                       D2D1::RectF(68.0f * s, (mediaTop + 34.0f) * s, 224.0f * s, (mediaTop + 51.0f) * s),
                       subB.get());
    }
    MacIcons::DrawMediaPrev(ctx, 245.0f * s, (mediaTop + 31.0f) * s, 14.0f * s, textB.get());
    if (m_mediaSnap.playing) MacIcons::DrawMediaPause(ctx, 277.0f * s, (mediaTop + 31.0f) * s, 15.0f * s, textB.get());
    else MacIcons::DrawMediaPlay(ctx, 277.0f * s, (mediaTop + 31.0f) * s, 15.0f * s, textB.get());
    MacIcons::DrawMediaNext(ctx, 309.0f * s, (mediaTop + 31.0f) * s, 14.0f * s, textB.get());
}

void ControlCenterWindow::DrawNetSpeedView(ID2D1DeviceContext* ctx, float s) {
    winrt::com_ptr<ID2D1SolidColorBrush> cardBg, cardHover, sepB, accentB, greenB, textB, subB, trackB, whiteB;
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(0, 0, 0, 0.055f), cardBg.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(0, 0, 0, 0.105f), cardHover.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), greenB.put());
    // 统一流量面板主文字颜色与苹果字体视觉
    ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
    D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
    sc.a *= 0.72f;
    ctx->CreateSolidColorBrush(sc, subB.put());
    ctx->CreateSolidColorBrush(
        m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.09f), trackB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());

    IDWriteTextFormat* hdrFmt = m_appleHeaderFmt ? m_appleHeaderFmt.get() : m_headerFmt.get();
    IDWriteTextFormat* spdFmt = m_appleSpeedFmt ? m_appleSpeedFmt.get() : m_titleFmt.get();
    IDWriteTextFormat* titFmt = m_appleTitleFmt ? m_appleTitleFmt.get() : m_titleFmt.get();
    IDWriteTextFormat* subFmt = m_appleSubFmt ? m_appleSubFmt.get() : m_subFmt.get();
    IDWriteTextFormat* rgtFmt = m_appleRightFmt ? m_appleRightFmt.get() : m_rightFmt.get();

    auto drawAppleTabular = [&](const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc,
                                ID2D1Brush* brush) {
        if (!fmt) return;
        winrt::com_ptr<IDWriteTextLayout> lay;
        if (m_gfx && m_gfx->DWriteFactory() &&
            SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                txt.c_str(), static_cast<UINT32>(txt.size()), fmt,
                std::max(1.0f, rc.right - rc.left), std::max(1.0f, rc.bottom - rc.top), lay.put())) &&
            lay) {
            winrt::com_ptr<IDWriteTypography> typo;
            if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTypography(typo.put())) && typo) {
                DWRITE_FONT_FEATURE feat{DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1};
                typo->AddFontFeature(feat);
                DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(txt.size())};
                lay->SetTypography(typo.get(), range);
            }
            ctx->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), lay.get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            ctx->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, rc, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    };

    float titleX = 18.0f;
    if (m_drilledFromMain) {
        MacIcons::DrawChevron(ctx, 24.0f * s, 26.0f * s, 13.0f * s, textB.get(), false);
        titleX = 40.0f;
    }
    if (hdrFmt) {
        const wchar_t* title = L"网络流量排行";
        ctx->DrawTextW(title, static_cast<UINT32>(wcslen(title)), hdrFmt,
                       D2D1::RectF(titleX * s, 13.0f * s, (m_panelW - 110.0f) * s, 39.0f * s), textB.get());
    }
    // 重置统计按钮
    {
        const bool hovReset = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                               m_zones[m_hoverZone].kind == HitKind::NetSpeedReset);
        const D2D1_RECT_F rstRc{(m_panelW - 104.0f) * s, 13.0f * s, (m_panelW - 46.0f) * s, 37.0f * s};
        ctx->FillRoundedRectangle(D2D1::RoundedRect(rstRc, 8.0f * s, 8.0f * s),
                                  hovReset ? cardHover.get() : cardBg.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"重置", 2, m_centerFmt.get(), rstRc, textB.get());
        }
    }
    // 刷新按钮
    {
        const bool hovRef = (m_hoverZone >= 0 && static_cast<size_t>(m_hoverZone) < m_zones.size() &&
                             m_zones[m_hoverZone].kind == HitKind::SubRefresh);
        const D2D1_RECT_F rRc{(m_panelW - 42.0f) * s, 13.0f * s, (m_panelW - 16.0f) * s, 37.0f * s};
        if (hovRef) ctx->FillRoundedRectangle(D2D1::RoundedRect(rRc, 8.0f * s, 8.0f * s), cardHover.get());
        MacIcons::DrawRefresh(ctx, (m_panelW - 29.0f) * s, 25.0f * s, 13.5f * s, textB.get());
    }
    ctx->DrawLine(D2D1::Point2F(14.0f * s, 48.0f * s), D2D1::Point2F((m_panelW - 14.0f) * s, 48.0f * s),
                  sepB.get(), std::max(1.0f, 1.0f * s));

    // 顶部实时下载 / 上传双摘要卡（统一苹果字体与主色）
    const float cardW = (m_panelW - 36.0f) * 0.5f;
    const float cardY = 56.0f;
    const float cardH = 74.0f;
    auto drawSummaryCard = [&](float xDip, const wchar_t* label, double bps, uint64_t totalBytes,
                               ID2D1Brush* dotBrush) {
        const D2D1_RECT_F rc = D2D1::RectF(xDip * s, cardY * s, (xDip + cardW) * s, (cardY + cardH) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(rc, 14.0f * s, 14.0f * s), cardBg.get());
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F((xDip + 14.0f) * s, (cardY + 15.0f) * s), 3.6f * s, 3.6f * s),
                         dotBrush);
        if (subFmt) {
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), subFmt,
                           D2D1::RectF((xDip + 22.0f) * s, (cardY + 7.0f) * s, (xDip + cardW - 8.0f) * s,
                                       (cardY + 23.0f) * s),
                           textB.get());
        }
        const std::wstring speedStr = SystemAudio::FormatNetworkSpeedCompact(bps);
        drawAppleTabular(speedStr, spdFmt,
                         D2D1::RectF((xDip + 12.0f) * s, (cardY + 25.0f) * s, (xDip + cardW - 10.0f) * s,
                                     (cardY + 50.0f) * s),
                         textB.get());
        const std::wstring totalStr = L"累计 " + SystemAudio::FormatTrafficBytesCompact(totalBytes);
        drawAppleTabular(totalStr, subFmt,
                         D2D1::RectF((xDip + 12.0f) * s, (cardY + 52.0f) * s, (xDip + cardW - 10.0f) * s,
                                     (cardY + 68.0f) * s),
                         subB.get());
    };
    drawSummaryCard(14.0f, L"↓ 实时下载", m_netUsage.totalDownloadBps, m_netUsage.sessionTotalDownBytes, greenB.get());
    drawSummaryCard(14.0f + cardW + 8.0f, L"↑ 实时上传", m_netUsage.totalUploadBps, m_netUsage.sessionTotalUpBytes,
                    accentB.get());

    const float secY = 140.0f;
    if (subFmt) {
        const std::wstring secTitle = L"软件流量使用排行 (" + std::to_wstring(m_netUsage.apps.size()) + L" 项 · 滚轮翻看)";
        ctx->DrawTextW(secTitle.c_str(), static_cast<UINT32>(secTitle.size()), subFmt,
                       D2D1::RectF(18.0f * s, secY * s, (m_panelW - 18.0f) * s, (secY + 18.0f) * s), subB.get());
    }

    const float listTop = 162.0f;
    const float listBot = m_panelH - 28.0f;
    if (m_netUsage.apps.empty()) {
        if (m_centerFmt) {
            const wchar_t* em = L"正在监测各软件活跃网络流量，请稍候…";
            ctx->DrawTextW(em, static_cast<UINT32>(wcslen(em)), m_centerFmt.get(),
                           D2D1::RectF(20.0f * s, (listTop + 36.0f) * s, (m_panelW - 20.0f) * s,
                                       (listTop + 62.0f) * s),
                           subB.get());
        }
    } else {
        // 模块5 #1：先确定排行模式，再严格按同一量纲计算 maxMetric，根治 B/s 与累计 Bytes 混用把进度条压塌成 4%！
        const bool rankByLiveSpeed =
            (m_netUsage.totalDownloadBps + m_netUsage.totalUploadBps) >= 512.0;
        double maxMetric = 1.0;
        for (const auto& a : m_netUsage.apps) {
            const double val = rankByLiveSpeed
                                   ? (a.downloadBps + a.uploadBps)
                                   : static_cast<double>(a.totalDownBytes + a.totalUpBytes);
            maxMetric = std::max(maxMetric, val);
        }

        const auto bmpProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

        ctx->PushAxisAlignedClip(D2D1::RectF(12.0f * s, listTop * s, (m_panelW - 12.0f) * s, listBot * s),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float rowY = listTop - m_listScrollDip;
        for (size_t i = 0; i < m_netUsage.apps.size(); ++i) {
            const auto& app = m_netUsage.apps[i];
            if (rowY + 42.0f >= listTop && rowY <= listBot) {
                const D2D1_RECT_F rr =
                    D2D1::RectF(14.0f * s, rowY * s, (m_panelW - 14.0f) * s, (rowY + 42.0f) * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(rr, 10.0f * s, 10.0f * s), cardBg.get());

                // 应用图标
                bool drewIco = false;
                if (auto itI = m_netAppIcons.find(app.exePath); itI != m_netAppIcons.end() && !itI->second.Empty()) {
                    const auto& ico = itI->second;
                    winrt::com_ptr<ID2D1Bitmap1> bmp;
                    if (SUCCEEDED(ctx->CreateBitmap(
                            D2D1::SizeU(static_cast<UINT32>(ico.width), static_cast<UINT32>(ico.height)),
                            ico.bgra.data(), static_cast<UINT32>(ico.width) * 4, bmpProps, bmp.put())) &&
                        bmp) {
                        const D2D1_RECT_F dst =
                            D2D1::RectF(23.0f * s, (rowY + 9.0f) * s, 45.0f * s, (rowY + 31.0f) * s);
                        ctx->DrawBitmap(bmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                        drewIco = true;
                    }
                }
                if (!drewIco) {
                    ctx->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F(34.0f * s, (rowY + 20.0f) * s), 10.5f * s, 10.5f * s),
                        accentB.get());
                    if (m_centerFmt) {
                        const std::wstring rankStr = std::to_wstring(i + 1);
                        ctx->DrawTextW(rankStr.c_str(), static_cast<UINT32>(rankStr.size()), m_centerFmt.get(),
                                       D2D1::RectF(23.0f * s, (rowY + 9.0f) * s, 45.0f * s, (rowY + 31.0f) * s),
                                       whiteB.get());
                    }
                }

                // 左侧名称 + 右侧实时速率 & 累计流量
                const std::wstring nameLabel = app.displayName.empty() ? app.exeName : app.displayName;
                if (titFmt) {
                    ctx->DrawTextW(nameLabel.c_str(), static_cast<UINT32>(nameLabel.size()), titFmt,
                                   D2D1::RectF(52.0f * s, (rowY + 5.0f) * s, 186.0f * s, (rowY + 22.0f) * s),
                                   textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                const std::wstring liveStr =
                    L"↓" + SystemAudio::FormatNetworkSpeedCompact(app.downloadBps) + L"  ↑" +
                    SystemAudio::FormatNetworkSpeedCompact(app.uploadBps);
                drawAppleTabular(liveStr, rgtFmt,
                                 D2D1::RectF(182.0f * s, (rowY + 5.0f) * s, (m_panelW - 22.0f) * s,
                                             (rowY + 22.0f) * s),
                                 textB.get());

                const std::wstring metaStr =
                    L"累计 " + SystemAudio::FormatTrafficBytesCompact(app.totalDownBytes + app.totalUpBytes) +
                    (app.activeConnections > 0 ? (L" · " + std::to_wstring(app.activeConnections) + L" 连接") : L"");
                drawAppleTabular(metaStr, subFmt,
                                 D2D1::RectF(52.0f * s, (rowY + 21.0f) * s, (m_panelW - 22.0f) * s,
                                             (rowY + 35.0f) * s),
                                 subB.get());

                // 底部占比进度条
                const double itemMetric =
                    rankByLiveSpeed ? (app.downloadBps + app.uploadBps)
                                    : static_cast<double>(app.totalDownBytes + app.totalUpBytes);
                const float ratio = static_cast<float>(mathx::Clamp(itemMetric / maxMetric, 0.04, 1.0));
                const float barX0 = 52.0f * s;
                const float barX1 = (m_panelW - 22.0f) * s;
                const float barY = (rowY + 36.0f) * s;
                const float barH = 3.0f * s;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barX0, barY, barX1, barY + barH), 1.5f * s, 1.5f * s),
                    trackB.get());
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barX0, barY, barX0 + (barX1 - barX0) * ratio, barY + barH),
                                      1.5f * s, 1.5f * s),
                    (i == 0) ? greenB.get() : accentB.get());
            }
            rowY += 46.0f;
        }
        ctx->PopAxisAlignedClip();
    }

    if (subFmt) {
        const wchar_t* foot = L"按物理网卡真实速率与活跃进程连接实时估算 · 每秒更新";
        ctx->DrawTextW(foot, static_cast<UINT32>(wcslen(foot)), subFmt,
                       D2D1::RectF(18.0f * s, (m_panelH - 22.0f) * s, (m_panelW - 18.0f) * s,
                                   (m_panelH - 6.0f) * s),
                       subB.get());
    }
}

std::optional<ControlCenterWindow::InputBinding> ControlCenterWindow::BindInput(
    int zone, bool right) const {
    if (!m_visible || zone < 0 || static_cast<size_t>(zone) >= m_zones.size()) return std::nullopt;
    const auto& z = m_zones[zone];
    if (z.kind == HitKind::None || (right && z.kind != HitKind::HotspotTile)) return std::nullopt;
    InputBinding b{};
    b.kind = z.kind; b.zone = zone; b.row = z.index;
    b.mode = m_mode; b.monitor = m_monitor; b.right = right;
    b.anchorX = m_anchorScreenX; b.anchorY = m_anchorScreenY;
    b.dpi = m_dpiScale; b.scroll = m_listScrollDip; b.enteringPwd = m_enteringWifiPwd;
    b.x = z.rc.x; b.y = z.rc.y; b.w = z.rc.w; b.h = z.rc.h;
    const auto row = static_cast<size_t>(z.index);
    switch (z.kind) {
        case HitKind::DesktopBoxesOrb: b.enabled = m_state.desktopBoxesEnabled; break;
        case HitKind::DesktopIconsOrb: b.enabled = m_desktopIconsVisible; break;
        case HitKind::TaskbarRow: b.enabled = m_state.nativeTaskbarHidden; break;
        case HitKind::StageTile: b.enabled = m_state.stageManagerEnabled; break;
        case HitKind::IslandOrb: b.enabled = m_state.smartHideEnabled; break;
        case HitKind::WidgetsOrb: b.enabled = m_state.desktopWidgetsEnabled; break;
        case HitKind::DarkModeTile: b.enabled = m_state.darkMode; break;
        case HitKind::NightShiftTile: b.enabled = m_display.nightShiftEnabled; break;
        case HitKind::TrueToneTile: b.enabled = m_display.trueToneEnabled; break;
        case HitKind::BatteryPowerSaverToggle: b.enabled = m_battery.powerSaver; break;
        case HitKind::VolumeMute: b.enabled = m_muted; break;
        case HitKind::HotspotTile:
            b.enabled = m_hotspot.enabled; b.supported = m_hotspot.supported;
            b.available = m_hotspot.probed; b.connected = m_hotspot.transitioning;
            break;
        case HitKind::WifiToggleCircle:
        case HitKind::BtToggleCircle:
        case HitKind::SubMasterToggle:
            if (z.kind == HitKind::WifiToggleCircle ||
                (z.kind == HitKind::SubMasterToggle && m_mode == ControlPanelMode::Wifi)) {
                b.enabled = m_wifi.radioOn; b.available = m_wifi.hasAdapter;
            } else {
                b.enabled = m_bt.radioOn; b.available = m_bt.hasAdapter; b.supported = m_bt.radioKnown;
            }
            break;
        case HitKind::AudioDeviceRow:
            if (row >= m_audioDevices.size() || m_audioDevices[row].id.empty()) return std::nullopt;
            b.key = m_audioDevices[row].id; b.enabled = m_audioDevices[row].isDefault;
            break;
        case HitKind::BluetoothDeviceRow:
            if (row >= m_bt.devices.size()) return std::nullopt;
            b.id = m_bt.devices[row].address; b.key = m_bt.devices[row].name;
            b.connected = m_bt.devices[row].connected;
            break;
        case HitKind::WifiNetworkRow: {
            if (row >= m_wifi.networks.size()) return std::nullopt;
            const auto& net = m_wifi.networks[row];
            b.key = net.ssid; b.detail = net.profileName;
            b.supported = net.secured; b.available = net.hasProfile;
            b.connected = net.connected; b.enabled = m_wifi.radioOn;
            break;
        }
        case HitKind::WifiDisconnect:
            b.key = m_wifi.connectedSsid; b.connected = m_wifi.connected;
            break;
        case HitKind::WifiPwdConnect:
        case HitKind::WifiPwdCancel:
            if (!m_enteringWifiPwd) return std::nullopt;
            // Never copy or inspect the password.
            b.key = m_pwdTargetSsid;
            break;
        case HitKind::MediaOpenPlayer:
        case HitKind::MediaPrev:
        case HitKind::MediaPlay:
        case HitKind::MediaNext:
            b.key = m_mediaSnap.rawAppId; b.detail = m_mediaSnap.sourceApp;
            b.available = m_mediaSnap.hasSession;
            b.enabled = z.kind == HitKind::MediaPlay && m_mediaSnap.playing;
            break;
        case HitKind::BrightnessSlider:
            if (!m_display.hardwareBrightnessSupported) return std::nullopt;
            b.key = m_display.monitorName;
            break;
        case HitKind::DisplayHzPill:
        case HitKind::DisplayResRow:
            b.key = m_display.monitorName;
            b.currentW = m_display.currentWidth; b.currentH = m_display.currentHeight;
            b.currentHz = m_display.currentHz;
            if (z.kind == HitKind::DisplayHzPill) {
                if (row >= m_display.availableRefreshRates.size()) return std::nullopt;
                b.hz = m_display.availableRefreshRates[row];
            } else {
                if (row >= m_display.resolutionOptions.size()) return std::nullopt;
                const auto& opt = m_display.resolutionOptions[row];
                b.width = opt.width; b.height = opt.height; b.hz = opt.refreshHz;
                b.enabled = opt.current;
            }
            break;
        default: break;
    }
    return b;
}

void ControlCenterWindow::CancelInput(bool release) {
    ++m_pressEpoch;
    m_press.reset();
    m_pressedZone = -1;
    const bool dragging = std::exchange(m_dragSlider, HitKind::None) != HitKind::None;
    if (release && dragging && m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
}

int ControlCenterWindow::HitTestIndex(float lx, float ly) const {
    for (size_t i = 0; i < m_zones.size(); ++i) {
        if (m_zones[i].rc.Contains(lx, ly)) return static_cast<int>(i);
    }
    return -1;
}

void ControlCenterWindow::UpdateSlider(HitKind kind, float lx) {
    if (kind == HitKind::VolumeSlider && m_activeVolTrack.w > 1.0f) {
        const float ratio = mathx::Clamp((lx - m_activeVolTrack.x) / m_activeVolTrack.w, 0.0f, 1.0f);
        if (std::fabs(ratio - m_volume) < 0.002f && m_muted == (ratio <= 0.005f)) {
            return;
        }
        m_volume = ratio;
        m_muted = (ratio <= 0.005f);
        // BUG-10：1) SystemAudio::SetVolume 已升级为 0ms 乐观缓存 + 后台合并 CoreAudio 写入（自动同步静音位，无需重复 SetMute）；
        // 2) 先立即重绘滑块提供 240Hz 跟手反馈，再走轻量级 onVolumeChanged 仅同步顶栏音量图标，彻底斩断每像素强制重扫网卡/电池/托盘的卡顿！
        SystemAudio::SetVolume(ratio);
        Redraw();
        if (m_callbacks.onVolumeChanged) m_callbacks.onVolumeChanged(m_volume, m_muted);
        else if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
    } else if (kind == HitKind::BrightnessSlider && m_display.hardwareBrightnessSupported &&
               m_activeBriTrack.w > 1.0f) {
        const float ratio = mathx::Clamp((lx - m_activeBriTrack.x) / m_activeBriTrack.w, 0.0f, 1.0f);
        if (std::fabs(ratio - m_display.brightness) < 0.004f) {
            return;
        }
        m_display.brightness = ratio;
        Redraw();
        SystemControl::SetHardwareBrightness(m_monitor, ratio);
    }
}

LRESULT CALLBACK ControlCenterWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ControlCenterWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ControlCenterWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ControlCenterWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ControlCenterWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case kMsgHotspotUpdated: {
            const bool wasOn = m_hotspot.enabled;
            m_hotspot = SystemControl::QueryHotspotState();
            if (lParam == 1 && wParam == 0 && !m_hotspot.supported && !m_hotspot.transitioning) {
                // 系统硬件/策略禁止直接开启时，温和引导至 Windows 移动热点设置页
                Launcher::Launch(L"ms-settings:network-mobilehotspot");
            }
            if (m_visible && m_mode == ControlPanelMode::Main) Redraw();
            if ((lParam == 1 || wasOn != m_hotspot.enabled) && m_callbacks.onStatusChanged) {
                m_callbacks.onStatusChanged();
            }
            return 0;
        }

        case kMsgBtUpdated:
            if (m_visible && (m_mode == ControlPanelMode::Bluetooth || m_mode == ControlPanelMode::Main)) {
                const bool wasOn = m_bt.radioOn;
                m_bt = SystemControl::QueryBluetoothState(m_hwnd, kMsgBtUpdated);
                RebuildZones();
                Redraw();
                if (wasOn != m_bt.radioOn && m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
            }
            return 0;

        case kMsgLiveValuesReady: {
            AsyncLiveBundle bundle{};
            if (m_asyncRefresh) {
                std::lock_guard<std::mutex> lk(m_asyncRefresh->mu);
                if (m_asyncRefresh->pending.valid) {
                    bundle = std::move(m_asyncRefresh->pending);
                    m_asyncRefresh->pending.valid = false;
                }
            }
            if (m_forceWifiPending && m_visible && m_mode != ControlPanelMode::NetSpeed) {
                RefreshLiveValuesAsync(false);
            }
            if (!bundle.valid || !m_visible || m_dragSlider != HitKind::None) return 0;

            const size_t prevAudioCount = m_audioDevices.size();
            const bool prevHasAdapter = m_wifi.hasAdapter;
            const bool prevBriSup = m_display.hardwareBrightnessSupported;

            if (bundle.hasNetUsage && m_mode == ControlPanelMode::NetSpeed) {
                m_netUsage = std::move(bundle.netUsage);
                if (m_netAppIcons.size() > 64) m_netAppIcons.clear();
                for (auto& [k, v] : bundle.newIcons) {
                    m_netAppIcons[k] = std::move(v);
                }
            } else if (bundle.hasHardware) {
                if (bundle.wifiRevision == m_wifiRevision) m_wifi = std::move(bundle.wifi);
                // Do not let a slow WMI/audio completion roll back the newer Bluetooth callback.
                if (m_mode == ControlPanelMode::Bluetooth || m_mode == ControlPanelMode::Main) {
                    m_bt = SystemControl::QueryBluetoothState(m_hwnd, kMsgBtUpdated);
                }
                if (m_mode == ControlPanelMode::Main) m_hotspot = SystemControl::QueryHotspotState();
                m_display = std::move(bundle.display);
                m_battery = bundle.battery;
                m_desktopIconsVisible = bundle.desktopIconsVisible;
                m_audioDevices = std::move(bundle.audioDevices);
                m_defaultAudioName.clear();
                for (const auto& d : m_audioDevices) {
                    if (d.isDefault) {
                        m_defaultAudioName = d.name;
                        break;
                    }
                }
                if (m_defaultAudioName.empty() && !m_audioDevices.empty()) {
                    m_defaultAudioName = m_audioDevices.front().name;
                }
                // A hardware refresh may predate the latest slider/mute action.
                // A failed or stale sample must not restore the bundle's default.
                if (m_dragSlider != HitKind::VolumeSlider) SystemAudio::GetVolume(m_volume, m_muted);
                if (m_media) m_mediaSnap = m_media->Snapshot();
            }

            if ((m_mode == ControlPanelMode::Sound && m_audioDevices.size() != prevAudioCount) ||
                (m_mode == ControlPanelMode::Wifi && prevHasAdapter != m_wifi.hasAdapter) ||
                ((m_mode == ControlPanelMode::Main || m_mode == ControlPanelMode::Display) &&
                 prevBriSup != m_display.hardwareBrightnessSupported)) {
                ConfigurePanelSizeAndPosition();
            }
            RebuildZones();
            Redraw();
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerAudioSwitchSync) {
                KillTimer(hwnd, kTimerAudioSwitchSync);
                if (m_visible) {
                    RefreshLiveValuesAsync(false);
                }
                return 0;
            }
            if (wParam == kTimerRefresh && m_visible && m_dragSlider == HitKind::None && !m_enteringWifiPwd) {
                RefreshLiveValues();
            }
            return 0;

        case WM_MOUSEWHEEL: {
            CancelInput();
            if (m_mode == ControlPanelMode::Wifi || m_mode == ControlPanelMode::Bluetooth ||
                m_mode == ControlPanelMode::Sound || m_mode == ControlPanelMode::NetSpeed) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                m_listScrollDip -= (delta > 0 ? 38.0f : -38.0f);
                ClampListScroll();
                RebuildZones();
                Redraw();
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (m_enteringWifiPwd) {
                    m_enteringWifiPwd = false;
                    ClearWifiPasswordBuffer();
                    ConfigurePanelSizeAndPosition();
                    RebuildZones();
                    Redraw();
                } else if (m_drilledFromMain && m_mode != ControlPanelMode::Main) {
                    m_mode = ControlPanelMode::Main;
                    m_drilledFromMain = false;
                    ClearWifiPasswordBuffer();
                    ConfigurePanelSizeAndPosition();
                    RebuildZones();
                    Redraw();
                } else {
                    Hide();
                }
                return 0;
            }
            if (m_enteringWifiPwd && wParam == 'V' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                const auto clip = clipboard_io::ReadText(hwnd, 64, clipboard_io::TextMode::Password);
                text_edit::TextEditState st{};
                st.ResetToEnd(m_pwdInput.size());
                if (text_edit::InsertText(m_pwdInput, st, clip, 64)) Redraw();
                return 0;
            }
            if (m_enteringWifiPwd && wParam == VK_BACK && !m_pwdInput.empty()) {
                text_edit::TextEditState st{};
                st.ResetToEnd(m_pwdInput.size());
                if (text_edit::Backspace(m_pwdInput, st)) {
                    Redraw();
                }
                return 0;
            }
            if (m_enteringWifiPwd && wParam == VK_RETURN && !m_pwdTargetSsid.empty()) {
                SubmitWifiPassword();
                return 0;
            }
            break;

        case WM_CHAR:
            if (m_enteringWifiPwd) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch >= 32 && ch != 127 && m_pwdInput.size() < 64) {
                    m_pwdInput.push_back(ch);
                    Redraw();
                }
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (m_dragSlider != HitKind::None) {
                if (!(wParam & MK_LBUTTON) || GetCapture() != hwnd || !m_press ||
                    m_press != BindInput(m_pressedZone)) {
                    CancelInput();
                    if (m_visible) Redraw();
                    return 0;
                }
                UpdateSlider(m_dragSlider, lx);
                return 0;
            }
            if (m_press && !(wParam & (m_press->right ? MK_RBUTTON : MK_LBUTTON))) {
                CancelInput(false);
                if (m_visible) Redraw();
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const int hz = HitTestIndex(lx, ly);
            if (hz != m_hoverZone) {
                m_hoverZone = hz;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (m_hoverZone != -1 || m_press) {
                m_hoverZone = -1;
                if (m_dragSlider == HitKind::None) CancelInput(false);
                if (m_visible) Redraw();
            }
            return 0;

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED: {
            const bool active = m_press.has_value();
            CancelInput(msg == WM_CANCELMODE);
            if (active && m_visible) Redraw();
            return 0;
        }

        case WM_SETTINGCHANGE:
            if (wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DISPLAYCHANGE:
            if (m_visible) {
                CancelInput();
                m_monitor=MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
                ConfigurePanelSizeAndPosition();
                RebuildZones();
                Redraw();
            }
            return 0;
        case WM_DPICHANGED: {
            CancelInput();
            if (lParam) m_monitor=MonitorFromRect(reinterpret_cast<const RECT*>(lParam),MONITOR_DEFAULTTONEAREST);
            const float newDpi = std::max(1.0f, static_cast<float>(HIWORD(wParam)) / 96.0f);
            if (std::fabs(newDpi - m_dpiScale) > 0.01f) {
                m_dpiScale = newDpi;
                if (m_visible) {
                    ConfigurePanelSizeAndPosition();
                    RebuildZones();
                    Redraw();
                }
            }
            return 0;
        }

        case WM_RBUTTONDOWN:
        case WM_LBUTTONDOWN: {
            if (m_dragSlider != HitKind::None || (wParam & (MK_LBUTTON | MK_RBUTTON)) ==
                                                 (MK_LBUTTON | MK_RBUTTON)) {
                CancelInput();
                if (m_visible) Redraw();
                return 0;
            }
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int zi = HitTestIndex(lx, ly);
            const auto epoch = ++m_pressEpoch;
            m_press = BindInput(zi, msg == WM_RBUTTONDOWN);
            m_pressedZone = m_press ? zi : -1;
            if (m_press) {
                const HitKind hk = m_press->kind;
                if (hk == HitKind::VolumeSlider || hk == HitKind::BrightnessSlider) {
                    m_dragSlider = hk;
                    SetCapture(hwnd);
                    // Capture changes can run nested messages, including Hide().
                    if (epoch != m_pressEpoch) return 0;
                    if (GetCapture() != hwnd || !m_press || m_press != BindInput(zi)) {
                        CancelInput();
                        if (m_visible) Redraw();
                        return 0;
                    }
                    UpdateSlider(hk, lx);
                    return 0;
                }
            }
            if (m_visible) Redraw();
            return 0;
        }

        case WM_RBUTTONUP:
        case WM_LBUTTONUP: {
            if (m_dragSlider != HitKind::None) {
                CancelInput();
                if (m_visible) Redraw();
                return 0;
            }
            const auto old = std::exchange(m_press, std::nullopt);
            const int prevPressed = std::exchange(m_pressedZone, -1);
            ++m_pressEpoch;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int zi = HitTestIndex(lx, ly);
            const bool right = msg == WM_RBUTTONUP;
            if (!old || prevPressed != zi || old != BindInput(zi, right)) {
                if (prevPressed != -1 && m_visible) Redraw();
                return 0;
            }
            if (right) {
                Hide();
                Launcher::Launch(L"ms-settings:network-mobilehotspot");
                return 0;
            }

            const HitZone z = m_zones[zi];
            auto drillTo = [&](ControlPanelMode nextMode) {
                m_mode = nextMode;
                m_drilledFromMain = true;
                m_listScrollDip = 0.0f;
                m_statusHint.clear();
                m_enteringWifiPwd = false;
                ClearWifiPasswordBuffer();
                m_hoverZone = -1;
                ConfigurePanelSizeAndPosition();
                RebuildZones();
                Redraw();
                RefreshLiveValues();
            };

            switch (z.kind) {
                case HitKind::BackToMain:
                    m_mode = ControlPanelMode::Main;
                    m_drilledFromMain = false;
                    m_enteringWifiPwd = false;
                    ClearWifiPasswordBuffer();
                    m_hoverZone = -1;
                    ConfigurePanelSizeAndPosition();
                    RebuildZones();
                    Redraw();
                    RefreshLiveValues();
                    break;

                case HitKind::WifiToggleCircle:
                    if (m_wifi.hasAdapter) {
                        SystemControl::SetWifiRadioEnabled(!m_wifi.radioOn);
                        m_wifi.radioOn = !m_wifi.radioOn;
                    }
                    RebuildZones();
                    Redraw();
                    RefreshLiveValuesAsync(true);
                    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::BatteryPowerSaverToggle:
                    SystemAudio::SetPowerSaverEnabled(!m_battery.powerSaver);
                    RefreshLiveValues();
                    Redraw();
                    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::OpenNetworkSettings:
                    Hide();
                    Launcher::Launch(L"ms-settings:network-ethernet");
                    break;

                case HitKind::OpenLocationSettings:
                    Hide();
                    Launcher::Launch(L"ms-settings:privacy-location");
                    break;

                case HitKind::NetSpeedReset:
                    SystemAudio::ResetAppNetworkUsage();
                    m_listScrollDip = 0.0f;
                    RefreshLiveValues();
                    RebuildZones();
                    Redraw();
                    break;

                case HitKind::WifiOpenSub:
                    drillTo(ControlPanelMode::Wifi);
                    break;

                case HitKind::BtToggleCircle:
                    SystemControl::SetBluetoothRadioEnabled(!m_bt.radioOn);
                    RefreshLiveValues();
                    RebuildZones();
                    Redraw();
                    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::BtOpenSub:
                    drillTo(ControlPanelMode::Bluetooth);
                    break;

                case HitKind::DisplayOpenSub:
                    drillTo(ControlPanelMode::Display);
                    break;

                case HitKind::SoundOpenSub:
                    drillTo(ControlPanelMode::Sound);
                    break;

                case HitKind::TaskbarRow:
                    m_state.nativeTaskbarHidden = !m_state.nativeTaskbarHidden;
                    if (m_callbacks.onToggleNativeTaskbar) m_callbacks.onToggleNativeTaskbar();
                    Redraw();
                    break;

                case HitKind::MediaOpenPlayer:
                    Hide();
                    if (m_callbacks.onOpenMusicPlayer) m_callbacks.onOpenMusicPlayer();
                    break;

                case HitKind::StageTile:
                    m_state.stageManagerEnabled = !m_state.stageManagerEnabled;
                    if (m_callbacks.onToggleStageManager) m_callbacks.onToggleStageManager();
                    Redraw();
                    break;

                case HitKind::DesktopBoxesOrb:
                    m_state.desktopBoxesEnabled = !m_state.desktopBoxesEnabled;
                    if (m_callbacks.onToggleDesktopBoxes) m_callbacks.onToggleDesktopBoxes();
                    Redraw();
                    break;

                case HitKind::DesktopIconsOrb:
                    if (m_callbacks.onToggleDesktopIcons) m_callbacks.onToggleDesktopIcons();
                    else SystemControl::ToggleDesktopIcons();
                    m_desktopIconsVisible = SystemControl::AreDesktopIconsVisible();
                    Redraw();
                    break;

                case HitKind::IslandOrb:
                    m_state.smartHideEnabled = !m_state.smartHideEnabled;
                    if (m_callbacks.onToggleSmartHide) m_callbacks.onToggleSmartHide();
                    Redraw();
                    break;

                case HitKind::WidgetsOrb:
                    m_state.desktopWidgetsEnabled = !m_state.desktopWidgetsEnabled;
                    if (m_callbacks.onToggleDesktopWidgets) m_callbacks.onToggleDesktopWidgets();
                    Redraw();
                    break;

                case HitKind::EditControlsBtn:
                    Hide();
                    if (m_callbacks.onOpenEditControls) m_callbacks.onOpenEditControls();
                    break;

                case HitKind::HotspotTile:
                    if (!m_hotspot.transitioning) {
                        if (m_hotspot.probed && !m_hotspot.supported && !m_hotspot.enabled) {
                            Hide();
                            Launcher::Launch(L"ms-settings:network-mobilehotspot");
                        } else {
                            const bool targetOn = !m_hotspot.enabled;
                            m_hotspot.transitioning = true;
                            m_hotspot.statusText = targetOn ? L"开启中" : L"关闭中";
                            Redraw();
                            SystemControl::SetHotspotEnabledAsync(targetOn, m_hwnd, kMsgHotspotUpdated);
                        }
                    }
                    break;

                case HitKind::DarkModeTile:
                    m_state.darkMode = !m_state.darkMode;
                    SystemAudio::SetSystemDarkTheme(m_state.darkMode);
                    m_theme = m_state.darkMode ? Theme::Dark(m_theme.transparency)
                                               : Theme::Light(m_theme.transparency);
                    m_glass.ApplyTheme(m_theme, LiquidGlass::ContentTint(m_theme.dark));
                    if (m_callbacks.onSetDarkMode) m_callbacks.onSetDarkMode(m_state.darkMode);
                    Redraw();
                    break;

                case HitKind::NightShiftTile: {
                    const bool want = !m_display.nightShiftEnabled;
                    const bool ok = SystemControl::SetNightShiftEnabled(want);
                    m_display.nightShiftEnabled = SystemControl::IsNightShiftEnabled();
                    if (want && !ok) {
                        m_statusHint = L"HDR 模式下系统限制硬件 Gamma 色温调节";
                    }
                    Redraw();
                    break;
                }

                case HitKind::TrueToneTile: {
                    const bool want = !m_display.trueToneEnabled;
                    const bool ok = SystemControl::SetTrueToneEnabled(want);
                    m_display.trueToneEnabled = SystemControl::IsTrueToneEnabled();
                    if (want && !ok) {
                        m_statusHint = L"HDR 模式下系统限制硬件 Gamma 原彩调节";
                    }
                    Redraw();
                    break;
                }

                case HitKind::VolumeMute:
                    m_muted = !m_muted;
                    SystemAudio::SetMute(m_muted);
                    Redraw();
                    if (m_callbacks.onVolumeChanged) m_callbacks.onVolumeChanged(m_volume, m_muted);
                    else if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::SoundPresetMute:
                    m_muted = true;
                    SystemAudio::SetMute(true);
                    Redraw();
                    if (m_callbacks.onVolumeChanged) m_callbacks.onVolumeChanged(m_volume, m_muted);
                    else if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::SoundPreset50:
                    m_muted = false;
                    m_volume = 0.5f;
                    SystemAudio::SetVolume(0.5f);
                    Redraw();
                    if (m_callbacks.onVolumeChanged) m_callbacks.onVolumeChanged(m_volume, m_muted);
                    else if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::SoundPreset100:
                    m_muted = false;
                    m_volume = 1.0f;
                    SystemAudio::SetVolume(1.0f);
                    Redraw();
                    if (m_callbacks.onVolumeChanged) m_callbacks.onVolumeChanged(m_volume, m_muted);
                    else if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::MediaPrev:
                    if (m_media) {
                        m_media->PrevTrack();
                        m_media->RequestRefresh();
                        m_mediaSnap = m_media->Snapshot();
                    }
                    Redraw();
                    break;

                case HitKind::MediaPlay:
                    if (m_media) {
                        m_media->TogglePlayPause();
                        m_mediaSnap.playing = !m_mediaSnap.playing;
                        m_media->RequestRefresh();
                    }
                    Redraw();
                    break;

                case HitKind::MediaNext:
                    if (m_media) {
                        m_media->NextTrack();
                        m_media->RequestRefresh();
                        m_mediaSnap = m_media->Snapshot();
                    }
                    Redraw();
                    break;

                case HitKind::SubMasterToggle:
                    if (m_mode == ControlPanelMode::Wifi) {
                        SystemControl::SetWifiRadioEnabled(!m_wifi.radioOn);
                        m_wifi.radioOn = !m_wifi.radioOn;
                    } else if (m_mode == ControlPanelMode::Bluetooth) {
                        SystemControl::SetBluetoothRadioEnabled(!m_bt.radioOn);
                        SystemControl::RequestBluetoothRefresh(m_hwnd, kMsgBtUpdated);
                        m_bt = SystemControl::QueryBluetoothState(m_hwnd, kMsgBtUpdated);
                    }
                    RebuildZones();
                    Redraw();
                    RefreshLiveValuesAsync(m_mode == ControlPanelMode::Wifi);
                    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::SubRefresh: {
                    if (m_mode == ControlPanelMode::Wifi) {
                        SystemControl::TriggerWifiScan();
                    } else if (m_mode == ControlPanelMode::Bluetooth) {
                        SystemControl::RequestBluetoothRefresh(m_hwnd, kMsgBtUpdated);
                    }
                    RefreshLiveValuesAsync(m_mode == ControlPanelMode::Wifi);
                    break;
                }

                case HitKind::AudioDeviceRow:
                    if (z.index >= 0 && z.index < static_cast<int>(m_audioDevices.size())) {
                        const auto dev = m_audioDevices[static_cast<size_t>(z.index)];
                        if (!dev.id.empty()) {
                            if (SystemAudio::SetDefaultOutputDevice(dev.id)) {
                                m_listScrollDip = 0.0f;
                                m_statusHint = L"已切换至 " + dev.name;
                                for (auto& d : m_audioDevices) d.isDefault = (d.id == dev.id);
                                m_defaultAudioName = dev.name;
                                Redraw();
                                // 彻底移除 UI 主线程 Sleep(45)，60ms 后异步回读新默认设备音量状态
                                SetTimer(hwnd, kTimerAudioSwitchSync, 60, nullptr);
                                if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                            } else {
                                m_statusHint = L"切换失败，请重试或在系统声音设置中切换";
                                Redraw();
                            }
                        }
                    }
                    break;

                case HitKind::BluetoothDeviceRow:
                    Launcher::OpenBluetoothSettings();
                    Hide();
                    break;

                case HitKind::WifiDisconnect:
                    SystemControl::DisconnectWifi();
                    RefreshLiveValues();
                    RebuildZones();
                    Redraw();
                    if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                    break;

                case HitKind::WifiNetworkRow:
                    if (z.index >= 0 && static_cast<size_t>(z.index) < m_wifi.networks.size()) {
                        const auto net = m_wifi.networks[z.index];
                        if (net.hasProfile || !net.secured) {
                            std::wstring errMsg;
                            const bool ok = SystemControl::ConnectWifiProfile(net.ssid, net.profileName, L"", &errMsg);
                            m_statusHint = ok ? (L"正在连接 " + net.ssid + L"…")
                                              : (errMsg.empty() ? L"发起连接失败，请重试" : errMsg);
                            RefreshLiveValues();
                            RebuildZones();
                            Redraw();
                            if (m_callbacks.onStatusChanged) m_callbacks.onStatusChanged();
                        } else {
                            m_enteringWifiPwd = true;
                            m_pwdTargetSsid = net.ssid;
                            m_pwdInput.clear();
                            m_statusHint.clear();
                            ConfigurePanelSizeAndPosition();
                            RebuildZones();
                            Redraw();
                        }
                    }
                    break;

                case HitKind::WifiPwdCancel:
                    m_enteringWifiPwd = false;
                    ClearWifiPasswordBuffer();
                    ConfigurePanelSizeAndPosition();
                    RebuildZones();
                    Redraw();
                    break;

                case HitKind::WifiPwdConnect:
                    SubmitWifiPassword();
                    break;

                case HitKind::DisplayHzPill:
                    if (z.index >= 0 && static_cast<size_t>(z.index) < m_display.availableRefreshRates.size()) {
                        const int hz = m_display.availableRefreshRates[z.index];
                        if (hz != m_display.currentHz &&
                            SystemControl::SwitchDisplayMode(m_display.currentWidth, m_display.currentHeight,
                                                             hz, m_monitor)) {
                            RefreshLiveValues();
                            RebuildZones();
                            Redraw();
                        }
                    }
                    break;

                case HitKind::DisplayResRow:
                    if (z.index >= 0 && static_cast<size_t>(z.index) < m_display.resolutionOptions.size()) {
                        const auto& opt = m_display.resolutionOptions[z.index];
                        if (!opt.current &&
                            SystemControl::SwitchDisplayMode(opt.width, opt.height, opt.refreshHz, m_monitor)) {
                            RefreshLiveValues();
                            ConfigurePanelSizeAndPosition();
                            RebuildZones();
                            Redraw();
                        }
                    }
                    break;

                default:
                    break;
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
