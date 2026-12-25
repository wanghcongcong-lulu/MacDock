#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <exdisp.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <servprov.h>
#include <objbase.h>
#include <oleauto.h>
#include <shldisp.h>
#include <taskschd.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "FlagshipInstallerUI.h"
#include "UpgradeGuard.h"
#include "LocalCachePolicy.h"
#include "InstallRootPolicy.h"
#ifndef MACDOCK_UNINSTALLER_ONLY
#include "MinizZipExtract.h"
#include "InstallTransaction.h"
#include "../src/core/PackageVersion.h"
#endif

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace {

constexpr int kResAppIcon = 101;
#ifndef MACDOCK_UNINSTALLER_ONLY
constexpr int kResPayload = 201;
constexpr int kResGlassBg = 203;
#endif
constexpr int kResIconPng = 202;
constexpr wchar_t kVersion[] = L"4.3.1";
constexpr wchar_t kPublisher[] = L"爱运动的Cc";
constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MacDock";
// Preserve the first installation's entry if a different directory is selected.
constexpr wchar_t kAlternateUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MacDock.Secondary";
constexpr wchar_t kAppSettingsKey[] = L"Software\\MacDock";
constexpr wchar_t kLegacyInnoKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MacDock_is1";
// Historical MacDock.iss also used this AppId. Legacy registrations are
// evidence of coexistence only, never instructions to run another executable.
constexpr wchar_t kLegacyInnoGuid[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{8F2C6B5E-9A41-4E93-B9F2-12E6D7C3A401}_is1";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kTaskName[] = L"MacDockAutoStart";

#ifndef MACDOCK_UNINSTALLER_ONLY
using PFN_MessageBoxTimeoutW = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT, WORD, DWORD);
#endif

struct BstrGuard {
    BSTR p = nullptr;
    explicit BstrGuard(const wchar_t* s) : p(s ? SysAllocString(s) : nullptr) {}
    ~BstrGuard() {
        if (p) SysFreeString(p);
    }
};

#ifndef MACDOCK_UNINSTALLER_ONLY
void ShowAutoClosePrompt(const std::wstring& text, const std::wstring& title, DWORD timeoutMs = 4200) {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        auto fn = reinterpret_cast<PFN_MessageBoxTimeoutW>(GetProcAddress(hUser32, "MessageBoxTimeoutW"));
        if (fn) {
            fn(nullptr, text.c_str(), title.c_str(),
               MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST, 0, timeoutMs);
            return;
        }
    }
    MessageBoxW(nullptr, text.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}
#endif

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &raw)) && raw) out = raw;
    CoTaskMemFree(raw);
    return out;
}

std::wstring QueryKnownFolderNoCreate(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) out = raw;
    CoTaskMemFree(raw);
    return out;
}

std::wstring TrimPathQuotes(std::wstring s) {
    while (!s.empty() && std::iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

std::wstring NormalizeDirPathForCompare(const std::wstring& dir) {
    std::wstring s = TrimPathQuotes(dir);
    if (s.empty()) return {};
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    if (s.size() == 2 && s[1] == L':') {
        s.push_back(L'\\');
    }
    std::error_code ec;
    std::filesystem::path p(s);
    p = p.lexically_normal();
    std::wstring out = p.wstring();
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    if (out.size() == 2 && out[1] == L':') {
        out.push_back(L'\\');
    }
    return out;
}

bool IsPathSameOrChildOf(const std::wstring& normPath, const std::wstring& normBase) {
    if (normPath.empty() || normBase.empty()) return false;
    if (_wcsicmp(normPath.c_str(), normBase.c_str()) == 0) return true;
    const size_t baseLen = normBase.size();
    if (normPath.size() > baseLen && _wcsnicmp(normPath.c_str(), normBase.c_str(), baseLen) == 0) {
        return normBase.back() == L'\\' || normPath[baseLen] == L'\\';
    }
    return false;
}

// 严禁安装进系统核心禁区（Windows / System32 / SysWOW64 及其任意子目录）
bool IsForbiddenSystemInstallDir(const std::wstring& dir) {
    const std::wstring norm = NormalizeDirPathForCompare(dir);
    if (norm.empty()) return true;

    wchar_t winDirBuf[MAX_PATH]{};
    if (GetWindowsDirectoryW(winDirBuf, ARRAYSIZE(winDirBuf)) > 0) {
        if (IsPathSameOrChildOf(norm, NormalizeDirPathForCompare(winDirBuf))) return true;
    }
    wchar_t sysDirBuf[MAX_PATH]{};
    if (GetSystemDirectoryW(sysDirBuf, ARRAYSIZE(sysDirBuf)) > 0) {
        if (IsPathSameOrChildOf(norm, NormalizeDirPathForCompare(sysDirBuf))) return true;
    }
    const std::wstring kfWin = NormalizeDirPathForCompare(QueryKnownFolderNoCreate(FOLDERID_Windows));
    const std::wstring kfSys = NormalizeDirPathForCompare(QueryKnownFolderNoCreate(FOLDERID_System));
    const std::wstring kfSys86 = NormalizeDirPathForCompare(QueryKnownFolderNoCreate(FOLDERID_SystemX86));
    if (IsPathSameOrChildOf(norm, kfWin) || IsPathSameOrChildOf(norm, kfSys) || IsPathSameOrChildOf(norm, kfSys86)) {
        return true;
    }
    return false;
}

#ifndef MACDOCK_UNINSTALLER_ONLY
// 校验安装目录必须为合法本地磁盘路径（X:\...），拒绝 UNC、相对路径、盘符相对路径与非法路径字符
bool IsValidLocalInstallPathFormat(const std::wstring& rawDir) {
    const std::wstring trimmed = TrimPathQuotes(rawDir);
    if (trimmed.size() < 2) return false;
    if ((trimmed[0] == L'\\' && trimmed[1] == L'\\') || (trimmed[0] == L'/' && trimmed[1] == L'/')) {
        return false;
    }
    const wchar_t drive = trimmed[0];
    const bool isAsciiDrive = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
    if (!isAsciiDrive || trimmed[1] != L':') return false;
    if (trimmed.size() >= 3 && trimmed[2] != L'\\' && trimmed[2] != L'/') {
        return false;
    }
    for (size_t i = 2; i < trimmed.size(); ++i) {
        const wchar_t ch = trimmed[i];
        if (ch < 32 || ch == L':' || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' || ch == L'?' ||
            ch == L'*') {
            return false;
        }
    }
    const std::wstring norm = NormalizeDirPathForCompare(trimmed);
    return norm.size() >= 3 && norm[1] == L':' && norm[2] == L'\\';
}
#endif

// 目录白名单防护（BUG-P0-16）：拦截盘符根目录及系统/用户核心目录，严防卸载或升级误删用户文件
bool IsUnsafeCleanRootDir(const std::wstring& dir) {
    const std::wstring norm = NormalizeDirPathForCompare(dir);
    if (norm.empty()) return true;

    // 1. 盘符根目录（如 C:\、D:\）或无有效盘符前缀的根路径
    if (norm.size() <= 3 && norm.size() >= 2 && norm[1] == L':') return true;
    if (norm == L"\\") return true;

    // 2. 系统目录（Windows / System32 / SysWOW64）本身及子目录均禁止清理
    if (IsForbiddenSystemInstallDir(norm)) return true;

    // 3. 拦截用户/程序/临时根目录本身（不拦截其下的专属 MacDock 子目录，如 LocalAppData\Programs\MacDock）
    std::vector<std::wstring> protectedRoots;
    auto addRoot = [&](const std::wstring& raw) {
        const std::wstring n = NormalizeDirPathForCompare(raw);
        if (!n.empty()) protectedRoots.push_back(n);
    };

    addRoot(QueryKnownFolderNoCreate(FOLDERID_Desktop));
    addRoot(QueryKnownFolderNoCreate(FOLDERID_Downloads));
    addRoot(QueryKnownFolderNoCreate(FOLDERID_Documents));
    addRoot(QueryKnownFolderNoCreate(FOLDERID_Profile));
    addRoot(QueryKnownFolderNoCreate(FOLDERID_ProgramFiles));
    addRoot(QueryKnownFolderNoCreate(FOLDERID_ProgramFilesX86));

    const std::wstring roaming = QueryKnownFolderNoCreate(FOLDERID_RoamingAppData);
    addRoot(roaming);
    if (!roaming.empty()) {
        addRoot(std::filesystem::path(roaming).parent_path().wstring());  // %USERPROFILE%\AppData
    }
    const std::wstring localApp = QueryKnownFolderNoCreate(FOLDERID_LocalAppData);
    addRoot(localApp);
    if (!localApp.empty()) {
        addRoot(localApp + L"\\Programs");
    }

    wchar_t tmpBuf[MAX_PATH]{};
    if (GetTempPathW(ARRAYSIZE(tmpBuf), tmpBuf) > 0) {
        addRoot(tmpBuf);
    }

    for (const auto& r : protectedRoots) {
        if (_wcsicmp(norm.c_str(), r.c_str()) == 0) return true;
    }
    return false;
}

bool HasMacDockInstallMarker(const std::wstring& dir) {
    return install_root::Inspect(NormalizeDirPathForCompare(dir))==install_root::Kind::Existing;
}

#ifndef MACDOCK_UNINSTALLER_ONLY
std::wstring EnsureSafeInstallSubdir(const std::wstring& dir, bool pickedFolder=false) {
    namespace fs = std::filesystem;
    const auto norm=NormalizeDirPathForCompare(dir);
    if (norm.empty() || IsForbiddenSystemInstallDir(norm)) return {};
    const auto leaf=fs::path(norm).filename().wstring();
    const bool named=_wcsicmp(leaf.c_str(),L"MacDock")==0;
    const bool protectedRoot=IsUnsafeCleanRootDir(norm);
    const auto kind=protectedRoot ? install_root::Kind::Occupied : install_root::Inspect(norm);
    if (kind==install_root::Kind::Blocked) return {};
    if (kind==install_root::Kind::Existing ||
        (kind==install_root::Kind::Available && (!pickedFolder||named))) return norm;
    // Never chase a stack of occupied directories. Confirm the single child
    // too: a parent chosen by the user is not permission to overwrite notes.
    if (named) return {};
    const auto child=(fs::path(norm)/L"MacDock").wstring();
    if (IsUnsafeCleanRootDir(child) || IsForbiddenSystemInstallDir(child) ||
        !install_root::CanUse(install_root::Inspect(child))) return {};
    return child;
}
#endif

std::wstring ReadRegStr(HKEY root, const wchar_t* subKey, const wchar_t* valName) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return {};
    wchar_t buf[1024]{};
    DWORD cb = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    std::wstring res;
    if (RegQueryValueExW(k, valName, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        const size_t maxChars = ARRAYSIZE(buf) - 1;
        const size_t writtenChars = std::min<size_t>(cb / sizeof(wchar_t), maxChars);
        buf[writtenChars] = L'\0';
        buf[maxChars] = L'\0';
        res = buf;
    }
    RegCloseKey(k);
    return res;
}

#ifndef MACDOCK_UNINSTALLER_ONLY
void WriteRegString(HKEY root, const wchar_t* subKey, const wchar_t* name, const std::wstring& val) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}

DWORD ReadRegDword(HKEY root,const wchar_t* subKey,const wchar_t* name) {
    DWORD value{}, bytes=sizeof(value);
    if (RegGetValueW(root,subKey,name,RRF_RT_REG_DWORD,nullptr,&value,&bytes)!=ERROR_SUCCESS ||
        bytes!=sizeof(value)) return 0; // all checked metadata values must be nonzero
    return value;
}

void WriteRegDword(HKEY root, const wchar_t* subKey, const wchar_t* name, DWORD val) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(k);
    }
}

std::wstring QueryExeFileVersion(const std::wstring& path) {
    VS_FIXEDFILEINFO info{};
    if (!package_version::Read(path,info)) return {};
    auto text=package_version::Triplet(info);
    if (const WORD build=LOWORD(info.dwFileVersionLS)) text+=L"."+std::to_wstring(build);
    return text;
}
#endif

#ifndef MACDOCK_UNINSTALLER_ONLY
// Keep a stable key for each installed copy. Missing, occupied and
// inaccessible are different states. A verified matching slot still works
// when a different, unreadable slot prevents us from altering shared state.
const wchar_t* ChooseRegistration(const std::wstring& dir,bool& keepShared) {
    const wchar_t* current=nullptr;
    const wchar_t* available=nullptr;
    bool opaque=false;
    keepShared=false;
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* slot:{kUninstallKey,kAlternateUninstallKey}) {
            HKEY handle=nullptr;
            const auto status=RegOpenKeyExW(root,slot,0,KEY_QUERY_VALUE,&handle);
            if (status==ERROR_FILE_NOT_FOUND || status==ERROR_PATH_NOT_FOUND) {
                if (root==HKEY_CURRENT_USER && !available) available=slot;
                continue;
            }
            if (status==ERROR_SUCCESS) RegCloseKey(handle);
            const auto location=status==ERROR_SUCCESS?
                TrimPathQuotes(ReadRegStr(root,slot,L"InstallLocation")):std::wstring{};
            if (location.empty()) {
                if(root==HKEY_CURRENT_USER) opaque=true;
                keepShared=true;
            } else if (upgrade_guard::SamePath(location,dir)) {
                if (root==HKEY_CURRENT_USER) {
                    if(current) return nullptr;
                    current=slot;
                }
            } else keepShared=true;
        }
    }
    return current ? current : (opaque ? nullptr : available);
}

