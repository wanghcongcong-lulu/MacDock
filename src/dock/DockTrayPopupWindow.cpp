#include "pch.h"

#include "core/Log.h"

#include "core/MathUtil.h"
#include <utility>
#include "dock/DockTrayPopupWindow.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/Launcher.h"
#include "ui/ContextMenuWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kTrayPopupClass[] = L"MacDockTrayPopup";
constexpr float kPanelW = 368.0f;
constexpr float kPanelH = 446.0f;
constexpr float kShadowPad = 14.0f;
constexpr float kListTop = 48.0f;
constexpr float kListBottom = 248.0f;
constexpr float kRowH = 34.0f;
constexpr float kRowGap = 7.0f;
constexpr UINT_PTR kTimerTrayAnim = 612;
constexpr UINT_PTR kTimerTrayOutsideGuard = 613;
constexpr UINT_PTR kTimerNativeTrayMenu = 614;
constexpr UINT_PTR kTimerTrayClick = 615;
constexpr UINT kMsgTrayAsyncRefreshed = WM_APP + 62;

void DrawPinVectorGlyph(ID2D1DeviceContext* ctx, float cx, float cy, float s, bool pinned,
                        ID2D1Brush* brush) {
    // 简洁矢量图钉图标：固定态为实心竖直图钉，未固定态为轻斜线框图钉
    const float headR = 3.6f * s;
    const float headY = cy - 2.6f * s;
    if (pinned) {
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, headY), headR, headR), brush);
        ctx->DrawLine(D2D1::Point2F(cx - 4.2f * s, cy + 0.8f * s),
                      D2D1::Point2F(cx + 4.2f * s, cy + 0.8f * s), brush, 1.5f * s);
        ctx->DrawLine(D2D1::Point2F(cx, cy + 0.8f * s), D2D1::Point2F(cx, cy + 5.8f * s), brush, 1.5f * s);
    } else {
        ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, headY), headR * 0.9f, headR * 0.9f), brush,
                         1.25f * s);
        ctx->DrawLine(D2D1::Point2F(cx - 3.6f * s, cy + 0.9f * s),
                      D2D1::Point2F(cx + 3.6f * s, cy + 0.9f * s), brush, 1.25f * s);
        ctx->DrawLine(D2D1::Point2F(cx, cy + 0.9f * s), D2D1::Point2F(cx, cy + 5.4f * s), brush, 1.25f * s);
    }
}

}  // namespace

DockTrayPopupWindow::~DockTrayPopupWindow() {
    m_trayLifetime->store(false);
    CancelTrayMenuRequest();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerTrayAnim);
        KillTimer(m_hwnd, kTimerTrayOutsideGuard);
        DestroyWindow(m_hwnd);
    }
}

void DockTrayPopupWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                     Callbacks callbacks, ContextMenuWindow* contextMenu) {
    m_trayLifetime->store(false);
    m_trayLifetime = std::make_shared<std::atomic<bool>>(true);
    m_callbacks = std::move(callbacks);
    m_contextMenu = contextMenu;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DockTrayPopupWindow::WndProc;
    wc.lpszClassName = kTrayPopupClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kTrayPopupClass,
                             L"MacDockTrayPopup", WS_POPUP, 0, 0, 396, 474, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);

    m_rcCollapse = {kPanelW - 150.0f, 14.0f, 54.0f, 24.0f};
    m_rcRefresh = {kPanelW - 90.0f, 14.0f, 44.0f, 24.0f};
    m_rcClose = {kPanelW - 40.0f, 14.0f, 26.0f, 24.0f};
    m_rcListViewport = {14.0f, kListTop, kPanelW - 28.0f, kListBottom - kListTop};
    m_rcFooter = {14.0f, kPanelH - 46.0f, kPanelW - 28.0f, 32.0f};

    static const wchar_t* kTileNames[] = {L"Wi-Fi 网络", L"蓝牙设备", L"液态控制中心",
                                          L"通知中心",  L"活动监视器", L"系统设置"};
    m_tiles.clear();
    const float gap = 8.0f;
    const float tileW = (kPanelW - 28.0f - gap * 2.0f) / 3.0f;
    const float tileH = 42.0f;
    const float startY = 286.0f;
    for (int i = 0; i < 6; ++i) {
        const int r = i / 3;
        const int c = i % 3;
        m_tiles.push_back({i + 1, kTileNames[i],
                           {14.0f + c * (tileW + gap), startY + r * (tileH + gap), tileW, tileH}});
    }
}

float DockTrayPopupWindow::MaxListScrollDip() const {
    const size_t rows = (m_bgApps.size() + 1) / 2;
    const float contentH = rows > 0 ? (static_cast<float>(rows) * (kRowH + kRowGap) - kRowGap) : 0.0f;
    return std::max(0.0f, contentH - m_rcListViewport.h + 4.0f);
}

void DockTrayPopupWindow::RebuildVisibleTrayRects() {
    m_trayHits.clear();
    const float maxSc = MaxListScrollDip();
    m_scrollDip = mathx::Clamp(m_scrollDip, 0.0f, maxSc);

    const float gap = 7.0f;
    const float scrollReserve = (maxSc > 1.0f) ? 8.0f : 0.0f;
    const float colW = (m_rcListViewport.w - gap - scrollReserve) * 0.5f;

    for (size_t i = 0; i < m_bgApps.size(); ++i) {
        const int r = static_cast<int>(i) / 2;
        const int c = static_cast<int>(i) % 2;
        const float rx = m_rcListViewport.x + c * (colW + gap);
        const float ry = m_rcListViewport.y + r * (kRowH + kRowGap) - m_scrollDip;
        if (ry + kRowH < m_rcListViewport.y - 2.0f || ry > m_rcListViewport.y + m_rcListViewport.h + 2.0f) {
            continue;
        }
        const RectF cardRc{rx, ry, colW, kRowH};
        const RectF pinRc{rx + colW - 23.0f, ry + 4.0f, 20.0f, kRowH - 8.0f};
        const RectF quitRc{rx + colW - 44.0f, ry + 4.0f, 20.0f, kRowH - 8.0f};
        m_trayHits.push_back({i, cardRc, pinRc, quitRc});
    }
}

