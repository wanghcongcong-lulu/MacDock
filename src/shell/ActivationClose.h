#pragma once

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>

#include "shell/ActivationPolicy.h"

namespace activation_close {
struct Target {
    activation_policy::WindowKey window;
    std::wstring expectedImage;
};

inline std::filesystem::path ImagePath(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
        else ch = static_cast<wchar_t>(std::towlower(ch));
    }
    if (s.starts_with(L"\\\\?\\unc\\")) s = L"\\\\" + s.substr(8);
    else if (s.starts_with(L"\\\\?\\")) s.erase(0, 4);
    return std::filesystem::path(s).lexically_normal();
}

inline bool ExactImage(const std::wstring& expected, const std::wstring& actual) {
    const auto image = ImagePath(actual);
    return image.is_absolute() && image.extension() == L".exe" && image == ImagePath(expected);
}

enum class Action { Refuse, CloseWindowOnly, ExplicitForce };

inline Action Decide(const Target& target, activation_policy::WindowKey current,
                     const std::wstring& observedImage, const std::wstring& cls,
                     uint32_t selfPid, bool restricted) {
    if (!activation_policy::Same(target.window, current) || current.pid <= 4 ||
        current.pid == selfPid || restricted) return Action::Refuse;
    const auto name = ImagePath(observedImage).filename().wstring();
    // An app frame's image belongs to its host, not the content process. A file
    // manager's process may also own the desktop and the entire system tray.
    if ((name == L"explorer.exe" && (cls == L"CabinetWClass" || cls == L"ExploreWClass")) ||
        (name == L"applicationframehost.exe" && cls == L"ApplicationFrameWindow"))
        return Action::CloseWindowOnly;
    if (!ExactImage(target.expectedImage, observedImage)) return Action::Refuse;
    for (const auto* host : {L"explorer.exe", L"applicationframehost.exe", L"csrss.exe", L"dwm.exe",
            L"sihost.exe", L"macdock.exe", L"winlogon.exe", L"services.exe", L"lsass.exe",
            L"svchost.exe", L"startmenuexperiencehost.exe", L"shellexperiencehost.exe"}) {
        if (name == host) return Action::Refuse;
    }
    for (const auto* host : {L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"conhost.exe",
            L"python.exe", L"pythonw.exe", L"java.exe", L"javaw.exe", L"node.exe"}) {
        if (name == host) return Action::CloseWindowOnly;
    }
    return Action::ExplicitForce;
}
}  // namespace activation_close
