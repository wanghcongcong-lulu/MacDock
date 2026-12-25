#include "pch.h"

#include "core/MathUtil.h"
#include "dock/DockEffects.h"
#include "render/CompositionHost.h"

void DockEffects::Initialize(CompositionHost& host, float dpiScale, const Theme& theme) {
    m_host = &host;
    m_dpiScale = dpiScale;
    m_theme = theme;

    const auto& c = host.GetCompositor();
    m_root = c.CreateContainerVisual();

    m_indicatorBrush = c.CreateSurfaceBrush();
    m_indicatorBrush.Stretch(wuc::CompositionStretch::Fill);

    m_puffBrush = c.CreateSurfaceBrush();
    m_puffBrush.Stretch(wuc::CompositionStretch::Fill);

    m_reflectionMaskBrush = c.CreateSurfaceBrush();
    m_reflectionMaskBrush.Stretch(wuc::CompositionStretch::Fill);

    m_badgeBrush = c.CreateSurfaceBrush();
    m_badgeBrush.Stretch(wuc::CompositionStretch::Fill);

    RebuildResources(dpiScale, theme);
}

void DockEffects::RebuildResources(float dpiScale, const Theme& theme) {
    m_dpiScale = dpiScale;
    m_theme = theme;
    if (!m_host) return;
    RenderIndicator();
    RenderPuffTexture();
    RenderReflectionMask();
    RenderAttentionBadge();
}

void DockEffects::ApplyTheme(const Theme& theme) {
    m_theme = theme;
    if (!m_host) return;
    RenderIndicator();
}

void DockEffects::SetIndicatorStyle(const std::wstring& style) {
    if (m_indicatorStyle == style && !m_indicatorDirty && m_indicatorSurface) return;
    m_indicatorStyle = style;
    if (m_host) {
        RenderIndicator();
    }
}

void DockEffects::ReleaseSurfaces() {
    m_particles.clear();
    if (m_root) {
        m_root.Children().RemoveAll();
    }
    if (m_indicatorBrush) m_indicatorBrush.Surface(nullptr);
    if (m_puffBrush) m_puffBrush.Surface(nullptr);
    if (m_reflectionMaskBrush) m_reflectionMaskBrush.Surface(nullptr);
    if (m_badgeBrush) m_badgeBrush.Surface(nullptr);
    m_indicatorSurface = nullptr;
    m_puffSurface = nullptr;
    m_reflectionMaskSurface = nullptr;
    m_badgeSurface = nullptr;
    m_indAllocW = 0;
    m_indAllocH = 0;
    m_badgeAllocSz = 0;
    m_indicatorDirty = true;
    m_badgeDirty = true;
}

void DockEffects::EnsureSurfacesHealthy(bool forceRepaint) {
    if (!m_host) return;
    if (forceRepaint) m_surfaceRetryCount = 0;
    if (forceRepaint || m_indicatorDirty || !m_indicatorSurface) {
        RenderIndicator();
    }
    if (forceRepaint || m_badgeDirty || !m_badgeSurface) {
        RenderAttentionBadge();
    }
    if (!m_puffSurface) {
        RenderPuffTexture();
    }
    if (!m_reflectionMaskSurface) {
        RenderReflectionMask();
    }
    if (!m_indicatorDirty && !m_badgeDirty) {
        m_surfaceRetryCount = 0;
    } else {
        ++m_surfaceRetryCount;
    }
}

