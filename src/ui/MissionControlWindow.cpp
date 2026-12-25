#include "pch.h"
#include "render/LiquidGlass.h"

#include "core/MathUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "ui/MissionControlWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {
constexpr wchar_t kMissionClass[] = L"MacDockMissionControl";
constexpr UINT_PTR kTimerCloseVerify = 731;
}

MissionControlWindow::~MissionControlWindow() {
    UnregisterThumbnails();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerCloseVerify);
        DestroyWindow(m_hwnd);
    }
}

void MissionControlWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                      Callbacks callbacks) {
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &MissionControlWindow::WndProc;
    wc.lpszClassName = kMissionClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMissionClass,
                             L"MacDockMissionControl", WS_POPUP, 0, 0, 800, 600, nullptr, nullptr, hInst,
                             this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    // targetTopmost=false 使 DwmRegisterThumbnail 实时窗口画面叠加在全屏毛玻璃层之上
    m_glass.Attach(m_hwnd, host, gfx, false);
}

void MissionControlWindow::UnregisterThumbnails() {
    for (auto& t : m_tiles) {
        if (t.thumb) {
            DwmUnregisterThumbnail(t.thumb);
            t.thumb = nullptr;
        }
    }
}

void MissionControlWindow::RelayoutCurrentTiles() {
    using namespace MissionControlLayout;
    const auto rects = ComputeGrid(m_tiles.size(), kPadX, kPadTop, std::max(21.0f, m_widthDip - kPadX * 2.0f),
                                   std::max(21.0f, m_heightDip - kPadTop - kPadBottom), kGap);
    const float s = m_dpiScale;
    for (size_t i = 0; i < m_tiles.size() && i < rects.size(); ++i) {
        auto& t = m_tiles[i];
        t.rect = rects[i];
        t.closeCx = t.rect.x + t.rect.w - 14.0f;
        t.closeCy = t.rect.y + 14.0f;
        if (!t.thumb && t.win.hwnd && IsWindow(t.win.hwnd)) {
            HTHUMBNAIL thumb = nullptr;
            if (SUCCEEDED(DwmRegisterThumbnail(m_hwnd, t.win.hwnd, &thumb)) && thumb) {
                t.thumb = thumb;
            }
        }
        if (t.thumb) {
            SIZE srcSz{};
            DwmQueryThumbnailSourceSize(t.thumb, &srcSz);
            const float availW = (t.rect.w - 20.0f) * s;
            const float availH = (t.rect.h - 44.0f) * s;
            float dstW = availW;
            float dstH = availH;
            if (srcSz.cx > 0 && srcSz.cy > 0) {
                const float ratio =
                    std::min(availW / static_cast<float>(srcSz.cx), availH / static_cast<float>(srcSz.cy));
                dstW = std::max(40.0f, srcSz.cx * ratio);
                dstH = std::max(30.0f, srcSz.cy * ratio);
            }
            const float lx = (t.rect.x + 10.0f) * s + (availW - dstW) * 0.5f;
            const float ty = (t.rect.y + 32.0f) * s + (availH - dstH) * 0.5f;

            DWM_THUMBNAIL_PROPERTIES props{};
            props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_VISIBLE;
            props.rcDestination = {static_cast<LONG>(std::lround(lx)), static_cast<LONG>(std::lround(ty)),
                                   static_cast<LONG>(std::lround(lx + dstW)),
                                   static_cast<LONG>(std::lround(ty + dstH))};
            props.opacity = 255;
            props.fVisible = TRUE;
            DwmUpdateThumbnailProperties(t.thumb, &props);
        }
    }
}

void MissionControlWindow::RebuildVisiblePage() {
    m_pressActive = false;
    m_pressedIndex = -1;
    m_pressedStagePill = false;
    if (GetCapture() == m_hwnd) ReleaseCapture();
    UnregisterThumbnails();
    m_tiles.clear();
    m_hoverIndex = -1;
    m_hoverClose = false;
    const size_t first = static_cast<size_t>(m_page) * m_tilesPerPage;
    m_tilesPerPage = MissionControlLayout::PageCapacity(m_widthDip, m_heightDip);
    m_page = static_cast<int>(first / m_tilesPerPage);
    const int totalPages = std::max(1, static_cast<int>((m_allEntries.size() + m_tilesPerPage - 1) / m_tilesPerPage));
    m_page = std::clamp(m_page, 0, totalPages - 1);
    const size_t start = static_cast<size_t>(m_page) * m_tilesPerPage;
    const size_t end = std::min(m_allEntries.size(), start + m_tilesPerPage);
    for (size_t i = start; i < end; ++i) {
        m_tiles.push_back(m_allEntries[i]);
        m_tiles.back().thumb = nullptr;
    }
    RelayoutCurrentTiles();
}

