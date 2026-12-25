#include "pch.h"
#ifdef MACDOCK_TEST_SOURCE_ROOT
#include "core/FixtureBoundary.h"
#endif

#include <atomic>
#include <memory>
#include <new>
#include <tuple>
#include <exdisp.h>
#include <propkey.h>
#include <servprov.h>
#include <shldisp.h>

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/ActivationTray.h"
#include "shell/ProcessAppId.h"
#include "shell/CompatRules.h"
#include "shell/GameWindowLogic.h"
#include "shell/Launcher.h"
#include "shell/TrayBridge.h"
#include "shell/TrayWakeLogic.h"
#include "shell/WorkAreaLogic.h"

namespace {
using activation_policy::Intent;
using activation_policy::WindowKey;
using activation_policy::Same;

struct ActivationReceipt {
    Intent intent;
    WindowKey requested;
    WindowKey target;  // An owned modal dialog can be the actual target.
    ULONGLONG deadline = 0;
    bool elevated = false;
    bool awaitRestore = false;
    bool uwpFallback = false;
    bool tray = false;
    bool strictRestore = true;
};

std::atomic<HWND> g_activationOwner{};
std::atomic<uint64_t> g_intentSerial{};
std::mutex g_receiptMutex;
ActivationReceipt g_receipt;

// Bounded invalidation even under heavy window churn. Collisions can only
// invalidate another stale snapshot, never grant a match.
std::atomic<uint32_t> g_epochs[16384]{};
std::atomic<uint32_t> g_trackerSession{};
std::atomic<void (*)(HWND) noexcept> g_dwmDestroyObserver{};
std::atomic<void (*)(HWND) noexcept> g_stageDestroyObserver{};
std::atomic<uint32_t>& EpochFor(HWND hwnd) {
    return g_epochs[reinterpret_cast<uintptr_t>(hwnd) % ARRAYSIZE(g_epochs)];
}

HWND Handle(WindowKey key) {
    return reinterpret_cast<HWND>(key.hwnd);
}

WindowKey RootOwner(HWND hwnd) {
    return Launcher::CurrentWindowKey(hwnd ? GetAncestor(hwnd, GA_ROOTOWNER) : nullptr);
}

bool CurrentInput(const Intent& intent) {
    LASTINPUTINFO li{sizeof(li)};
    const bool valid = GetLastInputInfo(&li) != FALSE;
    return activation_policy::Fresh(intent, g_intentSerial.load(), li.dwTime, valid);
}

bool PostToOwner(UINT message, WPARAM param = 0) {
    HWND dock = g_activationOwner.load();
    DWORD pid = 0;
    return dock && GetWindowThreadProcessId(dock, &pid) && pid == GetCurrentProcessId() &&
           PostMessageW(dock, message, param, 0);
}

bool IsConcealed(HWND hwnd) {
    DWORD cloaked = 0;
    return !IsWindowVisible(hwnd) || IsIconic(hwnd) ||
           (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked);
}

bool ActivateTarget(WindowKey requested, const Intent& intent, HMONITOR targetMonitor, bool forceMaximize,
                    bool deferred = false, bool tray = false);

void ReportLaunchFailure(DWORD error) {
    if (error != ERROR_CANCELLED) PostToOwner(Launcher::kLaunchFailed, error);
}

bool TryShellExecute(const std::wstring& file, const std::wstring& args, const std::wstring& workDir,
                     const wchar_t* verb) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = verb;
    sei.lpFile = file.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.lpDirectory = workDir.empty() ? nullptr : workDir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    SetLastError(ERROR_SUCCESS);
    return ShellExecuteExW(&sei) != FALSE;
}

// A cancellation is terminal, not a request to try another verb or app.
// Capture Win32 errors immediately; COM releases can overwrite LastError.
DWORD LaunchStatus(HRESULT hr) {
    if (SUCCEEDED(hr)) return ERROR_SUCCESS;
    if (hr == E_ABORT || hr == RPC_E_CALL_CANCELED ||
        hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) || hr == HRESULT_FROM_WIN32(ERROR_INSTALL_USEREXIT))
        return ERROR_CANCELLED;
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32 && HRESULT_CODE(hr)) return HRESULT_CODE(hr);
    return ERROR_GEN_FAILURE;
}

DWORD LastShellFailure() {
    const DWORD code = GetLastError();
    if (code == ERROR_OPERATION_ABORTED || code == ERROR_INSTALL_USEREXIT) return ERROR_CANCELLED;
    return code ? code : ERROR_GEN_FAILURE;
}

DWORD OpenWithShell(const std::wstring& file, const std::wstring& args, const std::wstring& dir,
                    bool allowOpenVerb = true) {
    if (TryShellExecute(file, args, dir, nullptr)) return ERROR_SUCCESS;
    const DWORD error = LastShellFailure();
    if (error == ERROR_CANCELLED || !allowOpenVerb) return error;
    return TryShellExecute(file, args, dir, L"open") ? ERROR_SUCCESS : LastShellFailure();
}

DWORD QueryTokenIntegrityLevel(HANDLE hProc) {
    if (!hProc) return 0;
    HANDLE hTok = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &hTok) || !hTok) return 0;
    DWORD len = 0;
    GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD il = 0;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
        if (GetTokenInformation(hTok, TokenIntegrityLevel, til, len, &len) && til->Label.Sid) {
            const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
            if (subCnt > 0) {
                il = *GetSidSubAuthority(til->Label.Sid, subCnt - 1);
            }
        }
    }
    CloseHandle(hTok);
    return il;
}

// 当 MacDock 自身处于管理员高完整性级别而桌面 Explorer 处于普通中完整性时，
// 优先通过标准 Explorer COM (IShellDispatch2::ShellExecute) 以中完整性降权拉起常规应用（如豆包/飞书/浏览器），
// 防止 Chromium 沙箱 (sbox) 或单实例 IPC 因高/中完整性 UIPI 错配引发启动卡死或白屏！
bool TryLaunchDeElevatedViaExplorerIfNeeded(const std::wstring& file, const std::wstring& args,
                                            const std::wstring& workDir, bool& cancelled, bool* entered = nullptr) {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    if (entered) *entered = false;
    return false;
#else
    if (entered) *entered = false;
    if (file.empty()) return false;
    HWND shellHwnd = GetShellWindow();
    if (!shellHwnd) return false;
    DWORD shellPid = 0;
    GetWindowThreadProcessId(shellHwnd, &shellPid);
    if (shellPid == 0) return false;

    static const DWORD s_selfIl = QueryTokenIntegrityLevel(GetCurrentProcess());
    if (s_selfIl <= SECURITY_MANDATORY_MEDIUM_RID) return false;

    DWORD shellIl = 0;
    if (HANDLE hShell = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid)) {
        shellIl = QueryTokenIntegrityLevel(hShell);
        CloseHandle(hShell);
    }
    if (shellIl == 0 || s_selfIl <= shellIl) return false;

    winrt::com_ptr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
                                IID_PPV_ARGS(shellWindows.put()))) ||
        !shellWindows) {
        return false;
    }

    VARIANT vtLoc{};
    vtLoc.vt = VT_I4;
    vtLoc.lVal = CSIDL_DESKTOP;
    VARIANT vtEmpty{};
    vtEmpty.vt = VT_EMPTY;
    long desktopHwnd = 0;
    winrt::com_ptr<IDispatch> dispDesktop;
    if (FAILED(shellWindows->FindWindowSW(&vtLoc, &vtEmpty, SWC_DESKTOP, &desktopHwnd, SWFO_NEEDDISPATCH,
                                          dispDesktop.put())) ||
        !dispDesktop) {
        return false;
    }

    winrt::com_ptr<IServiceProvider> sp;
    if (FAILED(dispDesktop->QueryInterface(IID_PPV_ARGS(sp.put()))) || !sp) return false;
    winrt::com_ptr<IShellBrowser> browser;
    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.put()))) || !browser) return false;
    winrt::com_ptr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(view.put())) || !view) return false;
    winrt::com_ptr<IDispatch> dispView;
    if (FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(dispView.put()))) || !dispView) return false;
    winrt::com_ptr<IShellFolderViewDual> folderView;
    if (FAILED(dispView->QueryInterface(IID_PPV_ARGS(folderView.put()))) || !folderView) return false;
    winrt::com_ptr<IDispatch> dispApp;
    if (FAILED(folderView->get_Application(dispApp.put())) || !dispApp) return false;
    winrt::com_ptr<IShellDispatch2> shellDisp;
    if (FAILED(dispApp->QueryInterface(IID_PPV_ARGS(shellDisp.put()))) || !shellDisp) return false;

    BSTR bFile = SysAllocString(file.c_str());
    VARIANT vArgs{};
    vArgs.vt = VT_BSTR;
    vArgs.bstrVal = SysAllocString(args.c_str());
    VARIANT vDir{};
    vDir.vt = VT_BSTR;
    vDir.bstrVal = SysAllocString(workDir.c_str());
    VARIANT vOp{};
    vOp.vt = VT_BSTR;
    vOp.bstrVal = SysAllocString(L"open");
    VARIANT vShow{};
    vShow.vt = VT_I4;
    vShow.lVal = SW_SHOWNORMAL;

    const bool complete = bFile && vOp.bstrVal && (args.empty() || vArgs.bstrVal) &&
                          (workDir.empty() || vDir.bstrVal);
    if (entered) *entered = complete;
    const HRESULT hrExec = complete ? shellDisp->ShellExecute(bFile, vArgs, vDir, vOp, vShow)
                                    : E_OUTOFMEMORY;

    SysFreeString(bFile);
    VariantClear(&vArgs);
    VariantClear(&vDir);
    VariantClear(&vOp);
    cancelled = LaunchStatus(hrExec) == ERROR_CANCELLED;
    return SUCCEEDED(hrExec);
#endif
}

DWORD LaunchDesktopItem(const std::wstring& path, const std::wstring& args, const std::wstring& dir) {
    bool cancelled = false;
    if (TryLaunchDeElevatedViaExplorerIfNeeded(path, args, dir, cancelled)) return ERROR_SUCCESS;
    return cancelled ? ERROR_CANCELLED : OpenWithShell(path, args, dir);
}

DWORD LaunchUwpAumid(const std::wstring& aumid) {
    if (aumid.empty()) return ERROR_INVALID_PARAMETER;
    winrt::com_ptr<IApplicationActivationManager> aam;
    const HRESULT created = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER,
                                             IID_PPV_ARGS(aam.put()));
    if (FAILED(created) || !aam) return LaunchStatus(FAILED(created) ? created : E_FAIL);
    DWORD pid = 0;
    return LaunchStatus(aam->ActivateApplication(aumid.c_str(), nullptr, AO_NONE, &pid));
}

