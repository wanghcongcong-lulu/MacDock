#include "pch.h"
#include <filesystem>

#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/ActivationTray.h"
#include "shell/GameWindowLogic.h"

namespace {

#pragma pack(push, 1)
struct ReparseAppExecLink {
    DWORD ReparseTag;
    WORD ReparseDataLength;
    WORD Reserved;
    DWORD Version;
    WCHAR Strings[1];
};
#pragma pack(pop)

std::mutex g_nameCacheMutex;
std::unordered_map<std::wstring, std::wstring> g_friendlyNameCache;

std::wstring FileNameLower(const std::wstring& lowerPath) {
    const size_t pos = lowerPath.find_last_of(L"\\/");
    return pos == std::wstring::npos ? lowerPath : lowerPath.substr(pos + 1);
}

std::wstring StemLower(const std::wstring& lowerPath) {
    std::wstring fn = FileNameLower(lowerPath);
    if (fn.size() > 4 && fn.compare(fn.size() - 4, 4, L".exe") == 0) {
        fn.resize(fn.size() - 4);
    }
    return fn;
}

bool ContainsToken(const std::wstring& hay, const wchar_t* needle) {
    return !hay.empty() && hay.find(needle) != std::wstring::npos;
}

}  // namespace

std::wstring AppResolver::NormalizeLower(const std::wstring& s) {
    std::wstring out = Str::ExpandEnv(s);
    if (!out.empty()) CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

std::wstring AppResolver::CanonicalAppKey(const std::wstring& raw) {
    if (raw.empty()) return {};
    const std::wstring s = NormalizeLower(raw);
    const std::wstring stem = StemLower(s);

    // 严禁将 Edge/Chrome 等浏览器的 PWA 代理进程或独立 PWA AUMID 归并回主浏览器规范别名键，
    // 彻底杜绝 PWA 图标在 SyncRunningApps 中与固定 Edge/Chrome 冲突导致频繁闪烁！
    if (IsBrowserProxyExe(s) || s.find(L"_crx_") != std::wstring::npos ||
        s.find(L"msedge_proxy") != std::wstring::npos || s.find(L"chrome_proxy") != std::wstring::npos ||
        s.find(L"msedge.webapp") != std::wstring::npos || s.find(L"chrome.webapp") != std::wstring::npos) {
        return {};
    }

    if (stem == L"wechat" || stem == L"weixin" || stem == L"wechatappex" ||
        stem.rfind(L"weixin#", 0) == 0 || stem.rfind(L"wechat#", 0) == 0 || s == L"微信" ||
        ContainsToken(s, L"tencent.wechat") || ContainsToken(s, L"tencent.weixin")) {
        return L"wechat";
    }
    if (stem.rfind(L"douyin", 0) == 0 || s == L"抖音" || ContainsToken(s, L"douyin")) {
        return L"douyin";
    }
    if (stem == L"qqmusic" || s == L"qq音乐" || ContainsToken(s, L"tencent.qqmusic") ||
        ContainsToken(s, L"\\qqmusic\\")) {
        return L"qqmusic";
    }
    if (stem == L"qqbrowser" || s == L"qq浏览器" || ContainsToken(s, L"tencent.qqbrowser") ||
        ContainsToken(s, L"\\qqbrowser\\")) {
        return L"qqbrowser";
    }
    if (stem == L"qqpinyin" || s == L"qq拼音" || ContainsToken(s, L"tencent.qqpinyin")) {
        return L"qqpinyin";
    }
    const auto hasStrictTencentQqToken = [&]() -> bool {
        const size_t pos = s.find(L"tencent.qq");
        if (pos == std::wstring::npos) return false;
        const size_t end = pos + 10;
        if (end >= s.size()) return true;
        const wchar_t next = s[end];
        return (next == L'!' || next == L'_' || next == L'\\' || next == L'/' || next == L' ');
    };
    if (stem == L"qq" || stem == L"qqnt" || stem == L"qqsclauncher" || stem == L"qqlauncher" ||
        s == L"qq" || s == L"腾讯qq" || hasStrictTencentQqToken() ||
        ContainsToken(s, L"\\tencent\\qq\\") || ContainsToken(s, L"\\qqnt\\")) {
        return L"qq";
    }
    if (stem == L"tim" || stem == L"timsclauncher" || s == L"tim" ||
        ContainsToken(s, L"tencent.tim") || ContainsToken(s, L"\\tencent\\tim\\")) {
        return L"tim";
    }
    if (stem == L"telegram" || ContainsToken(s, L"telegramdesktop") || s == L"telegram") {
        return L"telegram";
    }
    if (stem == L"cloudmusic" || s == L"网易云音乐" || ContainsToken(s, L"netease\\cloudmusic")) {
        return L"cloudmusic";
    }
    if (stem == L"applemusic" || stem == L"amplibraryagent" || stem == L"itunes" ||
        s == L"apple music" || ContainsToken(s, L"appleinc.applemusic")) {
        return L"applemusic";
    }
    if (stem == L"aliworkbench" || stem == L"qianniu" || stem == L"aliim" ||
        stem.rfind(L"aliworkbench#", 0) == 0 || s == L"千牛" || s == L"千牛工作台" ||
        ContainsToken(s, L"千牛")) {
        return L"aliworkbench";
    }
    if (stem == L"bilibili" || ContainsToken(s, L"bilibilipc") || s == L"哔哩哔哩") {
        return L"bilibili";
    }
    if (stem == L"clash-verge" || ContainsToken(s, L"clash-verge") || s == L"clash verge") {
        return L"clash-verge";
    }
    if (stem == L"flclash" || ContainsToken(s, L"flclash")) {
        return L"flclash";
    }
    if (stem == L"gameviewer" || s == L"uu远程" || ContainsToken(s, L"netease\\gameviewer")) {
        return L"gameviewer";
    }
    if (stem == L"steam" || stem == L"steamwebhelper" || s == L"steam" ||
        ContainsToken(s, L"\\steam\\steam.exe") || ContainsToken(s, L"steamwebhelper.exe")) {
        return L"steam";
    }
    if (stem == L"spotify" || s == L"spotify" || ContainsToken(s, L"spotifyab.spotify")) {
        return L"spotify";
    }
    if (stem == L"windhawk" || s == L"windhawk" || ContainsToken(s, L"\\windhawk\\")) {
        return L"windhawk";
    }
    if (stem == L"pddworkbench" || stem == L"pddim" || stem == L"pddmerchant" || stem == L"pinduoduo" ||
        stem == L"pddclient" || s == L"拼多多商家工作台" || s == L"拼多多商家版" ||
        ContainsToken(s, L"pddworkbench") || ContainsToken(s, L"pinduoduo")) {
        return L"pddworkbench";
    }
    if (stem == L"360safe" || stem == L"360tray" || s == L"360安全卫士" || s == L"360安全卫士极速版") {
        return L"360safe";
    }
    if (stem == L"360sd" || stem == L"360sdtray" || s == L"360杀毒") {
        return L"360sd";
    }
    // 英雄联盟双窗口隔离身份：
    // - 实际对局游戏窗 (League of Legends.exe / RiotWindowClass) 独立为 leagueoflegends_game；
    // - 大厅主页/国服 TCLS 启动器 (LeagueClientUx.exe / LeagueClient.exe / TCLS\Client.exe / 英雄联盟.lnk) 归为 leagueoflegends_client；
    // 确保已固定启动器可准确高亮主页大厅，同时对局游戏窗始终独立显现、一眼直达不藏进主页背后！
    if (game_logic::IsLolGameExecutable(s) || stem == L"league of legends" ||
        s == L"英雄联盟 · 游戏窗口" || s == L"英雄联盟 (游戏窗口)" || s == L"leagueoflegends_game") {
        return L"leagueoflegends_game";
    }
    if (game_logic::IsLolClientExecutable(s) || s == L"英雄联盟" || s == L"英雄联盟 · 主页" ||
        s == L"英雄联盟 (主页)" || s == L"leagueoflegends_client") {
        return L"leagueoflegends_client";
    }
    if (stem == L"wegame" || s == L"wegame") {
        return L"wegame";
    }
    if (stem == L"todesk" || s == L"todesk") {
        return L"todesk";
    }
    if (stem == L"mumumultiplayer" || stem == L"mumunxmain" || stem == L"nemumultiplayer" ||
        s == L"mumu模拟器多开器" || s == L"mumu多开器") {
        return L"mumu_multiplayer";
    }
    if (stem == L"codex" || ContainsToken(s, L"openai.codex")) {
        return L"codex";
    }
    if (stem == L"chatgpt" || ContainsToken(s, L"openai.chatgpt")) {
        return L"chatgpt";
    }
    if (stem == L"gemini" || stem == L"geminiapplauncher" || ContainsToken(s, L"google.gemini")) {
        return L"gemini";
    }
    if (ContainsToken(s, L"deepseek")) {
        return L"deepseek";
    }
    if (ContainsToken(s, L"workbuddy")) {
        return L"workbuddy";
    }
    if (stem == L"antigravity" || s == L"antigravity") {
        return L"antigravity";
    }
    if (stem == L"feishu" || stem == L"lark" || s == L"飞书") {
        return L"feishu";
    }
    if (stem == L"doubaowork" || s == L"豆包工作" || ContainsToken(s, L"\\doubaowork\\")) {
        return L"doubaowork";
    }
    if (stem == L"doubao" || stem == L"doubaolauncher" || s == L"豆包" ||
        (ContainsToken(s, L"\\doubao\\") && !ContainsToken(s, L"doubaolinkrouter") &&
         !ContainsToken(s, L"doubaowork") && !ContainsToken(s, L"update"))) {
        return L"doubao";
    }
    if (stem == L"dingtalk" || s == L"钉钉") {
        return L"dingtalk";
    }
    // 严格隔离 WPS 后台云同步/更新守护进程，严禁归并进主程序 "wps" 劫持 Dock 点击导致 WPS 无法打开或黑屏！
    if (stem == L"wpscloudsvr" || stem == L"wpsupdate" || stem == L"wpsnotify" ||
        stem == L"ksolaunch_helper" || stem == L"wpscloudlaunch") {
        return L"wpscloudsvr";
    }
    if (stem == L"wps" || stem == L"ksolaunch" || stem == L"wpsoffice" || stem == L"wpscenter" ||
        stem == L"et" || stem == L"wpp" || stem == L"wpspdf" ||
        s == L"wps" || s == L"wps office" ||
        (ContainsToken(s, L"kingsoft\\wps office") && !ContainsToken(s, L"wpscloudsvr") &&
         !ContainsToken(s, L"wpsupdate") && !ContainsToken(s, L"wpsnotify"))) {
        return L"wps";
    }
    if (stem == L"chrome" || s == L"google chrome" ||
        (ContainsToken(s, L"google\\chrome") && !ContainsToken(s, L"chrome_proxy"))) {
        return L"chrome";
    }
    if (stem == L"msedge" || s == L"microsoft edge" || ContainsToken(s, L"microsoft.microsoftedge") ||
        (ContainsToken(s, L"edge\\application\\msedge") && !ContainsToken(s, L"msedge_proxy"))) {
        return L"msedge";
    }
    if (stem == L"firefox" || s == L"firefox" || s == L"mozilla firefox" || ContainsToken(s, L"mozilla.firefox")) {
        return L"firefox";
    }
    if (stem == L"brave" || ContainsToken(s, L"bravebrowser")) {
        return L"brave";
    }
    if (stem == L"qqbrowser" || s == L"qq浏览器") {
        return L"qqbrowser";
    }
    if (stem == L"360chrome" || stem == L"360se" || s == L"360安全浏览器" || s == L"360极速浏览器") {
        return L"360browser";
    }
    if (stem == L"quark" || s == L"夸克" || s == L"夸克网盘") {
        return L"quark";
    }
    if (stem == L"baidunetdisk" || s == L"百度网盘") {
        return L"baidunetdisk";
    }
    if (stem == L"macdock" || s == L"macdock") {
        return L"macdock";
    }
    if (stem == L"mail" || s == L"邮箱" || s == L"新邮件" || ContainsToken(s, L"microsoft.windowscommunicationsapps")) {
        return L"mail";
    }
    // AutoPlay is its own notification source, not the Settings app.
    if (s == L"windows.systemtoast.autoplay") return L"windows_autoplay";
    if (stem == L"systemsettings" || s == L"系统设置" || s == L"设置" ||
        ContainsToken(s, L"immersivecontrolpanel") || ContainsToken(s, L"windows.systemtoast")) {
        return L"windows_settings";
    }
    if (ContainsToken(s, L"sechealthui") || s == L"windows 安全中心") {
        return L"windows_security";
    }
    if (stem == L"explorer" || ContainsToken(s, L"microsoft.windows.explorer") ||
        s == L"文件资源管理器" || s == L"资源管理器" || s == L"访达 (资源管理器)") {
        return L"windows_explorer";
    }
    if (stem == L"notepad" || ContainsToken(s, L"microsoft.windowsnotepad") ||
        s == L"记事本" || s == L"备忘录 (记事本)") {
        return L"windows_notepad";
    }
    if (stem == L"calc" || stem == L"calculator" || stem == L"calculatorapp" ||
        ContainsToken(s, L"microsoft.windowscalculator") || s == L"计算器") {
        return L"windows_calculator";
    }
    if (stem == L"wt" || stem == L"windowsterminal" ||
        ContainsToken(s, L"microsoft.windowsterminal") || s == L"终端" || s == L"windows terminal") {
        return L"windows_terminal";
    }
    if (stem == L"mspaint" || ContainsToken(s, L"microsoft.paint") || s == L"画图") {
        return L"windows_paint";
    }
    if (stem == L"photos" || stem == L"photosapp" || ContainsToken(s, L"microsoft.windows.photos")) {
        return L"windows_photos";
    }
    if (stem == L"snippingtool" || stem == L"screensketch" || ContainsToken(s, L"microsoft.screensketch")) {
        return L"windows_snipping";
    }
    return {};
}

std::wstring AppResolver::ResolveShortcutTarget(const std::wstring& lnkPath) {
    if (lnkPath.size() < 4 || _wcsicmp(lnkPath.c_str() + lnkPath.size() - 4, L".lnk") != 0) {
        return {};
    }
    winrt::com_ptr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(link.put()))) ||
        !link) {
        return {};
    }
    auto persist = link.try_as<IPersistFile>();
    if (!persist || FAILED(persist->Load(lnkPath.c_str(), STGM_READ))) return {};

    wchar_t resolved[MAX_PATH]{};
    if (SUCCEEDED(link->GetPath(resolved, MAX_PATH, nullptr, SLGP_RAWPATH)) && resolved[0] != L'\0') {
        return Str::ExpandEnv(resolved);
    }
    return {};
}

