#include "pch.h"

#include "core/Log.h"
#include "render/GraphicsDevice.h"

GraphicsDevice::~GraphicsDevice() {
    Release();
}

void GraphicsDevice::Release() {
    if (m_removedEvent) {
        if (auto d4 = m_d3d.try_as<ID3D11Device4>()) d4->UnregisterDeviceRemoved(m_removedCookie);
        CloseHandle(m_removedEvent);
        m_removedEvent = nullptr;
        m_removedCookie = 0;
    }
    m_resourceContext = nullptr;
    m_d2dDevice = nullptr;
    m_d3d = nullptr;
}

void GraphicsDevice::Create() {
    Release();

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, m_d3d.put(), nullptr, nullptr);
    m_hardwareBackdrop = SUCCEEDED(hr);
    if (FAILED(hr)) {
        LOG(L"Hardware D3D11 device failed (0x%08X), falling back to WARP", hr);
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels,
                                               ARRAYSIZE(levels), D3D11_SDK_VERSION, m_d3d.put(), nullptr,
                                               nullptr));
    }

    // Composition 可能在内部线程访问设备，开启多线程保护。
    winrt::com_ptr<ID3D11DeviceContext> immediate;
    m_d3d->GetImmediateContext(immediate.put());
    if (auto mt = immediate.try_as<ID3D11Multithread>()) mt->SetMultithreadProtected(TRUE);

    if (!m_factory) {
        D2D1_FACTORY_OPTIONS options{};
        winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1),
                                               &options, m_factory.put_void()));
    }
    if (!m_dwriteFactory) {
        winrt::check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                 reinterpret_cast<IUnknown**>(m_dwriteFactory.put())));
    }

    const auto dxgiDevice = m_d3d.as<IDXGIDevice>();
    winrt::com_ptr<IDXGIAdapter> adapter;
    if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.put())) && adapter) {
        // On a headless/virtual desktop the HARDWARE call may still return
        // Basic Render Driver. Its HostBackdrop can be an opaque black texture.
        if (auto adapter1=adapter.try_as<IDXGIAdapter1>()) {
            DXGI_ADAPTER_DESC1 info{};
            if (SUCCEEDED(adapter1->GetDesc1(&info)) && (info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                m_hardwareBackdrop=false;
        }
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            if (desc.VendorId==0x1414 && desc.DeviceId==0x008c) m_hardwareBackdrop=false;
            LOG(L"GraphicsDevice adapter: %s (dedicatedVRAM=%zu MB)", desc.Description,
                static_cast<size_t>(desc.DedicatedVideoMemory / (1024 * 1024)));
        }
    }
    winrt::check_hresult(m_factory->CreateDevice(dxgiDevice.get(), m_d2dDevice.put()));
    winrt::check_hresult(
        m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, m_resourceContext.put()));

    if (auto d4 = m_d3d.try_as<ID3D11Device4>()) {
        m_removedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (m_removedEvent && FAILED(d4->RegisterDeviceRemovedEvent(m_removedEvent, &m_removedCookie))) {
            CloseHandle(m_removedEvent);
            m_removedEvent = nullptr;
        }
    }
    LOG(L"GraphicsDevice created (HostBackdrop=%d)",CanSampleBackdrop()?1:0);
}

void GraphicsDevice::TrimMemory() {
    if (!m_d3d) return;
    if (auto dxgi3 = m_d3d.try_as<IDXGIDevice3>()) {
        dxgi3->Trim();
    }
}
