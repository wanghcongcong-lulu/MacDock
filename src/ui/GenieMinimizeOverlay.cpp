#include "pch.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <new>
#include <type_traits>

#include "app/DesignTokens.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "shell/CompatRules.h"
#include "shell/GameWindowLogic.h"
#include "shell/Launcher.h"
#include "shell/WorkAreaLogic.h"
#include "ui/GenieMinimizeOverlay.h"
#include "ui/GenieCaptureSurface.h"
#include "ui/GenieGeometry.h"
#include "ui/GenieShaders.h"

#ifndef DWMWA_TRANSITIONS_FORCEDISABLED
#define DWMWA_TRANSITIONS_FORCEDISABLED 3
#endif

namespace {

// Reject transition placeholders before capture, caching or modifying a foreign DWM attribute.
bool CurrentAnimationFrame(HWND hwnd, RECT& frame) {
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) &&
        !GetWindowRect(hwnd, &frame)) {
        return false;
    }
    if (!genie_geometry::ValidFrame(frame)) return false;
    const HMONITOR monitor = MonitorFromRect(&frame, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    return monitor && GetMonitorInfoW(monitor, &info) && genie_geometry::VisibleFrame(frame, info.rcMonitor);
}

constexpr wchar_t kGenieClass[] = L"MacDockGenieOverlay";
constexpr UINT_PTR kTimerGenieIdleTrim = 1;
constexpr UINT_PTR kTimerGenieRestoreDwm = 2;
constexpr UINT_PTR kTimerGenieWatchdog = 3;
constexpr UINT kGenieIdleTrimMs = 8000;
// Item 9：提升捕获与合成表面上限至 2K 原生物理分辨率（2560×1600），
// 使 1080p/2K 显示器下的 Finder/资源管理器与各类应用展开/吸入动画全程走 1:1 原生像素 BitBlt + SwapChain，
// 彻底根治旧 1024px 降采样导致的动画期间文字发虚、结束瞬间跳变清晰的问题！
constexpr int kMaxCaptureSide = 2560;
constexpr int kMaxSurfaceW = 2560;
constexpr int kMaxSurfaceH = 1600;
constexpr int kMeshRows = 64;
constexpr int kMeshCols = 16;
constexpr int kVertCount = (kMeshRows + 1) * (kMeshCols + 1);
constexpr int kQuadCount = kMeshRows * kMeshCols;
constexpr size_t kMaxTotalSnapBytes = 64ULL * 1024 * 1024;  // 模块3 #3：64MB 总快照内存配额防 264MB 峰值

constexpr size_t kMaxEmergencyDwmHwnds = 32;
// Only the UI thread registers entries. Destruction and emergency cleanup may
// invalidate them without allocating, taking locks or referencing a dying overlay.
struct EmergencyDwmSlot {
    std::atomic<uintptr_t> hwnd{0};
    std::atomic<uint64_t> owner{0};
};
EmergencyDwmSlot g_emergencyDwmHwnds[kMaxEmergencyDwmHwnds]{};

uint64_t DwmOwner(DWORD pid, DWORD tid) noexcept {
    return pid && tid ? (static_cast<uint64_t>(pid) << 32) | tid : 0;
}

uint64_t DwmOwner(HWND hwnd) noexcept {
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    return DwmOwner(pid, tid);
}

void UntrackEmergencyDwmHwnd(HWND hwnd) noexcept {
    if (!hwnd) return;
    const auto raw = reinterpret_cast<uintptr_t>(hwnd);
    for (auto& slot : g_emergencyDwmHwnds) {
        if (slot.hwnd.load(std::memory_order_acquire) != raw) continue;
        auto expected = raw;
        slot.hwnd.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }
}

bool OwnsDwmTransition(HWND hwnd) noexcept {
    if (!hwnd) return false;
    const auto raw = reinterpret_cast<uintptr_t>(hwnd);
    for (auto& slot : g_emergencyDwmHwnds) {
        if (slot.hwnd.load(std::memory_order_acquire) != raw) continue;
        const auto owner = slot.owner.load(std::memory_order_acquire);
        return owner && owner == DwmOwner(hwnd) && slot.hwnd.load(std::memory_order_acquire) == raw;
    }
    return false;
}

bool DisableTrackedDwmTransition(activation_policy::WindowKey key) {
    if (!key) return false;
    const auto hwnd = reinterpret_cast<HWND>(key.hwnd);
    for (auto& slot : g_emergencyDwmHwnds) {
        if (slot.hwnd.load(std::memory_order_acquire) != 0) continue;
        slot.owner.store(DwmOwner(key.pid, key.tid), std::memory_order_relaxed);
        slot.hwnd.store(key.hwnd, std::memory_order_release);
        BOOL disable = TRUE;
        if (activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)) &&
            SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable)))) {
            return true;
        }
        UntrackEmergencyDwmHwnd(hwnd);
        return false;
    }
    // Never change an attribute that the bounded emergency path cannot restore.
    return false;
}

void RestoreDwmSlot(EmergencyDwmSlot& slot, uintptr_t raw) noexcept {
    const auto owner = slot.owner.load(std::memory_order_acquire);
    if (!raw || !slot.hwnd.compare_exchange_strong(raw, 0, std::memory_order_acq_rel)) return;
    const auto hwnd = reinterpret_cast<HWND>(raw);
    if (owner && owner == DwmOwner(hwnd)) {
        BOOL disable = FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
    }
}

void RestoreTrackedDwmTransition(HWND hwnd) noexcept {
    if (!hwnd) return;
    const auto raw = reinterpret_cast<uintptr_t>(hwnd);
    for (auto& slot : g_emergencyDwmHwnds) {
        if (slot.hwnd.load(std::memory_order_acquire) == raw) {
            RestoreDwmSlot(slot, raw);
            return;
        }
    }
}

struct GenieVertex {
    float x;
    float y;
    float u;
    float v;
};

struct alignas(16) GenieConstants {
    float invSurfW;
    float invSurfH;
    float globalOpacity;
    float funnelPhase;
    float cornerRadiusU;
    float cornerRadiusV;
    float shadeDirX;
    float shadeDirY;
};

// C^2 连续五次 S 曲线，首尾一阶与二阶导数均为 0，彻底消除漏斗折角伪影
float SmootherStep(float x) {
    const float t = mathx::Clamp(x, 0.0f, 1.0f);
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

float EaseInOutCubic(float x) {
    const float t = mathx::Clamp(x, 0.0f, 1.0f);
    return (t < 0.5f) ? (4.0f * t * t * t) : (1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

}  // namespace

struct GenieMinimizeOverlay::PrintTicket {
    activation_policy::WindowKey key;
    std::weak_ptr<const IconBitmap> placeholder;
    IconBitmap image;
    std::atomic<bool> ready{false};
};

struct GenieMinimizeOverlay::PrintRequest {
    activation_policy::WindowKey key;
    RECT rect;
    std::weak_ptr<PrintTicket> destination;

    bool Current(HWND hwnd, const RECT& frame) const noexcept {
        return !destination.expired() && rect.left == frame.left && rect.right == frame.right &&
               rect.top == frame.top && rect.bottom == frame.bottom &&
               activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd));
    }
};

namespace {
// No join, UI reference or static C++ owner to destroy during process teardown.
// Only the elected worker touches its DC; a stalled printer prevents a second
// submission, not input, native minimization, device recovery, or shutdown.
constinit std::atomic_flag g_geniePrintBusy = ATOMIC_FLAG_INIT;
static_assert(std::is_trivially_destructible_v<decltype(g_geniePrintBusy)>);

std::shared_ptr<const IconBitmap> ShareGenieSnapshot(IconBitmap&& pixels) noexcept {
    if (pixels.Empty()) return {};
    try {
        return std::make_shared<const IconBitmap>(std::move(pixels));
    } catch (const std::bad_alloc&) {
        return {};  // missing image: the caller will keep an old frame or choose native minimization
    }
}
}  // namespace

std::shared_ptr<GenieMinimizeOverlay::PrintTicket> GenieMinimizeOverlay::QueuePrintFallback(
    activation_policy::WindowKey key, RECT rect, const std::shared_ptr<const IconBitmap>& placeholder) {
    const HWND hwnd = reinterpret_cast<HWND>(key.hwnd);
    if (!key || key.pid == GetCurrentProcessId() || !placeholder || !genie_geometry::ValidFrame(rect) ||
        !IsWindowVisible(hwnd) || IsIconic(hwnd) || !activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd))) {
        return {};
    }
    const int64_t width = static_cast<int64_t>(rect.right) - rect.left;
    const int64_t height = static_cast<int64_t>(rect.bottom) - rect.top;
    if (width > 4096 || height > 4096 || width * height > 4096 * 2160 ||
        g_geniePrintBusy.test_and_set(std::memory_order_acquire)) return {};

    try {
        auto ticket = std::make_shared<PrintTicket>();
        ticket->key = key;
        ticket->placeholder = placeholder;
        auto* request = new PrintRequest{key, rect, ticket};
        if (TrySubmitThreadpoolCallback(&PrintOnWorker, request, nullptr)) return ticket;
        delete request;
    } catch (const std::bad_alloc&) {
        // The immediate animation already has its own usable fallback pixels.
    }
    g_geniePrintBusy.clear(std::memory_order_release);
    return {};
}

void CALLBACK GenieMinimizeOverlay::PrintOnWorker(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
    {
        const std::unique_ptr<PrintRequest> request(static_cast<PrintRequest*>(context));
        const HWND hwnd = reinterpret_cast<HWND>(request->key.hwnd);
        if (request->Current(hwnd, request->rect)) {
            if (instance) CallbackMayRunLong(instance);
            RECT frame{};
            IconBitmap image = CaptureHwndFast(hwnd, frame, request.get());
            if (!image.Empty() && request->Current(hwnd, frame)) {
                if (auto ticket = request->destination.lock()) {
                    ticket->image = std::move(image);
                    ticket->ready.store(true, std::memory_order_release);
                }
            }
        }
    }
    g_geniePrintBusy.clear(std::memory_order_release);
}

// Only the UI thread at an animation boundary or explicit restore may consume
// a completed result. A replaced placeholder invalidates even the same HWND.
void GenieMinimizeOverlay::AdoptReadyPrint() {
    if (!m_pendingPrint || !m_pendingPrint->ready.load(std::memory_order_acquire)) return;
    auto ticket = std::move(m_pendingPrint);
    const HWND hwnd = reinterpret_cast<HWND>(ticket->key.hwnd);
    auto it = m_minimizedSnaps.find(hwnd);
    if (it == m_minimizedSnaps.end() || !it->second.bmp || ticket->placeholder.lock() != it->second.bmp ||
        !activation_policy::Same(ticket->key, it->second.key) || !IsIconic(hwnd) ||
        !activation_policy::Same(ticket->key, Launcher::CurrentWindowKey(hwnd))) return;
    it->second.bmp = std::shared_ptr<const IconBitmap>(ticket, &ticket->image);
    EnforceSnapshotMemoryQuota(hwnd);
}

