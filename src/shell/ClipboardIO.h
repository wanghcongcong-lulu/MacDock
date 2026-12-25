#pragma once

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace clipboard_io {

class Session {
public:
    explicit Session(HWND owner) : open(owner && OpenClipboard(owner)) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() { if (open) CloseClipboard(); }
    explicit operator bool() const { return open; }
private:
    bool open;
};

// 始终接管内存。准备数据后再打开并清空剪贴板，只有 SetClipboardData 成功才移交所有权。
inline bool Publish(HWND owner, UINT format, HGLOBAL data, DWORD* sequence = nullptr,
                    DWORD expectedSequence = 0) {
    if (!data) return false;
    Session session(owner);
    if (!session || (expectedSequence && GetClipboardSequenceNumber() != expectedSequence) ||
        !EmptyClipboard() || !SetClipboardData(format, data)) {
        GlobalFree(data);
        return false;
    }
    if (sequence) *sequence = GetClipboardSequenceNumber();
    return true;
}

inline bool WriteText(HWND owner, const std::wstring& text, DWORD* sequence = nullptr,
                      DWORD expectedSequence = 0) {
    const size_t size = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!data) return false;
    void* ptr = GlobalLock(data);
    if (!ptr) {
        GlobalFree(data);
        return false;
    }
    std::memcpy(ptr, text.c_str(), size);
    GlobalUnlock(data);
    return Publish(owner, CF_UNICODETEXT, data, sequence, expectedSequence);
}

// 仅解析调用方持有的 CF_HDROP，不打开或修改系统剪贴板。
inline std::vector<std::wstring> ReadDroppedFiles(HDROP hDrop, UINT& originalCount) {
    originalCount = 0;
    std::vector<std::wstring> dropPaths;
    if (!hDrop) return dropPaths;
    originalCount = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    const UINT cap = std::min<UINT>(originalCount, 32);
    for (UINT i = 0; i < cap; ++i) {
        const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        if (len == 0 || len > 2048) continue;
        std::wstring p(len + 1, L'\0');
        if (DragQueryFileW(hDrop, i, p.data(), len + 1) > 0) {
            p.resize(wcslen(p.c_str()));
            if (!p.empty()) dropPaths.push_back(std::move(p));
        }
    }
    return dropPaths;
}

// 返回的内存块由调用方移交给 Publish 或自行 GlobalFree。
inline HGLOBAL MakeFileDrop(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return nullptr;
    size_t chars = 1;
    for (const auto& p : paths) {
        if (p.empty()) return nullptr;
        chars += p.size() + 1;
    }
    const size_t size = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    if (!data) return nullptr;
    auto* drop = static_cast<DROPFILES*>(GlobalLock(data));
    if (!drop) {
        GlobalFree(data);
        return nullptr;
    }
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    auto* dst = reinterpret_cast<wchar_t*>(drop + 1);
    for (const auto& p : paths) {
        std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
        dst += p.size() + 1;
    }
    GlobalUnlock(data);
    return data;
}

inline bool WriteFiles(HWND owner, const std::vector<std::wstring>& paths, DWORD* sequence = nullptr) {
    return Publish(owner, CF_HDROP, MakeFileDrop(paths), sequence);
}

enum class TextMode { SingleLine, Spaces, Multiline, NoteWithTabs, Password, Raw };

inline std::wstring ReadTextLocked(size_t limit, TextMode mode) {
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) return {};
    const size_t count = GlobalSize(data) / sizeof(wchar_t);
    const auto* ptr = static_cast<const wchar_t*>(GlobalLock(data));
    if (!ptr) return {};
    struct Unlock {
        HANDLE handle;
        ~Unlock() { GlobalUnlock(handle); }
    } unlock{data};
    std::wstring result;
    result.reserve(std::min(count, limit));
    for (size_t i = 0; i < count && ptr[i] && result.size() < limit; ++i) {
        const wchar_t c = ptr[i];
        if (mode == TextMode::Raw || (c >= 32 && !(c == 127 && mode == TextMode::Password)) ||
            (c == L'\t' && mode == TextMode::NoteWithTabs)) {
            result.push_back(c);
        } else if (c == L'\n' && (mode == TextMode::Multiline || mode == TextMode::NoteWithTabs)) {
            result.push_back(c);
        } else if (c == L'\n' && mode == TextMode::Spaces) {
            result.push_back(L' ');
        }
    }
    if (!result.empty() && IS_HIGH_SURROGATE(result.back())) result.pop_back();
    return result;
}

inline std::wstring ReadText(HWND owner, size_t limit, TextMode mode = TextMode::SingleLine) {
    Session session(owner);
    return session ? ReadTextLocked(limit, mode) : std::wstring{};
}

}  // namespace clipboard_io
