#pragma once
#include <windows.h>
#include <propkey.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <new>
#include <string>
#include <string_view>

// Common to the Dock notification center and the standalone island. Only source identity
// and supported structured actions enter this layer. Display title/body are never targets.
namespace notification_activation {
inline constexpr UINT kFailed = WM_APP + 118;
enum class Kind { Unavailable, Package, RegisteredId, Executable, Protocol };
struct Target {
    Kind kind = Kind::Unavailable;
    std::wstring value;
};
enum class Route { Direct, Relay, Messenger };

inline bool Same(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && a.size() < 32768 &&
           (a.empty() || CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                               b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL);
}
inline bool IsLetter(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}
inline bool IsIdPart(std::wstring_view id) {
    return !id.empty() && id.front() != L'.' && id.back() != L'.' && id.find(L"..") == id.npos &&
           std::all_of(id.begin(), id.end(), [](wchar_t c) {
               return IsLetter(c) || (c >= L'0' && c <= L'9') || c == L'.' || c == L'_' || c == L'-';
           });
}

inline bool IsExecutable(std::wstring_view path) {
    if (path.size() < 8 || path.size() >= 32768 || !IsLetter(path[0]) || path[1] != L':' ||
        path[2] != L'\\' || !Same(path.substr(path.size() - 4), L".exe") ||
        path.find_first_of(L"/:*?\"<>|", 2) != path.npos ||
        std::any_of(path.begin(), path.end(), [](wchar_t c) { return c < 32; })) return false;
    size_t start = 3;
    for (;;) {
        const auto end = path.find(L'\\', start);
        const auto part = path.substr(start, end - start);
        if (part.empty() || part.back() == L' ' || part.back() == L'.') return false;
        if (end == path.npos) return part.size() > 4;
        start = end + 1;
    }
}

// No arbitrary protocol handlers, parameters, file links or redirection from toast text.
inline bool SupportedProtocol(std::wstring_view value) {
    constexpr std::wstring_view settings = L"ms-settings:";
    if (Same(value, L"windowsdefender:") || Same(value, L"ms-screenclip:")) return true;
    if (value.size() > 96 || !Same(value.substr(0, settings.size()), settings)) return false;
    const auto page = value.substr(settings.size());
    return std::all_of(page.begin(), page.end(), [](wchar_t ch) {
        return IsLetter(ch) || ch == L'-' || (ch >= L'0' && ch <= L'9');
    });
}

inline Target Source(std::wstring_view raw) {
    if (raw.empty() || raw.size() >= 32768) return {};
    if (IsExecutable(raw)) return {Kind::Executable, std::wstring(raw)};
    if (SupportedProtocol(raw)) return {Kind::Protocol, std::wstring(raw)};
    if (Same(raw, L"Windows.SystemToast.WindowsUpdate")) return {Kind::Protocol, L"ms-settings:windowsupdate"};
    if (Same(raw, L"Windows.SystemToast.AutoPlay")) return {Kind::Protocol, L"ms-settings:autoplay"};
    if (Same(raw, L"Windows.SystemToast.SecurityAndMaintenance") || Same(raw, L"WindowsDefender"))
        return {Kind::Protocol, L"windowsdefender:"};
    if (Same(raw, L"SystemSettings")) return {Kind::Protocol, L"ms-settings:"};
    if (Same(raw, L"Windows.Explorer") || Same(raw, L"Explorer"))
        return {Kind::Protocol, L"shell:MyComputerFolder"};

    constexpr std::wstring_view folder = L"shell:AppsFolder\\";
    const bool wrapped = Same(raw.substr(0, folder.size()), folder);
    if (wrapped) raw.remove_prefix(folder.size());
    if (raw.empty() || raw.size() > 128) return {};
    const size_t bang = raw.find(L'!');
    if (bang != raw.npos) {
        const auto family = raw.substr(0, bang);
        const size_t separator = family.rfind(L'_');
        if (separator == family.npos || !IsIdPart(family.substr(0, separator)) ||
            !IsIdPart(family.substr(separator + 1)) || !IsIdPart(raw.substr(bang + 1))) return {};
        return {Kind::Package, std::wstring(raw)};
    }
    // A desktop AppUserModelID is not necessarily a package. Only an exact AppsFolder item can open it.
    if ((wrapped || raw.find(L'.') != raw.npos) && IsIdPart(raw) &&
        !(raw.size() >= 4 && Same(raw.substr(raw.size() - 4), L".exe")))
        return {Kind::RegisteredId, std::wstring(raw)};
    return {};
}

inline std::wstring SourceHint(const std::wstring& id, const std::wstring& matchedExe) {
    const auto kind = Source(id).kind;
    if (kind == Kind::Package || kind == Kind::Protocol || kind == Kind::Executable) return id;
    return IsExecutable(matchedExe) ? matchedExe : id;
}
inline bool IsMessenger(std::wstring_view key) {
    return key == L"wechat" || key == L"mail" || key == L"qq" || key == L"tim" ||
           key == L"aliworkbench" || key == L"dingtalk" || key == L"feishu" ||
           key == L"lark" || key == L"telegram";
}
inline Route ChooseRoute(std::wstring_view key, const Target& source, bool hasVerifiedWindow) {
    if (source.kind == Kind::Package || source.kind == Kind::Protocol) return Route::Direct;
    if (hasVerifiedWindow || key == L"wechat" || key == L"mail") return Route::Messenger;
    if (IsMessenger(key) || source.kind == Kind::Executable || key == L"macdock_bug") return Route::Relay;
    return Route::Direct;
}

template<class Backend> bool Dispatch(const Target& target, Backend& open) {
    switch (target.kind) {
        case Kind::Package:      return open.Package(target.value);
        case Kind::RegisteredId: return open.RegisteredId(target.value);
        case Kind::Executable:   return open.Executable(target.value);
        case Kind::Protocol:     return open.Protocol(target.value);
        default:                 return false;
    }
}

inline bool MatchesWindow(HWND hwnd, const std::wstring& exe) {
    if (!hwnd || !IsExecutable(exe) || !IsWindowVisible(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t path[2048]{};
    DWORD len = ARRAYSIZE(path);
    const bool matched = QueryFullProcessImageNameW(process, 0, path, &len) && Same({path, len}, exe);
    CloseHandle(process);
    return matched;
}

// Only Changed can run on producer threads. A click must still refer to the notification
// the user actually saw, both at button down and after reacquiring the inbox lock.
class AlertPress {
public:
    void Changed() { ++revision; }
    uint64_t BeginFrame() const { return revision.load(); }
    void Present(uint64_t start, bool shown) { displayed = shown && start == revision.load() ? start : 0; }
    void Down() { pressed = displayed; }
    bool Matches() const { return pressed && pressed == displayed && pressed == revision.load(); }
private:
    std::atomic<uint64_t> revision{1};
    uint64_t displayed = 0, pressed = 0;
};

namespace detail {
struct Native {
    bool Package(const std::wstring& id) const {
        winrt::com_ptr<IApplicationActivationManager> manager;
        if (FAILED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr,
                                    CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(manager.put()))) || !manager) return false;
        DWORD pid = 0;
        return SUCCEEDED(manager->ActivateApplication(id.c_str(), nullptr, AO_NOERRORUI, &pid));
    }
    bool RegisteredId(const std::wstring& id) const {
        const auto name = L"shell:AppsFolder\\" + id;
        winrt::com_ptr<IShellItem2> item;
        if (FAILED(SHCreateItemFromParsingName(name.c_str(), nullptr, IID_PPV_ARGS(item.put()))) || !item)
            return false;
        PWSTR actual = nullptr;
        const bool match = SUCCEEDED(item->GetString(PKEY_AppUserModel_ID, &actual)) && actual && Same(actual, id);
        CoTaskMemFree(actual);
        if (!match) return false;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(SHGetIDListFromObject(item.get(), &pidl)) || !pidl) return false;
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC | SEE_MASK_IDLIST;
        info.lpIDList = pidl;
        info.nShow = SW_SHOWNORMAL;
        const bool ok = ShellExecuteExW(&info) != FALSE;
        CoTaskMemFree(pidl);
        return ok;
    }
    bool Executable(const std::wstring& file) const {
        if (!IsExecutable(file)) return false;
        const wchar_t root[]{file[0], L':', L'\\', 0};
        const UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) return false;
        const auto attributes = GetFileAttributesW(file.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        // lpApplicationName is the exact absolute path. No command line or elevation fallback.
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(file.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr,
                            file.substr(0, file.rfind(L'\\') + 1).c_str(), &si, &pi)) return false;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    bool Protocol(const std::wstring& uri) const {
        if (!SupportedProtocol(uri) && uri != L"shell:MyComputerFolder") return false;
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        info.lpVerb = L"open";
        info.lpFile = uri.c_str();
        info.nShow = SW_SHOWNORMAL;
        return ShellExecuteExW(&info) != FALSE;
    }
};

inline std::atomic_uint inFlight{0};
struct Request { HWND owner; Target target; };
inline bool IsOurWindow(HWND owner) {
    DWORD pid = 0;
    return owner && GetWindowThreadProcessId(owner, &pid) && pid == GetCurrentProcessId();
}
inline void CALLBACK OpenTarget(PTP_CALLBACK_INSTANCE, PVOID context) noexcept {
    std::unique_ptr<Request> request(static_cast<Request*>(context));
    bool opened = false;
    if (IsOurWindow(request->owner)) {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(init)) {
            Native opener;
            try {
                opened = Dispatch(request->target, opener);
            } catch (...) {
                opened = false;
            }
            CoUninitialize();
        }
    }
    if (!opened && IsOurWindow(request->owner)) PostMessageW(request->owner, kFailed, 0, 0);
    --inFlight;
}
} // namespace detail

// No callback owns a Dock/Island object. Blocking file, shell and COM calls stay off the window thread.
inline void OpenAsync(HWND owner, Target target) {
    if (!detail::IsOurWindow(owner)) return;
    if (target.kind == Kind::Unavailable) {
        PostMessageW(owner, kFailed, 0, 0);
        return;
    }
    if (detail::inFlight.fetch_add(1) < 4) {
        auto* request = new (std::nothrow) detail::Request{owner, std::move(target)};
        if (request && TrySubmitThreadpoolCallback(detail::OpenTarget, request, nullptr)) return;
        delete request;
    }
    --detail::inFlight;
    PostMessageW(owner, kFailed, 1, 0);
}
inline const wchar_t* FailureHint(WPARAM code) {
    if (code == 4) return L"通知对应的应用暂时未响应，请稍后再试";
    if (code == 3) return L"无法唯一确定通知来源，请在应用内查看";
    if (code == 2) return L"通知已失效，请从应用查看";
    return code ? L"打开请求较多，请稍后重试" : L"无法打开通知来源，请确认应用仍已安装";
}
} // namespace notification_activation