bool AppResolver::ResolveDroppedItemForPin(const std::wstring& droppedPath, DockItemConfig& outItem) {
    outItem = {};
    const std::wstring trimmed = Str::Trim(droppedPath);
    if (trimmed.empty()) return false;

    auto cleanShortcutStem = [](std::wstring stem) {
        static constexpr const wchar_t* kSuffixes[] = {
            L" - 快捷方式", L" - shortcut", L".lnk", L".url", L".appref-ms", L".exe",
        };
        for (const wchar_t* suf : kSuffixes) {
            const size_t n = wcslen(suf);
            if (stem.size() > n && _wcsicmp(stem.c_str() + stem.size() - n, suf) == 0) {
                stem.erase(stem.size() - n);
            }
        }
        return Str::Trim(stem);
    };

    const std::wstring rawStem = cleanShortcutStem(std::filesystem::path(trimmed).stem().wstring());

    if (trimmed.size() >= 4 && _wcsicmp(trimmed.c_str() + trimmed.size() - 4, L".lnk") == 0) {
        winrt::com_ptr<IShellLinkW> link;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(link.put()))) &&
            link) {
            auto persist = link.try_as<IPersistFile>();
            if (persist && SUCCEEDED(persist->Load(trimmed.c_str(), STGM_READ))) {
                // 1) 提取 AppUserModelID（兼容 UWP / Store 应用与 Edge/Chrome PWA）
                std::wstring aumid;
                if (auto propStore = link.try_as<IPropertyStore>()) {
                    constexpr PROPERTYKEY kPkeyAumid = {
                        {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
                    PROPVARIANT pv{};
                    PropVariantInit(&pv);
                    if (SUCCEEDED(propStore->GetValue(kPkeyAumid, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                        aumid = Str::Trim(pv.pwszVal);
                    }
                    PropVariantClear(&pv);
                }

                // 2) 提取底层目标可执行路径、启动参数与可选自定义图标
                wchar_t pathBuf[MAX_PATH]{};
                std::wstring realTarget;
                if (SUCCEEDED(link->GetPath(pathBuf, MAX_PATH, nullptr, SLGP_RAWPATH)) && pathBuf[0] != L'\0') {
                    realTarget = Str::ExpandEnv(pathBuf);
                } else if (SUCCEEDED(link->GetPath(pathBuf, MAX_PATH, nullptr, 0)) && pathBuf[0] != L'\0') {
                    realTarget = Str::ExpandEnv(pathBuf);
                }

                wchar_t argsBuf[2048]{};
                std::wstring linkArgs;
                if (SUCCEEDED(link->GetArguments(argsBuf, ARRAYSIZE(argsBuf))) && argsBuf[0] != L'\0') {
                    linkArgs = Str::Trim(argsBuf);
                }

                wchar_t iconBuf[MAX_PATH]{};
                int iconIdx = 0;
                std::wstring customIconPath;
                if (SUCCEEDED(link->GetIconLocation(iconBuf, MAX_PATH, &iconIdx)) && iconBuf[0] != L'\0' &&
                    iconIdx == 0) {
                    const std::wstring cand = Str::ExpandEnv(iconBuf);
                    const std::wstring candLow = NormalizeLower(cand);
                    if ((candLow.size() >= 4 &&
                         (candLow.compare(candLow.size() - 4, 4, L".ico") == 0 ||
                          candLow.compare(candLow.size() - 4, 4, L".png") == 0)) &&
                        GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        customIconPath = cand;
                    }
                }

                if (!realTarget.empty()) {
                    std::wstring aliasAumid, aliasRealExe;
                    if (ResolveAppExecAlias(realTarget, aliasAumid, aliasRealExe)) {
                        if (!aliasRealExe.empty() &&
                            GetFileAttributesW(aliasRealExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
                            realTarget = aliasRealExe;
                        } else if (aumid.empty() && !aliasAumid.empty()) {
                            aumid = aliasAumid;
                        }
                    }
                }

#ifndef MACDOCK_TEST_SOURCE_ROOT
                const std::wstring realLow = NormalizeLower(realTarget);
                const bool preferAppsFolder =
                    !aumid.empty() &&
                    (realTarget.empty() || IsBrowserProxyExe(realTarget) ||
                     realLow.find(L"\\windowsapps\\") != std::wstring::npos);

                if (preferAppsFolder) {
                    winrt::com_ptr<IShellItem2> appItem;
                    if (SUCCEEDED(SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, aumid.c_str(),
                                                            IID_PPV_ARGS(appItem.put()))) &&
                        appItem) {
                        outItem.target = L"shell:AppsFolder\\" + aumid;
                    }
                }
#endif

                if (outItem.target.empty()) {
                    if (!realTarget.empty() &&
                        GetFileAttributesW(realTarget.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        outItem.target = realTarget;
                        outItem.args = linkArgs;
                        if (!customIconPath.empty()) outItem.customIcon = customIconPath;
                    } else if (!aumid.empty()) {
                        outItem.target = L"shell:AppsFolder\\" + aumid;
                    } else {
                        outItem.target = trimmed;
                    }
                }
            } else {
                outItem.target = trimmed;
            }
        } else {
            outItem.target = trimmed;
        }

        outItem.name = !rawStem.empty() ? rawStem : FriendlyNameForPath(outItem.target);
        if (outItem.name.empty()) {
            outItem.name = std::filesystem::path(outItem.target).stem().wstring();
        }
        return !outItem.target.empty();
    }

    // 非 .lnk（如直接拖入 .exe / WindowsApps 执行别名 / 文件夹 / .url / shell:AppsFolder\...）
    std::wstring finalTarget = trimmed;
    if (trimmed.size() >= 4 && _wcsicmp(trimmed.c_str() + trimmed.size() - 4, L".exe") == 0) {
        std::wstring aliasAumid, aliasRealExe;
        if (ResolveAppExecAlias(trimmed, aliasAumid, aliasRealExe)) {
            if (!aliasRealExe.empty() && GetFileAttributesW(aliasRealExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
                finalTarget = aliasRealExe;
            } else if (!aliasAumid.empty()) {
                finalTarget = L"shell:AppsFolder\\" + aliasAumid;
            }
        }
    }

    outItem.target = finalTarget;
    outItem.name = FriendlyNameForPath(finalTarget);
    if (outItem.name.empty()) {
        outItem.name = !rawStem.empty() ? rawStem : std::filesystem::path(finalTarget).filename().wstring();
    }
    return !outItem.target.empty();
}

std::wstring AppResolver::ResolveAppsFolderExePath(const std::wstring& aumid) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // This is a lexical identity fixture, not an installation check.
    if (aumid.size() > 3 && aumid[1] == L':' && (aumid[2] == L'\\' || aumid[2] == L'/'))
        return aumid;
    return {};
#else
    if (aumid.empty()) return {};

    // 情况 0：AUMID 本身就是带盘符的完整文件系统路径（如 shell:AppsFolder\C:\...\BaiduNetdisk.exe）
    if (aumid.size() >= 3 && iswalpha(aumid[0]) && aumid[1] == L':' &&
        (aumid[2] == L'\\' || aumid[2] == L'/')) {
        if (GetFileAttributesW(aumid.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return aumid;
        }
    }

    // 情况 1：AUMID 本身就是 {KnownFolderGUID}\SubDir\App.exe 形式（如 Steam / 网易云音乐 / UU远程）
    if (aumid.front() == L'{' && aumid.size() > 38) {
        const size_t closeBrace = aumid.find(L'}');
        if (closeBrace != std::wstring::npos && closeBrace + 1 < aumid.size()) {
            const std::wstring guidStr = aumid.substr(0, closeBrace + 1);
            GUID kfId{};
            if (SUCCEEDED(CLSIDFromString(guidStr.c_str(), &kfId))) {
                PWSTR kfPath = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(kfId, 0, nullptr, &kfPath)) && kfPath) {
                    std::wstring full = std::wstring(kfPath) + aumid.substr(closeBrace + 1);
                    CoTaskMemFree(kfPath);
                    if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        return full;
                    }
                }
            }
        }
    }

    // 情况 2：通过 Shell AppsFolder 读取 PKEY_Link_TargetParsingPath 或 SIGDN_FILESYSPATH
    winrt::com_ptr<IShellItem2> item;
    if (FAILED(SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, aumid.c_str(), IID_PPV_ARGS(item.put()))) ||
        !item) {
        return {};
    }

    // PKEY_Link_TargetParsingPath: {B9B4B3FC-2B51-4A42-B5D8-324146AFCF25}, 2
    constexpr PROPERTYKEY kTargetParsing = {
        {0xB9B4B3FC, 0x2B51, 0x4A42, {0xB5, 0xD8, 0x32, 0x41, 0x46, 0xAF, 0xCF, 0x25}}, 2};
    PWSTR propStr = nullptr;
    if (SUCCEEDED(item->GetString(kTargetParsing, &propStr)) && propStr) {
        std::wstring res(propStr);
        CoTaskMemFree(propStr);
        if (!res.empty() && GetFileAttributesW(res.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return res;
        }
    }

    PWSTR fsPath = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &fsPath)) && fsPath) {
        std::wstring res(fsPath);
        CoTaskMemFree(fsPath);
        if (!res.empty() && GetFileAttributesW(res.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return res;
        }
    }
    return {};
#endif
}

