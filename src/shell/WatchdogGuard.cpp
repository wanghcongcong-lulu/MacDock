#include "pch.h"

#include "shell/WatchdogGuard.h"
#include "core/LogSession.h"
#include "shell/DesktopRecovery.h"
#include <new>

#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <vector>

#include "app/Config.h"
#include "core/StringUtil.h"

namespace {

HANDLE g_gracefulExitEvent = nullptr;
HANDLE g_watchdogChildProc = nullptr;
HANDLE g_stageShmHandle = nullptr;
void* g_stageShmView = nullptr;
SRWLOCK g_stageViewLock = SRWLOCK_INIT;

constexpr uint32_t kStageShmMagic = 0x4D445332u;  // MDS2; do not interpret R3 raw handles
constexpr uint32_t kStageShmMaxHwnds = 256;

struct StageSnapshot {
    uint32_t count{};
    desktop_recovery::Window hwnds[kStageShmMaxHwnds]{};
};

struct StageHiddenShmBlock {
    uint32_t magic{};
    DWORD owner{};
    volatile LONG active{};
    StageSnapshot stage[2]{};
    desktop_recovery::Channel desktop{};
};

void RecoverOwnedDesktop(const desktop_recovery::State& owned) {
    if (owned.autoHideOwned) {
        HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (primary && !IsHungAppWindow(primary)) {
            APPBARDATA abd{};
            abd.cbSize = sizeof(abd);
            abd.hWnd = primary;
            const auto bits = static_cast<UINT>(SHAppBarMessage(ABM_GETSTATE, &abd));
            if (bits & ABS_AUTOHIDE) {
                abd.lParam = bits & ~static_cast<UINT>(ABS_AUTOHIDE);
                SHAppBarMessage(ABM_SETSTATE, &abd);
            }
        }
    }
    for (const auto& key : owned.hidden) {
        if (key) desktop_recovery::RestoreWindow(key);
    }
    desktop_recovery::RestoreArea(owned.area);
}

// The only production reader runs after the producer exits. Both journals
// retain a committed image even if the producer died midway through a write.
void RecoverPinnedMapping(HANDLE mapping, DWORD pid, bool includeDesktop) {
    if (!mapping || !pid) return;
    const auto* block = static_cast<const StageHiddenShmBlock*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(StageHiddenShmBlock)));
    if (!block) return;
    if (block->magic == kStageShmMagic && block->owner == pid) {
        const LONG active = block->active;
        MemoryBarrier();
        if (active == 0 || active == 1) {
            const auto& stage = block->stage[active];
            if (stage.count <= kStageShmMaxHwnds) {
                for (uint32_t i = 0; i < stage.count; ++i) {
                    const auto key = stage.hwnds[i];
                    if (key.Current() && IsIconic(key.Get()) && key.Current()) {
                        ShowWindowAsync(key.Get(), SW_SHOWNOACTIVATE);
                    }
                }
            }
        }
        if (includeDesktop) RecoverOwnedDesktop(desktop_recovery::SnapshotAfterExit(block->desktop));
    }
    UnmapViewOfFile(block);
}

}  // namespace

WatchdogCommandArgs WatchdogGuard::ParseCommandLine(const wchar_t* cmdLine) {
    WatchdogCommandArgs out{};
    if (!cmdLine || cmdLine[0] == L'\0') return out;

    const wchar_t* wdPos = wcsstr(cmdLine, L"--watchdog");
    if (!wdPos) return out;
    const wchar_t afterWd = wdPos[10];
    if (afterWd != L'\0' && !iswspace(afterWd)) return out;

    const wchar_t* p = wdPos + 10;
    while (*p && iswspace(*p)) ++p;
    wchar_t* endPtr = nullptr;
    const unsigned long pidVal = wcstoul(p, &endPtr, 10);
    if (endPtr == p || pidVal == 0) return out;

    out.isWatchdogMode = true;
    out.parentPid = static_cast<uint32_t>(pidVal);

    if (const wchar_t* tbPos = wcsstr(cmdLine, L"--orig-tb")) {
        const wchar_t* q = tbPos + 9;
        while (*q && iswspace(*q)) ++q;
        wchar_t* tbEnd = nullptr;
        const unsigned long stVal = wcstoul(q, &tbEnd, 10);
        if (tbEnd != q) {
            out.origTaskbarState = static_cast<uint32_t>(stVal);
        }
    }
    return out;
}

