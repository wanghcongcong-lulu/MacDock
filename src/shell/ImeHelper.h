#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <imm.h>

#include <cstdint>
#include <string>
#include <vector>

#pragma comment(lib, "imm32.lib")

namespace ime_helper {

struct ImeBadgeDecision {
    std::wstring glyph = L"中";
    bool isNativeMode = true;  // true: 实心反白键帽 (如 macOS [中]/[繁]); false: 线框键帽 (如 macOS [A])
    bool capsLock = false;
};

struct ImeStatusSnapshot {
    std::wstring glyph = L"中";
    std::wstring description = L"中文（简体） · 中文模式";
    bool isNativeMode = true;
    bool capsLock = false;
    HKL hkl = nullptr;
};

struct InstalledLayoutEntry {
    HKL hkl = nullptr;
    LANGID langId = 0;
    std::wstring displayName;
};

// 纯逻辑分类器（便于单元测试覆盖简体/繁体/英文/日韩/大写锁定/无焦点回退等全部组合）
inline ImeBadgeDecision ClassifyImeBadge(LANGID langId, bool hasImeReply, intptr_t openStatus, intptr_t convMode,
                                         bool capsLock, bool prevNativeHint = true) {
    ImeBadgeDecision out;
    out.capsLock = capsLock;

    if (capsLock) {
        out.glyph = L"A";
        out.isNativeMode = false;
        return out;
    }

    const WORD prim = PRIMARYLANGID(langId);
    const WORD sub = SUBLANGID(langId);

    if (prim == LANG_CHINESE) {
        const bool isTrad = (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG ||
                             sub == SUBLANG_CHINESE_MACAU);
        const wchar_t* cjkGlyph = isTrad ? L"繁" : L"中";

        bool nativeActive = prevNativeHint;
        if (hasImeReply) {
            // Windows IMM32 / TSF 兼容规则：
            // openStatus == 0 表示输入法处于关闭（纯英文）状态；
            // openStatus != 0 时检查 IME_CMODE_NATIVE (0x0001) 判断「中文(1)」或「英文(0)」模式
            nativeActive = (openStatus != 0) && ((convMode & 0x0001) != 0);
        }
        out.glyph = nativeActive ? cjkGlyph : L"A";
        out.isNativeMode = nativeActive;
        return out;
    }

    if (prim == LANG_JAPANESE) {
        const bool nativeActive = hasImeReply ? ((openStatus != 0) && ((convMode & 0x0001) != 0)) : prevNativeHint;
        out.glyph = nativeActive ? L"あ" : L"A";
        out.isNativeMode = nativeActive;
        return out;
    }

    if (prim == LANG_KOREAN) {
        const bool nativeActive = hasImeReply ? ((openStatus != 0) && ((convMode & 0x0001) != 0)) : prevNativeHint;
        out.glyph = nativeActive ? L"한" : L"A";
        out.isNativeMode = nativeActive;
        return out;
    }

    // 英语及拉丁语系键盘布局统一显示 macOS ABC 风格 [A]
    out.glyph = L"A";
    out.isNativeMode = false;
    return out;
}

inline bool IsShellOrMacDockHelperWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return true;
    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return true;
    if (wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0 ||
        wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 || wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
        wcscmp(cls, L"#32768") == 0 || wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
        return true;
    }
    return false;
}

inline HWND ResolveFocusedChildOrWindow(HWND targetHwnd, DWORD& outTid) {
    outTid = 0;
    if (!targetHwnd || !IsWindow(targetHwnd)) return nullptr;

    // UWP / Win11 新版记事本 / 设置 / Terminal 等宿主为 ApplicationFrameWindow，真实输入线程在子 CoreWindow 中
    wchar_t rootCls[64]{};
    if (GetClassNameW(targetHwnd, rootCls, ARRAYSIZE(rootCls)) > 0 &&
        wcscmp(rootCls, L"ApplicationFrameWindow") == 0) {
        HWND coreWnd = FindWindowExW(targetHwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (coreWnd && IsWindow(coreWnd)) {
            targetHwnd = coreWnd;
        }
    }

    outTid = GetWindowThreadProcessId(targetHwnd, nullptr);
    if (outTid == 0) return targetHwnd;
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(outTid, &gti) && gti.hwndFocus && IsWindow(gti.hwndFocus)) {
        outTid = GetWindowThreadProcessId(gti.hwndFocus, nullptr);
        return gti.hwndFocus;
    }
    return targetHwnd;
}