bool AppResolver::IsBrowserProxyExe(const std::wstring& pathOrName) {
    if (pathOrName.empty()) return false;
    const std::wstring fn = FileNameLower(NormalizeLower(pathOrName));
    return fn == L"msedge_proxy.exe" || fn == L"chrome_proxy.exe" || fn == L"brave_proxy.exe" ||
           fn == L"vivaldi_proxy.exe" || fn == L"chromium_proxy.exe" || fn == L"edge_proxy.exe";
}

bool AppResolver::IsBrowserPwaCommandLine(const std::wstring& cmdLine) {
    if (cmdLine.empty()) return false;
    const std::wstring low = NormalizeLower(cmdLine);
    return low.find(L"msedge_proxy.exe") != std::wstring::npos ||
           low.find(L"chrome_proxy.exe") != std::wstring::npos ||
           low.find(L"brave_proxy.exe") != std::wstring::npos ||
           low.find(L"vivaldi_proxy.exe") != std::wstring::npos ||
           low.find(L"--app-id=") != std::wstring::npos ||
           low.find(L"--app=http") != std::wstring::npos ||
           low.find(L"--app=\"http") != std::wstring::npos;
}

bool AppResolver::SplitCommandLineExeAndArgs(const std::wstring& cmdLine, std::wstring& outExe,
                                             std::wstring& outArgs) {
    outExe.clear();
    outArgs.clear();
    size_t pos = 0;
    while (pos < cmdLine.size() && iswspace(cmdLine[pos])) ++pos;
    if (pos >= cmdLine.size()) return false;

    if (cmdLine[pos] == L'"') {
        const size_t closeQ = cmdLine.find(L'"', pos + 1);
        if (closeQ == std::wstring::npos) return false;
        outExe = cmdLine.substr(pos + 1, closeQ - pos - 1);
        pos = closeQ + 1;
    } else {
        // 兼容未加引号但路径含空格的 .exe 命令行（按 ".exe" 边界切分）
        const std::wstring low = NormalizeLower(cmdLine);
        const size_t exeEnd = low.find(L".exe", pos);
        if (exeEnd != std::wstring::npos &&
            (exeEnd + 4 >= cmdLine.size() || iswspace(cmdLine[exeEnd + 4]))) {
            outExe = cmdLine.substr(pos, exeEnd + 4 - pos);
            pos = exeEnd + 4;
        } else {
            size_t sp = pos;
            while (sp < cmdLine.size() && !iswspace(cmdLine[sp])) ++sp;
            outExe = cmdLine.substr(pos, sp - pos);
            pos = sp;
        }
    }
    while (pos < cmdLine.size() && iswspace(cmdLine[pos])) ++pos;
    if (pos < cmdLine.size()) {
        outArgs = cmdLine.substr(pos);
        while (!outArgs.empty() && iswspace(outArgs.back())) outArgs.pop_back();
    }
    outExe = Str::ExpandEnv(outExe);
    return !outExe.empty();
}

