#pragma once
#include <algorithm>
#include <vector>
#include <string>
#include <windows.h>

namespace veyrell {
constexpr size_t shelfLimit=16;
enum class ShelfResult { Added, Duplicate, Full };
// Compare Windows paths without changing the spelling used for display/HDROP.
// Avoid filesystem::equivalent here: a network drive may be offline.
inline bool SameShelfPath(const std::wstring& a, const std::wstring& b) {
    if (a.size()!=b.size()) return false;
    if (a==b) return true;
    size_t from=0;
    for (size_t i=0;i<=a.size();++i) {
        if (i<a.size() && a[i]!=L'/' && a[i]!=L'\\') continue;
        if (i<a.size() && b[i]!=L'/' && b[i]!=L'\\') return false;
        const int count=static_cast<int>(i-from);
        if (count && CompareStringOrdinal(a.data()+from,count,b.data()+from,count,TRUE)!=CSTR_EQUAL)
            return false;
        from=i+1;
    }
    return true;
}
inline auto FindShelfPath(std::vector<std::wstring>& files,const std::wstring& path) {
    return std::find_if(files.begin(),files.end(),[&](const auto& f){ return SameShelfPath(f,path); });
}
inline ShelfResult Shelve(std::vector<std::wstring>& files, const std::wstring& path) {
    if (FindShelfPath(files,path)!=files.end()) return ShelfResult::Duplicate;
    if (files.size()>=shelfLimit) return ShelfResult::Full;
    files.insert(files.begin(),path);
    return ShelfResult::Added;
}
// A removable disk or share may be offline at login. Restoring a reference
// must not block startup on network I/O or silently discard the reference.
inline void RestoreEntry(std::vector<std::wstring>& files,const std::wstring& path) {
    if (files.size()>=shelfLimit || path.size()<3 || path.size()>32767 || path.find(L'\0')!=std::wstring::npos) return;
    const bool drive=((path[0]>=L'A'&&path[0]<=L'Z') || (path[0]>=L'a'&&path[0]<=L'z')) &&
                     path[1]==L':' && (path[2]==L'\\'||path[2]==L'/');
    if (!drive && !path.starts_with(L"\\\\")) return;
    if (FindShelfPath(files,path)==files.end()) files.push_back(path);
}
inline bool RemoveEntry(std::vector<std::wstring>& files,const std::wstring& path,int& scroll) {
    const auto it=FindShelfPath(files,path);
    if (it==files.end()) return false;
    files.erase(it);
    scroll=std::clamp(scroll,0,std::max(0,static_cast<int>(files.size())-2));
    return true;
}
} // namespace veyrell
