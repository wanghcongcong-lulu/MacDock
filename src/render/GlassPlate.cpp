#include "pch.h"

#include "core/Log.h"
#include "core/MathUtil.h"
#include "render/BackdropEffects.h"
#include "render/CompositionHost.h"
#include "render/GlassPlate.h"
#include "render/LiquidGlass.h"

void GlassPlate::Initialize(CompositionHost& host) {
    m_host = &host;
    const auto& c = host.GetCompositor();

    m_root = c.CreateContainerVisual();
    m_shadow = c.CreateSpriteVisual();

    m_plate = c.CreateContainerVisual();
    m_clipGeometry = c.CreateRoundedRectangleGeometry();
    m_plate.Clip(c.CreateGeometricClip(m_clipGeometry));

    m_backdrop = c.CreateSpriteVisual();
    m_backdrop.RelativeSizeAdjustment({1.0f, 1.0f});
    try {
        m_hostBackdrop = c.CreateHostBackdropBrush();
        m_backdropSupported = true;
    } catch (const winrt::hresult_error& e) {
        LOG(L"HostBackdropBrush unavailable (0x%08X), using solid plate", static_cast<unsigned>(e.code().value));
        m_backdropSupported = false;
    }

    m_tintBrush = c.CreateColorBrush();
    m_tint = c.CreateSpriteVisual();
    m_tint.RelativeSizeAdjustment({1.0f, 1.0f});
    m_tint.Brush(m_tintBrush);

    m_noise = c.CreateSpriteVisual();
    m_border = c.CreateSpriteVisual();

    m_plate.Children().InsertAtTop(m_backdrop);
    m_plate.Children().InsertAtTop(m_tint);
    m_plate.Children().InsertAtTop(m_noise);

    m_root.Children().InsertAtTop(m_shadow);
    m_root.Children().InsertAtTop(m_plate);
    m_root.Children().InsertAtTop(m_border);
}

Theme GlassPlate::EffectivePresetTheme() const {
    const float op = static_cast<float>(m_theme.tint.a) / 255.0f;
    return m_theme.ResolveDockStyle(m_metrics.stylePreset, m_metrics.tintStyle, op);
}

void GlassPlate::Rebuild(const PlateMetrics& metrics, const Theme& theme) {
    m_metrics = metrics;
    m_theme = theme;

    if (m_metrics.stylePreset == L"minimal_float") {
        m_root.IsVisible(false);
        return;
    }
    m_root.IsVisible(true);

    const auto& c = m_host->GetCompositor();
    const float radius = std::min(m_metrics.radius, m_metrics.thickness * 0.48f);
    m_metrics.radius = radius;
    m_clipGeometry.CornerRadius({radius, radius});

    // ---- 投影：九宫格拉伸，横竖方向均零重绘 ----
    m_shadowExtent = std::ceil(m_metrics.shadowSigma * 3.0f);
    const int corner = static_cast<int>(m_shadowExtent + radius);
    m_shadowSide = corner * 2 + 2;
    m_shadowSurface = m_host->CreateDrawingSurface(m_shadowSide, m_shadowSide);
    {
        auto surfaceBrush = c.CreateSurfaceBrush(m_shadowSurface);
        surfaceBrush.Stretch(wuc::CompositionStretch::Fill);
        auto nineGrid = c.CreateNineGridBrush();
        nineGrid.Source(surfaceBrush);
        nineGrid.SetInsets(static_cast<float>(corner));
        m_shadow.Brush(nineGrid);
    }

    // ---- 描边 + 液态玻璃折射内高光 ----
    const int capInset = static_cast<int>(radius) + 2;
    if (!m_metrics.vertical) {
        m_borderW = capInset * 2 + 2;
        m_borderH = std::max(8, m_metrics.thickness);
        m_borderSurface = m_host->CreateDrawingSurface(m_borderW, m_borderH);
        auto surfaceBrush = c.CreateSurfaceBrush(m_borderSurface);
        surfaceBrush.Stretch(wuc::CompositionStretch::Fill);
        auto nineGrid = c.CreateNineGridBrush();
        nineGrid.Source(surfaceBrush);
        const int top = m_borderH / 2;
        const int bottom = std::max(0, m_borderH - top - 1);
        nineGrid.SetInsets(static_cast<float>(capInset), static_cast<float>(top),
                           static_cast<float>(capInset), static_cast<float>(bottom));
        m_border.Brush(nineGrid);
    } else {
        m_borderW = std::max(8, m_metrics.thickness);
        m_borderH = capInset * 2 + 2;
        m_borderSurface = m_host->CreateDrawingSurface(m_borderW, m_borderH);
        auto surfaceBrush = c.CreateSurfaceBrush(m_borderSurface);
        surfaceBrush.Stretch(wuc::CompositionStretch::Fill);
        auto nineGrid = c.CreateNineGridBrush();
        nineGrid.Source(surfaceBrush);
        const int left = m_borderW / 2;
        const int right = std::max(0, m_borderW - left - 1);
        nineGrid.SetInsets(static_cast<float>(left), static_cast<float>(capInset),
                           static_cast<float>(right), static_cast<float>(capInset));
        m_border.Brush(nineGrid);
    }

    // ---- 噪点：64x64 轻量纹理消除模糊色带（节省 98% 显存，低配核显零负担） ----
    constexpr int noiseW = 64;
    constexpr int noiseH = 64;
    if (!m_noiseSurface) {
        m_noiseSurface = m_host->CreateDrawingSurface(noiseW, noiseH);
        auto surfaceBrush = c.CreateSurfaceBrush(m_noiseSurface);
        surfaceBrush.Stretch(wuc::CompositionStretch::Fill);
        m_noise.Brush(surfaceBrush);
        m_noise.RelativeSizeAdjustment({1.0f, 1.0f});
        RenderNoise();
    }

    RebuildBackdropBrush();
    Redraw();
    ApplyColors();
}