bool ExistingForPreferences(const std::wstring& dir) {
    if (!HasMacDockInstallMarker(dir)) return false;
    const auto main=(std::filesystem::path(dir)/L"MacDock.exe");
    if (GetFileAttributesW(main.c_str())!=INVALID_FILE_ATTRIBUTES) return true;
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE})
        for (const auto* slot:{kUninstallKey,kAlternateUninstallKey})
            if (upgrade_guard::SamePath(dir,TrimPathQuotes(ReadRegStr(root,slot,L"InstallLocation"))))
                return true; // registered partial repair, not an orphaned uninstaller
    return false;
}
#endif

std::wstring DetectExistingInstallDir() {
    std::wstring loc;
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* slot:{kUninstallKey,kAlternateUninstallKey}) {
            loc=TrimPathQuotes(ReadRegStr(root,slot,L"InstallLocation"));
            if (!loc.empty() && HasMacDockInstallMarker(loc)) return loc;
        }
    }
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* key:{kLegacyInnoKey,kLegacyInnoGuid}) {
            loc=TrimPathQuotes(ReadRegStr(root,key,L"InstallLocation"));
            if(!loc.empty() && HasMacDockInstallMarker(loc)) return loc;
        }
    }
    // 卸载后再重装时，读取持久保留的历史安装目录，确保用户自定义盘符路径与关联配置 100% 延续！
    loc = TrimPathQuotes(ReadRegStr(HKEY_CURRENT_USER, kAppSettingsKey, L"LastInstallLocation"));
    if (!loc.empty()) return loc;
    return KnownFolder(FOLDERID_LocalAppData) + L"\\Programs\\MacDock";
}

#ifndef MACDOCK_UNINSTALLER_ONLY
std::wstring DetectInstalledVersion(const std::wstring& existing) {
    if (!IsValidLocalInstallPathFormat(existing) || !ExistingForPreferences(existing)) return {};
    const std::wstring existingExe = existing + L"\\MacDock.exe";
    std::wstring v;
    if (install_root::ProductFile(existingExe,L"MacDock.exe")) {
        v = QueryExeFileVersion(existingExe);
        if (!v.empty()) return v;
    }
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* key:{kUninstallKey,kAlternateUninstallKey,kLegacyInnoKey,kLegacyInnoGuid}) {
            if (!upgrade_guard::SamePath(existing,TrimPathQuotes(ReadRegStr(root,key,L"InstallLocation")))) continue;
            v=ReadRegStr(root,key,L"DisplayVersion");
            if (!v.empty()) return v;
        }
    }
    return {};
}
#endif

void AppendUniquePath(std::vector<std::wstring>& list, const std::wstring& path) {
    if (path.empty()) return;
    for (const auto& existing : list) {
        if (_wcsicmp(existing.c_str(), path.c_str()) == 0) return;
    }
    list.push_back(path);
}

bool WaitSingleInstanceMutexFree(DWORD maxWaitMs) {
    const ULONGLONG start=GetTickCount64();
    for (;;) {
        HANDLE lock=OpenMutexW(SYNCHRONIZE,FALSE,L"Local\\MacDockSingleInstanceMutex");
        if (!lock) {
            const DWORD error=GetLastError();
            if (error==ERROR_FILE_NOT_FOUND) return true;
            // A departing elevated copy may remain briefly inaccessible.
            // Never treat access denial (or elapsed time) as evidence of absence.
            if (error!=ERROR_ACCESS_DENIED) return false;
        } else CloseHandle(lock);
        const auto elapsed=GetTickCount64()-start;
        if (elapsed>=maxWaitMs) return false;
        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(80,maxWaitMs-elapsed)));
    }
}

bool RemoveOrStageFileForOverwrite(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    auto missing=[](DWORD err) {return err==ERROR_FILE_NOT_FOUND || err==ERROR_PATH_NOT_FOUND;};
    if (attrs==INVALID_FILE_ATTRIBUTES) return missing(GetLastError());
    if (attrs & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    // A locked file isn't an uninstall success. Do not rename or schedule a
    // delayed deletion that might later affect a reinstalled copy. Retain the
    // repair registration and report the actual file until it can be removed.
    if (DeleteFileW(path.c_str())) return true;
    return missing(GetLastError());
}

struct SetupExitAdapter {
    struct Process {
        HANDLE handle{};
        Process(const Process&)=delete;
        Process& operator=(const Process&)=delete;
        explicit Process(HANDLE value):handle(value){}
        explicit operator bool() const {return handle!=nullptr;}
        ~Process(){if(handle) CloseHandle(handle);}
    };
    static const wchar_t* Class(bool island) {
        return island?L"MacDockStandaloneIslandWindow":L"MacDockRenderWindow";
    }
    static BOOL CALLBACK CollectOne(HWND wnd,LPARAM raw) {
        wchar_t name[128]{};
        if (!GetClassNameW(wnd,name,ARRAYSIZE(name))) return TRUE;
        const bool island=wcscmp(name,Class(true))==0;
        if (!island && wcscmp(name,Class(false))!=0) return TRUE;
        DWORD pid{};
        if(!GetWindowThreadProcessId(wnd,&pid) || !pid) return TRUE;
        auto& out=*reinterpret_cast<std::vector<upgrade_guard::Candidate>*>(raw);
        try {out.push_back({wnd,pid,island});} catch (...) {return FALSE;}
        return TRUE;
    }
    bool Collect(std::vector<upgrade_guard::Candidate>& out) const {
        return EnumWindows(CollectOne,reinterpret_cast<LPARAM>(&out))!=FALSE;
    }
    bool IsSelf(DWORD pid) const {return pid==GetCurrentProcessId();}
    bool Gone() const {return GetLastError()==ERROR_INVALID_PARAMETER;}
    Process Open(DWORD pid) const {
        return Process(OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid));
    }
    bool StartedBeforeSetup(const Process& process) const {
        FILETIME requested{}, setup{}, ended{}, kernel{}, user{};
        return GetProcessTimes(process.handle,&requested,&ended,&kernel,&user) &&
               GetProcessTimes(GetCurrentProcess(),&setup,&ended,&kernel,&user) &&
               CompareFileTime(&requested,&setup)<=0;
    }
    std::wstring Image(const Process& process) const {
        std::wstring path(32768,L'\0');
        DWORD len=static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(process.handle,0,path.data(),&len)) return {};
        path.resize(len);
        return path;
    }
    bool Matches(const upgrade_guard::Candidate& c) const {
        DWORD pid{};
        wchar_t cls[128]{};
        return GetClassNameW(c.window,cls,ARRAYSIZE(cls)) && wcscmp(Class(c.island),cls)==0 &&
               GetWindowThreadProcessId(c.window,&pid) && pid==c.pid;
    }
    bool Request(const upgrade_guard::Candidate& c) const {
        return PostMessageW(c.window,WM_CLOSE,0,0)!=FALSE;
    }
    ULONGLONG Now() const {return GetTickCount64();}
    upgrade_guard::ExitState Wait(const Process& p,DWORD ms) const {
        switch(WaitForSingleObject(p.handle,ms)) {
            case WAIT_OBJECT_0:return upgrade_guard::ExitState::Exited;
            case WAIT_TIMEOUT:return upgrade_guard::ExitState::Running;
            default:return upgrade_guard::ExitState::Unknown;
        }
    }
};

upgrade_guard::Stop StopRunningMacDock(const std::wstring& selectedDir,DWORD parentPid) {
    SetupExitAdapter os;
    return upgrade_guard::CloseSelected(selectedDir,parentPid,os);
}

// 只移除发行清单中的附属文件，用户放进同一目录的其他文件由用户保留。
void RemoveBundledFiles(const std::filesystem::path& root, std::vector<std::wstring>* failed) {
    namespace fs = std::filesystem;
    const wchar_t* paths[] = {
#include "BundledFiles.inc"
    };
    std::vector<fs::path> dirs;
    for (const auto* name : paths) {
        const fs::path rel(name);
        bool mayRemove = true;
        fs::path current = root;
        for (const auto& component : rel.parent_path()) {
            current /= component;
            const DWORD attrs = GetFileAttributesW(current.c_str());
            // A directory name in the manifest can now be an unrelated ordinary file.
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
                (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                if (attrs == INVALID_FILE_ATTRIBUTES) {
                    const auto err=GetLastError();
                    if (failed && err!=ERROR_FILE_NOT_FOUND && err!=ERROR_PATH_NOT_FOUND)
                        failed->push_back(current.wstring());
                }
                mayRemove = false;
                break;
            }
            dirs.push_back(current);
        }
        if (!mayRemove) continue;
        const auto file = root / rel;
        const auto type=GetFileAttributesW(file.c_str());
        if (type!=INVALID_FILE_ATTRIBUTES && (type & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))
            continue; // never interpret a link or a directory as a package file
        if (type!=INVALID_FILE_ATTRIBUTES && DeleteFileW(file.c_str())) continue;
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) continue;
        if (failed) failed->push_back(file.wstring());
    }
    std::sort(dirs.rbegin(), dirs.rend());
    dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
    for (const auto& dir : dirs) {
        const auto type=GetFileAttributesW(dir.c_str());
        if (type!=INVALID_FILE_ATTRIBUTES && (type & FILE_ATTRIBUTE_DIRECTORY) &&
            !(type & FILE_ATTRIBUTE_REPARSE_POINT)) RemoveDirectoryW(dir.c_str()); // empty directories only
    }
}

void CleanInstallDirectoryFiles(const std::wstring& dir, bool* outSelfMatchedOldUninst = nullptr,
                                std::vector<std::wstring>* outFailedFiles = nullptr,
                                const std::function<bool()>& commitRegistration = {}) {
    const std::wstring normDir = NormalizeDirPathForCompare(dir);
    if (normDir.empty()) return;

    wchar_t selfPathRaw[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfPathRaw, ARRAYSIZE(selfPathRaw));
    const std::wstring selfPathNorm = NormalizeDirPathForCompare(selfPathRaw);

    const std::filesystem::path dirPath(normDir);
    const auto attrs=GetFileAttributesW(dirPath.c_str());
    if (attrs==INVALID_FILE_ATTRIBUTES) {
        const auto err=GetLastError();
        if (outFailedFiles && err!=ERROR_FILE_NOT_FOUND && err!=ERROR_PATH_NOT_FOUND)
            outFailedFiles->push_back(normDir);
        return;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (outFailedFiles) outFailedFiles->push_back(normDir);
        return;
    }

    // 必须在移除 MacDock.exe / MacDock-Uninstall.exe 之前判定目录安全属性与归属标记（BUG-P0-16）
    const bool unsafeRoot = IsUnsafeCleanRootDir(normDir);
    const bool hasMacDockMarker = HasMacDockInstallMarker(normDir);
    std::vector<std::wstring> localFailures;
    if (!outFailedFiles) outFailedFiles=&localFailures;
    if (!hasMacDockMarker || unsafeRoot) {
        outFailedFiles->push_back(normDir);
        return;
    }
    const auto mainExe=(dirPath / L"MacDock.exe").wstring();
    const auto oldUninst=(dirPath / L"MacDock-Uninstall.exe").wstring();
    const bool isSelf=upgrade_guard::SamePath(selfPathNorm,oldUninst);

    // Pin the two verified files before touching package data. Do not rely
    // on a path-only delete after removing the repair registration. A busy
    // or read-only marker must leave a retryable, recognizable installation.
    struct MarkerLease {
        HANDLE h=INVALID_HANDLE_VALUE;
        bool pending=false;
        ~MarkerLease(){Cancel();Finish();}
        bool Acquire(const std::wstring& path) {
            h=CreateFileW(path.c_str(),DELETE|FILE_READ_ATTRIBUTES,FILE_SHARE_READ,
                          nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if(h==INVALID_HANDLE_VALUE) return install_root::Missing(GetLastError());
            BY_HANDLE_FILE_INFORMATION info{};
            return GetFileInformationByHandle(h,&info) &&
                !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                            FILE_ATTRIBUTE_READONLY));
        }
        bool Plan() {
            if(h==INVALID_HANDLE_VALUE) return true;
            FILE_DISPOSITION_INFO dispose{TRUE};
            pending=SetFileInformationByHandle(h,FileDispositionInfo,&dispose,sizeof(dispose))!=FALSE;
            return pending;
        }
        bool Cancel() {
            if(!pending) return true;
            FILE_DISPOSITION_INFO keep{FALSE};
            if(!SetFileInformationByHandle(h,FileDispositionInfo,&keep,sizeof(keep))) return false;
            pending=false;
            return true;
        }
        void Finish() {
            pending=false;
            if(h!=INVALID_HANDLE_VALUE) CloseHandle(h);
            h=INVALID_HANDLE_VALUE;
        }
    } mainLease,uninstallLease;
    if (commitRegistration) {
        if (!mainLease.Acquire(mainExe)) outFailedFiles->push_back(mainExe);
        if (!isSelf && !uninstallLease.Acquire(oldUninst)) outFailedFiles->push_back(oldUninst);
        if (!outFailedFiles->empty()) return;
        if (!isSelf && mainLease.h==INVALID_HANDLE_VALUE && uninstallLease.h==INVALID_HANDLE_VALUE) {
            outFailedFiles->push_back(normDir);
            return;
        }
    }
    // Retain the registered repair entry point if any package file still
    // needs attention. Remove the two recognition markers last.
    RemoveBundledFiles(dirPath, outFailedFiles);
    // Never use filesystem::remove for type-specific cleanup: a directory named
    // README.md or a text file named tools does not belong to the package.
    for (auto name:{L"README.md",L"CHANGELOG.md",L"LICENSE",L"THIRD_PARTY_NOTICES.md"}) {
        const auto file=dirPath/name;
        const auto type=GetFileAttributesW(file.c_str());
        if (type!=INVALID_FILE_ATTRIBUTES && (type & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))
            continue;
        if (type!=INVALID_FILE_ATTRIBUTES && DeleteFileW(file.c_str())) continue;
        const auto err=GetLastError();
        if (outFailedFiles && err!=ERROR_FILE_NOT_FOUND && err!=ERROR_PATH_NOT_FOUND)
            outFailedFiles->push_back(file.wstring());
    }
    if (!outFailedFiles->empty()) return;
    if (commitRegistration) {
        // Check both dispositions before unregistering. No delayed deletes
        // by path. Cancel on these same open handles if either file or the
        // final ownership check fails; report rollback failures separately.
        if (!mainLease.Plan()) outFailedFiles->push_back(mainExe);
        else if (!uninstallLease.Plan()) outFailedFiles->push_back(oldUninst);
        else if (!commitRegistration())
            outFailedFiles->push_back(L"MacDock 卸载登记：请核对登记位置及权限后重试。");
        if (!outFailedFiles->empty()) {
            if (!uninstallLease.Cancel()) outFailedFiles->push_back(L"无法撤销卸载器移除，请原址修复。");
            if (!mainLease.Cancel()) outFailedFiles->push_back(L"无法撤销主程序移除，请原址修复。");
            return;
        }
        mainLease.Finish();
        uninstallLease.Finish();
    } else {
        if (!RemoveOrStageFileForOverwrite(mainExe)) {
            outFailedFiles->push_back(mainExe);
            return;
        }
        if (!isSelf && !RemoveOrStageFileForOverwrite(oldUninst)) {
            outFailedFiles->push_back(oldUninst);
            return;
        }
    }
    if (isSelf && outSelfMatchedOldUninst) *outSelfMatchedOldUninst=true;
    RemoveDirectoryW(dirPath.c_str()); // only succeeds if the installation directory is empty
}

