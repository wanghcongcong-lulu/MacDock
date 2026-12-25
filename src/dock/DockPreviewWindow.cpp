#include "pch.h"

#include "core/MathUtil.h"
#include "dock/DockPreviewWindow.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kPreviewClass[] = L"MacDockPreviewWindow";
constexpr float kShadowPad = 12.0f;
constexpr float kCardPad = 10.0f;
constexpr float kCardGap = 10.0f;
constexpr float kCardW = 212.0f;
constexpr float kCardH = 156.0f;
constexpr float kHeaderH = 26.0f;
constexpr float kCloseRadius = 6.5f;
constexpr UINT_PTR kThumbRetry = 1;
constexpr unsigned kMaxThumbRetries = 8;

}  // namespace

DockPreviewWindow::~DockPreviewWindow() {
    UnregisterThumbnails();
    if (m_hwnd) DestroyWindow(m_hwnd);
}

void DockPreviewWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                   Callbacks callbacks) {
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DockPreviewWindow::WndProc;
    wc.lpszClassName = kPreviewClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                             kPreviewClass, L"MacDockPreview", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr,
                             hInst, this);
    if (!m_hwnd) winrt::throw_last_error();

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    // targetTopmost = false：使 DwmRegisterThumbnail 活体缩略图直接叠加绘制在毛玻璃底板之上！
    m_glass.Attach(m_hwnd, host, gfx, false);
}

void DockPreviewWindow::UnregisterThumbnails() {
    if (m_hwnd && m_thumbRetries) KillTimer(m_hwnd, kThumbRetry);
    m_thumbRetries = 0;
    for (auto& c : m_cards) {
        if (c.thumb) {
            DwmUnregisterThumbnail(c.thumb);
            c.thumb = nullptr;
        }
    }
    m_cards.clear();
}

bool DockPreviewWindow::MatchesWindows(const std::vector<TrackedWindow>& windows, float dpiScale) const {
    if (!m_visible || m_dpiScale != std::max(1.0f, dpiScale) || m_cards.size() != std::min<size_t>(5, windows.size())) {
        return false;
    }
    for (size_t i = 0; i < m_cards.size(); ++i) {
        const auto& bound = m_cards[i].win;
        const auto& candidate = windows[i];
        const bool sameContent = (!bound.contentWindow && !candidate.contentWindow) ||
                                 activation_policy::Same(bound.contentWindow, candidate.contentWindow);
        if (bound.hwnd != candidate.hwnd || bound.pid != candidate.pid || !sameContent ||
            !activation_policy::Same(bound.host, candidate.host)) return false;
    }
    return true;
}