void MissionControlWindow::Toggle(const std::vector<TrackedApp>& apps, HMONITOR monitor, float dpiScale,
                                  const Theme& theme) {
    if (m_visible) {
        Hide();
        return;
    }
    if (!m_hwnd) return;

    KillTimer(m_hwnd, kTimerCloseVerify);
    UnregisterThumbnails();
    m_allEntries.clear();
    m_tiles.clear();
    m_page = 0;
    m_closeVerifyTries = 0;
    m_hoverIndex = -1;
    m_pressedIndex = -1;
    m_hoverClose = false;
    m_hoverStagePill = false;
    m_pressedStagePill = false;

    m_theme = theme;
    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    float targetDpi = std::max(1.0f, dpiScale);
    UINT monDpiX = 96, monDpiY = 96;
    if (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &monDpiX, &monDpiY)) && monDpiX > 0) {
        targetDpi = std::max(1.0f, static_cast<float>(monDpiX) / 96.0f);
    }
    m_dpiScale = targetDpi;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    }

    const int winW = std::max(320, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
    const int winH = std::max(240, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
    m_widthDip = static_cast<float>(winW) / m_dpiScale;
    m_heightDip = static_cast<float>(winH) / m_dpiScale;

    // UX-25：解除 18 窗截断限制，超出 18 窗支持滚轮分页浏览全部窗口
    for (const auto& app : apps) {
        for (const auto& w : app.windows) {
            if (!w.hwnd || !IsWindow(w.hwnd)) continue;
            TileEntry e;
            e.win = w;
            e.appName = app.displayName;
            m_allEntries.push_back(std::move(e));
        }
    }

    m_stagePillRect = {m_widthDip - 178.0f, 36.0f, 134.0f, 30.0f};

    m_glass.ConfigureFullWindow(winW, winH, m_dpiScale, m_theme, 26.0f, 0.56f);
    m_headerFmt = m_glass.CreateTextFormat(15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_titleFmt = m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_pillFmt = m_glass.CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);

    RebuildVisiblePage();
    Redraw();
    SetWindowPos(m_hwnd, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, winW, winH, SWP_SHOWWINDOW);
    SetForegroundWindow(m_hwnd);
    m_visible = true;
}

void MissionControlWindow::Hide() {
    if (!m_visible) return;
    m_visible = false;
    m_pressActive = false;
    if (GetCapture() == m_hwnd) ReleaseCapture();
    if (m_hwnd) KillTimer(m_hwnd, kTimerCloseVerify);
    UnregisterThumbnails();
    m_allEntries.clear();
    m_tiles.clear();
    ShowWindow(m_hwnd, SW_HIDE);
    m_glass.ReleaseSurfaces();
}

void MissionControlWindow::Redraw() {
    const float s = m_dpiScale;
    const bool stageOn = m_callbacks.isStageManagerEnabled && m_callbacks.isStageManagerEnabled();

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> whiteB, dimB, cardBg, cardHover, accentB, accentPressB, redB;
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.96f), whiteB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.65f), dimB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.10f), cardBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.21f), cardHover.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.02f, 0.42f, 0.88f, 0.98f), accentPressB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), redB.put());

        // 顶部调度中心标题栏
        if (m_headerFmt) {
            const int totalPages =
                std::max(1, static_cast<int>((m_allEntries.size() + m_tilesPerPage - 1) / m_tilesPerPage));
            std::wstring header =
                L"调度中心 (Mission Control)  ·  " + std::to_wstring(m_allEntries.size()) + L" 个窗口";
            if (totalPages > 1) {
                header += L"  ·  第 " + std::to_wstring(m_page + 1) + L"/" + std::to_wstring(totalPages) +
                          L" 页（滚轮翻页）";
            }
            header += L"  ·  按 Esc 返回";
            if (m_widthDip < 840.0f) {
                header = L"调度中心  " + std::to_wstring(m_page + 1) + L"/" + std::to_wstring(totalPages);
                if (totalPages > 1) header += L"  ·  滚轮翻页";
            }
            ctx->DrawTextW(header.c_str(), static_cast<UINT32>(header.size()), m_headerFmt.get(),
                           D2D1::RectF((m_widthDip < 840.0f ? 12.0f : 180.0f) * s, 36.0f * s,
                                       (m_widthDip - 180.0f) * s, 66.0f * s),
                           whiteB.get());
        }

        // 右上角快捷台前调度胶囊（区分常态 / 悬停 / 按下 / 已开启选中四态）
        const auto& pr = m_stagePillRect;
        const D2D1_RECT_F pillRc = D2D1::RectF(pr.x * s, pr.y * s, (pr.x + pr.w) * s, (pr.y + pr.h) * s);
        LiquidGlass::DrawGlassPill(ctx, pillRc, 15.0f * s, m_hoverStagePill, stageOn,
                                   D2D1::ColorF(0x0878fc), true, s, m_pressedStagePill);
        if (m_pillFmt) {
            const wchar_t* label = stageOn ? L"台前调度：已开启" : L"开启台前调度";
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_pillFmt.get(),
                           D2D1::RectF(pr.x * s, pr.y * s, (pr.x + pr.w) * s, (pr.y + pr.h) * s),
                           whiteB.get());
        }

        if (m_tiles.empty() && m_headerFmt) {
            const wchar_t* emptyMsg = L"当前没有打开的应用窗口（点击任意位置退出）";
            ctx->DrawTextW(emptyMsg, static_cast<UINT32>(wcslen(emptyMsg)), m_headerFmt.get(),
                           D2D1::RectF(0.0f, (m_heightDip * 0.45f) * s, m_widthDip * s,
                                       (m_heightDip * 0.55f) * s),
                           dimB.get());
            return;
        }

        for (size_t i = 0; i < m_tiles.size(); ++i) {
            const auto& t = m_tiles[i];
            const bool hov = (static_cast<int>(i) == m_hoverIndex);
            const bool prs = (static_cast<int>(i) == m_pressedIndex);
            const D2D1_RECT_F rc =
                D2D1::RectF(t.rect.x * s, t.rect.y * s, (t.rect.x + t.rect.w) * s, (t.rect.y + t.rect.h) * s);
            const float cr = 12.0f * s;
            // The thumbnail already has a visible edge. Emphasise the active title area with colour.
            ctx->FillRoundedRectangle(D2D1::RoundedRect(rc, cr, cr),
                prs ? accentPressB.get() : t.win.foreground ? accentB.get() : hov ? cardHover.get() : cardBg.get());

            if (m_titleFmt) {
                const std::wstring title = t.win.title.empty() ? t.appName : t.win.title;
                ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_titleFmt.get(),
                               D2D1::RectF((t.rect.x + 12.0f) * s, (t.rect.y + 6.0f) * s,
                                           (t.rect.x + t.rect.w - 30.0f) * s, (t.rect.y + 28.0f) * s),
                               whiteB.get());
            }

            if (hov) {
                const float cx = t.closeCx * s;
                const float cy = t.closeCy * s;
                const float r = 8.5f * s;
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r),
                                 m_hoverClose ? redB.get() : dimB.get());
                const float d = 3.2f * s;
                ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), whiteB.get(),
                              1.6f * s);
                ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), whiteB.get(),
                              1.6f * s);
            }
        }
    });
}

