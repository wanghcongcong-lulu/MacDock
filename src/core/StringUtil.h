#pragma once

#include <climits>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Str {

inline std::wstring FromUtf8(std::string_view s) {
    if (s.empty() || s.size() > static_cast<size_t>(INT_MAX)) return {};
    const int srcLen = static_cast<int>(s.size());
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), srcLen, nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, 0, s.data(), srcLen, out.data(), len);
    if (written <= 0) return {};
    out.resize(static_cast<size_t>(written));
    return out;
}

inline std::string ToUtf8(std::wstring_view s) {
    if (s.empty() || s.size() > static_cast<size_t>(INT_MAX)) return {};
    const int srcLen = static_cast<int>(s.size());
    const int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), srcLen, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, s.data(), srcLen, out.data(), len, nullptr, nullptr);
    if (written <= 0) return {};
    out.resize(static_cast<size_t>(written));
    return out;
}

inline std::wstring ExpandEnv(const std::wstring& s) {
    if (s.find(L'%') == std::wstring::npos) return s;
    const DWORD len = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
    if (len == 0) return s;
    std::wstring out(len, L'\0');
    DWORD written = ExpandEnvironmentStringsW(s.c_str(), out.data(), len);
    if (written == 0) return s;
    if (written > len) {
        out.resize(written);
        written = ExpandEnvironmentStringsW(s.c_str(), out.data(), written);
        if (written == 0 || written > out.size()) return s;
    }
    out.resize(written);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

inline std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &raw)) && raw) out = raw;
    CoTaskMemFree(raw);
    return out;
}

inline std::wstring EnvVar(const wchar_t* name) {
    if (!name || !*name) return {};
    const DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len == 0) return {};
    std::wstring out(len, L'\0');
    DWORD written = GetEnvironmentVariableW(name, out.data(), len);
    if (written == 0) return {};
    if (written >= len) {
        out.resize(written);
        written = GetEnvironmentVariableW(name, out.data(), written);
        if (written == 0 || written >= out.size()) return {};
    }
    out.resize(written);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

inline std::wstring RoamingDataDir() {
    if (auto overrideDir = EnvVar(L"MACDOCK_DATA_DIR"); !overrideDir.empty()) return overrideDir;
    return KnownFolder(FOLDERID_RoamingAppData) + L"\\MacDock";
}

inline std::wstring LocalDataDir() {
    if (auto overrideDir = EnvVar(L"MACDOCK_DATA_DIR"); !overrideDir.empty()) return overrideDir;
    return KnownFolder(FOLDERID_LocalAppData) + L"\\MacDock";
}

// "C:\dir\app.exe" -> "C:\dir"；非文件系统路径（如 shell:AppsFolder\...）返回空。
inline std::wstring ParentDirectory(const std::wstring& path) {
    const bool isFsPath = (path.size() > 2 && path[1] == L':') || path.rfind(L"\\\\", 0) == 0;
    if (!isFsPath) return {};
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring{} : path.substr(0, pos);
}

inline std::wstring Trim(std::wstring_view s) {
    const size_t first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos) return {};
    const size_t last = s.find_last_not_of(L" \t\r\n");
    return std::wstring(s.substr(first, last - first + 1));
}

inline std::wstring ToLower(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else {
            ch = static_cast<wchar_t>(towlower(ch));
        }
    }
    return out;
}

// 读取安装向导写入注册表的真实安装根目录（例如 D:\MacDock），即使单文件 MacDock.exe 被拷到桌面运行也能找回内置资源！
inline std::wstring InstalledAppDir() {
    auto queryHive = [](HKEY hive) -> std::wstring {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD cb = sizeof(buf);
        const LSTATUS st = RegGetValueW(
            hive, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MacDock", L"InstallLocation",
            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &cb);
        if (st != ERROR_SUCCESS || cb < sizeof(wchar_t)) {
            return {};
        }
        buf[ARRAYSIZE(buf) - 1] = L'\0';
        std::wstring out = Trim(buf);
        if (out.size() >= 2 && out.front() == L'"' && out.back() == L'"') {
            out = out.substr(1, out.size() - 2);
        }
        return out;
    };
    std::wstring dir = queryHive(HKEY_CURRENT_USER);
    if (!dir.empty()) return dir;
    return queryHive(HKEY_LOCAL_MACHINE);
}

// 统一查找随安装包/便携包分发的相对资源路径（如 L"wallpapers"、L"tools\\MirrorDock\\mirror_dock.exe"）
inline std::wstring ResolveBundledPath(std::wstring_view relSubPath) {
    const std::filesystem::path rel(relSubPath);
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // 临时目录中的测试只能使用本次源码的资源，不能命中本机其他版本的安装目录。
    const std::filesystem::path source(MACDOCK_TEST_SOURCE_ROOT);
    const std::filesystem::path roots[] = {source / L"res", source};
#else
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, ARRAYSIZE(exeBuf));
    const std::filesystem::path exeDir = std::filesystem::path(exeBuf).parent_path();

    std::vector<std::filesystem::path> roots = {
        exeDir,
        exeDir / L"res",
        exeDir.parent_path(),
        exeDir.parent_path() / L"res",
        exeDir.parent_path() / L"src_link",
        exeDir.parent_path() / L"src_link" / L"res",
        exeDir.parent_path().parent_path(),
        exeDir.parent_path().parent_path() / L"res",
    };

    if (const std::wstring regDir = InstalledAppDir(); !regDir.empty()) {
        roots.emplace_back(regDir);
    }
    if (const std::wstring localApp = KnownFolder(FOLDERID_LocalAppData); !localApp.empty()) {
        roots.push_back(std::filesystem::path(localApp) / L"Programs" / L"MacDock");
    }
    if (const std::wstring progFiles = KnownFolder(FOLDERID_ProgramFiles); !progFiles.empty()) {
        roots.push_back(std::filesystem::path(progFiles) / L"MacDock");
    }
    roots.emplace_back(L"D:\\MacDock");
    roots.emplace_back(L"C:\\MacDock");

#endif
    for (const auto& r : roots) {
        if (r.empty()) continue;
        std::error_code ec;
        const std::filesystem::path cand = r / rel;
        if (std::filesystem::exists(cand, ec)) {
            return cand.wstring();
        }
    }
    return {};
}

}  // namespace Str