std::wstring RegisteredTargetForRemoval(const std::wstring& expected = {}) {
    for (HKEY key:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE})
    for (const auto* slot:{kUninstallKey,kAlternateUninstallKey}) {
        auto registered=NormalizeDirPathForCompare(TrimPathQuotes(ReadRegStr(key,slot,L"InstallLocation")));
        if (registered.empty() || (!expected.empty() && !upgrade_guard::SamePath(expected,registered)) ||
            IsUnsafeCleanRootDir(registered) || !HasMacDockInstallMarker(registered)) continue;
#ifdef MACDOCK_UNINSTALLER_ONLY
        wchar_t self[MAX_PATH*2]{};
        const auto length=GetModuleFileNameW(nullptr,self,ARRAYSIZE(self));
        if (!length || length>=ARRAYSIZE(self) ||
            !upgrade_guard::SamePath(registered,std::filesystem::path(self).parent_path().wstring())) continue;
#endif
        return registered;
    }
    return {};
}

// Do not take a missing/opaque registration for proof that a global task,
// shortcut or cache is ours. Uninstall a verified copy independently from
// any decision about shared state, especially on mixed HKCU/HKLM installs.
bool LegacySharesDirectory(const std::wstring& selected) {
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* key:{kLegacyInnoKey,kLegacyInnoGuid}) {
            if (upgrade_guard::SamePath(selected,TrimPathQuotes(ReadRegStr(root,key,L"InstallLocation"))))
                return true;
        }
    }
    return false;
}

bool MayCleanShared(const std::wstring& selected) {
    std::vector<std::wstring> locations;
    for(HKEY root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE}) {
        for (const auto* subkey:{kUninstallKey,kAlternateUninstallKey,kLegacyInnoKey,kLegacyInnoGuid}) {
            HKEY key=nullptr;
            auto code=RegOpenKeyExW(root,subkey,0,KEY_QUERY_VALUE,&key);
            if(code==ERROR_FILE_NOT_FOUND || code==ERROR_PATH_NOT_FOUND) continue;
            if(code!=ERROR_SUCCESS) return false;
            RegCloseKey(key);
            if (subkey!=kUninstallKey && subkey!=kAlternateUninstallKey) return false; // legacy owns its startup item and shortcuts
            locations.push_back(TrimPathQuotes(ReadRegStr(root,subkey,L"InstallLocation")));
        }
    }
    SetupExitAdapter os;
    std::vector<upgrade_guard::Candidate> windows;
    if(!os.Collect(windows)) return false;
    for (const auto& w:windows) {
        auto process=os.Open(w.pid);
        if (!process) {if(os.Gone()) continue;return false;}
        if(os.Wait(process,0)==upgrade_guard::ExitState::Exited) continue;
        if(!upgrade_guard::OwnedBy(selected,os.Image(process),w.island)) return false;
    }
    return upgrade_guard::ExclusiveInstall(selected,locations,false);
}

bool LinkOwnedOrAbsent(const std::wstring& path,const std::wstring& exe) {
    using Microsoft::WRL::ComPtr;
    auto attributes=GetFileAttributesW(path.c_str());
    if(attributes==INVALID_FILE_ATTRIBUTES){
        auto err=GetLastError();
        return err==ERROR_FILE_NOT_FOUND || err==ERROR_PATH_NOT_FOUND;
    }
    if(attributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&link))) ||
        FAILED(link.As(&file)) || FAILED(file->Load(path.c_str(),STGM_READ))) return false;
    std::vector<wchar_t> raw(32768);
    return link->GetPath(raw.data(),static_cast<int>(raw.size()),nullptr,SLGP_RAWPATH)==S_OK &&
           upgrade_guard::SamePath(raw.data(),exe);
}

bool RemoveOwnLinks(const std::wstring& selected) {
    bool ok=true;
    for(const auto& id:{FOLDERID_Desktop,FOLDERID_Programs}) {
        const auto parent=QueryKnownFolderNoCreate(id);
        if(parent.empty()) {ok=false;continue;}
        auto path=parent+L"\\MacDock.lnk";
        if (!LinkOwnedOrAbsent(path,selected+L"\\MacDock.exe")) {ok=false;continue;}
        if (!DeleteFileW(path.c_str())) {
            auto err=GetLastError();
            if (err!=ERROR_FILE_NOT_FOUND && err!=ERROR_PATH_NOT_FOUND) ok=false;
        }
    }
    return ok;
}

void RemoveRegisteredInstallation(const std::wstring& selected,
                                  bool* outSelfMatchedOldUninst,
                                  std::vector<std::wstring>* outFailedFiles) {
    std::vector<std::wstring> failures;
    if (!outFailedFiles) outFailedFiles=&failures;
    struct Binding {HKEY root;const wchar_t* sub;};
    std::vector<Binding> owned;
    auto matches=[&](HKEY root,const wchar_t* sub) {
        return upgrade_guard::SamePath(TrimPathQuotes(ReadRegStr(root,sub,L"InstallLocation")),selected);
    };
    for (auto root:{HKEY_CURRENT_USER,HKEY_LOCAL_MACHINE})
        for (const auto* sub:{kUninstallKey,kAlternateUninstallKey})
            if (matches(root,sub)) owned.push_back({root,sub});
    if (owned.empty()) {
        outFailedFiles->push_back(L"无法核实当前安装登记，未删除程序文件。");
        return;
    }
    // Metadata must still identify the selected installation at commit.
    // Never recursively delete unrecognized child keys. Keep both executable
    // markers on an unreadable, changed or denied registration.
    CleanInstallDirectoryFiles(selected,outSelfMatchedOldUninst,outFailedFiles,[&] {
        for (const auto& item:owned) if (!matches(item.root,item.sub)) return false;
        for (const auto& item:owned) {
            if (!matches(item.root,item.sub) || RegDeleteKeyW(item.root,item.sub)!=ERROR_SUCCESS)
                return false;
        }
        return true;
    });
}