int MissionControlWindow::HitTestTile(float dipX, float dipY, bool& outHitClose) const {
    outHitClose = false;
    for (size_t i = 0; i < m_tiles.size(); ++i) {
        const auto& t = m_tiles[i];
        if (dipX >= t.rect.x && dipX <= t.rect.x + t.rect.w && dipY >= t.rect.y &&
            dipY <= t.rect.y + t.rect.h) {
            const float dx = dipX - t.closeCx;
            const float dy = dipY - t.closeCy;
            outHitClose = (dx * dx + dy * dy <= 12.0f * 12.0f);
            return static_cast<int>(i);
        }
    }
    return -1;
}

LRESULT CALLBACK MissionControlWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MissionControlWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MissionControlWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MissionControlWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MissionControlWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            bool hitClose = false;
            const int hit = HitTestTile(dipX, dipY, hitClose);
            const auto& pr = m_stagePillRect;
            const bool hitPill = (dipX >= pr.x && dipX <= pr.x + pr.w && dipY >= pr.y && dipY <= pr.y + pr.h);
            if (hit != m_hoverIndex || hitClose != m_hoverClose || hitPill != m_hoverStagePill) {
                m_hoverIndex = hit;
                m_hoverClose = hitClose;
                m_hoverStagePill = hitPill;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int totalPages =
                std::max(1, static_cast<int>((m_allEntries.size() + m_tilesPerPage - 1) / m_tilesPerPage));
            if (totalPages > 1) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const int nextPage = std::clamp(m_page + (delta < 0 ? 1 : -1), 0, totalPages - 1);
                if (nextPage != m_page) {
                    m_page = nextPage;
                    RebuildVisiblePage();
                    Redraw();
                }
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerCloseVerify) {
                // UX-25：等待目标窗口真实退出后再移除卡片并重算剩余缩略图网格，避免“是否保存？”对话框拦截时误删假死或黑洞
                const size_t prevAll = m_allEntries.size();
                m_allEntries.erase(
                    std::remove_if(m_allEntries.begin(), m_allEntries.end(),
                                   [](const TileEntry& e) {
                                       return !e.win.hwnd || !IsWindow(e.win.hwnd) || !IsWindowVisible(e.win.hwnd);
                                   }),
                    m_allEntries.end());
                ++m_closeVerifyTries;
                if (m_allEntries.size() != prevAll) {
                    RebuildVisiblePage();
                    Redraw();
                    KillTimer(hwnd, kTimerCloseVerify);
                    m_closeVerifyTries = 0;
                } else if (m_closeVerifyTries >= 6) {
                    KillTimer(hwnd, kTimerCloseVerify);
                    m_closeVerifyTries = 0;
                }
                return 0;
            }
            break;

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            if (m_pressActive) {
                m_pressActive = false;
                m_pressedIndex = -1;
                m_pressedStagePill = false;
                if (msg == WM_CANCELMODE && GetCapture() == hwnd) ReleaseCapture();
                Redraw();
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const auto& pr = m_stagePillRect;
            m_pressedStagePill = (dipX >= pr.x && dipX <= pr.x + pr.w && dipY >= pr.y && dipY <= pr.y + pr.h);
            bool hitClose = false;
            m_pressedIndex = m_pressedStagePill ? -1 : HitTestTile(dipX, dipY, hitClose);
            m_pressedHwnd = m_pressedIndex >= 0 ? m_tiles[m_pressedIndex].win.hwnd : HWND{};
            m_pressedClose = hitClose;
            m_pressActive = true;
            SetCapture(hwnd);
            Redraw();
            return 0;
        }

        case WM_DPICHANGED: {
            const float newDpi = std::max(1.0f, static_cast<float>(HIWORD(wParam)) / 96.0f);
            if (m_visible && std::fabs(newDpi - m_dpiScale) > 0.01f) {
                m_dpiScale = newDpi;
                if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                    const int winW = std::max(320, static_cast<int>(suggested->right - suggested->left));
                    const int winH = std::max(240, static_cast<int>(suggested->bottom - suggested->top));
                    m_widthDip = static_cast<float>(winW) / m_dpiScale;
                    m_heightDip = static_cast<float>(winH) / m_dpiScale;
                    m_stagePillRect = {m_widthDip - 178.0f, 36.0f, 134.0f, 30.0f};
                    m_glass.ConfigureFullWindow(winW, winH, m_dpiScale, m_theme, 26.0f, 0.56f);
                    m_headerFmt = m_glass.CreateTextFormat(15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                           DWRITE_TEXT_ALIGNMENT_CENTER, true);
                    m_titleFmt = m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_MEDIUM,
                                                          DWRITE_TEXT_ALIGNMENT_CENTER, true);
                    m_pillFmt = m_glass.CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                         DWRITE_TEXT_ALIGNMENT_CENTER, true);
                    RebuildVisiblePage();
                    Redraw();
                    SetWindowPos(hwnd, HWND_TOPMOST, suggested->left, suggested->top, winW, winH, SWP_NOACTIVATE);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (!m_pressActive) return 0;
            const int pressed = m_pressedIndex;
            const bool pressedPill = m_pressedStagePill;
            m_pressActive = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            m_pressedIndex = -1;
            m_pressedStagePill = false;
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const auto& pr = m_stagePillRect;
            const bool hitPill = dipX >= pr.x && dipX <= pr.x + pr.w && dipY >= pr.y && dipY <= pr.y + pr.h;
            if (hitPill != pressedPill) {
                Redraw();
                return 0;
            }
            if (hitPill) {
                if (m_callbacks.onToggleStageManager) m_callbacks.onToggleStageManager();
                Redraw();
                return 0;
            }
            bool hitClose = false;
            const int hit = HitTestTile(dipX, dipY, hitClose);
            if (hit != pressed || hitClose != m_pressedClose ||
                (hit >= 0 && m_tiles[hit].win.hwnd != m_pressedHwnd)) {
                Redraw();
                return 0;
            }
            if (hit >= 0 && static_cast<size_t>(hit) < m_tiles.size()) {
                HWND target = m_tiles[hit].win.hwnd;
                if (hitClose) {
                    if (m_callbacks.onCloseWindow) m_callbacks.onCloseWindow(target);
                    m_closeVerifyTries = 0;
                    SetTimer(hwnd, kTimerCloseVerify, 180, nullptr);
                } else {
                    Hide();
                    if (m_callbacks.onActivateWindow) m_callbacks.onActivateWindow(target);
                }
            } else {
                Hide();
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
