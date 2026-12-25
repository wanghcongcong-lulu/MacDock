#include "pch.h"

#include "core/MathUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "stage/StageSwitcherOverlay.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kSwitcherClass[] = L"MacDockStageSwitcher";
constexpr UINT_PTR kTimerSwitcherAltGuard = 812;
constexpr float kShadowPad = 18.0f;
constexpr float kCardW = 192.0f;
constexpr float kCardH = 146.0f;
constexpr float kGap = 14.0f;
constexpr size_t kMaxSwitcherApps = 20;

}  // namespace

StageSwitcherOverlay::~StageSwitcherOverlay() {
    UnregisterThumbnails();
    if (m_hwnd) DestroyWindow(m_hwnd);
}

void StageSwitcherOverlay::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                      CommitCallback onCommit) {
    m_onCommit = std::move(onCommit);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &StageSwitcherOverlay::WndProc;
    wc.lpszClassName = kSwitcherClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kSwitcherClass, L"MacDockStageSwitcher", WS_POPUP, 0, 0, 680, 260, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    // targetTopmost=false，确保 DwmRegisterThumbnail 实时窗口缩略图可直接叠加渲染在卡片上
    m_glass.Attach(m_hwnd, host, gfx, false);
}

void StageSwitcherOverlay::UnregisterThumbnails() {
    for (auto& c : m_cards) {
        if (c.thumb) {
            DwmUnregisterThumbnail(c.thumb);
            c.thumb = nullptr;
        }
    }
}

void StageSwitcherOverlay::Step(const std::vector<TrackedApp>& apps, bool reverse, HMONITOR monitor,
                                float dpiScale, const Theme& theme) {
    if (!m_hwnd) return;

    if (m_visible && !m_cards.empty()) {
        const int n = static_cast<int>(m_cards.size());
        m_selectedIndex = (m_selectedIndex + (reverse ? n - 1 : 1)) % n;
        Redraw();
        return;
    }

    UnregisterThumbnails();
    m_cards.clear();
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);

    std::vector<TrackedApp> list;
    const HWND curFg = GetForegroundWindow();
    int fgSrcIdx = -1;
    for (size_t i = 0; i < apps.size(); ++i) {
        const auto& a = apps[i];
        if (a.windows.empty()) continue;
        bool hasFg = false;
        for (const auto& w : a.windows) {
            if (w.foreground || (curFg && w.hwnd == curFg)) {
                hasFg = true;
                break;
            }
        }
        if (hasFg) {
            fgSrcIdx = static_cast<int>(i);
            break;
        }
    }

    // Item 6 / 模块4 #2：先置顶前台应用，突破旧 8 应用硬截断（支持最多 20 个运行应用组），
    // 并修正桌面在前台时（fgSrcIdx < 0）默认选中第 0 个而非跳过第 1 个应用！
    if (fgSrcIdx >= 0) {
        list.push_back(apps[static_cast<size_t>(fgSrcIdx)]);
    }
    for (size_t i = 0; i < apps.size() && list.size() < kMaxSwitcherApps; ++i) {
        if (static_cast<int>(i) == fgSrcIdx) continue;
        if (apps[i].windows.empty()) continue;
        list.push_back(apps[i]);
    }
    if (list.empty()) return;

    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi) || mi.rcWork.right <= mi.rcWork.left ||
        mi.rcWork.bottom <= mi.rcWork.top) return;
    const float monWDip = static_cast<float>(mi.rcWork.right - mi.rcWork.left) / m_dpiScale;
    const float monHDip = static_cast<float>(mi.rcWork.bottom - mi.rcWork.top) / m_dpiScale;

    const int maxCols = std::clamp(static_cast<int>((monWDip - 96.0f) / (kCardW + kGap)), 2, 5);
    const int maxRows = std::clamp(static_cast<int>((monHDip - 140.0f) / (kCardH + kGap)), 1, 4);
    const int maxVisibleCards = std::max(2, maxCols * maxRows);
    if (static_cast<int>(list.size()) > maxVisibleCards) {
        list.resize(static_cast<size_t>(maxVisibleCards));
    }
    const int count = static_cast<int>(list.size());
    const int cols = std::min(count, maxCols);
    const int rows = (count + cols - 1) / cols;

    m_panelW = 36.0f + cols * kCardW + (cols - 1) * kGap;
    m_panelH = 88.0f + rows * kCardH + (rows - 1) * kGap;

    m_glass.ConfigureCard(m_panelW, m_panelH, kShadowPad, 20.0f, m_dpiScale, m_theme, 26.0f,
                          m_theme.dark ? 0.68f : 0.78f);
    m_headerFmt =
        m_glass.CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_titleFmt = m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_hintFmt = m_glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true);

    const float padPx = m_glass.ShadowPadPx();
    for (int i = 0; i < count; ++i) {
        const int r = i / cols;
        const int c = i % cols;
        CardSlot slot;
        slot.app = list[i];
        slot.xDip = 18.0f + c * (kCardW + kGap);
        slot.yDip = 44.0f + r * (kCardH + kGap);
        slot.wDip = kCardW;
        slot.hDip = kCardH;

        HWND src = slot.app.PrimaryHwnd();
        if (src && slot.app.windows.front().IsCurrent()) {
            if (SUCCEEDED(DwmRegisterThumbnail(m_hwnd, src, &slot.thumb)) && slot.thumb) {
                SIZE srcSize{};
                DwmQueryThumbnailSourceSize(slot.thumb, &srcSize);
                const float areaX = padPx + (slot.xDip + 8.0f) * m_dpiScale;
                const float areaY = padPx + (slot.yDip + 8.0f) * m_dpiScale;
                const float areaW = (slot.wDip - 16.0f) * m_dpiScale;
                const float areaH = (slot.hDip - 36.0f) * m_dpiScale;
                float dstW = areaW;
                float dstH = areaH;
                if (srcSize.cx > 0 && srcSize.cy > 0) {
                    const float ar = static_cast<float>(srcSize.cx) / static_cast<float>(srcSize.cy);
                    if (areaW / areaH > ar) {
                        dstH = areaH;
                        dstW = areaH * ar;
                    } else {
                        dstW = areaW;
                        dstH = areaW / ar;
                    }
                }
                const float ox = areaX + (areaW - dstW) * 0.5f;
                const float oy = areaY + (areaH - dstH) * 0.5f;
                DWM_THUMBNAIL_PROPERTIES props{};
                props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_VISIBLE |
                                DWM_TNP_SOURCECLIENTAREAONLY;
                props.rcDestination = {static_cast<LONG>(std::lround(ox)), static_cast<LONG>(std::lround(oy)),
                                       static_cast<LONG>(std::lround(ox + dstW)),
                                       static_cast<LONG>(std::lround(oy + dstH))};
                props.opacity = 248;
                props.fVisible = TRUE;
                props.fSourceClientAreaOnly = FALSE;
                DwmUpdateThumbnailProperties(slot.thumb, &props);
            }
        }
        m_cards.push_back(std::move(slot));
    }

    // 有前台应用时默认选中下一个窗口（index 1）；桌面在前台时（fgSrcIdx < 0）直接选中第 1 个应用（index 0）不跳过！
    if (m_cards.size() <= 1) {
        m_selectedIndex = 0;
    } else if (fgSrcIdx < 0) {
        m_selectedIndex = reverse ? (static_cast<int>(m_cards.size()) - 1) : 0;
    } else {
        m_selectedIndex = reverse ? (static_cast<int>(m_cards.size()) - 1) : 1;
    }

    const int left = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - m_glass.WindowWidthPx()) / 2;
    const int top = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - m_glass.WindowHeightPx()) / 2;

    Redraw();
    m_visible = true;
    if (!SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, m_glass.WindowWidthPx(), m_glass.WindowHeightPx(),
                      SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
        Cancel();
        return;
    }
    if (!m_visible) return;
    // 模块4 #2：120ms Alt 松开兜底守卫，防止前台切入高权管理员窗口因 UIPI 收不到 WH_KEYBOARD_LL Alt 抬起导致浮窗永久卡屏！
    if (!ArmAltGuard()) Cancel();
}

