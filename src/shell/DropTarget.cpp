#include "pch.h"

#include "shell/DropTarget.h"

#include <atomic>
#include <shlobj.h>

DockDropTarget::DockDropTarget(DropCallbacks callbacks) : m_callbacks(std::move(callbacks)) {}

HRESULT STDMETHODCALLTYPE DockDropTarget::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
        *ppvObject = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE DockDropTarget::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

ULONG STDMETHODCALLTYPE DockDropTarget::Release() {
    const LONG count = InterlockedDecrement(&m_refCount);
    if (count == 0) delete this;
    return static_cast<ULONG>(count);
}

namespace {
std::atomic<uint64_t> g_handledDropSequence{0};

// The owner's callback can revoke the window and release the target synchronously.
struct KeepDropTarget {
    explicit KeepDropTarget(IDropTarget* p) : target(p) { target->AddRef(); }
    ~KeepDropTarget() { target->Release(); }
    IDropTarget* target;
};

struct OwnedMedium {
    STGMEDIUM value{};
    ~OwnedMedium() { if (value.tymed != TYMED_NULL) ReleaseStgMedium(&value); }
};

DWORD ResolveSingleDropEffect(DWORD allowed, DWORD desired, DWORD keyState) {
    DWORD candidates = allowed & desired;
    if (keyState & MK_CONTROL) candidates &= DROPEFFECT_COPY;
    if (candidates & DROPEFFECT_MOVE) return DROPEFFECT_MOVE;
    if (candidates & DROPEFFECT_COPY) return DROPEFFECT_COPY;
    if (candidates & DROPEFFECT_LINK) return DROPEFFECT_LINK;
    return DROPEFFECT_NONE;
}

bool MarkEffect(IDataObject* source, const wchar_t* format, DWORD value) {
    const UINT id = RegisterClipboardFormatW(format);
    if (!id) return false;
    OwnedMedium medium;
    medium.value.hGlobal = GlobalAlloc(GMEM_MOVEABLE, sizeof(value));
    if (!medium.value.hGlobal) return false;
    medium.value.tymed = TYMED_HGLOBAL;
    auto* word = static_cast<DWORD*>(GlobalLock(medium.value.hGlobal));
    if (!word) return false;
    *word = value;
    GlobalUnlock(medium.value.hGlobal);
    FORMATETC fmt{static_cast<CLIPFORMAT>(id), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    // We own the medium even when the source rejects optional shell metadata.
    return source->SetData(&fmt, &medium.value, FALSE) == S_OK;
}
}  // namespace

struct DockDropTarget::DragSession {
    DragSession() = default;
    DragSession(const DragSession&) = delete;
    DragSession& operator=(const DragSession&) = delete;
    ~DragSession() { if (identity) identity->Release(); }
    bool Bind(IDataObject* source) {
        return source && SUCCEEDED(source->QueryInterface(IID_IUnknown,
                       reinterpret_cast<void**>(&identity))) && identity;
    }
    IUnknown* identity = nullptr;     // Owned only on this OLE apartment.
    std::vector<std::wstring> paths;
    DWORD offered = DROPEFFECT_NONE;
};

void DockDropTarget::CancelDragSession() noexcept {
    KeepDropTarget keep(this);
    ++m_epoch;
    m_drag.reset();
}

void DockDropTarget::Detach() noexcept {
    m_detached = true;
    ++m_epoch;
    m_callbacks = {};
    m_drag.reset();
}

uint64_t DockDropTarget::HandledSequence() noexcept {
    return g_handledDropSequence.load(std::memory_order_relaxed);
}

std::vector<std::wstring> DockDropTarget::ExtractFilePaths(IDataObject* source) {
    if (!source) return {};
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    OwnedMedium medium;
    if (FAILED(source->GetData(&fmt, &medium.value)) || medium.value.tymed != TYMED_HGLOBAL ||
        !medium.value.hGlobal) return {};
    // DragQueryFile accepts the original HDROP, not a transient pointer from GlobalLock.
    const auto h = reinterpret_cast<HDROP>(medium.value.hGlobal);
    const UINT count = DragQueryFileW(h, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> paths;
    paths.reserve(std::min<UINT>(count, 256));
    for (UINT i = 0; i < count; ++i) {
        const UINT chars = DragQueryFileW(h, i, nullptr, 0);
        if (!chars || chars > 32767) return {};
        std::wstring path(chars + 1, L'\0');
        if (DragQueryFileW(h, i, path.data(), chars + 1) != chars) return {};
        path.resize(chars);
        paths.emplace_back(std::move(path));
    }
    return paths;
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragEnter(IDataObject* source, DWORD keys, POINTL pt,
                                                    DWORD* effect) {
    KeepDropTarget keep(this);
    const uint64_t epoch = ++m_epoch;
    auto previous = std::move(m_drag);
    if (!effect) return E_POINTER;
    const DWORD allowed = *effect;
    *effect = DROPEFFECT_NONE;
    if (m_detached) return S_OK;
    try {
        auto session = std::make_shared<DragSession>();
        if (!session->Bind(source) || epoch != m_epoch) return S_OK;
        session->paths = ExtractFilePaths(source);
        if (session->paths.empty() || epoch != m_epoch) return S_OK;
        m_drag = std::move(session);
        *effect = allowed;
        return DragOver(keys, pt, effect);
    } catch (...) {
        *effect = DROPEFFECT_NONE;
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragOver(DWORD keys, POINTL pt, DWORD* effect) {
    KeepDropTarget keep(this);
    const auto session = m_drag;
    if (session) session->offered = DROPEFFECT_NONE;
    if (!effect) return E_POINTER;
    const DWORD allowed = *effect;
    *effect = DROPEFFECT_NONE;
    if (!session || !m_callbacks.onDragOver || m_detached) return S_OK;
    const uint64_t epoch = ++m_epoch;
    try {
        const auto over = m_callbacks.onDragOver;
        const DWORD desired = over(POINT{pt.x, pt.y}, session->paths);
        if (epoch == m_epoch && session == m_drag)
            *effect = session->offered = ResolveSingleDropEffect(allowed, desired, keys);
        return S_OK;
    } catch (...) {
        if (epoch == m_epoch) m_drag.reset();
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE DockDropTarget::DragLeave() {
    KeepDropTarget keep(this);
    ++m_epoch;
    auto session = std::move(m_drag);
    try {
        const auto leave = m_callbacks.onDragLeave;
        if (leave && !m_detached) leave();
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE DockDropTarget::Drop(IDataObject* source, DWORD keys, POINTL pt,
                                               DWORD* effect) {
    KeepDropTarget keep(this);
    g_handledDropSequence.fetch_add(1, std::memory_order_relaxed);
    const uint64_t epoch = ++m_epoch;
    if (!effect) {
        m_drag.reset();
        return E_POINTER;
    }
    const DWORD allowed = *effect;
    *effect = DROPEFFECT_NONE;
    // A reentrant data source may reuse effect storage. Publish the
    // physical result only after callback-local COM releases.
    struct Result {
        DWORD* out;
        DWORD value = DROPEFFECT_NONE;
        ~Result() { *out = value; }
    } result{effect};
    auto session = std::move(m_drag);
    if (!session || m_detached) return S_OK;
    try {
        const auto cancel = [&]() -> HRESULT {
            if (m_epoch == epoch) {
                const auto leave = m_callbacks.onDragLeave;
                if (leave) leave();
            }
            return S_OK;
        };
        // Commit cannot create a new preview, use filenames from a previous drag,
        // or silently widen a disallowed operation when modifiers change.
        const DWORD accepted = ResolveSingleDropEffect(allowed, session->offered, keys);
        if (!accepted) return cancel();
        DragSession current;
        if (!current.Bind(source) || current.identity != session->identity || m_epoch != epoch)
            return cancel();
        auto paths = ExtractFilePaths(source);
        if (paths.empty() || paths != session->paths || m_epoch != epoch) return cancel();

        const POINT point{pt.x, pt.y};
        const bool moving = accepted == DROPEFFECT_MOVE;
        const auto checked = moving ? m_callbacks.onMove : m_callbacks.onCopy;
        if (checked && (moving || accepted == DROPEFFECT_COPY)) {
            if (!checked(point, paths) || m_epoch != epoch) return S_OK;
            if (moving) {
                // Target-owned move: report physical NONE, logical MOVE. Never
                // instruct a source to delete originals or retry a completed move.
                if (MarkEffect(source, CFSTR_PERFORMEDDROPEFFECT, DROPEFFECT_NONE) && m_epoch == epoch)
                    MarkEffect(source, CFSTR_LOGICALPERFORMEDDROPEFFECT, DROPEFFECT_MOVE);
            } else {
                result.value = accepted;
            }
        } else if (const auto drop = m_callbacks.onDrop) {
            drop(point, paths);
            if (!moving && m_epoch == epoch) result.value = accepted;
        } else return cancel();
        return S_OK;
    } catch (...) {
        result.value = DROPEFFECT_NONE;
        return E_FAIL;
    }
}
