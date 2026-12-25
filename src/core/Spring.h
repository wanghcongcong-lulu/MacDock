#pragma once

#include <algorithm>
#include <cmath>

#include "core/MathUtil.h"

// 弹簧参数（单位质量）。
struct SpringParams {
    float stiffness = 300.0f;
    float damping = 30.0f;

    // response：无阻尼振荡周期（秒），越小越"跟手"；
    // dampingRatio：阻尼比，1 = 临界阻尼（无回弹），< 1 带轻微回弹。
    // 与 SwiftUI 的 spring(response:dampingFraction:) 语义一致。
    static SpringParams FromResponse(float response, float dampingRatio) {
        const float omega = 2.0f * mathx::kPi / std::max(response, 0.01f);
        return {omega * omega, 2.0f * dampingRatio * omega};
    }
};

// 基于 Delta Time 的弹簧：固定最大子步长的半隐式欧拉积分，
// 因此在 60Hz / 144Hz / 240Hz 下得到完全一致的运动轨迹。
struct Spring {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;

    void Snap(float v) {
        const float safe = std::isfinite(v) ? v : 0.0f;
        value = target = safe;
        velocity = 0.0f;
    }

    bool IsSettled(float epsilon) const {
        if (!std::isfinite(value) || !std::isfinite(velocity) || !std::isfinite(target)) {
            return false;
        }
        const float eps = (std::isfinite(epsilon) && epsilon >= 0.0f) ? epsilon : 1e-4f;
        return std::fabs(value - target) <= eps && std::fabs(velocity) <= eps * 10.0f;
    }

    // 返回 true 表示仍在运动。
    bool Step(float dt, const SpringParams& p, float epsilon) {
        // P1-2 防护：任意状态/参数出现 NaN/Inf 时立刻吸附到有限目标并返回静止，杜绝主循环永久空转！
        if (!std::isfinite(value) || !std::isfinite(velocity) || !std::isfinite(target) ||
            !std::isfinite(p.stiffness) || !std::isfinite(p.damping)) {
            const float safeTarget = std::isfinite(target) ? target : 0.0f;
            value = safeTarget;
            target = safeTarget;
            velocity = 0.0f;
            return false;
        }
        const float eps = (std::isfinite(epsilon) && epsilon >= 0.0f) ? epsilon : 1e-4f;
        if (IsSettled(eps)) {
            value = target;
            velocity = 0.0f;
            return false;
        }
        if (!std::isfinite(dt) || dt <= 0.0f) {
            return true;
        }
        const float clampedDt = std::min(dt, 0.25f);
        constexpr float kMaxSubStep = 1.0f / 480.0f;
        const int steps = std::max(1, static_cast<int>(std::ceil(clampedDt / kMaxSubStep)));
        const float h = clampedDt / static_cast<float>(steps);
        for (int i = 0; i < steps; ++i) {
            const float accel = -p.stiffness * (value - target) - p.damping * velocity;
            velocity += accel * h;
            value += velocity * h;
            if (!std::isfinite(value) || !std::isfinite(velocity)) {
                value = target;
                velocity = 0.0f;
                return false;
            }
        }
        if (IsSettled(eps)) {
            value = target;
            velocity = 0.0f;
            return false;
        }
        return true;
    }
};
