#include "pch.h"

#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/WorkAreaLogic.h"
#include "shell/Launcher.h"
#include "ui/SnapPopupWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kSnapPopupClass[] = L"MacDockSnapPopupWindow";
constexpr float kPopupW = 248.0f;
constexpr float kPopupH = 122.0f;
constexpr float kShadowPad = 14.0f;

float QueryWindowDpiScale(HWND hwnd, float fallbackScale) {
    if (hwnd && IsWindow(hwnd)) {
        const UINT dpi = GetDpiForWindow(hwnd);
        if (dpi >= 48 && dpi <= 480) {
            return static_cast<float>(dpi) / 96.0f;
        }
        if (HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
                return static_cast<float>(dx) / 96.0f;
            }
        }
    }
    return std::max(1.0f, fallbackScale);
}

bool IsTargetWindowBlockedByUipi(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    static const bool kSelfElevated = []() -> bool {
        HANDLE hTok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) return false;
        TOKEN_ELEVATION elev{};
        DWORD cb = sizeof(elev);
        const bool ok = GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &cb) != FALSE;
        CloseHandle(hTok);
        return ok && elev.TokenIsElevated != 0;
    }();
    if (kSelfElevated) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE hTok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok)) {
        TOKEN_ELEVATION elev{};
        DWORD cb = sizeof(elev);
        if (GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &cb)) {
            elevated = (elev.TokenIsElevated != 0);
        }
        CloseHandle(hTok);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        elevated = true;
    }
    CloseHandle(hProc);
    return elevated;
}

bool HasVisiblePopupMenuWindow() {
    HWND hMenu = FindWindowW(L"#32768", nullptr);
    while (hMenu) {
        if (IsWindowVisible(hMenu)) return true;
        hMenu = FindWindowExW(nullptr, hMenu, L"#32768", nullptr);
    }
    return false;
}

bool EstimateWindowMaximizeButtonRect(HWND hwnd, float dpiScale, RECT& outBtnPx) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    if (IsTargetWindowBlockedByUipi(hwnd)) return false;
    const float effDpi = QueryWindowDpiScale(hwnd, dpiScale);
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0) return false;
    // Item 17 修复：必须同时具备 WS_MAXIMIZEBOX 与可调大小窗口特征，且严禁在无最大化按钮的可缩放弹窗（如 Navicat 日期选择器）、
    // 对话框、Owned 附属子弹窗或无标题栏 WS_POPUP 拾取器上误判出最大化按钮！
    if ((style & WS_MAXIMIZEBOX) == 0 || (style & WS_THICKFRAME) == 0) return false;
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return false;
    if ((ex & WS_EX_DLGMODALFRAME) != 0 && (ex & WS_EX_APPWINDOW) == 0) return false;
    if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex & WS_EX_APPWINDOW) == 0) return false;
    if ((style & WS_POPUP) != 0 && (style & WS_CAPTION) != WS_CAPTION) return false;

    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"#32770") == 0 ||
        wcscmp(cls, L"#32768") == 0 || wcscmp(cls, L"ComboLBox") == 0 ||
        wcsncmp(cls, L"SysDateTimePick", 15) == 0 || wcsncmp(cls, L"SysMonthCal", 11) == 0 ||
        wcsncmp(cls, L"bosa_sdm_", 9) == 0 || wcsncmp(cls, L"MacDock", 7) == 0 ||
        workarea_logic::IsScreenshotWindowClass(cls)) {
        return false;
    }

    RECT winRc{};
    if (!GetWindowRect(hwnd, &winRc)) return false;
    RECT extRc = winRc;
    DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &extRc, sizeof(extRc));
    const int minW = static_cast<int>(std::lround(360.0f * effDpi));
    const int minH = static_cast<int>(std::lround(240.0f * effDpi));
    if ((extRc.right - extRc.left) < minW || (extRc.bottom - extRc.top) < minH) return false;

    // 优先使用 DWM 原生标题栏三按钮精确矩形（DWMWA_CAPTION_BUTTON_BOUNDS 相对 GetWindowRect 窗口左上角坐标）
    RECT capBtns{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &capBtns, sizeof(capBtns))) &&
        (capBtns.right - capBtns.left) >= static_cast<int>(std::lround(72.0f * effDpi)) &&
        (capBtns.bottom - capBtns.top) >= 16) {
        const int totalW = capBtns.right - capBtns.left;
        const int oneW = totalW / 3;
        outBtnPx.left = winRc.left + capBtns.left + oneW;
        outBtnPx.right = winRc.left + capBtns.left + oneW * 2;
        outBtnPx.top = winRc.top + capBtns.top;
        outBtnPx.bottom = winRc.top + capBtns.bottom;
        if (outBtnPx.left >= winRc.left && outBtnPx.right <= winRc.right + 16 &&
            outBtnPx.top >= winRc.top - 8 && outBtnPx.bottom <= winRc.top + static_cast<int>(54 * effDpi)) {
            return true;
        }
    }

    if ((style & WS_CAPTION) != WS_CAPTION || (style & WS_SYSMENU) == 0) {
        return false;
    }
    const int btnW = static_cast<int>(std::lround(46.0f * effDpi));
    const int btnH = static_cast<int>(std::lround(32.0f * effDpi));
    outBtnPx.right = extRc.right - btnW;
    outBtnPx.left = outBtnPx.right - btnW;
    outBtnPx.top = extRc.top;
    outBtnPx.bottom = extRc.top + btnH;
    return true;
}

}  // namespace

