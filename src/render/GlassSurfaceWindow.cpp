#include "pch.h"

#include "core/MathUtil.h"
#include "render/BackdropEffects.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GlassSurfaceWindow.h"
#include "render/GraphicsDevice.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

enum class AccentState : int {
    Disabled = 0,
    EnableBlurBehind = 3,
    EnableAcrylicBlurBehind = 4,
    EnableHostBackdrop = 5,
};

struct AccentPolicy {
    AccentState state = AccentState::Disabled;
    DWORD flags = 0;
    DWORD gradientColor = 0;  // AABBGGRR
    DWORD animationId = 0;
};

struct WindowCompositionAttribData {
    DWORD attrib = 19;  // WCA_ACCENT_POLICY
    PVOID pvData = nullptr;
    SIZE_T cbData = 0;
};

void EnableHwndHostBackdrop(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    const BOOL enableBackdrop = TRUE;
    const HRESULT hr =
        DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    if (SUCCEEDED(hr)) return;

    // 仅在旧版 Windows 10 不支持 DWMWA_USE_HOSTBACKDROPBRUSH 时才回退 WCA，避免与 Win11 24H2/25H2 DWM 冲突
    using FnSetWCA = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);
    static FnSetWCA fn = reinterpret_cast<FnSetWCA>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (fn) {
        AccentPolicy policy{AccentState::EnableHostBackdrop, 2, 0, 0};
        WindowCompositionAttribData data{19, &policy, sizeof(policy)};
        fn(hwnd, &data);
    }
}

void SetHwndBlurBehind(HWND hwnd, bool enable, bool useAcrylic, uint32_t abgrTint) {
    if (!hwnd || !IsWindow(hwnd)) return;
    using FnSetWCA = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);
    static FnSetWCA fn = reinterpret_cast<FnSetWCA>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!fn) return;

    AccentPolicy policy{};
    if (enable) {
        policy.state = useAcrylic ? AccentState::EnableAcrylicBlurBehind : AccentState::EnableBlurBehind;
        policy.flags = 2;  // 全窗口模糊，不绘制生硬系统外框
        policy.gradientColor = abgrTint;
    } else {
        policy.state = AccentState::Disabled;
    }
    WindowCompositionAttribData data{19, &policy, sizeof(policy)};
    fn(hwnd, &data);
}

}  // namespace

void GlassSurfaceWindow::Attach(HWND hwnd, CompositionHost& host, GraphicsDevice& gfx,
                                bool targetTopmost) {
    m_hwnd = hwnd;
    m_host = &host;
    m_gfx = &gfx;

    EnableHwndHostBackdrop(hwnd);

    const auto& c = host.GetCompositor();
    const auto desktopInterop = c.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
    winrt::check_hresult(desktopInterop->CreateDesktopWindowTarget(
        hwnd, targetTopmost ? TRUE : FALSE,
        reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(
            winrt::put_abi(m_target))));

    m_root = c.CreateContainerVisual();
    m_root.RelativeSizeAdjustment({1.0f, 1.0f});
    m_target.Root(m_root);

    m_cardVisual = c.CreateContainerVisual();
    m_cardVisual.RelativeSizeAdjustment({1.0f, 1.0f});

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

    m_noise = c.CreateSpriteVisual();
    m_noise.RelativeSizeAdjustment({1.0f, 1.0f});
    m_noise.Opacity(0.011f);
    m_noise.IsVisible(false);

    m_plate.Children().InsertAtTop(m_backdrop);
    m_plate.Children().InsertAtTop(m_tint);
    m_plate.Children().InsertAtTop(m_noise);

    m_foreground = c.CreateSpriteVisual();
    m_foreground.Clip(c.CreateGeometricClip(m_clipGeometry));

    m_cardVisual.Children().InsertAtTop(m_shadow);
    m_cardVisual.Children().InsertAtTop(m_plate);
    m_cardVisual.Children().InsertAtTop(m_foreground);
    m_root.Children().InsertAtTop(m_cardVisual);
}