GenieMinimizeOverlay::~GenieMinimizeOverlay() {
    StopAnimation();
    RestoreAllNativeMinimizeTransitionsNow();
    Launcher::SetDwmDestroyObserver(nullptr);
    ReleaseGpuTargets();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerGenieIdleTrim);
        KillTimer(m_hwnd, kTimerGenieRestoreDwm);
        KillTimer(m_hwnd, kTimerGenieWatchdog);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void GenieMinimizeOverlay::SetDockPosition(const std::wstring& dockPosition) {
    m_dockVertical = (dockPosition == L"left" || dockPosition == L"right");
}

void GenieMinimizeOverlay::EmergencyRestoreDwmTransitions() {
    for (auto& slot : g_emergencyDwmHwnds) {
        RestoreDwmSlot(slot, slot.hwnd.load(std::memory_order_acquire));
    }
}

void GenieMinimizeOverlay::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                      WakeCallback onWake) {
    m_host = &host;
    m_gfx = &gfx;
    m_onWake = std::move(onWake);
    Launcher::SetDwmDestroyObserver(&UntrackEmergencyDwmHwnd);
    QueryPerformanceFrequency(&m_qpcFreq);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.lpfnWndProc = &GenieMinimizeOverlay::WndProc;
    wc.lpszClassName = kGenieClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
            WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kGenieClass, L"MacDockGenie", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;

    const auto& c = host.GetCompositor();
    m_target = host.CreateWindowTarget(m_hwnd, true);
    m_root = c.CreateContainerVisual();
    m_root.RelativeSizeAdjustment({1.0f, 1.0f});
    m_canvasVisual = c.CreateSpriteVisual();
    m_canvasVisual.RelativeSizeAdjustment({1.0f, 1.0f});
    m_root.Children().InsertAtTop(m_canvasVisual);
    m_target.Root(m_root);

    EnsureD3DPipeline();
}

bool GenieMinimizeOverlay::EnsureD3DPipeline() {
    if (!m_gfx || !m_gfx->D3DDevice()) return false;
    ID3D11Device* d3d = m_gfx->D3DDevice();

    if (m_boundD3D == d3d && m_vs && m_ps && m_inputLayout && m_vb && m_ib && m_cb && m_sampler &&
        m_rasterState && m_blendState) {
        return true;
    }

    m_vs = nullptr;
    m_ps = nullptr;
    m_inputLayout = nullptr;
    m_vb = nullptr;
    m_ib = nullptr;
    m_cb = nullptr;
    m_sampler = nullptr;
    m_rasterState = nullptr;
    m_blendState = nullptr;
    m_srcSrv = nullptr;
    ReleaseGpuTargets();
    m_boundD3D = d3d;

    if (FAILED(d3d->CreateVertexShader(kGenieVsBytes, sizeof(kGenieVsBytes), nullptr, m_vs.put()))) {
        return false;
    }
    if (FAILED(d3d->CreatePixelShader(kGeniePsBytes, sizeof(kGeniePsBytes), nullptr, m_ps.put()))) {
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC layoutDesc[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(d3d->CreateInputLayout(layoutDesc, ARRAYSIZE(layoutDesc), kGenieVsBytes, sizeof(kGenieVsBytes),
                                      m_inputLayout.put()))) {
        return false;
    }

    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = static_cast<UINT>(sizeof(GenieVertex) * kVertCount);
    vbDesc.Usage = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(d3d->CreateBuffer(&vbDesc, nullptr, m_vb.put()))) return false;

    std::vector<uint16_t> indices;
    indices.reserve(static_cast<size_t>(kQuadCount) * 6);
    for (int r = 0; r < kMeshRows; ++r) {
        for (int c = 0; c < kMeshCols; ++c) {
            const uint16_t i0 = static_cast<uint16_t>(r * (kMeshCols + 1) + c);
            const uint16_t i1 = static_cast<uint16_t>(i0 + 1);
            const uint16_t i2 = static_cast<uint16_t>(i0 + (kMeshCols + 1));
            const uint16_t i3 = static_cast<uint16_t>(i2 + 1);
            indices.push_back(i0);
            indices.push_back(i1);
            indices.push_back(i2);
            indices.push_back(i1);
            indices.push_back(i3);
            indices.push_back(i2);
        }
    }
    m_indexCount = static_cast<uint32_t>(indices.size());

    D3D11_BUFFER_DESC ibDesc{};
    ibDesc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(uint16_t));
    ibDesc.Usage = D3D11_USAGE_IMMUTABLE;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ibData{indices.data(), 0, 0};
    if (FAILED(d3d->CreateBuffer(&ibDesc, &ibData, m_ib.put()))) return false;

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(GenieConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(d3d->CreateBuffer(&cbDesc, nullptr, m_cb.put()))) return false;

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_ANISOTROPIC;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxAnisotropy = 8;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0.0f;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(d3d->CreateSamplerState(&sampDesc, m_sampler.put()))) return false;

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.MultisampleEnable = TRUE;
    rsDesc.AntialiasedLineEnable = TRUE;
    if (FAILED(d3d->CreateRasterizerState(&rsDesc, m_rasterState.put()))) return false;

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(d3d->CreateBlendState(&bsDesc, m_blendState.put()))) return false;

    return true;
}

void GenieMinimizeOverlay::ReleaseGpuTargets() {
    if (m_canvasVisual) m_canvasVisual.Brush(nullptr);
    m_swapBrush = nullptr;
    m_swapSurface = nullptr;
    m_msaaRtv = nullptr;
    m_msaaTex = nullptr;
    m_directBackRtv = nullptr;
    m_swapChain = nullptr;
    m_msaaSamples = 1;
    m_rtW = 0;
    m_rtH = 0;
}

bool GenieMinimizeOverlay::EnsureRenderTargets(int width, int height) {
    if (!EnsureD3DPipeline() || !m_host) {
        StopAnimation();
        return false;
    }
    if (m_rtW == width && m_rtH == height && m_swapChain && m_swapSurface && m_swapBrush &&
        ((m_msaaSamples > 1 && m_msaaTex && m_msaaRtv) || (m_msaaSamples == 1 && m_directBackRtv))) {
        if (m_canvasVisual) m_canvasVisual.Brush(m_swapBrush);
        return true;
    }

    ID3D11Device* d3d = m_gfx->D3DDevice();
    if (!d3d) {
        StopAnimation();
        return false;
    }

    // 若仅包围盒尺寸变化，原地复用现有 DirectComposition SwapChain（ResizeBuffers 极快且免重建 SurfaceBrush）
    m_msaaRtv = nullptr;
    m_msaaTex = nullptr;
    m_directBackRtv = nullptr;
    if (m_swapChain) {
        winrt::com_ptr<ID3D11DeviceContext> d3dCtx;
        d3d->GetImmediateContext(d3dCtx.put());
        if (d3dCtx) {
            ID3D11RenderTargetView* nullRtv = nullptr;
            d3dCtx->OMSetRenderTargets(1, &nullRtv, nullptr);
            d3dCtx->Flush();
        }
        const HRESULT rzHr = m_swapChain->ResizeBuffers(3, static_cast<UINT>(width), static_cast<UINT>(height),
                                                        DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (FAILED(rzHr)) {
            if (rzHr == DXGI_ERROR_DEVICE_REMOVED || rzHr == DXGI_ERROR_DEVICE_RESET) {
                OnDeviceLost();
                if (m_onDeviceLost) m_onDeviceLost();
                return false;
            }
            ReleaseGpuTargets();
        }
    }

    if (!m_swapChain) {
        winrt::com_ptr<IDXGIDevice> dxgiDev;
        winrt::com_ptr<IDXGIAdapter> adapter;
        winrt::com_ptr<IDXGIFactory2> factory;
        if (FAILED(d3d->QueryInterface(IID_PPV_ARGS(dxgiDev.put()))) || !dxgiDev ||
            FAILED(dxgiDev->GetAdapter(adapter.put())) || !adapter ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put()))) || !factory) {
            StopAnimation();
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = static_cast<UINT>(width);
        scDesc.Height = static_cast<UINT>(height);
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc.Count = 1;
        scDesc.SampleDesc.Quality = 0;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 3;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        scDesc.Flags = 0;

        if (FAILED(factory->CreateSwapChainForComposition(dxgiDev.get(), &scDesc, nullptr, m_swapChain.put())) ||
            !m_swapChain) {
            StopAnimation();
            return false;
        }

        try {
            m_swapSurface = m_host->CreateSurfaceForSwapChain(m_swapChain.get());
            m_swapBrush = m_host->GetCompositor().CreateSurfaceBrush(m_swapSurface);
            m_swapBrush.Stretch(wuc::CompositionStretch::Fill);
            m_swapBrush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
            if (m_canvasVisual) m_canvasVisual.Brush(m_swapBrush);
        } catch (...) {
            ReleaseGpuTargets();
            StopAnimation();
            return false;
        }
    } else if (m_canvasVisual && m_swapBrush) {
        m_canvasVisual.Brush(m_swapBrush);
    }

    // 2x MSAA 兼顾丝滑斜边抗锯齿与轻量化核显带宽（配合 8x 各向异性 Mipmap，显存/带宽仅为旧 4x+D2D 管线的 1/6！）
    UINT qualityLevels = 0;
    if (SUCCEEDED(d3d->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 2, &qualityLevels)) &&
        qualityLevels > 0) {
        m_msaaSamples = 2;
    } else {
        m_msaaSamples = 1;
    }

    if (m_msaaSamples > 1) {
        D3D11_TEXTURE2D_DESC msDesc{};
        msDesc.Width = static_cast<UINT>(width);
        msDesc.Height = static_cast<UINT>(height);
        msDesc.MipLevels = 1;
        msDesc.ArraySize = 1;
        msDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        msDesc.SampleDesc.Count = m_msaaSamples;
        msDesc.SampleDesc.Quality = 0;
        msDesc.Usage = D3D11_USAGE_DEFAULT;
        msDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(d3d->CreateTexture2D(&msDesc, nullptr, m_msaaTex.put())) ||
            FAILED(d3d->CreateRenderTargetView(m_msaaTex.get(), nullptr, m_msaaRtv.put()))) {
            m_msaaTex = nullptr;
            m_msaaRtv = nullptr;
            m_msaaSamples = 1;
        }
    }
    if (m_msaaSamples == 1 && m_swapChain) {
        // 模块3 #1：非 MSAA 路径缓存背缓冲 RTV，避免 240Hz 下每秒重建销毁 240 个 RTV
        winrt::com_ptr<ID3D11Texture2D> backBuf;
        if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuf.put()))) && backBuf) {
            d3d->CreateRenderTargetView(backBuf.get(), nullptr, m_directBackRtv.put());
        }
    }

    m_rtW = width;
    m_rtH = height;
    return true;
}

bool GenieMinimizeOverlay::UploadSourceTextureWithMips(const IconBitmap& bmp) {
    m_srcSrv = nullptr;
    if (bmp.Empty() || !EnsureD3DPipeline()) return false;

    ID3D11Device* d3d = m_gfx->D3DDevice();
    winrt::com_ptr<ID3D11DeviceContext> d3dCtx;
    d3d->GetImmediateContext(d3dCtx.put());
    if (!d3dCtx) return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(bmp.width);
    desc.Height = static_cast<UINT>(bmp.height);
    desc.MipLevels = 0;  // 完整 Mipmap 金字塔，消除漏斗瓶颈极窄压缩时的摩尔纹与像素闪烁
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

    winrt::com_ptr<ID3D11Texture2D> tex;
    if (FAILED(d3d->CreateTexture2D(&desc, nullptr, tex.put()))) return false;

    d3dCtx->UpdateSubresource(tex.get(), 0, nullptr, bmp.bgra.data(),
                              static_cast<UINT>(bmp.width * 4), 0);

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);
    if (FAILED(d3d->CreateShaderResourceView(tex.get(), &srvDesc, m_srcSrv.put()))) return false;

    d3dCtx->GenerateMips(m_srcSrv.get());
    return true;
}