void DockPreviewWindow::Show(const std::wstring& appName, const std::vector<TrackedWindow>& windows,
                             int anchorScreenX, int anchorScreenY, const Theme& theme, float dpiScale, int sideMode,
                             HMONITOR owner) {
    if (!m_hwnd || windows.empty()) {
        Hide();
        return;
    }

    const uint64_t request = ++m_placement;
    CancelPress();
    if (request != m_placement) return;
    UnregisterThumbnails();
    m_pointerOver = false;
    m_appName = appName;
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_hoverCard = -1;
    m_hoverClose = false;

    const POINT anchor{anchorScreenX, anchorScreenY};
    const HMONITOR mon = owner ? owner : MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi) || IsRectEmpty(&mi.rcMonitor)) {
        Hide();
        return;
    }

    const size_t count = std::min<size_t>(windows.size(), 5);
    const float effCardW = dock_display::PreviewCardWidth(mi.rcMonitor.right - mi.rcMonitor.left, m_dpiScale,
                                                         static_cast<int>(count), kCardPad, kCardGap, kCardW);
    const float panelW = kCardPad * 2.0f + static_cast<float>(count) * effCardW +
                         static_cast<float>(count > 1 ? count - 1 : 0) * kCardGap;
    const float panelH = kCardPad * 2.0f + kCardH;

    m_glass.ConfigureCard(panelW, panelH, kShadowPad, 22.0f, m_dpiScale, m_theme, 34.0f,
                          m_theme.dark ? 0.42f : 0.56f);
    m_titleFmt = m_glass.CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);

    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(m_glass.ShadowPadPx());

    const POINT origin = dock_display::PreviewOrigin(
        mi.rcMonitor, anchor, static_cast<LONG>(m_glass.CardWidthPx()), static_cast<LONG>(m_glass.CardHeightPx()),
        padPx, m_dpiScale, sideMode);

    // 先构建卡片列表并完成首帧绘制，再 SWP_SHOWWINDOW 显示窗口，彻底杜绝首帧闪白框！
    m_cards.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        CardSlot slot;
        slot.win = windows[i];
        slot.xDip = kCardPad + static_cast<float>(i) * (effCardW + kCardGap);
        slot.yDip = kCardPad;
        slot.wDip = effCardW;
        slot.hDip = kCardH;
        slot.closeCxDip = slot.xDip + slot.wDip - 12.0f;
        slot.closeCyDip = slot.yDip + kHeaderH * 0.5f;
        m_cards.push_back(std::move(slot));
    }
    Redraw();

    // LOCAL-317: display changes, a nested dismissal or a newer placement
    // can arrive while rendering or in synchronous window-position messages.
    const auto sameScreen = [&] {
        MONITORINFO current{sizeof(current)};
        return GetMonitorInfoW(mon, &current) && EqualRect(&current.rcMonitor, &mi.rcMonitor);
    };
    const bool moved = request == m_placement && sameScreen() &&
                       SetWindowPos(m_hwnd, HWND_TOPMOST, origin.x, origin.y, winW, winH,
                                    SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (!moved || request != m_placement || !sameScreen()) {
        if (request == m_placement && m_visible) {
            Hide();
        } else if (!m_visible) {
            // A first placement does not own m_visible yet. Never dismantle a newer Show.
            if (moved) ShowWindow(m_hwnd, SW_HIDE);
            if (!m_visible) {
                UnregisterThumbnails();
                m_glass.ReleaseSurfaces();
            }
        }
        return;
    }
    m_visible = true;

    m_thumbRetries = kMaxThumbRetries;
    RefreshThumbnails();
}

void DockPreviewWindow::RefreshThumbnails() {
    bool pending = false;
    for (auto& slot : m_cards) {
        if (slot.ready) continue;
        // UWP content can belong to a different PID than its top-level host.
        if (!slot.win.IsCurrent()) {
            if (slot.thumb) DwmUnregisterThumbnail(slot.thumb);
            slot.thumb = nullptr;
            // The content child may be temporarily absent during restore.
            if (slot.win.pid != slot.win.host.pid) pending = true;
            continue;
        }
        if (!slot.thumb) {
            HTHUMBNAIL handle = nullptr;
            if (FAILED(DwmRegisterThumbnail(m_hwnd, slot.win.hwnd, &handle)) || !handle) {
                pending = true;
                continue;
            }
            slot.thumb = handle;
        }
        const float pad = m_glass.ShadowPadPx();
        const RECT area{std::lround(pad + (slot.xDip + 6.0f) * m_dpiScale),
                        std::lround(pad + (slot.yDip + kHeaderH + 2.0f) * m_dpiScale),
                        std::lround(pad + (slot.xDip + slot.wDip - 6.0f) * m_dpiScale),
                        std::lround(pad + (slot.yDip + slot.hDip - 6.0f) * m_dpiScale)};
        SIZE source{};
        DWM_THUMBNAIL_PROPERTIES props{};
        if (FAILED(DwmQueryThumbnailSourceSize(slot.thumb, &source)) ||
            !dock_display::FitThumbnail(source, area, props.rcDestination)) {
            // #502: a transient 1 x N source must never become a visible strip.
            pending = true;
            continue;
        }
        props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                        DWM_TNP_SOURCECLIENTAREAONLY;
        props.fVisible = TRUE;
        props.opacity = 255;
        props.fSourceClientAreaOnly = FALSE;
        slot.ready = SUCCEEDED(DwmUpdateThumbnailProperties(slot.thumb, &props));
        if (!slot.ready) pending = true;
    }
    // Only unready cards are retried, asynchronously, with no re-show of the shared window.
    if (pending && m_thumbRetries > 1 && SetTimer(m_hwnd, kThumbRetry, 80, nullptr)) {
        --m_thumbRetries;
    } else {
        if (m_thumbRetries != kMaxThumbRetries) KillTimer(m_hwnd, kThumbRetry);
        m_thumbRetries = 0;
    }
}

void DockPreviewWindow::CancelPress() {
    m_press = {};
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
}

