#pragma once

#include <cwchar>
#include <string>

namespace tray_wake {

enum class TrayWakeProtocol {
    None,
    WeChat4NotifyV4,
    QtTrayNotifyV4,
    WeChat3Restore,
    ElectronChromiumTray,
    ListaryNotifyV4,
    TauriTray,
    GeminiTray,
    MochiTray,
    DouyinTray,
    GameViewerTray,
    HNotifyIconTray,
    WpfTaskbarIconTray,
    WinFormsTray,
};

struct TrayWakeSpec {
    TrayWakeProtocol protocol = TrayWakeProtocol::None;
    unsigned int callbackMsg = 0;
    bool useNotifyV4NinSelect = false;
    // Historical field name. Since 4.2.1 it only identifies protocols
    // supporting an explicit user double-click, never a timeout retry.
    bool allowPhase2Fallback = false;
};

// 按托盘回调窗口类名与标题分类精确唤醒协议（纯函数，单测锁定防回归）：
// - 微信 4.x (WxTrayIconMessageWindow / *WxTrayIconMessageWindowClass*) 必须使用 0x8385 + NOTIFYICON_VERSION_4 NIN_SELECT (0x0400)！
// - 未知协议（如网易云 orpheus_trayicon_window）一律返回 None，严禁盲发 WM_USER/WM_APP 引发闪退！
inline TrayWakeSpec ClassifyTrayCallbackWindow(const wchar_t* cls, const wchar_t* title, bool isVisible) {
    const wchar_t* c = cls ? cls : L"";
    const wchar_t* t = title ? title : L"";

    if (wcscmp(t, L"WxTrayIconMessageWindow") == 0 || wcsstr(c, L"WxTrayIconMessageWindowClass") != nullptr) {
        // 真机防线（BUG 5）：微信 4.x 托盘点击为 Toggle 行为，单次 NIN_SELECT 即可精准唤醒，
        // 严禁 allowPhase2Fallback 补发第二次 WM_LBUTTONUP 将刚弹出的微信窗口当场收回隐藏！
        return {TrayWakeProtocol::WeChat4NotifyV4, 0x8385u, true, false};
    }
    if (wcscmp(t, L"QTrayIconMessageWindow") == 0 || wcsstr(t, L"TrayIconMessageWindow") != nullptr ||
        wcsstr(c, L"TrayIconMessageWindowClass") != nullptr || wcsstr(c, L"QSystemTrayIconSys") != nullptr) {
        return {TrayWakeProtocol::QtTrayNotifyV4, 0x8065u /*WM_APP + 101*/, true, false};
    }
    if (wcscmp(c, L"WeChatMainWndForPC") == 0) {
        return {TrayWakeProtocol::WeChat3Restore, 0u, false, false};
    }
    if (wcscmp(c, L"Chrome_StatusTrayWindow") == 0 || wcsstr(c, L"NotifyIconHostWindow") != nullptr) {
        return {TrayWakeProtocol::ElectronChromiumTray, 0x8001u /*WM_APP + 1*/, false, true};
    }
    if (wcscmp(c, L"ListaryRustTrayHost") == 0) {
        return {TrayWakeProtocol::ListaryNotifyV4, 0x8055u, false, false};
    }
    if (wcscmp(c, L"tray_icon_app") == 0) {
        // 允许用户在 Finder 栏/抽屉显式双击（如 Oink 0.3.7 仅响应 WM_LBUTTONDBLCLK 唤醒主窗）
        return {TrayWakeProtocol::TauriTray, 0x1772u, false, true};
    }
    if (wcscmp(c, L"Gemini.AppLauncher.MessageWindow") == 0) {
        return {TrayWakeProtocol::GeminiTray, 0x8000u /*WM_APP*/, false, false};
    }
    if (wcsncmp(c, L"HwndWrapper[Mochi.Desktop", 25) == 0) {
        return {TrayWakeProtocol::MochiTray, 0x042Au /*WM_USER + 42*/, false, false};
    }
    if (wcscmp(c, L"TRAY_CLASS") == 0) {
        return {TrayWakeProtocol::DouyinTray, 0x041Bu, false, false};
    }
    if (_wcsicmp(t, L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20") == 0) {
        return {TrayWakeProtocol::GameViewerTray, 0x07E9u, false, true};
    }
    if (wcsncmp(c, L"H.NotifyIcon_", 13) == 0) {
        return {TrayWakeProtocol::HNotifyIconTray, 0x0401u /*WM_USER + 1*/, false, true};
    }
    if (wcscmp(c, L"WindowMessageSink") == 0 || wcsncmp(c, L"WPFTaskbarIcon", 14) == 0) {
        return {TrayWakeProtocol::WpfTaskbarIconTray, 0x0400u /*WM_USER*/, false, true};
    }
    if (wcsncmp(c, L"WindowsForms10.Window.", 22) == 0 && !isVisible) {
        return {TrayWakeProtocol::WinFormsTray, 0x0800u /*WM_USER + 1024*/, false, true};
    }
    return {};
}

// 过滤子进程附带的空壳托盘类名（如 steamwebhelper.exe 内的 CEF Chrome_StatusTrayWindow，
// 真实 Steam 托盘归属 steam.exe），防止产生重复图标或把消息错发给辅助渲染进程。
inline bool IsIgnoredDummyTrayWindow(const std::wstring& exeNameLower, const wchar_t* cls) {
    return exeNameLower == L"steamwebhelper.exe" && cls != nullptr &&
           wcscmp(cls, L"Chrome_StatusTrayWindow") == 0;
}

inline std::wstring ToLowerSafe(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch >= L'A' && ch <= L'Z') out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        else out.push_back(ch);
    }
    return out;
}