void GenieMinimizeOverlay::SuppressNativeMinimizeTransition(HWND hwnd) {
    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return;

    // P0-10：多句柄到期队列管理：若此前已有活跃句柄但换成了新窗口，为旧窗口排入 280ms 延迟恢复而不是立刻打断保护期
    if (m_activeDwmHwnd && m_activeDwmHwnd != hwnd) {
        DeferRestoreNativeMinimizeTransition(m_activeDwmHwnd, 280);
    }
    m_activeDwmHwnd = hwnd;

    auto it = m_disabledDwmWindows.find(hwnd);
    if (it != m_disabledDwmWindows.end() && !OwnsDwmTransition(hwnd)) {
        UntrackEmergencyDwmHwnd(hwnd);
        m_disabledDwmWindows.erase(it);
        it = m_disabledDwmWindows.end();
    }
    if (it != m_disabledDwmWindows.end()) {
        it->second = 0;  // 重新钉住直至本次动画结束
        return;
    }

    DWORD selfPid = GetCurrentProcessId();
    DWORD winPid = 0;
    GetWindowThreadProcessId(hwnd, &winPid);
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (winPid == selfPid && wcscmp(cls, L"MacDockSettingsWindow") != 0) return;
    if (Launcher::IsElevatedWindow(hwnd)) return;

    // 仅对已知跨进程改 DWM 过渡易卡死的 QQ/TIM/豆包跳过 DWMWA_TRANSITIONS_FORCEDISABLED，
    // 其余浏览器/微信/日常应用与 MacDock 偏好设置窗正常屏蔽 Windows 原生重影，确保神奇沙漏丝滑呈现！
    if (wcscmp(cls, L"TXGuiFoundation") == 0) {
        return;
    }
    const std::wstring exeLow = Str::ToLower(workarea_logic::QueryProcessExeNameSafe(winPid));
    if (exeLow == L"qq.exe" || exeLow == L"tim.exe" || exeLow == L"doubao.exe") {
        return;
    }

    const bool handoff = hwnd == m_preSuppressedFgHwnd && OwnsDwmTransition(hwnd);
    if (hwnd == m_preSuppressedFgHwnd) {
        m_preSuppressedFgHwnd = nullptr;
        if (!handoff) UntrackEmergencyDwmHwnd(hwnd);
    }
    if (!handoff) {
        BOOL alreadyDisabled = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                                            &alreadyDisabled, sizeof(alreadyDisabled))) &&
            alreadyDisabled) return;
        if (!DisableTrackedDwmTransition(key)) return;
    }
    m_disabledDwmWindows[hwnd] = 0;
    if (!m_hwnd || !SetTimer(m_hwnd, kTimerGenieRestoreDwm, 80, nullptr)) {
        RestoreTrackedDwmTransition(hwnd);
        m_disabledDwmWindows.erase(hwnd);
        m_activeDwmHwnd = nullptr;
    }
}

void GenieMinimizeOverlay::RestoreAllNativeMinimizeTransitionsNow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerGenieRestoreDwm);
    }
    RestoreTrackedDwmTransition(m_preSuppressedFgHwnd);
    m_preSuppressedFgHwnd = nullptr;
    for (const auto& [hw, _] : m_disabledDwmWindows) RestoreTrackedDwmTransition(hw);
    m_disabledDwmWindows.clear();
    m_activeDwmHwnd = nullptr;
}

void GenieMinimizeOverlay::PollExpiredDwmTransitionRestores() {
    const ULONGLONG now = GetTickCount64();
    for (auto it = m_disabledDwmWindows.begin(); it != m_disabledDwmWindows.end();) {
        const HWND hw = it->first;
        const ULONGLONG deadline = it->second;
        if (!OwnsDwmTransition(hw)) {
            UntrackEmergencyDwmHwnd(hw);
            if (m_activeDwmHwnd == hw) m_activeDwmHwnd = nullptr;
            it = m_disabledDwmWindows.erase(it);
        } else if (deadline != 0 && now >= deadline) {
            RestoreTrackedDwmTransition(hw);
            if (m_activeDwmHwnd == hw) m_activeDwmHwnd = nullptr;
            it = m_disabledDwmWindows.erase(it);
        } else {
            ++it;
        }
    }
    if (m_disabledDwmWindows.empty() && m_hwnd) {
        KillTimer(m_hwnd, kTimerGenieRestoreDwm);
    }
}

void GenieMinimizeOverlay::DeferRestoreNativeMinimizeTransition(HWND hwnd, UINT delayMs) {
    if (!hwnd) return;
    auto it = m_disabledDwmWindows.find(hwnd);
    if (it == m_disabledDwmWindows.end()) return;
    if (!OwnsDwmTransition(hwnd)) {
        UntrackEmergencyDwmHwnd(hwnd);
        m_disabledDwmWindows.erase(it);
        return;
    }
    if (delayMs == 0 || !m_hwnd || !SetTimer(m_hwnd, kTimerGenieRestoreDwm, 80, nullptr)) {
        RestoreTrackedDwmTransition(hwnd);
        m_disabledDwmWindows.erase(it);
        return;
    }
    it->second = GetTickCount64() + static_cast<ULONGLONG>(delayMs);
}