std::wstring AppResolver::ExtractBrowserPwaAppId(const std::wstring& cmdLineOrArgs) {
    if (cmdLineOrArgs.empty()) return {};
    const std::wstring low = NormalizeLower(cmdLineOrArgs);
    auto extractAfter = [&](const wchar_t* prefix) -> std::wstring {
        const size_t p = low.find(prefix);
        if (p == std::wstring::npos) return {};
        size_t s = p + wcslen(prefix);
        if (s < low.size() && low[s] == L'"') {
            ++s;
            const size_t e = low.find(L'"', s);
            return (e == std::wstring::npos) ? low.substr(s) : low.substr(s, e - s);
        }
        size_t e = s;
        while (e < low.size() && !iswspace(low[e]) && low[e] != L'"') ++e;
        return low.substr(s, e - s);
    };
    if (std::wstring id = extractAfter(L"--app-id="); !id.empty()) return id;
    if (std::wstring url = extractAfter(L"--app="); !url.empty()) return url;
    return {};
}

bool AppResolver::ResolveAppsFolderLaunchInfo(const std::wstring& aumid, std::wstring& outExePath,
                                              std::wstring& outArgs, std::wstring* outIconSpec) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    outExePath.clear();
    outArgs.clear();
    if (outIconSpec) outIconSpec->clear();
    return false;