void SplitCommandLine(const std::wstring& cmd, std::wstring& outExe, std::wstring& outArgs) {
    outExe.clear();
    outArgs.clear();
    // 必须先展开环境变量（如 %ProgramFiles% / %LOCALAPPDATA%），再在展开串上定位引号与 .exe 下标，
    // 彻底消除“拿展开后长度下标去切未展开原串”导致卸载命令行截坏的问题！
    std::wstring s = Str::ExpandEnv(cmd);
    while (!s.empty() && s.front() == L' ') s.erase(s.begin());
    if (s.empty()) return;

    if (s.front() == L'"') {
        const size_t close = s.find(L'"', 1);
        if (close != std::wstring::npos) {
            outExe = s.substr(1, close - 1);
            if (close + 1 < s.size()) outArgs = s.substr(close + 1);
        } else {
            outExe = s.substr(1);
        }
    } else {
        auto findExeBoundary = [](const std::wstring& str) -> size_t {
            if (str.size() < 4) return std::wstring::npos;
            for (size_t i = 0; i + 4 <= str.size(); ++i) {
                if (str[i] == L'.' &&
                    (str[i + 1] == L'e' || str[i + 1] == L'E') &&
                    (str[i + 2] == L'x' || str[i + 2] == L'X') &&
                    (str[i + 3] == L'e' || str[i + 3] == L'E')) {
                    const size_t end = i + 4;
                    if (end == str.size() || str[end] == L' ' || str[end] == L'\t') {
                        return i;
                    }
                }
            }
            return std::wstring::npos;
        };
        const size_t exePos = findExeBoundary(s);
        if (exePos != std::wstring::npos) {
            outExe = s.substr(0, exePos + 4);
            if (exePos + 4 < s.size()) outArgs = s.substr(exePos + 4);
        } else {
            auto isExistingFile = [](const std::wstring& p) -> bool {
                if (p.empty()) return false;
                const DWORD attr = GetFileAttributesW(p.c_str());
                return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
            };
            if (isExistingFile(s)) {
                outExe = s;
            } else {
                bool matched = false;
                for (size_t pos = s.rfind(L' '); pos != std::wstring::npos;
                     pos = (pos == 0) ? std::wstring::npos : s.rfind(L' ', pos - 1)) {
                    const std::wstring prefix = s.substr(0, pos);
                    if (!prefix.empty() && prefix.back() != L' ' && isExistingFile(prefix)) {
                        outExe = prefix;
                        outArgs = s.substr(pos + 1);
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    const size_t sp = s.find(L' ');
                    if (sp == std::wstring::npos) {
                        outExe = s;
                    } else {
                        outExe = s.substr(0, sp);
                        outArgs = s.substr(sp + 1);
                    }
                }
            }
        }
    }
    while (!outArgs.empty() && outArgs.front() == L' ') outArgs.erase(outArgs.begin());
}

std::wstring SearchUninstallRegistry(const std::wstring& appName, const std::wstring& resolvedExePath) {
    const std::wstring wantName = AppResolver::NormalizeLower(appName);
    const std::wstring exeLower = AppResolver::NormalizeLower(resolvedExePath);
    const std::wstring exeDirLower =
        exeLower.empty() ? L"" : AppResolver::NormalizeLower(Str::ParentDirectory(resolvedExePath));
    const std::wstring exeStemLower =
        exeLower.empty() ? L"" : AppResolver::NormalizeLower(std::filesystem::path(resolvedExePath).stem().wstring());

    struct RegHive {
        HKEY root;
        const wchar_t* path;
    };
    static const RegHive kHives[] = {
        {HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
    };

    std::wstring fuzzyMatchCmd;

    for (const auto& hv : kHives) {
        HKEY hRoot = nullptr;
        if (RegOpenKeyExW(hv.root, hv.path, 0, KEY_READ, &hRoot) != ERROR_SUCCESS) continue;

        wchar_t subName[256]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD subLen = ARRAYSIZE(subName);
            const LONG enumRes = RegEnumKeyExW(hRoot, idx, subName, &subLen, nullptr, nullptr, nullptr, nullptr);
            if (enumRes == ERROR_NO_MORE_ITEMS) break;
            if (enumRes != ERROR_SUCCESS) continue;
            HKEY sub = nullptr;
            if (RegOpenKeyExW(hRoot, subName, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;

            auto readStr = [&](const wchar_t* valName) -> std::wstring {
                wchar_t buf[1024]{};
                DWORD type = 0;
                DWORD cb = sizeof(buf) - sizeof(wchar_t);
                if (RegQueryValueExW(sub, valName, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) ==
                        ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ)) {
                    const size_t chars = std::min<size_t>(cb / sizeof(wchar_t), ARRAYSIZE(buf) - 1);
                    buf[chars] = L'\0';
                    return buf;
                }
                return {};
            };

            const std::wstring dispName = readStr(L"DisplayName");
            const std::wstring uninst = readStr(L"UninstallString");
            const std::wstring instLoc = readStr(L"InstallLocation");
            const std::wstring dispIcon = readStr(L"DisplayIcon");
            RegCloseKey(sub);

            if (uninst.empty()) continue;

            const std::wstring dispLower = AppResolver::NormalizeLower(dispName);
            const std::wstring locLower = AppResolver::NormalizeLower(instLoc);
            const std::wstring iconLower = AppResolver::NormalizeLower(dispIcon);

            // 精确匹配可执行文件目录或图标路径
            if (!exeDirLower.empty() && exeDirLower.size() > 6) {
                if ((!locLower.empty() && exeDirLower.find(locLower) != std::wstring::npos) ||
                    (!iconLower.empty() && !exeLower.empty() && iconLower.find(exeLower) != std::wstring::npos)) {
                    RegCloseKey(hRoot);
                    return uninst;
                }
            }
            if (!wantName.empty() && dispLower == wantName) {
                RegCloseKey(hRoot);
                return uninst;
            }
            if (fuzzyMatchCmd.empty()) {
                if ((!wantName.empty() && wantName.size() >= 2 &&
                     (dispLower.find(wantName) != std::wstring::npos ||
                      wantName.find(dispLower) != std::wstring::npos) &&
                     !dispLower.empty()) ||
                    (!exeStemLower.empty() && exeStemLower.size() >= 3 &&
                     dispLower.find(exeStemLower) != std::wstring::npos)) {
                    fuzzyMatchCmd = uninst;
                }
            }
        }
        RegCloseKey(hRoot);
    }
    return fuzzyMatchCmd;
}

bool IsRegularDataFile(const std::wstring& expanded) {
    const DWORD attr = GetFileAttributesW(expanded.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    const std::wstring ext = AppResolver::NormalizeLower(std::filesystem::path(expanded).extension().wstring());
    if (ext.empty()) return false;
    return ext != L".exe" && ext != L".lnk" && ext != L".url" && ext != L".bat" &&
           ext != L".cmd" && ext != L".com" && ext != L".msc" && ext != L".cpl" && ext != L".appref-ms";
}

bool IsProtocolOrShellFolderTarget(const std::wstring& expanded) {
    if (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) return false;
    if (_wcsnicmp(expanded.c_str(), L"shell:", 6) == 0 ||
        _wcsnicmp(expanded.c_str(), L"ms-", 3) == 0 ||
        _wcsnicmp(expanded.c_str(), L"http://", 7) == 0 ||
        _wcsnicmp(expanded.c_str(), L"https://", 8) == 0) {
        return true;
    }
    const DWORD attr = GetFileAttributesW(expanded.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }
    return false;
}

bool IsExplorerShellAuxClass(const wchar_t* cls) {
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"ApplicationManager_DesktopShellWindow") == 0 ||
           wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
           wcscmp(cls, L"ForegroundStaging") == 0 ||
           wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
           wcscmp(cls, L"DummyDWMListenerWindow") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
           wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
           wcscmp(cls, L"NativeHWNDHost") == 0;
}

std::unordered_set<HWND> SnapshotVisibleTopWindows() {
    std::unordered_set<HWND> out;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            if (IsWindowVisible(hwnd)) {
                reinterpret_cast<std::unordered_set<HWND>*>(lp)->insert(hwnd);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    return out;
}

DWORD LaunchAppsFolderItem(const std::wstring& rawAumid, const std::wstring& args) {
    if (rawAumid.empty()) return ERROR_INVALID_PARAMETER;
    const bool packaged = rawAumid.find(L'!') != std::wstring::npos;
    if (packaged) {
        const auto status = LaunchUwpAumid(rawAumid);
        if (status == ERROR_SUCCESS || status == ERROR_CANCELLED) return status;
    }

    winrt::com_ptr<IShellItem> item;
    const auto created = SHCreateItemInKnownFolder(FOLDERID_AppsFolder, 0, rawAumid.c_str(),
                                                  IID_PPV_ARGS(item.put()));
    if (LaunchStatus(created) == ERROR_CANCELLED) return ERROR_CANCELLED;
    if (SUCCEEDED(created) && item) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        const auto resolved = SHGetIDListFromObject(item.get(), &pidl);
        DWORD status = FAILED(resolved) ? LaunchStatus(resolved) : ERROR_NOT_FOUND;
        if (SUCCEEDED(resolved) && pidl) {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
            sei.lpIDList = pidl;
            sei.lpParameters = args.empty() ? nullptr : args.c_str();
            sei.nShow = SW_SHOWNORMAL;
            SetLastError(ERROR_SUCCESS);
            status = ShellExecuteExW(&sei) ? ERROR_SUCCESS : LastShellFailure();
        }
        if (pidl) CoTaskMemFree(pidl);
        if (status == ERROR_SUCCESS || status == ERROR_CANCELLED) return status;
    }

    if (!packaged) {
        const auto status = LaunchUwpAumid(rawAumid);
        if (status == ERROR_SUCCESS || status == ERROR_CANCELLED) return status;
    }
    return OpenWithShell(L"shell:AppsFolder\\" + rawAumid, args, L"");
}

DWORD SubmitPackagedFiles(const std::wstring& aumid, const std::vector<std::wstring>& files) {
    winrt::com_ptr<IApplicationActivationManager> manager;
    HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER,
                                  IID_PPV_ARGS(manager.put()));
    if (FAILED(hr) || !manager) return LaunchStatus(FAILED(hr) ? hr : E_FAIL);
    struct Selection {
        std::vector<PCIDLIST_ABSOLUTE> ids;
        ~Selection() {
            for (auto* id : ids) CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(id));
        }
    } selection;
    selection.ids.reserve(files.size());
    DWORD firstError = ERROR_SUCCESS;
    for (const auto& file : files) {
        PIDLIST_ABSOLUTE id = nullptr;
        hr = file.empty() ? E_INVALIDARG : SHParseDisplayName(file.c_str(), nullptr, &id, 0, nullptr);
        if (SUCCEEDED(hr) && id) {
            selection.ids.push_back(id);
        } else {
            if (id) CoTaskMemFree(id);
            const DWORD error = FAILED(hr) ? LaunchStatus(hr) : ERROR_NOT_FOUND;
            if (error == ERROR_CANCELLED) return error;
            if (!firstError) firstError = error;
        }
    }
    if (selection.ids.empty()) return firstError ? firstError : ERROR_INVALID_PARAMETER;
    winrt::com_ptr<IShellItemArray> items;
    hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(selection.ids.size()),
                                          selection.ids.data(), items.put());
    if (FAILED(hr) || !items) return LaunchStatus(FAILED(hr) ? hr : E_FAIL);
    DWORD pid = 0;
    hr = manager->ActivateForFile(aumid.c_str(), items.get(), L"open", &pid);
    if (FAILED(hr)) return LaunchStatus(hr);
    return firstError ? Launcher::kFilesPartial : ERROR_SUCCESS;
}

void RelocateNewWindowToMonitorAsync(const ResolvedAppIdentity& ident,
                                     std::unordered_set<HWND> preExisting,
                                     HMONITOR targetMonitor,
                                     bool isExplorerFolder, Intent intent) {
    const bool hasIdentity = !ident.exePathLower.empty() || !ident.exeNameLower.empty() ||
                             !ident.aumidLower.empty();
    const bool browser = (ident.exeNameLower == L"chrome.exe" || ident.exeNameLower == L"msedge.exe") &&
                         !AppResolver::IsBrowserPwaAumid(ident.aumidLower, ident.exeNameLower);
    if (!activation_policy::WatchNewWindow(hasIdentity, isExplorerFolder, browser, targetMonitor != nullptr))
        return;
    const ResolvedAppIdentity identCopy = ident;
    std::thread([identCopy, preExisting = std::move(preExisting), targetMonitor, isExplorerFolder, intent]() {
        struct ComInitGuard {
            HRESULT hr = E_FAIL;
            ComInitGuard() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
            ~ComInitGuard() {
                if (SUCCEEDED(hr)) CoUninitialize();
            }
        } comGuard;
        const DWORD selfPid = GetCurrentProcessId();
        for (int attempt = 0; attempt < 52; ++attempt) {
            Sleep(65);
            if (!CurrentInput(intent)) return;
            struct FindNewCtx {
                const ResolvedAppIdentity* ident = nullptr;
                const std::unordered_set<HWND>* pre = nullptr;
                DWORD selfPid = 0;
                bool isExplorer = false;
                WindowKey found;
            } ctx{&identCopy, &preExisting, selfPid, isExplorerFolder, {}};

            EnumWindows(
                [](HWND hwnd, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<FindNewCtx*>(lp);
                    if (!IsWindowVisible(hwnd) || IsHungAppWindow(hwnd)) return TRUE;
                    if (c->pre->find(hwnd) != c->pre->end() || IsConcealed(hwnd)) return TRUE;
                    const auto candidate = Launcher::CurrentWindowKey(hwnd);
                    if (!candidate) return TRUE;

                    DWORD pid = 0;
                    GetWindowThreadProcessId(hwnd, &pid);
                    if (pid == 0 || pid == c->selfPid) return TRUE;

                    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
                    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                    if ((style & WS_CHILD) != 0) return TRUE;
                    if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
                    if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex & WS_EX_APPWINDOW) == 0) return TRUE;

                    wchar_t cls[128]{};
                    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
                    if (wcsncmp(cls, L"MacDock", 7) == 0 || IsExplorerShellAuxClass(cls)) return TRUE;
                    if ((ex & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) return TRUE;
                    if (c->isExplorer && (wcscmp(cls, L"CabinetWClass") != 0 ||
                        GetForegroundWindow() != hwnd ||
                        Str::ToLower(workarea_logic::QueryProcessExeNameSafe(pid)) != L"explorer.exe"))
                        return TRUE;

                    RECT rc{};
                    if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 180 || (rc.bottom - rc.top) < 120) {
                        return TRUE;
                    }

                    if (!c->isExplorer) {
                        DWORD queryPid = pid;
                        if (wcscmp(cls, L"ApplicationFrameWindow") == 0) {
                            struct UwpUnpack { DWORD framePid; DWORD childPid; } up{pid, 0};
                            EnumChildWindows(
                                hwnd,
                                [](HWND ch, LPARAM lp) -> BOOL {
                                    auto* u = reinterpret_cast<UwpUnpack*>(lp);
                                    DWORD cp = 0;
                                    GetWindowThreadProcessId(ch, &cp);
                                    if (cp != 0 && cp != u->framePid) {
                                        u->childPid = cp;
                                        return FALSE;
                                    }
                                    return TRUE;
                                },
                                reinterpret_cast<LPARAM>(&up));
                            if (up.childPid != 0) queryPid = up.childPid;
                        }
                        std::wstring exeLower, aumidLower;
                        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, queryPid)) {
                            wchar_t buf[MAX_PATH * 2]{};
                            DWORD len = ARRAYSIZE(buf);
                            if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                                exeLower = AppResolver::NormalizeLower(std::wstring(buf, len));
                            }
                            aumidLower = AppResolver::NormalizeLower(process_app_id::Read(hp, exeLower));
                            CloseHandle(hp);
                        }
                        // A cached PID path or a basename may label a window, not authorize dispatch.
                        if (aumidLower.empty()) {
                            winrt::com_ptr<IPropertyStore> store;
                            if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put()))) && store) {
                                PROPVARIANT pv;
                                PropVariantInit(&pv);
                                if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv))) {
                                    if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0]) {
                                        aumidLower = AppResolver::NormalizeLower(pv.pwszVal);
                                    }
                                    PropVariantClear(&pv);
                                }
                            }
                        }
                        if (!AppResolver::MatchesActivationTarget(*c->ident, exeLower, aumidLower)) return TRUE;
                    }

                    if (!Same(candidate, Launcher::CurrentWindowKey(hwnd))) return TRUE;
                    c->found = candidate;
                    return FALSE;
                },
                reinterpret_cast<LPARAM>(&ctx));

            if (ctx.found) {
                // Revalidate after enumeration. No fixed sleep, focus pulse, or
                // action against an unrelated foreground chosen by the user.
                Launcher::ActivateIfCurrent(ctx.found, intent, targetMonitor);
                return;
            }
        }
    }).detach();
}

// Each Shell action owns its values and its STA. An accepted queue request
// does not imply that the target already opened a document. Observe new
// windows only after submission; a cancelled dialog cannot sponsor a move.
template<class Action>
bool QueueShellAction(Action action, const ResolvedAppIdentity& ident,
                      std::unordered_set<HWND> previous, HMONITOR monitor,
                      bool explorer, Intent intent) {
    try {
        std::thread([action = std::move(action), ident, previous = std::move(previous),
                     monitor, explorer, intent, session = g_trackerSession.load(),
                     owner = g_activationOwner.load()]() mutable {
            const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            DWORD status = LaunchStatus(init);
            if (SUCCEEDED(init)) {
                try {
                    // All COM objects and PIDLs are released inside action().
                    status = action();
                } catch (const std::bad_alloc&) {
                    status = ERROR_NOT_ENOUGH_MEMORY;
                } catch (...) {
                    status = ERROR_GEN_FAILURE;
                }
                CoUninitialize();
            }
            if (session != g_trackerSession.load() || owner != g_activationOwner.load()) return;
            if (status != ERROR_SUCCESS) ReportLaunchFailure(status);
            if (status != ERROR_SUCCESS && status != Launcher::kFilesPartial) return;
            try {
                RelocateNewWindowToMonitorAsync(ident, std::move(previous), monitor, explorer, intent);
            } catch (...) {
                // Opening was accepted. An unavailable observer is no reason to retry.
                LOG(L"Launcher: new-window observation unavailable");
            }
        }).detach();
        return true;
    } catch (...) {
        ReportLaunchFailure(ERROR_NO_SYSTEM_RESOURCES);
        return false;
    }
}

