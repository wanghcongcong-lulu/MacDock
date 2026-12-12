#pragma once

#include <cstddef>
#include <vector>

// 小组件中心（图库）列表的行布局与命中：行坐标相对列表顶部，命中输入为窗口局部 DIP。
// 绘制与命中共用同一份几何，并且只在列表视口内命中，被裁掉的行不可点。
namespace gallery_layout {

constexpr float kWidthDip = 560.0f;
constexpr float kMarginDip = 20.0f;
constexpr float kListTopDip = 172.0f;
constexpr float kFooterHDip = 88.0f;
constexpr float kRowHDip = 86.0f;
constexpr float kRowGapDip = 8.0f;
constexpr float kChipLeftDip = 90.0f;
constexpr float kChipTopDip = 56.0f;
constexpr float kChipWDip = 56.0f;
constexpr float kChipHDip = 22.0f;
constexpr float kChipStepDip = 62.0f;
constexpr float kAddLeftInsetDip = 160.0f;
constexpr float kAddRightInsetDip = 24.0f;
constexpr float kAddTopDip = 28.0f;
constexpr float kAddHDip = 32.0f;

struct Rect {
    float l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
    bool Contains(float x, float y) const { return x >= l && x <= r && y >= t && y <= b; }
};

struct Row {
    Rect row;
    std::vector<Rect> chips;
    Rect add;
};

inline std::vector<Row> Rows(const std::vector<std::size_t>& chipCounts) {
    std::vector<Row> rows;
    rows.reserve(chipCounts.size());
    float y = 0.0f;
    for (std::size_t count : chipCounts) {
        Row r;
        r.row = {kMarginDip, y, kWidthDip - kMarginDip, y + kRowHDip};
        float chipX = kChipLeftDip;
        for (std::size_t k = 0; k < count; ++k) {
            r.chips.push_back({chipX, y + kChipTopDip, chipX + kChipWDip, y + kChipTopDip + kChipHDip});
            chipX += kChipStepDip;
        }
        r.add = {kWidthDip - kAddLeftInsetDip, y + kAddTopDip, kWidthDip - kAddRightInsetDip, y + kAddTopDip + kAddHDip};
        rows.push_back(std::move(r));
        y += kRowHDip + kRowGapDip;
    }
    return rows;
}

inline float ContentH(const std::vector<Row>& rows) {
    return static_cast<float>(rows.size()) * (kRowHDip + kRowGapDip);
}

inline float ListBottom(float winH) { return winH - kFooterHDip; }

enum class HitKind { None, Row, Chip, Add };

struct Hit {
    int entry = -1;
    HitKind kind = HitKind::None;
    int chip = -1;
};

// x/y：窗口局部 DIP；scroll：列表已滚动的 DIP。
inline Hit HitTest(const std::vector<Row>& rows, float x, float y, float scroll, float winH) {
    if (y < kListTopDip || y > ListBottom(winH)) return {};
    const float ly = y - kListTopDip + scroll;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        if (!r.row.Contains(x, ly)) continue;
        Hit h;
        h.entry = static_cast<int>(i);
        h.kind = HitKind::Row;
        for (std::size_t k = 0; k < r.chips.size(); ++k) {
            if (r.chips[k].Contains(x, ly)) {
                h.kind = HitKind::Chip;
                h.chip = static_cast<int>(k);
                return h;
            }
        }
        if (r.add.Contains(x, ly)) h.kind = HitKind::Add;
        return h;
    }
    return {};
}

}  // namespace gallery_layout