// 判断目标 exe 路径是否属于受保护的 WindowsApps / MSIX 容器程序（如 ChatGPT Desktop），
// 此类程序严禁通过裸 CreateProcessW 重启或强行 ShowWindow 隐藏壳窗，必须走 IApplicationActivationManager 激活！
inline bool IsMsixProtectedExePath(const std::wstring& exePath) {
    const std::wstring low = ToLowerSafe(exePath);
    return low.find(L"\\windowsapps\\") != std::wstring::npos ||
           low.find(L"/windowsapps/") != std::wstring::npos;
}

// 飞书（Feishu/Lark）与字节豆包（Doubao / DoubaoWork）均基于 Chromium/Electron 单实例锁，
// 后台关闭至托盘后直接跨进程 ShowWindow(SW_SHOW) / RedrawWindow 隐藏 Chrome_WidgetWin_1 会绕过渲染器与输入路由恢复，
// 导致窗口弹出后白屏、无法点击或彻底卡死；必须优先通过原生单实例重拉起干净恢复主窗与交互！
inline bool IsElectronSingleInstanceRelaunchPreferred(const std::wstring& exeName,
                                                      const std::wstring& pinKey) {
    const std::wstring exeLow = ToLowerSafe(exeName);
    std::wstring basePin = ToLowerSafe(pinKey);
    if (const size_t hashPos = basePin.find(L'#'); hashPos != std::wstring::npos) {
        basePin.resize(hashPos);
    }
    return exeLow == L"feishu.exe" || exeLow == L"lark.exe" ||
           exeLow == L"doubao.exe" || exeLow == L"doubaowork.exe" || exeLow == L"doubaolauncher.exe" ||
           basePin == L"feishu" || basePin == L"lark" ||
           basePin == L"doubao" || basePin == L"doubaowork";
}

// 识别 Chromium / Electron 顶层壳窗类名（严禁在 Stage B2 中跨进程暴力 SW_SHOW + SC_RESTORE + RedrawWindow）
inline bool IsChromiumWidgetWindowClass(const wchar_t* cls) {
    if (!cls || !cls[0]) return false;
    return wcscmp(cls, L"Chrome_WidgetWin_0") == 0 ||
           wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
           wcscmp(cls, L"Chrome_WidgetWin_2") == 0;
}

