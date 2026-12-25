#pragma once

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>

#include "shell/TrayWakeLogic.h"

namespace activation_tray {
inline std::wstring Fold(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

// These are explicitly selected desktop starter programs, NOT a claim that the
// client executable itself is safe to run twice. Do not invent a nearby path.
inline const wchar_t* RelayRuntime(const std::wstring& name) {
    if (name == L"qqsclauncher.exe" || name == L"qqlauncher.exe") return L"qq.exe";
    if (name == L"timsclauncher.exe") return L"tim.exe";
    return nullptr;
}

inline bool IsChatImage(const std::wstring& name) {
    return RelayRuntime(name) || name == L"qq.exe" || name == L"qqnt.exe" || name == L"tim.exe" ||
           name == L"weixin.exe" || name == L"wechat.exe" || name == L"aliworkbench.exe" ||
           name == L"qianniu.exe" || name == L"aliim.exe" || name == L"telegram.exe" ||
           name == L"discord.exe";
}

inline int ImageFamily(const std::wstring& n) {
    if (n == L"qq.exe" || n == L"qqnt.exe" || n == L"qqsclauncher.exe" || n == L"qqlauncher.exe") return 1;
    if (n == L"tim.exe" || n == L"timsclauncher.exe") return 2;
    if (n == L"weixin.exe" || n == L"wechat.exe") return 3;
    if (n == L"steam.exe" || n == L"steamwebhelper.exe") return 4;
    if (n == L"douyin.exe" || n == L"douyin_tray.exe") return 5;
    if (n == L"aliworkbench.exe" || n == L"qianniu.exe" || n == L"aliim.exe") return 6;
    if (n == L"360tray.exe" || n == L"360safe.exe") return 7;
    if (n == L"360sdtray.exe" || n == L"360sd.exe") return 8;
    if (n == L"wps.exe" || n == L"ksolaunch.exe" || n == L"wpsoffice.exe" ||
        n == L"et.exe" || n == L"wpp.exe") return 9;
    if (tray_wake::IsPddMerchantExeName(n)) return 10;
    return 0;
}

inline bool IsPanelFamily(const std::wstring& name) {
    const auto family = ImageFamily(name);
    return family == 1 || family == 2 || family == 3;
}

// A detached conversation may outlive the original main panel. Without a
// panel, keep looking for the user's native tray callback rather than focusing it.
inline bool IsMainPanelTitle(const std::wstring& exeNameLower, const std::wstring& title) {
    switch (ImageFamily(exeNameLower)) {
        case 1: return title == L"QQ" || title == L"QQ登录";
        case 2: return title == L"TIM" || title == L"TIM登录";
        default: return true;
    }
}

inline bool CompatibleImage(const std::wstring& expected, const std::wstring& actual) {
    auto path = [](std::wstring s) {
        std::replace(s.begin(), s.end(), L'/', L'\\');
        if (s.starts_with(L"\\\\?\\unc\\")) s = L"\\\\" + s.substr(8);
        else if (s.starts_with(L"\\\\?\\")) s.erase(0, 4);
        return std::filesystem::path(s).lexically_normal();
    };
    const auto left = path(Fold(expected)), right = path(Fold(actual));
    if (!left.is_absolute() || !right.is_absolute()) return false;
    if (left == right) return true;

    // Only existing, explicit launch/runtime aliases can span subdirectories.
    // Merely sharing a filename, an install folder, or a tray label is not a proof.
    const auto dirA = left.parent_path(), dirB = right.parent_path();
    const auto a = left.filename().wstring(), b = right.filename().wstring();
    if (a == b) {
        const auto child = (a == L"doubao.exe" || a == L"doubaowork.exe") ? L"app" :
                           (a == L"windhawk.exe" ? L"ui" : L"");
        return *child && (dirA / child == dirB || dirB / child == dirA);
    }
    // A portable copy may be a subfolder of another installation.
    // Never bridge QQ/TIM or WeChat aliases across release directories.
    if (dirA != dirB && (IsPanelFamily(a) || IsPanelFamily(b))) return false;
    const auto under = [](const auto& ancestor, const auto& nested) {
        return ancestor != ancestor.root_path() &&
               nested.native().starts_with(ancestor.native() + L"\\");
    };
    if (dirA != dirB && !under(dirA, dirB) && !under(dirB, dirA)) return false;
    const int family = ImageFamily(a);
    return family != 0 && family == ImageFamily(b);
}

inline bool IsSecurityTrayLauncher(const std::wstring& exeLower) {
    return exeLower == L"qqpctray.exe" || exeLower == L"qqpcmgr.exe" ||
           exeLower == L"360tray.exe" || exeLower == L"360safe.exe" ||
           exeLower == L"360sdtray.exe" || exeLower == L"360sd.exe" ||
           exeLower == L"hipstray.exe" || exeLower == L"hipsmain.exe" ||
           exeLower == L"lenovopcmgr.exe" || exeLower == L"pcmgr.exe";
}

inline bool KnownSingleInstance(const std::wstring& exeLower) {
    // Verified single-instance desktop clients that route a second invocation
    // to their existing window via single-instance IPC (never multi-account chat
    // apps like weixin/qq/tim/telegram/discord or generic unknown names).
    if (exeLower == L"cloudmusic.exe" ||
        tray_wake::IsElectronSingleInstanceRelaunchPreferred(exeLower, L"") ||
        IsSecurityTrayLauncher(exeLower)) {
        return true;
    }
    static constexpr const wchar_t* kVerifiedSingleInstance[] = {
        L"douyin.exe",        L"douyin_tray.exe",   L"steam.exe",          L"steamwebhelper.exe",
        L"wps.exe",           L"ksolaunch.exe",     L"wpsoffice.exe",      L"baidunetdisk.exe",
        L"quark.exe",         L"quarkclouddrive.exe", L"thunder.exe",      L"qqmusic.exe",
        L"kugou.exe",         L"kugou7.exe",        L"kwmusic.exe",        L"kuwomusic.exe",
        L"sodamusic.exe",     L"qishui.exe",        L"spotify.exe",        L"yesplaymusic.exe",
        L"lx-music-desktop.exe", L"everything.exe", L"wallpaper64.exe",    L"wallpaper32.exe",
        L"cockpit-tools.exe", L"oink.exe",          L"workbuddy.exe",      L"antigravity.exe",
        L"bilibili.exe",      L"qqlive.exe",        L"qiyiclient.exe",     L"youkudesktop.exe",
        L"snipaste.exe",      L"pixpin.exe",        L"idm.exe",            L"idman.exe",
        L"potplayermini64.exe", L"potplayermini.exe", L"obs64.exe",        L"sunloginclient.exe",
        L"anydesk.exe",       L"parsec.exe",        L"apifox.exe",         L"postman.exe",
        L"notion.exe",        L"obsidian.exe",      L"typora.exe",         L"yuque.exe",
        L"xmind.exe",         L"jianyingpro.exe",   L"capcut.exe",
    };
    for (const wchar_t* name : kVerifiedSingleInstance) {
        if (exeLower == name) return true;
    }
    return false;
}

inline bool CanRelaunch(bool specificAccount, bool live, bool uncertain, bool knownSingleInstance) {
    return !specificAccount && !uncertain && (!live || knownSingleInstance);
}

inline int LabelScore(const std::wstring& label, const std::wstring& name, const std::wstring& tooltip) {
    if (label.empty()) return 0;
    if (!tooltip.empty() && _wcsicmp(label.c_str(), tooltip.c_str()) == 0) return 2;
    return !name.empty() && _wcsicmp(label.c_str(), name.c_str()) == 0 ? 1 : 0;
}

inline bool AllowedSurface(bool trayContainer, const std::wstring& automationId, const std::wstring& className) {
    const auto id = Fold(automationId);
    if (id.starts_with(L"appid:")) return false;
    if (trayContainer) return true;
    const auto cls = Fold(className);
    return id.starts_with(L"systemtrayicon") || id.starts_with(L"notifyicon") ||
           cls.find(L"notifyicon") != std::wstring::npos;
}

class Selection {
public:
    bool Consider(int score, bool sameElement) {
        if (score <= 0) return false;
        if (score > best_) {
            best_ = score;
            tied_ = false;
            return true;
        }
        if (score == best_ && !sameElement) tied_ = true;
        return false;
    }
    bool Unique() const { return best_ > 0 && !tied_; }

private:
    int best_ = 0;
    bool tied_ = false;
};
}  // namespace activation_tray
