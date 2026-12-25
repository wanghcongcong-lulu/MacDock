#include "pch.h"

#include "core/MathUtil.h"
#include "dock/DockCalendarPopupWindow.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "ui/LunarCalendarLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kCalPopupClass[] = L"MacDockCalendarPopup";
constexpr float kPanelW = 340.0f;
constexpr float kPanelH = 398.0f;
constexpr float kShadowPad = 14.0f;
constexpr UINT_PTR kTimerCalAnim = 6101;
constexpr UINT_PTR kTimerCalClock = 6102;
constexpr UINT_PTR kTimerCalOutsideGuard = 6103;

bool IsLeapYearG(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int DaysInMonthG(int y, int m) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 30;
    if (m == 2 && IsLeapYearG(y)) return 29;
    return kDays[m - 1];
}

// 0=周一, 1=周二, ..., 6=周日
int WeekdayMonFirst(int y, int m, int d) {
    if (m <= 2) {
        m += 12;
        y -= 1;
    }
    const int c = y / 100;
    const int k = y % 100;
    // Zeller: 0=Sat, 1=Sun, 2=Mon, 3=Tue, 4=Wed, 5=Thu, 6=Fri
    const int h = (d + (13 * (m + 1)) / 5 + k + k / 4 + c / 4 + 5 * c) % 7;
    return (h + 5) % 7;
}

const wchar_t* WeekdayNameCn(int monFirstIdx) {
    static constexpr const wchar_t* kNames[7] = {
        L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六", L"星期日",
    };
    return kNames[(monFirstIdx >= 0 && monFirstIdx < 7) ? monFirstIdx : 0];
}

}  // namespace

DockCalendarPopupWindow::~DockCalendarPopupWindow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerCalAnim);
        KillTimer(m_hwnd, kTimerCalClock);
        KillTimer(m_hwnd, kTimerCalOutsideGuard);
        DestroyWindow(m_hwnd);
    }
}

void DockCalendarPopupWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx) {
    m_gfx = &gfx;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DockCalendarPopupWindow::WndProc;
    wc.lpszClassName = kCalPopupClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kCalPopupClass,
                             L"MacDockCalendarPopup", WS_POPUP, 0, 0, 360, 420, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);

    m_rcPrev = {kPanelW - 114.0f, 16.0f, 26.0f, 24.0f};
    m_rcToday = {kPanelW - 84.0f, 16.0f, 42.0f, 24.0f};
    m_rcNext = {kPanelW - 38.0f, 16.0f, 24.0f, 24.0f};
}

void DockCalendarPopupWindow::BuildMonthGrid() {
    m_cells.clear();
    m_cells.reserve(42);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    const int firstDow = WeekdayMonFirst(m_viewYear, m_viewMonth, 1);
    const int daysCur = DaysInMonthG(m_viewYear, m_viewMonth);

    int prevY = m_viewYear;
    int prevM = m_viewMonth - 1;
    if (prevM < 1) {
        prevM = 12;
        prevY -= 1;
    }
    const int daysPrev = DaysInMonthG(prevY, prevM);

    int nextY = m_viewYear;
    int nextM = m_viewMonth + 1;
    if (nextM > 12) {
        nextM = 1;
        nextY += 1;
    }

    const float gridX = 14.0f;
    const float gridY = 78.0f;
    const float cellW = (kPanelW - 28.0f) / 7.0f;
    const float cellH = 40.0f;

    for (int i = 0; i < 42; ++i) {
        DayCell c;
        const int row = i / 7;
        const int col = i % 7;
        c.rc = {gridX + col * cellW + 1.5f, gridY + row * cellH + 1.5f, cellW - 3.0f, cellH - 3.0f};
        c.isWeekend = (col >= 5);

        if (i < firstDow) {
            c.year = prevY;
            c.month = prevM;
            c.day = daysPrev - firstDow + i + 1;
            c.inViewMonth = false;
        } else if (i < firstDow + daysCur) {
            c.year = m_viewYear;
            c.month = m_viewMonth;
            c.day = i - firstDow + 1;
            c.inViewMonth = true;
        } else {
            c.year = nextY;
            c.month = nextM;
            c.day = i - firstDow - daysCur + 1;
            c.inViewMonth = false;
        }

        c.isToday = (c.year == st.wYear && c.month == st.wMonth && c.day == st.wDay);
        const auto lunar = lunar_calendar::SolarToLunar(c.year, c.month, c.day);
        c.lunarLabel = lunar.cellLabel;
        c.hasFestival = !lunar.festival.empty();
        m_cells.push_back(std::move(c));
    }
}