// 识别跨进程裸调 ShowWindow(SW_SHOW) 会绕过框架 Show() 生命周期导致 GPU 交换链未重建（死黑屏/白屏/空壳/交互失灵）的现代 GUI 顶层窗口类名：
// 覆盖 Chromium/Electron (豆包/飞书/千牛9.x)、Avalonia UI (v2rayN 7.x / Steam++)、WPF (v2rayN 6.x / PowerToys)、
// Qt5/Qt6 QWindow (MuMu 多开器 / Snipaste)、CEF 顶层容器 (WeGame CefTopWindow) 与 Tauri/WinUI3。
inline bool IsModernGpuManagedHiddenWindowClass(const wchar_t* cls) {
    if (!cls || !cls[0]) return false;
    if (IsChromiumWidgetWindowClass(cls)) return true;
    return wcsncmp(cls, L"Avalonia", 8) == 0 ||
           wcsncmp(cls, L"HwndWrapper[", 12) == 0 ||
           (wcsncmp(cls, L"Qt", 2) == 0 && wcsstr(cls, L"QWindow") != nullptr) ||
           wcscmp(cls, L"CefTopWindow") == 0 ||
           wcsstr(cls, L"CefBrowser") != nullptr ||
           wcscmp(cls, L"WRY_WEBVIEW") == 0 ||
           wcscmp(cls, L"TaoWindowClass") == 0 ||
           wcscmp(cls, L"WinUIDesktopWin32WindowClass") == 0;
}

// 识别严禁跨进程调用 AttachThreadInput 的现代 GPU / Chromium / Electron / Qt / UWP / Office / 游戏窗口类名：
// 对这些窗口跨进程强挂输入队列极易在冷启动、GPU 合成或模态切换期引发双端 Win32 死锁卡死！
inline bool IsUnsafeForCrossProcessAttachInputClass(const wchar_t* cls) {
    if (!cls || !cls[0]) return false;
    if (IsChromiumWidgetWindowClass(cls) || IsModernGpuManagedHiddenWindowClass(cls)) return true;
    return wcscmp(cls, L"ApplicationFrameWindow") == 0 ||
           wcscmp(cls, L"WeChatMainWndForPC") == 0 ||
           wcscmp(cls, L"TXGuiFoundation") == 0 ||
           wcscmp(cls, L"CefTopWindow") == 0 ||
           wcscmp(cls, L"RCLIENT") == 0 ||
           wcscmp(cls, L"OpusApp") == 0 ||
           wcscmp(cls, L"XLMAIN") == 0 ||
           wcscmp(cls, L"PPTFrameClass") == 0 ||
           wcscmp(cls, L"RiotWindowClass") == 0 ||
           wcscmp(cls, L"UnrealWindow") == 0 ||
           wcscmp(cls, L"UnityWndClass") == 0 ||
           wcsncmp(cls, L"mmui::", 6) == 0 ||
           wcsncmp(cls, L"Qt", 2) == 0 ||
           wcsncmp(cls, L"KSO", 3) == 0 ||
           wcsstr(cls, L"WPS") != nullptr ||
           wcsstr(cls, L"CefBrowser") != nullptr;
}

// 规范化豆包 / 豆包工作双层引导结构路径：
// ...\Doubao\Application\app\Doubao.exe（或 ...\Application\<ver>\Doubao.exe）-> ...\Doubao\Application\Doubao.exe
inline std::wstring NormalizeDoubaoLauncherExePath(const std::wstring& exePath) {
    const std::wstring low = ToLowerSafe(exePath);
    const size_t lastSlash = low.find_last_of(L"\\/");
    if (lastSlash == std::wstring::npos || lastSlash < 4) return exePath;
    const std::wstring fn = low.substr(lastSlash + 1);
    if (fn != L"doubao.exe" && fn != L"doubaowork.exe") return exePath;
    const size_t parentSlash = low.find_last_of(L"\\/", lastSlash - 1);
    if (parentSlash == std::wstring::npos || parentSlash < 2) return exePath;
    const std::wstring parentDirName = low.substr(parentSlash + 1, lastSlash - parentSlash - 1);
    const bool isSubVersionDir =
        (parentDirName == L"app") ||
        (!parentDirName.empty() && parentDirName[0] >= L'0' && parentDirName[0] <= L'9');
    if (!isSubVersionDir) return exePath;
    return exePath.substr(0, parentSlash + 1) + exePath.substr(lastSlash + 1);
}

