#include "pch.h"

#include "app/DesignTokens.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "render/BackdropEffects.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "ui/ContextMenuWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kMenuClass[] = L"MacDockContextMenu";
constexpr float kCornerRadiusDip = mac_hig::menu::cornerRadius;
constexpr float kPadYDip = mac_hig::menu::padY;
constexpr float kPadXDip = mac_hig::menu::padX;
constexpr float kRowHeightDip = mac_hig::menu::rowHeight;
constexpr float kSepHeightDip = mac_hig::menu::sepHeight;
constexpr float kCheckColDip = mac_hig::menu::checkCol;
constexpr float kMaxMenuHeightDip = mac_hig::menu::maxHeight;
constexpr int kNavBackItemId = -999999;
constexpr UINT_PTR kTimerOutsideClickGuard = 301;
constexpr UINT kOutsideGuardIntervalMs = 25;

void EnableMenuHwndHostBackdrop(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    const BOOL enableBackdrop = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop)))) {
        return;
    }

    struct AccentPolicy {
        int state;
        DWORD flags;
        DWORD gradientColor;
        DWORD animationId;
    };
    struct WindowCompositionAttribData {
        DWORD attrib;
        PVOID pvData;
        SIZE_T cbData;
    };
    using FnSetWCA = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);
    static FnSetWCA fn = reinterpret_cast<FnSetWCA>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (fn) {
        AccentPolicy policy{5 /* AccentState::EnableHostBackdrop */, 2, 0, 0};
        WindowCompositionAttribData data{19 /* WCA_ACCENT_POLICY */, &policy, sizeof(policy)};
        fn(hwnd, &data);
    }
}

}  // namespace

ContextMenuWindow::~ContextMenuWindow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerOutsideClickGuard);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void ContextMenuWindow::ReleaseSurfaces() {
    if (m_shadow) m_shadow.Brush(nullptr);
    if (m_content) m_content.Brush(nullptr);
    m_shadowSurface = nullptr;
    m_contentSurface = nullptr;
    m_textFormat = nullptr;
}

void ContextMenuWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx) {
    m_hInst = hInst;
    m_host = &host;
    m_gfx = &gfx;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &ContextMenuWindow::WndProc;
    wc.lpszClassName = kMenuClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMenuClass,
                             L"MacDockMenu", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_hwnd) winrt::throw_last_error();

    EnableMenuHwndHostBackdrop(m_hwnd);

    const auto& c = host.GetCompositor();
    const auto desktopInterop = c.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
    winrt::check_hresult(desktopInterop->CreateDesktopWindowTarget(
        m_hwnd, TRUE,
        reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(
            winrt::put_abi(m_target))));

    m_root = c.CreateContainerVisual();
    m_root.RelativeSizeAdjustment({1.0f, 1.0f});
    m_target.Root(m_root);

    m_shadow = c.CreateSpriteVisual();
    m_plate = c.CreateContainerVisual();
    m_clipGeometry = c.CreateRoundedRectangleGeometry();
    m_plate.Clip(c.CreateGeometricClip(m_clipGeometry));

    m_backdrop = c.CreateSpriteVisual();
    m_backdrop.RelativeSizeAdjustment({1.0f, 1.0f});
    try {
        m_hostBackdrop = c.CreateHostBackdropBrush();
        m_backdropSupported = true;
    } catch (const winrt::hresult_error&) {
        m_backdropSupported = false;
    }

    m_tintBrush = c.CreateColorBrush();
    m_tint = c.CreateSpriteVisual();
    m_tint.RelativeSizeAdjustment({1.0f, 1.0f});
    m_tint.Brush(m_tintBrush);

    m_plate.Children().InsertAtTop(m_backdrop);
    m_plate.Children().InsertAtTop(m_tint);

    m_content = c.CreateSpriteVisual();

    m_root.Children().InsertAtTop(m_shadow);
    m_root.Children().InsertAtTop(m_plate);
    m_root.Children().InsertAtTop(m_content);
}