void DockTrayPopupWindow::RefreshIcons(bool useCacheFirst) {
    auto sortApps = [this](std::vector<BackgroundTrayApp>& vec) {
        std::stable_sort(vec.begin(), vec.end(),
                         [this](const BackgroundTrayApp& a, const BackgroundTrayApp& b) {
                             const bool pa = m_callbacks.isTrayAppPinned && m_callbacks.isTrayAppPinned(a.pinKey);
                             const bool pb = m_callbacks.isTrayAppPinned && m_callbacks.isTrayAppPinned(b.pinKey);
                             if (pa != pb) return pa;
                             return a.name < b.name;
                         });
    };

    if (useCacheFirst) {
        auto cached = TrayBridge::GetCachedBackgroundApps();
        if (!cached.empty()) {
            m_bgApps = std::move(cached);
            m_trayMenuRequest.ObserveRows(m_bgApps);
            sortApps(m_bgApps);
            RebuildVisibleTrayRects();
        }
    }

    // 在独立 STA 线程执行实时全量四源枚举，既不阻塞弹窗展开动画，又确保 Shell 图标提取 100% 原色不泛白
    bool expected = false;
    const bool forceRefresh = !useCacheFirst;
    if (m_asyncBusy->compare_exchange_strong(expected, true)) {
        auto busy = m_asyncBusy;
        try {
            auto notify = TrayBridge::RefreshSignal(m_hwnd, kMsgTrayAsyncRefreshed, 0, m_trayLifetime);
            std::thread([busy, forceRefresh, notify]() {
                const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                bool fresh = false;
                try {
                    TrayBridge::EnumerateBackgroundApps(96, forceRefresh);
                    fresh = true;
                } catch (...) {
                    LOG(L"Tray drawer refresh failed; retaining the previous list");
                }
                if (SUCCEEDED(hr)) CoUninitialize();
                busy->store(false);
                if (fresh) notify();
            }).detach();
        } catch (...) {
            busy->store(false);
            LOG(L"Tray drawer refresh could not start");
        }
    }

    if (m_bgApps.empty()) {
        // 首开仅读缓存，绝不在 UI 线程与上方已启动的后台 STA 线程重复跑第二遍同步枚举造成双倍卡顿！
        m_bgApps = TrayBridge::GetCachedBackgroundApps();
        m_trayMenuRequest.ObserveRows(m_bgApps);
        sortApps(m_bgApps);
        RebuildVisibleTrayRects();
    }
}

void DockTrayPopupWindow::Toggle(int anchorScreenX, int anchorScreenY, bool dropFromTop, const Theme& theme,
                                 float dpiScale, AnchorSource anchorSource, int sideMode) {
    if (m_visible) {
        Hide();
        return;
    }
    // Item 7：点击托盘图标本身触发外部失焦收起时，220ms 防抖避免先收起又在同一点击中立即重开
    if (m_lastHideTickMs != 0 && (GetTickCount64() - m_lastHideTickMs) < 220) {
        return;
    }
    if (!m_hwnd) return;

    HMONITOR mon = MonitorFromPoint(POINT{anchorScreenX, anchorScreenY}, MONITOR_DEFAULTTONEAREST);
    float targetDpiScale = std::max(1.0f, dpiScale);
    UINT monDpiX = 96, monDpiY = 96;
    if (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &monDpiX, &monDpiY)) && monDpiX > 0) {
        targetDpiScale = std::max(1.0f, static_cast<float>(monDpiX) / 96.0f);
    }

    m_theme = theme;
    m_dpiScale = targetDpiScale;
    m_anchorSource = anchorSource;
    m_scrollDip = 0.0f;
    m_hoverTray = -1;
    m_hoverPin = false;
    m_hoverQuit = false;
    m_hoverTile = -1;
    m_hoverFooter = false;
    m_hoverRefresh = false;
    m_hoverCollapse = false;
    m_hoverClose = false;

    RefreshIcons(true);

    // iOS 26 液态玻璃：高饱和通透背景折射，降低深灰浊度
    m_glass.ConfigureCard(kPanelW, kPanelH, kShadowPad, 22.0f, m_dpiScale, m_theme, 30.0f,
                          m_theme.dark ? 0.36f : 0.48f);
    m_titleFmt = m_glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_itemFmt = m_glass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_centerFmt = m_glass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_smallFmt = m_glass.CreateTextFormat(10.6f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(m_glass.ShadowPadPx());
    const int gapPx = static_cast<int>(6.0f * m_dpiScale);
    int left = anchorScreenX - winW / 2;
    int top = 0;

    if (sideMode == 2) {  // Left dock -> pop to right
        m_popFromTop = false;
        left = anchorScreenX + gapPx - padPx;
        top = anchorScreenY - winH / 2;
    } else if (sideMode == 3) {  // Right dock -> pop to left
        m_popFromTop = false;
        left = anchorScreenX - winW + padPx - gapPx;
        top = anchorScreenY - winH / 2;
    } else if (dropFromTop || sideMode == 1) {
        // 顶部菜单栏 / 顶部 Dock 点击：精确贴靠在对应按钮正下方，向下弹性展开！
        m_popFromTop = true;
        top = anchorScreenY + static_cast<int>(4.0f * m_dpiScale) - padPx;
    } else {
        // 底部 Dock 点击：锚定在对应按钮正上方，向上弹性展开！
        m_popFromTop = false;
        top = anchorScreenY - winH + padPx - gapPx;
        if (top < mi.rcMonitor.top + 32 - padPx) {
            top = anchorScreenY + gapPx - padPx;
            m_popFromTop = true;
        }
    }

    const int minLeft = static_cast<int>(mi.rcMonitor.left) + 8 - padPx;
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcMonitor.right) - winW + padPx - 8);
    const int minTop = static_cast<int>(mi.rcMonitor.top) + 28 - padPx;
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcMonitor.bottom) - winH + padPx - 8);
    m_targetLeftPx = std::clamp(left, minLeft, maxLeft);
    m_targetTopPx = std::clamp(top, minTop, maxTop);

    m_animProgress.Snap(0.0f);
    m_animProgress.target = 1.0f;

    Redraw();
    m_visible = true;
    m_openedTickMs = GetTickCount64();
    m_lastContextMenuTickMs = 0;
    m_outsideGuardPrevDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                             ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
    if (m_glass.Root()) {
        m_glass.Root().Opacity(0.0f);
    }
    const int slidePx = static_cast<int>(std::lround((m_popFromTop ? -16.0f : 16.0f) * m_dpiScale));
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_targetLeftPx, m_targetTopPx + slidePx, winW, winH, SWP_SHOWWINDOW);
    SetForegroundWindow(m_hwnd);
    if (m_visible) {
        SetTimer(m_hwnd, kTimerTrayAnim, 16, nullptr);
        SetTimer(m_hwnd, kTimerTrayOutsideGuard, 45, nullptr);
    }
}

