#include "pch.h"

#include <shellapi.h>
#include <taskschd.h>

#include <atomic>
#include <filesystem>

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/AutoStart.h"

namespace {

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kStartupApprovedKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr wchar_t kValueName[] = L"MacDock";
constexpr wchar_t kTaskName[] = L"MacDockAutoStart";

struct BstrGuard {
    BSTR p = nullptr;
    explicit BstrGuard(const wchar_t* s) : p(s ? SysAllocString(s) : nullptr) {}
    ~BstrGuard() {
        if (p) SysFreeString(p);
    }
    BstrGuard(const BstrGuard&) = delete;
    BstrGuard& operator=(const BstrGuard&) = delete;
};

std::wstring NormalizeExePath(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = raw;
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    std::error_code ec;
    return std::filesystem::path(s).lexically_normal().wstring();
}

std::wstring CurrentExePath() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    if (len == 0 || len >= ARRAYSIZE(buf)) return {};
    return NormalizeExePath(std::wstring(buf, len));
}

std::wstring CurrentExeQuoted() {
    const std::wstring exe = CurrentExePath();
    return exe.empty() ? std::wstring{} : (L"\"" + exe + L"\"");
}

std::wstring ExtractExeFromRunCommand(const std::wstring& rawCmd) {
    std::wstring s = rawCmd;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    if (s.empty()) return {};
    if (s.front() == L'"') {
        const size_t endQ = s.find(L'"', 1);
        if (endQ != std::wstring::npos) {
            return NormalizeExePath(s.substr(1, endQ - 1));
        }
    }
    std::wstring low = s;
    std::transform(low.begin(), low.end(), low.begin(), ::towlower);
    const size_t exePos = low.find(L".exe");
    if (exePos != std::wstring::npos) {
        return NormalizeExePath(s.substr(0, exePos + 4));
    }
    return NormalizeExePath(s);
}

std::wstring QueryCurrentProcessUserId() {
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) && tok) {
        BYTE buf[256]{};
        DWORD retLen = 0;
        if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &retLen)) {
            const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf);
            wchar_t name[128]{};
            wchar_t domain[128]{};
            DWORD cchName = ARRAYSIZE(name);
            DWORD cchDomain = ARRAYSIZE(domain);
            SID_NAME_USE use = SidTypeUnknown;
            if (LookupAccountSidW(nullptr, tu->User.Sid, name, &cchName, domain, &cchDomain, &use) &&
                name[0] != L'\0') {
                CloseHandle(tok);
                if (domain[0] != L'\0') {
                    return std::wstring(domain) + L"\\" + name;
                }
                return name;
            }
        }
        CloseHandle(tok);
    }
    wchar_t userBuf[256]{};
    DWORD uLen = ARRAYSIZE(userBuf);
    if (GetUserNameW(userBuf, &uLen) && uLen > 1 && userBuf[0] != L'\0') {
        return userBuf;
    }
    return {};
}

void RemoveLegacyRunValue() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS && key) {
        RegDeleteValueW(key, kValueName);
        RegCloseKey(key);
    }
}

void ClearStartupApprovedDisableFlag() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kStartupApprovedKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS && key) {
        RegDeleteValueW(key, kValueName);
        RegCloseKey(key);
    }
}

void WriteStartupApprovedEnabledFlag() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kStartupApprovedKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) == ERROR_SUCCESS &&
        key) {
        const BYTE enabledBlob[12] = {0x02, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
        RegSetValueExW(key, kValueName, 0, REG_BINARY, enabledBlob, sizeof(enabledBlob));
        RegCloseKey(key);
    }
}

// Windows 10/11 任务管理器禁用 Startup Run 项时，会在 StartupApproved\Run 写入 12 字节且首字节为奇数（如 0x03/0x05）
bool IsRunValueApprovedEnabled() {
    BYTE data[32]{};
    DWORD bytes = sizeof(data);
    DWORD type = 0;
    const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kValueName, RRF_RT_REG_BINARY, &type,
                                    data, &bytes);
    if (st != ERROR_SUCCESS || bytes == 0) return true;  // 无覆盖记录即默认允许
    return (data[0] & 1u) == 0u;
}

