#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct DropCallbacks {
    // 拖动经过时回调，返回期望的 OLE 拖放效果（DROPEFFECT_COPY / DROPEFFECT_MOVE / DROPEFFECT_NONE）。
    std::function<DWORD(POINT screenPt, const std::vector<std::wstring>& paths)> onDragOver;
    std::function<void()> onDragLeave;
    std::function<void(POINT screenPt, const std::vector<std::wstring>& paths)> onDrop;
    // Optional checked handlers: true means synchronous completion, not queued work.
    std::function<bool(POINT screenPt, const std::vector<std::wstring>& paths)> onMove;
    std::function<bool(POINT screenPt, const std::vector<std::wstring>& paths)> onCopy;
};

// 封装 OLE IDropTarget，用于接收从桌面或资源管理器拖入 Dock 的文件/快捷方式/应用。
class DockDropTarget final : public IDropTarget {
public:
    explicit DockDropTarget(DropCallbacks callbacks);
    ~DockDropTarget() { Detach(); }
    void Detach() noexcept;
    // Invalidate both an established drag and an in-progress GetData on a
    // desktop transition. The owner clears its own preview; no new UI callback.
    void CancelDragSession() noexcept;
    static uint64_t HandledSequence() noexcept;

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDropTarget
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt,
                                        DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt,
                                   DWORD* pdwEffect) override;

private:
    static std::vector<std::wstring> ExtractFilePaths(IDataObject* pDataObj);

    LONG m_refCount = 1;
    DropCallbacks m_callbacks;
    struct DragSession;
    std::shared_ptr<DragSession> m_drag;
    uint64_t m_epoch = 0;
    bool m_detached = false;
};