SnapPopupWindow::~SnapPopupWindow() {
    if (m_hwnd) DestroyWindow(m_hwnd);
}

void SnapPopupWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, SnapCallback onSnap) {
    m_onSnap = std::move(onSnap);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc.lpfnWndProc = &SnapPopupWindow::WndProc;
    wc.lpszClassName = kSnapPopupClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kSnapPopupClass, L"MacDockSnapPopup", WS_POPUP, 0, 0, 280, 150, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);

    const float padX = 12.0f;
    const float padY = 12.0f;
    const float gap = 8.0f;
    const float bw = (kPopupW - padX * 2.0f - gap * 2.0f) / 3.0f;
    const float bh = (kPopupH - padY * 2.0f - gap) / 2.0f;
    m_btns = {
        {1, padX, padY, bw, bh, L"左半屏"},
        {2, padX + bw + gap, padY, bw, bh, L"右半屏"},
        {0, padX + (bw + gap) * 2.0f, padY, bw, bh, L"居中"},
        {4, padX, padY + bh + gap, bw, bh, L"上半屏"},
        {5, padX + bw + gap, padY + bh + gap, bw, bh, L"下半屏"},
        {10, padX + (bw + gap) * 2.0f, padY + bh + gap, bw, bh, L"还原"},
    };
}

void SnapPopupWindow::ReleaseSurfaces() {
    m_lblFmt = nullptr;
    m_glass.ReleaseSurfaces();
}

void SnapPopupWindow::Hide() {
    const bool visible = m_visible;
    m_visible = false;
    m_pressedBtn = -1;
    m_targetHwnd = nullptr;
    m_targetProof = {};
    m_hoverCandidateHwnd = nullptr;
    m_hoverProof = {};
    m_hoverEnterMs = 0;
    m_hoverBtn = -1;
    m_leaveStartMs = 0;
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    if (visible && m_hwnd) ShowWindow(m_hwnd, SW_HIDE);
}

