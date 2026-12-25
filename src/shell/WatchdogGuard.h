#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace desktop_recovery { struct Window; }

struct WatchdogCommandArgs {
    bool isWatchdogMode = false;
    uint32_t parentPid = 0;
    uint32_t origTaskbarState = 0;
};

class WatchdogGuard {
public:
    // 解析命令行是否处于 "--watchdog <pid> [--orig-tb <state>]" 极轻量守护子模式
    static WatchdogCommandArgs ParseCommandLine(const wchar_t* cmdLine);

    // 提取 UTF-8 日志文本的最后 maxLines 行（自动跳过首部 UTF-8 BOM 并保留末尾换行）
    static std::string ExtractLastLinesUtf8(const std::string& rawUtf8, size_t maxLines = 200);

    // 将源日志文件的最后 maxLines 行写入 crashes 目录快照文件（返回成功写入路径，失败返回空）
    static std::wstring SnapshotRecentLogTail(const std::wstring& sourceLogPath,
                                              const std::wstring& destSnapshotPath,
                                              size_t maxLines, uint64_t expectedOrigin);

#ifdef _WIN32
    // 根据显示器物理矩形与原生任务栏矩形计算恢复后的标准工作区（纯函数，供单测验证四边任务栏与自动隐藏态）
    static RECT ComputeRestoredPrimaryWorkArea(const RECT& monitorRc,
                                               const RECT& trayRc,
                                               bool trayValid,
                                               bool trayAutoHide);

    // 生成指定 PID 对应的优雅退出事件名与台前调度共享内存名（遵循 MACDOCK_INSTANCE_TAG 隔离）
    static std::wstring GracefulExitEventName(DWORD pid);
    static std::wstring StageHiddenShmName(DWORD pid);

    // 主进程台前调度将当前被我们隐藏/最小化的窗口句柄表实时同步到共享内存，供崩溃时 Watchdog 兜底恢复
    static void PublishStageHiddenWindows(const std::vector<HWND>& hwnds);
    static void PublishStageOwners(const std::vector<desktop_recovery::Window>& windows);
    static void InvalidateStageWindow(HWND hwnd) noexcept;

    // 守护进程在父进程异常崩溃时，读取共享内存并恢复所有被台前调度收起的窗口
    static void EmergencyRecoverStageWindows(DWORD parentPid);

    // 主进程启动后拉起零窗口、零 GPU 的自宿主守护子进程（MacDock.exe --watchdog <pid>）
    static void StartForCurrentProcess();

    // 主进程正常退出 / 热升级退让 / 系统关机前置位优雅退出事件，令守护进程静默退出
    static void NotifyGracefulExit();

    // 守护子进程入口：阻塞等待父进程结束，异常退出仅按已提交的归属记录恢复任务栏、工作区与台前窗口
    static int RunWatchdogMain(const WatchdogCommandArgs& args);

    // 仅恢复当前进程实际接管的对象。历史 flags 参数仅保留签名兼容，不作为归属依据。
    static void EmergencyRecoverDesktop(UINT origTaskbarState = 0);
#endif
};
