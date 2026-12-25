#pragma once

#include <dwmapi.h>
#include <windows.h>
#include "shell/DesktopLayer.h"

namespace desktop_zorder {

inline HWND FindDesktopIconsHostHwnd() {
    if (const HWND host = desktop_layer::FindHost()) return host;
    return GetShellWindow();
}

inline bool IsDesktopLayerWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return false;
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0 ||
           wcsncmp(cls, L"WPEngine", 8) == 0 || wcsncmp(cls, L"LivelyWallpaper", 15) == 0;
}

inline bool IsMacDockDesktopCompanionClass(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return false;
    return wcscmp(cls, L"MacDockDesktopWidgetItem") == 0 || wcscmp(cls, L"MacDockDesktopOrganizerBox") == 0;
}

inline bool IsShellInfraNonAppWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return true;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return true;
    return wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"DummyDWMListenerWindow") == 0 || wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
           wcscmp(cls, L"EdgeUiInputWndClass") == 0 || wcscmp(cls, L"#32768") == 0 ||
           wcsncmp(cls, L"MacDock", 7) == 0;
}

// 单次 GetClassNameW 分类判定，避免每窗口 3 次跨模块重复查询类名与 3×4096 次 DWM IPC 风暴
inline bool IsUncloakedNormalAppWindow(HWND cur) {
    if (!cur || !IsWindow(cur) || !IsWindowVisible(cur) || IsIconic(cur)) return false;
    const LONG_PTR ex = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((ex & WS_EX_TOPMOST) != 0) return false;
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) {
        return false;
    }
    RECT rc{};
    if (!GetWindowRect(cur, &rc) || (rc.right - rc.left) <= 32 || (rc.bottom - rc.top) <= 32) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(cur, cls, ARRAYSIZE(cls)) == 0) return false;
    if (wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0 ||
        wcsncmp(cls, L"WPEngine", 8) == 0 || wcsncmp(cls, L"LivelyWallpaper", 15) == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"DummyDWMListenerWindow") == 0 || wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
        wcscmp(cls, L"EdgeUiInputWndClass") == 0 || wcscmp(cls, L"#32768") == 0) {
        return false;
    }
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }
    return true;
}

// 单遍 Z 序扫描上限（既足以跨过 Office/IME 隐藏辅助窗，又避免极端桌面驻留窗导致 UI 线程 65536 次 DWM 跨进程 IPC 卡死）
constexpr int kMaxZOrderWalkSteps = 2048;
constexpr int kMaxDwmCloakChecksPerWalk = 32;

// 共享预算版可见普通窗口判定：限制单次扫描内跨进程 DwmGetWindowAttribute 调用上限，防止多窗口 PC 上卡死 UI 线程
inline bool IsUncloakedNormalAppWindowBudgeted(HWND cur, int& remainingDwmChecks) {
    if (!cur || !IsWindow(cur) || !IsWindowVisible(cur) || IsIconic(cur)) return false;
    const LONG_PTR ex = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((ex & WS_EX_TOPMOST) != 0) return false;
    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) {
        return false;
    }
    RECT rc{};
    if (!GetWindowRect(cur, &rc) || (rc.right - rc.left) <= 32 || (rc.bottom - rc.top) <= 32) {
        return false;
    }
    wchar_t cls[64]{};
    if (GetClassNameW(cur, cls, ARRAYSIZE(cls)) == 0) return false;
    if (wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0 ||
        wcsncmp(cls, L"WPEngine", 8) == 0 || wcsncmp(cls, L"LivelyWallpaper", 15) == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"DummyDWMListenerWindow") == 0 || wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
        wcscmp(cls, L"EdgeUiInputWndClass") == 0 || wcscmp(cls, L"#32768") == 0) {
        return false;
    }
    if (remainingDwmChecks <= 0) {
        return false;
    }
    --remainingDwmChecks;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }
    return true;
}

// 计算让桌面小组件/收纳盒“严格高于桌面图标与动态壁纸层（含 Wallpaper Engine WorkerW）、且严格低于所有普通应用窗口”的精确 hwndInsertAfter
inline HWND ComputeDesktopAnchorInsertAfter(HWND selfHwnd) {
    HWND desktopHost = FindDesktopIconsHostHwnd();
    if (!desktopHost || !IsWindow(desktopHost)) {
        return HWND_BOTTOM;
    }

    HWND cur = GetWindow(desktopHost, GW_HWNDPREV);
    int steps = 0;
    int dwmBudget = kMaxDwmCloakChecksPerWalk;
    while (cur && steps < kMaxZOrderWalkSteps) {
        ++steps;
        if (cur != selfHwnd && IsUncloakedNormalAppWindowBudgeted(cur, dwmBudget)) {
            return cur;
        }
        cur = GetWindow(cur, GW_HWNDPREV);
    }
    if (cur != nullptr) {
        // 极端防环触发时保持在 desktopHost 正上方（即插在 desktopHost 前一位窗之后），严禁误传 HWND_TOP！
        HWND aboveDesktop = GetWindow(desktopHost, GW_HWNDPREV);
        return (aboveDesktop && aboveDesktop != selfHwnd) ? aboveDesktop : HWND_BOTTOM;
    }
    return HWND_TOP;
}

