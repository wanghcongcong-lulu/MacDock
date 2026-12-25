#pragma once

#include <windows.h>
#include <imm.h>
#include <optional>
#include <string>
#include <utility>
#include "ui/TextEditLogic.h"

namespace query_ime {
// Custom text fields draw their own underlined preedit. Preserve the system
// candidate list (and all unrelated flags), suppress just its duplicate text.
constexpr LPARAM InlineContext(LPARAM value) noexcept {
    return value & ~static_cast<LPARAM>(static_cast<ULONG_PTR>(ISC_SHOWUICOMPOSITIONWINDOW));
}
// Do not open a previous result or clear/close the search UI while a candidate
// list owns navigation. Ordinary search keys work again after commit/cancel.
inline bool OwnsKey(const text_edit::TextEditState& edit, WPARAM key) {
    if (edit.imeComp.empty()) return false;
    switch (key) {
        case VK_ESCAPE: case VK_RETURN: case VK_TAB: case VK_BACK: case VK_DELETE:
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
        case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT: return true;
        default: return false;
    }
}

enum class Mode { Direct, DefaultChars };
struct Change {
    bool handled = false;
    bool committed = false;
    bool redraw = false;
};

template<class Reader>
Change Apply(std::wstring& query, text_edit::TextEditState& edit, size_t limit,
             LPARAM flags, Mode mode, Reader&& read) {
    const bool result = (flags & GCS_RESULTSTR) != 0;
    const bool preview = (flags & GCS_COMPSTR) != 0;
    if (!result && !preview) return {};
    // Spotlight normally lets DefWindowProc deliver a WM_CHAR stream. Retain
    // that route for a simple result; only a combined batch needs one atomic edit.
    if (mode == Mode::DefaultChars && result && !preview) {
        const bool redraw = !edit.imeComp.empty();
        edit.imeComp.clear();
        return {false, false, redraw};
    }

    auto text = [&](DWORD field) -> std::optional<std::wstring> {
        const LONG bytes = read(field, nullptr, 0);
        if (bytes < 0 || bytes > 65536 || bytes % sizeof(wchar_t)) return {};
        std::wstring value(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
        if (bytes) {
            const LONG count = read(field, value.data(), static_cast<DWORD>(bytes));
            if (count < 0 || count > bytes || count % sizeof(wchar_t)) return {};
            value.resize(static_cast<size_t>(count) / sizeof(wchar_t));
            while (!value.empty() && value.back() == L'\0') value.pop_back();
        }
        return value;
    };

    // Read both strings before changing the selection. A malformed/incomplete
    // result must not consume it or cause a second commit through DefWindowProc.
    auto committed = result ? text(GCS_RESULTSTR) : std::optional<std::wstring>{L""};
    if (!committed) return {};
    auto pending = preview ? text(GCS_COMPSTR) : std::optional<std::wstring>{L""};
    if (!pending) return {};
    const bool changed = !committed->empty() && text_edit::InsertText(query, edit, *committed, limit);
    edit.imeComp = std::move(*pending);
    return {mode == Mode::Direct || result, changed, true};
}

inline Change Process(HWND hwnd, std::wstring& query, text_edit::TextEditState& edit,
                      size_t limit, LPARAM flags, Mode mode) {
    struct Context {
        HWND window;
        HIMC value;
        ~Context() { if (value) ImmReleaseContext(window, value); }
    } ctx{hwnd, ImmGetContext(hwnd)};
    if (!ctx.value) return {};
    return Apply(query, edit, limit, flags, mode, [&](DWORD field, void* buffer, DWORD size) {
        return ImmGetCompositionStringW(ctx.value, field, buffer, size);
    });
}
}  // namespace query_ime
