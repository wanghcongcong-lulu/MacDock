#pragma once

#include <windows.h>
#include <algorithm>
#include <array>

namespace desktop_layer {

// Explorer reconstruction may revisit a handle or keep yielding new ones.
// Bound both cases; no time-based polling and no heap allocation.
template<class Next, class HasIcons>
HWND FindHost(HWND progman, Next next, HasIcons hasIcons) {
    if (progman && hasIcons(progman)) return progman;
    std::array<HWND, 128> seen{};
    HWND worker{};
    for (auto end = seen.begin(); end != seen.end(); ++end) {
        worker = next(worker);
        if (!worker || std::find(seen.begin(), end, worker) != end) break;
        *end = worker;
        if (hasIcons(worker)) return worker;
    }
    return progman;
}

inline HWND FindHost() {
    return FindHost(
        FindWindowW(L"Progman", nullptr),
        [](HWND previous) { return FindWindowExW(nullptr, previous, L"WorkerW", nullptr); },
        [](HWND parent) { return FindWindowExW(parent, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr; });
}

}  // namespace desktop_layer