void ContextMenuWindow::RebuildBackdropBrush() {
    if (!m_host || !m_backdrop) return;
    bool glass = m_host->CanSampleBackdrop() && m_backdropSupported && m_theme.transparency && m_hostBackdrop;
    m_backdrop.IsVisible(glass);
    if (glass) {
        try {
            m_backdrop.Brush(RenderFx::CreateFrostedBackdropBrush(
                m_host->GetCompositor(), m_hostBackdrop, 28.0f * m_dpiScale, 1.94f));
        } catch (const winrt::hresult_error&) {
            m_backdrop.IsVisible(false);
            glass=false;
        }
    }

    const RgbaColor tint = m_theme.dark
                               ? (glass ? RgbaColor{26, 28, 34, 184} : RgbaColor{34, 36, 42, 253})
                               : (glass ? RgbaColor{248, 250, 255, 200} : RgbaColor{248, 249, 252, 253});
    m_tintBrush.Color(tint.ToWinRT());
}

void ContextMenuWindow::Show(int anchorScreenX, int anchorScreenY,
                             const std::vector<ContextMenuItem>& items, const Theme& theme,
                             float dpiScale, SelectCallback onSelect, ContextMenuSource source) {
    if (!m_hwnd || !m_gfx || items.empty()) return;

    m_navStack.clear();
    m_items = items;
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    if (HMONITOR anchorMon = MonitorFromPoint(POINT{anchorScreenX, anchorScreenY}, MONITOR_DEFAULTTONEAREST)) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(GetDpiForMonitor(anchorMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
            m_dpiScale = static_cast<float>(dx) / 96.0f;
        }
    }
    m_anchorScreenX = anchorScreenX;
    m_anchorScreenY = anchorScreenY;
    m_onSelect = std::move(onSelect);
    m_source = source;
    m_hoverIndex = -1;
    m_scrollYDip = 0.0f;

    // 创建与当前 DPI 匹配的文字排版格式（对齐 macOS HIG 13 DIP 正文，支持超长标题省略号裁剪）
    m_textFormat = FontManager::CreateTextFormat(m_gfx->DWriteFactory(), mac_hig::menu::textSize * m_dpiScale,
                                                 DWRITE_FONT_WEIGHT_NORMAL);
    if (m_textFormat) {
        m_textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        m_textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        winrt::com_ptr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(m_gfx->DWriteFactory()->CreateEllipsisTrimmingSign(m_textFormat.get(), ellipsis.put()))) {
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            m_textFormat->SetTrimming(&trim, ellipsis.get());
        }
    }

    m_visible = true;
    RebuildLayoutAndPosition(true);
    // P2-7：遵循 macOS 上下文菜单不夺焦惯例——仅当当前前台窗口已属于本线程时才切焦点支持键鼠，
    // 否则保持 SWP_NOACTIVATE 不抢占用户当前正在工作的应用焦点，避免任务栏闪烁与输入法抖动！
    const HWND fgHwnd = GetForegroundWindow();
    const bool ownThreadFg = fgHwnd && (GetWindowThreadProcessId(fgHwnd, nullptr) == GetCurrentThreadId());
    if (ownThreadFg) {
        SetFocus(m_hwnd);
    }
    m_outsideGuardPrevDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                             ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
    if (m_visible) {
        SetTimer(m_hwnd, kTimerOutsideClickGuard, kOutsideGuardIntervalMs, nullptr);
    }
    if (m_visible && m_onVisibilityChanged) {
        m_onVisibilityChanged(true, m_hwnd, m_source);
    }
}