bool SnapPopupWindow::TargetCurrent(bool verifyAnchor) const {
    const HWND target = m_targetHwnd;
    if (!m_visible || !target || !IsWindowVisible(target) || !IsWindowEnabled(target) ||
        IsIconic(target) || IsHungAppWindow(target) || GetForegroundWindow() != target ||
        !activation_policy::Same(m_targetProof, Launcher::CurrentWindowKey(target))) return false;
    if (!verifyAnchor) return true;
    RECT btn{};
    return !HasVisiblePopupMenuWindow() && EstimateWindowMaximizeButtonRect(target, m_dpiScale, btn) &&
           EqualRect(&btn, &m_anchorBtnRectPx) && GetForegroundWindow() == target &&
           activation_policy::Same(m_targetProof, Launcher::CurrentWindowKey(target));
}

void SnapPopupWindow::ShowForWindow(HWND targetHwnd, const RECT& maxBtnRectPx, float dpiScale, const Theme& theme) {
    if (!m_hwnd || !targetHwnd || GetForegroundWindow() != targetHwnd ||
        !activation_policy::Same(m_hoverProof, Launcher::CurrentWindowKey(targetHwnd))) return;
    m_targetHwnd = targetHwnd;
    m_targetProof = m_hoverProof;
    m_pressedBtn = -1;
    m_anchorBtnRectPx = maxBtnRectPx;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_hoverBtn = -1;
    m_leaveStartMs = 0;

    m_glass.ConfigureCard(kPopupW, kPopupH, kShadowPad, 14.0f, m_dpiScale, m_theme, 24.0f,
                          m_theme.dark ? 0.72f : 0.84f);
    m_lblFmt = m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    Redraw();

    HMONITOR mon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) {
        Hide();
        return;
    }
    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(std::lround(m_glass.ShadowPadPx()));
    const int btnCenterX = (maxBtnRectPx.left + maxBtnRectPx.right) / 2;
    int left = btnCenterX - winW / 2;
    int top = maxBtnRectPx.bottom + static_cast<int>(std::lround(4.0f * m_dpiScale)) - padPx;
    const int minX = mi.rcMonitor.left - padPx + 8, maxX = mi.rcMonitor.right - winW + padPx - 8;
    const int minY = mi.rcMonitor.top - padPx + 6, maxY = mi.rcMonitor.bottom - winH + padPx - 8;
    if (winW <= 0 || winH <= 0 || minX > maxX || minY > maxY ||
        GetForegroundWindow() != targetHwnd ||
        !activation_policy::Same(m_targetProof, Launcher::CurrentWindowKey(targetHwnd))) {
        Hide();
        return;
    }
    left = std::clamp(left, minX, maxX);
    top = std::clamp(top, minY, maxY);
    if (!SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
        Hide();
        return;
    }
    m_visible = true;
}