bool MayChangeScheduledTask(ITaskFolder* root,BSTR taskName,const std::wstring& exe) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IRegisteredTask> current;
    auto result=root->GetTask(taskName,&current);
    if (result==HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result==HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) return true;
    if (FAILED(result)|| !current) return false;
    ComPtr<ITaskDefinition> task;
    ComPtr<IActionCollection> actions;
    ComPtr<IAction> action;
    ComPtr<IExecAction> exec;
    LONG count{};
    if(FAILED(current->get_Definition(&task)) || !task || FAILED(task->get_Actions(&actions)) || !actions ||
       FAILED(actions->get_Count(&count)) || count!=1 || FAILED(actions->get_Item(1,&action)) || !action ||
       FAILED(action.As(&exec)) || !exec) return false;
    BSTR path{};
    const bool allowed=SUCCEEDED(exec->get_Path(&path)) && path &&
                       upgrade_guard::AllowStartupMutation(exe,std::wstring(path,SysStringLen(path)));
    SysFreeString(path);
    return allowed;
}
bool ConfigureScheduledAutoStart(const std::wstring& rawExePath, bool enable) {
    // 路径规范化（BUG-24）：消除 D:\\MacDock\MacDock.exe 双反斜杠
    const std::wstring exePath =
        rawExePath.empty() ? std::wstring{} : std::filesystem::path(rawExePath).lexically_normal().wstring();
    if(upgrade_guard::Normal(exePath).empty()) return false;
    // A shared Run value may belong to a different installation.
    HKEY kRun = nullptr;
    wchar_t command[2048]{};
    DWORD bytes=sizeof(command);
    auto rc=RegGetValueW(HKEY_CURRENT_USER,kRunKey,L"MacDock",RRF_RT_REG_SZ|RRF_RT_REG_EXPAND_SZ|RRF_NOEXPAND,
                         nullptr,command,&bytes);
    const bool existingRun=rc==ERROR_SUCCESS;
    if (existingRun && !upgrade_guard::AllowStartupMutation(exePath,command)) return false;
    if (!existingRun && rc!=ERROR_PATH_NOT_FOUND && rc!=ERROR_FILE_NOT_FOUND) return false;

    ITaskService* svc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskService,
                                reinterpret_cast<void**>(&svc))) ||
        !svc) {
        if (enable &&
            RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &kRun,
                            nullptr) == ERROR_SUCCESS) {
            const std::wstring cmd = L"\"" + exePath + L"\"";
            RegSetValueExW(kRun, L"MacDock", 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                           static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(kRun);
        }
        return false;
    }

    VARIANT empty{};
    VariantInit(&empty);
    bool ok = false;
    if (SUCCEEDED(svc->Connect(empty, empty, empty, empty))) {
        ITaskFolder* root = nullptr;
        BstrGuard rootPath(L"\\");
        if (SUCCEEDED(svc->GetFolder(rootPath.p, &root)) && root) {
            BstrGuard taskName(kTaskName);
            if (!MayChangeScheduledTask(root,taskName.p,exePath)) {
                root->Release();
                svc->Release();
                return false;
            }
            // TASK_CREATE_OR_UPDATE replaces an owned entry atomically. Do
            // not erase a working task before confirming the new definition.
            const HRESULT hrDel = enable ? S_OK : root->DeleteTask(taskName.p, 0);
            const bool deletedOrAbsent =
                SUCCEEDED(hrDel) || hrDel == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
                hrDel == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);

            if (enable && !exePath.empty()) {
                ITaskDefinition* task = nullptr;
                if (SUCCEEDED(svc->NewTask(0, &task)) && task) {
                    IRegistrationInfo* regInfo = nullptr;
                    if (SUCCEEDED(task->get_RegistrationInfo(&regInfo)) && regInfo) {
                        BstrGuard author(kPublisher);
                        BstrGuard desc(L"MacDock 桌面组件，登录时启动");
                        regInfo->put_Author(author.p);
                        regInfo->put_Description(desc.p);
                        regInfo->Release();
                    }

                    ITaskSettings* settings = nullptr;
                    if (SUCCEEDED(task->get_Settings(&settings)) && settings) {
                        settings->put_StartWhenAvailable(VARIANT_TRUE);
                        settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
                        settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
                        settings->put_AllowDemandStart(VARIANT_TRUE);
                        settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
                        settings->put_Priority(4);
                        BstrGuard zeroLimit(L"PT0S");
                        settings->put_ExecutionTimeLimit(zeroLimit.p);
                        settings->Release();
                    }

                    ITriggerCollection* triggers = nullptr;
                    if (SUCCEEDED(task->get_Triggers(&triggers)) && triggers) {
                        ITrigger* trig = nullptr;
                        if (SUCCEEDED(triggers->Create(TASK_TRIGGER_LOGON, &trig)) && trig) {
                            ILogonTrigger* logon = nullptr;
                            if (SUCCEEDED(trig->QueryInterface(IID_ILogonTrigger,
                                                               reinterpret_cast<void**>(&logon))) &&
                                logon) {
                                BstrGuard safeDelay(L"PT3S");
                                logon->put_Delay(safeDelay.p);
                                std::wstring fullUser;
                                HANDLE tok = nullptr;
                                if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) && tok) {
                                    BYTE tbuf[256]{};
                                    DWORD rlen = 0;
                                    if (GetTokenInformation(tok, TokenUser, tbuf, sizeof(tbuf), &rlen)) {
                                        const auto* tu = reinterpret_cast<const TOKEN_USER*>(tbuf);
                                        wchar_t uname[128]{};
                                        wchar_t udom[128]{};
                                        DWORD cn = ARRAYSIZE(uname), cd = ARRAYSIZE(udom);
                                        SID_NAME_USE su = SidTypeUnknown;
                                        if (LookupAccountSidW(nullptr, tu->User.Sid, uname, &cn, udom, &cd, &su) &&
                                            uname[0] != L'\0') {
                                            fullUser = (udom[0] != L'\0') ? (std::wstring(udom) + L"\\" + uname)
                                                                          : std::wstring(uname);
                                        }
                                    }
                                    CloseHandle(tok);
                                }
                                if (fullUser.empty()) {
                                    wchar_t userBuf[256]{};
                                    DWORD uLen = ARRAYSIZE(userBuf);
                                    if (GetUserNameW(userBuf, &uLen) && uLen > 1) fullUser = userBuf;
                                }
                                if (!fullUser.empty()) {
                                    BstrGuard userId(fullUser.c_str());
                                    logon->put_UserId(userId.p);
                                }
                                logon->Release();
                            }
                            trig->Release();
                        }
                        triggers->Release();
                    }

                    IActionCollection* actions = nullptr;
                    if (SUCCEEDED(task->get_Actions(&actions)) && actions) {
                        IAction* act = nullptr;
                        if (SUCCEEDED(actions->Create(TASK_ACTION_EXEC, &act)) && act) {
                            IExecAction* exec = nullptr;
                            if (SUCCEEDED(act->QueryInterface(IID_IExecAction,
                                                              reinterpret_cast<void**>(&exec))) &&
                                exec) {
                                BstrGuard pathB(exePath.c_str());
                                const std::wstring workDir =
                                    std::filesystem::path(exePath).parent_path().wstring();
                                BstrGuard dirB(workDir.c_str());
                                exec->put_Path(pathB.p);
                                exec->put_WorkingDirectory(dirB.p);
                                exec->Release();
                            }
                            act->Release();
                        }
                        actions->Release();
                    }

                    auto registerWithLevel = [&](TASK_RUNLEVEL_TYPE rl) -> bool {
                        IPrincipal* principal = nullptr;
                        if (SUCCEEDED(task->get_Principal(&principal)) && principal) {
                            principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
                            principal->put_RunLevel(rl);
                            principal->Release();
                        }
                        IRegisteredTask* regTask = nullptr;
                        const HRESULT hr = root->RegisterTaskDefinition(
                            taskName.p, task, TASK_CREATE_OR_UPDATE, empty, empty,
                            TASK_LOGON_INTERACTIVE_TOKEN, empty, &regTask);
                        if (regTask) regTask->Release();
                        return SUCCEEDED(hr);
                    };

                    // 对齐桌面 explorer.exe 真实完整性级别：普通 UAC 桌面优先 TASK_RUNLEVEL_LUA，
                    // Win10 IoT Enterprise LTSC 内置 Administrator (explorer >= High Integrity) 优先 TASK_RUNLEVEL_HIGHEST，
                    // 杜绝 LUA 降权触发 UIPI 导致无法隐藏 Shell_TrayWnd（BUG-15），且始终与 explorer 保持同权使 OLE 拖拽 100% 畅通！
                    bool preferHighest = false;
                    {
                        HWND shellHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
                        if (!shellHwnd) shellHwnd = GetShellWindow();
                        DWORD shellPid = 0;
                        if (shellHwnd) GetWindowThreadProcessId(shellHwnd, &shellPid);
                        if (shellPid != 0) {
                            if (HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid)) {
                                HANDLE hTok = nullptr;
                                if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok) && hTok) {
                                    DWORD len = 0;
                                    GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &len);
                                    if (len > 0) {
                                        std::vector<uint8_t> buf(len);
                                        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
                                        if (GetTokenInformation(hTok, TokenIntegrityLevel, til, len, &len) &&
                                            til->Label.Sid) {
                                            const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
                                            if (subCnt > 0 &&
                                                *GetSidSubAuthority(til->Label.Sid, subCnt - 1) >=
                                                    SECURITY_MANDATORY_HIGH_RID) {
                                                preferHighest = true;
                                            }
                                        }
                                    }
                                    CloseHandle(hTok);
                                }
                                CloseHandle(hProc);
                            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                                preferHighest = true;
                            }
                        }
                    }
                    const TASK_RUNLEVEL_TYPE firstRl = preferHighest ? TASK_RUNLEVEL_HIGHEST : TASK_RUNLEVEL_LUA;
                    const TASK_RUNLEVEL_TYPE secondRl = preferHighest ? TASK_RUNLEVEL_LUA : TASK_RUNLEVEL_HIGHEST;
                    ok = registerWithLevel(firstRl);
                    if (!ok) ok = registerWithLevel(secondRl);
                    task->Release();
                }

                if (!ok &&
                    RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr,
                                    &kRun, nullptr) == ERROR_SUCCESS) {
                    const std::wstring cmd = L"\"" + exePath + L"\"";
                    RegSetValueExW(kRun, L"MacDock", 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                                   static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
                    RegCloseKey(kRun);
                }
            } else {
                ok = deletedOrAbsent;
            }
            root->Release();
        }
    }
    svc->Release();
    if(ok && existingRun) {
        // Confirm the observed value again after the task operation.
        wchar_t now[2048]{};
        DWORD size=sizeof(now);
        rc=RegGetValueW(HKEY_CURRENT_USER,kRunKey,L"MacDock",RRF_RT_REG_SZ|RRF_RT_REG_EXPAND_SZ|RRF_NOEXPAND,
                        nullptr,now,&size);
        if(rc==ERROR_FILE_NOT_FOUND || rc==ERROR_PATH_NOT_FOUND) return true;
        if(rc!=ERROR_SUCCESS || size!=bytes || std::wstring_view(now)!=command) return false;
        rc=RegDeleteKeyValueW(HKEY_CURRENT_USER,kRunKey,L"MacDock");
        if (rc!=ERROR_SUCCESS && rc!=ERROR_FILE_NOT_FOUND) return false;
    }
    return ok;
}

#ifndef MACDOCK_UNINSTALLER_ONLY
bool CreateShortcut(const std::wstring& lnkPath, const std::wstring& targetExe, const std::wstring& desc) {
    if (!LinkOwnedOrAbsent(lnkPath,targetExe)) return false;
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                reinterpret_cast<void**>(&link))) ||
        !link) {
        return false;
    }
    link->SetPath(targetExe.c_str());
    const std::wstring dir = std::filesystem::path(targetExe).parent_path().wstring();
    link->SetWorkingDirectory(dir.c_str());
    link->SetDescription(desc.c_str());
    link->SetIconLocation(targetExe.c_str(), 0);

    IPersistFile* pf = nullptr;
    bool ok = false;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && pf) {
        ok = SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
        pf->Release();
    }
    link->Release();
    return ok;
}

DWORD ComputeDirectorySizeKb(const std::wstring& dirPath) {
    uint64_t totalBytes = 0;
    std::error_code iterEc;
    const std::filesystem::recursive_directory_iterator end;
    for (auto it = std::filesystem::recursive_directory_iterator(std::filesystem::path(dirPath), iterEc);
         !iterEc && it != end; it.increment(iterEc)) {
        std::error_code opEc;
        if (it->is_regular_file(opEc) && !opEc) {
            const auto sz = it->file_size(opEc);
            if (!opEc) totalBytes += static_cast<uint64_t>(sz);
        }
    }
    const uint64_t kb = (totalBytes + 1023ULL) / 1024ULL;
    return static_cast<DWORD>(std::clamp<uint64_t>(kb, 1024ULL, 1048576ULL));
}