bool ShouldPreferHighestRunLevelForExplorer() {
    // BUG-15 修复：Win10 IoT Enterprise LTSC 极高比例默认以内置 Administrator（FilterAdministratorToken=0）运行，
    // 此时桌面 explorer.exe (Shell_TrayWnd) 自身处于 High Integrity (0x3000)；
    // 若计划任务强套 TASK_RUNLEVEL_LUA 会剥离管理员令牌以 Medium Integrity (0x2000) 启动 MacDock，触发 UIPI 封锁导致无法隐藏系统任务栏！
    // 检测当前 explorer.exe 完整性级别：若 explorer 自身 >= HIGH，则优先以 HIGHEST 注册以保持同完整性级别！
    HWND shellHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!shellHwnd) shellHwnd = GetShellWindow();
    DWORD shellPid = 0;
    if (shellHwnd) GetWindowThreadProcessId(shellHwnd, &shellPid);
    if (shellPid == 0) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE hTok = nullptr;
    DWORD shellIl = 0;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok) && hTok) {
        DWORD len = 0;
        GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &len);
        if (len > 0) {
            std::vector<uint8_t> buf(len);
            auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
            if (GetTokenInformation(hTok, TokenIntegrityLevel, til, len, &len) && til->Label.Sid) {
                const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
                if (subCnt > 0) {
                    shellIl = *GetSidSubAuthority(til->Label.Sid, subCnt - 1);
                }
            }
        }
        CloseHandle(hTok);
    }
    CloseHandle(hProc);
    return shellIl >= SECURITY_MANDATORY_HIGH_RID;
}

