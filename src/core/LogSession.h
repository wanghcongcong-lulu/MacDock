#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

// Correlate a local log with its own process generation. This is only a
// stale-file discriminator, not authentication, and carries no plain PID,
// paths or raw command fields. It is never sent to any service.
namespace log_session {
inline uint64_t Origin(HANDLE process) noexcept {
    FILETIME born{},end{},kernel{},user{};
    const DWORD pid=GetProcessId(process);
    if (!pid || !GetProcessTimes(process,&born,&end,&kernel,&user)) return 0;
    uint64_t v=(uint64_t(born.dwHighDateTime)<<32) | born.dwLowDateTime;
    v^=uint64_t(pid)*0x9E3779B97F4A7C15ull;
    v=(v^(v>>30))*0xBF58476D1CE4E5B9ull;
    v=(v^(v>>27))*0x94D049BB133111EBull;
    return v^(v>>31);
}

inline std::string Header(uint64_t origin) {
    return std::string("\xEF\xBB\xBF[MacDock local session ")+std::to_string(origin)+"]\r\n";
}
} // namespace log_session