#else
    outExePath.clear();
    outArgs.clear();
    if (outIconSpec) outIconSpec->clear();
    if (aumid.empty()) return false;

    winrt::com_ptr<IShellItem2> item;
    if (SUCCEEDED(SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, aumid.c_str(), IID_PPV_ARGS(item.put()))) &&
        item) {
        constexpr PROPERTYKEY kTargetParsing = {
            {0xB9B4B3FC, 0x2B51, 0x4A42, {0xB5, 0xD8, 0x32, 0x41, 0x46, 0xAF, 0xCF, 0x25}}, 2};
        constexpr PROPERTYKEY kLinkArgs = {
            {0x436F2667, 0x14E2, 0x4FEB, {0xB3, 0x0A, 0x14, 0x6C, 0x53, 0xB5, 0xB6, 0x74}}, 100};
        constexpr PROPERTYKEY kBestShortcut = {
            {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 10};

        PWSTR propStr = nullptr;
        if (SUCCEEDED(item->GetString(kTargetParsing, &propStr)) && propStr) {
            outExePath = Str::ExpandEnv(propStr);
            CoTaskMemFree(propStr);
        }
        PWSTR argStr = nullptr;
        if (SUCCEEDED(item->GetString(kLinkArgs, &argStr)) && argStr) {
            outArgs = argStr;
            CoTaskMemFree(argStr);
        }

        // 若需要图标路径或上述字段缺失，进一步解包 PKEY_AppUserModel_BestShortcut 指向的真实开始菜单 .lnk
        if (outExePath.empty() || outArgs.empty() || (outIconSpec && outIconSpec->empty())) {
            winrt::com_ptr<IPropertyStore> ps;
            if (SUCCEEDED(item->GetPropertyStore(GPS_DEFAULT, IID_PPV_ARGS(ps.put()))) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(kBestShortcut, &pv))) {
                    if (pv.vt == (VT_VECTOR | VT_UI1) && pv.caub.pElems &&
                        pv.caub.cElems >= sizeof(SHITEMID)) {
                        wchar_t lnkPath[MAX_PATH * 2]{};
                        if (SHGetPathFromIDListW(reinterpret_cast<LPCITEMIDLIST>(pv.caub.pElems), lnkPath) &&
                            lnkPath[0] != L'\0') {
                            winrt::com_ptr<IShellLinkW> sl;
                            if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                                           IID_PPV_ARGS(sl.put()))) &&
                                sl) {
                                auto pf = sl.try_as<IPersistFile>();
                                if (pf && SUCCEEDED(pf->Load(lnkPath, STGM_READ))) {
                                    if (outExePath.empty()) {
                                        wchar_t pBuf[MAX_PATH * 2]{};
                                        if (SUCCEEDED(sl->GetPath(pBuf, ARRAYSIZE(pBuf), nullptr, SLGP_RAWPATH)) &&
                                            pBuf[0] != L'\0') {
                                            outExePath = Str::ExpandEnv(pBuf);
                                        }
                                    }
                                    if (outArgs.empty()) {
                                        wchar_t aBuf[1024]{};
                                        if (SUCCEEDED(sl->GetArguments(aBuf, ARRAYSIZE(aBuf))) && aBuf[0] != L'\0') {
                                            outArgs = aBuf;
                                        }
                                    }
                                    if (outIconSpec && outIconSpec->empty()) {
                                        wchar_t iBuf[MAX_PATH * 2]{};
                                        int iIdx = 0;
                                        if (SUCCEEDED(sl->GetIconLocation(iBuf, ARRAYSIZE(iBuf), &iIdx)) &&
                                            iBuf[0] != L'\0') {
                                            *outIconSpec = std::wstring(iBuf) + L"," + std::to_wstring(iIdx);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    PropVariantClear(&pv);
                }
            }
        }
    }

    if (outExePath.empty()) {
        outExePath = ResolveAppsFolderExePath(aumid);
    }
    return !outExePath.empty() || !outArgs.empty() || (outIconSpec && !outIconSpec->empty());
#endif
}

bool AppResolver::ResolveAppExecAlias(const std::wstring& path, std::wstring& outAumid,
                                      std::wstring& outRealExe) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    outAumid.clear();
    outRealExe.clear();
    return false;
#else
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return false;

    HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    BYTE buf[4096]{};
    DWORD bytes = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf, sizeof(buf), &bytes, nullptr);
    CloseHandle(h);
    if (!ok || bytes < sizeof(ReparseAppExecLink)) return false;

    const auto* rp = reinterpret_cast<const ReparseAppExecLink*>(buf);
    if (rp->ReparseTag != 0x8000001BL) return false;

    const wchar_t* p = rp->Strings;
    const wchar_t* end = reinterpret_cast<const wchar_t*>(buf + bytes);
    std::vector<std::wstring> parts;
    while (p < end && parts.size() < 4) {
        const size_t avail = static_cast<size_t>(end - p);
        const size_t len = wcsnlen(p, avail);
        if (len == 0) break;
        parts.emplace_back(p, len);
        if (len >= avail) break;
        p += len + 1;
    }
    if (parts.size() >= 2) outAumid = parts[1];
    if (parts.size() >= 3) outRealExe = parts[2];
    return !outAumid.empty() || !outRealExe.empty();
#endif
}

std::wstring AppResolver::FriendlyNameForPath(const std::wstring& path) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return std::filesystem::path(path).stem().wstring();
#else
    const std::wstring expanded = Str::ExpandEnv(path);
    if (expanded.empty()) return {};

    std::wstring key = expanded;
    CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    {
        std::lock_guard<std::mutex> lk(g_nameCacheMutex);
        auto it = g_friendlyNameCache.find(key);
        if (it != g_friendlyNameCache.end()) return it->second;
    }

    std::wstring result;
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(expanded.c_str(), 0, &sfi, sizeof(sfi), SHGFI_DISPLAYNAME) &&
        sfi.szDisplayName[0] != L'\0') {
        result = sfi.szDisplayName;
        if (result.size() > 4 && _wcsicmp(result.c_str() + result.size() - 4, L".exe") == 0) {
            result.resize(result.size() - 4);
        } else if (result.size() > 4 && _wcsicmp(result.c_str() + result.size() - 4, L".lnk") == 0) {
            result.resize(result.size() - 4);
        }
    } else {
        const std::filesystem::path p(expanded);
        result = p.stem().wstring();
    }

    {
        std::lock_guard<std::mutex> lk(g_nameCacheMutex);
        g_friendlyNameCache[key] = result;
    }
    return result;
#endif
}

ResolvedAppIdentity AppResolver::ResolveConfigTarget(const std::wstring& target,
                                                     const std::wstring& fallbackName) {
    ResolvedAppIdentity id;
    const std::wstring expanded = Str::ExpandEnv(target);
    id.targetPath = expanded;
    id.displayName = fallbackName.empty() ? FriendlyNameForPath(expanded) : fallbackName;

    if (_wcsnicmp(expanded.c_str(), L"ms-settings:", 12) == 0) {
        id.aumidLower = L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
        id.exeNameLower = L"systemsettings.exe";
        id.canonicalKey = L"windows_settings";
        return id;
    }
    if (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        const std::wstring rawAumid = expanded.substr(17);
        id.aumidLower = NormalizeLower(rawAumid);
        std::wstring resolvedExe;
        std::wstring resolvedArgs;
        ResolveAppsFolderLaunchInfo(rawAumid, resolvedExe, resolvedArgs);
        id.hasEntryArguments = !resolvedArgs.empty();
        if (!resolvedExe.empty()) {
            id.exePathLower = NormalizeLower(resolvedExe);
            id.exeNameLower = FileNameLower(id.exePathLower);
        } else if (id.aumidLower.size() > 4 &&
                   id.aumidLower.compare(id.aumidLower.size() - 4, 4, L".exe") == 0) {
            id.exeNameLower = FileNameLower(id.aumidLower);
        }
        // Edge/Chrome 独立网页应用（PWA）绝不能继承主浏览器或同名桌面软件（如 BiliBiliPC/DeepSeek）的 canonicalKey！
        if (IsBrowserPwaAumid(id.aumidLower, id.exeNameLower) || IsBrowserProxyExe(id.exeNameLower)) {
            id.canonicalKey.clear();
        } else {
            // 优先从权威 target/AUMID/exePath 推导 canonicalKey，避免用户自定义改名（如将 Codex 命名为 ChatGPT）反向破坏身份匹配！
            id.canonicalKey = CanonicalAppKey(id.aumidLower);
            if (id.canonicalKey.empty() && !id.exePathLower.empty()) {
                id.canonicalKey = CanonicalAppKey(id.exePathLower);
            }
            if (id.canonicalKey.empty()) {
                id.canonicalKey = CanonicalAppKey(id.displayName);
            }
        }
        return id;
    }

    std::wstring effectivePath = expanded;
    if (expanded.size() > 4 && _wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") == 0) {
        winrt::com_ptr<IShellLinkW> link;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(link.put()))) &&
            link) {
            auto persist = link.try_as<IPersistFile>();
            if (persist && SUCCEEDED(persist->Load(expanded.c_str(), STGM_READ))) {
                wchar_t args[256]{};
                // An unreadable arguments field is not proof of a generic shortcut. Preserve
                // the original entry rather than stealing a different profile of the same executable.
                id.hasEntryArguments = FAILED(link->GetArguments(args, ARRAYSIZE(args))) || args[0];
                wchar_t resolved[MAX_PATH * 2]{};
                if (SUCCEEDED(link->GetPath(resolved, ARRAYSIZE(resolved), nullptr, SLGP_RAWPATH)) &&
                    resolved[0] != L'\0') {
                    effectivePath = Str::ExpandEnv(resolved);
                    id.targetPath = effectivePath;
                }
                if (auto ps = link.try_as<IPropertyStore>()) {
                    static constexpr PROPERTYKEY kPkeyAumid = {
                        {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(ps->GetValue(kPkeyAumid, &pv))) {
                        if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0]) {
                            id.aumidLower = NormalizeLower(pv.pwszVal);
                        }
                        PropVariantClear(&pv);
                    }
                }
            }
        }
    }

    std::wstring aumid, realExe;
    if (ResolveAppExecAlias(effectivePath, aumid, realExe)) {
        if (!aumid.empty()) id.aumidLower = NormalizeLower(aumid);
        if (!realExe.empty()) {
            id.targetPath = realExe;
            id.exePathLower = NormalizeLower(realExe);
            id.exeNameLower = FileNameLower(id.exePathLower);
        }
        if (!id.aumidLower.empty()) id.canonicalKey = CanonicalAppKey(id.aumidLower);
        if (id.canonicalKey.empty() && !id.exePathLower.empty()) id.canonicalKey = CanonicalAppKey(id.exePathLower);
        if (id.canonicalKey.empty()) id.canonicalKey = CanonicalAppKey(id.displayName);
        return id;
    }

    const std::wstring lower = NormalizeLower(effectivePath);
    if (lower.size() >= 4 && lower.compare(lower.size() - 4, 4, L".exe") == 0) {
        id.exePathLower = lower;
        id.exeNameLower = FileNameLower(lower);
        if (IsBrowserProxyExe(id.exeNameLower) || IsBrowserPwaAumid(id.aumidLower, id.exeNameLower)) {
            id.canonicalKey.clear();
        } else {
            id.canonicalKey = CanonicalAppKey(lower);
            if (id.canonicalKey.empty() && !id.aumidLower.empty()) id.canonicalKey = CanonicalAppKey(id.aumidLower);
            if (id.canonicalKey.empty()) id.canonicalKey = CanonicalAppKey(id.displayName);
        }
    } else {
        id.canonicalKey = CanonicalAppKey(expanded);
        if (id.canonicalKey.empty()) id.canonicalKey = CanonicalAppKey(id.displayName);
    }
    return id;
}