void ContextMenuWindow::RebuildLayoutAndPosition(bool /*resetAnchor*/) {
    // 测量最宽文本与总高度
    float maxTextDip = 110.0f;
    float yDip = kPadYDip;
    m_itemRects.resize(m_items.size());
    bool hasSubmenu = false;
    int firstCheckedIdx = -1;

    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto& it = m_items[i];
        if (!it.children.empty()) hasSubmenu = true;
        if (it.checked && firstCheckedIdx < 0 && it.id != kNavBackItemId) {
            firstCheckedIdx = static_cast<int>(i);
        }
        const float h = it.separator ? kSepHeightDip : kRowHeightDip;
        m_itemRects[i] = {yDip, yDip + h};
        yDip += h;

        if (!it.separator && m_textFormat && !it.label.empty()) {
            winrt::com_ptr<IDWriteTextLayout> layout;
            if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                    it.label.c_str(), static_cast<UINT32>(it.label.size()), m_textFormat.get(),
                    340.0f * m_dpiScale, kRowHeightDip * m_dpiScale, layout.put())) &&
                layout) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                maxTextDip = std::max(maxTextDip, tm.width / m_dpiScale);
            }
        }
    }

    // 先获取当前显示器高度并校验 GetMonitorInfoW，安全夹紧高度防止超出低分辨率屏幕
    HMONITOR mon = MonitorFromPoint(POINT{m_anchorScreenX, m_anchorScreenY}, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }
    const float monH = static_cast<float>(mi.rcMonitor.bottom - mi.rcMonitor.top);
    const float monAvailHeightDip =
        (monH > 0.0f) ? std::max(120.0f, monH / m_dpiScale - 48.0f) : kMaxMenuHeightDip;

    const float rightExtraDip = hasSubmenu ? 36.0f : 22.0f;
    m_menuWidthDip = mathx::Clamp(std::ceil(maxTextDip + kPadXDip * 2.0f + kCheckColDip + rightExtraDip),
                                  mac_hig::menu::minWidth, mac_hig::menu::maxWidth);
    m_contentTotalHeightDip = std::ceil(yDip + kPadYDip);
    m_menuHeightDip = std::min(m_contentTotalHeightDip, monAvailHeightDip);
    m_maxScrollYDip = std::max(0.0f, m_contentTotalHeightDip - m_menuHeightDip);

    // 模块9 #5：根级右键菜单（如 Dock 空白处右键）严禁因下方勾选开关而自动把第 1 项「偏好设置…」滚出顶部！
    // 仅在展开子菜单长选择器列表（!m_navStack.empty()）时才自动滚至当前已选中项居中附近。
    if (!m_navStack.empty() && m_maxScrollYDip > 0.0f && firstCheckedIdx >= 0 &&
        static_cast<size_t>(firstCheckedIdx) < m_itemRects.size()) {
        const float targetCenter =
            (m_itemRects[firstCheckedIdx].topDip + m_itemRects[firstCheckedIdx].bottomDip) * 0.5f;
        m_scrollYDip = mathx::Clamp(targetCenter - m_menuHeightDip * 0.5f, 0.0f, m_maxScrollYDip);
    } else {
        m_scrollYDip = mathx::Clamp(m_scrollYDip, 0.0f, m_maxScrollYDip);
    }

    const float padPx = std::round(m_shadowPadDip * m_dpiScale);
    const float wPx = std::round(m_menuWidthDip * m_dpiScale);
    const float hPx = std::round(m_menuHeightDip * m_dpiScale);
    const int winW = static_cast<int>(wPx + padPx * 2.0f);
    const int winH = static_cast<int>(hPx + padPx * 2.0f);

    // 定位：优先锚定在点击点上方并居中，若在顶部菜单栏下方则自动向下展开，同时确保不溢出显示器可视范围

    int left = m_anchorScreenX - winW / 2;
    int top = m_anchorScreenY - static_cast<int>(hPx + padPx) - static_cast<int>(8.0f * m_dpiScale);
    const int marginPx = static_cast<int>(6.0f * m_dpiScale);

    if (top + static_cast<int>(padPx) < mi.rcMonitor.top + marginPx) {
        top = m_anchorScreenY - static_cast<int>(padPx) + static_cast<int>(8.0f * m_dpiScale);
    }
    const int minLeft = static_cast<int>(mi.rcMonitor.left + marginPx - padPx);
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcMonitor.right - marginPx - wPx - padPx));
    left = std::clamp(left, minLeft, maxLeft);
    const int minTop = static_cast<int>(mi.rcMonitor.top + marginPx - padPx);
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcMonitor.bottom - marginPx - hPx - padPx));
    top = std::clamp(top, minTop, maxTop);

    const float rPx = std::round(kCornerRadiusDip * m_dpiScale);
    m_clipGeometry.CornerRadius({rPx, rPx});
    m_clipGeometry.Size({wPx, hPx});
    m_plate.Offset({padPx, padPx, 0.0f});
    m_plate.Size({wPx, hPx});

    m_shadow.Offset({0.0f, 0.0f, 0.0f});
    m_shadow.Size({static_cast<float>(winW), static_cast<float>(winH)});

    m_content.Offset({padPx, padPx, 0.0f});
    m_content.Size({wPx, hPx});

    RebuildBackdropBrush();
    RedrawShadow();
    RedrawContent();

    if (IsIconic(m_hwnd)) {
        ShowWindow(m_hwnd, SW_RESTORE);
    }
    EnableMenuHwndHostBackdrop(m_hwnd);
    SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