WindowKey FindExistingVisibleAppWindowForIdentity(const ResolvedAppIdentity& ident,
                                                     bool* ambiguous = nullptr, DWORD requiredPid = 0) {
    if (ident.exePathLower.empty() && ident.exeNameLower.empty() && ident.aumidLower.empty() &&
        ident.canonicalKey.empty()) {
        return {};
    }

    struct SearchCtx {
        const ResolvedAppIdentity* ident = nullptr;
        DWORD selfPid = 0;
        WindowKey best;
        int bestScore = -1;
        bool conflict = false;
        DWORD requiredPid = 0;
    } ctx{&ident, GetCurrentProcessId(), {}, -1, false, requiredPid};

    const BOOL enumerated = EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            const auto candidate = Launcher::CurrentWindowKey(hwnd);
            if (!candidate || (c->requiredPid && candidate.pid != c->requiredPid) ||
                !IsWindowVisible(hwnd) || IsHungAppWindow(hwnd)) return TRUE;

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == c->selfPid) return TRUE;

            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((style & WS_CHILD) != 0) return TRUE;
            if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
            if ((ex & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0 && (ex & WS_EX_APPWINDOW) == 0) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex & WS_EX_APPWINDOW) == 0) return TRUE;

            wchar_t cls[128]{};
            GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
            if (wcsncmp(cls, L"MacDock", 7) == 0 || wcsncmp(cls, L"GDI+", 4) == 0 ||
                IsExplorerShellAuxClass(cls) ||
                wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 || wcscmp(cls, L"IME") == 0 ||
                wcscmp(cls, L"MSCTFIME UI") == 0 || wcscmp(cls, L"Tao Thread Event Target") == 0 ||
                wcscmp(cls, L"Winit Thread Event Target") == 0) {
                return TRUE;
            }

            const bool isUwpFrame = (wcscmp(cls, L"ApplicationFrameWindow") == 0);
            const bool isRdpWin = (_wcsicmp(cls, L"TscShellContainerClass") == 0 ||
                                   _wcsicmp(cls, L"TscShellAxHostClassName") == 0);

            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
                // Item 10：放行当前虚拟桌面上最小化后被 Shell Cloak 的 UWP 窗口（如计算器）
                if (!(isUwpFrame && IsIconic(hwnd))) {
                    return TRUE;
                }
                winrt::com_ptr<IVirtualDesktopManager> vdm;
                if (SUCCEEDED(CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_INPROC_SERVER,
                                               IID_PPV_ARGS(vdm.put()))) &&
                    vdm) {
                    BOOL onCur = TRUE;
                    if (SUCCEEDED(vdm->IsWindowOnCurrentVirtualDesktop(hwnd, &onCur)) && !onCur) {
                        return TRUE;
                    }
                }
            }

            // 访达 (explorer.exe) 严格仅匹配真实文件资源管理器窗口 CabinetWClass，严禁误中系统隐藏壳窗导致点击访达无反应！
            if (c->ident->exeNameLower == L"explorer.exe" && wcscmp(cls, L"CabinetWClass") != 0) {
                return TRUE;
            }

            if (!IsIconic(hwnd)) {
                RECT rc{};
                if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 120 || (rc.bottom - rc.top) < 80) {
                    return TRUE;
                }
            } else if (!isUwpFrame && !isRdpWin && !game_logic::IsKnownGameWindowClass(cls)) {
                // Item 10：放行无 WS_MINIMIZEBOX 的无边框/远程桌面/全屏游戏最小化窗口，改为按还原尺寸判定
                WINDOWPLACEMENT wp{sizeof(wp)};
                int nw = 0, nh = 0;
                if (GetWindowPlacement(hwnd, &wp)) {
                    nw = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
                    nh = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
                }
                if ((style & WS_MINIMIZEBOX) == 0 && (ex & WS_EX_APPWINDOW) == 0 && (nw < 160 || nh < 100)) {
                    return TRUE;
                }
            }

            DWORD queryPid = pid;
            if (isUwpFrame) {
                struct UwpUnpack { DWORD framePid; DWORD childPid; } up{pid, 0};
                EnumChildWindows(
                    hwnd,
                    [](HWND ch, LPARAM lp) -> BOOL {
                        auto* u = reinterpret_cast<UwpUnpack*>(lp);
                        DWORD cp = 0;
                        GetWindowThreadProcessId(ch, &cp);
                        if (cp != 0 && cp != u->framePid) {
                            u->childPid = cp;
                            return FALSE;
                        }
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&up));
                if (up.childPid != 0) queryPid = up.childPid;
            }

            std::wstring exeLower;
            std::wstring aumidLower;
            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, queryPid)) {
                wchar_t buf[MAX_PATH * 2]{};
                DWORD len = ARRAYSIZE(buf);
                if (QueryFullProcessImageNameW(hp, 0, buf, &len) && len > 0) {
                    exeLower = AppResolver::NormalizeLower(std::wstring(buf, len));
                }
                aumidLower = AppResolver::NormalizeLower(process_app_id::Read(hp, exeLower));
                CloseHandle(hp);
            }
            // A cached PID path or a basename may label a window, not authorize dispatch.
            // 读取窗口级 PKEY_AppUserModel_ID（兼容已挂起 detach 的最小化 UWP 窗口如计算器）
            if (aumidLower.empty()) {
                winrt::com_ptr<IPropertyStore> store;
                if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put()))) && store) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv))) {
                        if (pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0]) {
                            aumidLower = AppResolver::NormalizeLower(pv.pwszVal);
                        }
                        PropVariantClear(&pv);
                    }
                }
            }

            wchar_t title[160]{};
            InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
            if (!AppResolver::MatchesActivationTarget(*c->ident, exeLower, aumidLower)) return TRUE;
            // A detached QQ/TIM chat or renderer is not the main panel.
            const auto& name = c->ident->exeNameLower;
            if (!activation_tray::IsMainPanelTitle(name, title)) return TRUE;

            int score = IsIconic(hwnd) ? 80 : 100;
            if (title[0]) score += 15;
            if (c->ident->canonicalKey == L"wechat" || c->ident->exeNameLower == L"weixin.exe" ||
                c->ident->exeNameLower == L"wechat.exe") {
                WINDOWPLACEMENT wxWp{sizeof(wxWp)};
                RECT wxRc{};
                if (GetWindowPlacement(hwnd, &wxWp)) wxRc = wxWp.rcNormalPosition;
                else GetWindowRect(hwnd, &wxRc);
                const int wxW = wxRc.right - wxRc.left;
                const int wxH = wxRc.bottom - wxRc.top;
                if (tray_wake::IsWeChatSmallAuxiliaryWindow(L"weixin.exe", cls, title, true, wxW, wxH)) {
                    return TRUE;
                }
                if (tray_wake::IsWeChatTrueMainWindowCandidate(cls, title, wxW, wxH)) {
                    score += 120;
                } else {
                    // 微信主窗口若被关闭藏入托盘，仅有独立子聊天窗可见时不要跳过托盘主窗唤醒
                    return TRUE;
                }
            }
            if (c->best && activation_tray::IsPanelFamily(name) && !Same(c->best, candidate)) c->conflict = true;
            if (score > c->bestScore) {
                c->bestScore = score;
                c->best = candidate;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ambiguous && (!enumerated || ctx.conflict)) {
        *ambiguous = true;
        return {};
    }
    // Return the original evidence. If that window disappeared, activation
    // must refuse the request rather than falling through to a fresh launch.
    return ctx.best;
}

// Snapshot identity for a generic pinned item. A matching display label or
// basename is only a search hint, and the first PID is often a renderer.
struct PinnedProcess {
    DWORD pid = 0;
    DWORD parent = 0;
    ULONGLONG created = 0;
    std::wstring image;
};

ULONGLONG ProcessBirth(HANDLE process) {
    FILETIME birth{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &birth, &exited, &kernel, &user)) return 0;
    return (static_cast<ULONGLONG>(birth.dwHighDateTime) << 32) | birth.dwLowDateTime;
}

struct PinnedFamily {
    bool certain = false;
    DWORD refusal = Launcher::kTrayActionDenied;
    std::vector<PinnedProcess> members;

    const PinnedProcess* Member(DWORD pid) const {
        const auto found = std::find_if(members.begin(), members.end(),
                                       [pid](const auto& p) { return p.pid == pid; });
        return found == members.end() ? nullptr : &*found;
    }

    const PinnedProcess* SingleRoot() const {
        const PinnedProcess* root = nullptr;
        for (const auto& p : members) {
            const auto* parent = Member(p.parent);
            if (parent && parent != &p && parent->created < p.created) continue;
            if (root) return nullptr;
            root = &p;
        }
        return root;
    }
};

PinnedFamily ReadPinnedFamily(const ResolvedAppIdentity& ident) {
    PinnedFamily family;
    const auto failed = [&] {
        if (GetLastError() == ERROR_ACCESS_DENIED) family.refusal = Launcher::kTrayAccessDenied;
        return std::move(family);
    };
    const auto raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw == INVALID_HANDLE_VALUE) return failed();
    winrt::handle snapshot{raw};
    PROCESSENTRY32W pe{sizeof(pe)};
    if (!Process32FirstW(snapshot.get(), &pe)) return failed();
    const auto group = activation_tray::ImageFamily(ident.exeNameLower);
    do {
        const DWORD pid = pe.th32ProcessID;
        if (pid <= 4 || pid == GetCurrentProcessId()) continue;
        const auto name = tray_wake::ToLowerSafe(pe.szExeFile);
        if (name != ident.exeNameLower && (!group || group != activation_tray::ImageFamily(name))) continue;
        // No TTL cache here: this PID could have been reused since the last refresh.
        winrt::handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
        if (!process) {
            if (GetLastError() == ERROR_INVALID_PARAMETER) continue;
            return failed();
        }
        const auto state = WaitForSingleObject(process.get(), 0);
        if (state == WAIT_OBJECT_0) continue;
        wchar_t path[2048]{};
        DWORD count = ARRAYSIZE(path);
        if (state != WAIT_TIMEOUT || !QueryFullProcessImageNameW(process.get(), 0, path, &count) || !count)
            return failed();
        std::wstring image(path, count);
        if (!activation_tray::CompatibleImage(ident.exePathLower, image)) continue;
        const auto birth = ProcessBirth(process.get());
        if (!birth) return failed();
        family.members.push_back({pid, pe.th32ParentProcessID, birth, std::move(image)});
    } while (Process32NextW(snapshot.get(), &pe));
    if (GetLastError() != ERROR_NO_MORE_FILES) return failed();
    family.certain = true;
    return family;
}

bool AccountSlot(const BackgroundTrayApp& app) {
    return app.isMultiInstanceAccount || app.pinKey.find(L'#') != std::wstring::npos;
}

std::vector<BackgroundTrayApp> PinnedRows(const ResolvedAppIdentity& ident) {
    auto rows = TrayBridge::GetCachedBackgroundApps();
    std::erase_if(rows, [&](const auto& row) {
        return !activation_tray::CompatibleImage(ident.exePathLower, row.exePath) ||
               !AppResolver::MatchesTrayApp(ident, row.exePath, row.name, row.pinKey);
    });
    return rows;
}

// A generic pin can refresh an expired process. It cannot silently inherit
// an old account, synthesize a callback, or pick the first of several slots.
bool SelectPinnedRow(const std::vector<BackgroundTrayApp>& rows, const PinnedFamily& family,
                     const BackgroundTrayApp*& selected) {
    selected = nullptr;
    for (const auto& row : rows) {
        const auto* p = family.Member(row.pid);
        if (!p) continue;
        if (row.processBirth && row.processBirth != p->created) {
            if (AccountSlot(row)) return false;
            continue;
        }
        if (selected && (row.pid != selected->pid || row.pinKey != selected->pinKey ||
                         row.notifyUid != selected->notifyUid || row.trayCallbackHwnd != selected->trayCallbackHwnd ||
                         row.mainHwnd != selected->mainHwnd || AccountSlot(row) != AccountSlot(*selected))) return false;
        selected = &row;
    }
    return true;
}

// The original pin remains reserved until the one outstanding request has
// completed, not for a fixed debounce interval. A second press must not even
// advance the user's intent serial while the first shell action is queued.
struct PendingPin {
    std::wstring entry;
    Intent intent;
};
std::mutex g_pinMutex;
std::vector<std::weak_ptr<const PendingPin>> g_pendingPins;

bool PinBusy(const std::wstring& entry, const std::shared_ptr<const PendingPin>& reserve = {}) {
    std::lock_guard lock(g_pinMutex);
    // A superseded worker cannot absorb a later, intentional retry.
    const auto current = g_intentSerial.load();
    std::erase_if(g_pendingPins, [current](const auto& weak) {
        auto active = weak.lock();
        return !active || active->intent.serial != current;
    });
    for (const auto& weak : g_pendingPins) {
        auto active = weak.lock();
        if (active && !_wcsicmp(active->entry.c_str(), entry.c_str())) return true;
    }
    if (reserve) g_pendingPins.emplace_back(reserve);
    return false;
}

// A profile shortcut identifies a configuration, not just an executable.
// Preserve the original .lnk, not a guessed command line or another profile's window.
bool QueueProfileShortcut(const std::wstring& entry, const ResolvedAppIdentity& ident, Intent intent) {
    WIN32_FILE_ATTRIBUTE_DATA click{};
    if (!GetFileAttributesExW(entry.c_str(), GetFileExInfoStandard, &click)) {
        ReportLaunchFailure(LastShellFailure());
        return false;
    }
    const auto pending = std::make_shared<const PendingPin>(entry, intent);
    if (PinBusy(entry, pending)) return true;
    return QueueShellAction([pending, ident, click]() -> DWORD {
        const auto& request = pending->intent;
        if (!Launcher::TrayIntentCurrent(request)) return ERROR_CANCELLED;
        const auto& path = pending->entry;
        const auto resolved = AppResolver::ResolveConfigTarget(path, ident.displayName);
        WIN32_FILE_ATTRIBUTE_DATA now{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &now)) return LastShellFailure();
        if ((now.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || now.nFileSizeHigh != click.nFileSizeHigh ||
            now.nFileSizeLow != click.nFileSizeLow ||
            now.ftLastWriteTime.dwHighDateTime != click.ftLastWriteTime.dwHighDateTime ||
            now.ftLastWriteTime.dwLowDateTime != click.ftLastWriteTime.dwLowDateTime ||
            !resolved.hasEntryArguments || resolved.aumidLower != ident.aumidLower ||
            !activation_close::ExactImage(ident.exePathLower, resolved.exePathLower))
            return ERROR_FILE_INVALID;

        const auto level = QueryTokenIntegrityLevel(GetCurrentProcess());
        if (!Launcher::TrayIntentCurrent(request)) return ERROR_CANCELLED;
        if (!level) return ERROR_ACCESS_DENIED;
        if (level > SECURITY_MANDATORY_MEDIUM_RID) {
            // Preserve the existing lower-integrity route only. A missing or
            // uncertain provider is not permission to start the app elevated.
            bool cancelled = false, entered = false;
            if (TryLaunchDeElevatedViaExplorerIfNeeded(path, L"", L"", cancelled, &entered)) return ERROR_SUCCESS;
            if (cancelled) return ERROR_CANCELLED;
            return entered ? Launcher::kTrayRequestUnconfirmed : ERROR_ACCESS_DENIED;
        }
        const auto result = OpenWithShell(path, L"", L"", false);
        LOG(L"Wake request=%llu route=shortcut status=%lu", static_cast<unsigned long long>(request.serial), result);
        return result;
    }, {}, {}, nullptr, false, intent);  // no profile proof for moving an unrelated new window
}

bool SameRelay(const std::wstring& entry, const std::wstring& expected) {
    std::wstring target = entry;
    if (_wcsnicmp(entry.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        std::wstring args;
        if (!AppResolver::ResolveAppsFolderLaunchInfo(entry.substr(17), target, args) || !args.empty()) return false;
    } else if (entry.size() > 4 && !_wcsicmp(entry.c_str() + entry.size() - 4, L".lnk")) {
        winrt::com_ptr<IShellLinkW> link;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(link.put()))) || !link) return false;
        auto file = link.try_as<IPersistFile>();
        wchar_t path[2048]{}, args[256]{};
        if (!file || FAILED(file->Load(entry.c_str(), STGM_READ)) ||
            FAILED(link->GetArguments(args, ARRAYSIZE(args))) || args[0] ||
            FAILED(link->GetPath(path, ARRAYSIZE(path), nullptr, SLGP_RAWPATH)) || !path[0]) return false;
        target = Str::ExpandEnv(path);
    }
    return activation_close::ExactImage(expected, target);
}

// Only a user-selected starter beside a single verified, same-integrity
// client may delegate to that client. Never re-run QQ.exe/TIM.exe itself,
// synthesize a path, or continue from an accepted callback into this route.
bool QueuePinnedRelay(const std::wstring& entry, const ResolvedAppIdentity& ident,
                      const PinnedProcess& root, HMONITOR monitor, Intent intent) {
    const auto pending = std::make_shared<const PendingPin>(entry, intent);
    if (PinBusy(entry, pending)) return true;
    return QueueShellAction([pending, ident, root, monitor, intent, start = GetTickCount64()]() -> DWORD {
        if (!Launcher::TrayIntentCurrent(intent)) return ERROR_CANCELLED;
        const auto current = ReadPinnedFamily(ident);
        const auto* live = current.SingleRoot();
        if (!current.certain) return current.refusal;
        if (!live || live->pid != root.pid || live->created != root.created ||
            !activation_close::ExactImage(live->image, root.image)) return Launcher::kTrayChanged;
        winrt::handle held{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, root.pid)};
        if (!held) return GetLastError() == ERROR_ACCESS_DENIED ? Launcher::kTrayAccessDenied : Launcher::kTrayChanged;
        if (ProcessBirth(held.get()) != root.created) return Launcher::kTrayChanged;
        const auto level = QueryTokenIntegrityLevel(held.get());
        const auto sender = QueryTokenIntegrityLevel(GetCurrentProcess());
        if (level > SECURITY_MANDATORY_MEDIUM_RID || (sender && level > sender)) return Launcher::kTrayAccessDenied;
        if (!level || level != sender) return Launcher::kTrayActionDenied;

        const auto rows = PinnedRows(ident);
        const BackgroundTrayApp* slot = nullptr;
        if (!SelectPinnedRow(rows, current, slot) || (slot && (AccountSlot(*slot) || slot->trayCallbackHwnd)))
            return Launcher::kTrayChanged;
        const auto observe = [&](bool submitted) -> DWORD {
            bool ambiguous = false;
            const auto window = FindExistingVisibleAppWindowForIdentity(ident, &ambiguous, root.pid);
            if (ambiguous) return Launcher::kTrayChanged;
            if (!window) return ERROR_IO_PENDING;
            if (!submitted && !SameRelay(pending->entry, ident.exePathLower)) return Launcher::kTrayChanged;
            // Activation owns the foreground receipt and any final failure.
            if (!Launcher::TrayIntentCurrent(intent, Handle(window))) return ERROR_CANCELLED;
            if (!Same(window, Launcher::CurrentWindowKey(Handle(window)))) return Launcher::kTrayChanged;
            return Launcher::ActivateTrayIfCurrent(window, intent, monitor) ? ERROR_SUCCESS : ERROR_CANCELLED;
        };
        const auto ready = observe(false);
        if (ready != ERROR_IO_PENDING) return ready;
        if (!SameRelay(pending->entry, ident.exePathLower)) return Launcher::kTrayChanged;
        if (!Launcher::TrayIntentCurrent(intent)) return ERROR_CANCELLED;
        if (GetTickCount64() - start >= 3000 || WaitForSingleObject(held.get(), 0) != WAIT_TIMEOUT)
            return Launcher::kTrayChanged;
        const auto dir = activation_close::ExactImage(pending->entry, ident.exePathLower)
                             ? Str::ParentDirectory(pending->entry) : std::wstring{};
        const DWORD status = OpenWithShell(pending->entry, L"", dir, false);
        LOG(L"Wake request=%llu route=pin-relay status=%lu", static_cast<unsigned long long>(intent.serial), status);
        if (status != ERROR_SUCCESS) return status;
        const auto issued = GetTickCount64();
        do {
            if (WaitForSingleObject(held.get(), 0) != WAIT_TIMEOUT) break;
            const auto result = observe(true);
            if (result != ERROR_IO_PENDING) return result;
            if (!Launcher::TrayIntentCurrent(intent)) return ERROR_CANCELLED;
            if (WaitForSingleObject(held.get(), 50) != WAIT_TIMEOUT) break;
        } while (GetTickCount64() - issued < 3000);
        return Launcher::kTrayRequestUnconfirmed;
    }, ident, {}, nullptr, false, intent);
}

}  // namespace

