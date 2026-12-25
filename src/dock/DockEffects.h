#pragma once

#include <string>
#include <vector>

#include "app/Theme.h"

class CompositionHost;

// 管理共享的运行指示器纹理（圆点 / 流光胶囊条 / 隐藏）、烟雾消散粒子（Puff）以及窗口最小化收敛轨迹动画。
class DockEffects {
public:
    void Initialize(CompositionHost& host, float dpiScale, const Theme& theme);
    void RebuildResources(float dpiScale, const Theme& theme);
    void ApplyTheme(const Theme& theme);
    void SetIndicatorStyle(const std::wstring& style);
    void ReleaseSurfaces();
    void EnsureSurfacesHealthy(bool forceRepaint = false);

    wuc::Visual Root() const { return m_root; }
    const wuc::CompositionSurfaceBrush& IndicatorBrush() const { return m_indicatorBrush; }
    const wuc::CompositionSurfaceBrush& ReflectionMaskBrush() const { return m_reflectionMaskBrush; }
    const wuc::CompositionSurfaceBrush& AttentionBadgeBrush() const { return m_badgeBrush; }
    float IndicatorWidthDip() const { return 16.0f; }
    float IndicatorHeightDip() const { return 8.0f; }
    float IndicatorDrawSizeDip() const { return 8.0f; }
    float AttentionBadgeSizeDip() const { return 15.0f; }
    bool IsIndicatorHidden() const { return m_indicatorStyle == L"none"; }

    // 拖出 Dock 移除时的 macOS 烟雾消散（Puff）与图标残影收缩消散。
    void SpawnPuff(float centerDipX, float centerDipY, float iconSizeDip,
                   const wuc::CompositionBrush& iconBrush = nullptr);

    // 窗口最小化入 Dock 的收敛残影动画。
    void SpawnMinimizeTrail(float startDipX, float startDipY, float targetDipX, float targetDipY,
                            float iconSizeDip, const wuc::CompositionBrush& iconBrush);

    // 推进所有特效动画，返回是否仍有效果在运行。
    bool Step(float dt);

private:
    struct Particle {
        wuc::SpriteVisual visual{nullptr};
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float startX = 0.0f;
        float startY = 0.0f;
        float endX = 0.0f;
        float endY = 0.0f;
        float baseSize = 24.0f;
        float scale = 1.0f;
        float scaleRate = 1.5f;
        float angleDeg = 0.0f;
        float spinDegPerSec = 0.0f;
        float age = 0.0f;
        float delay = 0.0f;
        float lifetime = 0.45f;
        bool isIconGhost = false;
        bool isMinimizeRibbon = false;
    };

    void RenderIndicator();
    void RenderPuffTexture();
    void RenderReflectionMask();
    void RenderAttentionBadge();

    CompositionHost* m_host = nullptr;
    float m_dpiScale = 1.0f;
    Theme m_theme{};
    std::wstring m_indicatorStyle = L"dot";

    wuc::ContainerVisual m_root{nullptr};
    wuc::CompositionDrawingSurface m_indicatorSurface{nullptr};
    wuc::CompositionSurfaceBrush m_indicatorBrush{nullptr};
    wuc::CompositionDrawingSurface m_puffSurface{nullptr};
    wuc::CompositionSurfaceBrush m_puffBrush{nullptr};
    wuc::CompositionDrawingSurface m_reflectionMaskSurface{nullptr};
    wuc::CompositionSurfaceBrush m_reflectionMaskBrush{nullptr};
    wuc::CompositionDrawingSurface m_badgeSurface{nullptr};
    wuc::CompositionSurfaceBrush m_badgeBrush{nullptr};
    int m_indAllocW = 0;
    int m_indAllocH = 0;
    int m_badgeAllocSz = 0;
    bool m_indicatorDirty = false;
    bool m_badgeDirty = false;
    int m_surfaceRetryCount = 0;

    std::vector<Particle> m_particles;
    std::mt19937 m_rng{0x9E3779B9};
};