bool ExtractPayloadArchive(HINSTANCE hInst, const std::wstring& installDir, std::wstring& outError,
                           DWORD parentPid,
                           const flagship_ui::ProgressCallback& onProgress = {}) {
    auto report = [&](int pct, const std::wstring& stage) {
        if (onProgress) onProgress(pct, stage);
    };
    report(28, L"正在读取内置安装包数据与校验完整性…");
    HRSRC res = FindResourceW(hInst, MAKEINTRESOURCEW(kResPayload), RT_RCDATA);
    if (!res) {
        outError = L"安装包内部资源缺失";
        return false;
    }
    HGLOBAL loaded = LoadResource(hInst, res);
    if (!loaded) {
        outError = L"无法载入安装包资源";
        return false;
    }
    const void* data = LockResource(loaded);
    const DWORD size = SizeofResource(hInst, res);
    if (!data || size == 0) {
        outError = L"安装包内置数据为空";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(installDir), ec);

    // 1. 使用内置 miniz 从 PE 内存资源同步流式解压至同盘干净暂存子目录（零临时 zip、零外部 tar.exe、零异步轮询！）
    const auto suffix = std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    const std::wstring stagingDir = installDir + L"\\_staging_" + suffix;
    if (ec || !std::filesystem::create_directory(stagingDir, ec)) {
        outError = L"无法创建安装暂存目录，请检查可用空间和写入权限。\n" + installDir;
        return false;
    }

    report(34, L"正在内置同步解压核心渲染引擎、4K 壁纸与辅助组件…");
    std::wstring zipErr;
    install_tx::StageReceipts receipts(stagingDir);
    auto finish=[&](bool result) {
        if(!receipts.Cleanup()) outError+=L"\n暂存目录内有无法核实或已更改的项目，已保留：\n"+stagingDir;
        return result;
    };
    const bool extractedOk = miniz_extract::ExtractZipFromMemory(
        data, static_cast<size_t>(size), stagingDir, zipErr,
        [&](size_t done, size_t total, const std::wstring& leaf) {
            if (onProgress && total > 0 && (done == 1 || done == total || (done % 4) == 0)) {
                const int pct = 34 + static_cast<int>((done * 30) / total);
                onProgress(std::min(64, pct), L"正在解压：" + leaf);
            }
        },[&](const std::filesystem::path& file,HANDLE h){return receipts.CaptureWritten(file,h);});

    auto versionsMatch = [](const std::wstring& dir) {
        return package_version::MatchesFile(dir + L"\\MacDock.exe", kVersion) &&
               package_version::MatchesFile(dir + L"\\MacDock-Uninstall.exe", kVersion) &&
               package_version::MatchesFile(dir + L"\\tools\\DynamicIsland\\MacDockIsland.exe", kVersion);
    };
    if (!extractedOk || !versionsMatch(stagingDir)) {
        outError = zipErr.empty() ? L"安装包解压或组件版本校验失败，旧版未更改。" : zipErr;
        return finish(false);
    }
    // One stable per-target marker prevents concurrent transactions. A
    // left-over rollback tree means an interrupted update, not disposable data.
    const auto backup=installDir+L"\\_rollback_421";
    if (std::filesystem::exists(backup,ec) || ec) {
        outError=L"有未核对的上次升级备份。请先保存并按回滚说明处理，旧版未更改。\n"+backup;
        return finish(false);
    }
    // Check all three actual target files before asking anybody to exit.
    // The version shown on the first page is not a transaction receipt.
    namespace fs=std::filesystem;
    std::map<fs::path,install_tx::detail::Stamp> prior;
    for (const auto* relative:{L"MacDock.exe",L"MacDock-Uninstall.exe",L"tools\\DynamicIsland\\MacDockIsland.exe"}) {
        const auto path=fs::path(installDir)/relative;
        const auto incoming=fs::path(stagingDir)/relative;
        auto& receipt=prior[path];
        outError=L"无法核对当前程序组件，请关闭占用程序或选择新的空目录。未请求退出，未替换文件。\n"+path.wstring();
        if (!install_tx::detail::PlainParents(path,installDir)) return finish(false);
        install_tx::detail::FileHandle hold{CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,
            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
        if (hold.value==INVALID_HANDLE_VALUE) {
            if (install_tx::detail::Missing(GetLastError())) continue;
            return finish(false);
        }
        VS_FIXEDFILEINFO original{},next{};
        if (!install_tx::detail::Describe(hold.value,receipt) ||
            !install_root::ProductFile(path,path.filename().c_str()) ||
            !package_version::Read(path.wstring(),original) ||
            !package_version::Read(incoming.wstring(),next)) return finish(false);
        if (!package_version::AllowsReplacement(original,next)) {
            outError=L"所选目录包含更新的程序组件。未请求退出或覆盖；如需回退，请保留原目录和对应配置，按回滚说明操作。";
            return finish(false);
        }
    }
    outError.clear();
    report(64,L"新版组件已校验，正在请求目标安装目录下的旧版正常退出…");
    const auto status=StopRunningMacDock(installDir,parentPid);
    if (status!=upgrade_guard::Stop::Ready) {
        outError=upgrade_guard::Explain(status);
        return finish(false);
    }
    const bool deployed = install_tx::Deploy(stagingDir, installDir, backup, outError, [&] {
        report(86, L"正在校验主程序、灵动岛和卸载组件…");
        return versionsMatch(installDir);
    }, [&](size_t done, size_t total) {
        if (done == total || done % 4 == 0)
            report(65 + static_cast<int>(done * 19 / total), L"正在更新程序文件并保留原有设置…");
    },&receipts,&prior);
    return finish(deployed);
}
#endif

// Desktop state belongs to the running client. Its normal-exit path and
// watchdog already restore resources for which they hold ownership receipts.
// A standalone uninstaller cannot infer prior preferences from a hidden window,
// a backup file, or a rule name, and must not reset unrelated system settings.

#ifndef MACDOCK_UNINSTALLER_ONLY
// Do not turn an uncertain remote handoff into a second launch, nor
// silently start a desktop application with the installer's elevated token.
bool CanLaunchDirectly() {
    HANDLE token=nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)) return false;
    DWORD size{};
    TOKEN_ELEVATION value{};
    const bool ordinary=GetTokenInformation(token,TokenElevation,&value,sizeof(value),&size) &&
                        size==sizeof(value) && value.TokenIsElevated==0;
    CloseHandle(token);
    return ordinary;
}
bool LaunchTargetReady(const std::wstring& exe,const std::wstring& workDir) {
    return upgrade_guard::OwnedBy(workDir,exe,false) && install_root::PlainChain(workDir) &&
           install_root::ProductFile(exe,L"MacDock.exe") &&
           package_version::MatchesFile(exe,kVersion) && WaitSingleInstanceMutexFree(0);
}
bool LaunchUnelevatedOrFallback(const std::wstring& exe, const wchar_t* args, const std::wstring& workDir,
                                bool& uncertain) {
    uncertain=false;
    if (!LaunchTargetReady(exe,workDir)) return false;
    bool launched=false,attempted=false,invalidated=false;
    IShellWindows* shellWindows = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                   IID_PPV_ARGS(&shellWindows))) &&
        shellWindows) {
        VARIANT vEmpty{};
        VariantInit(&vEmpty);
        long hwnd = 0;
        IDispatch* disp = nullptr;
        if (SUCCEEDED(shellWindows->FindWindowSW(&vEmpty, &vEmpty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp)) &&
            disp) {
            IServiceProvider* sp = nullptr;
            if (SUCCEEDED(disp->QueryInterface(IID_PPV_ARGS(&sp))) && sp) {
                IShellBrowser* browser = nullptr;
                if (SUCCEEDED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) && browser) {
                    IShellView* view = nullptr;
                    if (SUCCEEDED(browser->QueryActiveShellView(&view)) && view) {
                        IDispatch* bgDisp = nullptr;
                        if (SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&bgDisp))) && bgDisp) {
                            IShellFolderViewDual* sfv = nullptr;
                            if (SUCCEEDED(bgDisp->QueryInterface(IID_PPV_ARGS(&sfv))) && sfv) {
                                IDispatch* appDisp = nullptr;
                                if (SUCCEEDED(sfv->get_Application(&appDisp)) && appDisp) {
                                    IShellDispatch2* shellDisp2 = nullptr;
                                    if (SUCCEEDED(appDisp->QueryInterface(IID_PPV_ARGS(&shellDisp2))) && shellDisp2) {
                                        BstrGuard fileB(exe.c_str());
                                        VARIANT vArgs{}, vDir{}, vOp{}, vShow{};
                                        VariantInit(&vArgs);
                                        VariantInit(&vDir);
                                        VariantInit(&vOp);
                                        VariantInit(&vShow);
                                        if (args && *args) {
                                            vArgs.vt = VT_BSTR;
                                            vArgs.bstrVal = SysAllocString(args);
                                        }
                                        if (!workDir.empty()) {
                                            vDir.vt = VT_BSTR;
                                            vDir.bstrVal = SysAllocString(workDir.c_str());
                                        }
                                        vOp.vt = VT_BSTR;
                                        vOp.bstrVal = SysAllocString(L"open");
                                        vShow.vt = VT_I4;
                                        vShow.lVal = SW_SHOWNORMAL;

                                        if (fileB.p && vOp.bstrVal && (!(args && *args) || vArgs.bstrVal) &&
                                            vDir.bstrVal) {
                                            invalidated=!LaunchTargetReady(exe,workDir);
                                            if (!invalidated) {
                                                attempted=true;
                                                launched=shellDisp2->ShellExecute(fileB.p,vArgs,vDir,vOp,vShow)==S_OK;
                                            }
                                        }

                                        VariantClear(&vArgs);
                                        VariantClear(&vDir);
                                        VariantClear(&vOp);
                                        VariantClear(&vShow);
                                        shellDisp2->Release();
                                    }
                                    appDisp->Release();
                                }
                                sfv->Release();
                            }
                            bgDisp->Release();
                        }
                        view->Release();
                    }
                    browser->Release();
                }
                sp->Release();
            }
            disp->Release();
        }
        shellWindows->Release();
    }

    if (attempted) {
        uncertain=!launched;
        return launched;
    }
    if (invalidated || !CanLaunchDirectly() || !LaunchTargetReady(exe,workDir)) return false;
    const HINSTANCE rc = ShellExecuteW(nullptr, L"open", exe.c_str(), (args && *args) ? args : nullptr,
                                       workDir.empty() ? nullptr : workDir.c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(rc) > 32;
}
bool TryLaunchInstalled(flagship_ui::InstallOutcome& out,bool notifyUpgrade,DWORD waitMs) {
    if (out.launchRequested) return true;
    if (out.launchUnconfirmed || !out.ok) return false;
    if (!WaitSingleInstanceMutexFree(waitMs)) {
        out.launchIssue=L"已有 MacDock 实例或无法确认单实例锁已释放。未启动另一份，请先检查运行中的版本。";
        return false;
    }
    const auto* args=(out.replacing || notifyUpgrade)?L"--upgrade-notify":nullptr;
    out.launchRequested=LaunchUnelevatedOrFallback(out.targetExe,args,out.finalInstallDir,out.launchUnconfirmed);
    if (out.launchRequested) out.launchIssue.clear();
    else out.launchIssue=out.launchUnconfirmed
        ? L"已尝试提交启动请求，未获明确结果。请先核对已运行的程序，勿重复启动。"
        : L"未能安全发出启动请求。请先检查是否已有实例、当前权限和安装目录中的版本。";
    return out.launchRequested;
}
#endif

struct ComThreadGuard {
    HRESULT hr = E_FAIL;
    ComThreadGuard() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComThreadGuard() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComThreadGuard(const ComThreadGuard&) = delete;
    ComThreadGuard& operator=(const ComThreadGuard&) = delete;
};

bool NeedsAdminElevationForUninstall(const std::wstring& selected,bool exclusive) {
    if (IsUserAnAdmin()) return false;

    // 不因同类名窗口存在而请求提权。仅检查本次卸载所需的文件和登记权限。
    // 2. 检测安装目录是否无写权限（如 Program Files）
    const std::vector<std::wstring> checkDirs{selected};
    for (const auto& d : checkDirs) {
        if (d.empty() || GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        wchar_t probe[MAX_PATH * 2]{};
        _snwprintf_s(probe, ARRAYSIZE(probe), _TRUNCATE, L"%s\\.macdock_uninst_probe_%lu.tmp",
                     d.c_str(), static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_ACCESS_DENIED) return true;
        } else {
            CloseHandle(h);
        }
    }

    // 3. 检测是否存在高权计划任务或 HKLM 卸载项
    for (const auto* slot:{kUninstallKey,kAlternateUninstallKey})
        if(upgrade_guard::SamePath(TrimPathQuotes(ReadRegStr(HKEY_LOCAL_MACHINE,slot,L"InstallLocation")),
                                   selected)) return true;
    if(!exclusive) return false;
    ITaskService* svc = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskService,
                                   reinterpret_cast<void**>(&svc))) &&
        svc) {
        VARIANT empty{};
        VariantInit(&empty);
        if (SUCCEEDED(svc->Connect(empty, empty, empty, empty))) {
            ITaskFolder* root = nullptr;
            BstrGuard rootPath(L"\\");
            if (SUCCEEDED(svc->GetFolder(rootPath.p, &root)) && root) {
                IRegisteredTask* existing = nullptr;
                BstrGuard tName(kTaskName);
                if (SUCCEEDED(root->GetTask(tName.p, &existing)) && existing) {
                    ITaskDefinition* def = nullptr;
                    bool highest = false;
                    if (SUCCEEDED(existing->get_Definition(&def)) && def) {
                        IPrincipal* prin = nullptr;
                        if (SUCCEEDED(def->get_Principal(&prin)) && prin) {
                            TASK_RUNLEVEL_TYPE rl = TASK_RUNLEVEL_LUA;
                            if (SUCCEEDED(prin->get_RunLevel(&rl)) && rl == TASK_RUNLEVEL_HIGHEST) highest = true;
                            prin->Release();
                        }
                        def->Release();
                    }
                    existing->Release();
                    if (highest) {
                        root->Release();
                        svc->Release();
                        return true;
                    }
                }
                root->Release();
            }
        }
        svc->Release();
    }
    return false;
}

int RunUninstall(HINSTANCE hInst, bool silent, bool cliCleanCache, bool isElevatedHelper,
                 const std::wstring& expected) {
    // Freeze the directory during confirmation too; a refreshed registration
    // must never reinterpret confirmation of installation A as permission for B.
    if (isElevatedHelper && expected.empty()) return 2;
    const auto confirmed=RegisteredTargetForRemoval(expected);
    auto doActualUninstall = [isElevatedHelper,confirmed](bool cleanCache) -> flagship_ui::UninstallOutcome {
        ComThreadGuard comGuard;
        flagship_ui::UninstallOutcome outcome{};

        const auto selected=confirmed.empty()?std::wstring{}:RegisteredTargetForRemoval(confirmed);
        if (selected.empty()) {
            outcome.ok=false;
            outcome.warningMessage=L"该目录不是已登记的安装位置。未清理任何已安装版本、快捷方式或个人配置。";
            return outcome;
        }

        // 受保护目录 / 高权计划任务按需申请一次 UAC 提权执行卸载。
        const bool single=MayCleanShared(selected);
        if (!isElevatedHelper && NeedsAdminElevationForUninstall(selected,single)) {
            wchar_t selfPath[MAX_PATH * 2]{};
            if (GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath)) > 0) {
                std::wstring params = L"/uninstall /S /elevated-helper";
                if (cleanCache) params += L" /clean-cache";
                params += L" /progress-pid=" + std::to_wstring(GetCurrentProcessId());
                params += L" /D=\"" + selected + L"\"";
                SHELLEXECUTEINFOW sei{sizeof(sei)};
                sei.fMask = SEE_MASK_NOCLOSEPROCESS;
                sei.lpVerb = L"runas";
                sei.lpFile = selfPath;
                sei.lpParameters = params.c_str();
                sei.nShow = SW_HIDE;
                if (ShellExecuteExW(&sei) && sei.hProcess) {
                    if(WaitForSingleObject(sei.hProcess,90000)!=WAIT_OBJECT_0) {
                        CloseHandle(sei.hProcess);
                        outcome.ok=false;
                        outcome.warningMessage=L"未确认卸载助手退出；请先等待文件处理结束，不要重复卸载。";
                        return outcome;
                    }
                    DWORD code = 1;
                    GetExitCodeProcess(sei.hProcess, &code);
                    CloseHandle(sei.hProcess);
                    if (code == 0 || code==3) {
                        if (code==3) {
                            outcome.warningMessage=L"部分共享设置、缓存或正在运行的卸载器已保留。关闭后若未重装，请核对安装目录。\n"+selected;
                        }
                        outcome.ok = true;
                        return outcome;
                    }
                    outcome.ok = false;
                    if (code==4) {
                        outcome.warningMessage=L"授权账号或原卸载会话无法核对，未操作不同账号或其他安装。";
                        return outcome;
                    }
                    outcome.warningMessage = L"管理员提权卸载未能完全清理部分组件（错误码 " + std::to_wstring(code) +
                                             L"）。请核对目标程序是否已关闭及安装目录权限。";
                    return outcome;
                }
                if (GetLastError() == ERROR_CANCELLED) {
                    outcome.ok = false;
                    outcome.warningMessage =
                        L"检测到受保护安装目录或高权计划任务需要管理员权限移除，您取消了 UAC 授权提示。";
                    return outcome;
                }
            }
            outcome.ok=false;
            outcome.warningMessage=L"无法确认卸载助手已启动，未继续处理安装目录。";
            return outcome;
        }

        const auto status=StopRunningMacDock(selected,0);
        if (status!=upgrade_guard::Stop::Ready) {
            outcome.ok=false;
            outcome.warningMessage=upgrade_guard::Explain(status);
            return outcome;
        }
        const bool hasLegacy=LegacySharesDirectory(selected);
        const bool exclusive=single && !hasLegacy && MayCleanShared(selected);
        bool selfMatchedOldUninst = false;
        std::vector<std::wstring> failedFiles;
        RemoveRegisteredInstallation(selected,&selfMatchedOldUninst,&failedFiles);
        const bool taskCleaned=!exclusive || !failedFiles.empty() ||
            ConfigureScheduledAutoStart(selected+L"\\MacDock.exe",false);
        const bool linksCleaned=!exclusive || !failedFiles.empty() || RemoveOwnLinks(selected);

        if (exclusive && cleanCache && failedFiles.empty()) {
            const auto local=QueryKnownFolderNoCreate(FOLDERID_LocalAppData);
            if(local.empty() || !local_cache::Clean(std::filesystem::path(local)/L"MacDock",selected)) {
                outcome.warningMessage=L"部分可再生成的缓存无法确认或正在使用，已保留。个人配置与历史未清理。";
            }
        }
        if (hasLegacy) {
            outcome.warningMessage=L"同目录还有旧版安装登记。仅处理本次组件，包括共用的主程序；"
                                   L"旧版卸载器、旧版登记和共享设置未动。请先核对目录，勿直接运行旧版卸载器。";
        } else if (!exclusive) {
            outcome.warningMessage=L"可能存在其他安装或运行中的实例。本次仅处理所选目录和登记，"
                                   L"已保留共享的开机项、快捷方式、缓存和桌面状态。";
        }

        if (selfMatchedOldUninst && failedFiles.empty()) {
            // Do not queue a name-based delete for a still-running uninstaller:
            // that pathname may already belong to a new install after restart.
            if (!outcome.warningMessage.empty()) outcome.warningMessage+=L"\n";
            outcome.warningMessage+=L"保留了正在运行的 MacDock-Uninstall.exe。关闭后若未重装，可手动移除该文件。\n"+selected;
        }

        if (!failedFiles.empty() || !taskCleaned || !linksCleaned) {
            outcome.ok = false;
            std::wstring msg=outcome.warningMessage;
            if(!msg.empty()) msg+=L"\n";
            msg+=L"以下项目归属不明或未能完全清理，请核对文件占用或目录权限：\n";
            if(!linksCleaned) msg+=L"• 桌面或开始菜单快捷方式\n";
            if (!taskCleaned) msg += L"• 开机计划任务 MacDockAutoStart（可能需要管理员权限删除）\n";
            for (size_t i = 0; i < failedFiles.size() && i < 3; ++i) {
                msg += L"• " + failedFiles[i] + L"\n";
            }
            outcome.warningMessage = std::move(msg);
        }
        return outcome;
    };

    if (silent) {
        const auto res = doActualUninstall(cliCleanCache);
        return !res.ok ? 1 : res.warningMessage.empty() ? 0 : 3;
    }

    flagship_ui::FlagshipUninstallerWindow win(hInst, kResAppIcon, kResIconPng, kVersion, {},
                                               doActualUninstall);
    return win.Run();
}