bool Launcher::MoveWindowToMonitorWorkArea(HWND hwnd, HMONITOR targetMonitor) {
    const auto expected = CurrentWindowKey(hwnd);
    if (!expected || !targetMonitor || IsHungAppWindow(hwnd)) return false;
    HMONITOR curMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (curMon == targetMonitor) return false;

    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(targetMonitor, &mi)) return false;
    const RECT& work = mi.rcWork;
    const int workW = std::max(320, static_cast<int>(work.right - work.left));
    const int workH = std::max(240, static_cast<int>(work.bottom - work.top));

    WINDOWPLACEMENT wp{sizeof(wp)};
    const bool hasWp = (GetWindowPlacement(hwnd, &wp) != FALSE);
    const bool wasIconic = (IsIconic(hwnd) != FALSE);
    // Item 13：跨屏恢复时同步尊重最小化前的 WPF_RESTORETOMAXIMIZED 标志，不丢失最大化态
    const bool wasZoomed =
        (IsZoomed(hwnd) != FALSE) || (wasIconic && hasWp && ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0));

    RECT curRc{};
    int w = std::min(1180, static_cast<int>(workW * 0.78f));
    int h = std::min(760, static_cast<int>(workH * 0.80f));
    if (!wasZoomed && !wasIconic && GetWindowRect(hwnd, &curRc)) {
        w = std::clamp(static_cast<int>(curRc.right - curRc.left), 320, workW);
        h = std::clamp(static_cast<int>(curRc.bottom - curRc.top), 240, workH);
    } else if (hasWp) {
        const RECT& nr = wp.rcNormalPosition;
        if ((nr.right - nr.left) >= 240 && (nr.bottom - nr.top) >= 180) {
            w = std::clamp(static_cast<int>(nr.right - nr.left), 320, workW);
            h = std::clamp(static_cast<int>(nr.bottom - nr.top), 240, workH);
        }
    }

    const int nx = work.left + std::max(0, (workW - w) / 2);
    const int ny = work.top + std::max(0, (workH - h) / 2);

    if (wasZoomed || wasIconic) {
        const bool tool = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
        int wsOffX = 0, wsOffY = 0;
        if (!tool) {
            MONITORINFO pmi{sizeof(pmi)};
            if (HMONITOR pm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                pm && GetMonitorInfoW(pm, &pmi)) {
                wsOffX = pmi.rcWork.left - pmi.rcMonitor.left;
                wsOffY = pmi.rcWork.top - pmi.rcMonitor.top;
            }
        }
        WINDOWPLACEMENT nextWp = hasWp ? wp : WINDOWPLACEMENT{sizeof(WINDOWPLACEMENT)};
        nextWp.length = sizeof(nextWp);
        nextWp.rcNormalPosition = RECT{nx - wsOffX, ny - wsOffY, nx + w - wsOffX, ny + h - wsOffY};
        nextWp.showCmd = wasZoomed ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        nextWp.flags = WPF_ASYNCWINDOWPLACEMENT;
        if (!Same(expected, CurrentWindowKey(hwnd))) return false;
        if (SetWindowPlacement(hwnd, &nextWp)) return true;
        // A rejected placement must not force a restore on the old monitor.
        return false;
    }
    if (!Same(expected, CurrentWindowKey(hwnd))) return false;
    return SetWindowPos(hwnd, nullptr, nx, ny, w, h,
                        SWP_NOOWNERZORDER | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != FALSE;
}

