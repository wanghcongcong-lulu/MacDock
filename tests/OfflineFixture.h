#pragma once

#ifndef MACDOCK_INTERNAL_VERIFY
#error Only isolated diagnostics may use the temporary profile.
#endif

#include <array>
#include <filesystem>
#include <string>
#include <windows.h>

// Shared with both offline clients. No fallback path and no creation of
// untrusted directories: the local launcher prepares a new tree for each run.
namespace offline_fixture {
inline bool Valid(const std::wstring& tag) noexcept try {
    namespace fs=std::filesystem;
    std::error_code ec;
    const auto cwd=fs::current_path(ec);
    if (ec || !cwd.is_absolute() || cwd.filename()!=tag || fs::canonical(cwd,ec)!=cwd || ec)
        return false;
    const auto folder=[](const fs::path& p) {
        const DWORD attrs=GetFileAttributesW(p.c_str());
        return attrs!=INVALID_FILE_ATTRIBUTES && (attrs&FILE_ATTRIBUTE_DIRECTORY) &&
               !(attrs&FILE_ATTRIBUTE_REPARSE_POINT);
    };
    if (!folder(cwd)) return false;
    for (const auto& part:{L"data",L"tmp",L"home",L"cache",L"profile",L"profile\\Roaming",L"profile\\Local"}) {
        auto p=cwd/part;
        if (!folder(p) || fs::canonical(p,ec)!=p || ec) return false;
    }
    const auto same=[&](const wchar_t* variable,const wchar_t* leaf) {
        std::array<wchar_t,32768> buf{};
        DWORD n=GetEnvironmentVariableW(variable,buf.data(),static_cast<DWORD>(buf.size()));
        return n && n<buf.size() && fs::path(buf.data())==cwd/leaf;
    };
    return same(L"MACDOCK_DATA_DIR",L"data") &&
           same(L"TMP",L"tmp") && same(L"TEMP",L"tmp") && same(L"TMPDIR",L"tmp") &&
           same(L"USERPROFILE",L"profile") && same(L"APPDATA",L"profile\\Roaming") &&
           same(L"LOCALAPPDATA",L"profile\\Local") && same(L"HOME",L"home") &&
           same(L"XDG_CACHE_HOME",L"cache") &&
           fs::is_empty(cwd/L"data",ec) && !ec;
} catch (...) {
    return false; // Failure to establish the isolated tree is a hard refusal.
}
} // namespace offline_fixture
