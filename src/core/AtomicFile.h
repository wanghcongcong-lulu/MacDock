#pragma once

#include <windows.h>
#include <atomic>
#include <string>
#include <string_view>

namespace atomic_file {

// 同目录独占临时文件。替换失败时只删除自己的临时文件，绝不截断现有数据。
template <typename Check>
inline bool WriteIf(const std::wstring& path, std::string_view data, Check beforeReplace, bool replaceExisting) {
    static_assert(noexcept(beforeReplace()), "the commit guard must not throw");
    if (path.empty() || data.empty() || data.size() > MAXDWORD) return false;
    static std::atomic<unsigned long long> serial{0};
    const auto tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                     std::to_wstring(GetTickCount64()) + L"." +
                     std::to_wstring(serial.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD bytes = 0;
    const bool written = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &bytes, nullptr) &&
                         bytes == data.size() && FlushFileBuffers(file) != FALSE;
    const bool closed = CloseHandle(file) != FALSE;
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0);
    if (written && closed && beforeReplace() && MoveFileExW(tmp.c_str(), path.c_str(), flags)) {
        return true;
    }
    const DWORD error = GetLastError();
    DeleteFileW(tmp.c_str());
    SetLastError(error);
    return false;
}

inline bool Write(const std::wstring& path, std::string_view data) {
    return WriteIf(path, data, []() noexcept { return true; }, true);
}

}  // namespace atomic_file