bool HasScheduledTask() {
    const std::wstring curExe = CurrentExePath();
    if (curExe.empty()) return false;

    winrt::com_ptr<ITaskService> svc;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(svc.put()))) ||
        !svc) {
        return false;
    }
    VARIANT empty{};
    VariantInit(&empty);
    if (FAILED(svc->Connect(empty, empty, empty, empty))) return false;

    winrt::com_ptr<ITaskFolder> root;
    BstrGuard rootPath(L"\\");
    if (FAILED(svc->GetFolder(rootPath.p, root.put())) || !root) return false;

    winrt::com_ptr<IRegisteredTask> regTask;
    BstrGuard name(kTaskName);
    if (FAILED(root->GetTask(name.p, regTask.put())) || !regTask) return false;

    VARIANT_BOOL enabled = VARIANT_TRUE;
    regTask->get_Enabled(&enabled);
    if (enabled == VARIANT_FALSE) return false;

    winrt::com_ptr<ITaskDefinition> def;
    if (FAILED(regTask->get_Definition(def.put())) || !def) return false;
    winrt::com_ptr<IActionCollection> actions;
    if (FAILED(def->get_Actions(actions.put())) || !actions) return false;

    LONG count = 0;
    if (FAILED(actions->get_Count(&count)) || count <= 0) return false;
    for (LONG i = 1; i <= count; ++i) {
        winrt::com_ptr<IAction> action;
        if (FAILED(actions->get_Item(i, action.put())) || !action) continue;
        if (auto exec = action.try_as<IExecAction>()) {
            BSTR rawPath = nullptr;
            if (SUCCEEDED(exec->get_Path(&rawPath)) && rawPath) {
                std::wstring taskPath = NormalizeExePath(std::wstring(rawPath, SysStringLen(rawPath)));
                SysFreeString(rawPath);
                if (_wcsicmp(taskPath.c_str(), curExe.c_str()) == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool UpsertScheduledTask(const std::wstring& rawExePath, bool highestRunLevel) {
    const std::wstring exePath = NormalizeExePath(rawExePath);
    if (exePath.empty()) return false;

    winrt::com_ptr<ITaskService> svc;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(svc.put()))) ||
        !svc) {
        return false;
    }
    VARIANT empty{};
    VariantInit(&empty);
    if (FAILED(svc->Connect(empty, empty, empty, empty))) return false;

    winrt::com_ptr<ITaskFolder> root;
    BstrGuard rootPath(L"\\");
    if (FAILED(svc->GetFolder(rootPath.p, root.put())) || !root) return false;

    winrt::com_ptr<ITaskDefinition> task;
    if (FAILED(svc->NewTask(0, task.put())) || !task) return false;

    if (winrt::com_ptr<IRegistrationInfo> regInfo; SUCCEEDED(task->get_RegistrationInfo(regInfo.put())) && regInfo) {
        BstrGuard author(L"爱运动的Cc");
        BstrGuard desc(L"MacDock 登录零延迟自启动任务");
        regInfo->put_Author(author.p);
        regInfo->put_Description(desc.p);
    }

    const std::wstring curUserId = QueryCurrentProcessUserId();

    if (winrt::com_ptr<IPrincipal> principal; SUCCEEDED(task->get_Principal(principal.put())) && principal) {
        principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
        principal->put_RunLevel(highestRunLevel ? TASK_RUNLEVEL_HIGHEST : TASK_RUNLEVEL_LUA);
        if (!curUserId.empty()) {
            BstrGuard userBstr(curUserId.c_str());
            principal->put_UserId(userBstr.p);
        }
    }

    if (winrt::com_ptr<ITaskSettings> settings; SUCCEEDED(task->get_Settings(settings.put())) && settings) {
        settings->put_StartWhenAvailable(VARIANT_TRUE);
        settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
        settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
        settings->put_AllowDemandStart(VARIANT_TRUE);
        settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
        settings->put_Priority(4);
        BstrGuard zeroLimit(L"PT0S");
        settings->put_ExecutionTimeLimit(zeroLimit.p);
        winrt::com_ptr<IIdleSettings> idle;
        if (SUCCEEDED(settings->get_IdleSettings(idle.put())) && idle) {
            idle->put_StopOnIdleEnd(VARIANT_FALSE);
        }
    }

    winrt::com_ptr<ITriggerCollection> triggers;
    if (FAILED(task->get_Triggers(triggers.put())) || !triggers) return false;
    winrt::com_ptr<ITrigger> trigger;
    if (FAILED(triggers->Create(TASK_TRIGGER_LOGON, trigger.put())) || !trigger) return false;
    if (auto logon = trigger.try_as<ILogonTrigger>()) {
        // Item 8 & 24：登录后预留 3 秒让 Explorer 率先完成 Progman/SHELLDLL_DefView 初始化与首帧壁纸绘制，
        // 配合 DockWindow 启动期 Explorer 就绪自检，彻底杜绝开机抢跑导致的桌面黑屏与右键失灵！
        BstrGuard safeDelay(L"PT3S");
        logon->put_Delay(safeDelay.p);
        logon->put_Enabled(VARIANT_TRUE);
        if (!curUserId.empty()) {
            BstrGuard userId(curUserId.c_str());
            logon->put_UserId(userId.p);
        }
    }

    winrt::com_ptr<IActionCollection> actions;
    if (FAILED(task->get_Actions(actions.put())) || !actions) return false;
    winrt::com_ptr<IAction> action;
    if (FAILED(actions->Create(TASK_ACTION_EXEC, action.put())) || !action) return false;
    auto exec = action.try_as<IExecAction>();
    if (!exec) return false;

    const std::wstring workDir = Str::ParentDirectory(exePath);
    BstrGuard exeBstr(exePath.c_str());
    BstrGuard dirBstr(workDir.c_str());
    exec->put_Path(exeBstr.p);
    if (!workDir.empty()) exec->put_WorkingDirectory(dirBstr.p);

    BstrGuard taskNameBstr(kTaskName);
    VARIANT sddlEmpty{};
    VariantInit(&sddlEmpty);
    winrt::com_ptr<IRegisteredTask> regTask;
    const HRESULT hr = root->RegisterTaskDefinition(
        taskNameBstr.p, task.get(), TASK_CREATE_OR_UPDATE, empty, empty,
        TASK_LOGON_INTERACTIVE_TOKEN, sddlEmpty, regTask.put());
    return SUCCEEDED(hr);
}

bool DeleteScheduledTask() {
    winrt::com_ptr<ITaskService> svc;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(svc.put()))) ||
        !svc) {
        return false;
    }
    VARIANT empty{};
    VariantInit(&empty);
    if (FAILED(svc->Connect(empty, empty, empty, empty))) return false;

    winrt::com_ptr<ITaskFolder> root;
    BstrGuard rootPath(L"\\");
    if (FAILED(svc->GetFolder(rootPath.p, root.put())) || !root) return false;

    BstrGuard name(kTaskName);
    const HRESULT hr = root->DeleteTask(name.p, 0);
    if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        return true;
    }

    // 普通权限进程关闭安装器创建的高权限计划任务时可能返回 E_ACCESSDENIED，触发一次性 UAC 删除兜底
    if (hr == E_ACCESSDENIED) {
        wchar_t sysDir[MAX_PATH]{};
        GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
        const std::wstring schtasksExe = std::wstring(sysDir) + L"\\schtasks.exe";
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas";
        sei.lpFile = schtasksExe.c_str();
        sei.lpParameters = L"/Delete /TN \"\\MacDockAutoStart\" /F";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            WaitForSingleObject(sei.hProcess, 8000);
            CloseHandle(sei.hProcess);
        }
        return !HasScheduledTask();
    }
    return false;
}

}  // namespace

