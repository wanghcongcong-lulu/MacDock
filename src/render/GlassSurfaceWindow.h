#pragma once

#include "app/Theme.h"
#include "render/CompositionHost.h"

class GraphicsDevice;

// 轻量共享毛玻璃窗口渲染底座：
// 封装 DesktopWindowTarget、HostBackdrop+GaussianBlur 圆角卡片、高斯外投影与 D2D 前景层。
// 支持 isTopmost=false 模式让 DwmRegisterThumbnail 实时窗口缩略图直接叠加绘制在毛玻璃卡片之上。
class GlassSurfaceWindow {
public:
    void Attach(HWND hwnd, CompositionHost& host, GraphicsDevice& gfx, bool targetTopmost = true);

    void ConfigureCard(float cardWidthDip, float cardHeightDip, float shadowPadDip, float cornerRadiusDip,
                       float dpiScale, const Theme& theme, float blurSigmaDip = 22.0f,
                       float tintAlphaOverride = -1.0f, bool useThemeTintRgb = false);

    void ConfigureFullWindow(int widthPx, int heightPx, float dpiScale, const Theme& theme,
                             float blurSigmaDip = 28.0f, float darkAlpha = 0.50f,
                             bool useThemeTintRgb = false);

    // 专用于菜单栏：支持全透明无底色、智能吸取最大化页面顶部颜色与 0%~85% 连续无断层毛玻璃三种形态！
    void ConfigureMenuBar(int widthPx, int heightPx, float dpiScale, const Theme& theme,
                          float barOpacity = 0.16f);
    void SetMenuBarBackdropState(bool enableBlur, RgbaColor tint, float barOpacity = -1.0f);
    void ReapplyWindowBlurAccent();

    void ApplyTheme(const Theme& theme, float tintAlphaOverride = -1.0f);
    // 窗口隐藏时释放离屏 GPU/D2D 表面与模糊效果，保持长驻零额外显存与极低内存。
    void ReleaseSurfaces();

    // 在前景层（位于卡片区域内，坐标系左上角为 (0,0) 物理像素）执行 D2D 绘制。
    template <typename Fn>
    void DrawForeground(Fn&& fn) {
        if (!m_host || !m_fgSurface) return;
        m_host->Draw(m_fgSurface, m_fgWidthPx, m_fgHeightPx, std::forward<Fn>(fn));
    }

    // 工具：创建常用 DirectWrite 文字格式。
    winrt::com_ptr<IDWriteTextFormat> CreateTextFormat(float sizeDip, DWRITE_FONT_WEIGHT weight,
                                                       DWRITE_TEXT_ALIGNMENT hAlign,
                                                       bool ellipsis = true) const;

    const wuc::ContainerVisual& Root() const { return m_root; }
    const wuc::ContainerVisual& CardVisual() const { return m_cardVisual; }
    void SetCardTransform(float offsetXPx, float offsetYPx, float scale = 1.0f, float opacity = 1.0f);
    int WindowWidthPx() const { return m_winWidthPx; }
    int WindowHeightPx() const { return m_winHeightPx; }
    // 无窗口模式（通知中心面板内的组件实例）：不建合成树，仅记录 DPI 与卡片像素尺寸，
    // 供 CreateTextFormat 与共享内容绘制使用；不得再调用 DrawForeground / ConfigureCard。
    void ConfigureHeadless(GraphicsDevice& gfx, float cardWidthDip, float cardHeightDip, float dpiScale);
    float ShadowPadPx() const { return m_shadowPadPx; }
    float CardWidthPx() const { return m_cardWidthPx; }
    float CardHeightPx() const { return m_cardHeightPx; }
    float DpiScale() const { return m_dpiScale; }

private:
    void RebuildBackdropBrush();
    void RedrawShadow();
    void EnsureMicroNoise();

    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    HWND m_hwnd = nullptr;

    wuc::Desktop::DesktopWindowTarget m_target{nullptr};
    wuc::ContainerVisual m_root{nullptr};
    wuc::ContainerVisual m_cardVisual{nullptr};
    wuc::SpriteVisual m_shadow{nullptr};
    wuc::ContainerVisual m_plate{nullptr};
    wuc::CompositionRoundedRectangleGeometry m_clipGeometry{nullptr};
    wuc::SpriteVisual m_backdrop{nullptr};
    wuc::SpriteVisual m_tint{nullptr};
    wuc::SpriteVisual m_noise{nullptr};
    wuc::CompositionColorBrush m_tintBrush{nullptr};
    wuc::SpriteVisual m_foreground{nullptr};

    wuc::CompositionBackdropBrush m_hostBackdrop{nullptr};
    wuc::CompositionDrawingSurface m_shadowSurface{nullptr};
    wuc::CompositionDrawingSurface m_noiseSurface{nullptr};
    wuc::CompositionDrawingSurface m_fgSurface{nullptr};

    bool m_backdropSupported = false;
    bool m_fullWindow = false;
    bool m_menuBarMode = false;
    bool m_useThemeTintRgb = false;
    bool m_wcaBlurActive = false;
    bool m_menuBarHasCustomState = false;
    bool m_menuBarCustomBlur = false;
    RgbaColor m_menuBarCustomTint{};
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    float m_blurSigmaDip = 22.0f;
    float m_cornerRadiusDip = 12.0f;
    float m_tintAlphaOverride = -1.0f;
    float m_shadowPadPx = 0.0f;
    float m_cardWidthPx = 100.0f;
    float m_cardHeightPx = 100.0f;
    int m_winWidthPx = 100;
    int m_winHeightPx = 100;
    int m_fgWidthPx = 100;
    int m_fgHeightPx = 100;
    int m_fgAllocatedW = 0;
    int m_fgAllocatedH = 0;
    bool m_lastBgValid = false;
    bool m_lastBgGlass = false;
    float m_lastBgSigmaPx = -1.0f;
    float m_lastBgBackdropOp = -1.0f;
    bool m_lastMbValid = false;
    bool m_lastMbBlur = false;
    float m_lastMbSigmaPx = -1.0f;
    int m_lastShadowWinW = 0;
    int m_lastShadowWinH = 0;
    float m_lastShadowRadPx = -1.0f;
    bool m_lastShadowDark = false;
};