#ifndef MACDOCK_UNINSTALLER_ONLY
std::wstring FormatFreeSpaceLabel(const std::wstring& dirPath, bool& outInvalid) {
    outInvalid = false;
    std::wstring probe = TrimPathQuotes(dirPath);
    if (!probe.empty() && !IsValidLocalInstallPathFormat(probe)) {
        outInvalid = true;
        return L"⚠ 仅支持本地磁盘绝对路径（例如 D:\\MacDock），不支持相对路径或网络 UNC 路径";
    }
    if (!probe.empty() && IsForbiddenSystemInstallDir(NormalizeDirPathForCompare(probe))) {
        outInvalid = true;
        return L"⚠ 出于系统安全保护，禁止安装到 Windows / System32 系统目录";
    }
    if (probe.size() >= 2 && probe[1] == L':') {
        const std::wstring root = probe.substr(0, 2) + L"\\";
        ULARGE_INTEGER avail{}, total{};
        if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, nullptr)) {
            const double freeMiB = static_cast<double>(avail.QuadPart) / (1024.0 * 1024.0);
            const bool low = freeMiB < 0.08 * 1024.0;
            outInvalid = low; // Warning only. Extraction verifies actual write success.
            wchar_t buf[160]{};
            if (freeMiB < 1024.0) {
                swprintf_s(buf, L"目标盘 (%s) 可用 %.0f MiB · %s", probe.substr(0, 2).c_str(),
                           freeMiB, low ? L"空间偏少，请先释放空间" : L"升级需额外临时空间");
            } else {
                swprintf_s(buf, L"目标盘 (%s) 可用 %.1f GiB · 升级需额外临时空间",
                           probe.substr(0, 2).c_str(), freeMiB / 1024.0);
            }
            return buf;
        }
    }
    outInvalid = true;
    return L"可用空间未知，请核对本地目录及临时空间。";
}

bool ValidateAndNormalizeInstallDir(const std::wstring& rawDir, std::wstring& outNormalized, std::wstring& outReason) {
    outNormalized.clear();
    outReason.clear();
    if (!IsValidLocalInstallPathFormat(rawDir)) {
        outReason = L"请输入有效的本地磁盘安装路径（例如 D:\\MacDock），不支持相对路径或网络 UNC 路径。";
        return false;
    }
    std::wstring chosen = NormalizeDirPathForCompare(rawDir);
    if (IsForbiddenSystemInstallDir(chosen)) {
        outReason = L"出于系统安全保护，禁止将 MacDock 安装到 Windows / System32 / SysWOW64 系统目录中。";
        return false;
    }
    chosen = EnsureSafeInstallSubdir(chosen);
    if (chosen.empty() || !IsValidLocalInstallPathFormat(chosen) || IsForbiddenSystemInstallDir(chosen)) {
        outReason = L"所选位置或 MacDock 子目录已有其他内容、存在重定向或无法核对。请使用空白本地目录或原 MacDock 安装目录。";
        return false;
    }
    outNormalized = std::move(chosen);
    return true;
}

bool PickInstallFolderDialog(HWND owner, std::wstring& ioPath, std::wstring& outWarn) {
    outWarn.clear();
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                reinterpret_cast<void**>(&dlg))) ||
        !dlg) {
        return false;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const std::wstring dlgTitle = std::wstring(L"选择 MacDock v") + kVersion + L" 安装目录";
    dlg->SetTitle(dlgTitle.c_str());

    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR raw = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) && raw) {
                std::wstring chosen = TrimPathQuotes(raw);
                CoTaskMemFree(raw);
                if (!chosen.empty()) {
                    const std::wstring norm = NormalizeDirPathForCompare(chosen);
                    if (!IsValidLocalInstallPathFormat(chosen)) {
                        outWarn = L"仅支持安装至本地磁盘路径（例如 D:\\MacDock），不支持网络 UNC 或相对路径。";
                    } else if (IsForbiddenSystemInstallDir(norm)) {
                        outWarn = L"出于系统安全保护，禁止安装到 Windows / System32 系统目录，请改选其他目录。";
                    } else {
                        auto target=EnsureSafeInstallSubdir(norm,true);
                        if (target.empty()) outWarn = L"该位置或 MacDock 子目录已被其他内容占用、重定向或无法核对。请选择空白本地目录。";
                        else { ioPath=std::move(target);ok=true; }
                    }
                }
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

// 检测当前 asInvoker 进程在目标目录安装或替换旧版高权限残留时是否需要按需申请一次 UAC 提权
bool NeedsAdminElevationForInstall(const std::wstring& normInstallDir) {
    if (IsUserAnAdmin()) return false;

    // 用户可手动关闭受保护的旧进程，安装器不申请终止进程的权限。
    // 2) 检测目标安装目录（或其最近已存在的父目录）是否无写权限（如 C:\Program Files\MacDock）
    std::filesystem::path probeDir(normInstallDir);
    std::error_code ec;
    while (!probeDir.empty() && !std::filesystem::exists(probeDir, ec)) {
        const auto parent = probeDir.parent_path();
        if (parent == probeDir) break;
        probeDir = parent;
    }
    if (!probeDir.empty()) {
        wchar_t testFile[MAX_PATH * 2]{};
        _snwprintf_s(testFile, ARRAYSIZE(testFile), _TRUNCATE, L"%s\\.macdock_write_probe_%lu.tmp",
                     probeDir.wstring().c_str(), static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE hProbe = CreateFileW(testFile, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (hProbe == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_ACCESS_DENIED) return true;
        } else {
            CloseHandle(hProbe);
        }
    }

    // 3) 检测是否存在旧版管理员级计划任务且当前普通令牌无权覆盖
    ITaskService* svc = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskService,
                                   reinterpret_cast<void**>(&svc))) &&
        svc) {
        VARIANT empty{};
        VariantInit(&empty);
        if (SUCCEEDED(svc->Connect(empty, empty, empty, empty))) {
            ITaskFolder* root = nullptr;
            BstrGuard rootPath(L"\\");
            if (SUCCEEDED(svc->GetFolder(rootPath.p, &root)) && root) {
                IRegisteredTask* existing = nullptr;
                BstrGuard tName(kTaskName);
                if (SUCCEEDED(root->GetTask(tName.p, &existing)) && existing) {
                    ITaskDefinition* def = nullptr;
                    bool oldWasHighest = false;
                    if (SUCCEEDED(existing->get_Definition(&def)) && def) {
                        IPrincipal* prin = nullptr;
                        if (SUCCEEDED(def->get_Principal(&prin)) && prin) {
                            TASK_RUNLEVEL_TYPE rl = TASK_RUNLEVEL_LUA;
                            if (SUCCEEDED(prin->get_RunLevel(&rl)) && rl == TASK_RUNLEVEL_HIGHEST) {
                                oldWasHighest = true;
                            }
                            prin->Release();
                        }
                        def->Release();
                    }
                    existing->Release();
                    if (oldWasHighest) {
                        root->Release();
                        svc->Release();
                        return true;
                    }
                }
                root->Release();
            }
        }
        svc->Release();
    }
    return false;
}

struct SetupProgressShared {
    volatile LONG seq;
    volatile LONG pct;
    wchar_t stage[160];
    volatile LONG done;
    volatile LONG ok;
    wchar_t errorMsg[512];
    wchar_t warningMsg[256];
};

std::wstring BuildSetupProgressMapName(DWORD hostPid) {
    return L"Local\\MacDockSetupProg_" + std::to_wstring(hostPid);
}