void GlassSurfaceWindow::SetCardTransform(float offsetXPx, float offsetYPx, float scale, float opacity) {
    if (!m_cardVisual) return;
    const float sc = mathx::Clamp(scale, 0.5f, 1.5f);
    const bool unityScale = std::fabs(sc - 1.0f) < 0.001f;
    const float effSc = unityScale ? 1.0f : sc;
    const float effOffX = unityScale ? std::round(offsetXPx) : offsetXPx;
    const float effOffY = unityScale ? std::round(offsetYPx) : offsetYPx;
    m_cardVisual.CenterPoint({static_cast<float>(m_winWidthPx) * 0.5f,
                              static_cast<float>(m_winHeightPx) * 0.5f, 0.0f});
    m_cardVisual.Scale({effSc, effSc, 1.0f});
    m_cardVisual.Offset({effOffX, effOffY, 0.0f});
    m_cardVisual.Opacity(mathx::Clamp(opacity, 0.0f, 1.0f));
}

void GlassSurfaceWindow::ConfigureCard(float cardWidthDip, float cardHeightDip, float shadowPadDip,
                                       float cornerRadiusDip, float dpiScale, const Theme& theme,
                                       float blurSigmaDip, float tintAlphaOverride, bool useThemeTintRgb) {
    m_fullWindow = false;
    m_menuBarMode = false;
    m_useThemeTintRgb = useThemeTintRgb;
    // Settings and search may be fitted below 96 DPI on a small work area.
    m_dpiScale = std::max(0.01f, dpiScale);
    m_theme = theme;
    m_blurSigmaDip = blurSigmaDip;
    m_cornerRadiusDip = cornerRadiusDip;
    m_tintAlphaOverride = tintAlphaOverride;

    m_shadowPadPx = std::round(shadowPadDip * m_dpiScale);
    m_cardWidthPx = std::max(1.0f, std::round(cardWidthDip * m_dpiScale));
    m_cardHeightPx = std::max(1.0f, std::round(cardHeightDip * m_dpiScale));
    m_winWidthPx = static_cast<int>(m_cardWidthPx + m_shadowPadPx * 2.0f);
    m_winHeightPx = static_cast<int>(m_cardHeightPx + m_shadowPadPx * 2.0f);
    m_fgWidthPx = static_cast<int>(m_cardWidthPx);
    m_fgHeightPx = static_cast<int>(m_cardHeightPx);

    const float rPx = std::round(cornerRadiusDip * m_dpiScale);
    m_clipGeometry.CornerRadius({rPx, rPx});
    m_clipGeometry.Size({m_cardWidthPx, m_cardHeightPx});

    m_plate.Offset({m_shadowPadPx, m_shadowPadPx, 0.0f});
    m_plate.Size({m_cardWidthPx, m_cardHeightPx});

    m_shadow.IsVisible(m_shadowPadPx > 0.5f);
    m_shadow.Offset({0.0f, 0.0f, 0.0f});
    m_shadow.Size({static_cast<float>(m_winWidthPx), static_cast<float>(m_winHeightPx)});

    m_foreground.Offset({m_shadowPadPx, m_shadowPadPx, 0.0f});
    m_foreground.Size({m_cardWidthPx, m_cardHeightPx});

    if (!m_fgSurface) {
        m_fgSurface = m_host->CreateDrawingSurface(m_fgWidthPx, m_fgHeightPx);
        auto b = m_host->GetCompositor().CreateSurfaceBrush(m_fgSurface);
        b.Stretch(wuc::CompositionStretch::Fill);
        m_foreground.Brush(b);
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    } else if (m_fgAllocatedW != m_fgWidthPx || m_fgAllocatedH != m_fgHeightPx) {
        m_fgSurface.Resize({m_fgWidthPx, m_fgHeightPx});
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    }

    RebuildBackdropBrush();
    if (m_shadowPadPx > 0.5f) {
        if (!m_shadowSurface || m_lastShadowWinW != m_winWidthPx || m_lastShadowWinH != m_winHeightPx ||
            std::fabs(m_lastShadowRadPx - rPx) > 0.2f || m_lastShadowDark != m_theme.dark) {
            RedrawShadow();
            m_lastShadowWinW = m_winWidthPx;
            m_lastShadowWinH = m_winHeightPx;
            m_lastShadowRadPx = rPx;
            m_lastShadowDark = m_theme.dark;
        }
    }
}

