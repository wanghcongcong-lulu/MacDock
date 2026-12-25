#pragma once
#include <windows.h>

namespace session_shutdown {
// Windows 按级别从高到低结束进程。默认级别 0x280 可能先于其他应用的
// 未保存提示收到 WM_ENDSESSION(TRUE)，此后用户取消也无法再撤销该通知。
// 选择应用可用的后段，先让主程序收尾，再由它正常停止灵动岛和守护进程。
inline constexpr DWORD kHost = 0x110;
inline constexpr DWORD kIsland = 0x108;
inline constexpr DWORD kWatchdog = 0x100;
static_assert(kWatchdog >= 0x100 && kWatchdog < kIsland && kIsland < kHost && kHost < 0x200);

inline bool Configure(DWORD level) noexcept {
    // 保持原来的超时和响应策略。设置失败不阻止登录或启动。
    if (SetProcessShutdownParameters(level, 0)) return true;
    OutputDebugStringW(L"MacDock: cannot set process shutdown order.\n");
    return false;
}
}  // namespace session_shutdown