// 判定是否应跳过 Stage B2（DirectMainWake 跨进程强显隐藏主窗），防止破坏 Electron / MSIX / Chromium 渲染状态机
inline bool ShouldSkipDirectHiddenWindowShow(const std::wstring& exeName,
                                             const std::wstring& pinKey,
                                             const std::wstring& exePath) {
    if (IsElectronSingleInstanceRelaunchPreferred(exeName, pinKey)) return true;
    if (IsMsixProtectedExePath(exePath)) return true;
    const std::wstring exeLow = ToLowerSafe(exeName);
    std::wstring basePin = ToLowerSafe(pinKey);
    if (const size_t hashPos = basePin.find(L'#'); hashPos != std::wstring::npos) {
        basePin.resize(hashPos);
    }
    // QQ NT、v2rayN (WPF/Avalonia)、WeGame (CEF)、MuMu 多开器 (Qt)、ToDesk 等：
    // 跨进程强显隐藏壳窗会绕过渲染管线初始化导致死黑屏/空壳或卡死，必须通过托盘协议或 Explorer 原生托盘代理唤醒！
    if (exeLow == L"chatgpt.exe" || exeLow == L"code.exe" ||
        exeLow == L"qq.exe" || basePin == L"qq" ||
        exeLow == L"v2rayn.exe" || basePin == L"v2rayn" ||
        exeLow == L"wegame.exe" || basePin == L"wegame" ||
        exeLow == L"mumumultiplayer.exe" || exeLow == L"mumunxmain.exe" || exeLow == L"nemumultiplayer.exe" ||
        exeLow == L"todesk.exe" || basePin == L"todesk" ||
        exeLow == L"steam++.exe" || exeLow == L"watt toolkit.exe") {
        return true;
    }
    return false;
}

// 规范化 Steam 子进程路径：...\bin\cef\cef.win7x64\steamwebhelper.exe -> ...\steam.exe
inline std::wstring NormalizeSteamExePath(const std::wstring& exePath) {
    const std::wstring low = ToLowerSafe(exePath);
    if (low.find(L"steamwebhelper.exe") == std::wstring::npos) return exePath;
    const size_t binPos = low.find(L"\\bin\\cef");
    if (binPos != std::wstring::npos && binPos > 2) {
        return exePath.substr(0, binPos) + L"\\steam.exe";
    }
    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        return exePath.substr(0, slash) + L"\\steam.exe";
    }
    return exePath;
}

