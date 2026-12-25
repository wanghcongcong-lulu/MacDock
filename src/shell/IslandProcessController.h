#pragma once

#include <memory>
#include <string>

// 零耦合灵动岛独立子进程控制器 (Sidecar 模式)：
// - 灵动岛作为独立内置小软件 tools\DynamicIsland\MacDockIsland.exe 运行；
// - 主程序 MacDock.exe 仅负责启动/停止该独立子进程并通过 Win32 JobObject 绑定生命周期；
// - 关闭状态下 0 内存、0 CPU、0 钩子，开启状态下与 Dock / Finder 菜单栏完全进程隔离，互不干扰。
class IslandProcessController {
public:
    IslandProcessController();
    ~IslandProcessController();

    IslandProcessController(const IslandProcessController&) = delete;
    IslandProcessController& operator=(const IslandProcessController&) = delete;

    // 根据配置同步独立灵动岛子进程的启动或停止状态。
    void SyncState(bool enabled);

    // 通知正在运行的灵动岛子进程立即重新加载最新 config.json（如胶囊/刘海样式、自动收起等变更）。
    void NotifyConfigChanged() const;

    // 显式停止独立灵动岛子进程。
    void Stop();

    // 检测独立灵动岛小软件当前是否正在运行。
    bool IsRunning() const;
    bool IsTransitioning() const;
    bool RequestManualClose() const;

    // 解析内置 MacDockIsland.exe 的完整路径。
    static std::wstring ResolveExecutablePath();

private:
    struct State;
    std::shared_ptr<State> m_state;
};
