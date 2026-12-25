#pragma once

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>
#pragma comment(lib,"version.lib")

// This identity check prevents mistaking a similarly named note or directory
// for an installation. A version resource is not proof of a digital signature.
namespace install_root {
namespace fs=std::filesystem;
enum class Kind { Available, Existing, Occupied, Blocked };

inline bool Missing(DWORD error) {
    return error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND;
}
inline bool PlainChain(const fs::path& dir) {
    if (dir.empty() || !dir.is_absolute() || dir.root_name().wstring().size()!=2) return false;
    for (auto p=dir; !p.empty();) {
        const auto attrs=GetFileAttributesW(p.c_str());
        if (attrs==INVALID_FILE_ATTRIBUTES) {
            if (!Missing(GetLastError())) return false;
        } else if (!(attrs&FILE_ATTRIBUTE_DIRECTORY) || (attrs&FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        auto up=p.parent_path();
        if (up==p) return p==dir.root_path();
        p=std::move(up);
    }
    return false;
}
inline bool ProductFile(const fs::path& path,const wchar_t* fileName) {
    const auto a=GetFileAttributesW(path.c_str());
    if (a==INVALID_FILE_ATTRIBUTES || (a&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))) return false;
    DWORD ignored{};
    const auto length=GetFileVersionInfoSizeW(path.c_str(),&ignored);
    if (!length || length>16*1024*1024) return false;
    std::vector<BYTE> data(length);
    if (!GetFileVersionInfoW(path.c_str(),0,length,data.data())) return false;
    struct Translation {WORD language;WORD codepage;};
    Translation* tr=nullptr;
    UINT bytes{};
    if (!VerQueryValueW(data.data(),L"\\VarFileInfo\\Translation",reinterpret_cast<void**>(&tr),&bytes) ||
        !tr || bytes<sizeof(Translation) || bytes%sizeof(Translation)) return false;
    for (size_t i=0; i<bytes/sizeof(Translation); ++i) {
        wchar_t key[80]{};
        swprintf_s(key,L"\\StringFileInfo\\%04x%04x\\OriginalFilename",
                   static_cast<unsigned>(tr[i].language),static_cast<unsigned>(tr[i].codepage));
        wchar_t* original=nullptr;
        UINT size{};
        if (VerQueryValueW(data.data(),key,reinterpret_cast<void**>(&original),&size) && original &&
            size>1 && original[size-1]==0 && _wcsicmp(original,fileName)==0) return true;
    }
    return false;
}
inline Kind Inspect(const fs::path& p) {
    if (!PlainChain(p)) return Kind::Blocked;
    const auto attrs=GetFileAttributesW(p.c_str());
    if (attrs==INVALID_FILE_ATTRIBUTES) return Missing(GetLastError()) ? Kind::Available : Kind::Blocked;
    bool recognized=false;
    for (const auto* name:{L"MacDock.exe",L"MacDock-Uninstall.exe"}) {
        const auto path=p/name;
        if (GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES) {
            if (Missing(GetLastError())) continue;
            return Kind::Blocked;
        }
        if (!ProductFile(path,name)) return Kind::Blocked;
        recognized=true;
    }
    if (recognized) return Kind::Existing;
    std::error_code ec;
    auto it=fs::directory_iterator(p,ec);
    if (ec) return Kind::Blocked;
    return it==fs::directory_iterator{}?Kind::Available:Kind::Occupied;
}

inline bool CanUse(Kind kind){return kind==Kind::Available || kind==Kind::Existing;}
} // namespace install_root
