#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "shell/ActivationPolicy.h"
#include "shell/IconExtractor.h"

class CompositionHost;
class GraphicsDevice;

// 1:1 macOS 神奇效果（Genie Effect）高性能硬件加速窗口收敛引擎（v3.2 极速重写）：
// • 桌面极速 BitBlt 捕获（< 1.5ms，仅在被遮挡时回退 PrintWindow）+ D2D1_ALPHA_MODE_IGNORE（零 CPU 像素遍历）
// • 紧凑包围盒动态裁剪画布 + 0.68× 渲染分辨率硬件上采样（填充带宽降低 6~12 倍，告别 4K 全屏重绘卡顿）
// • 彻底移除抖动的 WM_TIMER，由 DockWindow::Step()（DCompositionWaitForCompositorClock 60~240Hz VSync）原生驱动
// • 异步 ShowWindowAsync 最小化并后置计时起点，首帧零卡顿、全程顺滑不掉帧
class GenieMinimizeOverlay {
public:
    using WakeCallback = std::function<void()>;

    GenieMinimizeOverlay() = default;
    GenieMinimizeOverlay(const GenieMinimizeOverlay&) = delete;
    GenieMinimizeOverlay& operator=(const GenieMinimizeOverlay&) = delete;
    ~GenieMinimizeOverlay();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, WakeCallback onWake = {});
    void SetDeviceLostCallback(std::function<void()> onDeviceLost) { m_onDeviceLost = std::move(onDeviceLost); }
    void SetDockPosition(const std::wstring& dockPosition);

    // 崩溃安全紧急恢复：无锁恢复所有被临时禁用 DWM 过渡的外部窗口（供 CrashFilter 与退出链调用）
    static void EmergencyRestoreDwmTransitions();

    // 设置神奇沙漏动画时长（秒，范围 0.20~1.20，默认 0.52 秒）。
    void SetDurationSec(float seconds);
    float DurationSec() const { return m_durationSec; }

    // 轻量级缓存当前前台可见窗口快照（采用 <1.5ms 快速 BitBlt，不阻塞主线程）。
    void CacheWindowSnapshot(HWND hwnd);

    // BUG-9 根治：对当前唯一活跃且允许播放神奇沙漏的前台常规窗口预置 DWMWA_TRANSITIONS_FORCEDISABLED=TRUE，
    // 确保用户直接点击窗口标题栏「─」最小化按钮时，dwm.exe 在同步 xxxMinMaximize 阶段即跳过 Windows 原生缩放动画，
    // 彻底消灭 macOS 神奇沙漏与 Windows 原生最小化双动画重叠；焦点切换或关闭特效时立即无损还原 FALSE。
    void UpdatePreSuppressedForegroundWindow(HWND fgHwnd, bool enableGenie);

    // 捕获窗口画面（若已最小化则取最近缓存帧）并立即启动「咻」一下吸入目标屏幕坐标的神奇漏斗动画。
    bool MinimizeWindowWithGenie(HWND hwnd, int targetScreenX, int targetScreenY, HMONITOR monitor);

    // 当检测到外部已触发最小化事件时，使用缓存帧播放吸入目标 Dock 坐标的神奇动画。
    bool PlayGenieForMinimizedHwnd(HWND hwnd, int targetScreenX, int targetScreenY, HMONITOR monitor);

    // 反向神奇沙漏吐出动画：窗口最小化恢复时从 Dock 图标平滑吐出并零闪烁交棒给真实窗口。
    bool RestoreWindowWithGenie(HWND hwnd, int srcDockX, int srcDockY, HMONITOR monitor);

    bool WasRecentlyRestoredByGenie(HWND hwnd) const;
    HMONITOR SavedMonitorForHwnd(HWND hwnd) const;
    void OnDeviceLost();

    // 由 DockWindow::Step() 在 VSync 时钟上每帧推进，返回是否仍在播放动画。
    bool Step();

    bool IsAnimating() const { return m_active; }
    float LastAvgFrameMs() const { return m_lastAvgFrameMs; }

    // 纯数学辅助（便于单元测试验证时长钳制与正反向进度对称性）
    static float ClampDurationSec(float seconds);
    static float ComputeMeshProgress(float linearT, bool reverse);