void SnapPopupWindow::PollHover(bool enabled, bool suspended, float dpiScale, const Theme& theme) {
    if (!m_hwnd) return;
    if (!enabled || suspended || (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 || HasVisiblePopupMenuWindow()) {
        m_hoverCandidateHwnd = nullptr;
        m_hoverEnterMs = 0;
        if (m_visible && (!enabled || suspended)) Hide();
        return;
    }

    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    const uint64_t nowMs = GetTickCount64();

    if (m_visible) {
        if (!TargetCurrent(false)) {
            Hide();
            return;
        }
        RECT popRc{};
        GetWindowRect(m_hwnd, &popRc);
        const bool inPop = PtInRect(&popRc, pt) != FALSE;
        RECT bridgeRc = m_anchorBtnRectPx;
        InflateRect(&bridgeRc, 14, 14);
        const bool inBtn = PtInRect(&bridgeRc, pt) != FALSE;
        if (inPop || inBtn) {
            m_leaveStartMs = 0;
        } else {
            if (m_leaveStartMs == 0) m_leaveStartMs = nowMs;
            else if (nowMs - m_leaveStartMs >= 260ULL) Hide();
        }
        return;
    }

    // 零开销静止短路：光标未移动且没有候选最大化按钮时直接返回（0 跨进程调用，绝不拖慢主线程）
    if (!m_hoverCandidateHwnd && pt.x == m_lastPollPt.x && pt.y == m_lastPollPt.y) {
        return;
    }
    m_lastPollPt = pt;

    // 极速 O(1) 内存预筛：仅当光标落在当前前台顶层窗口右上角 220×68px 标题栏带内时，才调用 WindowFromPoint / DWM 查询！
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        m_hoverCandidateHwnd = nullptr;
        m_hoverEnterMs = 0;
        return;
    }
    RECT fgRc{};
    if (!GetWindowRect(fg, &fgRc)) {
        m_hoverCandidateHwnd = nullptr;
        m_hoverEnterMs = 0;
        return;
    }
    const float targetDpi = QueryWindowDpiScale(fg, dpiScale);
    const int bandW = static_cast<int>(std::lround(220.0f * targetDpi));
    const int bandH = static_cast<int>(std::lround(68.0f * targetDpi));
    if (pt.x < fgRc.right - bandW || pt.x > fgRc.right + 16 || pt.y < fgRc.top - 12 || pt.y > fgRc.top + bandH) {
        m_hoverCandidateHwnd = nullptr;
        m_hoverEnterMs = 0;
        return;
    }

    HWND under = WindowFromPoint(pt);
    HWND top = under ? GetAncestor(under, GA_ROOT) : nullptr;
    RECT btnRc{};
    if (top && top == fg && EstimateWindowMaximizeButtonRect(top, targetDpi, btnRc) && PtInRect(&btnRc, pt)) {
        const auto proof = Launcher::CurrentWindowKey(top);
        if (m_hoverCandidateHwnd != top || !activation_policy::Same(proof, m_hoverProof)) {
            m_hoverCandidateHwnd = top;
            m_hoverProof = proof;
            m_hoverCandidateBtnPx = btnRc;
            m_hoverEnterMs = nowMs;
        } else {
            // 持续追踪最新窗口位置，380ms 满时以实时 btnRc 弹出（避免期间窗口移动错位）
            m_hoverCandidateBtnPx = btnRc;
            if (nowMs - m_hoverEnterMs >= 380ULL) {
                ShowForWindow(top, btnRc, targetDpi, theme);
                m_hoverCandidateHwnd = nullptr;
                m_hoverEnterMs = 0;
            }
        }
    } else {
        m_hoverCandidateHwnd = nullptr;
        m_hoverEnterMs = 0;
    }
}