// 规范化 Windhawk UI 路径：...\UI\windhawk.exe -> ...\windhawk.exe
inline std::wstring NormalizeWindhawkExePath(const std::wstring& exePath) {
    const std::wstring low = ToLowerSafe(exePath);
    const std::wstring suffix = L"\\ui\\windhawk.exe";
    if (low.size() >= suffix.size() &&
        low.compare(low.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return exePath.substr(0, exePath.size() - suffix.size()) + L"\\windhawk.exe";
    }
    return exePath;
}

// 360 托盘守护进程映射到可拉起主界面的可执行文件名
inline std::wstring Resolve360MainExeName(const std::wstring& exeNameLower) {
    if (exeNameLower == L"360tray.exe") return L"360Safe.exe";
    if (exeNameLower == L"360sdtray.exe") return L"360sd.exe";
    return {};
}

inline bool IsPddMerchantExeName(const std::wstring& exeNameLower) {
    return exeNameLower == L"pddworkbench.exe" || exeNameLower == L"pddim.exe" ||
           exeNameLower == L"pddmerchant.exe" || exeNameLower == L"pinduoduo.exe" ||
           exeNameLower == L"pddclient.exe";
}

// 强防线：当目标进程族仍有存活进程时，判断能否通过“再次运行 exe（Stage C ReLaunch）”来尝试唤醒。
// 微信 3.x/4.x、QQ/TIM、千牛/旺旺、企微/钉钉/TG/Discord 及常见代理客户端在进程已存活时再次运行 exe
// 极易弹出全新的登录窗口或破坏多开/代理实例，必须严格禁止！
// 注：飞书（feishu.exe / lark.exe）为标准 Electron 单实例架构，允许通过单实例 IPC 干净恢复主窗交互。
inline bool CanRelaunchExeWhenProcessAlive(const std::wstring& exeNameLower,
                                           const std::wstring& pinKeyLower,
                                           bool isSpecificMultiAccountSlot) {
    if (isSpecificMultiAccountSlot) return false;

    std::wstring basePin = pinKeyLower;
    if (const size_t hashPos = basePin.find(L'#'); hashPos != std::wstring::npos) {
        basePin.resize(hashPos);
    }

    if (exeNameLower == L"weixin.exe" || exeNameLower == L"wechat.exe" ||
        basePin == L"weixin" || basePin == L"wechat") {
        return false;
    }
    if (exeNameLower == L"qq.exe" || exeNameLower == L"tim.exe" ||
        exeNameLower == L"qqsclauncher.exe" || exeNameLower == L"qqlauncher.exe" ||
        exeNameLower == L"timsclauncher.exe" || basePin == L"qq" || basePin == L"tim") {
        return false;
    }
    if (exeNameLower == L"aliworkbench.exe" || exeNameLower == L"qianniu.exe" ||
        exeNameLower == L"aliim.exe" || exeNameLower == L"wangwang.exe" ||
        basePin == L"aliworkbench" || basePin == L"qianniu" || basePin == L"aliim") {
        return false;
    }
    if (exeNameLower == L"wxwork.exe" || exeNameLower == L"dingtalk.exe" ||
        exeNameLower == L"telegram.exe" || exeNameLower == L"discord.exe" ||
        basePin == L"wxwork" || basePin == L"dingtalk" ||
        basePin == L"telegram" || basePin == L"discord") {
        return false;
    }
    if (exeNameLower == L"clash-verge.exe" || exeNameLower == L"clash.exe" ||
        exeNameLower == L"flclash.exe" || exeNameLower == L"mihomo-party.exe" ||
        exeNameLower == L"clash-nyanpasu.exe" || exeNameLower == L"v2rayn.exe" ||
        exeNameLower == L"karing.exe" || exeNameLower == L"nekoray.exe" ||
        exeNameLower == L"nekobox.exe" || exeNameLower == L"hiddify.exe" ||
        basePin == L"clash-verge" || basePin == L"clash" || basePin == L"v2rayn" ||
        basePin == L"karing" || basePin == L"flclash" || basePin == L"mihomo-party") {
        return false;
    }
    if (exeNameLower == L"league of legends.exe" || exeNameLower == L"leagueclient.exe" ||
        exeNameLower == L"leagueclientux.exe" || basePin == L"leagueoflegends_game" ||
        basePin == L"leagueoflegends_client" || basePin == L"leagueclientux" ||
        basePin == L"leagueclient") {
        return false;
    }
    if (exeNameLower == L"wegame.exe" || basePin == L"wegame" ||
        exeNameLower == L"todesk.exe" || basePin == L"todesk" ||
        exeNameLower == L"mumumultiplayer.exe" || exeNameLower == L"mumunxmain.exe" ||
        exeNameLower == L"nemumultiplayer.exe" || exeNameLower == L"mumuplayer.exe" ||
        basePin == L"mumu_multiplayer" || basePin == L"mumuplayer") {
        return false;
    }
    return true;
}

// BUG-17 修复：从千牛工作台 / 阿里旺旺接待中心窗口标题提取跨进程统一账号标识（如 "旗舰店:客服1 - 千牛工作台" 与
// "旗舰店:客服1 - 接待中心" 均归一为 "旗舰店:客服1"），彻底根治单账号双进程 (AliWorkbench.exe + AliIM.exe) 裂变为双倍托盘图标！
inline std::wstring ExtractQianniuAccountKey(const std::wstring& rawTitle) {
    auto trim = [](std::wstring s) {
        while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
        return s;
    };
    std::wstring s = trim(rawTitle);
    if (s.empty()) return {};

    static constexpr const wchar_t* kPrefixes[] = {
        L"千牛工作台 - ", L"千牛工作台-", L"千牛 - ", L"千牛-", L"阿里旺旺 - ", L"阿里旺旺-",
    };
    for (const wchar_t* pre : kPrefixes) {
        const size_t plen = wcslen(pre);
        if (s.size() > plen && s.compare(0, plen, pre) == 0) {
            s = trim(s.substr(plen));
            break;
        }
    }

    static constexpr const wchar_t* kSuffixes[] = {
        L" - 千牛工作台", L"-千牛工作台", L" - 接待中心", L"-接待中心",
        L" - 千牛接待台", L" - 千牛",     L"-千牛",       L" - 阿里旺旺",
        L"-阿里旺旺",     L" - 工作台",   L"-工作台",
    };
    bool stripped = true;
    while (stripped && !s.empty()) {
        stripped = false;
        for (const wchar_t* suf : kSuffixes) {
            const size_t slen = wcslen(suf);
            if (s.size() > slen && s.compare(s.size() - slen, slen, suf) == 0) {
                s = trim(s.substr(0, s.size() - slen));
                stripped = true;
                break;
            }
        }
    }
    return ToLowerSafe(s);
}

// BUG-6 修复：同目录多主程序隔离（如 MuMuPlayer-12.0\shell 下同时存在多开器 MuMuMultiPlayer.exe 与模拟器实例 MuMuPlayer.exe），
// 严禁在 CollectAppFamilyPids 同目录扫描中将两个拥有独立主界面与独立托盘的主程序混入同一 familyPids 引发串窗误唤醒！
inline bool IsIndependentSiblingMainExeInSameDir(const std::wstring& targetNameLower,
                                                 const std::wstring& candidateNameLower) {
    if (targetNameLower == candidateNameLower) return false;
    const auto isMumuMulti = [](const std::wstring& n) {
        return n == L"mumumultiplayer.exe" || n == L"mumunxmain.exe" || n == L"nemumultiplayer.exe";
    };
    const auto isMumuInstance = [](const std::wstring& n) {
        return n == L"mumuplayer.exe" || n == L"mumunxdevice.exe" || n == L"nemuplayer.exe";
    };
    if ((isMumuMulti(targetNameLower) && isMumuInstance(candidateNameLower)) ||
        (isMumuInstance(targetNameLower) && isMumuMulti(candidateNameLower))) {
        return true;
    }
    return false;
}

// 过滤微信 4.x 内部隐藏小辅助窗（真机实证：cls='Qt51514QWindowIcon' title='Weixin' vis=0 norm=175x197），
// 防止 Stage B2 或 EnumerateBackgroundApps 将该内部小窗误当成微信主窗口激活！
inline bool IsWeChatSmallAuxiliaryWindow(const std::wstring& exeNameLower,
                                         const wchar_t* cls,
                                         const wchar_t* title,
                                         bool visible,
                                         int normW,
                                         int normH) {
    if (exeNameLower != L"weixin.exe" && exeNameLower != L"wechat.exe") return false;
    const wchar_t* c = cls ? cls : L"";
    const wchar_t* t = title ? title : L"";
    if (wcscmp(c, L"WeChatMainWndForPC") == 0 || wcscmp(c, L"mmui::MainWindow") == 0) {
        return false;
    }
    if (!visible && (normW < 360 || normH < 280)) {
        return true;
    }
    if (wcscmp(t, L"Weixin") == 0 && (normW < 360 || normH < 280)) {
        return true;
    }
    return false;
}

// 判断某窗口是否为微信真实主窗口（过滤 175x197 隐藏辅助窗与独立联系人子聊天窗）
inline bool IsWeChatTrueMainWindowCandidate(const wchar_t* cls, const wchar_t* title, int normW, int normH) {
    const wchar_t* c = cls ? cls : L"";
    const wchar_t* t = title ? title : L"";
    if (wcscmp(c, L"WeChatMainWndForPC") == 0 || wcscmp(c, L"mmui::MainWindow") == 0) {
        return true;
    }
    if (normW < 360 || normH < 280) {
        return false;
    }
    return wcscmp(t, L"微信") == 0 || wcscmp(t, L"WeChat") == 0 ||
           wcscmp(t, L"微信测试版") == 0 || wcscmp(t, L"Weixin") == 0;
}

struct TrayPinholeClipRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    bool valid = false;
};