IconBitmap GenieMinimizeOverlay::CaptureHwndFast(HWND hwnd, RECT& outRect, const PrintRequest* print,
                                                 bool* outRoundedCorners, bool* outCanPrint) {
    IconBitmap bmp;
    if (outCanPrint) *outCanPrint = false;
    if (outRoundedCorners) *outRoundedCorners = false;
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return bmp;

    RECT wr{};
    if (!CurrentAnimationFrame(hwnd, wr) || (print && !print->Current(hwnd, wr))) return bmp;
    const int srcW = wr.right - wr.left;
    const int srcH = wr.bottom - wr.top;
    if (srcW < 40 || srcH < 40) return bmp;
    outRect = wr;
    const bool isMaximized = (IsZoomed(hwnd) != FALSE);
    if (outRoundedCorners) *outRoundedCorners = !isMaximized;

    // 模块3 #2：若前台窗口部分出屏，按与虚拟桌面交集后的 capW×capH 计算 dstW×dstH，彻底避免出屏窗口强行拉伸畸变！
    const auto inFront = [&] {
        const HWND fg = GetForegroundWindow();
        return fg == hwnd || (fg && GetAncestor(fg, GA_ROOTOWNER) == hwnd);
    };
    int capL = wr.left, capT = wr.top, capR = wr.right, capB = wr.bottom;
    bool useScreenBitBlt = false;
    if (!print) {
        if (!inFront()) {
            if (outCanPrint) *outCanPrint = true;
            return bmp;
        }
        const int vLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int64_t vRight = static_cast<int64_t>(vLeft) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int64_t vBottom = static_cast<int64_t>(vTop) + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        capL = std::max<int>(wr.left, vLeft);
        capT = std::max<int>(wr.top, vTop);
        if (vRight <= vLeft || vBottom <= vTop) return bmp;
        capR = static_cast<int>(std::min<int64_t>(wr.right, vRight));
        capB = static_cast<int>(std::min<int64_t>(wr.bottom, vBottom));
        if (!genie_geometry::ValidFrame(RECT{capL, capT, capR, capB})) return bmp;
        useScreenBitBlt = true;
    }
    const int effSrcW = useScreenBitBlt ? (capR - capL) : srcW;
    const int effSrcH = useScreenBitBlt ? (capB - capT) : srcH;
    const float ratio = std::min(1.0f, static_cast<float>(kMaxCaptureSide) /
                                           static_cast<float>(std::max(effSrcW, effSrcH)));
    const int dstW = std::max(40, static_cast<int>(std::lround(effSrcW * ratio)));
    const int dstH = std::max(30, static_cast<int>(std::lround(effSrcH * ratio)));

    using Source = genie_capture::ScreenDC::Source;
    const genie_capture::ScreenDC screen(print ? Source::Memory : Source::Screen);
    const HDC hdcScreen = screen.get();
    const genie_capture::Surface destination(hdcScreen, dstW, dstH);
    const HDC hdcDst = destination.get();
    const void* bits = destination.bits();
    if (!hdcDst || !bits) return bmp;
    SetStretchBltMode(hdcDst, COLORONCOLOR);
    SetBrushOrgEx(hdcDst, 0, 0, nullptr);

    bool ok = false;
    if (useScreenBitBlt) {
        if (!inFront()) return bmp;
        const int capW = capR - capL;
        const int capH = capB - capT;
        if (dstW == capW && dstH == capH) {
            ok = BitBlt(hdcDst, 0, 0, dstW, dstH, hdcScreen, capL, capT, SRCCOPY | CAPTUREBLT) != FALSE;
        } else if (!genie_capture::FitsScratch(capW, capH)) {
            // Scale very large spans directly. Never allocate a full virtual desktop bitmap.
            ok = StretchBlt(hdcDst, 0, 0, dstW, dstH, hdcScreen, capL, capT, capW, capH,
                            SRCCOPY | CAPTUREBLT) != FALSE;
        } else {
            const genie_capture::Surface temp(hdcScreen, capW, capH, genie_capture::Format::Compatible);
            const HDC hdcTmp = temp.get();
            if (hdcTmp && BitBlt(hdcTmp, 0, 0, capW, capH, hdcScreen, capL, capT, SRCCOPY | CAPTUREBLT)) {
                ok = StretchBlt(hdcDst, 0, 0, dstW, dstH, hdcTmp, 0, 0, capW, capH, SRCCOPY) != FALSE;
            }
        }
        if (ok) {
            outRect = {capL, capT, capR, capB};
        }
    }

    // 需求 4 核心防线：严禁对 Electron/Chromium (VS Code/ChatGPT/飞书)、UWP/MSIX、Qt/WPS 等硬件加速合成窗口
    // 跨进程同步调用 PrintWindow(PW_RENDERFULLCONTENT)！该调用会冲刷重定向目标 GPU SwapChain，
    // 不仅经常抓出全黑帧导致点击任务栏图标瞬间闪黑屏，还会直接诱发 Chromium GPU 进程或 Qt 渲染器崩溃闪退！
    wchar_t capCls[96]{};
    const bool knownClass = GetClassNameW(hwnd, capCls, ARRAYSIZE(capCls)) > 0;
    const bool isGpuUnsafeForPrintWindow =
        (wcscmp(capCls, L"Chrome_WidgetWin_1") == 0) ||
        (wcscmp(capCls, L"Chrome_WidgetWin_0") == 0) ||
        (wcscmp(capCls, L"TXGuiFoundation") == 0) ||
        (wcscmp(capCls, L"ApplicationFrameWindow") == 0) ||
        (wcscmp(capCls, L"mmui::MainWindow") == 0) ||
        (wcscmp(capCls, L"OpusApp") == 0) || (wcscmp(capCls, L"XLMAIN") == 0) ||
        (wcscmp(capCls, L"PPTFrameClass") == 0) ||
        (wcsncmp(capCls, L"Qt", 2) == 0) ||
        (wcsncmp(capCls, L"KSO", 3) == 0) ||
        (wcsstr(capCls, L"WPS") != nullptr) ||
        (wcsstr(capCls, L"CefBrowser") != nullptr);

    // 非前台或前台被临时菜单遮挡时，仅对传统 GDI/Win32 窗口使用 PrintWindow(PW_RENDERFULLCONTENT) 离屏补拍！
    if (print && knownClass && !isGpuUnsafeForPrintWindow && !IsHungAppWindow(hwnd)) {
        const genie_capture::Surface full(hdcScreen, srcW, srcH);
        const HDC hdcFull = full.get();
        if (hdcFull && print->Current(hwnd, wr) && !IsIconic(hwnd) &&
            PrintWindow(hwnd, hdcFull, PW_RENDERFULLCONTENT) && print->Current(hwnd, wr)) {
            if (dstW == srcW && dstH == srcH) {
                ok = BitBlt(hdcDst, 0, 0, dstW, dstH, hdcFull, 0, 0, SRCCOPY) != FALSE;
            } else {
                ok = StretchBlt(hdcDst, 0, 0, dstW, dstH, hdcFull, 0, 0, srcW, srcH, SRCCOPY) != FALSE;
            }
        }
    }

    // Defer only a genuine failed copy, not a black-frame rejection, stale
    // foreground, or resource failure that formerly would not print anything.
    if (!ok && !print && outCanPrint) *outCanPrint = true;
    if (!ok || !GdiFlush() || (!print && !inFront())) return bmp;

    // 二次黑帧防线：过滤捕获到全黑帧（RGB 几乎全 0），但豁免纯黑背景终端（CMD / PowerShell / Windows Terminal）并兼查标题栏行防误杀
    const bool isTerminalWindow =
        (wcscmp(capCls, L"ConsoleWindowClass") == 0) ||
        (wcscmp(capCls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0) ||
        (wcscmp(capCls, L"PseudoConsoleWindow") == 0);
    if (!isTerminalWindow) {
        const auto* px = reinterpret_cast<const uint8_t*>(bits);
        const size_t totalPx = static_cast<size_t>(dstW) * dstH;
        const size_t step = std::max<size_t>(1, totalPx / 512);
        size_t nonBlack = 0;
        for (size_t i = 0; i < totalPx; i += step) {
            const uint8_t b = px[i * 4 + 0];
            const uint8_t g = px[i * 4 + 1];
            const uint8_t r = px[i * 4 + 2];
            if (r > 6 || g > 6 || b > 6) {
                ++nonBlack;
                if (nonBlack >= 4) break;
            }
        }
        // 额外抽检顶部标题栏带（如纯黑 IDE/暗色窗标题栏），避免稀疏步长漏扫
        if (nonBlack < 4 && dstH > 16) {
            const int titleRow = std::min(12, dstH - 1);
            const int colStep = std::max(1, dstW / 32);
            for (int x = 0; x < dstW && nonBlack < 4; x += colStep) {
                const size_t idx = (static_cast<size_t>(titleRow) * dstW + x) * 4;
                if (px[idx] > 6 || px[idx + 1] > 6 || px[idx + 2] > 6) ++nonBlack;
            }
        }
        if (nonBlack < 4) return bmp;
    }

    try {
        bmp.bgra.resize(static_cast<size_t>(dstW) * dstH * 4);
    } catch (const std::bad_alloc&) {
        // Leave the original cache/synthesized animation fallback available.
        return {};
    }
    bmp.width = dstW;
    bmp.height = dstH;
    std::memcpy(bmp.bgra.data(), bits, bmp.bgra.size());
    return bmp;
}

IconBitmap GenieMinimizeOverlay::SynthesizeFallbackSnap(int width, int height) {
    IconBitmap bmp;
    const int w = std::clamp(width, 240, 480);
    const int h = std::clamp(height, 160, 320);
    bmp.width = w;
    bmp.height = h;
    try {
        bmp.bgra.resize(static_cast<size_t>(w) * h * 4);
    } catch (const std::bad_alloc&) {
        return {};  // no usable substitute image, fall back to the caller's native path
    }
    for (int y = 0; y < h; ++y) {
        const float fy = static_cast<float>(y) / static_cast<float>(std::max(1, h - 1));
        const bool titleBar = (y < 28);
        for (int x = 0; x < w; ++x) {
            const bool border = (x == 0 || x == w - 1 || y == 0 || y == h - 1);
            uint8_t r = static_cast<uint8_t>(titleBar ? 48 : (34 + fy * 14));
            uint8_t g = static_cast<uint8_t>(titleBar ? 54 : (38 + fy * 16));
            uint8_t b = static_cast<uint8_t>(titleBar ? 66 : (48 + fy * 20));
            if (border) {
                r = 128; g = 136; b = 152;
            }
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            bmp.bgra[idx + 0] = b;
            bmp.bgra[idx + 1] = g;
            bmp.bgra[idx + 2] = r;
            bmp.bgra[idx + 3] = 242;
        }
    }
    return bmp;
}

void GenieMinimizeOverlay::UpdatePreSuppressedForegroundWindow(HWND fgHwnd, bool enableGenie) {
    if (!enableGenie) m_pendingPrint.reset();
    auto releaseCurrentPreSuppressed = [&]() {
        if (!m_preSuppressedFgHwnd) return;
        const HWND oldHw = m_preSuppressedFgHwnd;
        m_preSuppressedFgHwnd = nullptr;
        if (m_disabledDwmWindows.find(oldHw) == m_disabledDwmWindows.end()) {
            RestoreTrackedDwmTransition(oldHw);
        }
    };

    if (!enableGenie || !fgHwnd || !IsWindow(fgHwnd) || !IsWindowVisible(fgHwnd) || IsIconic(fgHwnd)) {
        releaseCurrentPreSuppressed();
        return;
    }
    if (fgHwnd == m_preSuppressedFgHwnd && OwnsDwmTransition(fgHwnd)) {
        return;
    }

    releaseCurrentPreSuppressed();

    if (auto it = m_disabledDwmWindows.find(fgHwnd); it != m_disabledDwmWindows.end()) {
        if (OwnsDwmTransition(fgHwnd)) return;
        UntrackEmergencyDwmHwnd(fgHwnd);
        m_disabledDwmWindows.erase(it);
    }
    const auto key = Launcher::CurrentWindowKey(fgHwnd);
    if (!key) return;
    if (IsHungAppWindow(fgHwnd) || Launcher::IsElevatedWindow(fgHwnd)) {
        return;
    }

    wchar_t cls[96]{};
    if (GetClassNameW(fgHwnd, cls, ARRAYSIZE(cls)) == 0) return;
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"#32768") == 0 || wcscmp(cls, L"TXGuiFoundation") == 0 ||
        game_logic::IsKnownGameWindowClass(cls)) {
        return;
    }

    DWORD winPid = 0;
    GetWindowThreadProcessId(fgHwnd, &winPid);
    if (winPid == GetCurrentProcessId()) {
        if (wcscmp(cls, L"MacDockSettingsWindow") != 0) return;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(fgHwnd, GWL_EXSTYLE);
    if ((exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) return;
    const LONG_PTR style = GetWindowLongPtrW(fgHwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0) return;
    const bool canMinimize =
        ((style & (WS_MINIMIZEBOX | WS_SYSMENU | WS_CAPTION | WS_THICKFRAME)) != 0) ||
        (wcscmp(cls, L"Chrome_WidgetWin_1") == 0) ||
        (wcscmp(cls, L"MacDockSettingsWindow") == 0);
    if (!canMinimize) return;
    RECT frame{};
    if (!CurrentAnimationFrame(fgHwnd, frame)) return;

    const std::wstring exeLow = Str::ToLower(workarea_logic::QueryProcessExeNameSafe(winPid));
    if (exeLow == L"qq.exe" || exeLow == L"tim.exe" || exeLow == L"doubao.exe") {
        return;
    }
    const CompatDecision compat = CompatRules::Evaluate(exeLow, cls);
    if (compat.bypassGenieMinimize) {
        return;
    }

    BOOL alreadyDisabled = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(fgHwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                                        &alreadyDisabled, sizeof(alreadyDisabled))) &&
        alreadyDisabled) {
        return;  // 尊重第三方应用自行禁用 DWM 动画的原始属性，绝不擅自接管或还原为 FALSE
    }

    if (DisableTrackedDwmTransition(key)) m_preSuppressedFgHwnd = fgHwnd;
}

void GenieMinimizeOverlay::CacheWindowSnapshot(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd) || m_active) return;

    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return;
    // 窗口已正常处于桌面可见态：立即释放其旧最小化备份纹理，降低常驻内存占用
    m_minimizedSnaps.erase(hwnd);

    const ULONGLONG now = GetTickCount64();
    if (activation_policy::Same(m_suppressExternalMinKey, key) && (now - m_suppressExternalMinTickMs) < 550) return;

    RECT curWr{};
    if (!CurrentAnimationFrame(hwnd, curWr)) {
        m_cache.erase(hwnd);
        return;
    }

    auto it = m_cache.find(hwnd);
    if (it != m_cache.end() && activation_policy::Same(it->second.key, key) && it->second.bmp && !it->second.bmp->Empty()) {
        const bool sameBounds =
            (std::abs(curWr.left - it->second.lastRect.left) <= 4 &&
             std::abs(curWr.top - it->second.lastRect.top) <= 4 &&
             std::abs(curWr.right - it->second.lastRect.right) <= 4 &&
             std::abs(curWr.bottom - it->second.lastRect.bottom) <= 4);
        // 静态未移动窗口仅每 15 秒低频更新一次快照缓存，彻底消除此前每 1 秒全屏回读造成的动画卡顿！
        if (sameBounds && (now - it->second.tickMs < 15000)) {
            return;
        }
    }

    RECT wr{};
    bool rounded = true;
    IconBitmap snap = CaptureHwndFast(hwnd, wr, nullptr, &rounded);
    if (snap.Empty() || !activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd))) return;

    auto shared = ShareGenieSnapshot(std::move(snap));
    if (!shared) return;
    m_cache[hwnd] = CachedSnap{std::move(shared), wr, now, rounded, key};

    for (auto cur = m_cache.begin(); cur != m_cache.end();) {
        if (!IsWindow(cur->first) || (cur->first != hwnd && now - cur->second.tickMs > 45000)) {
            cur = m_cache.erase(cur);
        } else {
            ++cur;
        }
    }
    while (m_cache.size() > 6) {
        auto oldest = m_cache.begin();
        for (auto curIt = m_cache.begin(); curIt != m_cache.end(); ++curIt) {
            if (curIt->second.tickMs < oldest->second.tickMs) oldest = curIt;
        }
        m_cache.erase(oldest);
    }
    EnforceSnapshotMemoryQuota(hwnd);
}