inline std::wstring FriendlyLangName(LANGID langId) {
    const WORD prim = PRIMARYLANGID(langId);
    const WORD sub = SUBLANGID(langId);
    if (prim == LANG_CHINESE) {
        if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU) {
            return L"中文（繁体）输入法";
        }
        return L"中文（简体）输入法";
    }
    if (prim == LANG_ENGLISH) return L"英语 (ABC) 键盘";
    if (prim == LANG_JAPANESE) return L"日语输入法";
    if (prim == LANG_KOREAN) return L"韩语输入法";

    wchar_t localeBuf[64]{};
    const LCID lcid = MAKELCID(langId, SORT_DEFAULT);
    if (GetLocaleInfoW(lcid, LOCALE_SLOCALIZEDDISPLAYNAME, localeBuf, ARRAYSIZE(localeBuf)) > 0) {
        return localeBuf;
    }
    return L"系统键盘布局";
}

inline bool IsOfficeOrPrintBusyWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (IsHungAppWindow(hwnd)) return true;
    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) <= 0) return false;
    if (_wcsicmp(cls, L"OpusApp") == 0 || _wcsicmp(cls, L"XLMAIN") == 0 ||
        _wcsicmp(cls, L"PPTFrameClass") == 0 || _wcsicmp(cls, L"NetUIHWND") == 0 ||
        _wcsicmp(cls, L"FullpageUIHost") == 0 || _wcsicmp(cls, L"NUIDialog") == 0 ||
        _wcsicmp(cls, L"_WwG") == 0 || _wcsicmp(cls, L"EXCEL7") == 0 ||
        _wcsicmp(cls, L"paneClassDC") == 0 || _wcsnicmp(cls, L"bosa_sdm_", 9) == 0 ||
        _wcsnicmp(cls, L"PrintUI_", 8) == 0) {
        return true;
    }
    return false;
}

inline ImeStatusSnapshot QueryLiveImeStatus(HWND& inOutLastUserHwnd, bool prevNativeHint) {
    HWND fg = GetForegroundWindow();
    if (fg && !IsShellOrMacDockHelperWindow(fg)) {
        inOutLastUserHwnd = fg;
    }

    HWND target = (fg && !IsShellOrMacDockHelperWindow(fg)) ? fg : inOutLastUserHwnd;
    if (target && !IsWindow(target)) {
        inOutLastUserHwnd = nullptr;
        target = nullptr;
    }

    DWORD tid = 0;
    HWND focusHwnd = ResolveFocusedChildOrWindow(target, tid);
    HKL hkl = GetKeyboardLayout(tid);
    const LANGID langId = LOWORD(reinterpret_cast<UINT_PTR>(hkl));
    const bool capsLock = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;

    bool hasImeReply = false;
    intptr_t openStatus = 0;
    intptr_t convMode = 0;

    // Item 15 防卡死保护：按住 Ctrl/Alt 快捷键组合（如 Word 中 Ctrl+P 调起 Backstage 打印驱动 RPC）
    // 或目标属于 Office 主窗口/NetUI 打印宿主时，严禁跨进程同步发送 WM_IME_CONTROL 争抢 STA 消息队列！
    const bool shortcutModifierHeld = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) ||
                                      ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
    const bool skipCrossProcImeProbe =
        shortcutModifierHeld || IsOfficeOrPrintBusyWindow(target) || IsOfficeOrPrintBusyWindow(focusHwnd);

    if (!skipCrossProcImeProbe && focusHwnd &&
        (PRIMARYLANGID(langId) == LANG_CHINESE || PRIMARYLANGID(langId) == LANG_JAPANESE ||
         PRIMARYLANGID(langId) == LANG_KOREAN)) {
        HWND hIme = ImmGetDefaultIMEWnd(focusHwnd);
        if (!hIme && target && target != focusHwnd) {
            hIme = ImmGetDefaultIMEWnd(target);
        }
        if (hIme && IsWindow(hIme) && !IsHungAppWindow(hIme)) {
            DWORD_PTR resOpen = 0;
            DWORD_PTR resConv = 0;
            // 使用 SMTO_BLOCK | SMTO_ABORTIFHUNG 6ms 短超时且首包超时即短路，杜绝重入或阻塞繁忙窗口
            const LRESULT ok1 = SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0005 /*IMC_GETOPENSTATUS*/, 0,
                                                    SMTO_ABORTIFHUNG | SMTO_BLOCK, 6, &resOpen);
            const LRESULT ok2 =
                (ok1 != 0) ? SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0001 /*IMC_GETCONVERSIONMODE*/, 0,
                                                 SMTO_ABORTIFHUNG | SMTO_BLOCK, 6, &resConv)
                           : 0;
            if (ok1 != 0 && ok2 != 0) {
                hasImeReply = true;
                openStatus = static_cast<intptr_t>(resOpen);
                convMode = static_cast<intptr_t>(resConv);
            }
        }
    }

    const ImeBadgeDecision dec = ClassifyImeBadge(langId, hasImeReply, openStatus, convMode, capsLock, prevNativeHint);

    ImeStatusSnapshot snap;
    snap.glyph = dec.glyph;
    snap.isNativeMode = dec.isNativeMode;
    snap.capsLock = dec.capsLock;
    snap.hkl = hkl;
    snap.description = FriendlyLangName(langId);
    if (capsLock) {
        snap.description += L" · 大写锁定 (Caps Lock)";
    } else if (PRIMARYLANGID(langId) == LANG_CHINESE) {
        snap.description += dec.isNativeMode ? L" · 中文模式" : L" · 英文模式 (Shift)";
    }
    return snap;
}

