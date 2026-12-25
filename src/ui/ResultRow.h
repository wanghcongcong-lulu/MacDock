#pragma once
namespace result_row {
// 悬停、按下、松开与右键共用绘制边界。排除阴影、滚动条、行间距与页脚。
struct Grid {
    float left, right, top, stride, height;
    int visible;
    int Hit(float x, float y) const {
        if (x < left || x >= right || y < top || stride <= 0 || y >= top + stride * visible) return -1;
        const auto slot = static_cast<int>((y - top) / stride);
        return y - top - slot * stride < height ? slot : -1;
    }
};
} // namespace result_row