void GlassPlate::RebuildBackdropBrush() {
    if (!m_backdropSupported || !m_hostBackdrop || !m_host || !m_host->CanSampleBackdrop()) return;
    const auto& c = m_host->GetCompositor();
    const bool pureLiquid = (m_metrics.stylePreset == L"lume_liquid");
    // 纯液态玻璃（Lumedesktop 风格）采用清透水滴低雾折射（避免重度磨砂把壁纸糊成白雾）+ 鲜活色散饱和度增强
    const float sigma = pureLiquid
                            ? std::clamp(m_metrics.blurSigma * 0.38f, 5.0f, 12.5f)
                            : std::clamp(m_metrics.blurSigma, 4.0f, 48.0f);
    const float sat = pureLiquid ? 2.12f : ((m_metrics.stylePreset == L"aurora_neon") ? 1.95f : 1.88f);
    try {
        m_backdrop.Brush(RenderFx::CreateFrostedBackdropBrush(c, m_hostBackdrop, sigma, sat));
    } catch (const winrt::hresult_error& e) {
        LOG(L"GlassPlate: CreateFrostedBackdropBrush failed (0x%08X), retrying simple blur",
            static_cast<unsigned>(e.code().value));
        try {
            m_backdrop.Brush(RenderFx::CreateSimpleBlurBackdropBrush(c, m_hostBackdrop, sigma));
        } catch (const winrt::hresult_error& e2) {
            LOG(L"GlassPlate: fallback blur also failed (0x%08X), hiding backdrop for current frame",
                static_cast<unsigned>(e2.code().value));
            m_backdrop.Brush(nullptr);
            m_backdrop.IsVisible(false);
        }
    }
}

void GlassPlate::ApplyTheme(const Theme& theme) {
    m_theme = theme;
    if (m_metrics.stylePreset == L"minimal_float" || !m_shadowSurface) return;
    RenderShadow();
    RenderBorder();
    ApplyColors();
}

void GlassPlate::Redraw() {
    if (m_metrics.stylePreset == L"minimal_float" || !m_shadowSurface) return;
    RenderShadow();
    RenderBorder();
    RenderNoise();
}

void GlassPlate::SetBounds(float x, float y, float width, float height) {
    m_plate.Offset({x, y, 0.0f});
    m_plate.Size({width, height});
    m_clipGeometry.Size({width, height});

    m_border.Offset({x, y, 0.0f});
    m_border.Size({width, height});

    const float e = m_shadowExtent;
    m_shadow.Offset({x - e, y - e + m_metrics.shadowOffsetY, 0.0f});
    m_shadow.Size({width + 2.0f * e, height + 2.0f * e});
}

void GlassPlate::RenderShadow() {
    const Theme eff = EffectivePresetTheme();
    const int side = m_shadowSide;
    const float half = side * 0.5f;
    const float halfSize = half - m_shadowExtent;
    const float radius = m_metrics.radius;
    const float sigma = std::max(0.5f, m_metrics.shadowSigma);
    const float opacity = eff.shadowOpacity;

    std::vector<uint8_t> pixels(static_cast<size_t>(side) * side * 4, 0);
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const float dx = std::fabs(x + 0.5f - half) - (halfSize - radius);
            const float dy = std::fabs(y + 0.5f - half) - (halfSize - radius);
            const float ox = std::max(dx, 0.0f);
            const float oy = std::max(dy, 0.0f);
            const float sdf = std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - radius;
            const float a = mathx::Clamp(opacity * 0.5f * std::erfc(sdf / (sigma * 1.41421356f)), 0.0f, 1.0f);
            pixels[(static_cast<size_t>(y) * side + x) * 4 + 3] = static_cast<uint8_t>(std::lround(a * 255.0f));
        }
    }
    m_host->Upload(m_shadowSurface, side, side, pixels.data());
}

