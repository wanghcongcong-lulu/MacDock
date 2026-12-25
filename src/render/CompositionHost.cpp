#include "pch.h"

#include "core/Log.h"
#include "render/CompositionHost.h"

namespace abi = ABI::Windows::UI::Composition;
using winrt::Windows::Graphics::SizeInt32;
using winrt::Windows::Graphics::DirectX::DirectXAlphaMode;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;

void CompositionHost::Initialize(HWND hwnd, GraphicsDevice& gfx) {
    if (!winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) {
        DispatcherQueueOptions options{sizeof(DispatcherQueueOptions), DQTYPE_THREAD_CURRENT, DQTAT_COM_NONE};
        winrt::check_hresult(CreateDispatcherQueueController(
            options, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(
                         winrt::put_abi(m_dispatcherController))));
    }

    m_compositor = wuc::Compositor();

    const auto desktopInterop = m_compositor.as<abi::Desktop::ICompositorDesktopInterop>();
    winrt::check_hresult(desktopInterop->CreateDesktopWindowTarget(
        hwnd, TRUE, reinterpret_cast<abi::Desktop::IDesktopWindowTarget**>(winrt::put_abi(m_target))));

    m_root = m_compositor.CreateContainerVisual();
    m_root.RelativeSizeAdjustment({1.0f, 1.0f});
    m_target.Root(m_root);

    const auto interop = m_compositor.as<abi::ICompositorInterop>();
    winrt::check_hresult(interop->CreateGraphicsDevice(
        gfx.D2DDevice(), reinterpret_cast<abi::ICompositionGraphicsDevice**>(winrt::put_abi(m_graphicsDevice))));

    m_renderDevice=&gfx;
    LOG(L"CompositionHost initialized");
}

void CompositionHost::SetRenderingDevice(GraphicsDevice& gfx) {
    const auto interop = m_graphicsDevice.as<abi::ICompositionGraphicsDeviceInterop>();
    winrt::check_hresult(interop->SetRenderingDevice(gfx.D2DDevice()));
    m_renderDevice=&gfx;
}

wuc::Desktop::DesktopWindowTarget CompositionHost::CreateWindowTarget(HWND hwnd, bool isTopMost) {
    wuc::Desktop::DesktopWindowTarget target{nullptr};
    const auto desktopInterop = m_compositor.as<abi::Desktop::ICompositorDesktopInterop>();
    winrt::check_hresult(desktopInterop->CreateDesktopWindowTarget(
        hwnd, isTopMost ? TRUE : FALSE,
        reinterpret_cast<abi::Desktop::IDesktopWindowTarget**>(winrt::put_abi(target))));
    return target;
}

wuc::CompositionDrawingSurface CompositionHost::CreateDrawingSurface(int width, int height) {
    return m_graphicsDevice.CreateDrawingSurface2(SizeInt32{std::max(1, width), std::max(1, height)},
                                                  DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                                  DirectXAlphaMode::Premultiplied);
}

wuc::ICompositionSurface CompositionHost::CreateSurfaceForSwapChain(IUnknown* swapChain) {
    if (!m_compositor || !swapChain) return nullptr;
    wuc::ICompositionSurface surface{nullptr};
    const auto interop = m_compositor.as<abi::ICompositorInterop>();
    winrt::check_hresult(interop->CreateCompositionSurfaceForSwapChain(
        swapChain, reinterpret_cast<abi::ICompositionSurface**>(winrt::put_abi(surface))));
    return surface;
}

bool CompositionHost::Upload(const wuc::CompositionDrawingSurface& surface, int width, int height,
                             const void* bgra) {
    return Draw(surface, width, height, [&](ID2D1DeviceContext* ctx) {
        winrt::com_ptr<ID2D1Bitmap1> bitmap;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)), bgra,
                                        static_cast<UINT32>(width) * 4, props, bitmap.put()))) {
            ctx->DrawImage(bitmap.get(), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        }
    });
}

void CompositionHost::NoteFailure(HRESULT hr) {
    LOG(L"Surface draw failed: 0x%08X", static_cast<unsigned>(hr));
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
        hr == D2DERR_RECREATE_TARGET) {
        m_deviceLost = true;
    }
}
