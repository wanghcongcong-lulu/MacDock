#include "pch.h"

#include "core/Log.h"
#include "core/LogSession.h"
#include "core/StringUtil.h"

namespace {
HANDLE g_file = INVALID_HANDLE_VALUE;
SRWLOCK g_lock = SRWLOCK_INIT;
std::wstring g_logDir;
uint64_t g_currentBytes = 0;
ULONGLONG g_retryAt = 0;
unsigned g_attempts = 0;
struct LogLock {
    LogLock() { AcquireSRWLockExclusive(&g_lock); }
    ~LogLock() { ReleaseSRWLockExclusive(&g_lock); }
    LogLock(const LogLock&)=delete;
    LogLock& operator=(const LogLock&)=delete;
};

constexpr uint64_t kMaxLogBytes = 5ULL * 1024ULL * 1024ULL;  // 单日志上限 5 MB
constexpr int kMaxRotatedFiles = 3;                          // 最多保留 macdock.log.1 ~ .3

HANDLE OpenFreshLogFileLocked(const std::wstring& path, uint64_t& outBytes) {
    outBytes = 0;
    // A failed move can leave the previous file readable and even
    // writable. Never truncate that file as a fallback.
    const auto header = log_session::Header(log_session::Origin(GetCurrentProcess()));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (!WriteFile(h, header.data(), static_cast<DWORD>(header.size()), &written, nullptr) ||
            written != header.size()) {
            CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
        outBytes = written;
    }
    return h;
}

// A locked prior session must survive, without disabling diagnostics for
// the rest of the new session. No timer, worker, sleeping or write backlog:
// only a later real message may retry, with a bounded set of attempts.
void RotateLogsLocked() {
    if (g_logDir.empty()) return;
    if (g_file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_file);
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
    g_retryAt = 0;
    constexpr unsigned kMaxBackoffShift = 6;  // 退避上限 64s，避免外部工具临时锁文件导致本进程永久停记日志
    const unsigned shift = (g_attempts < kMaxBackoffShift) ? g_attempts : kMaxBackoffShift;
    g_retryAt = GetTickCount64() + (1000ULL << shift);
    if (g_attempts < kMaxBackoffShift) ++g_attempts;
    const std::wstring base = g_logDir + L"\\macdock.log";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(base.c_str(),GetFileExInfoStandard,&fad)) {
        if (fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return;
        // Probe sharing before aging any of the backups. Otherwise each
        // failed retry could advance and eventually remove unrelated logs.
        HANDLE canRename=CreateFileW(base.c_str(),DELETE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                                      nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (canRename==INVALID_HANDLE_VALUE) return;
        CloseHandle(canRename);
        for (int i=kMaxRotatedFiles;i>=1;--i) {
            const std::wstring dst=base+L"."+std::to_wstring(i);
            const std::wstring src=(i==1)?base:(base+L"."+std::to_wstring(i-1));
            if (!MoveFileExW(src.c_str(),dst.c_str(),MOVEFILE_REPLACE_EXISTING) &&
                GetLastError()!=ERROR_FILE_NOT_FOUND) return;
        }
    } else if (GetLastError()!=ERROR_FILE_NOT_FOUND) return;
    g_file=OpenFreshLogFileLocked(base,g_currentBytes);
    if (g_file!=INVALID_HANDLE_VALUE) {
        g_retryAt=0;
        g_attempts=0;
    }
}
}  // namespace

void Log::Init(const std::wstring& directory) {
    SHCreateDirectoryExW(nullptr, directory.c_str(), nullptr);
    LogLock guard;
    g_logDir=directory;
    g_attempts=0;
    g_retryAt=0;
    RotateLogsLocked();
}

void Log::Shutdown() {
    LogLock guard;
    if (g_file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_file);
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
    g_currentBytes=0;
    g_attempts=0;
    g_retryAt=0;
    g_logDir.clear();
}

void Log::Write(const wchar_t* format, ...) {
    wchar_t message[1024];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message, _TRUNCATE, format, args);
    va_end(args);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1200];
    swprintf_s(line, L"[%02u:%02u:%02u.%03u] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, message);
    OutputDebugStringW(line);

    const std::string utf8 = Str::ToUtf8(line);
    LogLock guard;
    if (g_file==INVALID_HANDLE_VALUE && g_retryAt && GetTickCount64()>=g_retryAt) RotateLogsLocked();
    if (g_file != INVALID_HANDLE_VALUE) {
        if (g_currentBytes + utf8.size() > kMaxLogBytes) {
            RotateLogsLocked();
        }
        if (g_file != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (WriteFile(g_file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr)) {
                g_currentBytes += written;
            }
        }
    }
}
