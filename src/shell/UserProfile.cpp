#include "pch.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/UserProfile.h"

namespace {

std::wstring QueryCurrentUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !token) return {};

    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> buf(needed);
    std::wstring sidStr;
    if (needed > 0 && GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR raw = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &raw) && raw) {
            sidStr = raw;
            LocalFree(raw);
        }
    }
    CloseHandle(token);
    return sidStr;
}

std::wstring ReadRegPath(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD cb = sizeof(buf);
    if (RegGetValueW(root, subKey.c_str(), valueName, RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS) {
        return std::wstring(buf);
    }
    return {};
}

std::wstring FindUserAvatarPath(const std::wstring& sid) {
    if (!sid.empty()) {
        const std::wstring key =
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;
        // 优先选择清晰度适中且解码快的 192/240/96/448/64/48px 头像
        static const wchar_t* kNames[] = {L"Image192", L"Image240", L"Image208", L"Image96",
                                          L"Image448", L"Image64",  L"Image48",  L"Image32"};
        for (const wchar_t* val : kNames) {
            const std::wstring p = ReadRegPath(HKEY_LOCAL_MACHINE, key, val);
            if (!p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return p;
            }
        }
    }

    // 回退尝试 Shell32 导出序号 261 (SHGetUserPicturePath)
    if (HMODULE shell32 = GetModuleHandleW(L"shell32.dll")) {
        using FnGetUserPic = HRESULT(WINAPI*)(LPCWSTR, DWORD, LPWSTR, ULONG);
        if (auto fn = reinterpret_cast<FnGetUserPic>(GetProcAddress(shell32, MAKEINTRESOURCEA(261)))) {
            wchar_t pathBuf[MAX_PATH * 2]{};
            if (SUCCEEDED(fn(nullptr, 0x80000000u, pathBuf, ARRAYSIZE(pathBuf))) && pathBuf[0] != L'\0' &&
                GetFileAttributesW(pathBuf) != INVALID_FILE_ATTRIBUTES) {
                return pathBuf;
            }
        }
    }

    // 兜底检查系统默认账户头像目录
    const std::wstring progData = Str::ExpandEnv(L"%ProgramData%\\Microsoft\\User Account Pictures");
    for (const wchar_t* f : {L"\\user-192.png", L"\\user.png", L"\\user-48.png"}) {
        const std::wstring p = progData + f;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

}  // namespace

UserAccountProfile UserProfile::LoadCurrentUser() {
    UserAccountProfile profile;

    wchar_t nameBuf[128]{};
    DWORD nameLen = ARRAYSIZE(nameBuf);
    if (GetUserNameW(nameBuf, &nameLen) && nameBuf[0] != L'\0') {
        profile.displayName = nameBuf;
        // 若为内置 Administrator 账户，简洁显示为 Admin（与菜单栏紧凑比例契合）
        if (_wcsicmp(profile.displayName.c_str(), L"Administrator") == 0) {
            profile.displayName = L"Admin";
        }
    }

    const std::wstring sid = QueryCurrentUserSidString();
    profile.avatarPath = FindUserAvatarPath(sid);
    if (!profile.avatarPath.empty()) {
        profile.avatarBitmap = IconExtractor::ExtractFileImage(profile.avatarPath, 192);
        LOG(L"UserProfile: loaded avatar (%dx%d)", profile.avatarBitmap.width, profile.avatarBitmap.height);
    }
    return profile;
}