void GlassSurfaceWindow::ConfigureFullWindow(int widthPx, int heightPx, float dpiScale, const Theme& theme,
                                             float blurSigmaDip, float darkAlpha, bool useThemeTintRgb) {
    m_fullWindow = true;
    m_menuBarMode = false;
    m_useThemeTintRgb = useThemeTintRgb;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_blurSigmaDip = blurSigmaDip;
    m_cornerRadiusDip = 0.0f;
    m_tintAlphaOverride = darkAlpha;

    m_shadowPadPx = 0.0f;
    m_winWidthPx = std::max(1, widthPx);
    m_winHeightPx = std::max(1, heightPx);
    m_cardWidthPx = static_cast<float>(m_winWidthPx);
    m_cardHeightPx = static_cast<float>(m_winHeightPx);
    m_fgWidthPx = m_winWidthPx;
    m_fgHeightPx = m_winHeightPx;

    m_clipGeometry.CornerRadius({0.0f, 0.0f});
    m_clipGeometry.Size({m_cardWidthPx, m_cardHeightPx});
    m_plate.Offset({0.0f, 0.0f, 0.0f});
    m_plate.Size({m_cardWidthPx, m_cardHeightPx});
    m_shadow.IsVisible(false);
    m_foreground.Offset({0.0f, 0.0f, 0.0f});
    m_foreground.Size({m_cardWidthPx, m_cardHeightPx});

    if (!m_fgSurface) {
        m_fgSurface = m_host->CreateDrawingSurface(m_fgWidthPx, m_fgHeightPx);
        auto b = m_host->GetCompositor().CreateSurfaceBrush(m_fgSurface);
        b.Stretch(wuc::CompositionStretch::Fill);
        m_foreground.Brush(b);
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    } else if (m_fgAllocatedW != m_fgWidthPx || m_fgAllocatedH != m_fgHeightPx) {
        m_fgSurface.Resize({m_fgWidthPx, m_fgHeightPx});
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    }

    RebuildBackdropBrush();
}

void GlassSurfaceWindow::ConfigureMenuBar(int widthPx, int heightPx, float dpiScale, const Theme& theme,
                                          float barOpacity) {
    m_fullWindow = true;
    m_menuBarMode = true;
    m_useThemeTintRgb = false;
    m_menuBarHasCustomState = false;
    m_lastMbValid = false;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_blurSigmaDip = 28.0f;
    m_cornerRadiusDip = 0.0f;
    m_tintAlphaOverride = mathx::Clamp(barOpacity, 0.0f, 0.85f);

    if (m_hwnd) {
        EnableHwndHostBackdrop(m_hwnd);
    }

    m_shadowPadPx = 0.0f;
    m_winWidthPx = std::max(1, widthPx);
    m_winHeightPx = std::max(1, heightPx);
    m_cardWidthPx = static_cast<float>(m_winWidthPx);
    m_cardHeightPx = static_cast<float>(m_winHeightPx);
    m_fgWidthPx = m_winWidthPx;
    m_fgHeightPx = m_winHeightPx;

    m_clipGeometry.CornerRadius({0.0f, 0.0f});
    m_clipGeometry.Size({m_cardWidthPx, m_cardHeightPx});
    m_plate.Offset({0.0f, 0.0f, 0.0f});
    m_plate.Size({m_cardWidthPx, m_cardHeightPx});
    m_shadow.IsVisible(false);
    m_foreground.Offset({0.0f, 0.0f, 0.0f});
    m_foreground.Size({m_cardWidthPx, m_cardHeightPx});

    if (!m_fgSurface) {
        m_fgSurface = m_host->CreateDrawingSurface(m_fgWidthPx, m_fgHeightPx);
        auto b = m_host->GetCompositor().CreateSurfaceBrush(m_fgSurface);
        b.Stretch(wuc::CompositionStretch::Fill);
        m_foreground.Brush(b);
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    } else if (m_fgAllocatedW != m_fgWidthPx || m_fgAllocatedH != m_fgHeightPx) {
        m_fgSurface.Resize({m_fgWidthPx, m_fgHeightPx});
        m_fgAllocatedW = m_fgWidthPx;
        m_fgAllocatedH = m_fgHeightPx;
    }

    RebuildBackdropBrush();
}