std::string WatchdogGuard::ExtractLastLinesUtf8(const std::string& rawUtf8, size_t maxLines) {
    if (rawUtf8.empty() || maxLines == 0) return {};

    size_t startOff = 0;
    if (rawUtf8.size() >= 3 &&
        static_cast<uint8_t>(rawUtf8[0]) == 0xEF &&
        static_cast<uint8_t>(rawUtf8[1]) == 0xBB &&
        static_cast<uint8_t>(rawUtf8[2]) == 0xBF) {
        startOff = 3;
    }
    if (startOff >= rawUtf8.size()) return {};

    size_t endPos = rawUtf8.size();
    // 忽略文件最末尾的一个换行符以免算作空行
    size_t scanPos = endPos;
    if (scanPos > startOff && rawUtf8[scanPos - 1] == '\n') {
        --scanPos;
    }

    size_t linesFound = 0;
    size_t cutPos = startOff;
    while (scanPos > startOff) {
        --scanPos;
        if (rawUtf8[scanPos] == '\n') {
            ++linesFound;
            if (linesFound >= maxLines) {
                cutPos = scanPos + 1;
                break;
            }
        }
    }
    return rawUtf8.substr(cutPos, endPos - cutPos);
}

std::wstring WatchdogGuard::SnapshotRecentLogTail(const std::wstring& sourceLogPath,
                                                  const std::wstring& destSnapshotPath,
                                                  size_t maxLines, uint64_t expectedOrigin) {
    if (sourceLogPath.empty() || destSnapshotPath.empty() || !maxLines || !expectedOrigin) return {};
    const auto header=log_session::Header(expectedOrigin);
    // The exception hook and watchdog can be armed before Log::Init. Verify
    // only the prefix on this handle before attempting to read any log tail.
    HANDLE hSrc = CreateFileW(sourceLogPath.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hSrc == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER fileSize{};
    const auto prefixSize=static_cast<LONGLONG>(header.size());
    char prefix[96]{};
    DWORD matched=0;
    if (GetFileType(hSrc)!=FILE_TYPE_DISK || !GetFileInformationByHandle(hSrc,&info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileSizeEx(hSrc,&fileSize) || fileSize.QuadPart<=prefixSize || header.size()>sizeof(prefix) ||
        !ReadFile(hSrc,prefix,static_cast<DWORD>(header.size()),&matched,nullptr) ||
        matched!=header.size() || !std::equal(header.begin(),header.end(),prefix)) {
        CloseHandle(hSrc);
        return {};
    }
    constexpr LONGLONG kMaxTailBytes = 256LL * 1024LL;
    const LONGLONG readBytes64 = std::min<LONGLONG>(fileSize.QuadPart-prefixSize,kMaxTailBytes);
    LARGE_INTEGER seekPos{};
    seekPos.QuadPart=fileSize.QuadPart-readBytes64;
    if (!SetFilePointerEx(hSrc,seekPos,nullptr,FILE_BEGIN)) {
        CloseHandle(hSrc);
        return {};
    }
    std::string raw(static_cast<size_t>(readBytes64), '\0');
    DWORD got=0;
    const BOOL okRead=ReadFile(hSrc,raw.data(),static_cast<DWORD>(readBytes64),&got,nullptr);
    CloseHandle(hSrc);
    if (!okRead || got!=raw.size()) return {};
    const std::string tail = ExtractLastLinesUtf8(raw, maxLines);
    if (tail.empty()) return {};

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(destSnapshotPath).parent_path(), ec);
    HANDLE hDst = CreateFileW(destSnapshotPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDst == INVALID_HANDLE_VALUE) return {};

    static constexpr uint8_t kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
    DWORD bw = 0;
    const bool ok=WriteFile(hDst,kUtf8Bom,sizeof(kUtf8Bom),&bw,nullptr) && bw==sizeof(kUtf8Bom) &&
                  WriteFile(hDst,tail.data(),static_cast<DWORD>(tail.size()),&bw,nullptr) && bw==tail.size();
    return CloseHandle(hDst) && ok ? destSnapshotPath : std::wstring{};
}

RECT WatchdogGuard::ComputeRestoredPrimaryWorkArea(const RECT& monitorRc,
                                                   const RECT& trayRc,
                                                   bool trayValid,
                                                   bool trayAutoHide) {
    RECT work = monitorRc;
    if (!trayValid || trayAutoHide) return work;

    const int monW = monitorRc.right - monitorRc.left;
    const int monH = monitorRc.bottom - monitorRc.top;
    const int trayW = trayRc.right - trayRc.left;
    const int trayH = trayRc.bottom - trayRc.top;
    if (monW <= 0 || monH <= 0 || trayW <= 0 || trayH <= 0) return work;

    // 校验任务栏确实位于当前主显示器内且合理贴边（厚度不超过屏幕 25%）
    if (trayRc.right <= monitorRc.left || trayRc.left >= monitorRc.right ||
        trayRc.bottom <= monitorRc.top || trayRc.top >= monitorRc.bottom) {
        return work;
    }

    if (trayW >= (monW * 3) / 4 && trayH <= monH / 4) {
        // 水平贴底或贴顶任务栏
        const int distBottom = std::abs(monitorRc.bottom - trayRc.bottom);
        const int distTop = std::abs(trayRc.top - monitorRc.top);
        if (distBottom <= 8) {
            work.bottom = std::max(work.top + 100L, trayRc.top);
        } else if (distTop <= 8) {
            work.top = std::min(work.bottom - 100L, trayRc.bottom);
        }
    } else if (trayH >= (monH * 3) / 4 && trayW <= monW / 4) {
        // 垂直贴左或贴右任务栏
        const int distLeft = std::abs(trayRc.left - monitorRc.left);
        const int distRight = std::abs(monitorRc.right - trayRc.right);
        if (distLeft <= 8) {
            work.left = std::min(work.right - 100L, trayRc.right);
        } else if (distRight <= 8) {
            work.right = std::max(work.left + 100L, trayRc.left);
        }
    }
    return work;
}

std::wstring WatchdogGuard::GracefulExitEventName(DWORD pid) {
    wchar_t tag[64]{};
    wchar_t buf[160]{};
    if (GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", tag, ARRAYSIZE(tag)) > 0 && tag[0] != L'\0') {
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"Local\\MacDockGracefulExit_%s_%lu",
                     tag, static_cast<unsigned long>(pid));
    } else {
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"Local\\MacDockGracefulExit_%lu",
                     static_cast<unsigned long>(pid));
    }
    return buf;
}