inline bool IsWindowBelowDesktopHost(HWND selfHwnd) {
    if (!selfHwnd || !IsWindow(selfHwnd) || !IsWindowVisible(selfHwnd)) return false;
    HWND desktopHost = FindDesktopIconsHostHwnd();
    if (!desktopHost || !IsWindow(desktopHost)) return false;

    HWND cur = GetWindow(desktopHost, GW_HWNDNEXT);
    int steps = 0;
    while (cur && steps < kMaxZOrderWalkSteps) {
        ++steps;
        if (cur == selfHwnd) return true;
        cur = GetWindow(cur, GW_HWNDNEXT);
    }
    return false;
}

inline bool IsWindowAboveAnyNormalAppWindow(HWND selfHwnd) {
    if (!selfHwnd || !IsWindow(selfHwnd) || !IsWindowVisible(selfHwnd)) return false;
    HWND desktopHost = FindDesktopIconsHostHwnd();

    HWND cur = GetWindow(selfHwnd, GW_HWNDNEXT);
    int steps = 0;
    int dwmBudget = kMaxDwmCloakChecksPerWalk;
    while (cur && steps < kMaxZOrderWalkSteps) {
        ++steps;
        if (cur == desktopHost) {
            return false;
        }
        if (IsUncloakedNormalAppWindowBudgeted(cur, dwmBudget)) {
            return true;
        }
        cur = GetWindow(cur, GW_HWNDNEXT);
    }
    return false;
}

// 单遍 Z 序双向校准：仅在确实错位时一次计算并锚定，彻底根治 Excel/Win+D/右键菜单后小组件异常置顶覆盖应用窗口！
inline void EnsureWindowAnchoredAboveDesktop(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return;
    HWND desktopHost = FindDesktopIconsHostHwnd();
    if (!desktopHost || !IsWindow(desktopHost)) return;

    // 从 desktopHost 向上单遍扫描：记录是否见到 selfHwnd，以及最底部的可见普通应用窗 lowestNormalApp
    bool seenSelfAboveDesktop = false;
    bool normalAppBelowSelf = false;
    HWND lowestNormalApp = nullptr;

    HWND cur = GetWindow(desktopHost, GW_HWNDPREV);
    int steps = 0;
    int dwmBudget = kMaxDwmCloakChecksPerWalk;
    while (cur && steps < kMaxZOrderWalkSteps) {
        ++steps;
        if (cur == hwnd) {
            seenSelfAboveDesktop = true;
            if (lowestNormalApp != nullptr) {
                normalAppBelowSelf = true;
            }
            break;  // 已确认 self 在桌面之上及其下方是否有普通应用，无需继续向上扫描
        }
        if (!lowestNormalApp && IsUncloakedNormalAppWindowBudgeted(cur, dwmBudget)) {
            lowestNormalApp = cur;
        }
        cur = GetWindow(cur, GW_HWNDPREV);
    }

    if (!seenSelfAboveDesktop) {
        // 仅当确实完整扫到顶（cur == nullptr）或确认 self 沉到了 desktopHost 下方（如 Win+D 显示桌面后）才上提，
        // 绝不在步数预算耗尽（cur != nullptr）时盲目传入 HWND_TOP！
        if (!lowestNormalApp) {
            while (cur && steps < kMaxZOrderWalkSteps) {
                ++steps;
                if (cur != hwnd && IsUncloakedNormalAppWindowBudgeted(cur, dwmBudget)) {
                    lowestNormalApp = cur;
                    break;
                }
                cur = GetWindow(cur, GW_HWNDPREV);
            }
        }
        if (lowestNormalApp) {
            SetWindowPos(hwnd, lowestNormalApp, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        } else if (cur == nullptr && IsWindowBelowDesktopHost(hwnd)) {
            // 桌面上方确实没有任何可见普通应用窗口（纯显示桌面态）且 self 沉在 desktopHost 下方：恢复到桌面正上方
            SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        }
    } else if (normalAppBelowSelf && lowestNormalApp) {
        // self 意外浮在普通应用窗口（如 Excel）之上：精准沉到 lowestNormalApp 下方
        SetWindowPos(hwnd, lowestNormalApp, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
}

}  // namespace desktop_zorder
