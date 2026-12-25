#pragma once

#include <string>
#include <vector>

struct OcclusionState {
    bool fullscreen = false;        // 存在独占全屏游戏或无边框全屏应用覆盖当前显示器
    bool occluded = false;          // 存在可见未最小化的普通窗口与 Dock 区域相交
    bool hasMaximized = false;      // 当前显示器上存在可见且未最小化的最大化窗口
    bool topBarOverlapped = false;  // 存在最大化或顶边实际侵入顶部 Finder 栏物理带的窗口（用于防遮挡右上角三按钮）
    bool gameMode = false;          // 检测到 LOL 等游戏或 D3D 独占全屏正在前台运行
    std::wstring occludedReason;    // 触发遮挡隐藏的窗口诊断信息（仅日志排障用）
    std::wstring maximizedReason;   // 触发最大化隐藏的窗口诊断信息（仅日志排障用）
};

namespace FullscreenDetector {
void SetCustomGameExecutables(const std::vector<std::wstring>& apps);
OcclusionState Detect(HMONITOR monitor, const RECT& dockScreenRectPx, bool checkDockOcclusion = true,
                      bool checkMaximized = false, int topBarHeightPx = 0);
// 线程退出且 OleUninitialize/CoUninitialize 前显式释放线程级 COM 缓存（IVirtualDesktopManager），杜绝退出期崩溃
void ReleaseThreadComCache();
// Reuse the existing hover timer; no window enumeration or synchronous provider call.
void RefreshRecentHint() noexcept;
}  // namespace FullscreenDetector