void GlassPlate::RenderBorder() {
    const float w = static_cast<float>(m_borderW);
    const float h = static_cast<float>(m_borderH);
    const float radius = m_metrics.radius;
    const float line = static_cast<float>(m_metrics.hairline);
    const Theme theme = EffectivePresetTheme();
    const bool aurora = (m_metrics.stylePreset == L"aurora_neon");
    const bool pureLiquid = (m_metrics.stylePreset == L"lume_liquid");

    m_host->Draw(m_borderSurface, m_borderW, m_borderH, [&](ID2D1DeviceContext* ctx) {
        if (pureLiquid) {
            LiquidGlass::DrawLumeLiquidGlassFrame(ctx, D2D1::RectF(0.0f, 0.0f, w, h), radius, theme.dark,
                                                  std::max(1.0f, line), m_metrics.vertical);
            return;
        }
        if (aurora) {
            const D2D1_GRADIENT_STOP aStops[3] = {
                {0.0f, D2D1::ColorF(0.16f, 0.90f, 1.0f, 0.88f)},
                {0.5f, D2D1::ColorF(0.45f, 0.42f, 1.0f, 0.80f)},
                {1.0f, D2D1::ColorF(0.98f, 0.34f, 0.86f, 0.88f)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> aCol;
            if (SUCCEEDED(ctx->CreateGradientStopCollection(aStops, 3, aCol.put())) && aCol) {
                winrt::com_ptr<ID2D1LinearGradientBrush> aGrad;
                if (SUCCEEDED(ctx->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(w, h)),
                        aCol.get(), aGrad.put())) &&
                    aGrad) {
                    const float o = line * 0.75f;
                    ctx->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(o, o, w - o, h - o), radius - o, radius - o),
                        aGrad.get(), line * 1.5f);
                }
            }
            return;
        }

        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0, 0, w, h), radius, theme.dark, std::max(1.0f, line));
    });
}

void GlassPlate::RenderNoise() {
    if (!m_noiseSurface) return;
    constexpr int w = 64;
    constexpr int h = 64;
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    std::minstd_rand rng(0x5EED);
    std::uniform_int_distribution<int> dist(0, 255);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const auto a = static_cast<uint8_t>(dist(rng));
        const uint8_t v = (dist(rng) & 1) ? a : 0;
        pixels[i + 0] = v;
        pixels[i + 1] = v;
        pixels[i + 2] = v;
        pixels[i + 3] = a;
    }
    m_host->Upload(m_noiseSurface, w, h, pixels.data());
}

void GlassPlate::ApplyColors() {
    const Theme eff = EffectivePresetTheme();
    // 关键修复：当 Windows 开启节能模式或系统关闭透明效果时，DWM HostBackdropBrush 会返回纯黑 (0,0,0,255)！
    // 必须同时检查 m_theme.transparency：不支持 HostBackdrop 时隐藏 m_backdrop，改用清透液态玻璃半透明着底（永不发黑）！
    const bool canSample=m_host && m_host->CanSampleBackdrop();
    if (canSample && m_backdropSupported && m_metrics.glassEnabled && m_theme.transparency && !m_backdrop.Brush()) {
        RebuildBackdropBrush();
    }
    const bool hostGlass = canSample && m_backdropSupported && m_metrics.glassEnabled && m_theme.transparency &&
                           (m_backdrop.Brush() != nullptr);
    m_backdrop.IsVisible(hostGlass);
    if (!m_metrics.glassEnabled) {
        m_tintBrush.Color(eff.solidTint.ToWinRT());
    } else if (hostGlass) {
        m_tintBrush.Color(eff.tint.ToWinRT());
    } else {
        RgbaColor fallbackGlass = eff.tint;
        // Keep zero-opacity and floating presets clear. Without blur, give
        // icon labels a quiet material instead of magnifying wallpaper detail.
        if (eff.tint.a && m_metrics.stylePreset!=L"none") {
            if (!m_theme.transparency) {
                fallbackGlass=eff.solidTint;
                fallbackGlass.a=255;
            } else {
                const int minimum=eff.dark ? 154 : 112;
                fallbackGlass.a=static_cast<uint8_t>(std::clamp(minimum+eff.tint.a/2,minimum,235));
            }
        }
        m_tintBrush.Color(fallbackGlass.ToWinRT());
    }
    m_noise.Opacity((m_metrics.stylePreset == L"lume_liquid")
                        ? 0.0f
                        : (hostGlass ? eff.noiseOpacity : (eff.noiseOpacity * 0.5f)));
}
