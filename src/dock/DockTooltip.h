#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include "app/Theme.h"
#include "core/Spring.h"

namespace tooltip_logic {

inline constexpr float kArrowRebuildHysteresisDip = 6.0f;

// 桶化单调不缩容 GPU 表面尺寸：扫过 24 个长短不一的图标时避免反复调用 CompositionDrawingSurface::Resize 触发显存重分配卡顿！
inline int ComputeBucketedSurfaceSize(int requiredPx, int currentCapPx, int stepPx, int minPx) {
    const int safeStep = std::max(1, stepPx);
    const int need = std::max(minPx, requiredPx);
    if (currentCapPx >= need) {
        return currentCapPx;
    }
    return ((need + safeStep - 1) / safeStep) * safeStep;
}

inline bool ShouldRebuildTooltipContent(const std::wstring& targetText, const std::wstring& builtText,
                                        bool dropBelow, bool builtArrowOnTop, float desiredArrowDip,
                                        float builtArrowDip) {
    return (targetText != builtText) || (dropBelow != builtArrowOnTop) ||
           (std::fabs(desiredArrowDip - builtArrowDip) > kArrowRebuildHysteresisDip);
}

}  // namespace tooltip_logic

class CompositionHost;
class GraphicsDevice;

// 仿 macOS 风格带底部小箭头的毛玻璃悬浮文字气泡提示（Tooltip）。
class DockTooltip {
public:
    void Initialize(CompositionHost& host, GraphicsDevice& gfx,
                    const wuc::CompositionBackdropBrush& hostBackdrop, bool backdropSupported,
                    const Theme* initialTheme = nullptr);
    void RebuildResources(float dpiScale, const Theme& theme,
                          const wuc::CompositionBackdropBrush& hostBackdrop, bool backdropSupported);
    void ApplyTheme(const Theme& theme);

    wuc::Visual Root() const { return m_root; }

    // 更新悬停目标。wantShow=false 时平滑淡出；dropBelow=true（顶部 Dock）时气泡在图标下方展开且箭头朝上。
    void SetTarget(bool wantShow, const std::wstring& text, float iconCenterDipX, float iconAnchorDipY,
                   float containerDipW, float delayMs, bool dropBelow = false);

    // 立即关闭（如开始拖拽）。
    void HideImmediately();

    bool Step(float dt);

private:
    void RebuildContent(const std::wstring& text, float arrowOffsetDip, bool arrowOnTop);
    void UpdateBackdropAppearance();

    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    wuc::CompositionBackdropBrush m_hostBackdrop{nullptr};
    bool m_backdropSupported = false;

    float m_dpiScale = 1.0f;
    Theme m_theme{};

    wuc::ContainerVisual m_root{nullptr};
    wuc::SpriteVisual m_shadow{nullptr};
    wuc::ContainerVisual m_backdropContainer{nullptr};
    wuc::CompositionPathGeometry m_clipGeometry{nullptr};
    wuc::SpriteVisual m_backdrop{nullptr};
    wuc::SpriteVisual m_tint{nullptr};
    wuc::CompositionColorBrush m_tintBrush{nullptr};
    wuc::SpriteVisual m_foreground{nullptr};

    wuc::CompositionDrawingSurface m_shadowSurface{nullptr};
    wuc::CompositionDrawingSurface m_fgSurface{nullptr};
    int m_shadowCapW = 0;
    int m_shadowCapH = 0;
    int m_fgCapW = 0;
    int m_fgCapH = 0;
    float m_lastClipW = -1.0f;
    float m_lastClipH = -1.0f;
    float m_lastClipArrowPx = -1.0f;
    bool m_lastClipArrowOnTop = false;
    bool m_lastRootVisible = false;
    winrt::com_ptr<IDWriteTextFormat> m_textFormat;

    // 期望目标状态
    bool m_wantShow = false;
    bool m_active = false;
    bool m_dropBelow = false;
    bool m_builtArrowOnTop = false;
    std::wstring m_targetText;
    std::wstring m_builtText;
    float m_targetCenterDipX = 0.0f;
    float m_targetTopDipY = 0.0f;
    float m_containerDipW = 1920.0f;
    float m_delaySec = 0.11f;
    float m_hoverHoldSec = 0.0f;
    float m_cooldownSec = 0.0f;

    // 已构建的几何尺寸（DIP）
    float m_bubbleW = 64.0f;
    float m_bubbleH = 28.0f;
    float m_arrowH = 6.0f;
    float m_shadowPad = 8.0f;
    float m_builtArrowOffset = 32.0f;

    Spring m_opacity{0.0f, 0.0f, 0.0f};
    Spring m_scale{0.88f, 0.0f, 0.88f};
    Spring m_posX{0.0f, 0.0f, 0.0f};
    Spring m_posY{0.0f, 0.0f, 0.0f};
};