// 将目标托盘按钮屏幕中心 (btnScreenX, btnScreenY) 映射为容器窗口坐标系内极小针孔裁剪区（默认 3×3 物理像素），
// 让 DWM 把整个 Windows 任务栏 / Win11 XAML 溢出框 99.9999% 彻底裁剪隐形，仅开放鼠标指针尖端下极小针孔供原生右键命中。
inline TrayPinholeClipRect ComputeTrayPinholeClipRect(int winLeft, int winTop, int winRight, int winBottom,
                                                      int btnScreenX, int btnScreenY, int halfRadiusPx = 1) {
    const int w = winRight - winLeft;
    const int h = winBottom - winTop;
    if (w <= 0 || h <= 0) return {};
    const int lx = btnScreenX - winLeft;
    const int ly = btnScreenY - winTop;
    if (lx < 0 || lx >= w || ly < 0 || ly >= h) return {};
    const int r = (halfRadiusPx < 0) ? 0 : halfRadiusPx;
    const int cl = (lx - r > 0) ? (lx - r) : 0;
    const int ct = (ly - r > 0) ? (ly - r) : 0;
    int cr = lx + r + 1;
    if (cr > w) cr = w;
    if (cr <= cl) cr = (cl + 1 <= w) ? (cl + 1) : w;
    int cb = ly + r + 1;
    if (cb > h) cb = h;
    if (cb <= ct) cb = (ct + 1 <= h) ? (ct + 1) : h;
    return {cl, ct, cr, cb, (cr > cl && cb > ct)};
}

