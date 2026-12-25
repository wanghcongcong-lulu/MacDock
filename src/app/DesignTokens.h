#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>

// macOS Human Interface Guidelines (HIG) 设计令牌与无障碍工具集：
// • 统一字阶、8pt 网格间距、圆角阶梯、控件基准尺寸与标准缓动曲线，逐步收敛跨模块碎片化魔数；
// • 提供进程级缓存的系统「减弱动态效果 (Reduce Motion)」查询接口，并在 WM_SETTINGCHANGE 时即时刷新。
namespace mac_hig {

// ---- 1. 字号阶梯（逻辑 DIP，与 macOS Dynamic Type 语义对齐） ----
namespace type {
inline constexpr float caption2 = 11.0f;    // 辅助徽章 / 脚标
inline constexpr float caption = 12.0f;     // 次级说明 / 状态提示
inline constexpr float body = 13.0f;        // 标准正文 / 菜单项 / 设置行主标题
inline constexpr float callout = 14.0f;     // 分组标题 / 按钮强调
inline constexpr float headline = 15.0f;    // 卡片标题 / 导航项
inline constexpr float title3 = 17.0f;      // 面板副标题
inline constexpr float title2 = 20.0f;      // 面板主标题
inline constexpr float title1 = 22.0f;      // 引导/页眉标题
inline constexpr float largeTitle = 26.0f;  // 巨型标题
}  // namespace type

// ---- 2. 8pt 网格间距阶梯（逻辑 DIP） ----
namespace space {
inline constexpr float xxs = 2.0f;
inline constexpr float xs = 4.0f;
inline constexpr float sm = 6.0f;
inline constexpr float md = 8.0f;
inline constexpr float lg = 12.0f;
inline constexpr float xl = 16.0f;
inline constexpr float xxl = 20.0f;
inline constexpr float xxxl = 24.0f;
}  // namespace space

// ---- 3. 圆角阶梯（逻辑 DIP） ----
namespace radius {
inline constexpr float control = 6.0f;   // 按钮 / 输入框 / 下拉项
inline constexpr float card = 8.0f;      // 内部小卡片
inline constexpr float item = 10.0f;     // 列表选中块
inline constexpr float menu = 12.0f;     // 上下文菜单 / 轻浮层（macOS 12pt）
inline constexpr float panel = 12.0f;    // 控制中心 / 通知中心 / 面板壳体
inline constexpr float sheet = 14.0f;    // 独立设置窗 / 对话框
inline constexpr float pill = 999.0f;    // 全圆角胶囊
}  // namespace radius

// ---- 4. 控件与菜单度量（逻辑 DIP） ----
namespace control {
inline constexpr float switchWidth = 38.0f;
inline constexpr float switchHeight = 22.0f;
inline constexpr float buttonHeight = 28.0f;
inline constexpr float iconSmall = 14.0f;
inline constexpr float iconMedium = 18.0f;
inline constexpr float iconLarge = 24.0f;
}  // namespace control

namespace menu {
inline constexpr float cornerRadius = radius::menu;  // 12.0 DIP
inline constexpr float padX = 5.0f;
inline constexpr float padY = 5.0f;
inline constexpr float rowHeight = 27.0f;
inline constexpr float sepHeight = 9.0f;
inline constexpr float checkCol = 18.0f;
inline constexpr float maxHeight = 415.0f;
inline constexpr float minWidth = 168.0f;
inline constexpr float maxWidth = 325.0f;
inline constexpr float textSize = type::body;  // 13.0 DIP (= macOS 菜单正文)
}  // namespace menu

// ---- 5. 无障碍：系统「减弱动态效果 (Reduce Motion)」 ----
namespace a11y {

namespace detail {
inline std::atomic<int>& ReducedMotionCache() {
    // -1 = 未初始化，0 = 允许动态效果，1 = 减弱动态效果
    static std::atomic<int> s_state{-1};
    return s_state;
}

inline std::atomic<int>& ReducedMotionTestOverride() {
    // -1 = 无覆盖（跟随系统），0 = 强制关闭，1 = 强制开启（仅单测用）
    static std::atomic<int> s_override{-1};
    return s_override;
}

inline bool QuerySystemReducedMotion() {
    BOOL clientAreaAnim = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAreaAnim, 0)) {
        return false;
    }
    return clientAreaAnim == FALSE;
}
}  // namespace detail