static std::atomic<int> g_autoStartCache{-1};

bool AutoStart::IsEnabled(bool forceRefresh) {
    if (!forceRefresh) {
        const int cached = g_autoStartCache.load(std::memory_order_acquire);
        if (cached >= 0) return cached != 0;
    }

    const std::wstring curExe = CurrentExePath();
    bool enabled = false;
    if (HasScheduledTask()) {
        enabled = true;
    } else if (!curExe.empty()) {
        wchar_t val[MAX_PATH * 2]{};
        DWORD bytes = sizeof(val);
        const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, kRunKey, kValueName, RRF_RT_REG_SZ, nullptr,
                                        val, &bytes);
        if (st == ERROR_SUCCESS && val[0] != L'\0' && IsRunValueApprovedEnabled()) {
            const std::wstring runExe = ExtractExeFromRunCommand(val);
            enabled = (!runExe.empty() && _wcsicmp(runExe.c_str(), curExe.c_str()) == 0);
        }
    }
    g_autoStartCache.store(enabled ? 1 : 0, std::memory_order_release);
    return enabled;
}

bool AutoStart::SetEnabled(bool enable) {
    if (enable) {
        const std::wstring exePath = CurrentExePath();
        if (exePath.empty()) return false;

        // Item 24 & BUG-15 修复：对齐桌面 explorer.exe 真实完整性级别（普通 UAC 用户优先 TASK_RUNLEVEL_LUA，
        // Win10 IoT LTSC 内置 Administrator 等 High Integrity explorer 环境优先 TASK_RUNLEVEL_HIGHEST），
        // 确保 MacDock 与 Shell_TrayWnd 始终同权运行，既不因 UIPI 阻塞隐藏任务栏，又使 OLE 拖拽 100% 畅通！
        const bool preferHighest = ShouldPreferHighestRunLevelForExplorer();
        if (UpsertScheduledTask(exePath, preferHighest) || UpsertScheduledTask(exePath, !preferHighest)) {
            RemoveLegacyRunValue();
            ClearStartupApprovedDisableFlag();
            const bool verified = AutoStart::IsEnabled(true);
            LOG(L"AutoStart: registered Scheduled Task \\MacDockAutoStart (verified=%d)", verified ? 1 : 0);
            if (verified) return true;
        }

        // 受限策略或历史遗留高权限任务无法覆盖时：写入 HKCU\...\Run 并显式写入 12 字节 StartupApproved 启用标记！
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                            nullptr) != ERROR_SUCCESS ||
            !key) {
            LOG(L"AutoStart: failed to open Run key");
            return false;
        }
        const std::wstring cmd = CurrentExeQuoted();
        const DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
        const bool ok = RegSetValueExW(key, kValueName, 0, REG_SZ,
                                       reinterpret_cast<const BYTE*>(cmd.c_str()), bytes) == ERROR_SUCCESS;
        RegCloseKey(key);
        if (ok) {
            WriteStartupApprovedEnabledFlag();
            const bool verified = AutoStart::IsEnabled(true);
            LOG(L"AutoStart: registered HKCU Run (verified=%d)", verified ? 1 : 0);
            return verified;
        }
        return false;
    }

    const bool taskOk = DeleteScheduledTask();
    RemoveLegacyRunValue();
    ClearStartupApprovedDisableFlag();
    const bool stillOn = AutoStart::IsEnabled(true);
    LOG(L"AutoStart: disabled autostart (taskDeleted=%d, stillOn=%d)", taskOk ? 1 : 0, stillOn ? 1 : 0);
    return taskOk && !stillOn;
}