void GlassSurfaceWindow::SetMenuBarBackdropState(bool enableBlur, RgbaColor tint, float barOpacity,
                                                 float customBlurSigmaDip) {
    if (!m_menuBarMode || !m_hwnd) return;
    if (barOpacity >= 0.0f) {
        m_tintAlphaOverride = mathx::Clamp(barOpacity, 0.0f, 0.85f);
    }
    m_menuBarCustomBlur = enableBlur;
    m_menuBarCustomTint = tint;
    m_menuBarCustomSigmaDip = customBlurSigmaDip;
    m_menuBarHasCustomState = true;

    // 关键修复（根治 Finder 栏设置透明度后自动变黑）：
    // 严禁在每次更新透明度时无条件发送 WCA_ACCENT_POLICY=ACCENT_DISABLED，否则在 Win10/Win11 24H2+
    // 会撤销 DWMWA_USE_HOSTBACKDROPBRUSH 授权导致 HostBackdropBrush 采样输出纯黑！
    // 仅在之前确实开启过旧版 WCA 回退模糊时才关闭一次，并立即重新启用 HostBackdrop。
    if (m_wcaBlurActive) {
        SetHwndBlurBehind(m_hwnd, false, false, 0);
        m_wcaBlurActive = false;
        EnableHwndHostBackdrop(m_hwnd);
    }

    const float op = mathx::Clamp(m_tintAlphaOverride, 0.0f, 0.85f);
    const bool hasCustomSigma = (customBlurSigmaDip >= 0.0f);
    const bool wantBlur = enableBlur && m_host && m_host->CanSampleBackdrop() && m_theme.transparency &&
                          (hasCustomSigma ? (customBlurSigmaDip > 0.5f) : (op > 0.001f));
    if (wantBlur) {
        if (m_backdropSupported && m_hostBackdrop && m_host) {
            const float sigmaPx = hasCustomSigma
                                      ? std::max(1.5f, customBlurSigmaDip * m_dpiScale)
                                      : std::max(3.0f, (5.0f + op * 28.0f) * m_dpiScale);
            const float backdropOp = hasCustomSigma
                                         ? mathx::Clamp(customBlurSigmaDip / 6.0f, 0.0f, 1.0f)
                                         : mathx::Clamp(op / 0.14f, 0.0f, 1.0f);
            const bool needRebuildBrush =
                !m_lastMbValid || !m_lastMbBlur || std::fabs(m_lastMbSigmaPx - sigmaPx) > 0.35f;
            if (needRebuildBrush) {
                try {
                    m_backdrop.Brush(RenderFx::CreateFrostedBackdropBrush(
                        m_host->GetCompositor(), m_hostBackdrop, sigmaPx, 1.95f));
                    m_lastMbValid = true;
                    m_lastMbBlur = true;
                    m_lastMbSigmaPx = sigmaPx;
                } catch (const winrt::hresult_error&) {
                    try {
                        m_backdrop.Brush(RenderFx::CreateSimpleBlurBackdropBrush(
                            m_host->GetCompositor(), m_hostBackdrop, sigmaPx));
                        m_lastMbValid = true;
                        m_lastMbBlur = true;
                        m_lastMbSigmaPx = sigmaPx;
                    } catch (const winrt::hresult_error&) {
                        m_backdrop.Brush(nullptr);
                        m_backdrop.IsVisible(false);
                        m_lastMbValid = false;
                        m_lastMbBlur = false;
                        if (m_noise) m_noise.IsVisible(false);
                    }
                }
            }
            if (m_lastMbBlur) {
                m_backdrop.Opacity(backdropOp);
                m_backdrop.IsVisible(true);
                EnsureMicroNoise();
                if (m_noise) {
                    const float noiseScale = hasCustomSigma
                                                 ? mathx::Clamp(customBlurSigmaDip / 14.0f, 0.0f, 1.0f)
                                                 : mathx::Clamp(op / 0.16f, 0.0f, 1.0f);
                    m_noise.Opacity(0.011f * noiseScale);
                    m_noise.IsVisible(true);
                }
            }
        } else {
            m_backdrop.IsVisible(false);
            m_backdrop.Brush(nullptr);
            m_lastMbValid = true;
            m_lastMbBlur = false;
            if (m_noise) m_noise.IsVisible(false);
            if (op >= 0.08f || (hasCustomSigma && customBlurSigmaDip >= 4.0f)) {
                SetHwndBlurBehind(m_hwnd, true, false, 0);
                m_wcaBlurActive = true;
            }
        }
    } else {
        m_backdrop.IsVisible(false);
        m_backdrop.Brush(nullptr);
        m_lastMbValid = true;
        m_lastMbBlur = false;
        if (m_noise) m_noise.IsVisible(false);
    }

    if (m_tintBrush) {
        m_tintBrush.Color(tint.ToWinRT());
    }
}