// 刷新缓存（在 WM_SETTINGCHANGE 时调用，保证系统切换“动画效果”即时生效）
inline void Refresh() {
    const bool reduced = detail::QuerySystemReducedMotion();
    detail::ReducedMotionCache().store(reduced ? 1 : 0, std::memory_order_release);
}

// 查询系统是否要求「减弱动态效果」
inline bool ReducedMotion() {
    const int ov = detail::ReducedMotionTestOverride().load(std::memory_order_acquire);
    if (ov >= 0) return ov != 0;
    int cached = detail::ReducedMotionCache().load(std::memory_order_acquire);
    if (cached < 0) {
        const bool reduced = detail::QuerySystemReducedMotion();
        cached = reduced ? 1 : 0;
        detail::ReducedMotionCache().store(cached, std::memory_order_release);
    }
    return cached != 0;
}

// 单元测试专用覆盖（传入 -1 恢复系统实时状态）
inline void SetTestOverride(int state) {
    detail::ReducedMotionTestOverride().store(state, std::memory_order_release);
}

}  // namespace a11y

// ---- 6. macOS 标准动效曲线（Cubic Bezier 求解器 + 减动效幅度缩放） ----
namespace motion {

struct CubicBezier {
    float x1;
    float y1;
    float x2;
    float y2;

    float SampleX(float u) const {
        const float iu = 1.0f - u;
        return 3.0f * iu * iu * u * x1 + 3.0f * iu * u * u * x2 + u * u * u;
    }

    float SampleY(float u) const {
        const float iu = 1.0f - u;
        return 3.0f * iu * iu * u * y1 + 3.0f * iu * u * u * y2 + u * u * u;
    }

    float SampleDX(float u) const {
        const float iu = 1.0f - u;
        return 3.0f * iu * iu * x1 + 6.0f * iu * u * (x2 - x1) + 3.0f * u * u * (1.0f - x2);
    }

    float Evaluate(float t) const {
        if (!std::isfinite(t)) return 1.0f;
        const float x = std::clamp(t, 0.0f, 1.0f);
        if (x <= 0.0f) return 0.0f;
        if (x >= 1.0f) return 1.0f;
        float u = x;
        for (int i = 0; i < 6; ++i) {
            const float dx = SampleDX(u);
            if (std::fabs(dx) < 1e-5f) break;
            const float err = SampleX(u) - x;
            if (std::fabs(err) < 1e-5f) break;
            u = std::clamp(u - err / dx, 0.0f, 1.0f);
        }
        return std::clamp(SampleY(u), 0.0f, 1.0f);
    }
};

// Apple CoreAnimation / SwiftUI 常用 4 条标准曲线
inline constexpr CubicBezier easeOutStandard{0.22f, 1.00f, 0.36f, 1.00f};
inline constexpr CubicBezier easeInOutStandard{0.42f, 0.00f, 0.58f, 1.00f};
inline constexpr CubicBezier easeOutDecel{0.00f, 0.00f, 0.20f, 1.00f};
inline constexpr CubicBezier easeInAccel{0.40f, 0.00f, 1.00f, 1.00f};

// 减弱动态效果开启时将位移幅度收敛为 0（仅保留平滑透明度过渡）
inline float TravelScale() {
    return a11y::ReducedMotion() ? 0.0f : 1.0f;
}

inline float ScaleDuration(float normalSec, float reducedSec = 0.16f) {
    if (!std::isfinite(normalSec)) return reducedSec;
    return a11y::ReducedMotion() ? std::min(normalSec, reducedSec) : normalSec;
}

}  // namespace motion

}  // namespace mac_hig
