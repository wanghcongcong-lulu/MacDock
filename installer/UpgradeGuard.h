#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Shared by Setup and Uninstall. The adapter is separable for deterministic
// tests: a delivery receipt is not the same as process termination.
namespace upgrade_guard {
struct Candidate { HWND window{}; DWORD pid{}; bool island{}; };
enum class ExitState { Exited, Running, Unknown };
enum class Stop { Ready, EnumerationFailed, Unknown, Changed, Denied, Pending };
struct Preferences { bool keepStartup{},autoStart{},createShortcuts{}; };

// /S alone can be an in-place upgrade. Never infer that a removed startup
// task or a removed shortcut should be recreated. The helper receives explicit
// choices from the first invocation (including an interactive install).
inline Preferences SilentPreferences(bool existing,bool elevatedHelper,bool noAutoStart,bool noShortcuts,bool keepStartup) {
    const bool preserve=existing && !elevatedHelper;
    return {(preserve||keepStartup)&&!noAutoStart,!noAutoStart,!preserve&&!noShortcuts};
}

inline Preferences InteractivePreferences(bool existing,bool startupEdited,bool shortcutsEdited,
                                          bool autoStart,bool createShortcuts) {
    return {existing && !startupEdited,autoStart,createShortcuts && (!existing || shortcutsEdited)};
}
inline bool Stalled(ULONGLONG elapsed,ULONGLONG idle) {
    return elapsed>=15*60*1000ULL || idle>=6*60*1000ULL;
}
inline int CompletionCode(bool started,bool completed,bool ok,bool warning) {
    if (!started) return ERROR_CANCELLED;
    if (!completed || !ok) return 1;
    return warning ? 3 : 0;
}
inline bool ShouldStartAfterInstall(bool optedIn,bool installed,bool warning,bool suppressed) {
    return optedIn && installed && !warning && !suppressed;
}

inline std::wstring Normal(const std::wstring& path) {
    if (path.empty()) return {};
    std::filesystem::path p(path);
    if (!p.is_absolute()) return {};
    auto result=p.lexically_normal().wstring();
    if (result.starts_with(L"\\\\?\\") && result.size()>6 && result[5]==L':') result.erase(0,4);
    while (result.size()>3 && result.back()==L'\\') result.pop_back();
    return result;
}
inline bool SamePath(const std::wstring& a,const std::wstring& b) {
    const auto left=Normal(a),right=Normal(b);
    return !left.empty() && !right.empty() &&
           CompareStringOrdinal(left.c_str(),-1,right.c_str(),-1,TRUE)==CSTR_EQUAL;
}
inline bool OwnedBy(const std::wstring& root,const std::wstring& image,bool island) {
    const auto dir=Normal(root);
    if(dir.empty()) return false;
    const auto relative=island?L"tools\\DynamicIsland\\MacDockIsland.exe":L"MacDock.exe";
    return SamePath((std::filesystem::path(dir)/relative).wstring(),image);
}

// Global cleanup only when this is the single identified installation. Empty
// elements here mean an unreadable registration, not a missing registry key.
inline bool ExclusiveInstall(const std::wstring& selected,const std::vector<std::wstring>& locations,
                             bool otherRunningOrUnknown) {
    return !otherRunningOrUnknown && !locations.empty() &&
           std::all_of(locations.begin(),locations.end(),[&](const auto& location) {
               return SamePath(location,selected);
           });
}
inline bool AllowStartupMutation(const std::wstring& target,const std::wstring& cmd) {
    if (Normal(target).empty() || cmd.empty() || cmd.find(L'\0')!=std::wstring::npos) return false;
    if (cmd.front()==L'"') {
        const size_t end=cmd.find(L'"',1);
        if (end==std::wstring::npos || (end+1<cmd.size() && cmd[end+1]!=L' ' && cmd[end+1]!=L'\t')) return false;
        return SamePath(cmd.substr(1,end-1),target);
    }
    if (SamePath(cmd,target)) return true; // plain task exec path, possibly containing spaces
    return SamePath(cmd.substr(0,cmd.find_first_of(L" \t")),target);
}
inline const wchar_t* Explain(Stop status) {
    switch(status) {
        case Stop::Ready: return L"";
        case Stop::EnumerationFailed:return L"无法确认正在运行的程序窗口。请关闭目标版本后重试。";
        case Stop::Changed:return L"目标窗口已变化，没有向其他窗口发送关闭请求。请关闭目标版本后重试。";
        case Stop::Denied:return L"未能送达正常关闭请求。请保存工作，手动关闭目标版本后重试。";
        case Stop::Pending:return L"目标进程仍在退出或等待确认，没有强制结束。请先保存工作并关闭目标版本。";
        default:return L"无法确认目标进程是否已退出。请手动关闭目标版本后重试。";
    }
}

// Keep one verified process handle through revalidation, WM_CLOSE and the
// final wait. A PID, a basename, a class name or a shared event is not proof.
template<class Adapter>
Stop CloseSelected(const std::wstring& directory,DWORD parentPid,Adapter& os) {
    std::vector<Candidate> windows;
    if (Normal(directory).empty() || !os.Collect(windows)) return Stop::EnumerationFailed;
    // Host normally stops its own Island. Re-open and re-check any remaining
    // independent Island only after the host has been given a chance to exit.
    if (parentPid) {
        if (os.IsSelf(parentPid)) return Stop::Changed;
        // An in-app upgrade is a request from ONE running host. If a new
        // instance has appeared in the same directory, do not close it (or
        // start closing the old group before noticing that conflict).
        for (const auto& c:windows) {
            if (!c.pid || c.island || c.pid==parentPid || os.IsSelf(c.pid)) continue;
            auto other=os.Open(c.pid);
            if (!other || os.Wait(other,0)==ExitState::Exited) continue;
            if (OwnedBy(directory,os.Image(other),false)) return Stop::Changed;
        }
        windows.push_back({nullptr,parentPid,false});
    }
    std::stable_sort(windows.begin(),windows.end(),[](const auto& a,const auto& b){return a.island<b.island;});
    std::vector<DWORD> sent;
    const ULONGLONG deadline=os.Now()+6000;
    for(const auto& c:windows) {
        if(!c.pid || os.IsSelf(c.pid) || std::find(sent.begin(),sent.end(),c.pid)!=sent.end()) continue;
        auto process=os.Open(c.pid);
        if(!process) {
            // An unverified same-class window is not a target. An inaccessible
            // requesting parent, unlike a vanished one, must not imply success.
            if(!c.window && !os.Gone()) return Stop::Unknown;
            continue;
        }
        const auto observed=os.Wait(process,0);
        if(observed==ExitState::Exited) continue;
        auto path=os.Image(process);
        // A live requester in a different directory must not be treated as
        // a vanished requester. A plain same-class bystander is still ignored.
        const bool requester=parentPid && c.pid==parentPid && !c.island;
        if (path.empty() && requester) return Stop::Unknown;
        if(!OwnedBy(directory,path,c.island)) {
            if (requester) return Stop::Changed;
            continue;
        }
        if(observed!=ExitState::Running) return Stop::Unknown;
        if (parentPid && !c.island &&
            (c.pid!=parentPid || !os.StartedBeforeSetup(process))) return Stop::Changed;
        sent.push_back(c.pid);
        if(c.window) {
            if(!os.Matches(c)) {
                if(os.Wait(process,0)==ExitState::Exited) continue;
                return Stop::Changed;
            }
            if(!os.Request(c)) {
                if(os.Wait(process,0)==ExitState::Exited) continue;
                return Stop::Denied;
            }
        }
        auto now=os.Now();
        auto submitted=os.Wait(process,now<deadline?static_cast<DWORD>(deadline-now):0);
        if(submitted==ExitState::Running) return Stop::Pending;
        if(submitted!=ExitState::Exited) return Stop::Unknown;
    }
    return Stop::Ready;
}
} // namespace upgrade_guard