static bool IsGenericHostExeName(const std::wstring& exeNameLower) {
    return exeNameLower == L"javaw.exe" || exeNameLower == L"java.exe" ||
           exeNameLower == L"pythonw.exe" || exeNameLower == L"python.exe" ||
           exeNameLower == L"node.exe" || exeNameLower == L"dotnet.exe" ||
           exeNameLower == L"cmd.exe" || exeNameLower == L"powershell.exe" ||
           exeNameLower == L"pwsh.exe" || exeNameLower == L"wscript.exe" ||
           exeNameLower == L"cscript.exe" || exeNameLower == L"electron.exe" ||
           exeNameLower == L"launcher.exe" || exeNameLower == L"app.exe" ||
           exeNameLower == L"client.exe" || exeNameLower == L"update.exe" ||
           exeNameLower == L"main.exe" || exeNameLower == L"nw.exe" ||
           exeNameLower == L"runtimebroker.exe" ||
           exeNameLower == L"msedge_proxy.exe" || exeNameLower == L"chrome_proxy.exe" ||
           exeNameLower == L"brave_proxy.exe" || exeNameLower == L"vivaldi_proxy.exe";
}

bool AppResolver::IsBrowserPwaAumid(const std::wstring& aumidRaw, const std::wstring& exeNameRaw) {
    const std::wstring exeNameLower = FileNameLower(NormalizeLower(exeNameRaw));
    if (aumidRaw.empty()) {
        return IsBrowserProxyExe(exeNameLower);
    }
    const std::wstring aumidLower = NormalizeLower(aumidRaw);
    // 明确 PWA 标志（Edge / Chrome / Brave / Vivaldi 网页应用均带 _crx_ / proxy / webapp / pwa: 标识）
    if (aumidLower.find(L"_crx_") != std::wstring::npos ||
        aumidLower.find(L"chrome_proxy") != std::wstring::npos ||
        aumidLower.find(L"msedge_proxy") != std::wstring::npos ||
        aumidLower.find(L"brave_proxy") != std::wstring::npos ||
        aumidLower.find(L"vivaldi_proxy") != std::wstring::npos ||
        aumidLower.find(L"msedge.webapp") != std::wstring::npos ||
        aumidLower.find(L"chrome.webapp") != std::wstring::npos ||
        aumidLower.rfind(L"pwa:", 0) == 0 ||
        IsBrowserProxyExe(exeNameLower)) {
        return true;
    }
    const bool isEdgeExe = exeNameLower.empty() || exeNameLower == L"msedge.exe" || exeNameLower == L"msedge_proxy.exe";
    const bool isChromeExe =
        exeNameLower.empty() || exeNameLower == L"chrome.exe" || exeNameLower == L"chrome_proxy.exe";
    if (isEdgeExe) {
        if (aumidLower == L"msedge" || aumidLower == L"msedgebeta" || aumidLower == L"msedgedev" ||
            aumidLower == L"msedgecanary" || aumidLower.rfind(L"msedge.userdata.", 0) == 0 ||
            aumidLower.rfind(L"msedgebeta.userdata.", 0) == 0 ||
            aumidLower.rfind(L"msedgedev.userdata.", 0) == 0 ||
            aumidLower.rfind(L"microsoft.microsoftedge", 0) == 0) {
            return false;
        }
    }
    if (isChromeExe) {
        if (aumidLower == L"chrome" || aumidLower == L"chromebeta" || aumidLower == L"chromedev" ||
            aumidLower.rfind(L"chrome.", 0) == 0 || aumidLower.rfind(L"google.chrome", 0) == 0 ||
            aumidLower.rfind(L"chromium", 0) == 0) {
            return false;
        }
    }
    // 对 Edge 宿主/代理进程：所有常规浏览器及多 Profile 窗口的 AUMID 均以 msedge* / microsoft.microsoftedge* 开头；
    // 其余自定义非空 AUMID（如站点哈希 www.example.com-34f8c2a1 或 !App WebApp）均为独立安装的 Edge 应用（PWA）！
    if (exeNameLower == L"msedge.exe" || exeNameLower == L"msedge_proxy.exe") {
        if (aumidLower.rfind(L"msedge", 0) != 0 && aumidLower.rfind(L"microsoft.microsoftedge", 0) != 0) {
            return true;
        }
    }
    // 对 Chrome/Brave/Vivaldi 宿主或代理进程下带有包感叹号 '!' 的独立 WebApp 判为 PWA，
    // 绝不将普通 Chrome 配置文件/哈希 AUMID (Chrome.XXXX) 误判为 PWA 导致丢失运行点！
    const bool isAnyBrowserOrProxy =
        (exeNameLower == L"msedge.exe" || exeNameLower == L"msedge_proxy.exe" ||
         exeNameLower == L"chrome.exe" || exeNameLower == L"chrome_proxy.exe" ||
         exeNameLower == L"brave.exe" || exeNameLower == L"brave_proxy.exe" ||
         exeNameLower == L"vivaldi.exe" || exeNameLower == L"vivaldi_proxy.exe");
    if (aumidLower.find(L'!') != std::wstring::npos &&
        aumidLower.find(L"microsoft.microsoftedge") == std::wstring::npos) {
        return isAnyBrowserOrProxy;
    }
    return false;
}

// These desktop programs sometimes have a generic filename. Only an exact
// absolute image can identify them, never just the leaf name or the pin's label.
static bool IsPathBoundProgram(const std::wstring& name) {
    return name == L"app.exe" || name == L"client.exe" || name == L"launcher.exe" || name == L"main.exe";
}

