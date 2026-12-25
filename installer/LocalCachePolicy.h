#pragma once
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>

// Opt-in uninstall cleanup. The local root also contains the shadow profile
// and may contain an installation. Never recursively enumerate or delete it.
namespace local_cache {
namespace fs=std::filesystem;
inline bool Generated(const fs::path& rel) {
    const auto dir=rel.parent_path();
    auto name=rel.filename().wstring();
    if(dir==L"cache") {
        return name.size()==20 && name.ends_with(L".png") &&
               name.find_first_not_of(L"0123456789abcdefABCDEF")==16;
    }
    if(dir==L"logs") {
        return name==L"crash.log" || name==L"macdock.log" || name==L"macdock.log.1" ||
               name==L"macdock.log.2" || name==L"macdock.log.3";
    }
    if(dir==fs::path(L"wallpapers_4k")/L"thumbs") {
        const wchar_t* packaged[]={
#include "BundledFiles.inc"
        };
        auto expected=L"wallpapers/thumbs/"+name;
        for (auto file:packaged) if(file==expected) return true;
    }
    return false;
}
inline bool Missing(DWORD code) {
    return code==ERROR_FILE_NOT_FOUND || code==ERROR_PATH_NOT_FOUND;
}
inline bool SameOrChild(const fs::path& child,const fs::path& base) {
    auto normalized=base.lexically_normal();
    if(!normalized.has_filename() && normalized!=normalized.root_path()) normalized=normalized.parent_path();
    for(auto p=child.lexically_normal();!p.empty();) {
        if(CompareStringOrdinal(p.c_str(),-1,normalized.c_str(),-1,TRUE)==CSTR_EQUAL) return true;
        auto up=p.parent_path();
        if(up==p) break;
        p=up;
    }
    return false;
}
inline bool Clean(const fs::path& root,const fs::path& installDir) {
    if(!root.is_absolute() || root!=root.lexically_normal() ||
       CompareStringOrdinal(root.filename().c_str(),-1,L"MacDock",-1,TRUE)!=CSTR_EQUAL ||
       !installDir.is_absolute() || SameOrChild(installDir.lexically_normal(),root) ||
       SameOrChild(root,installDir.lexically_normal())) return false;
    for(auto name:{L"MacDock.exe",L"MacDock-Uninstall.exe",L"_rollback_421"}) {
        auto attr=GetFileAttributesW((root/name).c_str());
        if(attr!=INVALID_FILE_ATTRIBUTES || !Missing(GetLastError())) return false;
    }
    bool all=true;
    for(const auto& rel:{fs::path(L"cache"),fs::path(L"logs"),fs::path(L"wallpapers_4k")/L"thumbs"}) {
        auto dir=root/rel;
        bool scan=true;
        fs::path current=root;
        for(const auto& part:fs::path(L".")/rel) {
            if(part!=L".") current/=part;
            auto flags=GetFileAttributesW(current.c_str());
            if(flags==INVALID_FILE_ATTRIBUTES) {
                if(!Missing(GetLastError())) all=false;
                scan=false; break;
            }
            if((flags&FILE_ATTRIBUTE_REPARSE_POINT) || !(flags&FILE_ATTRIBUTE_DIRECTORY)) {
                all=false; scan=false;break;
            }
        }
        if(!scan) continue;
        std::error_code ec;
        for(fs::directory_iterator it(dir,ec),end;!ec && it!=end;it.increment(ec)) {
            auto file=it->path();
            if(!Generated(rel/file.filename())) continue;
            auto h=CreateFileW(file.c_str(),DELETE|FILE_READ_ATTRIBUTES,FILE_SHARE_READ,
                               nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if(h==INVALID_HANDLE_VALUE){if(!Missing(GetLastError())) all=false;continue;}
            BY_HANDLE_FILE_INFORMATION info{};
            FILE_DISPOSITION_INFO remove{TRUE};
            if(!GetFileInformationByHandle(h,&info) || info.nNumberOfLinks!=1 ||
               (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
               !SetFileInformationByHandle(h,FileDispositionInfo,&remove,sizeof(remove))) all=false;
            CloseHandle(h);
        }
        if(ec) all=false;
    }
    return all;
}
} // namespace local_cache