void GlassSurfaceWindow::ReapplyWindowBlurAccent() {
    if (!m_menuBarMode || !m_hwnd) return;
    EnableHwndHostBackdrop(m_hwnd);
    m_lastMbValid = false;
    if (m_menuBarHasCustomState) {
        SetMenuBarBackdropState(m_menuBarCustomBlur, m_menuBarCustomTint, m_tintAlphaOverride,
                                m_menuBarCustomSigmaDip);
        return;
    }
    const auto a = static_cast<uint8_t>(std::lround(mathx::Clamp(m_tintAlphaOverride, 0.0f, 0.85f) * 255.0f));
    const RgbaColor ft = m_theme.dark ? RgbaColor{22, 26, 36, a} : RgbaColor{250, 252, 255, a};
    SetMenuBarBackdropState(m_tintAlphaOverride > 0.001f, ft, m_tintAlphaOverride);
}

void GlassSurfaceWindow::ApplyTheme(const Theme& theme, float tintAlphaOverride) {
    m_theme = theme;
    if (tintAlphaOverride >= 0.0f) m_tintAlphaOverride = tintAlphaOverride;
    RebuildBackdropBrush();
    if (!m_fullWindow && m_shadowPadPx > 0.5f && m_lastShadowDark != m_theme.dark) {
        RedrawShadow();
        m_lastShadowDark = m_theme.dark;
    }
}

void GlassSurfaceWindow::ReleaseSurfaces() {
    if (m_foreground) m_foreground.Brush(nullptr);
    if (m_shadow) m_shadow.Brush(nullptr);
    if (m_backdrop) m_backdrop.Brush(nullptr);
    if (m_noise) {
        m_noise.Brush(nullptr);
        m_noise.IsVisible(false);
    }
    m_fgSurface = nullptr;
    m_shadowSurface = nullptr;
    m_noiseSurface = nullptr;
    m_fgAllocatedW = 0;
    m_fgAllocatedH = 0;
    m_lastBgValid = false;
    m_lastMbValid = false;
    m_lastShadowWinW = 0;
    m_lastShadowWinH = 0;
}