void ContextMenuWindow::Hide() {
    if (!m_visible) return;
    const ContextMenuSource prevSource = m_source;
    m_visible = false;
    m_source = ContextMenuSource::None;
    m_hoverIndex = -1;
    m_outsideGuardPrevDown = false;
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerOutsideClickGuard);
        ShowWindow(m_hwnd, SW_HIDE);
    }
    ReleaseSurfaces();
    if (m_onVisibilityChanged) {
        m_onVisibilityChanged(false, m_hwnd, prevSource);
    }
}

void ContextMenuWindow::RedrawShadow() {
    const float padPx = std::round(m_shadowPadDip * m_dpiScale);
    const float wPx = std::round(m_menuWidthDip * m_dpiScale);
    const float hPx = std::round(m_menuHeightDip * m_dpiScale);
    const int winW = static_cast<int>(wPx + padPx * 2.0f);
    const int winH = static_cast<int>(hPx + padPx * 2.0f);

    if (!m_shadowSurface) {
        m_shadowSurface = m_host->CreateDrawingSurface(winW, winH);
        auto b = m_host->GetCompositor().CreateSurfaceBrush(m_shadowSurface);
        b.Stretch(wuc::CompositionStretch::Fill);
        m_shadow.Brush(b);
    } else {
        m_shadowSurface.Resize({winW, winH});
    }

    const float rPx = std::round(kCornerRadiusDip * m_dpiScale);
    winrt::com_ptr<ID2D1CommandList> cmd;
    if (auto* resCtx = m_gfx->ResourceContext()) {
        if (SUCCEEDED(resCtx->CreateCommandList(cmd.put())) && cmd) {
            resCtx->SetTarget(cmd.get());
            resCtx->BeginDraw();
            resCtx->Clear(D2D1::ColorF(0, 0, 0, 0));
            winrt::com_ptr<ID2D1SolidColorBrush> black;
            resCtx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), black.put());
            resCtx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(padPx, padPx, padPx + wPx, padPx + hPx), rPx, rPx),
                black.get());
            resCtx->EndDraw();
            resCtx->SetTarget(nullptr);
            cmd->Close();
        }
    }

    const float alpha = m_theme.dark ? 0.50f : 0.24f;
    m_host->Draw(m_shadowSurface, winW, winH, [&](ID2D1DeviceContext* ctx) {
        if (!cmd) return;
        winrt::com_ptr<ID2D1Effect> fx;
        if (SUCCEEDED(ctx->CreateEffect(CLSID_D2D1Shadow, fx.put())) && fx) {
            fx->SetInput(0, cmd.get());
            fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 4.5f * m_dpiScale);
            fx->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, alpha));
            fx->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_BALANCED);
            ctx->DrawImage(fx.get(), D2D1::Point2F(0.0f, 2.0f * m_dpiScale));
        }
    });
}