// 当用户固定在 Dock 上的旧版本快捷方式/路径失效时（典型如微信 3.x WeChat.exe 升级为 4.x Weixin.exe，
// 或 Electron/字节系版本子目录升级），仅在原目标已不存在时安全自动修复定位到本机真实新路径，不干扰双装/绿色版。
std::wstring ResolveMigratedMissingAppExe(const std::wstring& deadTarget, const ResolvedAppIdentity& ident,
                                          const std::wstring& appNameHint) {
    if (deadTarget.empty() || _wcsnicmp(deadTarget.c_str(), L"shell:", 6) == 0) return {};
    const bool isLnk = (deadTarget.size() > 4 && _wcsicmp(deadTarget.c_str() + deadTarget.size() - 4, L".lnk") == 0);
    const bool targetExists = (GetFileAttributesW(deadTarget.c_str()) != INVALID_FILE_ATTRIBUTES);
    const bool lnkTargetMissing =
        isLnk && !ident.exePathLower.empty() &&
        (GetFileAttributesW(ident.exePathLower.c_str()) == INVALID_FILE_ATTRIBUTES);
    if (targetExists && !lnkTargetMissing) return {};

    auto existsFile = [](const std::wstring& p) {
        const DWORD attr = GetFileAttributesW(p.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    auto queryRegStr = [](HKEY root, const wchar_t* subKey, const wchar_t* valName) -> std::wstring {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
        wchar_t buf[1024]{};
        DWORD type = 0;
        DWORD cb = sizeof(buf) - sizeof(wchar_t);
        std::wstring out;
        if (RegQueryValueExW(hk, valName, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const size_t n = std::min<size_t>(cb / sizeof(wchar_t), ARRAYSIZE(buf) - 1);
            buf[n] = L'\0';
            out = Str::ExpandEnv(buf);
            while (!out.empty() && (out.back() == L'\\' || out.back() == L'/' || out.back() == L'"' || out.back() == L' '))
                out.pop_back();
            while (!out.empty() && (out.front() == L'"' || out.front() == L' ')) out.erase(out.begin());
        }
        RegCloseKey(hk);
        return out;
    };
    auto findRunningExe = [&](std::initializer_list<const wchar_t*> names) -> std::wstring {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return {};
        PROCESSENTRY32W pe{sizeof(pe)};
        std::wstring found;
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID <= 4) continue;
                const std::wstring nm = tray_wake::ToLowerSafe(pe.szExeFile);
                bool match = false;
                for (const wchar_t* want : names) {
                    if (nm == want) { match = true; break; }
                }
                if (!match) continue;
                winrt::handle hp{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)};
                if (!hp) continue;
                wchar_t pbuf[2048]{};
                DWORD plen = ARRAYSIZE(pbuf);
                if (QueryFullProcessImageNameW(hp.get(), 0, pbuf, &plen) && plen > 0) {
                    std::wstring cand(pbuf, plen);
                    if (existsFile(cand)) { found = std::move(cand); break; }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return found;
    };

    const std::wstring exLow = ident.exeNameLower;
    const std::wstring hintLow = tray_wake::ToLowerSafe(appNameHint);
    const bool isWeChat = (ident.canonicalKey == L"wechat" || exLow == L"wechat.exe" || exLow == L"weixin.exe" ||
                           hintLow == L"微信" || hintLow == L"wechat" || hintLow == L"weixin");
    if (isWeChat) {
        if (auto live = findRunningExe({L"weixin.exe", L"wechat.exe"}); !live.empty()) return live;
        for (const auto& [root, sub, exe] : std::initializer_list<std::tuple<HKEY, const wchar_t*, const wchar_t*>>{
                 {HKEY_CURRENT_USER, L"Software\\Tencent\\Weixin", L"Weixin.exe"},
                 {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Tencent\\Weixin", L"Weixin.exe"},
                 {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Tencent\\Weixin", L"Weixin.exe"},
                 {HKEY_CURRENT_USER, L"Software\\Tencent\\WeChat", L"WeChat.exe"},
                 {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Tencent\\WeChat", L"WeChat.exe"},
             }) {
            const std::wstring dir = queryRegStr(root, sub, L"InstallPath");
            if (!dir.empty()) {
                const std::wstring cand = dir + L"\\" + exe;
                if (existsFile(cand)) return cand;
            }
        }
        for (const wchar_t* cand : {
                 L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe",
                 L"C:\\Program Files (x86)\\Tencent\\WeChat\\WeChat.exe",
                 L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe",
                 L"D:\\Program Files\\Tencent\\Weixin\\Weixin.exe",
                 L"D:\\Program Files (x86)\\Tencent\\WeChat\\WeChat.exe",
             }) {
            if (existsFile(cand)) return cand;
        }
    }

    const bool isQq = (ident.canonicalKey == L"qq" || exLow == L"qq.exe" || exLow == L"qqnt.exe" ||
                       exLow == L"qqsclauncher.exe" || hintLow == L"qq");
    if (isQq) {
        if (auto live = findRunningExe({L"qq.exe", L"qqnt.exe"}); !live.empty()) return live;
        for (const auto& [root, sub] : std::initializer_list<std::pair<HKEY, const wchar_t*>>{
                 {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Tencent\\QQNT"},
                 {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Tencent\\QQNT"},
             }) {
            const std::wstring dir = queryRegStr(root, sub, L"Install");
            if (!dir.empty() && existsFile(dir + L"\\QQ.exe")) return dir + L"\\QQ.exe";
        }
        if (existsFile(L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe")) {
            return L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe";
        }
    }

    if (!exLow.empty() && exLow.size() > 4 && exLow.ends_with(L".exe")) {
        // 检查 Windows App Paths 注册表与父目录外层引导器（修复版本子目录升级如 App\1.0.0\foo.exe -> App\foo.exe）
        const std::wstring appPathKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + exLow;
        for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            const std::wstring regExe = queryRegStr(root, appPathKey.c_str(), L"");
            if (!regExe.empty() && existsFile(regExe)) return regExe;
        }
        const std::filesystem::path deadP(lnkTargetMissing ? ident.exePathLower : deadTarget);
        const std::wstring fn = deadP.filename().wstring();
        if (!fn.empty()) {
            const auto p1 = deadP.parent_path().parent_path() / fn;
            if (!p1.empty() && existsFile(p1.wstring())) return p1.wstring();
            const auto p2 = deadP.parent_path().parent_path().parent_path() / fn;
            if (!p2.empty() && existsFile(p2.wstring())) return p2.wstring();
        }
    }
    return {};
}

bool Launcher::Launch(const std::wstring& target, const std::wstring& args, HMONITOR targetMonitor,
                      const std::wstring& appNameHint) {
    if (target.empty()) return false;
    const std::wstring expanded = Str::ExpandEnv(target);
    if (args.empty() && PinBusy(expanded)) return true;
    const auto intent = BeginIntent();

    // 1. 文件夹、系统协议 (ms-settings: 等)、特殊 Shell 目录或普通文档/图片文件：
    //    直接按系统关联程序打开（绝不拿文件名误匹配到微信/QQ/设置等已运行软件！），并支持副屏自动迁屏。
    const bool isProtocolOrDir = IsProtocolOrShellFolderTarget(expanded);
    const bool isDataFile = !isProtocolOrDir && IsRegularDataFile(expanded);
    if (isProtocolOrDir || isDataFile) {
        const bool isFolder =
            (_wcsnicmp(expanded.c_str(), L"shell:", 6) == 0) ||
            ((GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) &&
             ((GetFileAttributesW(expanded.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0));
        auto preSnap = isFolder && targetMonitor ? SnapshotVisibleTopWindows() : std::unordered_set<HWND>{};
        const std::wstring workDir = isDataFile ? Str::ParentDirectory(expanded) : L"";
        const std::wstring argsCopy = args;
        return QueueShellAction([expanded, argsCopy, workDir] {
            return OpenWithShell(expanded, argsCopy, workDir);
        }, {}, std::move(preSnap), isFolder ? targetMonitor : nullptr, isFolder, intent);
    }

    const ResolvedAppIdentity ident = AppResolver::ResolveConfigTarget(expanded, appNameHint);
    // Steam 子进程 steamwebhelper.exe 与 Windhawk 子目录 UI\windhawk.exe 自动归一到可直启主程序
    {
        const std::wstring steamFixed = tray_wake::NormalizeSteamExePath(expanded);
        if (steamFixed != expanded && GetFileAttributesW(steamFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
            LOG(L"Launcher::Launch normalized steam helper");
            return Launch(steamFixed, args, targetMonitor, appNameHint.empty() ? L"Steam" : appNameHint);
        }
        const std::wstring whFixed = tray_wake::NormalizeWindhawkExePath(expanded);
        if (whFixed != expanded && GetFileAttributesW(whFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
            LOG(L"Launcher::Launch normalized windhawk");
            return Launch(whFixed, args, targetMonitor, appNameHint.empty() ? L"Windhawk" : appNameHint);
        }
        // 自动自愈已升级/迁移的失效快捷方式或旧版路径（如微信 3.x WeChat.exe -> 4.x Weixin.exe）
        const std::wstring migrated = ResolveMigratedMissingAppExe(expanded, ident, appNameHint);
        if (!migrated.empty() && _wcsicmp(migrated.c_str(), expanded.c_str()) != 0) {
            LOG(L"Launcher::Launch migrated stale target to live install");
            return Launch(migrated, args, targetMonitor, appNameHint);
        }
    }
    LOG(L"Wake request=%llu route=resolve", static_cast<unsigned long long>(intent.serial));
    const bool entryHasCustomArgs = ident.hasEntryArguments &&
        !AppResolver::IsBrowserProxyExe(ident.exeNameLower) &&
        !AppResolver::IsBrowserPwaAumid(ident.aumidLower, ident.exeNameLower);
    if (args.empty() && entryHasCustomArgs && expanded.size() > 4 &&
        !_wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") &&
        AppResolver::UseDesktopPath(ident.exePathLower, ident.aumidLower))
        return QueueProfileShortcut(expanded, ident, intent);

    // 1.5 访达 (explorer.exe) 专属快路径：若有真实文件资源管理器 CabinetWClass 则前置（跨屏时迁移至点击屏），
    //     若无则直接打开「此电脑 / 指定路径」，彻底杜绝命中 explorer 隐藏壳窗导致点击无反应！
    if (ident.exeNameLower == L"explorer.exe") {
        if (args.empty()) {
            if (const auto existingExplorer = FindExistingVisibleAppWindowForIdentity(ident)) {
                LOG(L"Launcher::Launch [Explorer CabinetWClass]: existing window");
                return ActivateTarget(existingExplorer, intent, targetMonitor, false);
            }
        }
        auto preSnap = SnapshotVisibleTopWindows();
        const std::wstring explorerArg = args.empty() ? L"shell:MyComputerFolder" : args;
        return QueueShellAction([explorerArg] {
            return OpenWithShell(L"explorer.exe", explorerArg, L"");
        }, ident, std::move(preSnap), targetMonitor, true, intent);
    }

    // 检查 .lnk 快捷方式是否自带自定义命令行参数，及是否为通用解释器宿主（避免劫持带参个人程序导致打开空白！）
    const bool isGenericRuntimeHost =
        (ident.exeNameLower == L"python.exe" || ident.exeNameLower == L"pythonw.exe" ||
         ident.exeNameLower == L"node.exe" || ident.exeNameLower == L"java.exe" ||
         ident.exeNameLower == L"javaw.exe" || ident.exeNameLower == L"dotnet.exe" ||
         ident.exeNameLower == L"electron.exe" || ident.exeNameLower == L"cmd.exe" ||
         ident.exeNameLower == L"powershell.exe" || ident.exeNameLower == L"pwsh.exe" ||
         ident.exeNameLower == L"wscript.exe" || ident.exeNameLower == L"cscript.exe");

    // 2. 无特殊命令行参数且非通用解释器宿主/带参快捷方式时，检测目标软件是否已经在桌面打开/最小化，或已在系统托盘后台驻留运行
    if (args.empty() && !entryHasCustomArgs && !isGenericRuntimeHost) {
        // 2A. 若该软件已有可见或最小化在任务栏的主窗口（如 Antigravity / 微信 / 抖音 / Chrome / WPS 已打开），直接前置恢复！
        bool ambiguous = false;
        if (const auto existingHwnd = FindExistingVisibleAppWindowForIdentity(ident, &ambiguous)) {
            LOG(L"Wake request=%llu route=visible", static_cast<unsigned long long>(intent.serial));
            return ActivateTarget(existingHwnd, intent, targetMonitor, false);
        }
        if (ambiguous) {
            ReportTrayStatus(kTrayChanged);
            return false;
        }

        // 2B. 若该软件正隐藏在系统托盘后台运行，统一走严格匹配 MatchesTrayApp 唤醒，绝不因短 pinKey("qq") 误唤醒 QQ！
        //     防线（需求 2/4）：MSIX 封装应用（如 ChatGPT）、WPS 及 Electron 单实例（飞书/VS Code）
        //     禁止被后台托盘缓存劫持绕过原生单实例/AppsFolder 激活，防止裸启 WindowsApps 或强显隐藏壳窗导致无法操作/黑屏闪退！
        const bool isProtectedAppsFolderOrMsix =
            (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) ||
            tray_wake::IsMsixProtectedExePath(ident.exePathLower) ||
            ident.exeNameLower == L"chatgpt.exe";
        const bool preferNativeSingleInstanceLaunch =
            isProtectedAppsFolderOrMsix ||
            ident.canonicalKey == L"wps" ||
            ident.canonicalKey == L"windhawk" ||
            ident.exeNameLower == L"windhawk.exe" ||
            ident.exeNameLower == L"wps.exe" || ident.exeNameLower == L"ksolaunch.exe" ||
            ident.exeNameLower == L"wpsoffice.exe" || ident.exeNameLower == L"et.exe" ||
            ident.exeNameLower == L"wpp.exe" || ident.exeNameLower == L"code.exe" ||
            tray_wake::IsElectronSingleInstanceRelaunchPreferred(ident.exeNameLower, ident.canonicalKey);

        // 2C. 实时兜底保护（覆盖 QQ / 微信 / 千牛 / QQ音乐 / 网易云 / 酷狗 / 钉钉 / 企业微信 / 百度网盘 / 迅雷 / 抖音 / WorkBuddy）：
        //     收集同家族全部存活 PID（绝不因 break 在首个渲染子进程 PID 上而漏掉真正的主窗进程！），唤醒隐藏主窗！
        //     注：WPS、飞书（Electron 单实例）与 MSIX（ChatGPT）已由上方放行原生单实例/AppsFolder 激活，不再强拐进 TrayBridge！
        const std::wstring& exLow = ident.exeNameLower;
        const bool isLiveTrayCandidate =
            !preferNativeSingleInstanceLaunch &&
            (ident.canonicalKey == L"qq" || ident.canonicalKey == L"tim" ||
             ident.canonicalKey == L"wechat" || ident.canonicalKey == L"aliworkbench" ||
             ident.canonicalKey == L"cloudmusic" ||
             ident.canonicalKey == L"qqmusic" || ident.canonicalKey == L"douyin" ||
             ident.canonicalKey == L"workbuddy" || ident.canonicalKey == L"telegram" ||
             ident.canonicalKey == L"dingtalk" ||
             exLow == L"weixin.exe" || exLow == L"wechat.exe" || exLow == L"qq.exe" ||
             exLow == L"tim.exe" || exLow == L"aliworkbench.exe" || exLow == L"qianniu.exe" ||
             exLow == L"aliim.exe" || exLow == L"discord.exe" || exLow == L"leigod.exe" ||
             exLow == L"clash-verge.exe" || exLow == L"clash.exe" || exLow == L"flclash.exe" ||
             exLow == L"mihomo-party.exe" || exLow == L"v2rayn.exe" || exLow == L"karing.exe" ||
             exLow == L"qqmusic.exe" || exLow == L"cloudmusic.exe" || exLow == L"kugou.exe" ||
             exLow == L"kugou7.exe" || exLow == L"kwmusic.exe" || exLow == L"kuwomusic.exe" ||
             exLow == L"sodamusic.exe" || exLow == L"qishui.exe" || exLow == L"soda.exe" ||
             exLow == L"spotify.exe" || exLow == L"lx-music-desktop.exe" || exLow == L"yesplaymusic.exe" ||
             exLow == L"foobar2000.exe" || exLow == L"musicbee.exe" || exLow == L"aimp.exe" ||
             exLow == L"dingtalk.exe" ||
             exLow == L"wxwork.exe" || exLow == L"telegram.exe" ||
             exLow == L"baidunetdisk.exe" || exLow == L"thunder.exe" ||
             exLow == L"wegame.exe" ||
             exLow == L"steam.exe" || exLow == L"steamwebhelper.exe" ||
             ident.canonicalKey == L"pddworkbench" || tray_wake::IsPddMerchantExeName(exLow) ||
             ident.canonicalKey == L"360safe" || ident.canonicalKey == L"360sd" ||
             ident.canonicalKey == L"leagueoflegends_client" ||
             exLow == L"leagueclient.exe" || exLow == L"leagueclientux.exe");
        // A resolved desktop pin may match stale rows, a renderer or multiple
        // instances. Only use the original entry for a cold start; the cache
        // never supplies an executable to start on the user's behalf.
        const auto* relayRuntime = activation_tray::RelayRuntime(exLow);
        // AppsFolder may reference a multi-account desktop client rather
        // than an MSIX or a single-instance entry. Never run its raw exe again.
        const bool chat = activation_tray::IsChatImage(exLow);
        if ((!preferNativeSingleInstanceLaunch || chat) &&
            AppResolver::UseDesktopPath(ident.exePathLower, ident.aumidLower)) {
            const auto rows = PinnedRows(ident);
            if (isLiveTrayCandidate || chat || !rows.empty()) {
                const auto family = ReadPinnedFamily(ident);
                const auto refuse = [&](DWORD reason) {
                    LOG(L"Wake request=%llu cancelled=%lu", static_cast<unsigned long long>(intent.serial), reason);
                    ReportTrayStatus(reason);
                    return false;
                };
                if (!family.certain) return refuse(family.refusal);
                if (!family.members.empty()) {
                    const auto* root = family.SingleRoot();
                    const BackgroundTrayApp* selected = nullptr;
                    if (!SelectPinnedRow(rows, family, selected) || (!root && (!selected || chat)))
                        return refuse(kTrayChanged);
                    if (!TrayIntentCurrent(intent)) return false;
                    const bool account = selected && AccountSlot(*selected);
                    if (relayRuntime && root && !account && (!selected || !selected->trayCallbackHwnd) &&
                        _wcsicmp(std::filesystem::path(root->image).filename().c_str(), relayRuntime) == 0) {
                        return QueuePinnedRelay(expanded, ident, *root, targetMonitor, intent);
                    }
                    BackgroundTrayApp live;
                    if (selected) {
                        live = *selected;
                        live.processBirth = family.Member(live.pid)->created;
                    } else {
                        live.pid = root->pid;
                        live.processBirth = root->created;
                        live.exePath = root->image;
                        // Without a registered slot, the caption may be a user alias
                        // for an entirely different tray button. Derive it from the verified
                        // image, never the displayed pin. An unknown name is not a UIA target.
                        const auto image = std::filesystem::path(root->image).filename();
                        const auto key = AppResolver::CanonicalAppKey(image.wstring());
                        live.pinKey = key == L"wechat" ? L"weixin" : (!key.empty() ? key : exLow);
                        if (key == L"qq") live.name = L"QQ";
                        else if (key == L"tim") live.name = L"TIM";
                        else if (key == L"wechat") live.name = L"微信";
                        else if (key == L"qqmusic") live.name = L"QQ音乐";
                        else if (key == L"cloudmusic") live.name = L"网易云音乐";
                        else if (!key.empty()) live.name = image.stem().wstring();
                    }
                    if (!account) {
                        live.pids.clear();
                        for (const auto& p : family.members) live.pids.push_back(p.pid);
                    }
                    LOG(L"Wake request=%llu route=tray refreshed=%d members=%zu account=%d",
                        static_cast<unsigned long long>(intent.serial), !selected, family.members.size(), account);
                    const auto pending = std::make_shared<const PendingPin>(expanded, intent);
                    if (PinBusy(expanded, pending)) return true;
                    // Alias the original click. The native queue owns its lifetime
                    // until dispatch/observation ends, without storing it in a cache.
                    return TrayBridge::ActivateOrLaunchBackgroundApp(live, targetMonitor, TrayBridge::TrayGesture::Wake,
                        std::shared_ptr<const Intent>(pending, &pending->intent));
                }
            }
        }
    }

    auto preLaunchSnap = SnapshotVisibleTopWindows();

    // 3. 目标软件尚未运行（冷启动）：
    if (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        const std::wstring rawAumid = expanded.substr(17);
        std::wstring resolvedExe;
        std::wstring appsArgs;
        AppResolver::ResolveAppsFolderLaunchInfo(rawAumid, resolvedExe, appsArgs);
        const std::wstring argsCopy = args;
        std::wstring cleanUserArgs = argsCopy;
        if (!cleanUserArgs.empty() && AppResolver::IsBrowserPwaCommandLine(cleanUserArgs)) {
            std::wstring cmdExe, cmdArgs;
            if (AppResolver::SplitCommandLineExeAndArgs(cleanUserArgs, cmdExe, cmdArgs) &&
                AppResolver::IsBrowserProxyExe(cmdExe)) {
                if (resolvedExe.empty() && GetFileAttributesW(cmdExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    resolvedExe = cmdExe;
                }
                cleanUserArgs = cmdArgs;
            }
        }
        const std::wstring resolvedLow = AppResolver::NormalizeLower(resolvedExe);
        const bool isProtectedMsixExe = (resolvedLow.find(L"\\windowsapps\\") != std::wstring::npos);
        const bool isBrowserPwa =
            AppResolver::IsBrowserPwaAumid(rawAumid, resolvedExe) || AppResolver::IsBrowserProxyExe(resolvedExe);
        const std::wstring effectiveArgs = !appsArgs.empty() ? appsArgs : cleanUserArgs;

        // 严禁对 Edge/Chrome PWA（msedge_proxy.exe / chrome_proxy.exe）无参数裸启（否则会直接打开浏览器首页！）：
        // 若解析出了目标 .exe 与完整参数（--profile-directory=... --app-id=...），直接带完整参数启动；
        // 若为 PWA 但未解析出参数，则必须走 FOLDERID_AppsFolder 原生 PIDL 激活（由 Shell 保留快捷方式完整参数）！
        const bool allowDirectExe =
            !resolvedExe.empty() && !isProtectedMsixExe && !activation_tray::IsChatImage(ident.exeNameLower) &&
            GetFileAttributesW(resolvedExe.c_str()) != INVALID_FILE_ATTRIBUTES &&
            (!isBrowserPwa || !effectiveArgs.empty());

        if (allowDirectExe) {
            const std::wstring exeWorkDir = Str::ParentDirectory(resolvedExe);
            return QueueShellAction([resolvedExe, rawAumid, effectiveArgs, argsCopy, exeWorkDir, isBrowserPwa] {
                const auto status = LaunchDesktopItem(resolvedExe, effectiveArgs, exeWorkDir);
                if (status == ERROR_SUCCESS || status == ERROR_CANCELLED) return status;
                return LaunchAppsFolderItem(rawAumid, isBrowserPwa ? L"" : argsCopy);
            }, ident, std::move(preLaunchSnap), targetMonitor, false, intent);
        }

        // 关键修复：必须在 STA (COINIT_APARTMENTTHREADED) 线程中执行 FOLDERID_AppsFolder PIDL / UWP 激活，
        // 彻底根治 Win32 AppID（如 WorkBuddy.WorkBuddy / BiliBiliPC / QQ / AutoGenerated）与 Edge/Chrome PWA 单击无反应或错开首页问题！
        return QueueShellAction([rawAumid, argsCopy, isBrowserPwa] {
            const auto status = LaunchAppsFolderItem(rawAumid, isBrowserPwa ? L"" : argsCopy);
            if (status == ERROR_SUCCESS || status == ERROR_CANCELLED || !isBrowserPwa || argsCopy.empty())
                return status;
            // Keep the saved PWA relaunch command only for a genuine failure.
            std::wstring fallbackExe, fallbackArgs;
            if (!AppResolver::SplitCommandLineExeAndArgs(argsCopy, fallbackExe, fallbackArgs) ||
                GetFileAttributesW(fallbackExe.c_str()) == INVALID_FILE_ATTRIBUTES) return status;
            return OpenWithShell(fallbackExe, fallbackArgs, Str::ParentDirectory(fallbackExe));
        }, ident, std::move(preLaunchSnap), targetMonitor, false, intent);
    }

    // 4. .lnk 快捷方式或普通 .exe 可执行文件：
    const bool isLnk = (expanded.size() > 4 && _wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") == 0);
    const std::wstring workDir = isLnk ? L"" : Str::ParentDirectory(expanded);
    const std::wstring argsCopy = args;

    if (GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return QueueShellAction([expanded, argsCopy, workDir] {
            return LaunchDesktopItem(expanded, argsCopy, workDir);
        }, ident, std::move(preLaunchSnap), targetMonitor, false, intent);
    }

    const DWORD failure = OpenWithShell(expanded, args, workDir);
    if (failure == ERROR_SUCCESS) {
        RelocateNewWindowToMonitorAsync(ident, std::move(preLaunchSnap), targetMonitor, false, intent);
        return true;
    }

    ReportLaunchFailure(failure);
    LOG(L"Launcher: failed to launch (%lu)", failure);
    return false;
}

bool Launcher::OpenFilesWithApp(const std::wstring& appTarget, const std::vector<std::wstring>& files,
                                HMONITOR targetMonitor) {
    if (appTarget.empty() || files.empty()) return false;
    const auto intent = BeginIntent();
    const std::wstring expanded = Str::ExpandEnv(appTarget);

    // 拼接安全带引号的文件路径参数，兼容空格、内部引号与末尾反斜杠（防 "D:\" 转义闭引号吞掉后续参数）
    auto buildQuotedArgs = [](const std::vector<std::wstring>& list) -> std::wstring {
        std::wstring out;
        for (const auto& f : list) {
            if (f.empty()) continue;
            if (!out.empty()) out.push_back(L' ');
            out.push_back(L'"');
            size_t pendingSlashes = 0;
            for (wchar_t ch : f) {
                if (ch == L'\\') {
                    ++pendingSlashes;
                } else if (ch == L'"') {
                    out.append(pendingSlashes * 2 + 1, L'\\');
                    out.push_back(L'"');
                    pendingSlashes = 0;
                } else {
                    if (pendingSlashes > 0) {
                        out.append(pendingSlashes, L'\\');
                        pendingSlashes = 0;
                    }
                    out.push_back(ch);
                }
            }
            if (pendingSlashes > 0) {
                out.append(pendingSlashes * 2, L'\\');
            }
            out.push_back(L'"');
        }
        return out;
    };
    const std::wstring fileArgs = buildQuotedArgs(files);
    if (fileArgs.empty()) return false;

    const ResolvedAppIdentity ident = AppResolver::ResolveConfigTarget(expanded);
    auto preSnap = targetMonitor ? SnapshotVisibleTopWindows() : std::unordered_set<HWND>{};
    // File drops only requested relocation when a monitor was selected.
    const auto submit = [&](auto action, bool explorer = false) {
        return QueueShellAction(std::move(action), targetMonitor ? ident : ResolvedAppIdentity{},
                                std::move(preSnap), targetMonitor, explorer, intent);
    };
    LOG(L"Launcher::OpenFilesWithApp count=%zu", files.size());

    // 0. 访达 (explorer.exe / shell:AppsFolder\Microsoft.Windows.Explorer) 专属快路径：
    //    拖入文件夹直接打开，拖入文件则资源管理器定位选中！
    const std::wstring expLow = AppResolver::NormalizeLower(expanded);
    if (ident.exeNameLower == L"explorer.exe" ||
        expLow == L"shell:appsfolder\\microsoft.windows.explorer") {
        const std::wstring first = files.front();
        const DWORD attr = GetFileAttributesW(first.c_str());
        const bool isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        const std::wstring arg = isDir ? (L"\"" + first + L"\"") : (L"/select,\"" + first + L"\"");
        return submit([arg] { return OpenWithShell(L"explorer.exe", arg, L"", false); }, true);
    }

    // 1. shell:AppsFolder\<AUMID>：
    //    关键修复：非受保护 MSIX 的普通 Win32 桌面应用（微信/QQ/Telegram/WorkBuddy/哔哩哔哩/抖音/WPS/百度网盘等）
    //    若先调 ActivateForFile 会静默吞掉文件路径参数！必须优先用解析出的真实 resolvedExe + fileArgs 直接启动，
    //    仅对真正受保护的 UWP/MSIX 应用（WindowsApps 目录或无 exe）走 IApplicationActivationManager::ActivateForFile！
    if (_wcsnicmp(expanded.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        const std::wstring rawAumid = expanded.substr(17);
        const std::wstring resolvedExe = AppResolver::ResolveAppsFolderExePath(rawAumid);
        const std::wstring resolvedLow = AppResolver::NormalizeLower(resolvedExe);
        const bool isProtectedMsix = (resolvedLow.find(L"\\windowsapps\\") != std::wstring::npos);

        if (!resolvedExe.empty() && !isProtectedMsix &&
            GetFileAttributesW(resolvedExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const std::wstring workDir = Str::ParentDirectory(resolvedExe);
            LOG(L"Launcher::OpenFilesWithApp [AppsFolder->Win32Exe] resolved");
            return submit([resolvedExe, fileArgs, workDir] {
                return OpenWithShell(resolvedExe, fileArgs, workDir);
            });
        }

        return submit([rawAumid, resolvedExe, isProtectedMsix, files, fileArgs] {
            const auto status = SubmitPackagedFiles(rawAumid, files);
            if (status == ERROR_SUCCESS || status == ERROR_CANCELLED || status == Launcher::kFilesPartial ||
                resolvedExe.empty() || isProtectedMsix ||
                GetFileAttributesW(resolvedExe.c_str()) == INVALID_FILE_ATTRIBUTES) return status;
            return OpenWithShell(resolvedExe, fileArgs, Str::ParentDirectory(resolvedExe));
        });
    }

    // 2. .lnk 快捷方式：必须解析到真实 .exe 并保留原有快捷方式参数，避免 Windows Shell 忽略传给 .lnk 的 lpParameters！
    std::wstring launchExe = expanded;
    std::wstring extraPrefixArgs;
    if (expanded.size() > 4 && _wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") == 0) {
        const std::wstring resolved = ResolveShortcutTarget(expanded);
        if (!resolved.empty() && GetFileAttributesW(resolved.c_str()) != INVALID_FILE_ATTRIBUTES) {
            launchExe = resolved;
        }
        winrt::com_ptr<IShellLinkW> sl;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(sl.put()))) &&
            sl) {
            winrt::com_ptr<IPersistFile> pf;
            if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(pf.put()))) && pf &&
                SUCCEEDED(pf->Load(expanded.c_str(), STGM_READ))) {
                wchar_t argBuf[1024]{};
                if (SUCCEEDED(sl->GetArguments(argBuf, ARRAYSIZE(argBuf))) && argBuf[0]) {
                    extraPrefixArgs = argBuf;
                }
            }
        }
    }

    // 3. 访达 (explorer.exe)：拖入文件夹直接打开文件夹，拖入文件则定位选中
    const std::wstring fnLow =
        AppResolver::NormalizeLower(std::filesystem::path(launchExe).filename().wstring());
    if (fnLow == L"explorer.exe") {
        const std::wstring first = files.front();
        const DWORD attr = GetFileAttributesW(first.c_str());
        const bool isDir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        const std::wstring arg = isDir ? (L"\"" + first + L"\"") : (L"/select,\"" + first + L"\"");
        return submit([arg] { return OpenWithShell(L"explorer.exe", arg, L"", false); }, true);
    }

    const std::wstring fullArgs = extraPrefixArgs.empty() ? fileArgs : (extraPrefixArgs + L" " + fileArgs);
    const std::wstring workDir = Str::ParentDirectory(launchExe);
    return submit([launchExe, fullArgs, workDir] {
        return OpenWithShell(launchExe, fullArgs, workDir);
    });
}

void Launcher::ReportTrayActionDenied() {
    ReportLaunchFailure(kTrayActionDenied);
}

void Launcher::ReportTrayStatus(DWORD code) {
    ReportLaunchFailure(code);
}

void Launcher::ReportExitUnverified(bool pending) {
    ReportLaunchFailure(pending ? kExitPending : kExitUnverified);
}

void Launcher::SetActivationOwner(HWND hwnd) {
    // A destroy event may have occurred while hooks were detached. Never
    // revive an old identity just because HWND/PID/TID happen to match.
    if (hwnd) ++g_trackerSession;
    g_activationOwner.store(hwnd);
    ++g_intentSerial;
    std::lock_guard lock(g_receiptMutex);
    g_receipt = {};
}

void Launcher::SetDwmDestroyObserver(void (*observer)(HWND) noexcept) noexcept {
    g_dwmDestroyObserver.store(observer);
}

void Launcher::SetStageDestroyObserver(void (*observer)(HWND) noexcept) noexcept {
    g_stageDestroyObserver.store(observer);
}

void Launcher::InvalidateWindow(HWND hwnd) {
    if (!hwnd) return;
    ++EpochFor(hwnd);
    if (const auto observer = g_dwmDestroyObserver.load()) observer(hwnd);
    if (const auto observer = g_stageDestroyObserver.load()) observer(hwnd);
}

activation_policy::WindowKey Launcher::CurrentWindowKey(HWND hwnd) {
    if (!hwnd) return {};
    const uint32_t session = g_trackerSession.load();
    const uint32_t epoch = EpochFor(hwnd).load();
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!tid || !pid || epoch != EpochFor(hwnd).load() || session != g_trackerSession.load()) return {};
    return {reinterpret_cast<uintptr_t>(hwnd), pid, tid, epoch + session};
}

activation_policy::Intent Launcher::BeginIntent() {
    Intent result;
    result.serial = ++g_intentSerial;
    result.foreground = CurrentWindowKey(GetForegroundWindow());
    LASTINPUTINFO li{sizeof(li)};
    result.validInput = GetLastInputInfo(&li) != FALSE;
    result.lastInput = li.dwTime;
    return result;
}

bool Launcher::IntentCurrent(const Intent& intent, HWND target) {
    if (!CurrentInput(intent)) return false;
    HWND fg = GetForegroundWindow();
    const auto foreground = CurrentWindowKey(fg);
    return Same(intent.foreground, foreground) ||
           (target && activation_policy::OwnsFocus(CurrentWindowKey(target), foreground, RootOwner(fg)));
}

bool Launcher::TrayIntentCurrent(const Intent& intent, HWND target) {
    if (!intent.validInput || !intent.serial || intent.serial != g_intentSerial.load()) return false;
    LASTINPUTINFO sample{sizeof(sample)};
    if (!GetLastInputInfo(&sample)) return false;
    const HWND fg = GetForegroundWindow();
    const auto current = CurrentWindowKey(fg);
    // A pointer move also advances dwTime. It must not erase a tray click,
    // but another real foreground (even in the same PID) or newer request wins.
    const bool allowed = (!fg && !intent.foreground) || Same(intent.foreground, current) ||
                         (target && activation_policy::OwnsFocus(CurrentWindowKey(target), current, RootOwner(fg)));
    return allowed && intent.serial == g_intentSerial.load();
}

bool Launcher::StageIntentCurrent(const Intent& intent, HWND target) {
    if (!target || !intent.serial || intent.serial != g_intentSerial.load()) return false;
    const auto requested = CurrentWindowKey(target);
    if (!requested) return false;
    const HWND fg = GetForegroundWindow();
    const auto current = CurrentWindowKey(fg);
    const bool allowed = Same(intent.foreground, current) ||
                         activation_policy::OwnsFocus(requested, current, RootOwner(fg));
    return allowed && intent.serial == g_intentSerial.load();
}

bool Launcher::CanCollapseWindow(HWND hwnd) {
    const auto requested = CurrentWindowKey(hwnd);
    const HWND fg = GetForegroundWindow();
    return activation_policy::CanCollapse(requested, CurrentWindowKey(fg), RootOwner(fg), IsIconic(hwnd) != FALSE);
}

namespace {
bool SameTarget(const ActivationReceipt& r) {
    if (!Same(r.requested, Launcher::CurrentWindowKey(Handle(r.requested))) ||
        !Same(r.target, Launcher::CurrentWindowKey(Handle(r.target)))) return false;
    return Same(r.requested, r.target) ||
           activation_policy::OwnsFocus(r.requested, r.target, RootOwner(Handle(r.target)));
}

bool Confirmed(const ActivationReceipt& r) {
    // Visibility checks can outlive the sampled foreground. Read it last.
    if (!SameTarget(r) || IsConcealed(Handle(r.requested)) || IsConcealed(Handle(r.target))) return false;
    const HWND fg = GetForegroundWindow();
    return activation_policy::OwnsFocus(r.target, Launcher::CurrentWindowKey(fg), RootOwner(fg)) &&
           SameTarget(r);
}

bool CanSubmit(const ActivationReceipt& r, bool deferred) {
    // Preserve the click recorded before lookup. A foreground switch or
    // nested request during compatibility checks/restore wins. Ordinary
    // pointer motion on an unchanged foreground need not cancel a direct
    // click; deferred requests retain their stricter input check.
    if (r.intent.serial != g_intentSerial.load() || !SameTarget(r) ||
        (deferred && !CurrentInput(r.intent))) return false;
    if (r.tray) return Launcher::TrayIntentCurrent(r.intent, Handle(r.requested)) && SameTarget(r);
    const HWND fg = GetForegroundWindow();
    if (!fg) return !r.intent.foreground && CurrentInput(r.intent);
    const auto current = Launcher::CurrentWindowKey(fg);
    const bool relevant = Same(r.intent.foreground, current) ||
                          activation_policy::OwnsFocus(r.requested, current, RootOwner(fg));
    return relevant && r.intent.serial == g_intentSerial.load();
}

void TraceReceipt(const ActivationReceipt& r, const wchar_t* status) {
    LOG(L"Activation %s request=%llu has_source=%d has_pid=%d has_target=%d elevated=%d", status,
        static_cast<unsigned long long>(r.intent.serial), Handle(r.requested) != nullptr,
        r.requested.pid != 0, Handle(r.target) != nullptr, r.elevated ? 1 : 0);
}

void ReportActivationFailure(const ActivationReceipt& r) {
    TraceReceipt(r, L"unconfirmed");
    ReportLaunchFailure(r.elevated ? Launcher::kElevatedActivationDenied : Launcher::kActivationDenied);
}

void CALLBACK ResumeUwpFrame(PTP_CALLBACK_INSTANCE, void* context) {
    std::unique_ptr<ActivationReceipt> r(static_cast<ActivationReceipt*>(context));
    const auto hwnd = Handle(r->requested);
    const auto current = [&] {
        return GetTickCount64() < r->deadline && Launcher::IntentCurrent(r->intent, hwnd) &&
               SameTarget(*r) && IsConcealed(hwnd);
    };
    if (!current()) return;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return;
    try {
        winrt::com_ptr<IPropertyStore> store;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put()))) && store) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            const HRESULT read = store->GetValue(PKEY_AppUserModel_ID, &pv);
            std::wstring id;
            if (SUCCEEDED(read) && pv.vt == VT_LPWSTR && pv.pwszVal) id = pv.pwszVal;
            PropVariantClear(&pv);
            if (!id.empty() && current()) LaunchUwpAumid(id);
        }
    } catch (...) {
        LOG(L"Activation: UWP frame resume unavailable");
    }
    CoUninitialize();
}

bool RegisterReceipt(const ActivationReceipt& r) {
    {
        std::lock_guard lock(g_receiptMutex);
        if (r.intent.serial != g_intentSerial.load()) return false;
        g_receipt = r;
    }
    if (PostToOwner(Launcher::kActivationReceipt)) return true;
    std::lock_guard lock(g_receiptMutex);
    if (g_receipt.intent.serial == r.intent.serial) g_receipt = {};
    return false;
}

bool ActivateTarget(WindowKey requested, const Intent& intent, HMONITOR targetMonitor, bool forceMaximize,
                    bool deferred, bool tray) {
    const HWND hwnd = Handle(requested);
    if (!Same(requested, Launcher::CurrentWindowKey(hwnd)) || !IsWindowVisible(hwnd) || IsHungAppWindow(hwnd))
        return false;

    ActivationReceipt request{intent, requested, requested};
    request.tray = tray;
    request.strictRestore = deferred;
    request.elevated = Launcher::IsElevatedWindow(hwnd);
    if (!CanSubmit(request, deferred)) return false;
    if (!IsWindowEnabled(hwnd)) {
        const HWND popup = GetLastActivePopup(hwnd);
        const auto popupKey = Launcher::CurrentWindowKey(popup);
        if (!popup || popup == hwnd || !IsWindowVisible(popup) || !IsWindowEnabled(popup) ||
            IsHungAppWindow(popup) ||
            !activation_policy::OwnsFocus(requested, popupKey, RootOwner(popup))) {
            ReportActivationFailure(request);
            return false;
        }
        request.target = popupKey;
    }
    const HWND target = Handle(request.target);
    const LONG_PTR ex = GetWindowLongPtrW(target, GWL_EXSTYLE);
    if ((ex & (WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
        ReportActivationFailure(request);
        return false;
    }
    if (!CanSubmit(request, deferred)) return false;

    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    const bool game = game_logic::IsKnownGameWindowClass(cls);
    const bool iconic = IsIconic(hwnd) != FALSE;
    const bool maximize = forceMaximize && !game;
    const bool needsRestore = iconic || (maximize && !IsZoomed(hwnd));
    const bool mayMove = targetMonitor && hwnd == target && !request.elevated && !game &&
                         (iconic || !Launcher::IsWindowFullscreenOnMonitor(hwnd));
    if (!CanSubmit(request, deferred)) return false;
    const bool moved = mayMove && Launcher::MoveWindowToMonitorWorkArea(hwnd, targetMonitor);
    if (needsRestore && !(moved && iconic && !maximize)) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        const bool restoreMax = maximize || (!game && iconic && GetWindowPlacement(hwnd, &wp) &&
                                              (wp.flags & WPF_RESTORETOMAXIMIZED));
        const bool preferCommand = !request.elevated && iconic &&
            (wcscmp(cls, L"mmui::MainWindow") == 0 || wcscmp(cls, L"WeChatMainWndForPC") == 0 ||
             wcsncmp(cls, L"Qt", 2) == 0 || CompatRules::EvaluateHwnd(hwnd).preferScRestore);
        if (!CanSubmit(request, deferred)) return false;
        if (!preferCommand || !PostMessageW(hwnd, WM_SYSCOMMAND, restoreMax ? SC_MAXIMIZE : SC_RESTORE, 0)) {
            if (!CanSubmit(request, deferred)) return false;
            ShowWindowAsync(hwnd, restoreMax ? SW_SHOWMAXIMIZED : SW_RESTORE);
        }
    }

    // A normal foreground request is sufficient. Do not join input queues,
    // change a third-party topmost style, synthesize input or operate Explorer.
    // Do not request foreground twice while ShowWindowAsync/SC_RESTORE is still queued.
    request.awaitRestore = iconic && IsIconic(hwnd);
    if (!request.awaitRestore && !Confirmed(request)) {
        if (!CanSubmit(request, deferred)) return false;
        SetForegroundWindow(target);
    }
    if (Confirmed(request)) {
        TraceReceipt(request, L"confirmed");
        return true;
    }
    if (!CanSubmit(request, deferred)) return false;
    request.uwpFallback = !request.elevated && iconic && wcscmp(cls, L"ApplicationFrameWindow") == 0;
    request.deadline = GetTickCount64() + 800;
    TraceReceipt(request, L"pending");
    if (RegisterReceipt(request)) return true;
    if (intent.serial == g_intentSerial.load()) ReportActivationFailure(request);
    return false;
}
}  // namespace

bool Launcher::ActivateWindow(HWND hwnd, HMONITOR targetMonitor, bool forceMaximize) {
    // A hidden child is never an activation target. Reject it before sampling
    // foreground/input state or superseding an unrelated legitimate intent.
    if (!hwnd || !IsWindowVisible(hwnd)) return false;
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // The suite checks only null/hidden-window refusal above. Even on a
    // regression, fail the fixture instead of reaching any real activation.
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    const auto expected = CurrentWindowKey(hwnd);
    if (!expected) return false;
    return ActivateTarget(expected, BeginIntent(), targetMonitor, forceMaximize);
#endif
}

bool Launcher::ActivateIfCurrent(WindowKey target, const Intent& intent, HMONITOR monitor) {
    if (!Same(target, CurrentWindowKey(Handle(target))) || !IntentCurrent(intent, Handle(target))) return false;
    return ActivateTarget(target, intent, monitor, false, true);
}

bool Launcher::ActivateTrayIfCurrent(WindowKey target, const Intent& intent, HMONITOR monitor) {
    if (!Same(target, CurrentWindowKey(Handle(target))) || !TrayIntentCurrent(intent, Handle(target))) return false;
    return ActivateTarget(target, intent, monitor, false, false, true);
}

bool Launcher::PollActivationReceipt(bool finalize) {
    ActivationReceipt r;
    {
        std::lock_guard lock(g_receiptMutex);
        r = g_receipt;
        g_receipt = {};
    }
    if (!r.requested) return false;
    HWND hwnd = Handle(r.requested);
    const HWND target = Handle(r.target);
    const bool valid = SameTarget(r);
    const HWND fg = GetForegroundWindow();
    const bool focused = activation_policy::OwnsFocus(r.target, CurrentWindowKey(fg), RootOwner(fg));
    const bool hidden = !valid || IsConcealed(hwnd) || IsConcealed(target);
    const auto now = GetTickCount64();
    const bool deadline = finalize || now >= r.deadline;
    const auto state = activation_policy::Observe(
        r.intent.serial == g_intentSerial.load() &&
            (focused || Same(r.intent.foreground, CurrentWindowKey(fg)) || CurrentInput(r.intent)),
        valid, hidden, focused, deadline);
    switch (state) {
        case activation_policy::Receipt::Confirmed:
            TraceReceipt(r, L"confirmed-late");
            return false;
        case activation_policy::Receipt::Superseded:
            TraceReceipt(r, L"superseded");
            return false;
        case activation_policy::Receipt::Failed:
            ReportActivationFailure(r);
            return false;
        case activation_policy::Receipt::Waiting: break;
    }

    if (r.awaitRestore && !hidden &&
        (r.strictRestore ? IntentCurrent(r.intent, target) : TrayIntentCurrent(r.intent, target)) &&
        SameTarget(r)) {
        // One restore transition, not a time-based focus loop. If another
        // window took the foreground, never pull it back.
        r.awaitRestore = false;
        SetForegroundWindow(target);
    } else if (r.uwpFallback && hidden && r.deadline - now < 400 &&
               IntentCurrent(r.intent, target) && SameTarget(r)) {
        // Property store and COM activation can block. Never wait on them here.
        r.uwpFallback = false;
        auto* copy = new (std::nothrow) ActivationReceipt(r);
        if (copy && !TrySubmitThreadpoolCallback(ResumeUwpFrame, copy, nullptr)) delete copy;
    }
    std::lock_guard lock(g_receiptMutex);
    if (r.intent.serial == g_intentSerial.load() && !g_receipt.requested) g_receipt = r;
    return static_cast<bool>(g_receipt.requested);
}

bool Launcher::IsWindowFullscreenOnMonitor(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcsncmp(cls, L"MacDock", 7) == 0) {
        return false;
    }
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) return false;

    RECT wr{};
    if (!SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
        if (!GetWindowRect(hwnd, &wr)) return false;
    }
    const bool coversMon =
        (wr.left <= mi.rcMonitor.left + 2 && wr.top <= mi.rcMonitor.top + 2 &&
         wr.right >= mi.rcMonitor.right - 2 && wr.bottom >= mi.rcMonitor.bottom - 2);
    if (!coversMon) return false;
    // 需求 4 防线：Electron (VS Code/ChatGPT) 与 WPS 等采用 WM_NCCALCSIZE 自绘标题栏的常规最大化窗口，
    // 隐藏任务栏时客户区贴满全屏，绝不可误判为 F11 全屏而在点击 Dock 时误发 VK_F11！
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const bool hasNormalFrame = ((style & WS_CAPTION) == WS_CAPTION) ||
                                ((style & WS_THICKFRAME) != 0);
    if (IsZoomed(hwnd)) {
        const bool isBrowser = (wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
                                wcscmp(cls, L"MozillaWindowClass") == 0);
        RECT rawWinRc = wr;
        GetWindowRect(hwnd, &rawWinRc);
        if (workarea_logic::IsMaximizedWindowActuallyFullscreen(
                true, isBrowser, style, wr, rawWinRc, mi.rcMonitor, mi.rcWork)) {
            return true;
        }
        if (hasNormalFrame) return false;
    }

    RECT cliRc{};
    if (GetClientRect(hwnd, &cliRc) && cliRc.right > 0 && cliRc.bottom > 0) {
        POINT tl{0, 0}, br{cliRc.right, cliRc.bottom};
        if (ClientToScreen(hwnd, &tl) && ClientToScreen(hwnd, &br)) {
            if (tl.x <= mi.rcMonitor.left + 2 && tl.y <= mi.rcMonitor.top + 2 &&
                br.x >= mi.rcMonitor.right - 2 && br.y >= mi.rcMonitor.bottom - 2) {
                return true;
            }
        }
    }
    return (style & WS_CAPTION) == 0;
}

bool Launcher::ExitWindowFullscreen(HWND hwnd) {
    const auto expected = CurrentWindowKey(hwnd);
    if (!expected || IsHungAppWindow(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    // 浏览器（Chrome / Edge / Firefox / Electron）F11 全屏：先确保聚焦再发送 F11 优雅退出全屏
    const bool isBrowserF11 =
        (wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"MozillaWindowClass") == 0);
    if (!CanCollapseWindow(hwnd) || IsElevatedWindow(hwnd) || !IsWindowFullscreenOnMonitor(hwnd))
        return false;
    if (isBrowserF11) {
        INPUT keys[2]{};
        keys[0].type = INPUT_KEYBOARD;
        keys[0].ki.wVk = VK_F11;
        keys[1].type = INPUT_KEYBOARD;
        keys[1].ki.wVk = VK_F11;
        keys[1].ki.dwFlags = KEYEVENTF_KEYUP;
        if (!Same(expected, CurrentWindowKey(hwnd)) || GetForegroundWindow() != hwnd) return false;
        return SendInput(2, keys, sizeof(INPUT)) == 2;
    }
    // 其余全屏应用（播放器、无边框全屏、远程桌面等）：直接最小化退出全屏遮挡
    return Same(expected, CurrentWindowKey(hwnd)) && GetForegroundWindow() == hwnd &&
           ShowWindowAsync(hwnd, SW_MINIMIZE) != FALSE;
}

bool Launcher::IsElevatedWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    static const DWORD s_selfIl = QueryTokenIntegrityLevel(GetCurrentProcess());
    static const bool s_selfElevated = []() -> bool {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || !tok) return false;
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        const bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len) != FALSE;
        CloseHandle(tok);
        return ok && elev.TokenIsElevated != 0;
    }();
    if (s_selfElevated && s_selfIl >= SECURITY_MANDATORY_HIGH_RID) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return false;  // TB-11: ERROR_ACCESS_DENIED 也可能是受 DACL/反作弊保护的普通中完整性进程，不可盲判管理员
    }
    const DWORD targetIl = QueryTokenIntegrityLevel(proc);
    if (s_selfIl > 0 && targetIl > s_selfIl) {
        CloseHandle(proc);
        return true;
    }
    HANDLE tok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(proc, TOKEN_QUERY, &tok) && tok) {
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len) && elev.TokenIsElevated != 0) {
            elevated = true;
        }
        CloseHandle(tok);
    }
    CloseHandle(proc);
    return elevated;
}