bool AppResolver::UseDesktopPath(const std::wstring& exeLower, const std::wstring& aumidLower) {
    const auto name = FileNameLower(exeLower);
    return exeLower.size() > 4 && exeLower.compare(exeLower.size() - 4, 4, L".exe") == 0 &&
           aumidLower.find(L'!') == std::wstring::npos &&
           exeLower.find(L"\\windowsapps\\") == std::wstring::npos &&
           (!IsGenericHostExeName(name) || (aumidLower.empty() && IsPathBoundProgram(name))) &&
           name != L"applicationframehost.exe" &&
           std::filesystem::path(exeLower).is_absolute();
}

bool AppResolver::DifferentInstallations(const std::wstring& left, const std::wstring& right) {
    if (left.empty() || right.empty() || left == right) return false;
    const auto a = FileNameLower(left);
    if (a.empty() || a != FileNameLower(right)) return false;
    auto normalize = [](const std::wstring& path) {
        auto s = NormalizeLower(path);
        std::replace(s.begin(), s.end(), L'/', L'\\');
        if (s.rfind(L"\\\\?\\unc\\", 0) == 0) s = L"\\\\" + s.substr(8);
        else if (s.rfind(L"\\\\?\\", 0) == 0) s.erase(0, 4);
        return std::filesystem::path(s).lexically_normal();
    };
    const auto l = normalize(left), r = normalize(right);
    if (l == r || !l.is_absolute() || !r.is_absolute() || l.extension() != L".exe") return false;
    if (l.native().find(L"\\windowsapps\\") != std::wstring::npos &&
        r.native().find(L"\\windowsapps\\") != std::wstring::npos) return false;
    // 已知外层启动器与内层客户程序，仅在同一安装根目录内放行。
    const auto child = (a == L"doubao.exe" || a == L"doubaowork.exe") ? L"app" :
                       (a == L"windhawk.exe" ? L"ui" : L"");
    if (*child && (l.parent_path() / child == r.parent_path() ||
                   r.parent_path() / child == l.parent_path())) return false;
    return true;
}

static bool ConflictsWithPin(const ResolvedAppIdentity& pinned, const std::wstring& candidate) {
    // AppsFolder 的 exe 是查询得到的提示值，可能随客户端升级变化。
    return _wcsnicmp(pinned.targetPath.c_str(), L"shell:AppsFolder\\", 17) != 0 &&
           AppResolver::DifferentInstallations(pinned.exePathLower, candidate);
}

bool AppResolver::Matches(const ResolvedAppIdentity& pinned, const std::wstring& winExeRaw,
                          const std::wstring& winAumidRaw, const std::wstring& winDisplayName) {
    const std::wstring winExeLower = NormalizeLower(winExeRaw);
    const std::wstring winAumidLower = NormalizeLower(winAumidRaw);
    const std::wstring winFileName = FileNameLower(winExeLower);

    const bool pinnedIsBrowserFamily =
        (pinned.exeNameLower == L"chrome.exe" || pinned.exeNameLower == L"msedge.exe" ||
         pinned.canonicalKey == L"chrome" || pinned.canonicalKey == L"msedge" ||
         IsBrowserProxyExe(pinned.exeNameLower) || IsBrowserPwaAumid(pinned.aumidLower, pinned.exeNameLower));
    const bool winIsBrowserFamily =
        (winFileName == L"chrome.exe" || winFileName == L"msedge.exe" ||
         IsBrowserProxyExe(winFileName) || IsBrowserPwaAumid(winAumidLower, winFileName));
    const bool isBrowser = pinnedIsBrowserFamily || winIsBrowserFamily;

    const bool pinnedIsPwa =
        IsBrowserProxyExe(pinned.exeNameLower) || IsBrowserPwaAumid(pinned.aumidLower, pinned.exeNameLower);
    const bool winIsPwa =
        IsBrowserProxyExe(winFileName) || IsBrowserPwaAumid(winAumidLower, winFileName);
    // 铁律防线：浏览器独立 PWA 只能与完全同一 PWA 匹配，严禁与主浏览器、其他 PWA 或同名原生客户端交叉误合并！
    if (pinnedIsPwa || winIsPwa) {
        if (pinnedIsPwa != winIsPwa) return false;
        if (!pinned.aumidLower.empty() && !winAumidLower.empty()) {
            return pinned.aumidLower == winAumidLower;
        }
        return false;
    }

    if (ConflictsWithPin(pinned, winExeLower)) return false;

    // Package!Entry is stronger than a family alias or shared executable. A
    // single package can publish multiple launch targets (e.g. Mail/Calendar).
    if (pinned.aumidLower.find(L'!') != std::wstring::npos &&
        winAumidLower.find(L'!') != std::wstring::npos) {
        return pinned.aumidLower == winAumidLower;
    }

    // 精确完整 AUMID 优先命中（例如用户手动改了固定图标名称，但底层 AUMID 100% 一致时绝不产生重复运行图标）
    if (!pinned.aumidLower.empty() && !winAumidLower.empty() && pinned.aumidLower == winAumidLower) {
        return true;
    }

    // 强互斥防线（Item 15）：若双方都有明确的规范别名键且互不相同（如 qqmusic vs qq），严禁跨应用误合并！
    const std::wstring winCanon =
        !winExeLower.empty() ? CanonicalAppKey(winExeLower)
                             : (!winAumidLower.empty() ? CanonicalAppKey(winAumidLower)
                                                       : CanonicalAppKey(winDisplayName));
    if (!pinned.canonicalKey.empty() && !winCanon.empty() && pinned.canonicalKey != winCanon) {
        return false;
    }

    // 若运行窗口自带独立 AUMID：对非 PWA 常规浏览器多 Profile 窗口（如 msedge vs msedge.userdata.profile1）放行后续 exe/canonical 匹配
    if (!pinned.aumidLower.empty() && !winAumidLower.empty()) {
        if (pinned.aumidLower == winAumidLower) return true;
        const size_t pBang = pinned.aumidLower.find(L'!');
        const size_t wBang = winAumidLower.find(L'!');
        if (pBang == std::wstring::npos && wBang != std::wstring::npos &&
            winAumidLower.compare(0, wBang, pinned.aumidLower) == 0) {
            return true;
        }
        if (!(isBrowser && !pinnedIsPwa && !winIsPwa)) {
            // 若两者均为具体 exe 路径且 canonicalKey 一致（如 shell:AppsFolder\...\msedge 与真实路径），继续校验 exe
            if (pinned.canonicalKey.empty() || winCanon.empty() || pinned.canonicalKey != winCanon) {
                return false;
            }
        }
    }
    if (!pinned.exePathLower.empty() && !winExeLower.empty() &&
        !IsGenericHostExeName(pinned.exeNameLower)) {
        if (pinned.exePathLower == winExeLower) {
            return true;
        }
    }
    if (!pinned.exeNameLower.empty() && !winExeLower.empty() &&
        !IsGenericHostExeName(pinned.exeNameLower)) {
        if (pinned.exeNameLower == winFileName) {
            return true;
        }
    }
    if (!pinned.canonicalKey.empty()) {
        if (!winExeLower.empty() && CanonicalAppKey(winExeLower) == pinned.canonicalKey) return true;
        if (!winAumidLower.empty() && CanonicalAppKey(winAumidLower) == pinned.canonicalKey) return true;
        // A document title must not override an unrelated executable.
        if (winExeLower.empty() && winAumidLower.empty() && !winDisplayName.empty() &&
            CanonicalAppKey(winDisplayName) == pinned.canonicalKey) return true;
    }
    if (pinned.exePathLower.empty() && pinned.aumidLower.empty() &&
        !pinned.displayName.empty() && !winDisplayName.empty() &&
        _wcsicmp(pinned.displayName.c_str(), winDisplayName.c_str()) == 0) {
        return true;
    }
    return false;
}