void DockPreviewWindow::Hide() {
    const uint64_t request = ++m_placement;
    CancelPress();
    if (!m_visible || request != m_placement) return;
    m_visible = false;
    m_pointerOver = false;
    m_hoverCard = -1;
    m_hoverClose = false;
    UnregisterThumbnails();
    ShowWindow(m_hwnd, SW_HIDE);
    if (!m_visible) m_glass.ReleaseSurfaces();
}

void DockPreviewWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(22.0f * s);
    const bool dark = m_theme.dark;

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        auto makeBrush = [&](D2D1_COLOR_F col) {
            winrt::com_ptr<ID2D1SolidColorBrush> br;
            if (FAILED(ctx->CreateSolidColorBrush(col, br.put()))) {
                br = nullptr;
            }
            return br;
        };

        auto thumbWellBr = makeBrush(dark ? D2D1::ColorF(0, 0, 0, 0.24f) : D2D1::ColorF(0, 0, 0, 0.07f));
        auto activeDotBr = makeBrush(D2D1::ColorF(0.20f, 0.78f, 0.35f, 0.95f));
        auto textBr = makeBrush(m_theme.tooltipText.ToD2D());
        auto closeRed = makeBrush(D2D1::ColorF(1.0f, 95 / 255.0f, 87 / 255.0f, 1.0f));
        auto closeMuted = makeBrush(dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.12f));
        auto whiteBr = makeBrush(D2D1::ColorF(1, 1, 1, 0.96f));
        if (!thumbWellBr || !activeDotBr || !textBr ||
            !closeRed || !closeMuted || !whiteBr) {
            return;
        }

        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, dark, s);
        // Text and the DWM well share the same physical-pixel grid. Scale only once.
        const auto pixelRect = [s](float x, float y, float right, float bottom) {
            return D2D1::RectF(std::round(x * s), std::round(y * s),
                               std::round(right * s), std::round(bottom * s));
        };

        for (size_t i = 0; i < m_cards.size(); ++i) {
            const auto& c = m_cards[i];
            const bool hovered = (static_cast<int>(i) == m_hoverCard);
            if (hovered) {
                // Keep the thumbnail open to the shared surface. Highlight only its title.
                const auto title = pixelRect(c.xDip, c.yDip, c.xDip + c.wDip, c.yDip + kHeaderH);
                LiquidGlass::DrawGlassCard(ctx, title, 9.0f * s, true, dark, s);
            }

            // 缩略图凹槽底衬（强化窗口边界清晰度，贴近 macOS Mission Control 质感）
            const D2D1_ROUNDED_RECT thumbWell = D2D1::RoundedRect(
                pixelRect(c.xDip + 5.0f, c.yDip + kHeaderH + 1.0f, c.xDip + c.wDip - 5.0f,
                          c.yDip + c.hDip - 6.0f),
                7.0f * s, 7.0f * s);
            ctx->FillRoundedRectangle(thumbWell, thumbWellBr.get());

            float titleLeftDip = c.xDip + 9.0f;
            if (c.win.foreground) {
                const float dotCx = (c.xDip + 11.5f) * s;
                const float dotCy = (c.yDip + kHeaderH * 0.5f) * s;
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 2.7f * s, 2.7f * s), activeDotBr.get());
                titleLeftDip = c.xDip + 18.0f;
            }

            const auto titleRect = pixelRect(titleLeftDip, c.yDip, c.xDip + c.wDip - 24.0f, c.yDip + kHeaderH);
            if (m_titleFmt && titleRect.right > titleRect.left) {
                const std::wstring& label = c.win.title.empty() ? m_appName : c.win.title;
                ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_titleFmt.get(),
                               titleRect, textBr.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            // 右上角 macOS 风格圆润关闭微钮
            const bool closeHot = hovered && m_hoverClose;
            const float cx = c.closeCxDip * s;
            const float cy = c.closeCyDip * s;
            const float crPx = kCloseRadius * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), crPx, crPx),
                             closeHot ? closeRed.get() : closeMuted.get());
            if (hovered) {
                const float d = 2.5f * s;
                ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), whiteBr.get(),
                              1.25f * s);
                ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), whiteBr.get(),
                              1.25f * s);
            }
        }
    });
}

