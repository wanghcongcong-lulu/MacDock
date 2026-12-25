#pragma once

#include <windows.h>

#include <array>
#include <functional>
#include <string>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/IconExtractor.h"

class CompositionHost;
class GraphicsDevice;

// Item 20：新用户 / 版本升级一次性非阻塞原生 macOS 风格引导弹窗：
// • 严格遵循 Apple macOS Sequoia / HIG 克制极简视觉语言（自适应浅色/深色系统模式、无浮夸霓虹与光扫特效），
//   内嵌 5 张原生 macOS 日光质感 16:9 视觉图（RCDATA 零外部文件依赖）与柔和交叉淡入切换动效；
// • 涵盖程序坞、左上角 Finder 栏个性化设置、多屏与神奇效果、桌面收纳与 GPU 监控、零打扰策略；
// • 右上角常驻低调「跳过 / Skip」按钮（支持 Esc / 红灯关闭 / 左右方向键），点击即落盘版本号不再重复弹出。
class OnboardingWindow {
public:
    OnboardingWindow() = default;
    OnboardingWindow(const OnboardingWindow&) = delete;
    OnboardingWindow& operator=(const OnboardingWindow&) = delete;
    ~OnboardingWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    std::function<void(bool openSettings)> onDismissed);
    void Show(int onboardingMode, const Theme& sysTheme, HMONITOR monitor, float dpiScale, bool useAppleFont);
    void Hide(bool notifyDismissed = false, bool openSettings = false);
    void ReleaseSurfaces();
    bool IsVisible() const { return m_visible; }

private:
    static constexpr int kSlideCount = 5;
    static constexpr float kCardWidthDip = 712.0f;
    static constexpr float kCardHeightDip = 590.0f;
    static constexpr float kShadowPadDip = 22.0f;
    static constexpr float kCornerRadiusDip = 18.0f;
    static constexpr float kStageXDip = 24.0f;
    static constexpr float kStageYDip = 48.0f;
    static constexpr float kStageWidthDip = 664.0f;
    static constexpr float kStageHeightDip = 374.0f;  // 标准 16:9 原生画幅

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureFormats();
    void EnsureSlideBitmaps(ID2D1DeviceContext* ctx);
    void Redraw();
    void DrawSlideImage(ID2D1DeviceContext* ctx, int slideIdx, const D2D1_RECT_F& stageRc,
                        float s, float t, float alpha, float shiftXPx);
    void DrawDemoStage(ID2D1DeviceContext* ctx, const D2D1_RECT_F& stageRc, float s, float t);

    // 命中区编号：0=无, 1=跳过Skip, 2=上一步, 3=继续/开始使用, 4=关闭红点, 5=打开偏好设置,
    // 6=画面左上角Finder偏好设置热点, 7=画面底部Dock右键偏好设置热点, 10..14=页码点
    int HitTest(float dipX, float dipY) const;
    void HandleButtonClick(int hit);
    void SwitchToSlide(int nextSlide);

    HINSTANCE m_hInst = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    std::function<void(bool openSettings)> m_onDismissed;

    winrt::com_ptr<IDWriteTextFormat> m_headerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_eyebrowFmt;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bodyFmt;
    winrt::com_ptr<IDWriteTextFormat> m_btnFmt;
    winrt::com_ptr<IDWriteTextFormat> m_calloutFmt;
    float m_formatsDpi = 0.0f;
    bool m_formatsAppleFont = true;

    std::array<IconBitmap, kSlideCount> m_slideCpuBmps;
    std::array<winrt::com_ptr<ID2D1Bitmap1>, kSlideCount> m_slideGpuBmps;
    ID2D1DeviceContext* m_gpuBmpOwnerCtx = nullptr;
    bool m_cpuBmpsLoaded = false;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    bool m_useAppleFont = true;
    bool m_darkMode = false;
    bool m_visible = false;
    bool m_dismissNotified = false;
    int m_mode = 1;  // 1=首次下载, 2=版本升级
    int m_slide = 0;
    int m_prevSlide = -1;
    int m_slideDir = 1;
    int m_hoverHit = 0;
    int m_pressedHit = 0;
    bool m_layingOut = false;
    void Layout(HMONITOR monitor, const RECT* suggested=nullptr);
    uint64_t m_slideStartMs = 0;
};