inline std::vector<InstalledLayoutEntry> EnumerateInstalledInputLayouts() {
    std::vector<InstalledLayoutEntry> out;
    const int cnt = GetKeyboardLayoutList(0, nullptr);
    if (cnt <= 0) return out;
    std::vector<HKL> hkls(static_cast<size_t>(cnt));
    const int got = GetKeyboardLayoutList(cnt, hkls.data());
    for (int i = 0; i < got; ++i) {
        const LANGID lid = LOWORD(reinterpret_cast<UINT_PTR>(hkls[i]));
        bool dup = false;
        for (const auto& e : out) {
            if (e.hkl == hkls[i]) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out.push_back({hkls[i], lid, FriendlyLangName(lid)});
        }
    }
    return out;
}

inline void ActivateInputLayoutOnWindow(HWND lastUserHwnd, HKL targetHkl) {
    if (!targetHkl) return;
    HWND target = GetForegroundWindow();
    if (!target || IsShellOrMacDockHelperWindow(target)) {
        target = lastUserHwnd;
        if (target && IsWindow(target)) {
            SetForegroundWindow(target);
        }
    }
    DWORD tid = 0;
    HWND focusHwnd = ResolveFocusedChildOrWindow(target, tid);
    HWND dst = focusHwnd ? focusHwnd : target;
    if (dst && IsWindow(dst)) {
        PostMessageW(dst, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(targetHkl));
    }
}