void ContextMenuWindow::RedrawContent() {
    const int wPx = std::max(1, static_cast<int>(std::round(m_menuWidthDip * m_dpiScale)));
    const int hPx = std::max(1, static_cast<int>(std::round(m_menuHeightDip * m_dpiScale)));

    if (!m_contentSurface) {
        m_contentSurface = m_host->CreateDrawingSurface(wPx, hPx);
        auto b = m_host->GetCompositor().CreateSurfaceBrush(m_contentSurface);
        b.Stretch(wuc::CompositionStretch::Fill);
        m_content.Brush(b);
    } else {
        m_contentSurface.Resize({wPx, hPx});
    }

    const float s = m_dpiScale;
    const float line = std::max(1.0f, std::round(1.0f * s));
    const float rPx = std::round(kCornerRadiusDip * s);

    m_host->Draw(m_contentSurface, wPx, hPx, [&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        // iOS 26 液态玻璃菜单外壳（无生硬黑线外框）
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, static_cast<float>(wPx),
                                                     static_cast<float>(hPx)),
                                    rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> sepBrush, textBrush, disabledBrush, whiteBrush;
        winrt::com_ptr<ID2D1SolidColorBrush> accentBrush, dangerBrush, dangerTextBrush;
        const D2D1_COLOR_F fgCol = m_theme.dark ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f)
                                                : D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.97f);
        const D2D1_COLOR_F sepCol = m_theme.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f)
                                                 : D2D1::ColorF(0.06f, 0.08f, 0.14f, 0.14f);
        ctx->CreateSolidColorBrush(sepCol, sepBrush.put());
        ctx->CreateSolidColorBrush(fgCol, textBrush.put());
        D2D1_COLOR_F disCol = fgCol;
        disCol.a *= 0.38f;
        ctx->CreateSolidColorBrush(disCol, disabledBrush.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), whiteBrush.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.88f), accentBrush.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.88f), dangerBrush.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1.0f, 105 / 255.0f, 97 / 255.0f, 1.0f)
                         : D2D1::ColorF(215 / 255.0f, 45 / 255.0f, 38 / 255.0f, 1.0f),
            dangerTextBrush.put());

        ctx->PushAxisAlignedClip(D2D1::RectF(0.0f, kPadYDip * s, static_cast<float>(wPx),
                                             static_cast<float>(hPx) - kPadYDip * s),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        for (size_t i = 0; i < m_items.size(); ++i) {
            const auto& it = m_items[i];
            const auto& rc = m_itemRects[i];
            const float top = (rc.topDip - m_scrollYDip) * s;
            const float bottom = (rc.bottomDip - m_scrollYDip) * s;
            if (bottom < 0.0f || top > static_cast<float>(hPx)) continue;

            if (it.separator) {
                const float midY = std::round((top + bottom) * 0.5f) + 0.5f;
                ctx->DrawLine(D2D1::Point2F(12.0f * s, midY), D2D1::Point2F(wPx - 12.0f * s, midY),
                              sepBrush.get(), line);
                continue;
            }

            const bool hovered = (static_cast<int>(i) == m_hoverIndex) && it.enabled;
            if (hovered) {
                const float padX = kPadXDip * s;
                LiquidGlass::DrawVibrantSelectionRow(
                    ctx, D2D1::RectF(padX, top + 1.0f * s, wPx - padX, bottom - 1.0f * s), 7.5f * s,
                    it.destructive, s);
            }

            ID2D1SolidColorBrush* fg = !it.enabled ? disabledBrush.get()
                                                   : (hovered ? whiteBrush.get()
                                                              : (it.destructive ? dangerTextBrush.get()
                                                                                : textBrush.get()));

            if (it.id == kNavBackItemId) {
                // 左箭头 ‹ 返回上一级
                const float cx = (kPadXDip + 9.0f) * s;
                const float cy = (top + bottom) * 0.5f;
                ctx->DrawLine(D2D1::Point2F(cx + 2.2f * s, cy - 3.8f * s),
                              D2D1::Point2F(cx - 2.2f * s, cy), fg, 1.6f * s);
                ctx->DrawLine(D2D1::Point2F(cx - 2.2f * s, cy),
                              D2D1::Point2F(cx + 2.2f * s, cy + 3.8f * s), fg, 1.6f * s);
            } else if (it.checked) {
                const float cx = (kPadXDip + 8.0f) * s;
                const float cy = (top + bottom) * 0.5f;
                ctx->DrawLine(D2D1::Point2F(cx - 3.5f * s, cy + 0.2f * s),
                              D2D1::Point2F(cx - 0.8f * s, cy + 3.0f * s), fg, 1.6f * s);
                ctx->DrawLine(D2D1::Point2F(cx - 0.8f * s, cy + 3.0f * s),
                              D2D1::Point2F(cx + 4.2f * s, cy - 3.2f * s), fg, 1.6f * s);
            }

            if (m_textFormat && !it.label.empty()) {
                const float textLeft = (kPadXDip + kCheckColDip + 4.0f) * s;
                const float rightMargin = (!it.children.empty() ? 24.0f : 12.0f) * s;
                const float textW = std::max(10.0f, wPx - textLeft - rightMargin);
                winrt::com_ptr<IDWriteTextLayout> layout;
                if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                        it.label.c_str(), static_cast<UINT32>(it.label.size()), m_textFormat.get(), textW,
                        bottom - top, layout.put())) &&
                    layout) {
                    ctx->DrawTextLayout(D2D1::Point2F(textLeft, top - 0.5f * s), layout.get(), fg,
                                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }

            if (!it.children.empty()) {
                // 右侧子菜单指示箭头 ›
                const float cx = wPx - 13.5f * s;
                const float cy = (top + bottom) * 0.5f;
                ctx->DrawLine(D2D1::Point2F(cx - 2.0f * s, cy - 3.6f * s),
                              D2D1::Point2F(cx + 2.2f * s, cy), fg, 1.5f * s);
                ctx->DrawLine(D2D1::Point2F(cx + 2.2f * s, cy),
                              D2D1::Point2F(cx - 2.0f * s, cy + 3.6f * s), fg, 1.5f * s);
            }
        }

        ctx->PopAxisAlignedClip();

        // 若当前列表可滚动，绘制右侧 macOS 极简半透明滚动条
        if (m_maxScrollYDip > 0.5f && m_contentTotalHeightDip > 1.0f) {
            const float trackTop = (kPadYDip + 4.0f) * s;
            const float trackBot = static_cast<float>(hPx) - (kPadYDip + 4.0f) * s;
            const float trackH = std::max(16.0f * s, trackBot - trackTop);
            const float thumbRatio = mathx::Clamp(m_menuHeightDip / m_contentTotalHeightDip, 0.08f, 0.92f);
            const float thumbH = std::max(18.0f * s, trackH * thumbRatio);
            const float scrollRatio = mathx::Clamp(m_scrollYDip / m_maxScrollYDip, 0.0f, 1.0f);
            const float thumbY = trackTop + (trackH - thumbH) * scrollRatio;
            const float thumbX = static_cast<float>(wPx) - 5.2f * s;
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(thumbX, thumbY, thumbX + 2.6f * s, thumbY + thumbH),
                                  1.3f * s, 1.3f * s),
                disabledBrush.get());
        }
    });
}