void GenieMinimizeOverlay::EnforceSnapshotMemoryQuota(HWND protectedHwnd) {
    auto calcBytes = [&]() -> size_t {
        size_t total = 0;
        for (const auto& [_, s] : m_cache) {
            if (s.bmp) total += s.bmp->bgra.size();
        }
        for (const auto& [_, s] : m_minimizedSnaps) {
            if (s.bmp) total += s.bmp->bgra.size();
        }
        return total;
    };
    while (calcBytes() > kMaxTotalSnapBytes) {
        // 优先淘汰未受保护的最老 m_cache，再淘汰最老 m_minimizedSnaps
        auto oldCache = m_cache.end();
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
            if (it->first == protectedHwnd) continue;
            if (oldCache == m_cache.end() || it->second.tickMs < oldCache->second.tickMs) oldCache = it;
        }
        if (oldCache != m_cache.end()) {
            m_cache.erase(oldCache);
            continue;
        }
        auto oldMin = m_minimizedSnaps.end();
        for (auto it = m_minimizedSnaps.begin(); it != m_minimizedSnaps.end(); ++it) {
            if (it->first == protectedHwnd) continue;
            if (oldMin == m_minimizedSnaps.end() || it->second.tickMs < oldMin->second.tickMs) oldMin = it;
        }
        if (oldMin != m_minimizedSnaps.end()) {
            m_minimizedSnaps.erase(oldMin);
            continue;
        }
        break;
    }
}

float GenieMinimizeOverlay::ClampDurationSec(float seconds) {
    // P1-4：遵循系统「减弱动态效果 (Reduce Motion)」无障碍设置，降级为 0.20s 轻淡出
    if (mac_hig::a11y::ReducedMotion()) return 0.20f;
    if (!std::isfinite(seconds)) return 0.52f;
    return mathx::Clamp(seconds, 0.20f, 1.20f);
}

float GenieMinimizeOverlay::ComputeMeshProgress(float linearT, bool reverse) {
    const float clamped = mathx::Clamp(linearT, 0.0f, 1.0f);
    return reverse ? (1.0f - clamped) : clamped;
}

void GenieMinimizeOverlay::SetDurationSec(float seconds) {
    m_durationSec = ClampDurationSec(seconds);
}

bool GenieMinimizeOverlay::WasRecentlyRestoredByGenie(HWND hwnd) const {
    if (!activation_policy::Same(m_lastRestoredKey, Launcher::CurrentWindowKey(hwnd))) return false;
    return (GetTickCount64() - m_lastRestoredTickMs) < 1200;
}

HMONITOR GenieMinimizeOverlay::SavedMonitorForHwnd(HWND hwnd) const {
    if (!hwnd) return nullptr;
    if (auto it = m_minimizedSnaps.find(hwnd); it != m_minimizedSnaps.end() &&
        activation_policy::Same(it->second.key, Launcher::CurrentWindowKey(hwnd))) {
        MONITORINFO info{sizeof(info)};
        if (it->second.monitor && GetMonitorInfoW(it->second.monitor, &info)) return it->second.monitor;
    }
    return nullptr;
}

void GenieMinimizeOverlay::OnDeviceLost() {
    // A reset is not a new activation request. The first frame owns that request.
    StopAnimation();
    ReleaseGpuTargets();
    m_boundD3D = nullptr;
    m_vs = nullptr;
    m_ps = nullptr;
    m_inputLayout = nullptr;
    m_vb = nullptr;
    m_ib = nullptr;
    m_cb = nullptr;
    m_sampler = nullptr;
    m_rasterState = nullptr;
    m_blendState = nullptr;
}

RECT GenieMinimizeOverlay::ResolveRestoreTargetRect(HWND hwnd, const RECT& fallbackRect, HMONITOR fallbackMon) {
    RECT out = fallbackRect;
    if (!hwnd || !IsWindow(hwnd)) return out;

    WINDOWPLACEMENT wp{sizeof(wp)};
    if (GetWindowPlacement(hwnd, &wp)) {
        // 模块3 #3：WINDOWPLACEMENT::rcNormalPosition 是相对主屏工作区原点的坐标，必须先转换为屏幕坐标再传 MonitorFromRect！
        RECT normalScreenRc = wp.rcNormalPosition;
        HMONITOR primaryMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO primaryMi{sizeof(primaryMi)};
        if (primaryMon && GetMonitorInfoW(primaryMon, &primaryMi)) {
            const int pOffX = primaryMi.rcWork.left - primaryMi.rcMonitor.left;
            const int pOffY = primaryMi.rcWork.top - primaryMi.rcMonitor.top;
            OffsetRect(&normalScreenRc, pOffX, pOffY);
        }
        HMONITOR mon = MonitorFromRect(&normalScreenRc, MONITOR_DEFAULTTONEAREST);
        if (!mon) mon = fallbackMon ? fallbackMon : primaryMon;
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(mon, &mi)) {
            if ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0 || wp.showCmd == SW_SHOWMAXIMIZED) {
                MONITORINFO fbMi{sizeof(fbMi)};
                if (fallbackMon && GetMonitorInfoW(fallbackMon, &fbMi)) return fbMi.rcWork;
                return mi.rcWork;
            }
            const int fbW = fallbackRect.right - fallbackRect.left;
            const int fbH = fallbackRect.bottom - fallbackRect.top;
            if (fbW >= 120 && fbH >= 90) {
                RECT inter{};
                if (IntersectRect(&inter, &fallbackRect, &mi.rcWork)) {
                    return fallbackRect;
                }
            }
            const int nw = normalScreenRc.right - normalScreenRc.left;
            const int nh = normalScreenRc.bottom - normalScreenRc.top;
            if (nw >= 120 && nh >= 90) {
                return normalScreenRc;
            }
        }
    }
    return out;
}

void GenieMinimizeOverlay::SaveMinimizedSnapshot(HWND hwnd, activation_policy::WindowKey key,
                                                 std::shared_ptr<const IconBitmap> bmp, const RECT& screenRect,
                                                 int dockX, int dockY, HMONITOR monitor, bool roundedCorners) {
    if (!activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)) || !bmp || bmp->Empty() ||
        !genie_geometry::ValidFrame(screenRect)) return;
    const ULONGLONG now = GetTickCount64();
    m_minimizedSnaps[hwnd] = MinimizedSnap{std::move(bmp), screenRect, dockX, dockY, monitor, now, roundedCorners, key};

    for (auto it = m_minimizedSnaps.begin(); it != m_minimizedSnaps.end();) {
        if (!IsWindow(it->first) || (it->first != hwnd && !IsIconic(it->first) && now - it->second.tickMs > 5000)) {
            it = m_minimizedSnaps.erase(it);
        } else {
            ++it;
        }
    }
    while (m_minimizedSnaps.size() > 12) {
        auto oldest = m_minimizedSnaps.begin();
        for (auto it = m_minimizedSnaps.begin(); it != m_minimizedSnaps.end(); ++it) {
            if (it->second.tickMs < oldest->second.tickMs) oldest = it;
        }
        m_minimizedSnaps.erase(oldest);
    }
    EnforceSnapshotMemoryQuota(hwnd);
}

bool GenieMinimizeOverlay::MinimizeWindowWithGenie(HWND hwnd, int targetScreenX, int targetScreenY,
                                                   HMONITOR monitor) {
    if (!m_hwnd || !m_host || !m_gfx || !hwnd || !IsWindow(hwnd)) return false;
    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return true;  // Do not issue a native fallback for an unidentifiable handle.
    const auto current = [&] { return activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)); };
    if (m_active && !m_reverse && activation_policy::Same(m_lastAnimatedKey, key)) return true;

    RECT wr{};
    if (!CurrentAnimationFrame(hwnd, wr)) {
        LOG(L"GenieMinimize skip: invalid frame hwnd=0x%IX", reinterpret_cast<uintptr_t>(hwnd));
        return !current();
    }
    bool rounded = true;
    std::shared_ptr<const IconBitmap> snap;
    bool canPrint = false;
    IconBitmap fresh = CaptureHwndFast(hwnd, wr, nullptr, &rounded, &canPrint);
    snap = ShareGenieSnapshot(std::move(fresh));
    if (snap) {
        m_cache.erase(hwnd);
    } else {
        auto it = m_cache.find(hwnd);
        if (it != m_cache.end() && activation_policy::Same(it->second.key, key) && it->second.bmp && !it->second.bmp->Empty()) {
            snap = std::move(it->second.bmp);
            wr = it->second.lastRect;
            rounded = it->second.roundedCorners;
            m_cache.erase(it);
        }
    }

    const bool needPrint = !snap || snap->Empty();
    if (needPrint) {
        if (!CurrentAnimationFrame(hwnd, wr)) {
        LOG(L"GenieMinimize skip: invalid frame hwnd=0x%IX", reinterpret_cast<uintptr_t>(hwnd));
        return !current();
    }
        rounded = (IsZoomed(hwnd) == FALSE);
        snap = ShareGenieSnapshot(SynthesizeFallbackSnap(wr.right - wr.left, wr.bottom - wr.top));
        if (!snap) return !current();
    }
    const ULONGLONG now = GetTickCount64();
    if (!current()) return true;  // superseded
    SaveMinimizedSnapshot(hwnd, key, snap, wr, targetScreenX, targetScreenY, monitor, rounded);
    auto pending = needPrint && canPrint ? QueuePrintFallback(key, wr, snap) : nullptr;
    const bool started = StartAnimation(std::move(snap), wr, targetScreenX, targetScreenY, monitor,
                                         key, false, nullptr, rounded);
    if (!current()) return true;  // even failure must not send a fallback to a recycled handle
    if (started && m_active) {
        m_pendingPrint = std::move(pending);
        m_lastAnimatedKey = key;
        m_lastAnimatedTickMs = now;
        m_suppressExternalMinKey = key;
        m_suppressExternalMinTickMs = now;
    }
    return started;
}

bool GenieMinimizeOverlay::PlayGenieForMinimizedHwnd(HWND hwnd, int targetScreenX, int targetScreenY,
                                                     HMONITOR monitor) {
    if (!m_hwnd || !m_host || !m_gfx || !hwnd) return false;
    if (Launcher::IsElevatedWindow(hwnd)) return false;
    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return false;

    const ULONGLONG now = GetTickCount64();
    if (activation_policy::Same(m_suppressExternalMinKey, key) && (now - m_suppressExternalMinTickMs) < 550) {
        m_suppressExternalMinKey = {};
        return false;
    }

    auto it = m_cache.find(hwnd);
    const bool hasCache = (it != m_cache.end() && activation_policy::Same(it->second.key, key) &&
                           it->second.bmp && !it->second.bmp->Empty() && (now - it->second.tickMs) <= 180000);
    std::shared_ptr<const IconBitmap> snap;
    RECT lastRect{};
    bool rounded = true;
    bool needPrint = false;
    if (hasCache) {
        snap = std::move(it->second.bmp);
        lastRect = it->second.lastRect;
        rounded = it->second.roundedCorners;
        m_cache.erase(it);
    } else {
        bool canPrint = false;
        snap = ShareGenieSnapshot(CaptureHwndFast(hwnd, lastRect, nullptr, &rounded, &canPrint));
        if (!snap) {
            lastRect = ResolveRestoreTargetRect(hwnd, lastRect, monitor);
            if (!genie_geometry::ValidFrame(lastRect)) return false;
            const int rw = lastRect.right - lastRect.left;
            const int rh = lastRect.bottom - lastRect.top;
            if (rw < 60 || rh < 45) return false;
            snap = ShareGenieSnapshot(SynthesizeFallbackSnap(rw, rh));
            if (!snap) return false;
            needPrint = canPrint;
        }
    }

    if (!activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd))) return false;
    SaveMinimizedSnapshot(hwnd, key, snap, lastRect, targetScreenX, targetScreenY, monitor, rounded);
    if (m_active) return false;

    auto pending = needPrint ? QueuePrintFallback(key, lastRect, snap) : nullptr;
    if (!StartAnimation(std::move(snap), lastRect, targetScreenX, targetScreenY, monitor,
                        {}, false, nullptr, rounded)) return false;
    m_pendingPrint = std::move(pending);
    m_lastAnimatedKey = key;
    m_lastAnimatedTickMs = now;
    SuppressNativeMinimizeTransition(hwnd);
    return true;
}

