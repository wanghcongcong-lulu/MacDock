#pragma once

#include <functional>
#include <string>

#include "shell/DoubleCtrlFocus.h"
#include "shell/FileSearchLogic.h"

struct DetectedContextResult {
    file_search_logic::QuickSearchMode mode = file_search_logic::QuickSearchMode::Files;
    HWND foregroundHwnd = nullptr;
    std::wstring reasonLabel;  // 如 L"输入框 · 剪贴板" / L"桌面 · 全盘文件"
};

// 零底层钩子「双击 Ctrl」监听器 + 智能焦点场景识别器：
// • 使用 Windows Raw Input (RIDEV_INPUTSINK) 被动接收按键，完全不安装 WH_KEYBOARD_LL / WH_MOUSE_LL
// • 关闭或进入游戏模式时自动 RIDEV_REMOVE 卸载监听
// • 单个在途 MTA 请求探测 UIA；前台等待预算 40ms，超时走本地判断。区分「浏览器输入框 / 聊天框 / 编辑器」与「桌面 / 文件夹 / 浏览网页」
class DoubleCtrlMonitor {
public:
    using TriggerCallback = std::function<void()>;

    DoubleCtrlMonitor() = default;
    DoubleCtrlMonitor(const DoubleCtrlMonitor&) = delete;
    DoubleCtrlMonitor& operator=(const DoubleCtrlMonitor&) = delete;
    ~DoubleCtrlMonitor();

    void Initialize(HINSTANCE hInst, TriggerCallback onTriggered, std::function<void(DWORD)> onEscape);
    void Shutdown();

    void SetEnabled(bool enabled);
    void SetGameModeSuspended(bool suspended);
    void ResetState();

    bool IsActive() const { return m_registered; }

    // 检测指定前台窗口当前处于「文件搜索场景」还是「剪贴板粘贴场景」（UIA 等待预算 40ms）
    DetectedContextResult DetectForegroundContext(HWND fgHwnd);

private:
    using UiaProbeOutcome = double_ctrl_focus::Outcome;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void SyncRawInputRegistration();

    static UiaProbeOutcome ReadUiaFocus();
    UiaProbeOutcome ProbeUiaFocusWithTimeout(DWORD timeoutMs);

    HWND m_hwnd = nullptr;
    TriggerCallback m_onTriggered;
    std::function<void(DWORD)> m_onEscape;
    file_search_logic::DoubleCtrlDetector m_detector;
    bool m_enabled = false;
    bool m_gameModeSuspended = false;
    bool m_registered = false;
};