int ContextMenuWindow::HitTestItem(float dipX, float dipY) const {
    const float lx = dipX - m_shadowPadDip;
    const float ly = dipY - m_shadowPadDip;
    if (lx < 0.0f || lx > m_menuWidthDip || ly < kPadYDip || ly > m_menuHeightDip - kPadYDip) return -1;
    const float contentY = ly + m_scrollYDip;
    for (size_t i = 0; i < m_itemRects.size(); ++i) {
        if (contentY >= m_itemRects[i].topDip && contentY <= m_itemRects[i].bottomDip) {
            return (m_items[i].separator || !m_items[i].enabled) ? -1 : static_cast<int>(i);
        }
    }
    return -1;
}

void ContextMenuWindow::ActivateItem(int index) {
    if (index < 0 || static_cast<size_t>(index) >= m_items.size()) return;
    if (m_items[index].separator || !m_items[index].enabled) return;

    // 1. 返回上一级父菜单
    if (m_items[index].id == kNavBackItemId) {
        if (!m_navStack.empty()) {
            m_items = std::move(m_navStack.back().items);
            m_navStack.pop_back();
            m_hoverIndex = -1;
            m_scrollYDip = 0.0f;
            RebuildLayoutAndPosition(false);
        }
        return;
    }

    // 2. 展开下一级子菜单
    if (!m_items[index].children.empty()) {
        std::vector<ContextMenuItem> nextItems;
        ContextMenuItem backItem;
        backItem.id = kNavBackItemId;
        backItem.label = L"返回 · " + m_items[index].label;
        backItem.enabled = true;
        nextItems.push_back(std::move(backItem));
        nextItems.push_back(ContextMenuItem::Separator());
        for (const auto& ch : m_items[index].children) {
            nextItems.push_back(ch);
        }
        m_navStack.push_back({m_items[index].label, std::move(m_items)});
        m_items = std::move(nextItems);
        m_hoverIndex = -1;
        m_scrollYDip = 0.0f;
        RebuildLayoutAndPosition(false);
        return;
    }

    // 3. 触发叶子命令项
    const int id = m_items[index].id;
    auto cb = std::move(m_onSelect);
    Hide();
    if (cb) cb(id);
}