std::wstring WatchdogGuard::StageHiddenShmName(DWORD pid) {
    wchar_t tag[64]{};
    wchar_t buf[160]{};
    if (GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", tag, ARRAYSIZE(tag)) > 0 && tag[0] != L'\0') {
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"Local\\MacDockStageHidden_%s_%lu",
                     tag, static_cast<unsigned long>(pid));
    } else {
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"Local\\MacDockStageHidden_%lu",
                     static_cast<unsigned long>(pid));
    }
    return buf;
}

void WatchdogGuard::PublishStageHiddenWindows(const std::vector<HWND>& hwnds) {
    std::vector<desktop_recovery::Window> keys;
    keys.reserve(std::min<size_t>(hwnds.size(), kStageShmMaxHwnds));
    for (const HWND h : hwnds) {
        if (keys.size() == kStageShmMaxHwnds) break;
        if (const auto key = desktop_recovery::Window::Of(h)) keys.push_back(key);
    }
    PublishStageOwners(keys);
}

void WatchdogGuard::PublishStageOwners(const std::vector<desktop_recovery::Window>& windows) {
    // The same UI thread delivers out-of-context WinEvents. Do not call any
    // external window function while holding this short, POD-only lock.
    AcquireSRWLockExclusive(&g_stageViewLock);
    if (auto* block = static_cast<StageHiddenShmBlock*>(g_stageShmView)) {
        const LONG next = block->active == 1 ? 0 : 1;
        auto& stage = block->stage[next];
        stage.count = static_cast<uint32_t>(std::min<size_t>(windows.size(), kStageShmMaxHwnds));
        std::copy_n(windows.begin(), stage.count, stage.hwnds);
        MemoryBarrier();
        InterlockedExchange(&block->active, next);
    }
    ReleaseSRWLockExclusive(&g_stageViewLock);
}