void DockEffects::RenderIndicator() {
    if (!m_host) return;
    const int wPx = std::max(16, static_cast<int>(std::lround(IndicatorWidthDip() * m_dpiScale)));
    const int hPx = std::max(10, static_cast<int>(std::lround(IndicatorHeightDip() * m_dpiScale)));
    if (!m_indicatorSurface) {
        m_indicatorSurface = m_host->CreateDrawingSurface(wPx, hPx);
        m_indAllocW = wPx;
        m_indAllocH = hPx;
        if (m_indicatorBrush) m_indicatorBrush.Surface(m_indicatorSurface);
    } else if (m_indAllocW != wPx || m_indAllocH != hPx) {
        // BUG-21 根治：仅在物理像素尺寸真实变更时才 Resize（避免无谓清空 GPU 共享纹理导致瞬态锁屏/睡眠唤醒期永久变全透明）！
        m_indicatorSurface.Resize({wPx, hPx});
        m_indAllocW = wPx;
        m_indAllocH = hPx;
        if (m_indicatorBrush) m_indicatorBrush.Surface(m_indicatorSurface);
    }

    const float cx = wPx * 0.5f;
    const float cy = hPx * 0.5f;
    const RgbaColor dot = m_theme.indicator;

    const bool drawn = m_host->Draw(m_indicatorSurface, wPx, hPx, [&](ID2D1DeviceContext* ctx) {
        if (m_indicatorStyle == L"none") {
            return;
        }
        if (m_indicatorStyle == L"pill") {
            const float pw = 11.5f * m_dpiScale;
            const float ph = 3.0f * m_dpiScale;
            winrt::com_ptr<ID2D1SolidColorBrush> glowB, coreB;
            if (SUCCEEDED(ctx->CreateSolidColorBrush(
                    m_theme.dark ? D2D1::ColorF(0.28f, 0.72f, 1.0f, 0.34f)
                                 : D2D1::ColorF(0.06f, 0.48f, 0.96f, 0.28f),
                    glowB.put())) &&
                glowB) {
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(cx - pw * 0.60f, cy - ph * 0.78f, cx + pw * 0.60f, cy + ph * 0.78f), ph, ph),
                    glowB.get());
            }
            if (SUCCEEDED(ctx->CreateSolidColorBrush(
                    m_theme.dark ? D2D1::ColorF(0.76f, 0.92f, 1.0f, 0.96f) : dot.ToD2D(), coreB.put())) &&
                coreB) {
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cx - pw * 0.5f, cy - ph * 0.5f, cx + pw * 0.5f, cy + ph * 0.5f),
                                      ph * 0.5f, ph * 0.5f),
                    coreB.get());
            }
            return;
        }

        const float radius = 2.0f * m_dpiScale;
        D2D1_COLOR_F glowColor = dot.ToD2D();
        glowColor.a *= 0.28f;
        winrt::com_ptr<ID2D1SolidColorBrush> glowBrush;
        if (SUCCEEDED(ctx->CreateSolidColorBrush(glowColor, glowBrush.put())) && glowBrush) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius * 1.45f, radius * 1.45f), glowBrush.get());
        }

        winrt::com_ptr<ID2D1SolidColorBrush> coreBrush;
        if (SUCCEEDED(ctx->CreateSolidColorBrush(dot.ToD2D(), coreBrush.put())) && coreBrush) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), coreBrush.get());
        }
    });
    m_indicatorDirty = !drawn;
    if (drawn && m_indicatorBrush) {
        m_indicatorBrush.Surface(m_indicatorSurface);
    }
}

void DockEffects::RenderPuffTexture() {
    constexpr int kSide = 64;
    if (!m_puffSurface) {
        m_puffSurface = m_host->CreateDrawingSurface(kSide, kSide);
        m_puffBrush.Surface(m_puffSurface);
    }

    std::vector<uint8_t> pixels(kSide * kSide * 4, 0);
    const float half = kSide * 0.5f;
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            const float nx = (x + 0.5f - half) / half;
            const float ny = (y + 0.5f - half) / half;
            const float r = std::sqrt(nx * nx + ny * ny);
            const float angle = std::atan2(ny, nx);
            const float wobble =
                1.0f + 0.14f * std::sin(angle * 3.0f + 0.6f) + 0.08f * std::cos(angle * 5.0f - 1.1f);
            const float nr = r / wobble;
            const float falloff = std::pow(mathx::Clamp(1.0f - nr, 0.0f, 1.0f), 1.6f);
            const float a = mathx::Clamp(falloff * 0.85f, 0.0f, 1.0f);
            const auto alphaByte = static_cast<uint8_t>(std::lround(a * 255.0f));
            const size_t idx = (static_cast<size_t>(y) * kSide + x) * 4;
            pixels[idx + 0] = static_cast<uint8_t>(alphaByte * 242 / 255);
            pixels[idx + 1] = static_cast<uint8_t>(alphaByte * 242 / 255);
            pixels[idx + 2] = static_cast<uint8_t>(alphaByte * 245 / 255);
            pixels[idx + 3] = alphaByte;
        }
    }
    m_host->Upload(m_puffSurface, kSide, kSide, pixels.data());
}

void DockEffects::RenderReflectionMask() {
    constexpr int kW = 16;
    constexpr int kH = 64;
    if (!m_reflectionMaskSurface) {
        m_reflectionMaskSurface = m_host->CreateDrawingSurface(kW, kH);
        m_reflectionMaskBrush.Surface(m_reflectionMaskSurface);
    }

    // 倒影 SpriteVisual 采用负向 Y 缩放（Scale.y < 0），因此 UV 底部（y = kH-1）紧贴原图标底沿，向上渐隐至透明
    std::vector<uint8_t> pixels(kW * kH * 4, 0);
    for (int y = 0; y < kH; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(kH - 1);
        const float t = mathx::Clamp((v - 0.22f) / 0.78f, 0.0f, 1.0f);
        const float a = std::pow(t, 1.75f);
        const auto byteA = static_cast<uint8_t>(std::lround(a * 255.0f));
        for (int x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
            pixels[idx + 0] = byteA;
            pixels[idx + 1] = byteA;
            pixels[idx + 2] = byteA;
            pixels[idx + 3] = byteA;
        }
    }
    m_host->Upload(m_reflectionMaskSurface, kW, kH, pixels.data());
}