void DockTrayPopupWindow::StepPopAnim() {
    if (!m_visible || !m_hwnd) return;
    const SpringParams sp = SpringParams::FromResponse(0.18f, 0.86f);
    const bool moving = m_animProgress.Step(0.016f, sp, 0.005f);
    const float rem = 1.0f - m_animProgress.value;
    const int slidePx = static_cast<int>(std::lround((m_popFromTop ? -16.0f : 16.0f) * rem * m_dpiScale));
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_targetLeftPx, m_targetTopPx + slidePx, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
    m_glass.Root().Opacity(mathx::Clamp(m_animProgress.value, 0.0f, 1.0f));
    if (!moving) {
        m_glass.Root().Opacity(1.0f);
        KillTimer(m_hwnd, kTimerTrayAnim);
    }
}

void DockTrayPopupWindow::Hide() {
    ++m_trayPressEpoch;
    m_trayPress.Cancel();
    CancelTrayMenuRequest();
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    if (!m_visible) return;
    m_visible = false;
    m_lastHideTickMs = GetTickCount64();
    m_outsideGuardPrevDown = false;
    KillTimer(m_hwnd, kTimerTrayAnim);
    KillTimer(m_hwnd, kTimerTrayOutsideGuard);
    ShowWindow(m_hwnd, SW_HIDE);
    m_glass.ReleaseSurfaces();
}

void DockTrayPopupWindow::CancelTrayMenuRequest() {
    m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
    m_exitViaTrayMenu = false;
    m_trayMenuRequest.Cancel();
    if (m_hwnd) KillTimer(m_hwnd, kTimerNativeTrayMenu);
}

void DockTrayPopupWindow::ShowAppContextMenu(const BackgroundTrayApp& app, int screenX, int screenY,
                                              bool exitRequested) {
    if (m_trayMenuRequest.ForSameTarget(app)) return;
    BackgroundTrayApp selected = app;
    selected.origin = exitRequested ? BackgroundTrayApp::Origin::DrawerExit : BackgroundTrayApp::Origin::Drawer;
    CancelTrayMenuRequest();
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->Hide();
    if (!m_visible) return;
    m_lastContextMenuTickMs = GetTickCount64();
    if (SetTimer(m_hwnd, kTimerNativeTrayMenu, 32, nullptr) &&
        m_trayMenuRequest.Start(m_hwnd, selected, screenX, screenY)) {
        m_exitViaTrayMenu = exitRequested;
        return;
    }
    CancelTrayMenuRequest();
    if (exitRequested) Launcher::ReportExitUnverified();
    else ShowTrayFallback(selected, screenX, screenY);
}

void DockTrayPopupWindow::ShowTrayFallback(const BackgroundTrayApp& appCopy, int screenX, int screenY) {
    if (!m_contextMenu || !m_visible || m_contextMenu->IsVisible()) return;
    const auto notify = TrayBridge::RefreshSignal(m_hwnd, kMsgTrayAsyncRefreshed, 1, m_trayLifetime);
    std::vector<ContextMenuItem> items;
    items.push_back({1, L"打开 " + (appCopy.name.empty() ? L"应用窗口" : appCopy.name), true, false, false, false});
    if (!appCopy.exePath.empty()) {
        items.push_back({2, L"打开程序所在文件夹", true, false, false, false});
    }
    items.push_back(ContextMenuItem::Separator());
    items.push_back({3, L"退出 " + (appCopy.name.empty() ? L"此应用" : appCopy.name), true, false, true, false});

    m_contextMenu->Show(
        screenX, screenY, items, m_theme, m_dpiScale,
        [appCopy, notify, live = m_trayLifetime](int cmdId) {
            if (!live->load()) return;
            if (cmdId == 1) {
                TrayBridge::ActivateOrLaunchBackgroundApp(appCopy);
            } else if (cmdId == 2 && !appCopy.exePath.empty()) {
                Launcher::OpenFileLocation(appCopy.exePath);
            } else if (cmdId == 3) {
                TrayBridge::QuitBackgroundApp(appCopy, notify);
            }
        },
        ContextMenuSource::Dock);
}

void DockTrayPopupWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(22.0f * s);
    const bool tbHidden = m_callbacks.isNativeTaskbarHidden && m_callbacks.isNativeTaskbarHidden();
    const bool collapsed = m_callbacks.isTrayCollapsed && m_callbacks.isTrayCollapsed();
    const D2D1_COLOR_F accentCol = D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f);
    const D2D1_COLOR_F dangerCol = D2D1::ColorF(1.0f, 0.27f, 0.23f, 0.94f);

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        // iOS 26 液态玻璃外壳（曲面高光 + 对角菲涅耳折射边，彻底告别生硬黑线框！）
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, accentB, whiteB, dotB, scrollB, dangerSubB;
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.64f;
        if (FAILED(ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put())) || !textB ||
            FAILED(ctx->CreateSolidColorBrush(sc, subB.put())) || !subB ||
            FAILED(ctx->CreateSolidColorBrush(accentCol, accentB.put())) || !accentB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put())) || !whiteB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.95f),
                                              dotB.put())) ||
            !dotB ||
            FAILED(ctx->CreateSolidColorBrush(
                m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.34f) : D2D1::ColorF(0, 0, 0, 0.24f), scrollB.put())) ||
            !scrollB ||
            FAILED(ctx->CreateSolidColorBrush(
                m_theme.dark ? D2D1::ColorF(1.0f, 0.45f, 0.42f, 0.78f) : D2D1::ColorF(0.86f, 0.22f, 0.20f, 0.72f),
                dangerSubB.put())) ||
            !dangerSubB) {
            return;
        }

        if (m_titleFmt) {
            const std::wstring hdr =
                L"全部后台应用 (" + std::to_wstring(m_bgApps.size()) + L")";
            ctx->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_titleFmt.get(),
                           D2D1::RectF(16.0f * s, 14.0f * s, (kPanelW - 156.0f) * s, 38.0f * s), textB.get());
        }

        // 顶栏收缩/展开按钮
        {
            const D2D1_RECT_F cr = D2D1::RectF(m_rcCollapse.x * s, m_rcCollapse.y * s,
                                               (m_rcCollapse.x + m_rcCollapse.w) * s,
                                               (m_rcCollapse.y + m_rcCollapse.h) * s);
            LiquidGlass::DrawGlassPill(ctx, cr, 9.0f * s, m_hoverCollapse, collapsed, accentCol,
                                       m_theme.dark, s);
            if (m_smallFmt) {
                const wchar_t* lbl = collapsed ? L"展开顶栏" : L"收缩顶栏";
                ctx->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), m_smallFmt.get(), cr,
                               collapsed ? whiteB.get() : textB.get());
            }
        }

        // 刷新按钮
        {
            const D2D1_RECT_F rr = D2D1::RectF(m_rcRefresh.x * s, m_rcRefresh.y * s,
                                               (m_rcRefresh.x + m_rcRefresh.w) * s,
                                               (m_rcRefresh.y + m_rcRefresh.h) * s);
            LiquidGlass::DrawGlassPill(ctx, rr, 9.0f * s, m_hoverRefresh, false, accentCol, m_theme.dark, s);
            if (m_smallFmt) {
                ctx->DrawTextW(L"刷新", 2, m_smallFmt.get(), rr, textB.get());
            }
        }

        // 手动关闭按钮 (×)
        {
            const D2D1_RECT_F xr = D2D1::RectF(m_rcClose.x * s, m_rcClose.y * s,
                                               (m_rcClose.x + m_rcClose.w) * s,
                                               (m_rcClose.y + m_rcClose.h) * s);
            LiquidGlass::DrawGlassPill(ctx, xr, 9.0f * s, m_hoverClose, m_hoverClose, dangerCol, m_theme.dark, s);
            const float xcx = (m_rcClose.x + m_rcClose.w * 0.5f) * s;
            const float xcy = (m_rcClose.y + m_rcClose.h * 0.5f) * s;
            const float xd = 4.0f * s;
            ID2D1Brush* xb = m_hoverClose ? whiteB.get() : textB.get();
            ctx->DrawLine(D2D1::Point2F(xcx - xd, xcy - xd), D2D1::Point2F(xcx + xd, xcy + xd), xb, 1.55f * s);
            ctx->DrawLine(D2D1::Point2F(xcx + xd, xcy - xd), D2D1::Point2F(xcx - xd, xcy + xd), xb, 1.55f * s);
        }

        const auto bmpProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

        if (m_bgApps.empty()) {
            const D2D1_RECT_F emptyRc =
                D2D1::RectF(m_rcListViewport.x * s, m_rcListViewport.y * s,
                            (m_rcListViewport.x + m_rcListViewport.w) * s,
                            (m_rcListViewport.y + m_rcListViewport.h) * s);
            if (m_smallFmt) {
                const wchar_t* msg = L"当前没有检测到驻留系统托盘的第三方后台应用";
                ctx->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_smallFmt.get(), emptyRc, subB.get());
            }
        } else {
            const D2D1_RECT_F clipRc = D2D1::RectF(
                (m_rcListViewport.x - 2.0f) * s, m_rcListViewport.y * s,
                (m_rcListViewport.x + m_rcListViewport.w + 2.0f) * s,
                (m_rcListViewport.y + m_rcListViewport.h) * s);
            ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            for (size_t i = 0; i < m_trayHits.size(); ++i) {
                const auto& hit = m_trayHits[i];
                if (hit.appIndex >= m_bgApps.size()) continue;
                const auto& app = m_bgApps[hit.appIndex];
                const auto& r = hit.cardRc;
                const bool hov = (static_cast<int>(i) == m_hoverTray);
                const bool pinned = m_callbacks.isTrayAppPinned && m_callbacks.isTrayAppPinned(app.pinKey);

                const D2D1_RECT_F dr = D2D1::RectF(r.x * s, r.y * s, (r.x + r.w) * s, (r.y + r.h) * s);
                if (hov && !m_hoverPin && !m_hoverQuit)
                    LiquidGlass::DrawGlassCard(ctx, dr, 10.0f * s, true, m_theme.dark, s);

                // 恢复后台应用原始彩色高清图标！
                const auto& ico = !app.colorIcon.Empty() ? app.colorIcon
                                                         : (m_theme.dark ? app.monoWhiteIcon : app.monoDarkIcon);
                if (!ico.Empty()) {
                    winrt::com_ptr<ID2D1Bitmap1> bmp;
                    if (SUCCEEDED(ctx->CreateBitmap(
                            D2D1::SizeU(static_cast<UINT32>(ico.width), static_cast<UINT32>(ico.height)),
                            ico.bgra.data(), static_cast<UINT32>(ico.width) * 4, bmpProps, bmp.put())) &&
                        bmp) {
                        const float icoSz = 18.0f * s;
                        const float ix = (r.x + 9.0f) * s;
                        const float iy = (r.y + r.h * 0.5f) * s - icoSz * 0.5f;
                        const D2D1_RECT_F dst = D2D1::RectF(ix, iy, ix + icoSz, iy + icoSz);
                        ctx->DrawBitmap(bmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    }
                } else {
                    ctx->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F((r.x + 16.0f) * s, (r.y + r.h * 0.5f) * s), 3.5f * s,
                                      3.5f * s),
                        dotB.get());
                }

                if (m_itemFmt) {
                    const float txtRight = hov ? (hit.quitRc.x - 2.0f) : (hit.pinRc.x - 2.0f);
                    const D2D1_RECT_F txtRc =
                        D2D1::RectF((r.x + 31.0f) * s, r.y * s, txtRight * s, (r.y + r.h) * s);
                    ctx->DrawTextW(app.name.c_str(), static_cast<UINT32>(app.name.size()), m_itemFmt.get(),
                                   txtRc, textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }

                // 悬停或常驻轻显：「× 退出后台应用」按钮（悬停卡片时浮现，悬停在 × 上时亮起珊瑚警示红胶囊）
                if (hov) {
                    const bool quitHov = m_hoverQuit;
                    const D2D1_RECT_F qr = D2D1::RectF(hit.quitRc.x * s, hit.quitRc.y * s,
                                                       (hit.quitRc.x + hit.quitRc.w) * s,
                                                       (hit.quitRc.y + hit.quitRc.h) * s);
                    if (quitHov) LiquidGlass::DrawGlassPill(ctx, qr, 7.0f * s, true, true, dangerCol, m_theme.dark, s);
                    const float qcx = (hit.quitRc.x + hit.quitRc.w * 0.5f) * s;
                    const float qcy = (hit.quitRc.y + hit.quitRc.h * 0.5f) * s;
                    const float d = 3.2f * s;
                    ID2D1Brush* xb = quitHov ? whiteB.get() : dangerSubB.get();
                    ctx->DrawLine(D2D1::Point2F(qcx - d, qcy - d), D2D1::Point2F(qcx + d, qcy + d), xb, 1.45f * s);
                    ctx->DrawLine(D2D1::Point2F(qcx + d, qcy - d), D2D1::Point2F(qcx - d, qcy + d), xb, 1.45f * s);
                }

                // 右侧「固定到顶部菜单栏」图钉按钮
                const bool pinHov = (hov && m_hoverPin);
                const D2D1_RECT_F pr = D2D1::RectF(hit.pinRc.x * s, hit.pinRc.y * s,
                                                   (hit.pinRc.x + hit.pinRc.w) * s,
                                                   (hit.pinRc.y + hit.pinRc.h) * s);
                if (pinned || pinHov) {
                    LiquidGlass::DrawGlassPill(ctx, pr, 7.0f * s, pinHov, pinned, accentCol, m_theme.dark, s);
                }
                const float pcx = (hit.pinRc.x + hit.pinRc.w * 0.5f) * s;
                const float pcy = (hit.pinRc.y + hit.pinRc.h * 0.5f) * s;
                DrawPinVectorGlyph(ctx, pcx, pcy, s, pinned,
                                   pinned ? whiteB.get() : (pinHov ? textB.get() : subB.get()));
            }

            // 滚动条指示器（后台应用超出可视区时自动显示）
            const float maxSc = MaxListScrollDip();
            if (maxSc > 1.0f) {
                const float viewH = m_rcListViewport.h;
                const float thumbH = std::max(26.0f, viewH * (viewH / (viewH + maxSc)));
                const float thumbY =
                    m_rcListViewport.y + (viewH - thumbH) * (m_scrollDip / maxSc);
                const float sx = (m_rcListViewport.x + m_rcListViewport.w - 4.0f) * s;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(sx, thumbY * s, sx + 3.5f * s, (thumbY + thumbH) * s),
                                      1.8f * s, 1.8f * s),
                    scrollB.get());
            }

            ctx->PopAxisAlignedClip();
        }

        if (m_smallFmt) {
            const wchar_t* subHdr = L"左键唤醒应用 · 右键原生菜单 · 点击面板外部或按 Esc 自动收起";
            ctx->DrawTextW(subHdr, static_cast<UINT32>(wcslen(subHdr)), m_smallFmt.get(),
                           D2D1::RectF(14.0f * s, 256.0f * s, (kPanelW - 14.0f) * s, 276.0f * s), subB.get());
        }
        for (size_t i = 0; i < m_tiles.size(); ++i) {
            const auto& t = m_tiles[i];
            const D2D1_RECT_F tr =
                D2D1::RectF(t.rc.x * s, t.rc.y * s, (t.rc.x + t.rc.w) * s, (t.rc.y + t.rc.h) * s);
            LiquidGlass::DrawGlassPill(ctx, tr, 13.0f * s, static_cast<int>(i) == m_hoverTile, false,
                                       accentCol, m_theme.dark, s);
            if (m_centerFmt) {
                ctx->DrawTextW(t.label.c_str(), static_cast<UINT32>(t.label.size()), m_centerFmt.get(), tr,
                               textB.get());
            }
        }

        const D2D1_RECT_F fr = D2D1::RectF(m_rcFooter.x * s, m_rcFooter.y * s,
                                           (m_rcFooter.x + m_rcFooter.w) * s,
                                           (m_rcFooter.y + m_rcFooter.h) * s);
        LiquidGlass::DrawGlassPill(ctx, fr, 12.0f * s, m_hoverFooter, tbHidden, accentCol, m_theme.dark, s);
        if (m_centerFmt) {
            const wchar_t* ftxt = tbHidden ? L"临时显示 Windows 原生任务栏 (Ctrl+Alt+T)"
                                           : L"隐藏 Windows 原生任务栏 (Ctrl+Alt+T)";
            ctx->DrawTextW(ftxt, static_cast<UINT32>(wcslen(ftxt)), m_centerFmt.get(), fr,
                           tbHidden ? whiteB.get() : textB.get());
        }
    });
}