void WatchdogGuard::InvalidateStageWindow(HWND hwnd) noexcept {
    if (!hwnd || !TryAcquireSRWLockExclusive(&g_stageViewLock)) return;
    if (auto* block = static_cast<StageHiddenShmBlock*>(g_stageShmView)) {
        for (auto& stage : block->stage) {
            const auto count = std::min<uint32_t>(stage.count, kStageShmMaxHwnds);
            for (uint32_t i = 0; i < count; ++i) {
                if (stage.hwnds[i].Get() == hwnd) stage.hwnds[i].handle = 0;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_stageViewLock);
}

void WatchdogGuard::EmergencyRecoverStageWindows(DWORD parentPid) {
    if (!parentPid) return;
    const std::wstring name = StageHiddenShmName(parentPid);
    if (HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str())) {
        RecoverPinnedMapping(map, parentPid, false);
        CloseHandle(map);
    }
}

void WatchdogGuard::StartForCurrentProcess() {
    wchar_t disable[16]{};
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0) ||
        (GetEnvironmentVariableW(L"MACDOCK_DISABLE_WATCHDOG", disable, ARRAYSIZE(disable)) == 1 &&
         disable[0] == L'1') || g_watchdogChildProc || g_gracefulExitEvent) return;
    wchar_t exePath[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    if (!length || length >= ARRAYSIZE(exePath)) return;
    const DWORD pid = GetCurrentProcessId();
    const auto eventName = GracefulExitEventName(pid);
    const auto mapName = StageHiddenShmName(pid);
    // Retain the --orig-tb parser for compatibility. Do not query Explorer on
    // the startup path or trust missing/obsolete flags as evidence of ownership.
    std::wstring command = std::wstring(L"\"") + exePath + L"\" --watchdog " + std::to_wstring(pid);

    SetLastError(ERROR_SUCCESS);
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    if (!evt) return;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(evt);
        return;
    }
    g_gracefulExitEvent = evt;
    SetLastError(ERROR_SUCCESS);
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                    static_cast<DWORD>(sizeof(StageHiddenShmBlock)), mapName.c_str());
    if (map) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            if (void* view = MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(StageHiddenShmBlock))) {
                auto* block = ::new (view) StageHiddenShmBlock{};
                block->owner = pid;
                block->magic = kStageShmMagic;
                g_stageShmHandle = map;
                AcquireSRWLockExclusive(&g_stageViewLock);
                g_stageShmView = view;
                ReleaseSRWLockExclusive(&g_stageViewLock);
                desktop_recovery::Connect(&block->desktop);
            }
        }
        if (!g_stageShmView) CloseHandle(map);
    }

    // Without a private journal, do not launch a helper which could open a
    // stale mapping. In-process emergency restoration still remains available.
    if (!g_stageShmView) {
        NotifyGracefulExit();
        return;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exePath, command.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                       nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        g_watchdogChildProc = pi.hProcess;
    } else {
        NotifyGracefulExit();
    }
}

void WatchdogGuard::NotifyGracefulExit() {
    if (g_gracefulExitEvent) {
        SetEvent(g_gracefulExitEvent);
        CloseHandle(g_gracefulExitEvent);
        g_gracefulExitEvent = nullptr;
    }
    if (g_watchdogChildProc) {
        // The child is independently signalled. No mutual wait on exit.
        CloseHandle(g_watchdogChildProc);
        g_watchdogChildProc = nullptr;
    }
    if (g_stageShmView) {
        desktop_recovery::Connect(nullptr);
        AcquireSRWLockExclusive(&g_stageViewLock);
        auto* view = g_stageShmView;
        g_stageShmView = nullptr;
        ReleaseSRWLockExclusive(&g_stageViewLock);
        UnmapViewOfFile(view);
    }
    if (g_stageShmHandle) {
        CloseHandle(g_stageShmHandle);
        g_stageShmHandle = nullptr;
    }
}