void DockEffects::RenderAttentionBadge() {
    if (!m_host) return;
    const int sz = std::max(24, static_cast<int>(std::lround(AttentionBadgeSizeDip() * m_dpiScale * 1.5f)));
    if (!m_badgeSurface) {
        m_badgeSurface = m_host->CreateDrawingSurface(sz, sz);
        m_badgeAllocSz = sz;
        if (m_badgeBrush) m_badgeBrush.Surface(m_badgeSurface);
    } else if (m_badgeAllocSz != sz) {
        m_badgeSurface.Resize({sz, sz});
        m_badgeAllocSz = sz;
        if (m_badgeBrush) m_badgeBrush.Surface(m_badgeSurface);
    }

    const float cx = sz * 0.5f;
    const float cy = sz * 0.5f;
    const float r = sz * 0.34f;
    const bool drawn = m_host->Draw(m_badgeSurface, sz, sz, [&](ID2D1DeviceContext* ctx) {
        winrt::com_ptr<ID2D1SolidColorBrush> glowB, ringB, redB, coreB;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.20f, 0.16f, 0.36f), glowB.put())) || !glowB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), ringB.put())) || !ringB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.23f, 0.19f, 0.99f), redB.put())) || !redB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f), coreB.put())) || !coreB) {
            return;
        }

        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 1.0f), r * 1.32f, r * 1.32f), glowB.get());
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.6f * m_dpiScale, r + 1.6f * m_dpiScale),
                         ringB.get());
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), redB.get());
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.32f, r * 0.32f), coreB.get());
    });
    m_badgeDirty = !drawn;
    if (drawn && m_badgeBrush) {
        m_badgeBrush.Surface(m_badgeSurface);
    }
}

void DockEffects::SpawnPuff(float centerDipX, float centerDipY, float iconSizeDip,
                            const wuc::CompositionBrush& iconBrush) {
    if (!m_host || !m_root) return;
    const auto& c = m_host->GetCompositor();

    if (iconBrush) {
        Particle ghost;
        ghost.visual = c.CreateSpriteVisual();
        ghost.visual.Brush(iconBrush);
        ghost.baseSize = iconSizeDip;
        ghost.x = centerDipX;
        ghost.y = centerDipY;
        ghost.scale = 1.0f;
        ghost.scaleRate = -3.8f;
        ghost.lifetime = 0.22f;
        ghost.isIconGhost = true;
        ghost.visual.Size({iconSizeDip * m_dpiScale, iconSizeDip * m_dpiScale});
        ghost.visual.AnchorPoint({0.5f, 0.5f});
        ghost.visual.Offset({centerDipX * m_dpiScale, centerDipY * m_dpiScale, 0.0f});
        m_root.Children().InsertAtTop(ghost.visual);
        m_particles.push_back(std::move(ghost));
    }

    std::uniform_real_distribution<float> jitterAngle(-0.28f, 0.28f);
    std::uniform_real_distribution<float> speedDist(62.0f, 118.0f);
    std::uniform_real_distribution<float> sizeDist(0.55f, 0.85f);
    std::uniform_real_distribution<float> spinDist(-95.0f, 95.0f);

    constexpr int kCloudCount = 7;
    for (int i = 0; i < kCloudCount; ++i) {
        const float baseAngle = (2.0f * mathx::kPi * static_cast<float>(i)) / static_cast<float>(kCloudCount);
        const float angle = baseAngle + jitterAngle(m_rng);
        const float speed = (i == 0 ? 18.0f : speedDist(m_rng));

        Particle p;
        p.visual = c.CreateSpriteVisual();
        p.visual.Brush(m_puffBrush);
        p.baseSize = iconSizeDip * sizeDist(m_rng);
        p.x = centerDipX + std::cos(angle) * 6.0f;
        p.y = centerDipY + std::sin(angle) * 6.0f;
        p.vx = std::cos(angle) * speed;
        p.vy = std::sin(angle) * speed - 12.0f;
        p.scale = 0.65f;
        p.scaleRate = 2.1f;
        p.angleDeg = angle * 180.0f / mathx::kPi;
        p.spinDegPerSec = spinDist(m_rng);
        p.lifetime = 0.44f;

        const float pxSz = p.baseSize * m_dpiScale;
        p.visual.Size({pxSz, pxSz});
        p.visual.AnchorPoint({0.5f, 0.5f});
        p.visual.CenterPoint({pxSz * 0.5f, pxSz * 0.5f, 0.0f});
        m_root.Children().InsertAtTop(p.visual);
        m_particles.push_back(std::move(p));
    }
}

