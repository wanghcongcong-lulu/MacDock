#pragma once
// 小组件布局变更检测：设置/图库写回配置时决定是否重建宿主窗口。
// 任何影响窗口边界、命中区或渲染内容来源的字段（含尺寸与提供方）都必须参与比较。

#include <cmath>
#include <vector>

#include "app/Config.h"

namespace widget_gallery {

inline bool WidgetLayoutChanged(const std::vector<WidgetConfig>& a, const std::vector<WidgetConfig>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        const WidgetConfig& l = a[i];
        const WidgetConfig& r = b[i];
        if (l.id != r.id || l.type != r.type || l.enabled != r.enabled || l.transparent != r.transparent ||
            l.stackId != r.stackId || l.stackOrder != r.stackOrder || l.size != r.size ||
            l.provider != r.provider || std::fabs(l.x - r.x) > 1.0f || std::fabs(l.y - r.y) > 1.0f) {
            return true;
        }
    }
    return false;
}

}  // namespace widget_gallery
