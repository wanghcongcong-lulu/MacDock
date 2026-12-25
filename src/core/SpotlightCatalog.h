#pragma once
#include "app/Config.h"
#include <algorithm>
#include <cwctype>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace spotlight_catalog {
struct Entry {
    DockItemConfig app;
    std::wstring detail;
};
inline std::wstring Fold(std::wstring s) {
    for (auto& ch : s) ch=static_cast<wchar_t>(std::towlower(ch));
    return s;
}
inline bool WindowsPath(const std::wstring& s) {
    return s.find(L':')==std::wstring::npos || (s.size()>=2 && s[1]==L':');
}
inline std::wstring Key(const DockItemConfig& item) {
    // A URI path, query string or launch argument may be case-sensitive.
    auto t = item.target;
    if (WindowsPath(t) || t.starts_with(L"shell:AppsFolder\\")) {
        t=Fold(t);
        std::replace(t.begin(),t.end(),L'/',L'\\');
    }
    t.push_back(L'\0');
    return t + item.args;
}
// Keep legacy keys for ordinary apps. Multiple launch profiles of the same
// program need separate preference keys, without copying command lines into
// the hidden-app, category and frequency maps. This value is never used to launch.
inline std::wstring PreferenceKey(std::wstring targetLower, const std::wstring& args) {
    if(args.empty()) return targetLower;
    uint64_t id=14695981039346656037ull;
    for(const auto c:args) {
        id^=static_cast<uint16_t>(c);
        id*=1099511628211ull;
    }
    return targetLower+L"|launch:"+std::to_wstring(id);
}
inline void RecordUse(std::unordered_map<std::wstring,int>& counts,const std::wstring& key) {
    if (key.empty()) return;
    auto& n=counts[key];
    if (n<std::numeric_limits<int>::max()) ++n;
}

// Older releases had a single preference per target, including for custom
// launch commands. Apply visibility and category to each existing variant on
// upgrade only. Attribute past usage once, to the first previously visible
// command, or leave it on the plain entry if there is one.
template<class Normalize>
void MigratePreferences(DockConfig& cfg,Normalize normalize) {
    std::unordered_set<std::wstring> plain,hidden;
    for(const auto& h:cfg.launchpadHiddenApps) hidden.insert(normalize(h));
    for(const auto& c:cfg.launchpadCustomApps)
        if(c.args.empty()) plain.insert(normalize(c.target));
    for(const auto& c:cfg.launchpadCustomApps) {
        if(c.args.empty() || c.target.empty()) continue;
        const auto path=normalize(c.target);
        if (path.empty()) continue;
        const auto key=PreferenceKey(path,c.args);
        if(hidden.contains(path) && hidden.insert(key).second) cfg.launchpadHiddenApps.push_back(key);
        auto& categories=cfg.launchpadAppCategories;
        if(auto it=categories.find(path);it!=categories.end()) categories.try_emplace(key,it->second);
        auto& counts=cfg.launchpadUseCounts;
        if(!plain.contains(path) && !counts.contains(key)) {
            if(auto it=counts.find(path);it!=counts.end()) {
                const int legacyCount=it->second;
                counts.erase(it);
                counts.emplace(key,legacyCount);
            }
        }
    }
}
inline std::wstring DisplayTarget(const std::wstring& target) {
    // Never expose launch arguments, URI parameters or the entire absolute path.
    if (!WindowsPath(target)) return target.starts_with(L"shell:AppsFolder\\") ? L"系统应用" : L"快捷方式";
    auto t=target.substr(0,target.find_first_of(L"?#"));
    std::replace(t.begin(),t.end(),L'/',L'\\');
    const auto sep=t.find_last_of(L'\\');
    if (sep==std::wstring::npos) return t;
    auto title=t.substr(sep+1);
    const auto parent=t.substr(0,sep);
    const auto folder=parent.substr(parent.find_last_of(L'\\')+1);
    if (!folder.empty() && !folder.ends_with(L":")) title=folder+L"  /  "+title;
    return title;
}
template<typename Friendly>
std::vector<Entry> Build(const std::vector<DockItemConfig>& custom,
                         const std::vector<DockItemConfig>& pinned,
                         const std::vector<DockItemConfig>& scanned, Friendly friendly) {
    std::vector<Entry> out;
    const auto count=custom.size()+pinned.size()+scanned.size();
    out.reserve(count);
    std::unordered_set<std::wstring> seen;
    std::unordered_map<std::wstring,size_t> names, ordinal;
    seen.reserve(count);
    for(const auto* source:{&custom,&pinned,&scanned}) {
        for(const auto& item:*source) {
            if(item.target.empty()) continue;
            const auto label=item.name.empty() ? friendly(item.target) : item.name;
            const auto name=Fold(label);
            if(name.empty() || name.find(L"uninstall")!=std::wstring::npos || name.find(L"卸载")!=std::wstring::npos) continue;
            if(!seen.insert(Key(item)).second) continue;
            ++names[name];
            out.push_back({{label,item.target,item.args,item.customIcon},L"应用程序"});
        }
    }
    for(auto& entry:out) {
        const auto name=Fold(entry.app.name);
        if(names[name]>1) {
            entry.detail=L"启动项 "+std::to_wstring(++ordinal[name])+L"   ·   "+DisplayTarget(entry.app.target);
        }
    }
    return out;
}
}  // namespace spotlight_catalog
