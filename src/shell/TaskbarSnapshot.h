#pragma once
#include <windows.h>
#include <array>
#include <algorithm>

// Snapshot the matching HWNDs *before* asynchronous visibility/Z changes.
// Enumerating by "window after previous" while changing Z order can skip a
// display or visit a recycled handle indefinitely during an Explorer restart.
namespace taskbar_snapshot {
template<class F>
void ForEach(const wchar_t* cls, F&& visit) {
    struct Entry {
        HWND hwnd{};
        DWORD tid{}, pid{};
    };
    std::array<Entry, 128> entries{};
    size_t n = 0;
    HWND cursor = nullptr;
    while (n < entries.size()) {
        cursor = FindWindowExW(nullptr, cursor, cls, nullptr);
        if (!cursor || std::any_of(entries.begin(), entries.begin() + n,
            [cursor](const Entry& e) { return e.hwnd == cursor; })) break;
        auto& e = entries[n++];
        e.hwnd = cursor;
        e.tid = GetWindowThreadProcessId(cursor, &e.pid);
    }
    for (size_t i = 0; i < n; ++i) {
        const auto& e = entries[i];
        wchar_t live[64]{};
        DWORD pid{};
        if (e.tid && e.pid && GetWindowThreadProcessId(e.hwnd, &pid) == e.tid && pid == e.pid &&
            GetClassNameW(e.hwnd, live, ARRAYSIZE(live)) && wcscmp(live, cls) == 0) {
            visit(e.hwnd);
        }
    }
}
}  // namespace taskbar_snapshot