void WatchdogGuard::EmergencyRecoverDesktop(UINT /*legacyFlags*/) {
    RecoverOwnedDesktop(desktop_recovery::Snapshot());
}

int WatchdogGuard::RunWatchdogMain(const WatchdogCommandArgs& args) {
    if (!args.isWatchdogMode || args.parentPid == 0) return 0;

    HANDLE hParent = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, args.parentPid);
    if (!hParent) return 0;

    const std::wstring evName = GracefulExitEventName(args.parentPid);
    HANDLE hGraceful = OpenEventW(SYNCHRONIZE, FALSE, evName.c_str());
    if (!hGraceful) {
        CloseHandle(hParent);
        return 0;  // A late-starting helper cannot infer an abnormal exit.
    }
    const std::wstring shmName = StageHiddenShmName(args.parentPid);
    HANDLE hStageShmRef = OpenFileMappingW(FILE_MAP_READ, FALSE, shmName.c_str());
    HANDLE waitHandles[2] = {hParent, hGraceful};
    const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
    const bool graceful = waitRes == WAIT_OBJECT_0 + 1 ||
        (waitRes == WAIT_OBJECT_0 && WaitForSingleObject(hGraceful, 0) != WAIT_TIMEOUT);

    DWORD exitCode = 0;
    const auto parentOrigin=log_session::Origin(hParent);
    GetExitCodeProcess(hParent, &exitCode);
    CloseHandle(hParent);
    if (hGraceful) CloseHandle(hGraceful);

    if (graceful || waitRes != WAIT_OBJECT_0) {
        if (hStageShmRef) CloseHandle(hStageShmRef);
        return 0;
    }
    if (GetSystemMetrics(SM_SHUTTINGDOWN) != 0) {
        if (hStageShmRef) CloseHandle(hStageShmRef);
        return 0;
    }

    // 非正常退出（崩溃 / 任务管理器强杀 / 杀软拦截 / 显卡 TDR fastfail）：立即无条件防砖还原！
    if (hStageShmRef) {
        RecoverPinnedMapping(hStageShmRef, args.parentPid, true);
        CloseHandle(hStageShmRef);
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const std::wstring localDir = Str::LocalDataDir();
    const std::wstring logsDir = localDir + L"\\logs";
    const std::wstring crashDir = localDir + L"\\crashes";
    SHCreateDirectoryExW(nullptr, logsDir.c_str(), nullptr);
    SHCreateDirectoryExW(nullptr, crashDir.c_str(), nullptr);

    wchar_t tailPath[1024]{};
    _snwprintf_s(tailPath, ARRAYSIZE(tailPath), _TRUNCATE,
                 L"%s\\watchdog_%04u%02u%02u_%02u%02u%02u_tail.log",
                 crashDir.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const std::wstring savedTail = SnapshotRecentLogTail(logsDir + L"\\macdock.log", tailPath, 200, parentOrigin);

    const std::wstring crashLogPath = logsDir + L"\\crash.log";
    HANDLE hFile = CreateFileW(crashLogPath.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(hFile, &fsz) && fsz.QuadPart == 0) {
            static constexpr uint8_t kBom[3] = {0xEF, 0xBB, 0xBF};
            DWORD bw = 0;
            WriteFile(hFile, kBom, sizeof(kBom), &bw, nullptr);
        }
        wchar_t line[1024]{};
        _snwprintf_s(line, ARRAYSIZE(line), _TRUNCATE,
                     L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] [Watchdog] MacDock v%s abnormal exit detected "
                     L"(exitCode=0x%08lX) -> conditional recovery attempted | logTailWritten=%d\r\n",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     kMacDockVersionStr, static_cast<unsigned long>(exitCode), !savedTail.empty());
        const std::string utf8 = Str::ToUtf8(line);
        if (!utf8.empty()) {
            DWORD bw = 0;
            WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &bw, nullptr);
        }
        CloseHandle(hFile);
    }
    return 0;
}