void DockCalendarPopupWindow::Toggle(int anchorScreenX, int anchorScreenY, bool dropFromTop, const Theme& theme,
                                     float dpiScale, int sideMode) {
    if (m_visible) {
        Hide();
        return;
    }
    if (GetTickCount64() - m_lastHideMs < 220ULL) {
        return;
    }
    if (!m_hwnd) return;

    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_hoverCell = -1;
    m_hoverPrev = m_hoverToday = m_hoverNext = false;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    m_viewYear = st.wYear;
    m_viewMonth = st.wMonth;
    m_selYear = st.wYear;
    m_selMonth = st.wMonth;
    m_selDay = st.wDay;
    BuildMonthGrid();

    m_glass.ConfigureCard(kPanelW, kPanelH, kShadowPad, 22.0f, m_dpiScale, m_theme, 32.0f,
                          m_theme.dark ? 0.40f : 0.56f);
    if (m_gfx && m_gfx->DWriteFactory()) {
        m_titleFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 15.0f * m_dpiScale, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_subFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 10.6f * m_dpiScale, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_weekFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 10.5f * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_CENTER, false);
        m_dayFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 13.5f * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_CENTER, false);
        m_lunarFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 8.8f * m_dpiScale, DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_TEXT_ALIGNMENT_CENTER, true);
        m_clockFmt = FontManager::CreateAppleTextFormat(
            m_gfx->DWriteFactory(), 14.5f * m_dpiScale, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_TEXT_ALIGNMENT_TRAILING, false);
    }

    HMONITOR mon = MonitorFromPoint(POINT{anchorScreenX, anchorScreenY}, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const int padPx = static_cast<int>(m_glass.ShadowPadPx());
    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int gapPx = static_cast<int>(std::lround(10.0f * m_dpiScale));

    int left = anchorScreenX - winW / 2;
    int top = 0;
    if (sideMode == 2) {
        m_popFromTop = true;
        left = anchorScreenX + gapPx - padPx;
        top = anchorScreenY - winH / 2;
    } else if (sideMode == 3) {
        m_popFromTop = true;
        left = anchorScreenX - winW + padPx - gapPx;
        top = anchorScreenY - winH / 2;
    } else if (dropFromTop || sideMode == 1) {
        m_popFromTop = true;
        top = anchorScreenY + gapPx - padPx;
    } else {
        m_popFromTop = false;
        top = anchorScreenY - winH + padPx - gapPx;
        if (top < mi.rcMonitor.top + 30 - padPx) {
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
    m_openMs = GetTickCount64();
    m_visible = true;
    Redraw();
    if (m_glass.Root()) m_glass.Root().Opacity(0.0f);

    const int slidePx = static_cast<int>(std::lround((m_popFromTop ? -14.0f : 14.0f) * m_dpiScale));
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_targetLeftPx, m_targetTopPx + slidePx, winW, winH, SWP_SHOWWINDOW);
    SetForegroundWindow(m_hwnd);
    if (m_visible) {
        SetTimer(m_hwnd, kTimerCalAnim, 16, nullptr);
        SetTimer(m_hwnd, kTimerCalClock, 1000, nullptr);
        SetTimer(m_hwnd, kTimerCalOutsideGuard, 70, nullptr);
    }
}

void DockCalendarPopupWindow::Hide() {
    if (!m_visible) return;
    m_visible = false;
    m_lastHideMs = GetTickCount64();
    KillTimer(m_hwnd, kTimerCalAnim);
    KillTimer(m_hwnd, kTimerCalClock);
    KillTimer(m_hwnd, kTimerCalOutsideGuard);
    ShowWindow(m_hwnd, SW_HIDE);
    m_glass.ReleaseSurfaces();
    m_titleFmt = nullptr;
    m_subFmt = nullptr;
    m_weekFmt = nullptr;
    m_dayFmt = nullptr;
    m_lunarFmt = nullptr;
    m_clockFmt = nullptr;
}

void DockCalendarPopupWindow::StepPopAnim() {
    if (!m_visible || !m_hwnd) return;
    const SpringParams sp = SpringParams::FromResponse(0.18f, 0.86f);
    const bool moving = m_animProgress.Step(0.016f, sp, 0.005f);
    const float rem = 1.0f - m_animProgress.value;
    const int slidePx = static_cast<int>(std::lround((m_popFromTop ? -14.0f : 14.0f) * rem * m_dpiScale));
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_targetLeftPx, m_targetTopPx + slidePx, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
    if (m_glass.Root()) m_glass.Root().Opacity(mathx::Clamp(m_animProgress.value, 0.0f, 1.0f));
    if (!moving) {
        if (m_glass.Root()) m_glass.Root().Opacity(1.0f);
        KillTimer(m_hwnd, kTimerCalAnim);
    }
}

void DockCalendarPopupWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(22.0f * s);
    const D2D1_COLOR_F accentCol = D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f);

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, dimB, accentB, whiteB, festB, cardBg, hoverBg, sepB;
        D2D1_COLOR_F tc = m_theme.tooltipText.ToD2D();
        D2D1_COLOR_F sc = tc;
        sc.a *= 0.68f;
        D2D1_COLOR_F dc = tc;
        dc.a *= 0.34f;
        ctx->CreateSolidColorBrush(tc, textB.put());
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(dc, dimB.put());
        ctx->CreateSolidColorBrush(accentCol, accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1.0f, 0.48f, 0.42f, 0.98f) : D2D1::ColorF(0.86f, 0.22f, 0.18f, 0.96f),
            festB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.09f) : D2D1::ColorF(0, 0, 0, 0.05f), cardBg.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.17f) : D2D1::ColorF(0, 0, 0, 0.10f), hoverBg.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.09f), sepB.put());
        if (!textB || !subB || !dimB || !accentB || !whiteB || !festB || !cardBg || !hoverBg || !sepB) {
            return;
        }

        // 1. 顶部标题（公历年月 + 干支生肖）与切月按钮
        const auto midMonthLunar = lunar_calendar::SolarToLunar(m_viewYear, m_viewMonth, 15);
        if (m_titleFmt) {
            const std::wstring ym = std::to_wstring(m_viewYear) + L"年" + std::to_wstring(m_viewMonth) + L"月";
            ctx->DrawTextW(ym.c_str(), static_cast<UINT32>(ym.size()), m_titleFmt.get(),
                           D2D1::RectF(16.0f * s, 14.0f * s, 140.0f * s, 36.0f * s), textB.get());
        }
        if (m_subFmt) {
            const std::wstring gz = midMonthLunar.ganZhiYear + L"年 · " + midMonthLunar.zodiac + L"年";
            ctx->DrawTextW(gz.c_str(), static_cast<UINT32>(gz.size()), m_subFmt.get(),
                           D2D1::RectF(16.0f * s, 35.0f * s, 180.0f * s, 50.0f * s), subB.get());
        }

        auto drawNavBtn = [&](const RectF& rc, const wchar_t* label, bool hov) {
            const D2D1_RECT_F dr{rc.x * s, rc.y * s, (rc.x + rc.w) * s, (rc.y + rc.h) * s};
            LiquidGlass::DrawGlassPill(ctx, dr, 8.0f * s, hov, false, accentCol, m_theme.dark, s);
            if (m_weekFmt) {
                ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_weekFmt.get(), dr, textB.get());
            }
        };
        drawNavBtn(m_rcPrev, L"‹", m_hoverPrev);
        drawNavBtn(m_rcToday, L"今天", m_hoverToday);
        drawNavBtn(m_rcNext, L"›", m_hoverNext);

        // 2. 星期栏
        static constexpr const wchar_t* kWk[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
        const float cellW = (kPanelW - 28.0f) / 7.0f;
        for (int col = 0; col < 7; ++col) {
            const D2D1_RECT_F wr{(14.0f + col * cellW) * s, 54.0f * s, (14.0f + (col + 1) * cellW) * s, 74.0f * s};
            if (m_weekFmt) {
                ctx->DrawTextW(kWk[col], 1, m_weekFmt.get(), wr, (col >= 5) ? festB.get() : subB.get());
            }
        }
        ctx->DrawLine(D2D1::Point2F(14.0f * s, 75.0f * s), D2D1::Point2F((kPanelW - 14.0f) * s, 75.0f * s),
                      sepB.get(), std::max(1.0f, 0.9f * s));

        // 3. 6×7 公历 + 农历/节气/节日网格
        for (size_t i = 0; i < m_cells.size(); ++i) {
            const auto& c = m_cells[i];
            const bool isSel = (c.year == m_selYear && c.month == m_selMonth && c.day == m_selDay);
            const bool isHov = (static_cast<int>(i) == m_hoverCell);
            const D2D1_RECT_F cr{c.rc.x * s, c.rc.y * s, (c.rc.x + c.rc.w) * s, (c.rc.y + c.rc.h) * s};
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(cr, 9.0f * s, 9.0f * s);

            if (c.isToday) {
                ctx->FillRoundedRectangle(rr, accentB.get());
            } else if (isSel) {
                ctx->FillRoundedRectangle(rr, hoverBg.get());
                ctx->DrawRoundedRectangle(rr, accentB.get(), 1.3f * s);
            } else if (isHov) {
                ctx->FillRoundedRectangle(rr, cardBg.get());
            }

            const std::wstring dStr = std::to_wstring(c.day);
            ID2D1Brush* dayBrush = c.isToday ? whiteB.get() : (c.inViewMonth ? textB.get() : dimB.get());
            ID2D1Brush* lunBrush =
                c.isToday ? whiteB.get()
                          : (!c.inViewMonth ? dimB.get() : (c.hasFestival ? festB.get() : subB.get()));

            if (m_dayFmt) {
                ctx->DrawTextW(dStr.c_str(), static_cast<UINT32>(dStr.size()), m_dayFmt.get(),
                               D2D1::RectF(cr.left, cr.top + 3.0f * s, cr.right, cr.top + 21.0f * s), dayBrush);
            }
            if (m_lunarFmt && !c.lunarLabel.empty()) {
                ctx->DrawTextW(c.lunarLabel.c_str(), static_cast<UINT32>(c.lunarLabel.size()), m_lunarFmt.get(),
                               D2D1::RectF(cr.left + 1.0f * s, cr.top + 21.0f * s, cr.right - 1.0f * s,
                                           cr.bottom - 2.0f * s),
                               lunBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // 4. 底部选中日农历详情 + 实时时钟卡片
        const float footY = 324.0f;
        const D2D1_RECT_F footRc{14.0f * s, footY * s, (kPanelW - 14.0f) * s, (kPanelH - 14.0f) * s};
        ctx->FillRoundedRectangle(D2D1::RoundedRect(footRc, 14.0f * s, 14.0f * s), cardBg.get());

        const auto selLunar = lunar_calendar::SolarToLunar(m_selYear, m_selMonth, m_selDay);
        const int selDow = WeekdayMonFirst(m_selYear, m_selMonth, m_selDay);
        if (m_titleFmt) {
            const std::wstring line1 =
                L"农历" + selLunar.monthName + selLunar.dayName +
                (!selLunar.festival.empty() ? (L" · " + selLunar.festival) : L"");
            ctx->DrawTextW(line1.c_str(), static_cast<UINT32>(line1.size()), m_titleFmt.get(),
                           D2D1::RectF(24.0f * s, (footY + 9.0f) * s, (kPanelW - 106.0f) * s, (footY + 31.0f) * s),
                           textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_subFmt) {
            wchar_t line2[128]{};
            swprintf_s(line2, L"%d年%d月%d日 %s · %s%s年", m_selYear, m_selMonth, m_selDay,
                       WeekdayNameCn(selDow), selLunar.ganZhiYear.c_str(), selLunar.zodiac.c_str());
            ctx->DrawTextW(line2, static_cast<UINT32>(wcslen(line2)), m_subFmt.get(),
                           D2D1::RectF(24.0f * s, (footY + 33.0f) * s, (kPanelW - 106.0f) * s, (footY + 51.0f) * s),
                           subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_clockFmt) {
            SYSTEMTIME nowSt{};
            GetLocalTime(&nowSt);
            wchar_t tBuf[32]{};
            swprintf_s(tBuf, L"%02u:%02u:%02u", nowSt.wHour, nowSt.wMinute, nowSt.wSecond);
            ctx->DrawTextW(tBuf, static_cast<UINT32>(wcslen(tBuf)), m_clockFmt.get(),
                           D2D1::RectF((kPanelW - 110.0f) * s, (footY + 18.0f) * s, (kPanelW - 22.0f) * s,
                                       (footY + 42.0f) * s),
                           accentB.get());
        }
    });
}

LRESULT CALLBACK DockCalendarPopupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockCalendarPopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockCalendarPopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockCalendarPopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockCalendarPopupWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case WM_TIMER:
            if (wParam == kTimerCalAnim) {
                StepPopAnim();
            } else if (wParam == kTimerCalClock && m_visible) {
                Redraw();
            } else if (wParam == kTimerCalOutsideGuard && m_visible) {
                if (GetTickCount64() - m_openMs >= 200ULL) {
                    const bool clicked = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                         ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
                    if (clicked) {
                        POINT pt{};
                        RECT wr{};
                        if (GetCursorPos(&pt) && GetWindowRect(hwnd, &wr) && !PtInRect(&wr, pt)) {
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
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta > 0) {
                if (m_viewYear > 1901 || m_viewMonth > 1) {
                    if (--m_viewMonth < 1) {
                        m_viewMonth = 12;
                        --m_viewYear;
                    }
                }
            } else {
                if (m_viewYear < 2099 || m_viewMonth < 12) {
                    if (++m_viewMonth > 12) {
                        m_viewMonth = 1;
                        ++m_viewYear;
                    }
                }
            }
            BuildMonthGrid();
            Redraw();
            return 0;
        }

        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const bool hp = m_rcPrev.Contains(lx, ly);
            const bool ht = m_rcToday.Contains(lx, ly);
            const bool hn = m_rcNext.Contains(lx, ly);
            int hc = -1;
            for (size_t i = 0; i < m_cells.size(); ++i) {
                if (m_cells[i].rc.Contains(lx, ly)) {
                    hc = static_cast<int>(i);
                    break;
                }
            }
            if (hp != m_hoverPrev || ht != m_hoverToday || hn != m_hoverNext || hc != m_hoverCell) {
                m_hoverPrev = hp;
                m_hoverToday = ht;
                m_hoverNext = hn;
                m_hoverCell = hc;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (m_hoverPrev || m_hoverToday || m_hoverNext || m_hoverCell != -1) {
                m_hoverPrev = m_hoverToday = m_hoverNext = false;
                m_hoverCell = -1;
                if (m_visible) Redraw();
            }
            return 0;

        case WM_LBUTTONUP: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (m_rcPrev.Contains(lx, ly)) {
                if (m_viewYear > 1901 || m_viewMonth > 1) {
                    if (--m_viewMonth < 1) {
                        m_viewMonth = 12;
                        --m_viewYear;
                    }
                    BuildMonthGrid();
                    Redraw();
                }
                return 0;
            }
            if (m_rcNext.Contains(lx, ly)) {
                if (m_viewYear < 2099 || m_viewMonth < 12) {
                    if (++m_viewMonth > 12) {
                        m_viewMonth = 1;
                        ++m_viewYear;
                    }
                    BuildMonthGrid();
                    Redraw();
                }
                return 0;
            }
            if (m_rcToday.Contains(lx, ly)) {
                SYSTEMTIME st{};
                GetLocalTime(&st);
                m_viewYear = st.wYear;
                m_viewMonth = st.wMonth;
                m_selYear = st.wYear;
                m_selMonth = st.wMonth;
                m_selDay = st.wDay;
                BuildMonthGrid();
                Redraw();
                return 0;
            }
            for (const auto& c : m_cells) {
                if (c.rc.Contains(lx, ly)) {
                    m_selYear = c.year;
                    m_selMonth = c.month;
                    m_selDay = c.day;
                    if (!c.inViewMonth) {
                        m_viewYear = c.year;
                        m_viewMonth = c.month;
                        BuildMonthGrid();
                    }
                    Redraw();
                    return 0;
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