bool GenieMinimizeOverlay::RestoreWindowWithGenie(HWND hwnd, int srcDockX, int srcDockY, HMONITOR monitor) {
    if (!m_hwnd || !m_host || !m_gfx || !hwnd || !IsWindow(hwnd) || !IsIconic(hwnd)) return false;
    if (Launcher::IsElevatedWindow(hwnd)) return false;
    const auto key = Launcher::CurrentWindowKey(hwnd);
    if (!key) return false;
    if (m_active && m_reverse && activation_policy::Same(m_restoreKey, key)) return true;
    if (m_pendingPrint && activation_policy::Same(m_pendingPrint->key, key)) AdoptReadyPrint();
    else m_pendingPrint.reset();

    std::shared_ptr<const IconBitmap> snap;
    RECT fallbackRect{};
    int effDockX = srcDockX;
    int effDockY = srcDockY;
    HMONITOR effMon = monitor;
    bool rounded = true;

    if (auto it = m_minimizedSnaps.find(hwnd);
        it != m_minimizedSnaps.end() && activation_policy::Same(it->second.key, key) &&
        it->second.bmp && !it->second.bmp->Empty()) {
        snap = it->second.bmp;  // 零拷贝共享只读快照
        fallbackRect = it->second.screenRect;
        rounded = it->second.roundedCorners;
        if (effDockX == 0 && effDockY == 0) {
            effDockX = it->second.dockX;
            effDockY = it->second.dockY;
        }
        if (!effMon) effMon = it->second.monitor;
    } else if (auto cit = m_cache.find(hwnd); cit != m_cache.end() && activation_policy::Same(cit->second.key, key) &&
               cit->second.bmp && !cit->second.bmp->Empty()) {
        snap = cit->second.bmp;
        fallbackRect = cit->second.lastRect;
        rounded = cit->second.roundedCorners;
    }

    const RECT targetRect = ResolveRestoreTargetRect(hwnd, fallbackRect, effMon);
    if (!genie_geometry::ValidFrame(targetRect) || targetRect.right - targetRect.left < 60 ||
        targetRect.bottom - targetRect.top < 45) {
        return false;
    }
    if (!snap || snap->Empty()) {
        return false;
    }

    // 必须在反向神奇沙漏完全展开 1:1 覆盖目标区域后再激活恢复真实窗口（t >= 1.0f），
    // 严禁在 t = 0 提前调用 ActivateIfCurrent，否则真实窗口会先瞬间弹出/闪白并叠加原生 DWM 缩放，造成严重的“呼出动画出现两次”！
    const auto intent = Launcher::BeginIntent();
    if (!intent.validInput || !intent.foreground) return false;
    const auto current = [&] {
        return activation_policy::Same(key, Launcher::CurrentWindowKey(hwnd)) &&
               Launcher::IntentCurrent(intent, hwnd);
    };
    if (activation_policy::Same(m_suppressExternalMinKey, key)) m_suppressExternalMinKey = {};
    if (!StartAnimation(std::move(snap), targetRect, effDockX, effDockY, effMon, {}, true, hwnd, rounded)) {
        // Only a still-current click is eligible for DockWindow's native fallback.
        return !current();
    }
    if (!current()) {
        StopAnimation();
        return true;
    }
    m_restoreKey = key;
    m_restoreOrigin = intent.foreground;
    m_restoreTargetMonitor = effMon;
    m_lastRestoredKey = key;
    m_lastRestoredTickMs = GetTickCount64();
    SuppressNativeMinimizeTransition(hwnd);
    return true;
}

bool GenieMinimizeOverlay::StartAnimation(std::shared_ptr<const IconBitmap> bmp, const RECT& srcScreenRect,
                                          int targetScreenX, int targetScreenY, HMONITOR monitor,
                                          activation_policy::WindowKey minimizeKey, bool reverse,
                                          HWND hwndToRestoreOnFinish, bool roundedCorners) {
    const HWND hwndToMinimizeAfterCapture = reinterpret_cast<HWND>(minimizeKey.hwnd);
    const auto ownsTarget = [&] {
        return !hwndToMinimizeAfterCapture ||
               activation_policy::Same(minimizeKey, Launcher::CurrentWindowKey(hwndToMinimizeAfterCapture));
    };
    if (!ownsTarget() || !bmp || bmp->Empty() || !genie_geometry::ValidFrame(srcScreenRect)) return false;
    POINT destination{targetScreenX, targetScreenY};
    const HMONITOR dstMon = monitor ? monitor : MonitorFromPoint(destination, MONITOR_DEFAULTTONEAREST);
    const HMONITOR srcMon = MonitorFromRect(&srcScreenRect, MONITOR_DEFAULTTONULL);
    MONITORINFO miDst{sizeof(miDst)}, miSrc{sizeof(miSrc)};
    if (dstMon && GetMonitorInfoW(dstMon, &miDst)) {
        // 若 Dock 边缘坐标因高 DPI 四舍五入略微超出显示器边界（160px 内），夹紧至屏幕可见边缘，防止 BuildPlan 静默取消动画
        if (destination.x >= miDst.rcMonitor.left - 160 && destination.x <= miDst.rcMonitor.right + 160 &&
            destination.y >= miDst.rcMonitor.top - 160 && destination.y <= miDst.rcMonitor.bottom + 160) {
            destination.x = std::clamp(destination.x, miDst.rcMonitor.left, miDst.rcMonitor.right - 1);
            destination.y = std::clamp(destination.y, miDst.rcMonitor.top, miDst.rcMonitor.bottom - 1);
            targetScreenX = destination.x;
            targetScreenY = destination.y;
        }
    }
    genie_geometry::Plan plan;
    if (!srcMon || !dstMon || !GetMonitorInfoW(dstMon, &miDst) || !GetMonitorInfoW(srcMon, &miSrc) ||
        !genie_geometry::BuildPlan(srcScreenRect, destination, miSrc.rcMonitor, miDst.rcMonitor,
                                   kMaxSurfaceW, kMaxSurfaceH, plan)) {
        LOG(L"GenieStart skip: BuildPlan failed rev=%d src=[%ld,%ld,%ld,%ld] dst=[%ld,%ld]",
            reverse ? 1 : 0, srcScreenRect.left, srcScreenRect.top, srcScreenRect.right, srcScreenRect.bottom,
            destination.x, destination.y);
        return false;
    }
    // Superseded effects have no pending foreground action to replay.
    StopAnimation();
    m_boxLeft = plan.box.left;
    m_boxTop = plan.box.top;
    m_boxW = plan.box.right - plan.box.left;
    m_boxH = plan.box.bottom - plan.box.top;
    m_surfW = plan.surface.cx;
    m_surfH = plan.surface.cy;
    m_scaleX = static_cast<float>(m_surfW) / static_cast<float>(m_boxW);
    m_scaleY = static_cast<float>(m_surfH) / static_cast<float>(m_boxH);

    m_srcLocal = {
        srcScreenRect.left - m_boxLeft,
        srcScreenRect.top - m_boxTop,
        srcScreenRect.right - m_boxLeft,
        srcScreenRect.bottom - m_boxTop,
    };
    m_dstLocalX = static_cast<float>(targetScreenX - m_boxLeft);
    m_dstLocalY = static_cast<float>(targetScreenY - m_boxTop);

    // LOCAL-303: every command caller already has one native fallback on false.
    auto abortStart = [this]() {
        StopAnimation();
        return false;
    };

    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerGenieIdleTrim);
    }

    if (!UploadSourceTextureWithMips(*bmp) || !EnsureRenderTargets(m_surfW, m_surfH)) {
        return abortStart();
    }

    UINT monDpiX = 96, monDpiY = 96;
    if (srcMon && SUCCEEDED(GetDpiForMonitor(srcMon, MDT_EFFECTIVE_DPI, &monDpiX, &monDpiY))) {
        m_currentCornerRadiusPx = 8.0f * (static_cast<float>(monDpiX) / 96.0f);
    } else {
        m_currentCornerRadiusPx = 8.0f;
    }
    m_currentRoundedCorners = roundedCorners;

    m_active = true;
    m_reverse = reverse;
    // Until the first successful Present, even the device-loss path must leave fallback to the caller.
    m_restoreTargetHwnd = nullptr;
    m_waitingRestoreCommit = false;
    m_retriedRestoreFg = false;
    m_restoreCommitStartMs = 0;
    m_restoreTargetMonitor = nullptr;
    m_restoreKey = {};
    m_restoreOrigin = {};
    m_durationSec = ClampDurationSec(m_durationSec);
    m_elapsedSec = 0.0f;
    m_frameCount = 0;
    m_frameMsAccum = 0.0;

    // 模块3 #1：先将隐藏态窗口移动到新包围盒位置，再 Present 首帧像素并显示，彻底杜绝旧位置残影闪屏！
    if (!ownsTarget() ||
        !SetWindowPos(m_hwnd, HWND_TOPMOST, m_boxLeft, m_boxTop, m_boxW, m_boxH, SWP_NOACTIVATE)) {
        return abortStart();
    }
    try {
        if (!ownsTarget() || !RenderFrame(ComputeMeshProgress(0.0f, m_reverse)) || !m_active || !ownsTarget()) {
            return abortStart();
        }
    } catch (...) {
        return abortStart();
    }
    if (!SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW)) return abortStart();
    m_restoreTargetHwnd = hwndToRestoreOnFinish;

    if (!m_reverse && hwndToMinimizeAfterCapture) {
        if (!ownsTarget()) return abortStart();
        SuppressNativeMinimizeTransition(hwndToMinimizeAfterCapture);
        if (!ownsTarget()) return abortStart();
        // UX-23：统一走 Launcher::MinimizeWindow（对标准窗口使用 WM_SYSCOMMAND SC_MINIMIZE，保护部分客户端内部状态机）
        if (!Launcher::MinimizeWindow(hwndToMinimizeAfterCapture)) {
            StopAnimation();
            return true;  // already attempted; no duplicate native request or phantom animation
        }
    }

    QueryPerformanceCounter(&m_startQpc);
    m_lastStepQpc = m_startQpc;
    const ULONGLONG nowWall = GetTickCount64();
    m_animStartWallMs = nowWall;
    m_lastStepWallMs = nowWall;
    if (m_hwnd) {
        SetTimer(m_hwnd, kTimerGenieWatchdog, 120, nullptr);
    }
    if (m_onWake) m_onWake();
    return true;
}