// 判断某目录是否为独立软件安装子目录（用于归并同目录多进程套件，如 IntelGraphicsSoftware + Overlay），
// 严格排除系统目录与桌面/下载等公共根目录，避免误把无关进程并入 familyPids！
inline bool IsDedicatedAppInstallDir(const std::wstring& dirLower) {
    if (dirLower.size() < 8) return false;
    std::wstring d = dirLower;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    if (d.size() < 8) return false;

    const auto endsWithSeg = [&](const wchar_t* seg) {
        const size_t slen = wcslen(seg);
        if (d.size() < slen) return false;
        if (d.compare(d.size() - slen, slen, seg) != 0) return false;
        return d.size() == slen || d[d.size() - slen - 1] == L'\\' || d[d.size() - slen - 1] == L'/';
    };

    if (d.find(L"\\windows\\") != std::wstring::npos || endsWithSeg(L"windows") ||
        endsWithSeg(L"system32") || endsWithSeg(L"syswow64") ||
        endsWithSeg(L"desktop") || endsWithSeg(L"downloads") || endsWithSeg(L"documents") ||
        endsWithSeg(L"temp") || endsWithSeg(L"program files") || endsWithSeg(L"program files (x86)") ||
        endsWithSeg(L"programs") || endsWithSeg(L"appdata") || endsWithSeg(L"local") ||
        endsWithSeg(L"roaming")) {
        return false;
    }

    int sepCount = 0;
    for (wchar_t ch : d) {
        if (ch == L'\\' || ch == L'/') ++sepCount;
    }
    return sepCount >= 2;
}