bool Launcher::MinimizeWindow(HWND hwnd) {
    const auto expected = CurrentWindowKey(hwnd);
    if (!expected || IsHungAppWindow(hwnd)) return false;
    if (IsElevatedWindow(hwnd)) return false;

    // 关键安全防线（修复图1最小化后电源/右键菜单/桌面无法点击 Bug）：
    // 严禁最小化 Windows 桌面宿主 (Progman / WorkerW / Shell_TrayWnd) 或 MacDock 自身的基础交互窗口
    // （仅允许偏好设置窗口 MacDockSettingsWindow 被最小化）！
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0 ||
        wcscmp(cls, L"#32768") == 0) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) {
        if (wcscmp(cls, L"MacDockSettingsWindow") != 0) {
            return false;
        }
        return Same(expected, CurrentWindowKey(hwnd)) && ShowWindow(hwnd, SW_MINIMIZE) != FALSE;
    }

    // 禁止同时发送 WM_SYSCOMMAND(SC_MINIMIZE) 与 ShowWindowAsync(SW_MINIMIZE) 造成自绘窗口双重最小化重入：
    // 若窗口带系统菜单/最小化框，走标准异步 SC_MINIMIZE 让 Qt/CEF 自绘阴影同步收起；否则回退 ShowWindowAsync。
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (!Same(expected, CurrentWindowKey(hwnd))) return false;
    if ((style & (WS_MINIMIZEBOX | WS_SYSMENU)) != 0) {
        return PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0) != FALSE;
    }
    return ShowWindowAsync(hwnd, SW_MINIMIZE) != FALSE;
}