bool GenieMinimizeOverlay::RenderFrame(float t) {
    if (!m_active || !m_srcSrv || !m_swapChain || !m_host || !m_gfx) return false;

    ID3D11Device* d3d = m_gfx->D3DDevice();
    if (!d3d || d3d != m_boundD3D) return false;
    winrt::com_ptr<ID3D11DeviceContext> d3dCtx;
    d3d->GetImmediateContext(d3dCtx.put());
    if (!d3dCtx) return false;

    LARGE_INTEGER f0{}, f1{};
    QueryPerformanceCounter(&f0);

    const float funnelPhase = EaseInOutCubic(t / 0.40f);
    const float slidePhase = EaseInOutCubic(std::max(0.0f, (t - 0.10f) / 0.90f));
    const float leadPhase = EaseInOutCubic(std::min(1.0f, t * 1.18f));
    const float fadeAlpha = (t < 0.86f) ? 1.0f : mathx::Clamp((1.0f - t) / 0.14f, 0.0f, 1.0f);

    const float srcL = static_cast<float>(m_srcLocal.left) * m_scaleX;
    const float srcT = static_cast<float>(m_srcLocal.top) * m_scaleY;
    const float srcR = static_cast<float>(m_srcLocal.right) * m_scaleX;
    const float srcB = static_cast<float>(m_srcLocal.bottom) * m_scaleY;
    const float dstX = m_dstLocalX * m_scaleX;
    const float dstY = m_dstLocalY * m_scaleY;
    const float srcCenterX = (srcL + srcR) * 0.5f;
    const float srcCenterY = (srcT + srcB) * 0.5f;
    // 模块3 #3：由 Dock 实际停靠方向决定主轴（底/顶 Dock 恒定纵向漏斗，左/右 Dock 恒定横向漏斗），杜绝带鱼屏底部 Dock 误走横向侧吸！
    const bool horizontalSuction = m_dockVertical;

    // 预计算横/纵半波正弦查找表，消除每帧千次 std::sin 调用
    static const std::array<float, kMeshCols + 1> kSinCol = []() {
        std::array<float, kMeshCols + 1> a{};
        for (int c = 0; c <= kMeshCols; ++c) {
            a[c] = std::sin((static_cast<float>(c) / static_cast<float>(kMeshCols)) * 3.14159265f);
        }
        return a;
    }();
    static const std::array<float, kMeshRows + 1> kSinRow = []() {
        std::array<float, kMeshRows + 1> a{};
        for (int r = 0; r <= kMeshRows; ++r) {
            a[r] = std::sin((static_cast<float>(r) / static_cast<float>(kMeshRows)) * 3.14159265f);
        }
        return a;
    }();

    D3D11_MAPPED_SUBRESOURCE mappedVb{};
    const HRESULT mapVbHr = d3dCtx->Map(m_vb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedVb);
    if (FAILED(mapVbHr)) {
        if (mapVbHr == DXGI_ERROR_DEVICE_REMOVED || mapVbHr == DXGI_ERROR_DEVICE_RESET) {
            OnDeviceLost();
            if (m_onDeviceLost) m_onDeviceLost();
        }
        return false;
    }
    auto* verts = static_cast<GenieVertex*>(mappedVb.pData);

    const float skewPow = 1.0f + 0.22f * slidePhase;
    if (!horizontalSuction) {
        const bool toBottom = (dstY >= srcCenterY);
        const float halfNeck = 13.0f * m_scaleX;
        const float dstLeft = dstX - halfNeck;
        const float dstRight = dstX + halfNeck;

        const float anchorStartY = toBottom ? srcT : srcB;
        const float anchorLeadStartY = toBottom ? srcB : srcT;
        const float trailY = mathx::Lerp(anchorStartY, dstY, slidePhase);
        const float leadY = mathx::Lerp(anchorLeadStartY, dstY, leadPhase);
        const float totalSpan = std::max(1.0f, std::fabs(dstY - anchorStartY));
        const float invSpan = 1.0f / totalSpan;
        const float bowBase = (toBottom ? 2.8f : -2.8f) * m_scaleY * slidePhase * (1.0f - slidePhase);

        for (int r = 0; r <= kMeshRows; ++r) {
            const float v = static_cast<float>(r) / static_cast<float>(kMeshRows);
            const float along = toBottom ? v : (1.0f - v);
            const float skewed = std::pow(along, skewPow);
            const float baseY = mathx::Lerp(trailY, leadY, skewed);
            const float normDist = mathx::Clamp(std::fabs(baseY - anchorStartY) * invSpan, 0.0f, 1.0f);
            const float sCurve = SmootherStep(normDist);

            const float rowL = mathx::Lerp(srcL, mathx::Lerp(srcL, dstLeft, sCurve), funnelPhase);
            const float rowR = mathx::Lerp(srcR, mathx::Lerp(srcR, dstRight, sCurve), funnelPhase);
            const float rowSpan = rowR - rowL;
            const float bowAmp = bowBase * (1.0f - along);
            GenieVertex* rowVerts = verts + r * (kMeshCols + 1);

            for (int c = 0; c <= kMeshCols; ++c) {
                const float u = static_cast<float>(c) / static_cast<float>(kMeshCols);
                rowVerts[c] = {rowL + rowSpan * u, baseY + kSinCol[c] * bowAmp, u, v};
            }
        }
    } else {
        const bool toRight = (dstX >= srcCenterX);
        const float halfNeck = 13.0f * m_scaleY;
        const float dstTop = dstY - halfNeck;
        const float dstBot = dstY + halfNeck;

        const float anchorStartX = toRight ? srcL : srcR;
        const float anchorLeadStartX = toRight ? srcR : srcL;
        const float trailX = mathx::Lerp(anchorStartX, dstX, slidePhase);
        const float leadX = mathx::Lerp(anchorLeadStartX, dstX, leadPhase);
        const float totalSpan = std::max(1.0f, std::fabs(dstX - anchorStartX));
        const float invSpan = 1.0f / totalSpan;
        const float bowBase = (toRight ? 2.8f : -2.8f) * m_scaleX * slidePhase * (1.0f - slidePhase);

        // 先按列预计算与 r 无关的参数（仅 17 次 pow，避免 65×17 重复计算）
        float colBaseX[kMeshCols + 1];
        float colTopY[kMeshCols + 1];
        float colSpanY[kMeshCols + 1];
        float colBow[kMeshCols + 1];
        for (int c = 0; c <= kMeshCols; ++c) {
            const float u = static_cast<float>(c) / static_cast<float>(kMeshCols);
            const float along = toRight ? u : (1.0f - u);
            const float skewed = std::pow(along, skewPow);
            const float baseX = mathx::Lerp(trailX, leadX, skewed);
            const float normDist = mathx::Clamp(std::fabs(baseX - anchorStartX) * invSpan, 0.0f, 1.0f);
            const float sCurve = SmootherStep(normDist);
            const float ct = mathx::Lerp(srcT, mathx::Lerp(srcT, dstTop, sCurve), funnelPhase);
            const float cb = mathx::Lerp(srcB, mathx::Lerp(srcB, dstBot, sCurve), funnelPhase);
            colBaseX[c] = baseX;
            colTopY[c] = ct;
            colSpanY[c] = cb - ct;
            colBow[c] = bowBase * (1.0f - along);
        }

        for (int r = 0; r <= kMeshRows; ++r) {
            const float v = static_cast<float>(r) / static_cast<float>(kMeshRows);
            const float sinV = kSinRow[r];
            GenieVertex* rowVerts = verts + r * (kMeshCols + 1);
            for (int c = 0; c <= kMeshCols; ++c) {
                const float u = static_cast<float>(c) / static_cast<float>(kMeshCols);
                rowVerts[c] = {colBaseX[c] + sinV * colBow[c], colTopY[c] + colSpanY[c] * v, u, v};
            }
        }
    }
    d3dCtx->Unmap(m_vb.get(), 0);

    D3D11_MAPPED_SUBRESOURCE mappedCb{};
    if (SUCCEEDED(d3dCtx->Map(m_cb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb))) {
        auto* cb = static_cast<GenieConstants*>(mappedCb.pData);
        cb->invSurfW = 1.0f / static_cast<float>(std::max(1, m_surfW));
        cb->invSurfH = 1.0f / static_cast<float>(std::max(1, m_surfH));
        cb->globalOpacity = fadeAlpha;
        cb->funnelPhase = funnelPhase;
        const float srcPixW = std::max(40.0f, static_cast<float>(m_srcLocal.right - m_srcLocal.left));
        const float srcPixH = std::max(30.0f, static_cast<float>(m_srcLocal.bottom - m_srcLocal.top));
        if (m_currentRoundedCorners) {
            cb->cornerRadiusU = mathx::Clamp(m_currentCornerRadiusPx / srcPixW, 0.0f, 0.12f);
            cb->cornerRadiusV = mathx::Clamp(m_currentCornerRadiusPx / srcPixH, 0.0f, 0.12f);
        } else {
            cb->cornerRadiusU = 0.0f;
            cb->cornerRadiusV = 0.0f;
        }
        if (horizontalSuction) {
            cb->shadeDirX = (dstX >= srcCenterX) ? 1.0f : -1.0f;
            cb->shadeDirY = 0.0f;
        } else {
            cb->shadeDirX = 0.0f;
            cb->shadeDirY = (dstY >= srcCenterY) ? 1.0f : -1.0f;
        }
        d3dCtx->Unmap(m_cb.get(), 0);
    } else {
        return false;  // Never reuse constants from a previous window or display.
    }

    winrt::com_ptr<ID3D11Texture2D> backBuf;
    const HRESULT bufHr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuf.put()));
    if (FAILED(bufHr) || !backBuf) {
        if (bufHr == DXGI_ERROR_DEVICE_REMOVED || bufHr == DXGI_ERROR_DEVICE_RESET) {
            OnDeviceLost();
            if (m_onDeviceLost) m_onDeviceLost();
        }
        return false;
    }

    ID3D11RenderTargetView* rtv = nullptr;
    if (m_msaaSamples > 1 && m_msaaRtv) {
        rtv = m_msaaRtv.get();
    } else {
        if (!m_directBackRtv) {
            if (FAILED(d3d->CreateRenderTargetView(backBuf.get(), nullptr, m_directBackRtv.put())) ||
                !m_directBackRtv) {
                return false;
            }
        }
        rtv = m_directBackRtv.get();
    }

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    d3dCtx->ClearRenderTargetView(rtv, clearColor);
    d3dCtx->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(m_surfW);
    vp.Height = static_cast<float>(m_surfH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    d3dCtx->RSSetViewports(1, &vp);
    d3dCtx->RSSetState(m_rasterState.get());

    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    d3dCtx->OMSetBlendState(m_blendState.get(), blendFactor, 0xFFFFFFFFu);

    const UINT stride = sizeof(GenieVertex);
    const UINT vbOffset = 0;
    ID3D11Buffer* vbRaw = m_vb.get();
    ID3D11Buffer* cbRaw = m_cb.get();
    ID3D11ShaderResourceView* srvRaw = m_srcSrv.get();
    ID3D11SamplerState* sampRaw = m_sampler.get();

    d3dCtx->IASetInputLayout(m_inputLayout.get());
    d3dCtx->IASetVertexBuffers(0, 1, &vbRaw, &stride, &vbOffset);
    d3dCtx->IASetIndexBuffer(m_ib.get(), DXGI_FORMAT_R16_UINT, 0);
    d3dCtx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    d3dCtx->VSSetShader(m_vs.get(), nullptr, 0);
    d3dCtx->VSSetConstantBuffers(0, 1, &cbRaw);
    d3dCtx->PSSetShader(m_ps.get(), nullptr, 0);
    d3dCtx->PSSetConstantBuffers(0, 1, &cbRaw);
    d3dCtx->PSSetShaderResources(0, 1, &srvRaw);
    d3dCtx->PSSetSamplers(0, 1, &sampRaw);

    d3dCtx->DrawIndexed(m_indexCount, 0, 0);

    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    d3dCtx->OMSetRenderTargets(1, &nullRtv, nullptr);
    d3dCtx->PSSetShaderResources(0, 1, &nullSrv);

    if (m_msaaSamples > 1 && m_msaaTex) {
        d3dCtx->ResolveSubresource(backBuf.get(), 0, m_msaaTex.get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
    }

    // 零 D2D 拷贝直出 DirectComposition 翻转队列，检测 DXGI_ERROR_DEVICE_REMOVED/RESET 立即触发设备恢复自愈！
    const HRESULT presentHr = m_swapChain->Present(0, 0);
    if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET) {
        OnDeviceLost();
        if (m_onDeviceLost) m_onDeviceLost();
        return false;
    }

    if (FAILED(presentHr)) {
        LOG(L"GenieRender fail: Present hr=0x%08lX rev=%d", static_cast<unsigned long>(presentHr), m_reverse ? 1 : 0);
        return false;
    }
    // DXGI_STATUS_OCCLUDED (0x087A0001) 是非错误状态（窗口刚从 SW_HIDE 首帧预渲染尚未 SWP_SHOWWINDOW 时常出现），
    // 绝不可据此中止整个最小化/恢复沙漏动画！
    if (presentHr != DXGI_STATUS_OCCLUDED) {
        QueryPerformanceCounter(&f1);
        const double ms = static_cast<double>(f1.QuadPart - f0.QuadPart) * 1000.0 /
                          static_cast<double>(std::max<LONGLONG>(1, m_qpcFreq.QuadPart));
        m_frameMsAccum += ms;
        ++m_frameCount;
    }
    return true;
}