void GlassSurfaceWindow::EnsureMicroNoise() {
    if (!m_host || !m_noise || m_noiseSurface) return;
    constexpr int kNoiseDim = 128;
    m_noiseSurface = m_host->CreateDrawingSurface(kNoiseDim, kNoiseDim);
    auto sb = m_host->GetCompositor().CreateSurfaceBrush(m_noiseSurface);
    // 使用 UniformToFill 避免宽扁/竖长毛玻璃卡片把微颗粒拉伸成拉丝横纹
    sb.Stretch(wuc::CompositionStretch::UniformToFill);
    m_noise.Brush(sb);

    m_host->Draw(m_noiseSurface, kNoiseDim, kNoiseDim, [](ID2D1DeviceContext* ctx) {
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        winrt::com_ptr<ID2D1SolidColorBrush> wb, db;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f), wb.put())) || !wb) return;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.48f), db.put())) || !db) return;
        uint32_t seed = 0x9E3779B9u;
        for (int y = 0; y < kNoiseDim; y += 2) {
            for (int x = 0; x < kNoiseDim; x += 2) {
                seed ^= seed << 13;
                seed ^= seed >> 17;
                seed ^= seed << 5;
                if ((seed & 3u) == 0u) {
                    ctx->FillRectangle(D2D1::RectF(static_cast<float>(x), static_cast<float>(y),
                                                   static_cast<float>(x + 1), static_cast<float>(y + 1)),
                                       ((seed & 4u) != 0u) ? wb.get() : db.get());
                }
            }
        }
    });
}

