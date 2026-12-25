#include "pch.h"
#include "core/FixtureBoundary.h"

#include "app/App.h"
#include "app/Config.h"
#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/FullscreenDetector.h"
#include "shell/SessionShutdown.h"
#include "shell/SystemControl.h"
#include "shell/TaskbarController.h"
#include "shell/WatchdogGuard.h"
#include "core/LogSession.h"
#ifndef MACDOCK_INTERNAL_VERIFY
#include "core/InstanceGate.h"
#endif
#include "shell/WindowTracker.h"
#include "stage/StageManager.h"
#include "ui/GenieMinimizeOverlay.h"

namespace {

struct MinidumpExcParam {
    DWORD threadId;
    EXCEPTION_POINTERS* exceptionPointers;
    BOOL clientPointers;
};

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, DWORD, const MinidumpExcParam*, const void*,
                                          const void*);

void PruneOldCrashDumps(const std::wstring& crashDir, size_t maxKeep) {
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((crashDir + L"\\crash_*.dmp").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    struct Entry {
        uint64_t mtime = 0;
        std::wstring path;
    };
    std::vector<Entry> files;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const uint64_t ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
        files.push_back({ft, crashDir + L"\\" + fd.cFileName});
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    if (files.size() <= maxKeep) return;
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    for (size_t i = 0; i + maxKeep < files.size(); ++i) {
        DeleteFileW(files[i].path.c_str());
    }
}

std::wstring WriteCrashMinidump(EXCEPTION_POINTERS* ep, const SYSTEMTIME& st) {
    const std::wstring crashDir = Str::LocalDataDir() + L"\\crashes";
    SHCreateDirectoryExW(nullptr, crashDir.c_str(), nullptr);

    HMODULE hDbgHelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hDbgHelp) return {};
    auto pMiniDumpWriteDump =
        reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(hDbgHelp, "MiniDumpWriteDump"));
    if (!pMiniDumpWriteDump) {
        FreeLibrary(hDbgHelp);
        return {};
    }

    wchar_t dmpPath[1024]{};
    _snwprintf_s(dmpPath, ARRAYSIZE(dmpPath), _TRUNCATE, L"%s\\crash_%04u%02u%02u_%02u%02u%02u.dmp",
                 crashDir.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    HANDLE hDmp = CreateFileW(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    std::wstring writtenPath;
    if (hDmp != INVALID_HANDLE_VALUE) {
        MinidumpExcParam mdei{GetCurrentThreadId(), ep, FALSE};
        // MiniDumpWithIndirectlyReferencedMemory (0x40) | MiniDumpWithThreadInfo (0x1000)
        constexpr DWORD kDumpType = 0x00000040u | 0x00001000u;
        if (pMiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hDmp, kDumpType,
                               ep ? &mdei : nullptr, nullptr, nullptr)) {
            writtenPath = dmpPath;
        }
        CloseHandle(hDmp);
        if (writtenPath.empty()) {
            DeleteFileW(dmpPath);
        } else {
            PruneOldCrashDumps(crashDir, 5);
        }
    }
    FreeLibrary(hDbgHelp);
    return writtenPath;
}