int DockPreviewWindow::HitTestCard(float localDipX, float localDipY, bool& outHitClose) const {
    outHitClose = false;
    for (size_t i = 0; i < m_cards.size(); ++i) {
        const auto& c = m_cards[i];
        if (localDipX >= c.xDip && localDipX < c.xDip + c.wDip && localDipY >= c.yDip &&
            localDipY < c.yDip + c.hDip) {
            const float dx = localDipX - c.closeCxDip;
            const float dy = localDipY - c.closeCyDip;
            const float closeHitR = kCloseRadius + 5.0f;
            outHitClose = (dx * dx + dy * dy <= closeHitR * closeHitR);
            return static_cast<int>(i);
        }
    }
    return -1;
}

LRESULT CALLBACK DockPreviewWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockPreviewWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockPreviewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockPreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockPreviewWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const float padDip = (m_dpiScale > 0.0f) ? (m_glass.ShadowPadPx() / m_dpiScale) : kShadowPad;
    switch (msg) {
        case WM_TIMER:
            if (wParam == kThumbRetry) {
                if (m_visible && m_thumbRetries) RefreshThumbnails();
                return 0;
            }
            break;
        case WM_NCHITTEST: {
            // 透明阴影外扩带彻底穿透鼠标，严禁覆盖 Dock 图标顶部边缘吞掉点击！
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!m_visible || !ScreenToClient(hwnd, &pt)) return HTTRANSPARENT;
            const int padPx = static_cast<int>(std::lround(m_glass.ShadowPadPx()));
            const int cardR = padPx + static_cast<int>(std::lround(m_glass.CardWidthPx()));
            const int cardB = padPx + static_cast<int>(std::lround(m_glass.CardHeightPx()));
            if (pt.x < padPx || pt.x >= cardR || pt.y < padPx || pt.y >= cardB) {
                return HTTRANSPARENT;
            }
            return HTCLIENT;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_MOUSEMOVE: {
            if (!m_visible) return 0;
            if (!m_pointerOver && GetCapture() != hwnd) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                m_pointerOver = TrackMouseEvent(&tme) != FALSE;
            }
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            bool hitClose = false;
            const int hit = HitTestCard(lx, ly, hitClose);
            if (hit != m_hoverCard || hitClose != m_hoverClose) {
                m_hoverCard = hit;
                m_hoverClose = hitClose;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            m_pointerOver = false;  // The TME_LEAVE registration is consumed, even with capture.
            if (!m_visible || GetCapture() == hwnd) return 0;
            if (m_hoverCard != -1 || m_hoverClose) {
                m_hoverCard = -1;
                m_hoverClose = false;
                if (m_visible) Redraw();
            }
            if (m_callbacks.onPointerLeave) m_callbacks.onPointerLeave();
            return 0;

        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            const uint64_t placement = m_placement;
            CancelPress();
            if (!m_visible || placement != m_placement) return 0;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            bool hitClose = false;
            const int hit = HitTestCard(lx, ly, hitClose);
            if (hit < 0 || static_cast<size_t>(hit) >= m_cards.size()) return 0;
            const auto& window = m_cards[hit].win;
            if (!window.IsCurrent()) return 0;
            m_press = {hit, window.hwnd, window.pid, msg == WM_MBUTTONDOWN, hitClose, window.host};
            SetCapture(hwnd);
            return 0;
        }

        case WM_CANCELMODE:
            CancelPress();
            return 0;
        case WM_CAPTURECHANGED:
            m_press = {};
            return 0;

        case WM_MBUTTONUP:
        case WM_LBUTTONUP: {
            // LOCAL-301: a stale UP must not close or activate a card rebound to another app.
            const uint64_t placement = m_placement;
            const auto press = m_press;
            CancelPress();
            if (!m_visible || placement != m_placement || press.index < 0) return 0;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            bool hitClose = false;
            const int hit = HitTestCard(lx, ly, hitClose);
            if (hit < 0 || static_cast<size_t>(hit) >= m_cards.size()) return 0;
            const auto window = m_cards[hit].win;
            if (!activation_policy::Same(press.host, window.host) || !window.IsCurrent()) return 0;
            const auto action = press.Release(hit, window.hwnd, window.pid, msg == WM_MBUTTONUP, hitClose);
            if (action == dock_display::PreviewAction::None) return 0;
            const auto dispatch = action == dock_display::PreviewAction::Close
                                      ? m_callbacks.onCloseWindow : m_callbacks.onActivateWindow;
            Hide();  // releases DWM registrations and may re-enter other window handlers
            if (dispatch && !m_visible && window.IsCurrent()) dispatch(window.hwnd);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
