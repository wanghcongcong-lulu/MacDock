#pragma once
#include <windows.h>
#include <string>

// The shipping name is retained for existing MacDock/Island pairs. A redirected
// test must use its own family of named objects, or fail without taking the live
// writer's lock. Never build an object name from arbitrary paths or backslashes.
namespace config_lock {
inline std::wstring Name() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return L"Local\\MacDockLayoutTestsConfig_" + std::to_wstring(GetCurrentProcessId());
#else
    wchar_t test[8]{};
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", test, ARRAYSIZE(test)) != 1 || test[0] != L'1')
        return L"Local\\MacDockConfigFileMutex";
    wchar_t tag[64]{};
    const DWORD n = GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", tag, ARRAYSIZE(tag));
    if (!n || n >= ARRAYSIZE(tag) || GetEnvironmentVariableW(L"MACDOCK_DATA_DIR",nullptr,0) <= 1)
        return {};
    for (DWORD i=0; i<n; ++i) {
        const wchar_t c = tag[i];
        if (!(c == L'_' || c == L'-' || (c >= L'a' && c <= L'z') ||
              (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9'))) return {};
    }
    return std::wstring(L"Local\\MacDockConfigFixture_") + tag;
#endif
}

inline HANDLE Open() {
    const auto name = Name();
    if (name.empty()) { SetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
    return CreateMutexW(nullptr, FALSE, name.c_str());
}

// Do not park either desktop application's UI on a writer in the other
// process. The owner uses a nonblocking transaction and a separately scoped
// retry for asynchronous saves. Never enter a nested transaction on the same
// UI thread if a shell/COM callback re-enters during a write.
class Lease final {
public:
    Lease() {
        if (entered_) return;
        handle_ = Open();
        if (!handle_) { error_ = GetLastError(); return; }
        const DWORD wait = WaitForSingleObject(handle_, 0);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
            owned_ = true;
            entered_ = true;
            error_ = ERROR_SUCCESS;
        } else if (wait != WAIT_TIMEOUT) {
            error_ = GetLastError();
        }
    }
    ~Lease() { Release(); }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    explicit operator bool() const noexcept { return owned_; }
    DWORD Error() const noexcept { return error_; }
    void Release() noexcept {
        if (owned_) {
            ReleaseMutex(handle_);
            entered_ = false;
            owned_ = false;
        }
        if (handle_) CloseHandle(handle_);
        handle_ = nullptr;
    }
private:
    inline static thread_local bool entered_ = false;
    HANDLE handle_ = nullptr;
    bool owned_ = false;
    DWORD error_ = ERROR_BUSY;
};
}  // namespace config_lock