bool StageSwitcherOverlay::ArmAltGuard() {
    // Killing a timer does not retract a WM_TIMER already queued on this HWND.
    // Assign a fresh timer identity for the new chooser, not a second guard.
    UINT_PTR id = 0;
    do {
        id = kTimerSwitcherAltGuard + ++m_altGuardSerial;
    } while (!id);
    m_altGuardTimer = id;
    if (SetTimer(m_hwnd, id, 120, nullptr)) return true;
    m_altGuardTimer = 0;
    return false;
}

void StageSwitcherOverlay::Commit() {
    if (!m_visible) return;
    const auto cancelledGeneration = m_switcherGeneration + 1;
    TrackedApp chosen;
    bool hasChosen = false;
    if (m_pressedIndex < 0 && m_selectedIndex >= 0 && static_cast<size_t>(m_selectedIndex) < m_cards.size()) {
        chosen = m_cards[m_selectedIndex].app;
        hasChosen = true;
    }
    Cancel();
    if (hasChosen && m_switcherGeneration == cancelledGeneration && !m_visible &&
        m_onCommit && !chosen.windows.empty() && chosen.windows.front().IsCurrent() &&
        m_switcherGeneration == cancelledGeneration && !m_visible) {
        m_onCommit(chosen);
    }
}

void StageSwitcherOverlay::Cancel() {
    ++m_switcherGeneration;
    if (!m_visible) return;
    m_visible = false;
    m_pressedIndex = -1;
    m_pressedKey.clear();
    const auto timer = m_altGuardTimer;
    m_altGuardTimer = 0;
    if (m_hwnd && timer) KillTimer(m_hwnd, timer);
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    UnregisterThumbnails();
    m_cards.clear();
    ShowWindow(m_hwnd, SW_HIDE);
    m_glass.ReleaseSurfaces();
}

