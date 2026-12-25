#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "dock/DockLayout.h"

namespace dock_hide_logic {

// 触边滑出后的初始保底停留时间（秒）：防止滑出瞬间鼠标微动导致程序坞立刻缩回，同时离场干脆不拖沓
inline constexpr float kRevealInitialStaySec = 0.55f;
// 鼠标真正移出程序坞舒适保护区后的收起缓冲时间（秒）：从容不突兀且 ~1.0 秒内干脆收起
inline constexpr float kLeaveGraceCooldownSec = 0.45f;
// 展开态围绕程序坞底托与放大图标外围的舒适保护边距（DIP）
inline constexpr float kComfortPadDip = 20.0f;

struct DockScreenMetrics {
    DockOrientation orientation = DockOrientation::Bottom;
    float dpiScale = 1.0f;
    LONG monLeftPx = 0;
    LONG monTopPx = 0;
    LONG monRightPx = 1920;
    LONG monBottomPx = 1080;
    LONG winLeftPx = 0;
    LONG winTopPx = 860;
};

// 实时检测光标是否触碰到 Dock 所在屏幕边缘触发带（免疫 Win10/11 ZBID_SYSTEM_TOOLS 边带与 Edge 最大化遮挡）
// Win32 monitor rectangles exclude the right and bottom pixel boundaries.
// A guard message may originate on any display, including an adjacent one.
inline bool OnDockMonitor(POINT p, const DockScreenMetrics& sm) {
    return p.x >= sm.monLeftPx && p.x < sm.monRightPx && p.y >= sm.monTopPx && p.y < sm.monBottomPx;
}

inline bool IsPointAtDockWakeEdge(POINT cursorPx, const DockScreenMetrics& sm) {
    if (!OnDockMonitor(cursorPx, sm)) return false;
    const LONG triggerPx = std::max<LONG>(6, static_cast<LONG>(std::lround(6.0f * sm.dpiScale)));
    if (sm.orientation == DockOrientation::Bottom) {
        return cursorPx.x >= sm.monLeftPx && cursorPx.x < sm.monRightPx &&
               cursorPx.y >= sm.monBottomPx - triggerPx && cursorPx.y < sm.monBottomPx;
    }
    if (sm.orientation == DockOrientation::Top) {
        return cursorPx.x >= sm.monLeftPx && cursorPx.x < sm.monRightPx &&
               cursorPx.y >= sm.winTopPx && cursorPx.y < sm.winTopPx + triggerPx;
    }
    if (sm.orientation == DockOrientation::Left) {
        return cursorPx.y >= sm.monTopPx && cursorPx.y < sm.monBottomPx &&
               cursorPx.x >= sm.monLeftPx && cursorPx.x < sm.monLeftPx + triggerPx;
    }
    return cursorPx.y >= sm.monTopPx && cursorPx.y < sm.monBottomPx &&
           cursorPx.x >= sm.monRightPx - triggerPx && cursorPx.x < sm.monRightPx;
}

// 计算 m_inputHwnd 的屏幕物理矩形：
// 关键修复：展开态下贴靠屏幕边缘的那一侧必须严丝合缝延伸至物理屏幕边缘（消除 bottomMargin 造成的边缘空隙断触，
// 防止滑出瞬间鼠标仍停在最底边 0~12px 处却被系统误判离开窗口而投递虚假 WM_MOUSELEAVE！）
inline RECT ComputeDockInputBoundsPx(const DockLayoutResult& layout, const DockScreenMetrics& sm,
                                     bool collapsedToEdge) {
    if (sm.monLeftPx >= sm.monRightPx || sm.monTopPx >= sm.monBottomPx) return {};
    const LONG expandPadPx = std::max<LONG>(4, static_cast<LONG>(std::lround(6.0f * sm.dpiScale)));
    LONG left = sm.winLeftPx + static_cast<LONG>(std::floor(layout.interactiveLeft * sm.dpiScale));
    LONG top = sm.winTopPx + static_cast<LONG>(std::floor(layout.interactiveTop * sm.dpiScale));
    LONG right = sm.winLeftPx + static_cast<LONG>(std::ceil(layout.interactiveRight * sm.dpiScale));
    LONG bottom = sm.winTopPx + static_cast<LONG>(std::ceil(layout.interactiveBottom * sm.dpiScale));

    const LONG edgeStripPx = std::max<LONG>(2, static_cast<LONG>(std::lround(3.0f * sm.dpiScale)));

    if (collapsedToEdge) {
        if (sm.orientation == DockOrientation::Bottom) {
            left -= expandPadPx;
            right += expandPadPx;
            top = sm.monBottomPx - edgeStripPx;
            bottom = sm.monBottomPx;
        } else if (sm.orientation == DockOrientation::Top) {
            left -= expandPadPx;
            right += expandPadPx;
            top = sm.winTopPx;
            bottom = sm.winTopPx + edgeStripPx;
        } else if (sm.orientation == DockOrientation::Left) {
            top -= expandPadPx;
            bottom += expandPadPx;
            left = sm.monLeftPx;
            right = sm.monLeftPx + edgeStripPx;
        } else {
            top -= expandPadPx;
            bottom += expandPadPx;
            left = sm.monRightPx - edgeStripPx;
            right = sm.monRightPx;
        }
    } else {
        // Item 1 核心修复：展开态下朝向桌面/应用工作区的内侧边（底栏为 top、顶栏为 bottom、左栏为 right、右栏为 left）
        // 严格保持 0px 外扩，绝不伸入贴近程序坞的 BS/桌面应用底部按钮区形成跨进程点击黑洞！
        if (sm.orientation == DockOrientation::Bottom) {
            left -= expandPadPx;
            right += expandPadPx;
            bottom = sm.monBottomPx;  // 紧贴屏幕最底边，彻底根除底边距断触空隙！
        } else if (sm.orientation == DockOrientation::Top) {
            left -= expandPadPx;
            right += expandPadPx;
            top = sm.winTopPx;         // 紧贴顶边（或顶栏下沿）
        } else if (sm.orientation == DockOrientation::Left) {
            top -= expandPadPx;
            bottom += expandPadPx;
            left = sm.monLeftPx;       // 紧贴屏幕最左边
        } else {
            top -= expandPadPx;
            bottom += expandPadPx;
            right = sm.monRightPx;     // 紧贴屏幕最右边
        }
    }

    left = std::clamp(left, sm.monLeftPx, sm.monRightPx - 1);
    right = std::clamp(right, left + 1, sm.monRightPx);
    top = std::clamp(top, sm.monTopPx, sm.monBottomPx - 1);
    bottom = std::clamp(bottom, top + 1, sm.monBottomPx);
    return {left, top, right, bottom};
}

// 判定当前光标是否位于程序坞展开后的「舒适保持区」（覆盖屏幕边缘至放大图标外扩 28 DIP 缓冲带）
inline bool IsPointInDockComfortZone(POINT screenPt, const DockLayoutResult& layout,
                                     const DockScreenMetrics& sm) {
    if (!OnDockMonitor(screenPt, sm)) return false;
    const LONG padPx = std::max<LONG>(16, static_cast<LONG>(std::lround(kComfortPadDip * sm.dpiScale)));
    LONG left = sm.winLeftPx + static_cast<LONG>(std::floor(layout.interactiveLeft * sm.dpiScale)) - padPx;
    LONG top = sm.winTopPx + static_cast<LONG>(std::floor(layout.interactiveTop * sm.dpiScale)) - padPx;
    LONG right = sm.winLeftPx + static_cast<LONG>(std::ceil(layout.interactiveRight * sm.dpiScale)) + padPx;
    LONG bottom = sm.winTopPx + static_cast<LONG>(std::ceil(layout.interactiveBottom * sm.dpiScale)) + padPx;

    if (sm.orientation == DockOrientation::Bottom) {
        bottom = std::max(bottom, sm.monBottomPx + 4);
    } else if (sm.orientation == DockOrientation::Top) {
        top = std::min(top, sm.monTopPx - 4);
    } else if (sm.orientation == DockOrientation::Left) {
        left = std::min(left, sm.monLeftPx - 4);
    } else {
        right = std::max(right, sm.monRightPx + 4);
    }

    return screenPt.x >= left && screenPt.x <= right && screenPt.y >= top && screenPt.y <= bottom;
}

struct DockRevealState {
    bool revealActive = false;
    bool revealPending = false;
    float revealHoldSec = 0.0f;
    float revealMinStaySec = 0.0f;
    float hideCooldownSec = 0.0f;
};

// 推进触边滑出与平滑延迟隐藏状态机，返回 true 表示仍有计时器在倒计时（需继续动画帧唤醒）
inline bool StepDockRevealTimers(DockRevealState& st, float dt, bool occludedHide, float revealDelaySec,
                                 bool pointerInsideOrInComfort, bool hasPopupOrDragLock,
                                 float currentHideProgress) {
    bool ticking = false;
    if (!occludedHide) {
        st = {};
        return false;
    }

    // 1) 触边唤出判定（一旦滑出，赋予满额 kRevealInitialStaySec 初始保底停留时间，下一帧起再开始倒计时）
    if (!st.revealActive && st.revealPending) {
        // A lost leave or queued edge event must not resurrect a hidden Dock after the pointer left.
        if (!pointerInsideOrInComfort && !hasPopupOrDragLock) {
            st.revealPending = false;
            st.revealHoldSec = 0.0f;
            return false;
        }
        st.revealHoldSec += dt;
        if (st.revealHoldSec >= std::max(0.0f, revealDelaySec)) {
            st.revealActive = true;
            st.revealPending = false;
            st.revealHoldSec = 0.0f;
            st.revealMinStaySec = kRevealInitialStaySec;
            st.hideCooldownSec = 0.0f;
            return true;
        }
        return true;
    }

    // 2) 若刚收回一半时用户鼠标又移回舒适保护区，立即无缝反向救回展开！
    if (!st.revealActive && currentHideProgress < 0.82f && pointerInsideOrInComfort) {
        st.revealActive = true;
        st.revealPending = false;
        st.hideCooldownSec = 0.0f;
        st.revealMinStaySec = 0.45f;
        return true;
    }

    // 3) 展开态下的保底停留与离开宽限冷却
    if (st.revealActive) {
        if (st.revealMinStaySec > 0.0f) {
            st.revealMinStaySec = std::max(0.0f, st.revealMinStaySec - dt);
            st.hideCooldownSec = 0.0f;
            ticking = true;
        } else if (pointerInsideOrInComfort || hasPopupOrDragLock) {
            st.hideCooldownSec = 0.0f;
        } else {
            st.hideCooldownSec += dt;
            if (st.hideCooldownSec >= kLeaveGraceCooldownSec) {
                st.revealActive = false;
                st.hideCooldownSec = 0.0f;
            } else {
                ticking = true;
            }
        }
    } else {
        st.hideCooldownSec = 0.0f;
    }

    return ticking;
}

// 判定一个顶层应用窗口在指定显示器上是否处于「最大化铺满工作区」状态（兼容原生 IsZoomed 与 Electron/Chromium/Qt 无边框自定义最大化）
inline bool IsWindowMaximizedOnMonitor(bool isZoomed, const RECT& winVisualRect, const RECT& workRect,
                                       const RECT& monRect) {
    if (isZoomed) return true;
    const LONG workW = std::max<LONG>(1, workRect.right - workRect.left);
    const LONG workH = std::max<LONG>(1, workRect.bottom - workRect.top);
    const LONG winW = winVisualRect.right - winVisualRect.left;
    const LONG winH = winVisualRect.bottom - winVisualRect.top;
    // 无边框自绘标题栏窗口（Chromium/Electron/Qt/微信/抖音/B站）在高 DPI (150%~200%) 下可能带 12~20px 边框/工作区差值
    const bool coversWork = (winVisualRect.left <= workRect.left + 20) &&
                            (winVisualRect.top <= workRect.top + 20) &&
                            (winVisualRect.right >= workRect.right - 20) &&
                            (winVisualRect.bottom >= workRect.bottom - 20) &&
                            (winW >= workW - 28) && (winH >= workH - 28);
    // 兼容开启「最大化隐藏 Dock」释放底边工作区前已最大化的无边框窗口（占满宽度 >=96% 且高度 >=90%）
    const bool coversNearFullWork = (winVisualRect.left <= workRect.left + 24) &&
                                    (winVisualRect.top <= workRect.top + 24) &&
                                    (winW >= workW * 96 / 100) && (winH >= workH * 90 / 100);
    const bool coversMon = (winVisualRect.left <= monRect.left + 16) &&
                           (winVisualRect.top <= monRect.top + 16) &&
                           (winVisualRect.right >= monRect.right - 16) &&
                           (winVisualRect.bottom >= monRect.bottom - 16);
    return coversWork || coversNearFullWork || coversMon;
}

inline bool EffectiveDockHideOnMaximized(bool hideBothOnMaximized, bool dockOnlyHideOnMaximized) {
    return hideBothOnMaximized || dockOnlyHideOnMaximized;
}

inline bool EffectiveMenuBarReserveOnMaximized(bool menuBarReserveTop, bool hideBothOnMaximized,
                                               bool dockOnlyHideOnMaximized) {
    return (menuBarReserveTop || dockOnlyHideOnMaximized) && !hideBothOnMaximized;
}

inline bool ShouldHideDockForState(bool alwaysAutoHide, bool hideOnFullscreen, bool hideOnMaximized,
                                   bool smartHide, bool wantGameMode, bool effectiveFullscreen,
                                   bool hasMaximizedOnMon, bool occluded) {
    return alwaysAutoHide ||
           ((hideOnFullscreen || wantGameMode) && effectiveFullscreen) ||
           (hideOnMaximized && hasMaximizedOnMon) ||
           (smartHide && occluded);
}

inline bool ShouldAutoHideMenuBarForState(bool menuBarAutoHide, bool hideBothOnMaximized,
                                          bool hasMaximizedOnMon, bool topBarOverlapped = false,
                                          bool keepMenuBarOnMaximized = false) {
    if (menuBarAutoHide) return true;
    if (keepMenuBarOnMaximized) return false;
    return (hideBothOnMaximized && hasMaximizedOnMon) || topBarOverlapped;
}

// 过滤不应触发 Dock 智能隐藏或最大化隐藏的系统壳窗/透明辅助窗类（与 WindowTracker 保持一致）
inline bool IsIgnoredOcclusionWindowClass(const wchar_t* cls) {
    if (!cls || !cls[0]) return false;
    if (wcsncmp(cls, L"MacDock", 7) == 0) return true;
    if (wcsncmp(cls, L"GDI+", 4) == 0) return true;
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           wcscmp(cls, L"ApplicationManager_DesktopShellWindow") == 0 ||
           wcscmp(cls, L"MultitaskingViewFrame") == 0 || wcscmp(cls, L"ForegroundStaging") == 0 ||
           wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
           wcscmp(cls, L"DummyDWMListenerWindow") == 0 || wcscmp(cls, L"IME") == 0 ||
           wcscmp(cls, L"MSCTFIME UI") == 0 || wcscmp(cls, L"CiceroUIWndFrame") == 0 ||
           wcscmp(cls, L"CEF-OSC-WIDGET") == 0 || wcscmp(cls, L"#32768") == 0 ||
           wcscmp(cls, L"tooltips_class32") == 0 || wcscmp(cls, L"SysShadow") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
           wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
           wcscmp(cls, L"Shell_InputSwitchTopLevelWindow") == 0 ||
           wcscmp(cls, L"tray_icon_app") == 0 ||
           wcscmp(cls, L"Electron_NotifyIconHostWindow") == 0 ||
           wcscmp(cls, L"Chrome_StatusTrayWindow") == 0;
}

// 过滤系统宿主、小组件、动态壁纸及桌面宠物等透明全屏背景/覆盖进程，杜绝无窗口或窗口未靠近时误触隐藏
inline bool IsIgnoredOcclusionProcessName(const wchar_t* exePathOrName) {
    if (!exePathOrName || !exePathOrName[0]) return false;
    const wchar_t* base = exePathOrName;
    for (const wchar_t* p = exePathOrName; *p; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    static constexpr const wchar_t* kIgnoredExes[] = {
        L"macdock.exe",
        L"macdockisland.exe",
        L"mirror_dock.exe",
        L"searchhost.exe",
        L"searchapp.exe",
        L"startmenuexperiencehost.exe",
        L"shellexperiencehost.exe",
        L"textinputhost.exe",
        L"lockapp.exe",
        L"widgets.exe",
        L"widgetboard.exe",
        L"widgetservice.exe",
        L"microsoftstartfeedprovider.exe",
        L"crossdeviceresume.exe",
        L"screenclippinghost.exe",
        L"screencapturehost.exe",
        L"mochi.desktop.exe",
        L"lulufriend.exe",
        L"wallpaper32.exe",
        L"wallpaper64.exe",
        L"lively.exe",
        L"rainmeter.exe",
        L"desktopgoose.exe",
        L"vpet-simulator.exe",
    };
    for (const wchar_t* ex : kIgnoredExes) {
        if (_wcsicmp(base, ex) == 0) return true;
    }
    return false;
}

// 判定无标题、无交互边框的纯透明浮层（如桌宠/HUD/DirectComposition 透明覆盖窗）。
// 现代无边框应用（Flutter 如 dmghg.exe/Karing、Electron、Tauri、Qt、WinUI 3）常使用 WS_POPUP +
// WS_EX_NOREDIRECTIONBITMAP/WS_EX_LAYERED，但通常具备非空窗口标题或标准交互样式
// （WS_CAPTION/WS_THICKFRAME/WS_SYSMENU/WS_MINIMIZEBOX/WS_MAXIMIZEBOX/WS_EX_APPWINDOW），绝不可误杀！
inline bool IsFramelessTransparentOverlayStyle(LONG_PTR style, LONG_PTR exStyle,
                                               bool hasLayeredAlphaAttr, BYTE layeredAlpha,
                                               bool hasWindowTitle = false) {
    if ((exStyle & WS_EX_LAYERED) != 0 && hasLayeredAlphaAttr && layeredAlpha < 16) {
        return true;
    }
    const bool hasAppChromeStyle =
        ((style & (WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0) ||
        ((exStyle & WS_EX_APPWINDOW) != 0);
    if (hasWindowTitle || hasAppChromeStyle) {
        return false;
    }
    // 仅当窗口既无标题又无任何标准交互/边框样式时，才将其视为透明浮层跳过
    if ((exStyle & WS_EX_LAYERED) != 0 && !hasLayeredAlphaAttr) {
        return true;
    }
    if ((exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0) {
        return true;
    }
    return false;
}

}  // namespace dock_hide_logic

namespace multi_monitor_logic {

struct MonitorDesc {
    HMONITOR handle = nullptr;
    RECT bounds{};
    bool isPrimary = false;
};

inline std::wstring NormalizeDockMonitorMode(const std::wstring& mode, bool legacyFollowMouse = false) {
    (void)legacyFollowMouse;
    if (mode == L"primary" || mode == L"secondary" || mode == L"all") {
        return mode;
    }
    return L"all";
}

inline void SortMonitorsDeterministically(std::vector<MonitorDesc>& mons) {
    std::sort(mons.begin(), mons.end(), [](const MonitorDesc& a, const MonitorDesc& b) {
        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
        if (a.bounds.left != b.bounds.left) return a.bounds.left < b.bounds.left;
        return a.bounds.top < b.bounds.top;
    });
}

inline std::vector<MonitorDesc> EnumerateAllMonitorsSorted() {
    std::vector<MonitorDesc> out;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
            auto* vec = reinterpret_cast<std::vector<MonitorDesc>*>(lParam);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hMon, &mi)) {
                MonitorDesc d;
                d.handle = hMon;
                d.bounds = mi.rcMonitor;
                d.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                vec->push_back(d);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    SortMonitorsDeterministically(out);
    return out;
}

struct MultiMonitorAssignment {
    HMONITOR mainDockMonitor = nullptr;
    std::vector<HMONITOR> secondaryDockMonitors;
    std::vector<HMONITOR> extraMenuBarMonitors;
};

// 根据用户模式计算：
// - mainDockMonitor：主程序坞与主菜单栏所在屏幕（primary -> 主屏；secondary -> 第一副屏，单屏时回退主屏；all -> 主屏）
// - secondaryDockMonitors：当模式为 "all" 时其余所有副屏各自显示一个独立程序坞
// - extraMenuBarMonitors：除 mainDockMonitor 外的所有其余屏幕各自常驻一条独立 Finder 菜单栏（实现全屏幕顶栏全覆盖！）
inline MultiMonitorAssignment AssignMonitors(const std::vector<MonitorDesc>& sortedMonitors,
                                             const std::wstring& dockMonitorMode) {
    MultiMonitorAssignment res;
    if (sortedMonitors.empty()) return res;

    const std::wstring norm = NormalizeDockMonitorMode(dockMonitorMode, false);
    if (norm == L"secondary" && sortedMonitors.size() >= 2) {
        res.mainDockMonitor = sortedMonitors[1].handle;
    } else {
        res.mainDockMonitor = sortedMonitors[0].handle;
    }

    if (norm == L"all") {
        for (size_t i = 1; i < sortedMonitors.size(); ++i) {
            if (sortedMonitors[i].handle != res.mainDockMonitor) {
                res.secondaryDockMonitors.push_back(sortedMonitors[i].handle);
            }
        }
    }

    for (const auto& m : sortedMonitors) {
        if (m.handle && m.handle != res.mainDockMonitor) {
            res.extraMenuBarMonitors.push_back(m.handle);
        }
    }
    return res;
}

}  // namespace multi_monitor_logic