LRESULT CALLBACK ContextMenuWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ContextMenuWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ContextMenuWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ContextMenuWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ContextMenuWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CLOSE:
            Hide();
            return 0;

        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0) == SC_MINIMIZE || (wParam & 0xFFF0) == SC_CLOSE) {
                Hide();
                return 0;
            }
            break;

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                Hide();
            }
            return 0;

        case WM_DPICHANGED: {
            const float newDpi = static_cast<float>(HIWORD(wParam)) / 96.0f;
            if (newDpi >= 0.75f && std::fabs(newDpi - m_dpiScale) > 0.01f) {
                m_dpiScale = newDpi;
                if (m_gfx) {
                    m_textFormat = FontManager::CreateTextFormat(m_gfx->DWriteFactory(),
                                                                 mac_hig::menu::textSize * m_dpiScale,
                                                                 DWRITE_FONT_WEIGHT_NORMAL);
                    if (m_textFormat) {
                        m_textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        m_textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        m_textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        winrt::com_ptr<IDWriteInlineObject> ellipsis;
                        if (SUCCEEDED(m_gfx->DWriteFactory()->CreateEllipsisTrimmingSign(m_textFormat.get(),
                                                                                         ellipsis.put()))) {
                            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                            m_textFormat->SetTrimming(&trim, ellipsis.get());
                        }
                    }
                }
                if (m_visible) {
                    RebuildLayoutAndPosition(false);
                }
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerOutsideClickGuard) {
                if (!m_visible) {
                    KillTimer(hwnd, kTimerOutsideClickGuard);
                    return 0;
                }
                // 不夺焦模式下同步支持 Esc 即时关闭菜单（仅在菜单可见期间检测，零全局钩子）
                if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                    Hide();
                    return 0;
                }
                const bool anyBtnDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                        ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
                const bool newlyPressed = anyBtnDown && !m_outsideGuardPrevDown;
                m_outsideGuardPrevDown = anyBtnDown;
                if (newlyPressed) {
                    POINT pt{};
                    RECT wr{};
                    if (GetCursorPos(&pt) && GetWindowRect(m_hwnd, &wr) && !PtInRect(&wr, pt)) {
                        Hide();
                    }
                }
            }
            return 0;

        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestItem(dipX, dipY);
            if (hit != m_hoverIndex) {
                m_hoverIndex = hit;
                RedrawContent();
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (m_maxScrollYDip > 0.0f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const float stepDip = kRowHeightDip * 2.5f * (static_cast<float>(-delta) / 120.0f);
                const float nextScroll = mathx::Clamp(m_scrollYDip + stepDip, 0.0f, m_maxScrollYDip);
                if (std::fabs(nextScroll - m_scrollYDip) > 0.1f) {
                    m_scrollYDip = nextScroll;
                    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ScreenToClient(hwnd, &pt);
                    m_hoverIndex = HitTestItem(static_cast<float>(pt.x) / m_dpiScale,
                                               static_cast<float>(pt.y) / m_dpiScale);
                    RedrawContent();
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (m_hoverIndex != -1) {
                m_hoverIndex = -1;
                RedrawContent();
            }
            return 0;

        case WM_LBUTTONUP: {
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTestItem(dipX, dipY);
            if (hit >= 0) {
                ActivateItem(hit);
            } else {
                Hide();
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            if ((wParam == VK_LEFT || wParam == VK_BACK) && !m_navStack.empty()) {
                m_items = std::move(m_navStack.back().items);
                m_navStack.pop_back();
                m_hoverIndex = -1;
                m_scrollYDip = 0.0f;
                RebuildLayoutAndPosition(false);
                return 0;
            }
            if (wParam == VK_RIGHT && m_hoverIndex >= 0 &&
                static_cast<size_t>(m_hoverIndex) < m_items.size() &&
                !m_items[m_hoverIndex].children.empty()) {
                ActivateItem(m_hoverIndex);
                return 0;
            }
            if (wParam == VK_DOWN || wParam == VK_UP) {
                const int dir = (wParam == VK_DOWN) ? 1 : -1;
                const int n = static_cast<int>(m_items.size());
                int cur = (m_hoverIndex < 0) ? (dir > 0 ? -1 : n) : m_hoverIndex;
                for (int step = 0; step < n; ++step) {
                    cur = (cur + dir + n) % n;
                    if (!m_items[cur].separator && m_items[cur].enabled) {
                        m_hoverIndex = cur;
                        if (m_maxScrollYDip > 0.0f && static_cast<size_t>(cur) < m_itemRects.size()) {
                            if (m_itemRects[cur].topDip < m_scrollYDip + kPadYDip) {
                                m_scrollYDip = std::max(0.0f, m_itemRects[cur].topDip - kPadYDip);
                            } else if (m_itemRects[cur].bottomDip > m_scrollYDip + m_menuHeightDip - kPadYDip) {
                                m_scrollYDip = std::min(m_maxScrollYDip,
                                                        m_itemRects[cur].bottomDip - m_menuHeightDip + kPadYDip);
                            }
                        }
                        RedrawContent();
                        break;
                    }
                }
                return 0;
            }
            if (wParam == VK_RETURN && m_hoverIndex >= 0) {
                ActivateItem(m_hoverIndex);
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