void GlassSurfaceWindow::RebuildBackdropBrush() {
    if (!m_host || !m_backdrop) return;

    if (m_menuBarMode) {
        if (m_menuBarHasCustomState) {
            SetMenuBarBackdropState(m_menuBarCustomBlur, m_menuBarCustomTint, m_tintAlphaOverride,
                                    m_menuBarCustomSigmaDip);
            return;
        }
        ReapplyWindowBlurAccent();
        return;
    }

    const bool hideForZeroAlpha = (m_tintAlphaOverride >= 0.0f && m_tintAlphaOverride < 0.012f);
    const bool glass = !hideForZeroAlpha && m_host && m_host->CanSampleBackdrop() && m_backdropSupported && m_theme.transparency && m_hostBackdrop &&
                       (m_blurSigmaDip > 0.5f);
    // 当显式启用折射模糊 (m_blurSigmaDip >= 4.0) 且非零透明时（如纯液态玻璃卡片低底色 0.035~0.12），保持 100% 折射清晰度，
    // 仅在全透明无模糊卡片 (hideForZeroAlpha 或 m_blurSigmaDip <= 0.5) 时完全隐藏背景模糊与投影！
    const float backdropOp =
        (m_blurSigmaDip >= 4.0f)
            ? 1.0f
            : ((m_tintAlphaOverride >= 0.0f && m_tintAlphaOverride < 0.14f)
                   ? mathx::Clamp(m_tintAlphaOverride / 0.14f, 0.0f, 1.0f)
                   : 1.0f);
    if (m_shadow) {
        m_shadow.IsVisible(!m_fullWindow && !hideForZeroAlpha && (m_shadowPadPx > 0.5f));
    }
    const float sigmaPx = std::max(2.0f, m_blurSigmaDip) * m_dpiScale;
    const bool wantBackdropVisible = glass && (backdropOp > 0.01f);
    const bool needRebuildBrush = !m_lastBgValid || (m_lastBgGlass != wantBackdropVisible) ||
                                  (wantBackdropVisible && std::fabs(m_lastBgSigmaPx - sigmaPx) > 0.35f);

    m_backdrop.Opacity(glass ? backdropOp : 0.0f);
    m_backdrop.IsVisible(wantBackdropVisible);
    if (wantBackdropVisible) {
        if (needRebuildBrush) {
            try {
                m_backdrop.Brush(RenderFx::CreateFrostedBackdropBrush(
                    m_host->GetCompositor(), m_hostBackdrop, sigmaPx, 1.88f));
                m_lastBgValid = true;
                m_lastBgGlass = true;
                m_lastBgSigmaPx = sigmaPx;
                m_lastBgBackdropOp = backdropOp;
            } catch (const winrt::hresult_error&) {
                try {
                    m_backdrop.Brush(RenderFx::CreateSimpleBlurBackdropBrush(
                        m_host->GetCompositor(), m_hostBackdrop, sigmaPx));
                    m_lastBgValid = true;
                    m_lastBgGlass = true;
                    m_lastBgSigmaPx = sigmaPx;
                    m_lastBgBackdropOp = backdropOp;
                } catch (const winrt::hresult_error&) {
                    m_backdrop.Brush(nullptr);
                    m_backdrop.IsVisible(false);
                    m_lastBgValid = false;
                    m_lastBgGlass = false;
                }
            }
        }
        if (m_lastBgGlass) {
            EnsureMicroNoise();
            if (m_noise) {
                m_noise.Opacity(0.011f * backdropOp);
                m_noise.IsVisible(true);
            }
        } else if (m_noise) {
            m_noise.IsVisible(false);
        }
    } else {
        if (needRebuildBrush) {
            m_backdrop.Brush(nullptr);
            m_lastBgValid = true;
            m_lastBgGlass = false;
            m_lastBgSigmaPx = 0.0f;
            m_lastBgBackdropOp = 0.0f;
        }
        if (m_noise) m_noise.IsVisible(false);
    }

    if (m_fullWindow) {
        const auto a = static_cast<uint8_t>(std::lround(mathx::Clamp(m_tintAlphaOverride, 0.0f, 0.90f) * 255.0f));
        const RgbaColor ft = m_useThemeTintRgb
                                 ? RgbaColor{m_theme.tint.r, m_theme.tint.g, m_theme.tint.b, a}
                                 : (m_theme.dark ? RgbaColor{12, 15, 24, a} : RgbaColor{242, 246, 254, a});
        m_tintBrush.Color(ft.ToWinRT());
        return;
    }

    // 关键修复：节能模式或透明降级下保持优雅半透明（而非 238/255 的死黑实心砖块），WS_EX_NOREDIRECTIONBITMAP 窗口原生透出壁纸！
    uint8_t alpha = glass ? (m_theme.dark ? 112 : 138) : (m_theme.dark ? 156 : 168);
    if (m_tintAlphaOverride >= 0.0f) {
        const float effAlpha = (!glass && !hideForZeroAlpha)
                                   ? mathx::Clamp(std::max(m_tintAlphaOverride, 0.18f), 0.0f, 0.88f)
                                   : mathx::Clamp(m_tintAlphaOverride, 0.0f, 0.96f);
        alpha = static_cast<uint8_t>(std::lround(effAlpha * 255.0f));
    }
    // A missing or failed backdrop must not leave a transparent text panel.
    // A deliberate clear launchpad / zero-alpha surface stays clear.
    if (!hideForZeroAlpha && m_blurSigmaDip>0.5f && (!glass || !m_lastBgGlass)) {
        if (!m_theme.transparency) alpha=255;
        else if (m_tintAlphaOverride>=0.40f || m_tintAlphaOverride<0.0f)
            alpha=std::max<uint8_t>(alpha,m_theme.dark ? 245 : 246);
        else alpha=std::max<uint8_t>(alpha,m_theme.dark ? 145 : 128);
    }
    const RgbaColor tint = m_useThemeTintRgb
                               ? RgbaColor{m_theme.tint.r, m_theme.tint.g, m_theme.tint.b, alpha}
                               : (m_theme.dark ? RgbaColor{27, 29, 34, alpha} : RgbaColor{247, 249, 253, alpha});
    m_tintBrush.Color(tint.ToWinRT());
}