inline void ToggleLiveImeMode(HWND lastUserHwnd, bool currentNativeMode) {
    // 若开启了 Caps Lock，优先解除 Caps Lock 恢复正常输入
    if ((GetKeyState(VK_CAPITAL) & 0x0001) != 0) {
        INPUT caps[2]{};
        caps[0].type = INPUT_KEYBOARD;
        caps[0].ki.wVk = VK_CAPITAL;
        caps[1].type = INPUT_KEYBOARD;
        caps[1].ki.wVk = VK_CAPITAL;
        caps[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, caps, sizeof(INPUT));
        return;
    }

    HWND target = GetForegroundWindow();
    if (!target || IsShellOrMacDockHelperWindow(target)) {
        target = lastUserHwnd;
        if (target && IsWindow(target) && !IsIconic(target)) {
            SetForegroundWindow(target);
        }
    }

    DWORD tid = 0;
    HWND focusHwnd = ResolveFocusedChildOrWindow(target, tid);
    HKL hkl = GetKeyboardLayout(tid);
    const LANGID langId = LOWORD(reinterpret_cast<UINT_PTR>(hkl));
    const WORD prim = PRIMARYLANGID(langId);

    // 情况 1：当前处于纯英文键盘布局（如 0x0409 US），且系统装有多套输入法 -> 切换到下一套输入法布局 (Win+Space 同效)
    const auto layouts = EnumerateInstalledInputLayouts();
    if (prim != LANG_CHINESE && prim != LANG_JAPANESE && prim != LANG_KOREAN) {
        if (layouts.size() > 1) {
            HWND dst = focusHwnd ? focusHwnd : target;
            if (dst && IsWindow(dst)) {
                PostMessageW(dst, WM_INPUTLANGCHANGEREQUEST, INPUTLANGCHANGE_FORWARD, 0);
                return;
            }
        }
    }

    // 情况 2：当前处于中日韩输入法，优先通过 IMM 控制接口切换中/英转换模式
    // 防死锁保护：Office/打印繁忙窗跳过跨进程同步 WM_IME_CONTROL；且绝不强制设 IMC_SETOPENSTATUS=0 破坏微软拼音 Shift 切回中文
    const bool wantNative = !currentNativeMode;
    const bool skipImmControl = IsOfficeOrPrintBusyWindow(target) || IsOfficeOrPrintBusyWindow(focusHwnd);
    HWND hIme = (!skipImmControl && focusHwnd) ? ImmGetDefaultIMEWnd(focusHwnd) : nullptr;
    if (!skipImmControl && !hIme && target && target != focusHwnd) {
        hIme = ImmGetDefaultIMEWnd(target);
    }

    if (hIme && IsWindow(hIme) && !IsHungAppWindow(hIme)) {
        DWORD_PTR curOpen = 0;
        DWORD_PTR curConv = 0;
        const LRESULT okOpen = SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0005 /*IMC_GETOPENSTATUS*/, 0,
                                                   SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, &curOpen);
        SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0001 /*IMC_GETCONVERSIONMODE*/, 0,
                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, &curConv);
        const DWORD_PTR nextConv = wantNative ? (curConv | 0x0001u) : (curConv & ~static_cast<DWORD_PTR>(0x0001u));
        // 若输入法未打开，仅在需要打开时置 1；切英文时仅清除 IME_CMODE_NATIVE 位，严禁将 openStatus 置 0
        if (okOpen != 0 && curOpen == 0 && wantNative) {
            SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0006 /*IMC_SETOPENSTATUS*/, 1,
                                SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, nullptr);
        }
        SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0002 /*IMC_SETCONVERSIONMODE*/, static_cast<LPARAM>(nextConv),
                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, nullptr);

        DWORD_PTR verifyOpen = 0;
        DWORD_PTR verifyConv = 0;
        if (SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0005 /*IMC_GETOPENSTATUS*/, 0,
                                SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, &verifyOpen) != 0 &&
            SendMessageTimeoutW(hIme, WM_IME_CONTROL, 0x0001 /*IMC_GETCONVERSIONMODE*/, 0,
                                SMTO_ABORTIFHUNG | SMTO_NORMAL, 20, &verifyConv) != 0) {
            const bool nowNative = (verifyOpen != 0) && ((verifyConv & 0x0001u) != 0);
            if (nowNative == wantNative) {
                return;
            }
        }
    }

    // 情况 3：现代 TSF / Chromium / Electron 窗口跨进程屏蔽 WM_IME_CONTROL 时，在无修饰键按下时发送标准左 Shift 轻点切换中/英
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0 && (GetAsyncKeyState(VK_MENU) & 0x8000) == 0 &&
        (GetAsyncKeyState(VK_LWIN) & 0x8000) == 0 && (GetAsyncKeyState(VK_RWIN) & 0x8000) == 0) {
        INPUT shiftTap[2]{};
        shiftTap[0].type = INPUT_KEYBOARD;
        shiftTap[0].ki.wVk = VK_LSHIFT;
        shiftTap[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_LSHIFT, MAPVK_VK_TO_VSC));
        shiftTap[1].type = INPUT_KEYBOARD;
        shiftTap[1].ki.wVk = VK_LSHIFT;
        shiftTap[1].ki.wScan = shiftTap[0].ki.wScan;
        shiftTap[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, shiftTap, sizeof(INPUT));
    }
}

}  // namespace ime_helper
