#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>
#pragma comment(lib,"version.lib")

// Product and file versions are independently checked. A present, malformed
// resource must never be mistaken for the target three-part product display.
namespace package_version {
// A nonzero outer-setup result. Its elevation helper may still be working;
// do not infer that a retry or an unsaved close is safe from this receipt.
inline constexpr DWORD kSetupHelperPending = 5;
inline bool Read(const std::wstring& path,VS_FIXEDFILEINFO& out) {
    DWORD ignored{};
    const auto bytes=GetFileVersionInfoSizeW(path.c_str(),&ignored);
    if (!bytes || bytes>16*1024*1024) return false;
    std::vector<BYTE> buf(bytes);
    if (!GetFileVersionInfoW(path.c_str(),0,bytes,buf.data())) return false;
    VS_FIXEDFILEINFO* info=nullptr;
    UINT len{};
    if (!VerQueryValueW(buf.data(),L"\\",reinterpret_cast<void**>(&info),&len) ||
        !info || len<sizeof(*info) || info->dwSignature!=VS_FFI_SIGNATURE) return false;
    out=*info;
    return true;
}
inline std::wstring Triplet(const VS_FIXEDFILEINFO& v) {
    return std::to_wstring(HIWORD(v.dwFileVersionMS))+L"."+
           std::to_wstring(LOWORD(v.dwFileVersionMS))+L"."+
           std::to_wstring(HIWORD(v.dwFileVersionLS));
}
// Validate the entire release tag without dropping characters. In particular
// build metadata survives a manifest round trip but never affects precedence.
inline bool ValidTag(std::wstring_view tag) {
    if(tag.empty() || tag.size()>64) return false;
    auto digits=[](wchar_t ch){return ch>=L'0' && ch<=L'9';};
    auto identifiers=[digits](std::wstring_view text){
        if(text.empty()) return false;
        bool component=false;
        for(auto ch:text) {
            if(ch==L'.') {if(!component) return false;component=false;continue;}
            if(!digits(ch) && !(ch>=L'a' && ch<=L'z') && !(ch>=L'A' && ch<=L'Z') && ch!=L'-') return false;
            component=true;
        }
        return component;
    };
    const auto metadata=tag.find(L'+');
    if(metadata!=std::wstring_view::npos) {
        if(!identifiers(tag.substr(metadata+1))) return false;
        tag=tag.substr(0,metadata);
    }
    const auto pre=tag.find(L'-');
    if(pre!=std::wstring_view::npos) {
        if(!identifiers(tag.substr(pre+1))) return false;
        tag=tag.substr(0,pre);
    }
    unsigned parts=0;
    for(;;) {
        const auto end=tag.find(L'.');
        const auto group=tag.substr(0,end);
        if(group.empty() || group.size()>5 || (group.size()>1 && group[0]==L'0')) return false;
        unsigned n=0;
        for(const auto ch:group){
            if(!digits(ch)) return false;
            n=n*10+static_cast<unsigned>(ch-L'0');
        }
        if(n>65535 || ++parts>4 || (parts==4 && n!=0)) return false;
        if(end==std::wstring_view::npos) break;
        tag.remove_prefix(end+1);
    }
    return parts>=3;
}
inline bool Matches(const VS_FIXEDFILEINFO& v,std::wstring_view expected) {
    if(!expected.empty() && (expected.front()==L'v'||expected.front()==L'V')) expected.remove_prefix(1);
    if(!ValidTag(expected)) return false;
    const auto tag=expected.find_first_of(L"-+");
    if(tag!=std::wstring_view::npos) expected=expected.substr(0,tag);
    if(expected.ends_with(L".0") && std::count(expected.begin(),expected.end(),L'.')==3)
        expected.remove_suffix(2);
    return v.dwSignature==VS_FFI_SIGNATURE && v.dwFileVersionMS==v.dwProductVersionMS &&
           v.dwFileVersionLS==v.dwProductVersionLS && LOWORD(v.dwFileVersionLS)==0 && Triplet(v)==expected;
}
// Only compare numeric PE quadruplets. UI triplets, registry strings and
// package filenames can describe a different installation and lose hotfixes.
inline bool AllowsReplacement(const VS_FIXEDFILEINFO& installed,const VS_FIXEDFILEINFO& incoming) noexcept {
    if (installed.dwSignature!=VS_FFI_SIGNATURE || incoming.dwSignature!=VS_FFI_SIGNATURE ||
        incoming.dwFileVersionMS!=incoming.dwProductVersionMS ||
        incoming.dwFileVersionLS!=incoming.dwProductVersionLS) return false;
    const auto atMost=[&](DWORD ms,DWORD ls) {
        return ms<incoming.dwFileVersionMS || (ms==incoming.dwFileVersionMS && ls<=incoming.dwFileVersionLS);
    };
    return atMost(installed.dwFileVersionMS,installed.dwFileVersionLS) &&
           atMost(installed.dwProductVersionMS,installed.dwProductVersionLS);
}
inline bool MatchesFile(const std::wstring& file,std::wstring_view expected) {
    VS_FIXEDFILEINFO v{};
    return Read(file,v) && Matches(v,expected);
}
} // namespace package_version