void GlassSurfaceWindow::RedrawShadow() {
    if (!m_host || !m_gfx || m_winWidthPx <= 0 || m_winHeightPx <= 0) return;

    try {
        if (!m_shadowSurface) {
            m_shadowSurface = m_host->CreateDrawingSurface(m_winWidthPx, m_winHeightPx);
            auto b = m_host->GetCompositor().CreateSurfaceBrush(m_shadowSurface);
            b.Stretch(wuc::CompositionStretch::Fill);
            m_shadow.Brush(b);
        } else {
            m_shadowSurface.Resize({m_winWidthPx, m_winHeightPx});
        }
    } catch (const winrt::hresult_error& e) {
        m_host->NoteFailure(e.code().value);
        return;
    }

    const float rPx = std::round(m_cornerRadiusDip * m_dpiScale);
    winrt::com_ptr<ID2D1CommandList> cmd;
    if (auto* resCtx = m_gfx->ResourceContext()) {
        if (SUCCEEDED(resCtx->CreateCommandList(cmd.put())) && cmd) {
            resCtx->SetTarget(cmd.get());
            resCtx->BeginDraw();
            resCtx->Clear(D2D1::ColorF(0, 0, 0, 0));
            winrt::com_ptr<ID2D1SolidColorBrush> black;
            if (SUCCEEDED(resCtx->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), black.put())) && black) {
                resCtx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(m_shadowPadPx, m_shadowPadPx, m_shadowPadPx + m_cardWidthPx,
                                                  m_shadowPadPx + m_cardHeightPx),
                                      rPx, rPx),
                    black.get());
            }
            const HRESULT endHr = resCtx->EndDraw();
            resCtx->SetTarget(nullptr);
            if (FAILED(endHr)) {
                m_host->NoteFailure(endHr);
                return;
            }
            cmd->Close();
        }
    }

    const float alpha = m_theme.dark ? 0.50f : 0.24f;
    m_host->Draw(m_shadowSurface, m_winWidthPx, m_winHeightPx, [&](ID2D1DeviceContext* ctx) {
        if (!cmd) return;
        winrt::com_ptr<ID2D1Effect> fx;
        if (SUCCEEDED(ctx->CreateEffect(CLSID_D2D1Shadow, fx.put())) && fx) {
            fx->SetInput(0, cmd.get());
            fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 4.8f * m_dpiScale);
            fx->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, alpha));
            fx->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_BALANCED);
            ctx->DrawImage(fx.get(), D2D1::Point2F(0.0f, 2.2f * m_dpiScale));
        }
    });
}

winrt::com_ptr<IDWriteTextFormat> GlassSurfaceWindow::CreateTextFormat(float sizeDip,
                                                                       DWRITE_FONT_WEIGHT weight,
                                                                       DWRITE_TEXT_ALIGNMENT hAlign,
                                                                       bool ellipsis) const {
    winrt::com_ptr<IDWriteTextFormat> fmt;
    if (!m_gfx || !m_gfx->DWriteFactory()) return fmt;

    fmt = FontManager::CreateTextFormat(m_gfx->DWriteFactory(), sizeDip * m_dpiScale, weight,
                                        DWRITE_FONT_STYLE_NORMAL, L"zh-CN");
    if (fmt) {
        fmt->SetTextAlignment(hAlign);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (ellipsis) {
            winrt::com_ptr<IDWriteInlineObject> sign;
            if (SUCCEEDED(m_gfx->DWriteFactory()->CreateEllipsisTrimmingSign(fmt.get(), sign.put()))) {
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                fmt->SetTrimming(&trim, sign.get());
            }
        }
    }
    return fmt;
}