private:
    struct CachedSnap {
        std::shared_ptr<const IconBitmap> bmp;
        RECT lastRect{};
        ULONGLONG tickMs = 0;
        bool roundedCorners = true;
        activation_policy::WindowKey key{};
    };

    struct MinimizedSnap {
        std::shared_ptr<const IconBitmap> bmp;
        RECT screenRect{};
        int dockX = 0;
        int dockY = 0;
        HMONITOR monitor = nullptr;
        ULONGLONG tickMs = 0;
        bool roundedCorners = true;
        activation_policy::WindowKey key{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    struct PrintTicket;
    struct PrintRequest;
    std::shared_ptr<PrintTicket> m_pendingPrint;
    static std::shared_ptr<PrintTicket> QueuePrintFallback(activation_policy::WindowKey key, RECT rect,
                                                          const std::shared_ptr<const IconBitmap>& placeholder);
    static void CALLBACK PrintOnWorker(PTP_CALLBACK_INSTANCE instance, void* context) noexcept;
    void AdoptReadyPrint();
    static IconBitmap CaptureHwndFast(HWND hwnd, RECT& outRect, const PrintRequest* print,
                                      bool* outRoundedCorners = nullptr, bool* outCanPrint = nullptr);
    static IconBitmap SynthesizeFallbackSnap(int width, int height);
    static RECT ResolveRestoreTargetRect(HWND hwnd, const RECT& fallbackRect, HMONITOR fallbackMon);
    bool EnsureD3DPipeline();
    bool EnsureRenderTargets(int width, int height);
    bool UploadSourceTextureWithMips(const IconBitmap& bmp);
    void SuppressNativeMinimizeTransition(HWND hwnd);
    void RestoreAllNativeMinimizeTransitionsNow();
    void PollExpiredDwmTransitionRestores();
    void DeferRestoreNativeMinimizeTransition(HWND hwnd, UINT delayMs = 280);
    void EnforceSnapshotMemoryQuota(HWND protectedHwnd = nullptr);
    void SaveMinimizedSnapshot(HWND hwnd, activation_policy::WindowKey key,
                               std::shared_ptr<const IconBitmap> bmp, const RECT& screenRect,
                               int dockX, int dockY, HMONITOR monitor, bool roundedCorners);
    bool StartAnimation(std::shared_ptr<const IconBitmap> bmp, const RECT& srcScreenRect, int targetScreenX,
                        int targetScreenY, HMONITOR monitor, activation_policy::WindowKey minimizeKey, bool reverse,
                        HWND hwndToRestoreOnFinish, bool roundedCorners);
    bool RenderFrame(float t);
    void StopAnimation();
    void ReleaseGpuTargets();

    HWND m_hwnd = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    WakeCallback m_onWake;
    std::function<void()> m_onDeviceLost;
    bool m_dockVertical = false;
    bool m_currentRoundedCorners = true;
    float m_currentCornerRadiusPx = 8.0f;

    wuc::Desktop::DesktopWindowTarget m_target{nullptr};
    wuc::ContainerVisual m_root{nullptr};
    wuc::SpriteVisual m_canvasVisual{nullptr};
    wuc::ICompositionSurface m_swapSurface{nullptr};
    wuc::CompositionSurfaceBrush m_swapBrush{nullptr};

    // D3D11 连续曲面网格 + DXGI DirectComposition 零拷贝翻转交换链（3 缓冲 + 2x MSAA + 8x 各向异性 Mipmap）
    ID3D11Device* m_boundD3D = nullptr;
    winrt::com_ptr<ID3D11VertexShader> m_vs;
    winrt::com_ptr<ID3D11PixelShader> m_ps;
    winrt::com_ptr<ID3D11InputLayout> m_inputLayout;
    winrt::com_ptr<ID3D11Buffer> m_vb;
    winrt::com_ptr<ID3D11Buffer> m_ib;
    winrt::com_ptr<ID3D11Buffer> m_cb;
    winrt::com_ptr<ID3D11SamplerState> m_sampler;
    winrt::com_ptr<ID3D11RasterizerState> m_rasterState;
    winrt::com_ptr<ID3D11BlendState> m_blendState;
    winrt::com_ptr<ID3D11ShaderResourceView> m_srcSrv;
    winrt::com_ptr<IDXGISwapChain1> m_swapChain;
    winrt::com_ptr<ID3D11Texture2D> m_msaaTex;
    winrt::com_ptr<ID3D11RenderTargetView> m_msaaRtv;
    winrt::com_ptr<ID3D11RenderTargetView> m_directBackRtv;
    UINT m_msaaSamples = 1;
    int m_rtW = 0;
    int m_rtH = 0;
    uint32_t m_indexCount = 0;

    std::unordered_map<HWND, CachedSnap> m_cache;
    std::unordered_map<HWND, MinimizedSnap> m_minimizedSnaps;
    activation_policy::WindowKey m_lastAnimatedKey{};
    ULONGLONG m_lastAnimatedTickMs = 0;
    activation_policy::WindowKey m_suppressExternalMinKey{};
    ULONGLONG m_suppressExternalMinTickMs = 0;
    activation_policy::WindowKey m_lastRestoredKey{};
    ULONGLONG m_lastRestoredTickMs = 0;
    HWND m_activeDwmHwnd = nullptr;
    HWND m_preSuppressedFgHwnd = nullptr;
    // P0-10：多句柄 DWM 过渡恢复队列（deadlineMs==0 表示动画进行中，>0 表示到期时间戳），彻底杜绝外部系统窗永久丢动画
    std::unordered_map<HWND, ULONGLONG> m_disabledDwmWindows;

    bool m_active = false;
    bool m_reverse = false;
    HWND m_restoreTargetHwnd = nullptr;
    activation_policy::WindowKey m_restoreKey{};
    activation_policy::WindowKey m_restoreOrigin{};
    bool m_waitingRestoreCommit = false;
    bool m_retriedRestoreFg = false;
    ULONGLONG m_restoreCommitStartMs = 0;
    HMONITOR m_restoreTargetMonitor = nullptr;
    ULONGLONG m_animStartWallMs = 0;
    ULONGLONG m_lastStepWallMs = 0;
    int m_boxLeft = 0;
    int m_boxTop = 0;
    int m_boxW = 640;
    int m_boxH = 480;
    int m_surfW = 480;
    int m_surfH = 360;
    float m_scaleX = 1.0f;
    float m_scaleY = 1.0f;

    RECT m_srcLocal{};
    float m_dstLocalX = 320.0f;
    float m_dstLocalY = 440.0f;
    LARGE_INTEGER m_qpcFreq{};
    LARGE_INTEGER m_startQpc{};
    LARGE_INTEGER m_lastStepQpc{};
    float m_elapsedSec = 0.0f;
    float m_durationSec = 0.52f;

    // 帧耗时统计（用于验证零卡顿）
    int m_frameCount = 0;
    double m_frameMsAccum = 0.0;
    float m_lastAvgFrameMs = 0.0f;
};
