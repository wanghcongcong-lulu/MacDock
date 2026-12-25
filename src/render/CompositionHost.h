#pragma once

#include "render/GraphicsDevice.h"

// Windows.UI.Composition 宿主：
//  - 当前线程的 DispatcherQueue（Compositor 必需）
//  - DesktopWindowTarget：把视觉树挂到 HWND（WS_EX_NOREDIRECTIONBITMAP）
//  - CompositionGraphicsDevice：用 D2D 往绘制表面上画内容
class CompositionHost {
public:
    void Initialize(HWND hwnd, GraphicsDevice& gfx);
    void SetRenderingDevice(GraphicsDevice& gfx);

    bool CanSampleBackdrop() const { return m_renderDevice && m_renderDevice->CanSampleBackdrop(); }
    const wuc::Compositor& GetCompositor() const { return m_compositor; }
    const wuc::ContainerVisual& Root() const { return m_root; }

    wuc::Desktop::DesktopWindowTarget CreateWindowTarget(HWND hwnd, bool isTopMost);
    wuc::CompositionDrawingSurface CreateDrawingSurface(int width, int height);
    wuc::ICompositionSurface CreateSurfaceForSwapChain(IUnknown* swapChain);

    // 在 CompositionDrawingSurface 图集坐标系（含 BeginDraw 非零 updateOffset 平移）之上叠加局部变换，
    // 严禁直接用裸 ctx->SetTransform(Scale/Rotation) 覆盖导致图集非零偏移表面（如启动台等内置图标）被裁剪消失！
    static D2D1::Matrix3x2F ComposeLocalTransform(const D2D1_MATRIX_3X2_F& localXf,
                                                  const D2D1_MATRIX_3X2_F& baseAtlasXf) {
        return D2D1::Matrix3x2F(
            localXf.m11 * baseAtlasXf.m11 + localXf.m12 * baseAtlasXf.m21,
            localXf.m11 * baseAtlasXf.m12 + localXf.m12 * baseAtlasXf.m22,
            localXf.m21 * baseAtlasXf.m11 + localXf.m22 * baseAtlasXf.m21,
            localXf.m21 * baseAtlasXf.m12 + localXf.m22 * baseAtlasXf.m22,
            localXf.dx * baseAtlasXf.m11 + localXf.dy * baseAtlasXf.m21 + baseAtlasXf.dx,
            localXf.dx * baseAtlasXf.m12 + localXf.dy * baseAtlasXf.m22 + baseAtlasXf.dy);
    }

    struct ScopedTransform {
        ID2D1DeviceContext* ctx = nullptr;
        D2D1_MATRIX_3X2_F saved{};

        ScopedTransform(ID2D1DeviceContext* c, const D2D1_MATRIX_3X2_F& localXf) : ctx(c) {
            if (ctx) {
                ctx->GetTransform(&saved);
                ctx->SetTransform(ComposeLocalTransform(localXf, saved));
            }
        }
        ~ScopedTransform() {
            if (ctx) {
                ctx->SetTransform(saved);
            }
        }
        ScopedTransform(const ScopedTransform&) = delete;
        ScopedTransform& operator=(const ScopedTransform&) = delete;
    };

    // 在绘制表面上用 D2D 绘图。坐标系：左上角 (0,0)，单位为物理像素，已清空为透明。
    template <typename Fn>
    bool Draw(const wuc::CompositionDrawingSurface& surface, int width, int height, Fn&& fn) {
        if (!surface) return false;
        const auto interop = surface.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>();
        winrt::com_ptr<ID2D1DeviceContext> ctx;
        POINT offset{};
        HRESULT hr = interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), ctx.put_void(), &offset);
        if (FAILED(hr)) {
            NoteFailure(hr);
            return false;
        }
        ctx->SetDpi(96.0f, 96.0f);
        const D2D1_MATRIX_3X2_F atlasTransform =
            D2D1::Matrix3x2F::Translation(static_cast<float>(offset.x), static_cast<float>(offset.y));
        ctx->SetTransform(atlasTransform);
        ctx->PushAxisAlignedClip(D2D1::RectF(0, 0, static_cast<float>(width), static_cast<float>(height)),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        struct DrawScopeGuard {
            ID2D1DeviceContext* dc = nullptr;
            ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop* interop = nullptr;
            D2D1_MATRIX_3X2_F transform{};
            bool ended = false;
            ~DrawScopeGuard() {
                if (!ended) {
                    if (dc) {
                        dc->SetTransform(transform);
                        dc->PopAxisAlignedClip();
                    }
                    if (interop) interop->EndDraw();
                }
            }
        } guard{ctx.get(), interop.get(), atlasTransform, false};
        fn(ctx.get());
        ctx->SetTransform(atlasTransform);
        ctx->PopAxisAlignedClip();
        guard.ended = true;
        hr = interop->EndDraw();
        if (FAILED(hr)) {
            NoteFailure(hr);
            return false;
        }
        return true;
    }

    // 上传预乘 BGRA 像素到绘制表面（1:1）。
    bool Upload(const wuc::CompositionDrawingSurface& surface, int width, int height, const void* bgra);

    bool DeviceLost() const { return m_deviceLost; }
    void ClearDeviceLost() { m_deviceLost = false; }
    void MarkDeviceLost() { m_deviceLost = true; }
    void NoteFailure(HRESULT hr);

private:

    winrt::Windows::System::DispatcherQueueController m_dispatcherController{nullptr};
    wuc::Compositor m_compositor{nullptr};
    wuc::Desktop::DesktopWindowTarget m_target{nullptr};
    wuc::ContainerVisual m_root{nullptr};
    wuc::CompositionGraphicsDevice m_graphicsDevice{nullptr};
    GraphicsDevice* m_renderDevice=nullptr;
    bool m_deviceLost = false;
};