LRESULT CALLBACK DockTrayPopupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockTrayPopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockTrayPopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockTrayPopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

int DockTrayPopupWindow::HitTrayPart(float x, float y, bool right, const BackgroundTrayApp*& app) const {
    app = nullptr;
    if (!right) {
        if (m_rcClose.Contains(x, y)) return 4;
        if (m_rcCollapse.Contains(x, y)) return 5;
        if (m_rcRefresh.Contains(x, y)) return 6;
        if (m_rcFooter.Contains(x, y)) return 7;
    }
    if (m_rcListViewport.Contains(x, y)) {
        for (const auto& hit : m_trayHits) {
            if (!hit.cardRc.Contains(x, y) || hit.appIndex >= m_bgApps.size()) continue;
            app = &m_bgApps[hit.appIndex];
            if (right) return 1;
            return hit.pinRc.Contains(x, y) ? 2 : hit.quitRc.Contains(x, y) ? 3 : 1;
        }
    }
    if (!right)
        for (const auto& tile : m_tiles) if (tile.rc.Contains(x, y)) return 100 + tile.id;
    return 0;
}

LRESULT DockTrayPopupWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ACTIVATE: {
            // Item 7：点击托盘面板外部区域或切换到其它应用窗口时立即自动关闭；
            // 若刚刚呼出应用右键菜单（原生 #32768 或自绘 ContextMenu 正在展示），则暂缓失焦关闭直至用户点击外部。
            if (LOWORD(wParam) == WA_INACTIVE && m_visible) {
                const ULONGLONG now = GetTickCount64();
                if ((now - m_openedTickMs) < 120) return 0;
                if (m_trayMenuRequest.Pending() || (m_contextMenu && m_contextMenu->IsVisible())) return 0;
                {
                    HWND menuHwnd = FindWindowW(L"#32768", nullptr);
                    if (menuHwnd && IsWindowVisible(menuHwnd)) return 0;
                }
                if (m_lastContextMenuTickMs != 0 && (now - m_lastContextMenuTickMs) < 1900) return 0;
                Hide();
            }
            return 0;
        }

        case WM_NCDESTROY:
            m_trayLifetime->store(false);
            CancelTrayMenuRequest();
            m_trayPress.Cancel();
            break;
        case WM_SHOWWINDOW:
            if (!wParam) {
                CancelTrayMenuRequest();
                ++m_trayPressEpoch;
                m_trayPress.Cancel();
            }
            break;
        case WM_DPICHANGED: {
            CancelTrayMenuRequest();
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            const float newDpiScale = std::max(1.0f, static_cast<float>(HIWORD(wParam)) / 96.0f);
            if (std::fabs(newDpiScale - m_dpiScale) > 0.01f) {
                m_dpiScale = newDpiScale;
                if (m_visible) {
                    m_glass.ConfigureCard(kPanelW, kPanelH, kShadowPad, 22.0f, m_dpiScale, m_theme, 30.0f,
                                          m_theme.dark ? 0.36f : 0.48f);
                    m_titleFmt = m_glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                          DWRITE_TEXT_ALIGNMENT_LEADING, true);
                    m_itemFmt = m_glass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_MEDIUM,
                                                         DWRITE_TEXT_ALIGNMENT_LEADING, true);
                    m_centerFmt = m_glass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_MEDIUM,
                                                           DWRITE_TEXT_ALIGNMENT_CENTER, true);
                    m_smallFmt = m_glass.CreateTextFormat(10.6f, DWRITE_FONT_WEIGHT_MEDIUM,
                                                          DWRITE_TEXT_ALIGNMENT_CENTER, true);
                    Redraw();
                    if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                        m_targetLeftPx = suggested->left;
                        m_targetTopPx = suggested->top;
                        SetWindowPos(hwnd, HWND_TOPMOST, m_targetLeftPx, m_targetTopPx, m_glass.WindowWidthPx(),
                                     m_glass.WindowHeightPx(), SWP_NOACTIVATE);
                    }
                }
            }
            return 0;
        }

        case kMsgTrayAsyncRefreshed: {
            if (wParam == 1 && m_callbacks.onBgAppQuit) {
                m_callbacks.onBgAppQuit();
            }
            if (!m_visible) return 0;
            auto fresh = TrayBridge::GetCachedBackgroundApps();
            std::stable_sort(fresh.begin(), fresh.end(),
                             [this](const BackgroundTrayApp& a, const BackgroundTrayApp& b) {
                                 const bool pa = m_callbacks.isTrayAppPinned && m_callbacks.isTrayAppPinned(a.pinKey);
                                 const bool pb = m_callbacks.isTrayAppPinned && m_callbacks.isTrayAppPinned(b.pinKey);
                                 if (pa != pb) return pa;
                                 return a.name < b.name;
                             });
            m_bgApps = std::move(fresh);
            m_trayMenuRequest.ObserveRows(m_bgApps);
            RebuildVisibleTrayRects();
            Redraw();
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerNativeTrayMenu) {
                BackgroundTrayApp app;
                int x = 0, y = 0;
                const auto result = m_trayMenuRequest.Poll(m_bgApps, app, x, y);
                if (result == TrayBridge::NativeMenuRequest::Result::Waiting) return 0;
                KillTimer(hwnd, kTimerNativeTrayMenu);
                const bool exitRequested = std::exchange(m_exitViaTrayMenu, false);
                if (result == TrayBridge::NativeMenuRequest::Result::Fallback) {
                    if (exitRequested) TrayBridge::QuitBackgroundApp(app,
                        TrayBridge::RefreshSignal(m_hwnd, kMsgTrayAsyncRefreshed, 1, m_trayLifetime));
                    else ShowTrayFallback(app, x, y);
                }
                return 0;
            }
            if (wParam == kTimerTrayClick) {
                if (m_trayPress.armed && GetCapture() == hwnd) return 0;
                BackgroundTrayApp app;
                if (!m_visible) m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
                else if (m_trayClicks.Poll(m_hwnd, kTimerTrayClick, m_bgApps, app)) {
                    Hide();
                    app.origin = BackgroundTrayApp::Origin::Drawer;
                    TrayBridge::ActivateOrLaunchBackgroundApp(app, nullptr, TrayBridge::TrayGesture::Single);
                }
                return 0;
            }
            if (wParam == kTimerTrayAnim) {
                StepPopAnim();
            } else if (wParam == kTimerTrayOutsideGuard) {
                if (!m_visible) {
                    KillTimer(hwnd, kTimerTrayOutsideGuard);
                    return 0;
                }
                const bool downNow = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                     ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                                     ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                const bool pressedEdge = (downNow && !m_outsideGuardPrevDown);
                m_outsideGuardPrevDown = downNow;
                if (pressedEdge && (GetTickCount64() - m_openedTickMs) >= 100) {
                    if (m_contextMenu && m_contextMenu->IsVisible()) return 0;
                    {
                        HWND menuHwnd = FindWindowW(L"#32768", nullptr);
                        if (menuHwnd && IsWindowVisible(menuHwnd)) return 0;
                    }
                    POINT pt{};
                    RECT wr{};
                    if (GetCursorPos(&pt) && GetWindowRect(hwnd, &wr)) {
                        const int padPx = static_cast<int>(m_glass.ShadowPadPx());
                        RECT cardScreenRc{wr.left + padPx, wr.top + padPx, wr.right - padPx, wr.bottom - padPx};
                        if (!PtInRect(&cardScreenRc, pt)) {
                            // 若处于右键自定义弹窗保护窗口内，检查鼠标点中的窗口是否属于第三方托盘弹窗
                            if (m_lastContextMenuTickMs != 0 &&
                                (GetTickCount64() - m_lastContextMenuTickMs) < 3500) {
                                HWND hitWnd = WindowFromPoint(pt);
                                if (hitWnd) {
                                    HWND hitRoot = GetAncestor(hitWnd, GA_ROOT);
                                    if (!hitRoot) hitRoot = hitWnd;
                                    const LONG_PTR style = GetWindowLongPtrW(hitRoot, GWL_STYLE);
                                    const LONG_PTR exStyle = GetWindowLongPtrW(hitRoot, GWL_EXSTYLE);
                                    if ((style & WS_POPUP) != 0 && (exStyle & WS_EX_TOPMOST) != 0 &&
                                        hitRoot != hwnd) {
                                        m_lastContextMenuTickMs = 0;
                                        return 0;
                                    }
                                }
                            }
                            Hide();
                        }
                    }
                }
            }
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;

        case WM_MOUSEWHEEL: {
            const float maxSc = MaxListScrollDip();
            if (maxSc > 1.0f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                m_scrollDip = mathx::Clamp(m_scrollDip - (delta > 0 ? 38.0f : -38.0f), 0.0f, maxSc);
                RebuildVisibleTrayRects();
                POINT cp{};
                if (GetCursorPos(&cp) && ScreenToClient(hwnd, &cp)) {
                    const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
                    const float lx = static_cast<float>(cp.x) / m_dpiScale - padDip;
                    const float ly = static_cast<float>(cp.y) / m_dpiScale - padDip;
                    m_hoverTray = -1;
                    m_hoverPin = false;
                    m_hoverQuit = false;
                    if (m_rcListViewport.Contains(lx, ly)) {
                        for (size_t i = 0; i < m_trayHits.size(); ++i) {
                            if (m_trayHits[i].cardRc.Contains(lx, ly)) {
                                m_hoverTray = static_cast<int>(i);
                                m_hoverPin = m_trayHits[i].pinRc.Contains(lx, ly);
                                m_hoverQuit = !m_hoverPin && m_trayHits[i].quitRc.Contains(lx, ly);
                                break;
                            }
                        }
                    }
                }
                Redraw();
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            int ht = -1, hq = -1;
            bool hp = false;
            bool hx = false;
            if (m_rcListViewport.Contains(lx, ly)) {
                for (size_t i = 0; i < m_trayHits.size(); ++i) {
                    if (m_trayHits[i].cardRc.Contains(lx, ly)) {
                        ht = static_cast<int>(i);
                        hp = m_trayHits[i].pinRc.Contains(lx, ly);
                        hx = !hp && m_trayHits[i].quitRc.Contains(lx, ly);
                        break;
                    }
                }
            }
            for (size_t i = 0; i < m_tiles.size(); ++i) {
                if (m_tiles[i].rc.Contains(lx, ly)) {
                    hq = static_cast<int>(i);
                    break;
                }
            }
            const bool hc = m_rcCollapse.Contains(lx, ly);
            const bool hr = m_rcRefresh.Contains(lx, ly);
            const bool hcl = m_rcClose.Contains(lx, ly);
            const bool hf = m_rcFooter.Contains(lx, ly);
            if (ht != m_hoverTray || hp != m_hoverPin || hx != m_hoverQuit || hq != m_hoverTile ||
                hc != m_hoverCollapse || hr != m_hoverRefresh || hcl != m_hoverClose || hf != m_hoverFooter) {
                m_hoverTray = ht;
                m_hoverPin = hp;
                m_hoverQuit = hx;
                m_hoverTile = hq;
                m_hoverCollapse = hc;
                m_hoverRefresh = hr;
                m_hoverClose = hcl;
                m_hoverFooter = hf;
                Redraw();
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            if (msg == WM_LBUTTONDOWN) m_trayClicks.CaptureDown();
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            if (!m_visible) return 0;
            const float pad = m_glass.ShadowPadPx() / m_dpiScale;
            const float x = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - pad;
            const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - pad;
            const bool right = msg == WM_RBUTTONDOWN;
            const BackgroundTrayApp* app = nullptr;
            const int part = HitTrayPart(x, y, right, app);
            if ((!right && part != 3) || !app || !m_trayMenuRequest.ForSameTarget(*app)) {
                m_trayMenuRequest.Cancel();
                m_exitViaTrayMenu = false;
                KillTimer(m_hwnd, kTimerNativeTrayMenu);
            }
            if (right || part != 1) m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
            m_trayPress.Bind(right, part, app);
            if (m_trayPress.armed) {
                const auto epoch = m_trayPressEpoch;
                SetCapture(hwnd);
                if (epoch != m_trayPressEpoch) return 0;
                if (GetCapture() != hwnd) m_trayPress.Cancel();
                else if (!right && part == 1 && m_visible) {
                    const BackgroundTrayApp* current = nullptr;
                    if (HitTrayPart(x, y, false, current) == 1)
                        m_trayClicks.ObserveDown(hwnd, kTimerTrayClick, m_trayPress, current);
                }
            }
            return 0;
        }

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            if (msg == WM_CAPTURECHANGED && m_releasingTrayCapture) return 0;
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            CancelTrayMenuRequest();
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        case WM_RBUTTONUP:
        case WM_LBUTTONUP: {
            const auto press = std::exchange(m_trayPress, {});
            const auto epoch = m_trayPressEpoch;
            if (GetCapture() != hwnd) return 0;
            m_releasingTrayCapture = true;
            ReleaseCapture();
            m_releasingTrayCapture = false;
            if (epoch != m_trayPressEpoch || !m_visible) return 0;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const bool right = msg == WM_RBUTTONUP;
            const BackgroundTrayApp* chosenApp = nullptr;
            const int part = HitTrayPart(lx, ly, right, chosenApp);
            if (!press.Matches(right, part, chosenApp)) return 0;
            if (right) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (chosenApp && ClientToScreen(hwnd, &pt)) ShowAppContextMenu(*chosenApp, pt.x, pt.y);
                return 0;
            }

            if (m_rcClose.Contains(lx, ly)) {
                Hide();
                return 0;
            }
            if (m_rcCollapse.Contains(lx, ly)) {
                if (m_callbacks.onToggleTrayCollapsed) m_callbacks.onToggleTrayCollapsed();
                Redraw();
                return 0;
            }
            if (m_rcRefresh.Contains(lx, ly)) {
                RefreshIcons(false);
                Redraw();
                return 0;
            }
            if (m_rcFooter.Contains(lx, ly)) {
                if (m_callbacks.onToggleNativeTaskbar) m_callbacks.onToggleNativeTaskbar();
                Redraw();
                return 0;
            }
            if (m_rcListViewport.Contains(lx, ly)) {
                for (const auto& hit : m_trayHits) {
                    if (!hit.cardRc.Contains(lx, ly) || hit.appIndex >= m_bgApps.size()) continue;
                    BackgroundTrayApp chosen = m_bgApps[hit.appIndex];
                    chosen.origin = BackgroundTrayApp::Origin::Drawer;
                    if (hit.pinRc.Contains(lx, ly)) {
                        if (m_callbacks.onTogglePinTrayApp) m_callbacks.onTogglePinTrayApp(chosen.pinKey);
                        RefreshIcons(true);
                        Redraw();
                        return 0;
                    }
                    if (hit.quitRc.Contains(lx, ly)) {
                        // TB-03：抽屉红「×」直接触发安全退出流程（已含文档软件保护与关闭到托盘 1s 宽限判定）
                        TrayBridge::QuitBackgroundApp(chosen,
                            TrayBridge::RefreshSignal(m_hwnd, kMsgTrayAsyncRefreshed, 1, m_trayLifetime));
                        return 0;
                    }
                    // Item 7：唤醒后台应用后自动收起托盘抽屉，避免遮挡刚唤出的应用主窗
                    const auto tap = m_trayClicks.Press(m_hwnd, kTimerTrayClick, chosen,
                        {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
                    if (tap == TrayBridge::TrayClicks::Result::Pending ||
                        tap == TrayBridge::TrayClicks::Result::Ignore) return 0;
                    chosen.trayInputAt = m_trayClicks.InputAt();
                    Hide();
                    TrayBridge::ActivateOrLaunchBackgroundApp(chosen, nullptr,
                        tap == TrayBridge::TrayClicks::Result::Double
                            ? TrayBridge::TrayGesture::Double : TrayBridge::TrayGesture::Single);
                    return 0;
                }
            }
            for (const auto& t : m_tiles) {
                if (t.rc.Contains(lx, ly)) {
                    switch (t.id) {
                        case 1:
                            Hide();
                            if (m_callbacks.onOpenWifiPanel) m_callbacks.onOpenWifiPanel();
                            break;
                        case 2:
                            Hide();
                            if (m_callbacks.onOpenBluetoothPanel) m_callbacks.onOpenBluetoothPanel();
                            break;
                        case 3:
                            Hide();
                            if (m_callbacks.onOpenControlCenter) m_callbacks.onOpenControlCenter();
                            break;
                        case 4:
                            Hide();
                            if (m_callbacks.onOpenNotificationCenter) m_callbacks.onOpenNotificationCenter();
                            break;
                        case 5:
                            Launcher::Launch(L"%WINDIR%\\System32\\Taskmgr.exe");
                            break;
                        case 6:
                            Launcher::Launch(L"ms-settings:");
                            break;
                    }
                    return 0;
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