int StageSwitcherOverlay::HitTestCard(float lx, float ly) const {
    for (size_t i = 0; i < m_cards.size(); ++i) {
        const auto& c = m_cards[i];
        if (lx >= c.xDip && lx <= c.xDip + c.wDip && ly >= c.yDip && ly <= c.yDip + c.hDip) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void StageSwitcherOverlay::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(20.0f * s);

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> outerB, innerB, cardBg, selBg, accentB, textB, subB;
        ctx->CreateSolidColorBrush(m_theme.outerBorder.ToD2D(), outerB.put());
        ctx->CreateSolidColorBrush(m_theme.innerTop.ToD2D(), innerB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.08f) : D2D1::ColorF(0, 0, 0, 0.055f), cardBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.22f), selBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), accentB.put());
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.62f;
        ctx->CreateSolidColorBrush(sc, subB.put());

        LiquidGlass::DrawWindowGlass(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        if (m_headerFmt) {
            const wchar_t* hdr = L"台前调度 · 应用组任务切换器";
            ctx->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), m_headerFmt.get(),
                           D2D1::RectF(20.0f * s, 12.0f * s, (m_panelW - 20.0f) * s, 36.0f * s), textB.get());
        }

        for (size_t i = 0; i < m_cards.size(); ++i) {
            const auto& c = m_cards[i];
            const bool sel = (static_cast<int>(i) == m_selectedIndex);
            const D2D1_RECT_F rc =
                D2D1::RectF(c.xDip * s, c.yDip * s, (c.xDip + c.wDip) * s, (c.yDip + c.hDip) * s);
            LiquidGlass::DrawGlassCard(ctx, rc, 13.0f * s, sel, m_theme.dark, s);
            if (sel) {
                ctx->DrawRoundedRectangle(D2D1::RoundedRect(rc, 13.0f * s, 13.0f * s), accentB.get(),
                                          2.2f * s);
            }
            if (m_titleFmt) {
                std::wstring label = c.app.displayName;
                if (c.app.windows.size() > 1) {
                    label += L" (" + std::to_wstring(c.app.windows.size()) + L")";
                }
                ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_titleFmt.get(),
                               D2D1::RectF((c.xDip + 8.0f) * s, (c.yDip + c.hDip - 26.0f) * s,
                                           (c.xDip + c.wDip - 8.0f) * s, (c.yDip + c.hDip - 4.0f) * s),
                               textB.get());
            }
        }

        if (m_hintFmt) {
            const wchar_t* hint =
                L"松开 Alt 切换到选中应用组  ·  Esc 取消  ·  可在偏好设置随时恢复 Windows 原生 Alt+Tab";
            ctx->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), m_hintFmt.get(),
                           D2D1::RectF(14.0f * s, (m_panelH - 30.0f) * s, (m_panelW - 14.0f) * s,
                                       (m_panelH - 8.0f) * s),
                           subB.get());
        }
    });
}

LRESULT CALLBACK StageSwitcherOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StageSwitcherOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StageSwitcherOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StageSwitcherOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT StageSwitcherOverlay::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER:
            if (m_altGuardTimer && wParam == m_altGuardTimer) {
                if (!m_visible) {
                    const auto timer = m_altGuardTimer;
                    m_altGuardTimer = 0;
                    KillTimer(hwnd, timer);
                } else if ((GetAsyncKeyState(VK_MENU) & 0x8000) == 0) {
                    if (m_pressedIndex >= 0) Cancel();
                    else Commit();
                }
                return 0;
            }
            break;

        case WM_CANCELMODE:
        case WM_DISPLAYCHANGE:
            Cancel();
            return 0;

        case WM_CAPTURECHANGED:
            if (m_pressedIndex >= 0) Cancel();
            return 0;

        case WM_MOUSEMOVE: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int hit = HitTestCard(lx, ly);
            if (hit >= 0 && hit != m_selectedIndex) {
                m_selectedIndex = hit;
                Redraw();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (!m_visible) return 0;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const int hit = HitTestCard(static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip,
                                        static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip);
            if (hit < 0) {
                Cancel();
                return 0;
            }
            m_pressedIndex = hit;
            m_pressedKey = m_cards[hit].app.key;
            SetCapture(hwnd);
            if (GetCapture() != hwnd) Cancel();
            return 0;
        }
        case WM_LBUTTONUP: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int hit = HitTestCard(lx, ly);
            if (m_visible && GetCapture() == hwnd && hit >= 0 && hit == m_pressedIndex &&
                !m_pressedKey.empty() && m_pressedKey == m_cards[hit].app.key) {
                m_selectedIndex = hit;
                m_pressedIndex = -1;
                Commit();
            } else {
                Cancel();
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