void DockEffects::SpawnMinimizeTrail(float startDipX, float startDipY, float targetDipX, float targetDipY,
                                     float iconSizeDip, const wuc::CompositionBrush& iconBrush) {
    if (!m_host || !m_root || !iconBrush) return;
    const auto& c = m_host->GetCompositor();

    constexpr int kSteps = 4;
    for (int i = 0; i < kSteps; ++i) {
        Particle p;
        p.visual = c.CreateSpriteVisual();
        p.visual.Brush(iconBrush);
        p.isMinimizeRibbon = true;
        p.baseSize = iconSizeDip * (1.55f - 0.12f * i);
        p.startX = startDipX;
        p.startY = startDipY;
        p.endX = targetDipX;
        p.endY = targetDipY;
        p.delay = i * 0.032f;
        p.lifetime = 0.28f;
        p.visual.Size({p.baseSize * m_dpiScale, p.baseSize * m_dpiScale});
        p.visual.AnchorPoint({0.5f, 0.5f});
        p.visual.Opacity(0.0f);
        m_root.Children().InsertAtTop(p.visual);
        m_particles.push_back(std::move(p));
    }
}

bool DockEffects::Step(float dt) {
    if ((m_indicatorDirty || m_badgeDirty) && m_surfaceRetryCount < 5) {
        EnsureSurfacesHealthy(false);
    }
    if (m_particles.empty()) {
        return ((m_indicatorDirty || m_badgeDirty) && m_surfaceRetryCount < 5);
    }

    const float drag = std::exp(-5.4f * dt);
    for (size_t i = m_particles.size(); i > 0; --i) {
        auto& p = m_particles[i - 1];
        p.age += dt;

        if (p.isMinimizeRibbon) {
            if (p.age < p.delay) {
                p.visual.Opacity(0.0f);
                continue;
            }
            const float activeAge = p.age - p.delay;
            if (activeAge >= p.lifetime) {
                m_root.Children().Remove(p.visual);
                m_particles.erase(m_particles.begin() + static_cast<ptrdiff_t>(i - 1));
                continue;
            }
            const float u = activeAge / p.lifetime;
            const float easeX = 1.0f - std::pow(1.0f - u, 3.0f);
            const float easeY = u * u * (3.0f - 2.0f * u);
            const float cx = mathx::Lerp(p.startX, p.endX, easeX);
            const float cy = mathx::Lerp(p.startY, p.endY, easeY);
            const float sx = mathx::Lerp(1.18f, 0.32f, easeX);
            const float sy = mathx::Lerp(1.05f, 0.42f, u);
            const float alpha = (u < 0.2f ? (u / 0.2f) : (1.0f - (u - 0.2f) / 0.8f)) * 0.62f;

            const float pxSz = p.baseSize * m_dpiScale;
            p.visual.Offset({cx * m_dpiScale, cy * m_dpiScale, 0.0f});
            p.visual.Scale({sx, sy, 1.0f});
            p.visual.CenterPoint({pxSz * 0.5f, pxSz * 0.5f, 0.0f});
            p.visual.Opacity(mathx::Clamp(alpha, 0.0f, 1.0f));
            continue;
        }

        if (p.age >= p.lifetime) {
            m_root.Children().Remove(p.visual);
            m_particles.erase(m_particles.begin() + static_cast<ptrdiff_t>(i - 1));
            continue;
        }

        const float t = p.age / p.lifetime;
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        p.vx *= drag;
        p.vy *= drag;
        p.scale = std::max(0.12f, p.scale + p.scaleRate * dt);
        p.angleDeg += p.spinDegPerSec * dt;

        const float opacity = p.isIconGhost
                                  ? (1.0f - t) * (1.0f - t)
                                  : (t < 0.15f ? (t / 0.15f) : std::pow(1.0f - (t - 0.15f) / 0.85f, 1.4f));

        const float pxSz = p.baseSize * m_dpiScale;
        p.visual.Offset({p.x * m_dpiScale, p.y * m_dpiScale, 0.0f});
        p.visual.Scale({p.scale, p.scale, 1.0f});
        p.visual.RotationAngleInDegrees(p.angleDeg);
        p.visual.Opacity(mathx::Clamp(opacity, 0.0f, 1.0f));
        p.visual.CenterPoint({pxSz * 0.5f, pxSz * 0.5f, 0.0f});
    }
    return !m_particles.empty();
}