bool AppResolver::MatchesActivationTarget(const ResolvedAppIdentity& pinned, const std::wstring& winExe,
                                          const std::wstring& winAumid) {
    if (winExe.empty() && winAumid.empty()) return false;
    if (IsPathBoundProgram(pinned.exeNameLower) && pinned.aumidLower.empty()) {
        // Do not recognize a script, package or profile by its host process.
        return !pinned.hasEntryArguments && winAumid.find(L'!') == std::wstring::npos &&
               !IsBrowserPwaAumid(winAumid, winExe) &&
               activation_tray::CompatibleImage(pinned.exePathLower, winExe);
    }
    if (!Matches(pinned, winExe, winAumid)) return false;
    // Keep the broader grouping rules (including legacy Weixin / WeChat
    // names) for display. An explicit desktop executable has stronger
    // evidence than an alias, even when a custom label is e.g. "QQ".
    // If an original shortcut could not be resolved, its label must not
    // authorize an unrelated window. An exact registered entry still can.
    if (!pinned.targetPath.empty() && pinned.exePathLower.empty())
        return !pinned.aumidLower.empty() && pinned.aumidLower == NormalizeLower(winAumid);
    if (!UseDesktopPath(pinned.exePathLower, pinned.aumidLower)) {
        // Grouping by label is still useful for display, but not proof of a
        // package, interpreter, relative-path target or registered entry.
        if (!pinned.aumidLower.empty() && pinned.aumidLower == NormalizeLower(winAumid)) return true;
        return !IsGenericHostExeName(pinned.exeNameLower) &&
               pinned.aumidLower.find(L'!') == std::wstring::npos &&
               activation_tray::CompatibleImage(pinned.exePathLower, winExe);
    }
    if (activation_tray::CompatibleImage(pinned.exePathLower, winExe)) return true;
    const auto image = NormalizeLower(winExe);
    const auto name = FileNameLower(image);
    if (activation_tray::IsChatImage(pinned.exeNameLower) || activation_tray::IsChatImage(name))
        return false;
    // Permit the actual registered target (including a PWA's host) when
    // the desktop exe supplied by AppsFolder has changed after an update.
    if (!pinned.aumidLower.empty() && pinned.aumidLower == NormalizeLower(winAumid) &&
        (IsBrowserProxyExe(pinned.exeNameLower) ||
         IsBrowserPwaAumid(pinned.aumidLower, pinned.exeNameLower) ||
         _wcsnicmp(pinned.targetPath.c_str(), L"shell:AppsFolder\\", 17) == 0)) return true;
    if (!std::filesystem::path(image).is_absolute() || pinned.exeNameLower == name ||
        activation_tray::ImageFamily(pinned.exeNameLower) || activation_tray::ImageFamily(name)) return false;
    // Legacy desktop aliases only when both executables, not a label or
    // arbitrary shortcut name, belong to that known family.
    const auto family = CanonicalAppKey(pinned.exePathLower);
    return !family.empty() && family == CanonicalAppKey(image);
}

bool AppResolver::MatchesTrayApp(const ResolvedAppIdentity& pinned, const std::wstring& trayExePath,
                                 const std::wstring& trayAppName, const std::wstring& trayPinKey) {
    if (IsBrowserProxyExe(pinned.exeNameLower) || IsBrowserPwaAumid(pinned.aumidLower, pinned.exeNameLower)) {
        return false;
    }
    const std::wstring trayExeLower = NormalizeLower(trayExePath);
    if (ConflictsWithPin(pinned, trayExeLower)) return false;
    const std::wstring trayKeyLower = NormalizeLower(trayPinKey);
    if (!pinned.targetPath.empty() && pinned.exePathLower.empty())
        return !pinned.aumidLower.empty() && pinned.aumidLower == trayKeyLower;
    const std::wstring trayCanon =
        !trayExeLower.empty() ? CanonicalAppKey(trayExeLower)
                              : (!trayKeyLower.empty() ? CanonicalAppKey(trayKeyLower)
                                                       : CanonicalAppKey(trayAppName));
    if (!pinned.canonicalKey.empty() && !trayCanon.empty() && pinned.canonicalKey != trayCanon) {
        return false;
    }
    if (!trayExeLower.empty() && MatchesActivationTarget(pinned, trayExeLower, L"")) {
        return true;
    }
    // Matching families already matched above. A stale tray name or pin key
    // cannot substitute a different program when both paths are available.
    if (!trayExeLower.empty() && !pinned.exePathLower.empty()) return false;
    if (!trayKeyLower.empty()) {
        // 仅允许精确键相等或带多开实例后缀 (#hwnd) 前缀相等，严禁任意子串 find（根治 "qq" 误命中 "qqmusic"！）
        std::wstring basePinKey = trayKeyLower;
        if (const size_t hashPos = basePinKey.find(L'#'); hashPos != std::wstring::npos) {
            basePinKey.resize(hashPos);
        }
        if (!pinned.canonicalKey.empty() && basePinKey == pinned.canonicalKey) return true;
        if (!pinned.exeNameLower.empty() && !IsGenericHostExeName(pinned.exeNameLower) &&
            StemLower(pinned.exeNameLower) == basePinKey) {
            return true;
        }
        if (!pinned.aumidLower.empty() && pinned.aumidLower == basePinKey) return true;
    }
    if (!pinned.displayName.empty() && !trayAppName.empty() &&
        _wcsicmp(pinned.displayName.c_str(), trayAppName.c_str()) == 0) {
        return true;
    }
    return false;
}

bool AppResolver::MatchesNotificationApp(const ResolvedAppIdentity& pinned,
                                         const std::wstring& notifAppName,
                                         const std::wstring& notifAppId) {
    const std::wstring idLower = NormalizeLower(notifAppId);
    if (ConflictsWithPin(pinned, idLower)) return false;
    const std::wstring notifCanon =
        !idLower.empty() ? CanonicalAppKey(idLower) : CanonicalAppKey(notifAppName);
    if (!pinned.canonicalKey.empty() && !notifCanon.empty() && pinned.canonicalKey != notifCanon) {
        return false;
    }
    if (!idLower.empty()) {
        if (Matches(pinned, idLower, idLower, notifAppName)) return true;
        std::wstring baseId = idLower;
        if (const size_t hashPos = baseId.find(L'#'); hashPos != std::wstring::npos) {
            baseId.resize(hashPos);
        }
        if (!pinned.canonicalKey.empty() && baseId == pinned.canonicalKey) return true;
        if (!pinned.aumidLower.empty()) {
            if (pinned.aumidLower == baseId) return true;
            const size_t pBang = pinned.aumidLower.find(L'!');
            const size_t nBang = baseId.find(L'!');
            const std::wstring pFam = (pBang == std::wstring::npos) ? pinned.aumidLower : pinned.aumidLower.substr(0, pBang);
            const std::wstring nFam = (nBang == std::wstring::npos) ? baseId : baseId.substr(0, nBang);
            if (!pFam.empty() && pFam == nFam) return true;
        }
        if (!pinned.exeNameLower.empty() && !IsGenericHostExeName(pinned.exeNameLower)) {
            const std::wstring stem = StemLower(pinned.exeNameLower);
            if (!stem.empty() && (baseId == stem || StemLower(baseId) == stem)) return true;
        }
    }
    if (!notifAppName.empty()) {
        if (!pinned.displayName.empty() &&
            _wcsicmp(pinned.displayName.c_str(), notifAppName.c_str()) == 0) {
            return true;
        }
        if (!pinned.canonicalKey.empty() && CanonicalAppKey(notifAppName) == pinned.canonicalKey) {
            return true;
        }
        const std::wstring nLower = NormalizeLower(notifAppName);
        if (!pinned.exeNameLower.empty() && StemLower(pinned.exeNameLower) == nLower) {
            return true;
        }
    }
    return false;
}