bool GenieMinimizeOverlay::Step() {
    if (!m_active) return false;
    m_lastStepWallMs = GetTickCount64();

    if (m_reverse && m_restoreTargetHwnd && m_restoreKey) {
        if (!activation_policy::Same(m_restoreKey, Launcher::CurrentWindowKey(m_restoreTargetHwnd))) {
            StopAnimation();
            return false;
        }
        const HWND fg = GetForegroundWindow();
        const auto foreground = Launcher::CurrentWindowKey(fg);
        const bool focused = activation_policy::OwnsFocus(
            m_restoreKey, foreground, Launcher::CurrentWindowKey(fg ? GetAncestor(fg, GA_ROOTOWNER) : nullptr));
        if (m_waitingRestoreCommit) {
            const ULONGLONG waited = GetTickCount64() - m_restoreCommitStartMs;
            const bool isUnminimized = (!IsIconic(m_restoreTargetHwnd) && IsWindowVisible(m_restoreTargetHwnd));
            if (isUnminimized && !focused && waited >= 90 && waited < 140 && !m_retriedRestoreFg) {
                if (foreground && foreground.pid != GetCurrentProcessId() &&
                    m_restoreOrigin && !activation_policy::Same(foreground, m_restoreOrigin)) {
                    StopAnimation();
                    return false;
                }
                m_retriedRestoreFg = true;
                SwitchToThisWindow(m_restoreTargetHwnd, TRUE);
            }
            if ((isUnminimized && focused && waited >= 65) || (isUnminimized && waited >= 165) || waited >= 260) {
                if (isUnminimized) {
                    m_minimizedSnaps.erase(m_restoreTargetHwnd);
                }
                if (m_frameCount > 0) m_lastAvgFrameMs = static_cast<float>(m_frameMsAccum / m_frameCount);
                StopAnimation();
                return false;
            }
            return true;
        }
        // 动画展开期间若用户主动切到了另一个无关第三方窗口（Alt+Tab 等），立刻取消避免抢焦点；
        // 忽略瞬态空前台或 MacDock 自身窗口以免误杀正常呼出动画。
        if (!focused && foreground && foreground.pid != GetCurrentProcessId() &&
            m_restoreOrigin && !activation_policy::Same(foreground, m_restoreOrigin)) {
            StopAnimation();
            return false;
        }
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const float rawDt = static_cast<float>(static_cast<double>(now.QuadPart - m_lastStepQpc.QuadPart) /
                                           static_cast<double>(std::max<LONGLONG>(1, m_qpcFreq.QuadPart)));
    m_lastStepQpc = now;
    // 兼容 240Hz/360Hz 高刷极短帧间隔，同时钳制单帧上限 <= 33ms 防止偶发系统卡顿跳过动画
    m_elapsedSec += mathx::Clamp(rawDt, 0.0005f, 0.033f);
    const float t = mathx::Clamp(m_elapsedSec / m_durationSec, 0.0f, 1.0f);

    auto failFrame = [this]() {
        if (m_active) StopAnimation();
        return false;
    };
    if (t >= 1.0f) {
        if (m_reverse && m_restoreTargetHwnd && IsWindow(m_restoreTargetHwnd)) {
            // 反向吐出最后一帧 1:1 盖住目标区域，在 DWM 过渡禁用态下无缝唤醒真实窗口，彻底杜绝双动画与白屏闪现！
            if (!RenderFrame(0.0f) || !m_active) return failFrame();
            if (!activation_policy::Same(m_restoreKey, Launcher::CurrentWindowKey(m_restoreTargetHwnd))) {
                return failFrame();
            }
            SuppressNativeMinimizeTransition(m_restoreTargetHwnd);
            m_lastRestoredKey = m_restoreKey;
            m_lastRestoredTickMs = GetTickCount64();
            Launcher::ActivateWindow(m_restoreTargetHwnd, m_restoreTargetMonitor);
            m_waitingRestoreCommit = true;
            m_retriedRestoreFg = false;
            m_restoreCommitStartMs = GetTickCount64();
            return true;
        }
        if (m_frameCount > 0) {
            m_lastAvgFrameMs = static_cast<float>(m_frameMsAccum / m_frameCount);
        }
        AdoptReadyPrint();
        StopAnimation();
        return false;
    }

    if (!RenderFrame(ComputeMeshProgress(t, m_reverse))) return failFrame();
    return true;
}

void GenieMinimizeOverlay::StopAnimation() {
    m_pendingPrint.reset();
    m_active = false;
    m_reverse = false;
    m_waitingRestoreCommit = false;
    m_retriedRestoreFg = false;
    m_restoreCommitStartMs = 0;
    m_restoreTargetMonitor = nullptr;
    m_restoreKey = {};
    m_restoreOrigin = {};
    m_restoreTargetHwnd = nullptr;
    // P0-10：将当前活跃窗口（及全部钉住句柄）加入 280ms 延迟恢复队列，绝不覆盖或丢失其他窗口的恢复计划
    if (m_activeDwmHwnd) {
        DeferRestoreNativeMinimizeTransition(m_activeDwmHwnd, 280);
        m_activeDwmHwnd = nullptr;
    }
    const ULONGLONG fallbackDeadline = GetTickCount64() + 280ULL;
    for (auto& [hw, deadline] : m_disabledDwmWindows) {
        if (deadline == 0) deadline = fallbackDeadline;
    }
    if (!m_disabledDwmWindows.empty() && m_hwnd) {
        SetTimer(m_hwnd, kTimerGenieRestoreDwm, 80, nullptr);
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerGenieWatchdog);
        ShowWindow(m_hwnd, SW_HIDE);
        SetWindowPos(m_hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_HIDEWINDOW);
        SetTimer(m_hwnd, kTimerGenieIdleTrim, kGenieIdleTrimMs, nullptr);
    }
    m_srcSrv = nullptr;
}

LRESULT CALLBACK GenieMinimizeOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_TIMER && wParam == kTimerGenieRestoreDwm) {
        if (auto* self = reinterpret_cast<GenieMinimizeOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            // P0-10：队列非空绝不提前 KillTimer，逐项核查到期时间并无损恢复
            self->PollExpiredDwmTransitionRestores();
        } else {
            KillTimer(hwnd, kTimerGenieRestoreDwm);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerGenieWatchdog) {
        if (auto* self = reinterpret_cast<GenieMinimizeOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            if (!self->m_active) {
                KillTimer(hwnd, kTimerGenieWatchdog);
                if (IsWindowVisible(hwnd)) {
                    ShowWindow(hwnd, SW_HIDE);
                }
            } else {
                const ULONGLONG nowMs = GetTickCount64();
                const ULONGLONG maxWallMs = static_cast<ULONGLONG>(
                    std::max(1000.0f, self->m_durationSec * 2200.0f + 450.0f));
                if (self->m_animStartWallMs != 0 && (nowMs - self->m_animStartWallMs) >= maxWallMs) {
                    // 硬性墙钟超时兜底：防止半截漏斗永久残留空中；若为反向呼出尚未交接，必须补调恢复避免目标永久最小化！
                    const bool needRestore = self->m_reverse && !self->m_waitingRestoreCommit &&
                                             self->m_restoreTargetHwnd && IsWindow(self->m_restoreTargetHwnd);
                    const HWND pendingHwnd = needRestore ? self->m_restoreTargetHwnd : nullptr;
                    const auto pendingKey = needRestore ? self->m_restoreKey : activation_policy::WindowKey{};
                    const HMONITOR pendingMon = needRestore ? self->m_restoreTargetMonitor : nullptr;
                    const auto pendingOrigin = needRestore ? self->m_restoreOrigin : activation_policy::WindowKey{};
                    self->StopAnimation();
                    if (pendingHwnd && IsIconic(pendingHwnd) &&
                        activation_policy::Same(pendingKey, Launcher::CurrentWindowKey(pendingHwnd))) {
                        const HWND fgNow = GetForegroundWindow();
                        const auto fgKey = Launcher::CurrentWindowKey(fgNow);
                        const bool switchedAway = fgKey && fgKey.pid != GetCurrentProcessId() &&
                                                  pendingOrigin && !activation_policy::Same(fgKey, pendingOrigin) &&
                                                  !activation_policy::OwnsFocus(pendingKey, fgKey,
                                                      Launcher::CurrentWindowKey(fgNow ? GetAncestor(fgNow, GA_ROOTOWNER) : nullptr));
                        if (!switchedAway) {
                            Launcher::ActivateWindow(pendingHwnd, pendingMon);
                        }
                    }
                } else if (self->m_lastStepWallMs != 0 && (nowMs - self->m_lastStepWallMs) >= 160ULL) {
                    self->Step();
                }
            }
        } else {
            KillTimer(hwnd, kTimerGenieWatchdog);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerGenieIdleTrim) {
        KillTimer(hwnd, kTimerGenieIdleTrim);
        if (auto* self = reinterpret_cast<GenieMinimizeOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            if (!self->m_active) {
                self->ReleaseGpuTargets();
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