// 为 Win10/11 隐藏任务栏 UIA 按钮与目标高权窗口打分，严格防跨应用误点（例如点击 WeGame 误点旁边的 Steam）
inline int ScoreTaskbarButtonForElevatedWindow(const std::wstring& exeLow, const std::wstring& fnLow,
                                               const std::wstring& stemLow, const std::wstring& titleLow,
                                               const std::wstring& nm, const std::wstring& aid) {
    if (nm.empty() && aid.empty()) return 0;
    if (aid == L"systemtrayicon" || aid == L"startbutton" ||
        nm == L"开始" || nm == L"start" || nm == L"搜索" || nm == L"search" ||
        nm == L"任务视图" || nm == L"task view") {
        return 0;
    }

    const bool targetIsWeGame =
        (fnLow == L"wegame.exe" || fnLow == L"tgp_daemon.exe" || stemLow == L"wegame" ||
         titleLow.find(L"wegame") != std::wstring::npos);
    const bool targetIsSteam =
        (fnLow == L"steam.exe" || fnLow == L"steamwebhelper.exe" || stemLow == L"steam" ||
         stemLow == L"steamwebhelper" || titleLow == L"steam");
    const bool targetIsFlClash =
        (fnLow == L"flclash.exe" || stemLow == L"flclash" || titleLow.find(L"flclash") != std::wstring::npos);

    const bool btnMentionsSteam =
        (nm.find(L"steam") != std::wstring::npos || aid.find(L"steam") != std::wstring::npos);
    const bool btnMentionsWeGame =
        (nm.find(L"wegame") != std::wstring::npos || aid.find(L"wegame") != std::wstring::npos);
    const bool btnMentionsFlClash =
        (nm.find(L"flclash") != std::wstring::npos || aid.find(L"flclash") != std::wstring::npos);

    // 跨品牌强互斥保护：杜绝 Win10 无 AutomationId 场景下子串误命中相邻游戏平台/代理按钮
    if (targetIsWeGame && btnMentionsSteam && !btnMentionsWeGame) return 0;
    if (targetIsSteam && btnMentionsWeGame && !btnMentionsSteam) return 0;
    if (targetIsFlClash && (btnMentionsSteam || btnMentionsWeGame) && !btnMentionsFlClash) return 0;

    int sc = 0;
    if (!exeLow.empty() && aid.find(exeLow) != std::wstring::npos) {
        sc = std::max(sc, 180);
    } else if (!fnLow.empty() && aid.find(fnLow) != std::wstring::npos) {
        sc = std::max(sc, 155);
    } else if (!stemLow.empty() && stemLow.size() >= 3 && aid.find(stemLow) != std::wstring::npos) {
        sc = std::max(sc, 135);
    }

    auto isGenericShortName = [](const std::wstring& s) -> bool {
        return s.size() < 4 || s == L"game" || s == L"play" || s == L"home" || s == L"main" ||
               s == L"chat" || s == L"browser" || s == L"window";
    };
    if (!titleLow.empty() && !nm.empty()) {
        if (nm == titleLow) {
            sc = std::max(sc, 170);
        } else if (titleLow.size() >= 3 && nm.find(titleLow) != std::wstring::npos) {
            sc = std::max(sc, 150);
        } else if (!isGenericShortName(nm) && titleLow.size() >= 4 && titleLow.find(nm) != std::wstring::npos) {
            sc = std::max(sc, 135);
        }
    }

    if (fnLow == L"leagueclientux.exe" || stemLow == L"leagueclientux") {
        if (nm.find(L"league of legends") != std::wstring::npos ||
            nm.find(L"英雄联盟") != std::wstring::npos ||
            aid.find(L"leagueclient") != std::wstring::npos ||
            aid.find(L"riotgames") != std::wstring::npos) {
            sc = std::max(sc, 165);
        }
    } else if (fnLow == L"taskmgr.exe") {
        if (nm.find(L"任务管理器") != std::wstring::npos ||
            nm.find(L"task manager") != std::wstring::npos ||
            aid.find(L"taskmgr") != std::wstring::npos) {
            sc = std::max(sc, 165);
        }
    } else if (targetIsWeGame) {
        if (btnMentionsWeGame) {
            sc = std::max(sc, 170);
        }
    } else if (targetIsSteam) {
        if (btnMentionsSteam) {
            sc = std::max(sc, 170);
        }
    } else if (targetIsFlClash) {
        if (btnMentionsFlClash) {
            sc = std::max(sc, 170);
        }
    } else if (fnLow == L"clash-verge.exe" || stemLow == L"clash-verge") {
        if (nm.find(L"clash verge") != std::wstring::npos || aid.find(L"clash-verge") != std::wstring::npos) {
            sc = std::max(sc, 165);
        }
    } else if (!stemLow.empty() && stemLow.size() >= 3 && nm.find(stemLow) != std::wstring::npos) {
        sc = std::max(sc, 115);
    }

    if (sc > 0 && (nm.find(L"运行中的窗口") != std::wstring::npos ||
                   nm.find(L"running window") != std::wstring::npos)) {
        sc += 15;
    }
    return sc;
}

}  // namespace tray_wake