int SnapPopupWindow::HitTest(float lx, float ly) const {
    for (size_t i = 0; i < m_btns.size(); ++i) {
        const auto& b = m_btns[i];
        if (lx >= b.x && lx < b.x + b.w && ly >= b.y && ly < b.y + b.h) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void SnapPopupWindow::Redraw() {
    const float s = m_dpiScale;
    const bool dark = m_theme.dark;
    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        winrt::com_ptr<ID2D1SolidColorBrush> textB, boxStrokeB, accentB;
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.94f) : D2D1::ColorF(0.10f, 0.13f, 0.20f, 0.92f),
            textB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f),
            boxStrokeB.put());
        ctx->CreateSolidColorBrush(
            dark ? D2D1::ColorF(0.28f, 0.64f, 1.0f, 0.85f) : D2D1::ColorF(0.05f, 0.48f, 0.98f, 0.82f),
            accentB.put());
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0, 0, kPopupW * s, kPopupH * s), 14.0f * s, dark, s);
        for (size_t i = 0; i < m_btns.size(); ++i) {
            const auto& b = m_btns[i];
            const bool hov = (static_cast<int>(i) == m_hoverBtn);
            const D2D1_RECT_F rc = D2D1::RectF(b.x * s, b.y * s, (b.x + b.w) * s, (b.y + b.h) * s);
            if (hov) LiquidGlass::DrawGlassPill(ctx, rc, 10.0f * s, true, false, {}, dark, s);

            // 精致微型窗口示意图
            const float mx = (b.x + 14.0f) * s;
            const float my = (b.y + 7.0f) * s;
            const float mw = (b.w - 28.0f) * s;
            const float mh = 18.0f * s;
            const D2D1_RECT_F frameRc = D2D1::RectF(mx, my, mx + mw, my + mh);
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(frameRc, 3.0f * s, 3.0f * s), boxStrokeB.get(), 1.0f * s);
            D2D1_RECT_F hl = frameRc;
            if (b.mode == 1) hl.right = mx + mw * 0.5f;
            else if (b.mode == 2) hl.left = mx + mw * 0.5f;
            else if (b.mode == 4) hl.bottom = my + mh * 0.5f;
            else if (b.mode == 5) hl.top = my + mh * 0.5f;
            else if (b.mode == 0) {
                hl.left = mx + mw * 0.18f;
                hl.right = mx + mw * 0.82f;
                hl.top = my + mh * 0.14f;
                hl.bottom = my + mh * 0.86f;
            } else {
                hl.left = mx + mw * 0.10f;
                hl.right = mx + mw * 0.78f;
                hl.top = my + mh * 0.22f;
                hl.bottom = my + mh * 0.90f;
            }
            ctx->FillRoundedRectangle(D2D1::RoundedRect(hl, 2.2f * s, 2.2f * s), accentB.get());

            if (m_lblFmt) {
                const D2D1_RECT_F tr = D2D1::RectF(rc.left + 2.0f * s, my + mh + 2.0f * s, rc.right - 2.0f * s,
                                                   rc.bottom - 2.0f * s);
                ctx->DrawTextW(b.label, static_cast<UINT32>(wcslen(b.label)), m_lblFmt.get(), tr, textB.get());
            }
        }
    });
}

LRESULT CALLBACK SnapPopupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SnapPopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<SnapPopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SnapPopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SnapPopupWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int hit = HitTest(lx, ly);
            if (hit != m_hoverBtn) {
                m_hoverBtn = hit;
                Redraw();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (m_hoverBtn != -1) {
                m_hoverBtn = -1;
                Redraw();
            }
            return 0;
        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
        case WM_RBUTTONDOWN:
            m_pressedBtn = -1;
            if (GetCapture() == hwnd && msg != WM_CAPTURECHANGED) ReleaseCapture();
            break;
        case WM_DPICHANGED:
            if (m_visible) Hide();
            break;
        case WM_SHOWWINDOW:
            if (!wParam) {
                m_pressedBtn = -1;
                m_visible = false;
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            break;
        case WM_NCDESTROY:
            m_hwnd = nullptr;
            m_pressedBtn = -1;
            m_visible = false;
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP: {
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const int hit = HitTest(lx, ly);
            if (msg == WM_LBUTTONDOWN) {
                m_pressedBtn = -1;
                if (hit >= 0 && TargetCurrent(true)) {
                    m_pressedBtn = hit;
                    SetCapture(hwnd);
                    if (GetCapture() != hwnd) m_pressedBtn = -1;
                }
                return 0;
            }
            const int pressed = std::exchange(m_pressedBtn, -1);
            if (pressed < 0) return 0;
            const HWND target = m_targetHwnd;
            const auto proof = m_targetProof;
            const auto popup = Launcher::CurrentWindowKey(hwnd);
            const bool commit = pressed == hit && static_cast<size_t>(hit) < m_btns.size() &&
                                GetCapture() == hwnd && TargetCurrent(true);
            const int mode = commit ? m_btns[static_cast<size_t>(hit)].mode : -1;
            const auto onSnap = m_onSnap;
            Hide();
            if (commit && onSnap && GetForegroundWindow() == target &&
                activation_policy::Same(popup, Launcher::CurrentWindowKey(hwnd)) &&
                activation_policy::Same(proof, Launcher::CurrentWindowKey(target))) {
                onSnap(target, mode);
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
