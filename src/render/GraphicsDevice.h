#pragma once

// D3D11 + D2D 1.1 设备。Composition 的 CompositionGraphicsDevice 基于此 D2D 设备创建绘制表面。
class GraphicsDevice {
public:
    GraphicsDevice() = default;
    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;
    ~GraphicsDevice();

    // 创建（或在设备丢失后重建）设备。
    void Create();

    bool CanSampleBackdrop() const { return m_hardwareBackdrop && !GetSystemMetrics(SM_REMOTESESSION); }
    ID3D11Device* D3DDevice() const { return m_d3d.get(); }
    ID2D1Device* D2DDevice() const { return m_d2dDevice.get(); }
    ID2D1Factory1* D2DFactory() const { return m_factory.get(); }
    IDWriteFactory* DWriteFactory() const { return m_dwriteFactory.get(); }
    // 用于创建跨上下文共享的 D2D 资源（位图等）。
    ID2D1DeviceContext* ResourceContext() const { return m_resourceContext.get(); }
    // GPU 被移除/重置时触发（驱动更新、TDR 等），可用于 MsgWaitForMultipleObjects。
    HANDLE DeviceRemovedEvent() const { return m_removedEvent; }
    // 面板隐藏后主动回收驱动暂存显存与系统工作集，保障低配核显电脑轻快运行。
    void TrimMemory();

private:
    void Release();

    winrt::com_ptr<ID3D11Device> m_d3d;
    winrt::com_ptr<ID2D1Factory1> m_factory;
    winrt::com_ptr<IDWriteFactory> m_dwriteFactory;
    winrt::com_ptr<ID2D1Device> m_d2dDevice;
    winrt::com_ptr<ID2D1DeviceContext> m_resourceContext;
    HANDLE m_removedEvent = nullptr;
    DWORD m_removedCookie = 0;
    bool m_hardwareBackdrop = false;
};
