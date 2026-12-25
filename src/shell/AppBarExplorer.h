#pragma once

#include <windows.h>

// Appbar registrations live in Explorer, not on the numeric window handle.
// A TaskbarCreated generation is checked separately by each interrupted call.
struct AppBarExplorer {
    HWND hwnd{};
    DWORD pid{}, tid{};
    bool operator==(const AppBarExplorer&) const = default;

    static AppBarExplorer Current() {
        AppBarExplorer shell{};
        shell.hwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (shell.hwnd) shell.tid = GetWindowThreadProcessId(shell.hwnd, &shell.pid);
        return shell.tid && shell.pid ? shell : AppBarExplorer{};
    }

    bool Ready() const {
        return hwnd && *this == Current() && !IsHungAppWindow(hwnd);
    }
};