bool RunElevatedInstallHelper(const flagship_ui::InstallRequest& req, const std::wstring& normInstallDir,
                              DWORD parentPid, const flagship_ui::ProgressCallback& onProgress,
                              std::wstring& outErr, std::wstring& outWarning,bool& helperPending) {
    wchar_t selfPath[MAX_PATH * 2]{};
    if (GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath)) == 0) {
        outErr = L"无法定位安装程序自身路径以请求管理员授权。";
        return false;
    }

    const DWORD progHostPid = GetCurrentProcessId();
    // Same user only. Never publish status to all authenticated accounts.
    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     sizeof(SetupProgressShared), BuildSetupProgressMapName(progHostPid).c_str());
    if (hMap && GetLastError()==ERROR_ALREADY_EXISTS) {
        CloseHandle(hMap);
        outErr=L"已有同一安装会话的进度通道，请确认先前安装已结束。";
        return false;
    }
    SetupProgressShared* shm =
        hMap ? reinterpret_cast<SetupProgressShared*>(
                   MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SetupProgressShared)))
             : nullptr;
    if (shm) {
        ZeroMemory(shm, sizeof(SetupProgressShared));
    }

    std::wstring params = L"/S /elevated-helper /nolaunch";
    if (req.keepStartup) params += L" /keep-startup";
    else if (!req.autoStart) params += L" /noautostart";
    if (!req.createShortcuts) params += L" /noshortcuts";
    if (parentPid != 0) params += L" /parent-pid=" + std::to_wstring(parentPid);
    params += L" /progress-pid=" + std::to_wstring(progHostPid);
    params += L" /D=\"" + normInstallDir + L"\"";

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = selfPath;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD err = GetLastError();
        if (shm) UnmapViewOfFile(shm);
        if (hMap) CloseHandle(hMap);
        outErr = (err == ERROR_CANCELLED)
                     ? L"该目录或旧版高权组件需要管理员授权才能写入，您取消了 UAC 授权提示（也可改选默认用户目录免授权安装）。"
                     : L"无法启动管理员授权安装子进程。";
        return false;
    }

    LONG lastSeq = 0;
    const ULONGLONG started=GetTickCount64();
    ULONGLONG lastUpdate=started;
    bool slowNoticeShown = false;
    while (true) {
        const DWORD wr = WaitForSingleObject(sei.hProcess, 60);
        if (shm) {
            const LONG curSeq = InterlockedCompareExchange(&shm->seq, 0, 0);
            if (curSeq != lastSeq) {
                lastSeq = curSeq;
                lastUpdate = GetTickCount64();
                slowNoticeShown = false;
                const int pct = std::clamp(static_cast<int>(InterlockedCompareExchange(&shm->pct, 0, 0)), 1, 99);
                wchar_t stageCopy[160]{};
                wcsncpy_s(stageCopy, shm->stage, ARRAYSIZE(stageCopy)-1);
                if (onProgress && stageCopy[0] != L'\0') {
                    onProgress(pct, stageCopy);
                }
            }
        }
        if (wr == WAIT_OBJECT_0) break;
        // 不要在替换文件或回滚途中强制终止工作进程。
        const auto now=GetTickCount64();
        if (wr == WAIT_FAILED || upgrade_guard::Stalled(now-started,now-lastUpdate)) {
            helperPending=true;
            if (shm) UnmapViewOfFile(shm);
            if (hMap) CloseHandle(hMap);
            CloseHandle(sei.hProcess);
            outErr=L"安装助手尚未确认退出。请等待其完成并检查版本，切勿再次安装。";
            return false;
        }
        if (!slowNoticeShown && onProgress && GetTickCount64() - lastUpdate >= 180000ULL) {
            const int pct = shm ? std::clamp(static_cast<int>(InterlockedCompareExchange(&shm->pct, 0, 0)), 1, 99) : 16;
            onProgress(pct, L"安装时间较长，请检查系统提示并等待文件处理完成，勿重复安装。");
            slowNoticeShown = true;
        }
    }

    DWORD exitCode = 1;
    GetExitCodeProcess(sei.hProcess, &exitCode);
    CloseHandle(sei.hProcess);

    std::wstring childErr;
    const bool receipt = shm && shm->done && shm->ok;
    if (shm) {
        if (exitCode != 0 && shm->errorMsg[0] != L'\0') {
            childErr.assign(shm->errorMsg,wcsnlen_s(shm->errorMsg,ARRAYSIZE(shm->errorMsg)));
        }
        if (exitCode == 0 && shm->done && shm->ok) {
            outWarning.assign(shm->warningMsg, wcsnlen_s(shm->warningMsg, ARRAYSIZE(shm->warningMsg)));
        }
        UnmapViewOfFile(shm);
    }
    if (hMap) CloseHandle(hMap);

    if (exitCode != 0) {
        if (exitCode==4) {
            outErr=L"无法核对授权账号和原安装会话。请用同一账号授权，或改选无需提权的用户目录。";
            return false;
        }
        outErr = childErr.empty()
                     ? (L"管理员提权安装子进程未能完成文件部署（错误码 " + std::to_wstring(exitCode) + L"）。")
                     : childErr;
        return false;
    }
    if (!package_version::MatchesFile(normInstallDir+L"\\MacDock.exe",kVersion) ||
        !package_version::MatchesFile(normInstallDir+L"\\MacDock-Uninstall.exe",kVersion) ||
        !package_version::MatchesFile(normInstallDir+L"\\tools\\DynamicIsland\\MacDockIsland.exe",kVersion)) {
        outErr=L"安装助手返回后，所选目录的组件版本未通过复核，未启动客户端。";
        return false;
    }
    if(!receipt) outWarning=L"助手返回成功，组件已核对，但缺少安装回执，请复核快捷方式和开机设置。";
    return true;
}

flagship_ui::InstallOutcome ExecuteFullInstall(HINSTANCE hInst, const flagship_ui::InstallRequest& req,
                                               DWORD parentPid,
                                               bool allowOnDemandElevation = true,
                                               const flagship_ui::ProgressCallback& onProgress = {},
                                               DWORD progressPipePid = 0) {
    ComThreadGuard comGuard;
    flagship_ui::InstallOutcome out;

    HANDLE hShmMap = nullptr;
    SetupProgressShared* shmOut = nullptr;
    if (progressPipePid != 0) {
        hShmMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, BuildSetupProgressMapName(progressPipePid).c_str());
        if (hShmMap) {
            shmOut = reinterpret_cast<SetupProgressShared*>(
                MapViewOfFile(hShmMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SetupProgressShared)));
        }
    }
    struct ShmGuard {
        HANDLE h = nullptr;
        SetupProgressShared* p = nullptr;
        ~ShmGuard() {
            if (p) UnmapViewOfFile(p);
            if (h) CloseHandle(h);
        }
    } shmGuard{hShmMap, shmOut};

    auto report = [&](int pct, const std::wstring& stage) {
        if (onProgress) onProgress(pct, stage);
        if (shmOut) {
            InterlockedExchange(&shmOut->pct, static_cast<LONG>(std::clamp(pct, 0, 100)));
            wcsncpy_s(shmOut->stage, stage.c_str(), _TRUNCATE);
            InterlockedIncrement(&shmOut->seq);
        }
    };
    auto failOut = [&](const std::wstring& err) -> flagship_ui::InstallOutcome {
        // Closing is cooperative; taskbar state belongs to the previous host.
        // A failed install is not permission to alter Explorer's regions.
        out.errorMessage = err;
        if (shmOut) {
            wcsncpy_s(shmOut->errorMsg, err.c_str(), _TRUNCATE);
            InterlockedExchange(&shmOut->ok, 0);
            InterlockedExchange(&shmOut->done, 1);
        }
        return out;
    };

    std::wstring installDir;
    std::wstring pathErr;
    if (!ValidateAndNormalizeInstallDir(req.installDir, installDir, pathErr)) {
        return failOut(pathErr);
    }
    if (!upgrade_guard::SamePath(req.installDir,installDir))
        return failOut(L"确认后安装位置发生变化，未自动改到其他目录。请重新选择安装位置。");

    const std::wstring targetExe = (std::filesystem::path(installDir) / L"MacDock.exe").lexically_normal().wstring();
    const std::wstring uninstallerExe =
        (std::filesystem::path(installDir) / L"MacDock-Uninstall.exe").lexically_normal().wstring();

    out.replacing=ExistingForPreferences(installDir);
    bool keepShared=false;
    const auto* chosenKey=ChooseRegistration(installDir,keepShared);
    if (!chosenKey) {
        return failOut(L"无法核实唯一可用的卸载登记。请核对当前用户的安装权限，选择原安装目录升级，"
                       L"或使用便携版。未替换程序文件。");
    }
    if (allowOnDemandElevation && NeedsAdminElevationForInstall(installDir)) {
        report(16, L"正在请求管理员权限以写入受保护目录或迁移旧版组件…");
        std::wstring elevErr;
        if (!RunElevatedInstallHelper(req, installDir, parentPid, onProgress, elevErr, out.warningMessage,out.helperPending)) {
            return failOut(elevErr);
        }
        report(100, out.warningMessage.empty() ? L"安装与版本校验已完成。" : L"程序文件已部署，部分项目需核对。");
        out.ok = true;
        out.finalInstallDir = installDir;
        out.targetExe = targetExe;
        return out;
    }

    std::wstring extractErr;
    if (!ExtractPayloadArchive(hInst, installDir, extractErr, parentPid, report)) {
        return failOut(extractErr.empty()
                           ? L"无法完成覆盖安装，请确认磁盘空间充足或检查安全软件拦截后重试。"
                           : extractErr);
    }

    if (!extractErr.empty()) out.warningMessage+=extractErr;
    report(89, L"正在校验独立轻量卸载组件…");
    if (GetFileAttributesW(uninstallerExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return failOut(L"目标目录缺少轻量卸载组件 MacDock-Uninstall.exe");
    }

    const auto* displayName=chosenKey==kUninstallKey ? L"MacDock" : L"MacDock（第二安装目录）";
    // The directory scan may take time. Re-check after it, not before it;
    // write the ownership and metadata before calling shortcut/task helpers.
    const DWORD actualEstimatedSizeKb = ComputeDirectorySizeKb(installDir);
    bool stillShared=false;
    if (ChooseRegistration(installDir,stillShared)!=chosenKey) {
        out.warningMessage+=L"部署期间安装登记有变化。未覆盖登记、快捷方式或开机项，请核对后在原目录重试。";
    } else {
        WriteRegString(HKEY_CURRENT_USER, chosenKey, L"InstallLocation", installDir);
        if (upgrade_guard::SamePath(ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"InstallLocation"),installDir)) {
            WriteRegString(HKEY_CURRENT_USER, chosenKey, L"DisplayName", displayName);
            WriteRegString(HKEY_CURRENT_USER, chosenKey, L"DisplayVersion", kVersion);
            WriteRegString(HKEY_CURRENT_USER, chosenKey, L"Publisher", kPublisher);
            WriteRegString(HKEY_CURRENT_USER, chosenKey, L"DisplayIcon", targetExe + L",0");
            WriteRegString(HKEY_CURRENT_USER, chosenKey, L"UninstallString",
                           L"\"" + uninstallerExe + L"\" /uninstall");
            WriteRegDword(HKEY_CURRENT_USER, chosenKey, L"EstimatedSize", actualEstimatedSizeKb);
            WriteRegDword(HKEY_CURRENT_USER, chosenKey, L"NoModify", 1);
            WriteRegDword(HKEY_CURRENT_USER, chosenKey, L"NoRepair", 1);
        }
        keepShared=keepShared||stillShared;
        if (keepShared) {
            out.warningMessage+=L"可能存在其他安装。已保留原来的快捷方式、开机项和默认目录。请核对安装路径后手动启动。";
        }
        const bool mayUpdateShared=!keepShared &&
            upgrade_guard::SamePath(ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"InstallLocation"),installDir);
        if (req.createShortcuts && mayUpdateShared) {
            report(92, L"正在创建桌面与开始菜单快捷方式…");
            const std::wstring desktopDir = KnownFolder(FOLDERID_Desktop);
            const std::wstring lnkDesc = std::wstring(L"MacDock v") + kVersion + L" - iOS 液态玻璃原生 macOS 桌面套件";
            const std::wstring programsDir = KnownFolder(FOLDERID_Programs);
            if (desktopDir.empty() || !CreateShortcut(desktopDir + L"\\MacDock.lnk", targetExe, lnkDesc.c_str()))
                out.warningMessage += L"桌面快捷方式未创建。";
            if (programsDir.empty() || !CreateShortcut(programsDir + L"\\MacDock.lnk", targetExe, lnkDesc.c_str()))
                out.warningMessage += L"开始菜单快捷方式未创建。";
            if (!desktopDir.empty()) {
                SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, desktopDir.c_str(), nullptr);
            }
            if (!programsDir.empty()) {
                SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, programsDir.c_str(), nullptr);
            }
        }

        report(95, L"正在配置开机零延迟计划任务与系统注册表…");
        if (mayUpdateShared && !req.keepStartup && !ConfigureScheduledAutoStart(targetExe, req.autoStart)) {
            out.warningMessage += L"请核对开机自启设置。";
        }

        // 持久记住用户选择的安装目录（卸载时不清理此项，确保卸载后重新安装仍默认回到原目录并无缝衔接原配置）
        if (mayUpdateShared) WriteRegString(HKEY_CURRENT_USER, kAppSettingsKey, L"LastInstallLocation", installDir);

        if (ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"DisplayVersion")!=kVersion ||
            !upgrade_guard::SamePath(ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"InstallLocation"),installDir) ||
            ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"UninstallString")!=L"\""+uninstallerExe+L"\" /uninstall" ||
            ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"DisplayName")!=displayName ||
            ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"Publisher")!=kPublisher ||
            ReadRegStr(HKEY_CURRENT_USER,chosenKey,L"DisplayIcon")!=targetExe+L",0" ||
            (!keepShared && !upgrade_guard::SamePath(ReadRegStr(HKEY_CURRENT_USER,kAppSettingsKey,L"LastInstallLocation"),installDir)) ||
            ReadRegDword(HKEY_CURRENT_USER,chosenKey,L"EstimatedSize")!=actualEstimatedSizeKb ||
            ReadRegDword(HKEY_CURRENT_USER,chosenKey,L"NoModify")!=1 ||
            ReadRegDword(HKEY_CURRENT_USER,chosenKey,L"NoRepair")!=1) {
            out.warningMessage+=L"程序文件已部署，但未能核实全部安装登记。请核对卸载入口、版本、位置和当前用户权限。";
        }
    }

    if (shmOut) {
        wcsncpy_s(shmOut->warningMsg, out.warningMessage.c_str(), _TRUNCATE);
        InterlockedExchange(&shmOut->ok, 1);
        InterlockedExchange(&shmOut->done, 1);
    }
    report(100, out.warningMessage.empty() ? L"安装与版本校验已完成。" : L"程序文件已部署，部分项目需核对。");
    out.ok = true;
    out.finalInstallDir = installDir;
    out.targetExe = targetExe;
    return out;
}
#endif