HWND Launcher::ActivateOrToggleApp(const std::vector<HWND>& hwnds) {
    std::vector<HWND> valid;
    for (HWND h : hwnds) {
        if (h && IsWindow(h) && IsWindowVisible(h)) valid.push_back(h);
    }
    if (valid.empty()) return nullptr;
    if (valid.size() > 1) {
        std::sort(valid.begin(), valid.end(), [](HWND a, HWND b) {
            return reinterpret_cast<uintptr_t>(a) < reinterpret_cast<uintptr_t>(b);
        });
    }

    const HWND fg = GetForegroundWindow();
    size_t fgIndex = valid.size();
    for (size_t i = 0; i < valid.size(); ++i) {
        if (valid[i] == fg) {
            fgIndex = i;
            break;
        }
    }

    if (fgIndex < valid.size()) {
        if (valid.size() == 1) {
            MinimizeWindow(valid[0]);
            return valid[0];
        }
        ActivateWindow(valid[(fgIndex + 1) % valid.size()]);
        return nullptr;
    }

    for (HWND h : valid) {
        if (!IsIconic(h)) {
            ActivateWindow(h);
            return nullptr;
        }
    }
    ActivateWindow(valid[0]);
    return nullptr;
}

namespace {
std::mutex g_snapRestoreMutex;
struct SavedSnap {
    WindowKey key;
    WINDOWPLACEMENT placement;
    uint64_t order;
};
std::unordered_map<HWND, SavedSnap> g_savedSnapPlacements;
uint64_t g_snapSaveOrder = 0;

bool CurrentSnap(WindowKey key, const Intent& intent) {
    const auto hwnd = Handle(key);
    return Launcher::IntentCurrent(intent, hwnd) && Same(key, Launcher::CurrentWindowKey(hwnd));
}

bool CanSnap(WindowKey key) {
    if (!key) return false;
    const HWND hwnd = Handle(key);
    if (IsHungAppWindow(hwnd) || Launcher::IsElevatedWindow(hwnd)) return false;
    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) || wcscmp(cls, L"Progman") == 0 ||
        wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0 ||
        wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 || wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
        wcscmp(cls, L"#32768") == 0 || wcsncmp(cls, L"MacDock", 7) == 0) return false;
    return Same(key, Launcher::CurrentWindowKey(hwnd));
}

// Never hold the cache lock across a window call or invalidate all recent
// placements when one new window exceeds the bound.
void RememberSnap(WindowKey key, WINDOWPLACEMENT saved) {
    const HWND hwnd = Handle(key);
    if (!Same(key, Launcher::CurrentWindowKey(hwnd))) return;
    std::lock_guard lock(g_snapRestoreMutex);
    if (const auto it = g_savedSnapPlacements.find(hwnd); it != g_savedSnapPlacements.end()) {
        if (Same(it->second.key, key)) {
            it->second.order = ++g_snapSaveOrder;
            return;
        }
        g_savedSnapPlacements.erase(it);
    }
    if (g_savedSnapPlacements.size() >= 128) {
        const auto first = std::min_element(g_savedSnapPlacements.begin(), g_savedSnapPlacements.end(),
            [](const auto& a, const auto& b) { return a.second.order < b.second.order; });
        g_savedSnapPlacements.erase(first);
    }
    g_savedSnapPlacements.emplace(hwnd, SavedSnap{key, saved, ++g_snapSaveOrder});
}

void ActivateAfterSnap(WindowKey key, const Intent& intent) {
    if (!CurrentSnap(key, intent)) return;
    const HWND hwnd = Handle(key);
    if (!IsIconic(hwnd) && IsWindowVisible(hwnd)) {
        Launcher::ActivateIfCurrent(key, intent);
        return;
    }
    // The queued placement already restores the window. Do not enqueue a
    // second restore with its previous geometry; observe the existing one.
    ActivationReceipt receipt{intent, key, key};
    receipt.awaitRestore = true;
    receipt.deadline = GetTickCount64() + 800;
    if (!RegisterReceipt(receipt)) ReportActivationFailure(receipt);
}


void ComputeDwmFramePadding(HWND hwnd, int& padL, int& padT, int& padR, int& padB) {
    padL = padT = padR = padB = 0;
    RECT wr{}, ext{};
    if (GetWindowRect(hwnd, &wr) &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext)))) {
        padL = std::clamp<int>(ext.left - wr.left, 0, 24);
        padT = std::clamp<int>(ext.top - wr.top, 0, 24);
        padR = std::clamp<int>(wr.right - ext.right, 0, 24);
        padB = std::clamp<int>(wr.bottom - ext.bottom, 0, 24);
    }
}

bool ApplySnappedRect(WindowKey key, const Intent& intent, const RECT& visualTarget, const MONITORINFO& mi,
                      const WINDOWPLACEMENT& saved) {
    const HWND hwnd = Handle(key);
    const bool iconic = IsIconic(hwnd) != FALSE;
    const bool restore = iconic || IsZoomed(hwnd);
    int padL = 0, padT = 0, padR = 0, padB = 0;
    // A minimized window's rectangle may be at -32000 while DWM still
    // exposes a visible rectangle from a previous monitor.
    if (!iconic) ComputeDwmFramePadding(hwnd, padL, padT, padR, padB);
    const int x = visualTarget.left - padL;
    const int y = visualTarget.top - padT;
    const int w = visualTarget.right - visualTarget.left + padL + padR;
    const int h = visualTarget.bottom - visualTarget.top + padT + padB;
    if (w < 1 || h < 1) return false;
    if (restore) {
        const bool tool = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
        const int dx = tool ? 0 : mi.rcWork.left - mi.rcMonitor.left;
        const int dy = tool ? 0 : mi.rcWork.top - mi.rcMonitor.top;
        auto next = saved;
        next.length = sizeof(next);
        next.flags = WPF_ASYNCWINDOWPLACEMENT;
        next.showCmd = SW_SHOWNOACTIVATE;
        next.rcNormalPosition = RECT{x - dx, y - dy, x + w - dx, y + h - dy};
        return CurrentSnap(key, intent) && SetWindowPlacement(hwnd, &next) != FALSE;
    }
    return CurrentSnap(key, intent) &&
           SetWindowPos(hwnd, HWND_TOP, x, y, w, h,
                        SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS) != FALSE;
}
}  // namespace