void WriteCrashBreadcrumb(EXCEPTION_POINTERS* ep) {
    const std::wstring dir = Str::LocalDataDir() + L"\\logs";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\crash.log";

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const std::wstring dmpPath = WriteCrashMinidump(ep, st);

    wchar_t tailSnapPath[1024]{};
    _snwprintf_s(tailSnapPath, ARRAYSIZE(tailSnapPath), _TRUNCATE,
                 L"%s\\crashes\\crash_%04u%02u%02u_%02u%02u%02u_tail.log",
                 Str::LocalDataDir().c_str(), st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
    const std::wstring tailWritten = WatchdogGuard::SnapshotRecentLogTail(dir + L"\\macdock.log", tailSnapPath, 200, log_session::Origin(GetCurrentProcess()));

    HANDLE hFile = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER fileSize{};
    if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart == 0) {
        static constexpr uint8_t kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
        DWORD bw = 0;
        WriteFile(hFile, kUtf8Bom, sizeof(kUtf8Bom), &bw, nullptr);
    }

    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;

    HMODULE hMod = nullptr;
    uintptr_t rva = 0;
    if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(addr), &hMod) &&
        hMod) {
        rva = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(hMod);
    }

    // Keep the relative crash location and artifact availability; the
    // diagnostic line must not duplicate local paths or absolute addresses.
    wchar_t wline[1024]{};
    _snwprintf_s(wline, ARRAYSIZE(wline), _TRUNCATE,
                 L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] MacDock v%s CRASH code=0x%08lX "
                 L"rva=0x%llX moduleKnown=%d dmpWritten=%d logTailWritten=%d\r\n",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 kMacDockVersionW, static_cast<unsigned long>(code), static_cast<unsigned long long>(rva),
                 hMod != nullptr, !dmpPath.empty(), !tailWritten.empty());
    const std::string utf8 = Str::ToUtf8(wline);
    if (!utf8.empty()) {
        DWORD written = 0;
        WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(hFile);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    // 优先执行紧急恢复，防止写 minidump / 加载 dbghelp 时二次异常导致任务栏或窗口无法恢复
    SystemControl::RestoreGammaRamp();
    GenieMinimizeOverlay::EmergencyRestoreDwmTransitions();
    StageManager::EmergencyRestoreWindows();
    TaskbarController::EmergencyRestoreTaskbar();
    WriteCrashBreadcrumb(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

#ifdef MACDOCK_INTERNAL_VERIFY
int MacDockVerifyOffline(HINSTANCE instance);
#endif

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    // P0-13：进程入口立刻锁定 DLL 搜索路径至 System32，根治可写安装目录 CWE-427 DLL 侧载劫持风险
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    // Fail closed before production IPC, shell, config or watchdog initialization.
    if (cmdLine && wcsstr(cmdLine, L"--macdock-offline-verify") != nullptr) {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (wcscmp(cmdLine, L"--macdock-offline-verify") == 0) {
            fixture_boundary::Seal();
            return MacDockVerifyOffline(hInst);
        }
#endif
        return ERROR_INVALID_PARAMETER;
    }
#ifdef MACDOCK_INTERNAL_VERIFY
    // An offline diagnostic binary is never an alternative entry point to
    // the real desktop. Even a malformed or missing switch must fail closed.
    return ERROR_INVALID_PARAMETER;
#else

    // 极轻量防砖守护子模式：零窗口、零 GPU、阻塞监听主进程句柄并在崩溃/强杀时无条件还原系统任务栏与工作区
    // A misplaced test command must fail closed, even without the verify switch.
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0)) {
        return ERROR_INVALID_PARAMETER;
    }
    const WatchdogCommandArgs wdArgs = WatchdogGuard::ParseCommandLine(cmdLine);
    session_shutdown::Configure(wdArgs.isWatchdogMode ? session_shutdown::kWatchdog : session_shutdown::kHost);
    if (wdArgs.isWatchdogMode) {
        return WatchdogGuard::RunWatchdogMain(wdArgs);
    }

    const bool isUpgradeNotify = (cmdLine && wcsstr(cmdLine, L"--upgrade-notify") != nullptr);
    if (isUpgradeNotify) {
        SetEnvironmentVariableW(L"MACDOCK_UPGRADE_NOTIFY", L"1");
    }

    HANDLE singleMutex = nullptr;
    const DWORD entry=instance_gate::Enter(isUpgradeNotify,singleMutex);
    if (!singleMutex) return static_cast<int>(entry);

    SetUnhandledExceptionFilter(&CrashFilter);
    WatchdogGuard::StartForCurrentProcess();

    const HRESULT oleHr = OleInitialize(nullptr);
    bool winrtInited = false;

    int exitCode = 0;
    try {
        if (FAILED(oleHr)) {
            winrt::init_apartment(winrt::apartment_type::single_threaded);
            winrtInited = true;
        }
        App app;
        exitCode = app.Run(hInst);
    } catch (const winrt::hresult_error& e) {
        LOG(L"Fatal WinRT error 0x%08X", static_cast<unsigned>(e.code().value));
        MessageBoxW(nullptr, e.message().c_str(), L"MacDock 启动失败", MB_ICONERROR | MB_OK);
        exitCode = 1;
    } catch (const std::exception& e) {
        const std::wstring msg = Str::FromUtf8(e.what() ? e.what() : "");
        LOG(L"Fatal standard exception (details shown to the user only).");
        MessageBoxW(nullptr, msg.empty() ? L"Unknown exception" : msg.c_str(), L"MacDock 启动失败",
                    MB_ICONERROR | MB_OK);
        exitCode = 1;
    }

    SystemControl::RestoreGammaRamp();
    GenieMinimizeOverlay::EmergencyRestoreDwmTransitions();
    StageManager::EmergencyRestoreWindows();
    TaskbarController::EmergencyRestoreTaskbar();
    // 在退出 COM/WinRT 套间前显式释放主线程 thread_local COM 缓存，防止 CRT 析构阶段崩溃
    WindowTracker::ReleaseThreadComCache();
    WatchdogGuard::NotifyGracefulExit();
    FullscreenDetector::ReleaseThreadComCache();
    if (winrtInited) winrt::uninit_apartment();
    if (SUCCEEDED(oleHr)) OleUninitialize();
    if (singleMutex) CloseHandle(singleMutex);
    return exitCode;
#endif
}