// A second account can approve UAC for a standard user. In that case the
// helper's HKCU, shortcuts, cache and scheduled tasks belong to a different
// person. Do not touch them. Inspect only the launcher's same-image local
// process and compare user identities in memory, without logging either SID.
bool SameInstallerAccount(DWORD ownerPid) {
    if (!ownerPid || ownerPid==GetCurrentProcessId()) return false;
    DWORD session{},ownerSession{};
    if (!ProcessIdToSessionId(ownerPid,&ownerSession) ||
        !ProcessIdToSessionId(GetCurrentProcessId(),&session) || session!=ownerSession) return false;
    struct Handle {
        HANDLE value{};
        ~Handle(){if(value) CloseHandle(value);}
    };
    Handle owner{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,ownerPid)};
    if (!owner.value || WaitForSingleObject(owner.value,0)!=WAIT_TIMEOUT) return false;
    wchar_t here[MAX_PATH*2]{},there[MAX_PATH*2]{};
    DWORD count=ARRAYSIZE(there);
    const auto len=GetModuleFileNameW(nullptr,here,ARRAYSIZE(here));
    if (!len || len>=ARRAYSIZE(here) || !QueryFullProcessImageNameW(owner.value,0,there,&count) ||
        !upgrade_guard::SamePath(here,there)) return false;
    Handle ownToken,ownerToken;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&ownToken.value) ||
        !OpenProcessToken(owner.value,TOKEN_QUERY,&ownerToken.value)) return false;
    alignas(TOKEN_USER) BYTE us[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};
    alignas(TOKEN_USER) BYTE caller[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE]{};
    DWORD bytes{};
    return GetTokenInformation(ownToken.value,TokenUser,us,sizeof(us),&bytes) &&
           GetTokenInformation(ownerToken.value,TokenUser,caller,sizeof(caller),&bytes) &&
           EqualSid(reinterpret_cast<TOKEN_USER*>(us)->User.Sid,reinterpret_cast<TOKEN_USER*>(caller)->User.Sid) &&
           WaitForSingleObject(owner.value,0)==WAIT_TIMEOUT;
}

struct CliOptions {
    bool valid = true;
    bool silent = false;
    bool uninstall = false;
    bool cleanCache = false;
    bool notifyUpgrade = false;
    bool noLaunch = false;
    bool noAutoStart = false;
    bool noShortcuts = false;
    bool keepStartup = false;
    bool elevatedHelper = false;
    bool preview = false;
    std::wstring customDir;
    DWORD parentPid = 0;
    DWORD progressPid = 0;
};

// 按完整 token 精确解析命令行参数，避免裸子串匹配误伤自定义路径（BUG-P1-36）
CliOptions ParseCliOptions() {
    CliOptions opt;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) { opt.valid=false; return opt; }

    // A damaged explicit upgrade argument must not silently fall through to
    // a generic installation, a different installation root, or another PID.
    const auto parsePid = [](const std::wstring& tok, size_t key, DWORD& field) {
        if (field || tok.size()<=key+1 || tok[key]!=L'=') return false;
        DWORD value=0;
        for (size_t i=key+1; i<tok.size(); ++i) {
            if (tok[i]<L'0'||tok[i]>L'9') return false;
            const DWORD digit=static_cast<DWORD>(tok[i]-L'0');
            if (value>(MAXDWORD-digit)/10u) return false;
            value=value*10u+digit;
        }
        if (!value) return false;
        field=value;
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        const std::wstring tok = argv[i] ? std::wstring(argv[i]) : std::wstring{};
        if (tok.empty()) continue;

        if (_wcsicmp(tok.c_str(), L"/S") == 0) {
            opt.silent = true;
        } else if (_wcsicmp(tok.c_str(), L"/uninstall") == 0) {
            opt.uninstall = true;
        } else if (_wcsicmp(tok.c_str(), L"/clean-cache") == 0 || _wcsicmp(tok.c_str(), L"/CLEAN_CACHE") == 0) {
            opt.cleanCache = true;
        } else if (_wcsicmp(tok.c_str(), L"/upgrade-notify") == 0) {
            opt.notifyUpgrade = true;
        } else if (_wcsicmp(tok.c_str(), L"/nolaunch") == 0) {
            opt.noLaunch = true;
        } else if (_wcsicmp(tok.c_str(), L"/noautostart") == 0) {
            opt.noAutoStart = true;
        } else if (_wcsicmp(tok.c_str(), L"/keep-startup") == 0) {
            opt.keepStartup=true;
        } else if (_wcsicmp(tok.c_str(), L"/noshortcuts") == 0) {
            opt.noShortcuts = true;
        } else if (_wcsicmp(tok.c_str(), L"/elevated-helper") == 0) {
            opt.elevatedHelper = true;
        } else if (_wcsicmp(tok.c_str(), L"/preview") == 0) {
            opt.preview = true;
        } else if (_wcsnicmp(tok.c_str(), L"/D=", 3) == 0) {
            if (!opt.customDir.empty()) opt.valid=false;
            std::wstring val = tok.substr(3);
            while (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != L'/' && argv[i + 1][0] != L'-') {
                val += L' ';
                val += argv[++i];
            }
            opt.customDir = TrimPathQuotes(val);
            if (opt.customDir.empty()) opt.valid=false;
        } else if (_wcsnicmp(tok.c_str(), L"/parent-pid", 11) == 0) {
            if (!parsePid(tok,11,opt.parentPid)) opt.valid=false;
        } else if (_wcsnicmp(tok.c_str(), L"/progress-pid", 13) == 0) {
            if (!parsePid(tok,13,opt.progressPid)) opt.valid=false;
        }
    }

    // An older /S /upgrade-notify /D=... sender may have no parent PID.
    // Plain /S without an upgrade intent still uses normal discovery.
    if ((opt.parentPid || opt.notifyUpgrade) &&
        (!opt.silent || opt.uninstall || opt.customDir.empty())) opt.valid=false;
    LocalFree(argv);
    return opt;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    // 安装/卸载程序入口 DLL 搜索路径加固，杜绝下载目录同级恶意 DLL 劫持
    if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        using PFN_SetDefaultDllDirectories = BOOL(WINAPI*)(DWORD);
        if (auto pfn = reinterpret_cast<PFN_SetDefaultDllDirectories>(
                GetProcAddress(k32, "SetDefaultDllDirectories"))) {
            pfn(LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    const CliOptions cli = ParseCliOptions();
    const auto rejectBeforeInstall=[&](int code,const wchar_t* why) {
        // Keep /S silent unless the initiating client explicitly requested
        // user feedback. A helper reports back through its initiating setup.
#ifndef MACDOCK_UNINSTALLER_ONLY
        if (!cli.silent && cli.notifyUpgrade && !cli.uninstall && !cli.elevatedHelper) {
            MessageBoxW(nullptr,why,L"MacDock 升级未开始",MB_OK | MB_ICONWARNING);
        }
#else
        (void)why;
#endif
        CoUninitialize();
        return code;
    };
    if (!cli.valid) {
        return rejectBeforeInstall(2,L"升级参数缺失或冲突。请核对原程序目录后重试。");
    }
    const bool silent = cli.silent;
    if (cli.elevatedHelper && (!silent || cli.customDir.empty() || !SameInstallerAccount(cli.progressPid))) {
        return rejectBeforeInstall(4,L"未能确认发起用户或安装目录。");
    }

#ifdef MACDOCK_UNINSTALLER_ONLY
    const int rc = RunUninstall(hInst, silent, cli.cleanCache, cli.elevatedHelper,cli.customDir);
    CoUninitialize();
    return rc;
#else
    const bool notifyUpgrade = cli.notifyUpgrade;
    const bool noLaunch = cli.noLaunch;
    const DWORD parentPid = cli.parentPid;

    if (cli.uninstall) {
        const int rc = RunUninstall(hInst, silent, cli.cleanCache, cli.elevatedHelper,cli.customDir);
        CoUninitialize();
        return rc;
    }

    std::wstring installDir = cli.customDir;
    if (installDir.empty()) {
        installDir = DetectExistingInstallDir();
    }
    const std::wstring previousVersion = DetectInstalledVersion(installDir);

    // 1. 静默热升级分支（完全兼容旧版客户端 UpdateChecker 一键在线升级协议 /S /upgrade-notify /D=...）
    if (silent) {
        flagship_ui::InstallRequest req;
        req.installDir = installDir;
        req.launchAfter = !noLaunch;

        std::wstring normCheck, reasonCheck;
        if (!ValidateAndNormalizeInstallDir(req.installDir, normCheck, reasonCheck)) {
            return rejectBeforeInstall(2,reasonCheck.empty()
                ? L"无法确认当前程序目录。没有执行覆盖安装。" : reasonCheck.c_str());
        }

        if ((cli.elevatedHelper || parentPid || notifyUpgrade) &&
            !upgrade_guard::SamePath(req.installDir,normCheck)) {
            return rejectBeforeInstall(2,L"规范化后的目录与原程序位置不符。没有关闭客户端或切换到其他目录。");
        }
        req.installDir=normCheck;
        const auto prefs=upgrade_guard::SilentPreferences(
            ExistingForPreferences(normCheck),cli.elevatedHelper,
            cli.noAutoStart,cli.noShortcuts,cli.keepStartup);
        req.autoStart=prefs.autoStart;
        req.keepStartup=prefs.keepStartup;
        req.createShortcuts=prefs.createShortcuts;
        flagship_ui::InstallOutcome out =
            ExecuteFullInstall(hInst, req, parentPid, !cli.elevatedHelper, {}, cli.elevatedHelper?cli.progressPid:0);
        if (!out.ok) {
            if (notifyUpgrade) {
                const std::wstring errText =
                    L"无法完成 MacDock v" + std::wstring(kVersion) + L" 覆盖安装：\n" + out.errorMessage;
                MessageBoxW(nullptr, errText.c_str(), L"MacDock 安装失败", MB_OK | MB_ICONERROR | MB_TOPMOST);
            }
            CoUninitialize();
            return (!cli.elevatedHelper && out.helperPending)
                ? static_cast<int>(package_version::kSetupHelperPending) : 1;
        }

        bool launchRequested = false;
        const bool mayLaunch=upgrade_guard::ShouldStartAfterInstall(
            req.launchAfter,out.ok,!out.warningMessage.empty(),noLaunch||cli.elevatedHelper);
        if (mayLaunch) launchRequested=TryLaunchInstalled(out,notifyUpgrade,1500);

        if (notifyUpgrade) {
            std::wstring msg = std::wstring(L"已安装 MacDock v") + kVersion + L"。";
            if (req.launchAfter) {
                if (!mayLaunch) msg += L"部分项目需复核，未自动启动。";
                else if (launchRequested) msg += L"已发出启动请求。";
                else msg += out.launchIssue;
            }
            if (!out.warningMessage.empty()) msg += L"\n" + out.warningMessage;
            msg += L"\n安装目录 " + out.finalInstallDir;
            const std::wstring upgCap = std::wstring(L"MacDock v") + kVersion + L" 安装完成";
            ShowAutoClosePrompt(msg, upgCap, (!out.warningMessage.empty() || (req.launchAfter && !launchRequested))
                                                 ? 9000 : 3500);
        }

        CoUninitialize();
        // The helper reports warnings over the private progress receipt.
        return upgrade_guard::CompletionCode(true,true,out.ok,
            !cli.elevatedHelper && (!out.warningMessage.empty() || (mayLaunch && !launchRequested)));
    }

    // 2. Apple 旗舰发布 × 腾讯软件风液态玻璃图形化安装程序
    flagship_ui::InstallerUiConfig uiCfg;
    uiCfg.hInst = hInst;
    uiCfg.iconResourceId = kResAppIcon;
    uiCfg.pngIconResourceId = kResIconPng;
    uiCfg.bgImageResourceId = kResGlassBg;
    uiCfg.version = kVersion;
    uiCfg.publisher = kPublisher;
    uiCfg.previousVersion = previousVersion;
    uiCfg.versionAt = DetectInstalledVersion;
    uiCfg.defaultInstallDir = installDir;
    uiCfg.defaultAutoStart = true;
    uiCfg.defaultCreateShortcuts = true;
    // Preserve the former user-visible default (wait for the launch button);
    // an explicit check now actually sends a single launch request.
    uiCfg.defaultLaunchAfter=false;
    uiCfg.existingInstall=[](const std::wstring& path){
        return IsValidLocalInstallPathFormat(path) && ExistingForPreferences(path);
    };
    uiCfg.previewMode = cli.preview;

    uiCfg.onPickFolder = [](HWND owner, std::wstring& ioPath, std::wstring& outWarn) {
        return PickInstallFolderDialog(owner, ioPath, outWarn);
    };
    uiCfg.onValidatePath = [](const std::wstring& raw, std::wstring& outNorm, std::wstring& outReason) {
        return ValidateAndNormalizeInstallDir(raw, outNorm, outReason);
    };
    uiCfg.onFormatSpace = [](const std::wstring& dir, bool& outInvalid) {
        return FormatFreeSpaceLabel(dir, outInvalid);
    };
    uiCfg.onExecuteInstall = [hInst,parentPid,noLaunch](const flagship_ui::InstallRequest& req,
                                                       const flagship_ui::ProgressCallback& cb) {
        auto out=ExecuteFullInstall(hInst,req,parentPid,true,cb);
        out.autoLaunchPending=upgrade_guard::ShouldStartAfterInstall(
            req.launchAfter,out.ok,!out.warningMessage.empty(),noLaunch);
        return out;
    };
    uiCfg.onLaunchApp = [notifyUpgrade](flagship_ui::InstallOutcome& out,bool automatic) {
        // Both finish-page paths use the launch worker. Never resolve
        // Explorer's COM objects on the UI thread, even on a manual retry.
        ComThreadGuard thread;
        return TryLaunchInstalled(out,notifyUpgrade,automatic ? 1500u : 0u);
    };

    flagship_ui::FlagshipInstallerWindow win(std::move(uiCfg));
    const int rc = win.Run();
    CoUninitialize();
    return rc;
#endif
}