void Launcher::TileWindow(HWND hwnd, int mode) {
    const auto key = CurrentWindowKey(hwnd);
    if (mode < 0 || mode > 10 || !key) return;
    const auto intent = BeginIntent();
    if (!CanSnap(key) || !CurrentSnap(key, intent)) return;
    if (mode == 10) {
        SavedSnap saved{};
        {
            std::lock_guard lock(g_snapRestoreMutex);
            const auto it = g_savedSnapPlacements.find(hwnd);
            if (it != g_savedSnapPlacements.end()) {
                if (!Same(key, it->second.key)) {
                    g_savedSnapPlacements.erase(it);
                    return;
                }
                saved = it->second;
            }
        }
        if (saved.key) {
            auto next = saved.placement;
            next.length = sizeof(next);
            next.flags = WPF_ASYNCWINDOWPLACEMENT;
            if (!CurrentSnap(key, intent) || !SetWindowPlacement(hwnd, &next)) return;
            {
                std::lock_guard lock(g_snapRestoreMutex);
                const auto it = g_savedSnapPlacements.find(hwnd);
                if (it != g_savedSnapPlacements.end() && it->second.order == saved.order)
                    g_savedSnapPlacements.erase(it);
            }
            ActivateAfterSnap(key, intent);
            return;
        }
        mode = 0;
    }

    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
    const RECT wa = mi.rcWork;
    const int waW = wa.right - wa.left;
    const int waH = wa.bottom - wa.top;
    if (waW < 240 || waH < 180) return;
    WINDOWPLACEMENT saved{sizeof(saved)};
    if (!GetWindowPlacement(hwnd, &saved)) return;
    // Match a normal restore of an iconic window without blocking to show it.
    if (IsIconic(hwnd)) {
        saved.showCmd = (saved.flags & WPF_RESTORETOMAXIMIZED) ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE;
    }

    if (mode == 3) {
        if (CurrentSnap(key, intent) && ShowWindowAsync(hwnd, SW_SHOWMAXIMIZED)) {
            RememberSnap(key, saved);
            ActivateAfterSnap(key, intent);
        }
        return;
    }

    RECT target = wa;
    if (mode == 0) {
        RECT rc = saved.rcNormalPosition;
        if (!IsIconic(hwnd) && !IsZoomed(hwnd) && !GetWindowRect(hwnd, &rc)) return;
        int w = std::min(static_cast<int>(rc.right - rc.left), static_cast<int>(waW * 0.78));
        int h = std::min(static_cast<int>(rc.bottom - rc.top), static_cast<int>(waH * 0.80));
        w = std::min(waW, std::max(w, 480));
        h = std::min(waH, std::max(h, 340));
        target.left = wa.left + (waW - w) / 2;
        target.top = wa.top + (waH - h) / 2;
        target.right = target.left + w;
        target.bottom = target.top + h;
    } else if (mode == 1) {
        target = {wa.left, wa.top, wa.left + waW / 2, wa.bottom};
    } else if (mode == 2) {
        target = {wa.left + waW / 2, wa.top, wa.right, wa.bottom};
    } else if (mode == 4) {
        target = {wa.left, wa.top, wa.right, wa.top + waH / 2};
    } else if (mode == 5) {
        target = {wa.left, wa.top + waH / 2, wa.right, wa.bottom};
    } else if (mode == 6) {
        target = {wa.left, wa.top, wa.left + waW / 2, wa.top + waH / 2};
    } else if (mode == 7) {
        target = {wa.left + waW / 2, wa.top, wa.right, wa.top + waH / 2};
    } else if (mode == 8) {
        target = {wa.left, wa.top + waH / 2, wa.left + waW / 2, wa.bottom};
    } else if (mode == 9) {
        target = {wa.left + waW / 2, wa.top + waH / 2, wa.right, wa.bottom};
    }
    if (ApplySnappedRect(key, intent, target, mi, saved)) {
        RememberSnap(key, saved);
        ActivateAfterSnap(key, intent);
    }
}

void Launcher::SnapPairSideBySide(HWND leftHwnd, HWND rightHwnd, HMONITOR monitor) {
    const auto left = CurrentWindowKey(leftHwnd);
    const auto right = CurrentWindowKey(rightHwnd);
    if ((!left && !right) || Same(left, right)) return;
    const auto intent = BeginIntent();
    if ((leftHwnd && (!CanSnap(left) || !CurrentSnap(left, intent))) ||
        (rightHwnd && (!CanSnap(right) || !CurrentSnap(right, intent)))) return;
    HMONITOR mon = monitor;
    if (!mon && leftHwnd && IsWindow(leftHwnd)) mon = MonitorFromWindow(leftHwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon && rightHwnd && IsWindow(rightHwnd)) mon = MonitorFromWindow(rightHwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);

    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) return;
    const RECT wa = mi.rcWork;
    const int halfW = (wa.right - wa.left) / 2;
    const RECT leftRc{wa.left, wa.top, wa.left + halfW, wa.bottom};
    const RECT rightRc{wa.left + halfW, wa.top, wa.right, wa.bottom};

    if (halfW < 120 || wa.bottom - wa.top < 180) return;
    const auto snapOne = [&](WindowKey key, const RECT& dst) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        return CurrentSnap(key, intent) && GetWindowPlacement(Handle(key), &wp) &&
               ApplySnappedRect(key, intent, dst, mi, wp);
    };
    if (left && !snapOne(left, leftRc)) return;
    if (right && !snapOne(right, rightRc)) return;
    if (left && CurrentSnap(left, intent)) {
        SetWindowPos(leftHwnd, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
    ActivateAfterSnap(right ? right : left, intent);
}

void Launcher::SendWinKeyCombo(WORD vk) {
    INPUT inputs[4]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_LWIN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = vk;
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_LWIN;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, inputs, sizeof(INPUT));
}

void Launcher::OpenQuickSettings() { SendWinKeyCombo('A'); }

void Launcher::OpenWifiFlyout() {
    if (!Launch(L"ms-availablenetworks:")) Launch(L"ms-settings:network-wifi");
}

void Launcher::OpenBluetoothSettings() { Launch(L"ms-settings:bluetooth"); }

void Launcher::FocusSystemTray() { SendWinKeyCombo('B'); }

std::wstring Launcher::ResolveShortcutTarget(const std::wstring& target) {
    std::wstring expanded = Str::ExpandEnv(target);
    if (expanded.size() > 4 &&
        _wcsicmp(expanded.c_str() + expanded.size() - 4, L".lnk") == 0 &&
        GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
        winrt::com_ptr<IShellLinkW> sl;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(sl.put()))) &&
            sl) {
            winrt::com_ptr<IPersistFile> pf;
            if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(pf.put()))) && pf &&
                SUCCEEDED(pf->Load(expanded.c_str(), STGM_READ))) {
                wchar_t realBuf[MAX_PATH * 2]{};
                if (SUCCEEDED(sl->GetPath(realBuf, ARRAYSIZE(realBuf), nullptr, SLGP_RAWPATH)) &&
                    realBuf[0]) {
                    const std::wstring realExp = Str::ExpandEnv(realBuf);
                    if (GetFileAttributesW(realExp.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        return realExp;
                    }
                }
            }
        }
    }
    return expanded;
}

bool Launcher::OpenFileLocation(const std::wstring& target) {
    // 1. 若是 shell:AppsFolder\<ExeOrPath>（Win32 注册在 AppsFolder 中的传统应用），尝试解析其可执行文件
    std::wstring candidate = Str::ExpandEnv(target);
    if (_wcsnicmp(candidate.c_str(), L"shell:AppsFolder\\", 17) == 0) {
        const std::wstring aumid = candidate.substr(17);
        // 部分 Win32 应用在 AppsFolder 的 AUMID 直接就是完整路径或带已知目录 GUID
        if (aumid.size() > 3 && aumid[1] == L':' &&
            GetFileAttributesW(aumid.c_str()) != INVALID_FILE_ATTRIBUTES) {
            candidate = aumid;
        } else if (!aumid.empty() && aumid.front() == L'{') {
            const size_t close = aumid.find(L'}');
            if (close != std::wstring::npos) {
                GUID kfid{};
                if (SUCCEEDED(CLSIDFromString(aumid.substr(0, close + 1).c_str(), &kfid))) {
                    const std::wstring base = Str::KnownFolder(kfid);
                    if (!base.empty()) {
                        const std::wstring joined = base + aumid.substr(close + 1);
                        if (GetFileAttributesW(joined.c_str()) != INVALID_FILE_ATTRIBUTES) {
                            candidate = joined;
                        }
                    }
                }
            }
        }
    }

    std::wstring path = ResolveShortcutTarget(candidate);
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto resolved = AppResolver::ResolveConfigTarget(target);
        path = ResolveShortcutTarget(resolved.targetPath);
    }

    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // 若是 UWP 商店应用，打开系统应用目录供查看
        if (_wcsnicmp(candidate.c_str(), L"shell:AppsFolder\\", 17) == 0) {
            return Launch(L"explorer.exe", L"shell:AppsFolder");
        }
        return false;
    }

    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) {
        const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
        if (SUCCEEDED(hr)) return true;
    }
    return Launch(L"explorer.exe", L"/select,\"" + path + L"\"");
}

bool Launcher::UninstallApp(const std::wstring& appName, const std::wstring& target, HWND ownerHwnd) {
    const std::wstring resolvedPath = ResolveShortcutTarget(target);
    const std::wstring uninstCmd = SearchUninstallRegistry(appName, resolvedPath);

    if (!uninstCmd.empty()) {
        const std::wstring prompt =
            L"确定要打开「" + appName + L"」的卸载向导吗？\n\n卸载命令：\n" + uninstCmd;
        if (MessageBoxW(ownerHwnd, prompt.c_str(), L"卸载应用", MB_YESNO | MB_ICONQUESTION) != IDYES) {
            return false;
        }
        std::wstring exe, args;
        SplitCommandLine(uninstCmd, exe, args);
        if (!exe.empty() && Launch(exe, args)) {
            return true;
        }
    }

    // UWP / Microsoft Store 应用或绿色版软件：打开系统「已安装的应用」页直接管理卸载
    const std::wstring msg =
        L"正在为您打开 Windows「已安装的应用」设置页，可在列表中搜索「" + appName + L"」完成卸载。";
    MessageBoxW(ownerHwnd, msg.c_str(), L"卸载应用", MB_OK | MB_ICONINFORMATION);
    if (!Launch(L"ms-settings:appsfeatures")) {
        return Launch(L"appwiz.cpl");
    }
    return true;
}

namespace {
bool RequestWindowClose(WindowKey original, bool fromTray) {
    using namespace Launcher;
    const HWND hwnd = Handle(original);
    if (!Same(original, CurrentWindowKey(hwnd)) || IsHungAppWindow(hwnd) ||
        (fromTray && IsElevatedWindow(hwnd))) return false;
    wchar_t cls[96]{};
    if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) ||
        wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"SHELLDLL_DefView") == 0 || wcscmp(cls, L"SysListView32") == 0 ||
        wcscmp(cls, L"#32768") == 0 ||
        (original.pid == GetCurrentProcessId() && wcscmp(cls, L"MacDockSettingsWindow") != 0))
        return false;

    // A modal dialog is a decision for the person, never a replacement close target.
    if (!IsWindowEnabled(hwnd)) {
        if (fromTray) return false;
        HWND popup = GetLastActivePopup(hwnd);
        if (popup && popup != hwnd && IsWindowVisible(popup) && IsWindowEnabled(popup) &&
            activation_policy::OwnsFocus(original, CurrentWindowKey(popup), RootOwner(popup)) &&
            Same(original, CurrentWindowKey(hwnd))) {
            ActivateWindow(popup);
        }
        return false;
    }
    if (HWND owner = GetWindow(hwnd, GW_OWNER); owner && !IsWindowEnabled(owner)) return false;
    const bool sysClose = (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_SYSMENU) != 0 ||
                          wcscmp(cls, L"ApplicationFrameWindow") == 0;
    if (!IsWindowEnabled(hwnd) || !Same(original, CurrentWindowKey(hwnd))) return false;
    // WM_CLOSE is for windows without a system menu, not a second attempt
    // after SC_CLOSE was declined (e.g. UIPI or an exhausted message queue).
    return sysClose ? PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0) != FALSE
                    : PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
}
}  // namespace

bool Launcher::CloseWindowGracefully(HWND hwnd) {
    return RequestWindowClose(CurrentWindowKey(hwnd), false);
}

bool Launcher::CloseIfCurrent(WindowKey selected) {
    return RequestWindowClose(selected, true);
}

void Launcher::CloseWindowsGracefully(const std::vector<HWND>& hwnds) {
    std::unordered_set<HWND> seen;
    bool refused = false;
    for (HWND h : hwnds) {
        if (seen.insert(h).second && !CloseWindowGracefully(h)) refused = true;
    }
    if (refused) ReportExitUnverified();
}

void Launcher::ForceQuitFromMenu(const std::vector<activation_close::Target>& targets) {
    // Preserve the separate, explicit command. Never act on a PID/name alone, an
    // inferred process tree, a shared shell host, or an inaccessible application.
    bool refused = targets.empty();
    std::unordered_set<DWORD> handled;
    for (const auto& target : targets) {
        const HWND hwnd = Handle(target.window);
        if (handled.contains(target.window.pid)) continue;
        const DWORD pid = target.window.pid;
        if (pid <= 4 || pid == GetCurrentProcessId() ||
            !Same(target.window, CurrentWindowKey(hwnd)) || IsElevatedWindow(hwnd)) {
            refused = true;
            continue;
        }
        winrt::handle observed{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
        wchar_t image[2048]{}, cls[96]{};
        DWORD count = ARRAYSIZE(image);
        if (!observed || !GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) ||
            !QueryFullProcessImageNameW(observed.get(), 0, image, &count) || !count ||
            WaitForSingleObject(observed.get(), 0) != WAIT_TIMEOUT) {
            refused = true;
            continue;
        }
        const auto action = activation_close::Decide(target, CurrentWindowKey(hwnd),
            std::wstring(image, count), cls, GetCurrentProcessId(), IsElevatedWindow(hwnd));
        if (action == activation_close::Action::CloseWindowOnly) {
            if (!CloseWindowGracefully(hwnd)) refused = true;
            continue;
        }
        if (action != activation_close::Action::ExplicitForce) {
            refused = true;
            continue;
        }
        // Keep the validated process handle alive until the explicit operation finishes.
        winrt::handle process{OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)};
        if (!process || !Same(target.window, CurrentWindowKey(hwnd)) ||
            WaitForSingleObject(observed.get(), 0) != WAIT_TIMEOUT || !TerminateProcess(process.get(), 1)) {
            refused = true;
            continue;
        }
        handled.insert(pid);
    }
    if (refused) ReportExitUnverified();
}

void Launcher::EmptyRecycleBin(HWND ownerHwnd) {
    SHEmptyRecycleBinW(ownerHwnd, nullptr, 0);
}

bool Launcher::MoveFilesToRecycleBin(const std::vector<std::wstring>& paths, HWND ownerHwnd) {
    if (paths.empty()) return false;
    const auto incomplete = []() {
        ReportLaunchFailure(kRecycleIncomplete);
        return false;
    };
    winrt::com_ptr<IFileOperation> fileOp;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(fileOp.put()))) ||
        !fileOp) return incomplete();
    if (ownerHwnd && FAILED(fileOp->SetOwnerWindow(ownerHwnd))) return incomplete();
    // Let the shell ask about exceptional or permanent deletion. Never submit a
    // partially prepared batch when one of the original items could not be queued.
    if (FAILED(fileOp->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE))) return incomplete();
    for (const auto& p : paths) {
        winrt::com_ptr<IShellItem> item;
        if (p.empty() || FAILED(SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(item.put()))) ||
            !item || fileOp->DeleteItem(item.get(), nullptr) != S_OK) return incomplete();
    }
    const HRESULT result = fileOp->PerformOperations();
    BOOL aborted = TRUE;
    const HRESULT state = fileOp->GetAnyOperationsAborted(&aborted);
    if (result != S_OK || state != S_OK || aborted) return incomplete();
    return true;
}
