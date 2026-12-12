#pragma once
// 统一通知中心面板的纯几何：固定顶部头卡 + 统一滚动内容（按应用分组的通知行在上、双列小组件网格在下）
// + 固定底栏（「编辑小组件」/ 编辑态「添加小组件」）。
// 绘制、通知裁剪与指针命中共用同一套滚动坐标：内容坐标 y=0 对应 viewportTop，屏幕 y = viewportTop + 内容 y - scroll。
// 不依赖窗口、GPU 或配置，便于单测。

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "widgets/WidgetCardLayout.h"
#include "widgets/WidgetGallery.h"

namespace panel_layout {

using widget_card_layout::RectDip;

constexpr float kMarginDip = 14.0f;
constexpr float kHeaderBottomDip = 92.0f;   // 头卡 14..82 + 10 间距
constexpr float kFooterHDip = 52.0f;        // 底栏按钮 30 高 + 上下留白
constexpr float kFooterBtnWDip = 120.0f;
constexpr float kRowGapDip = 8.0f;          // 与 notif_layout::kCardGapDip 一致
constexpr float kSectionGapDip = 16.0f;     // 通知区与组件网格之间
constexpr float kGridGapDip = 10.0f;
constexpr float kEmptyHintHDip = 36.0f;     // 零通知时的一行提示
constexpr float kRemoveBadgeOutDip = 10.0f; // 编辑态移除徽标：以组件左上角为中心向外/向内的命中范围
constexpr float kRemoveBadgeInDip = 12.0f;

// ---- 按应用分组 ----
struct Group {
    std::wstring app;        // 空串表示未知来源（显示为「系统通知」）
    std::vector<int> items;  // 原始列表下标，保持新→旧
};

// 输入为已按新→旧排序的通知应用名；组的顺序取各组最新一条出现的先后。
inline std::vector<Group> GroupByApp(const std::vector<std::wstring>& appNames) {
    std::vector<Group> out;
    for (int i = 0; i < static_cast<int>(appNames.size()); ++i) {
        auto it = std::find_if(out.begin(), out.end(), [&](const Group& g) { return g.app == appNames[i]; });
        if (it == out.end()) {
            out.push_back({appNames[i], {i}});
        } else {
            it->items.push_back(i);
        }
    }
    return out;
}

// 一行：组头（展开时的「应用名 · 收起」）或一条通知。
struct Row {
    bool header = false;
    int group = 0;
    int item = -1;       // 通知下标；组头为 -1
    int stackCount = 0;  // 收起的堆叠显示条数（>1 才有），否则 0
};

inline std::vector<Row> BuildRows(const std::vector<Group>& groups, const std::vector<std::wstring>& expandedApps) {
    std::vector<Row> rows;
    for (int g = 0; g < static_cast<int>(groups.size()); ++g) {
        const Group& grp = groups[g];
        if (grp.items.empty()) continue;
        const bool multi = grp.items.size() > 1;
        const bool expanded =
            multi && std::find(expandedApps.begin(), expandedApps.end(), grp.app) != expandedApps.end();
        if (expanded) {
            rows.push_back({true, g, -1, 0});
            for (int idx : grp.items) rows.push_back({false, g, idx, 0});
        } else {
            rows.push_back({false, g, grp.items.front(), multi ? static_cast<int>(grp.items.size()) : 0});
        }
    }
    return rows;
}

constexpr float kGroupHeaderHDip = 28.0f;  // 展开组的「应用名 · 收起」行
constexpr float kStackPeekDip = 8.0f;      // 收起堆叠在最新卡片下方露出的层叠条

// itemCardH 按通知下标给出单卡高度。
inline std::vector<float> RowHeights(const std::vector<Row>& rows, const std::vector<float>& itemCardH) {
    std::vector<float> out;
    out.reserve(rows.size());
    for (const Row& r : rows) {
        if (r.header) {
            out.push_back(kGroupHeaderHDip);
            continue;
        }
        const float h = (r.item >= 0 && r.item < static_cast<int>(itemCardH.size())) ? itemCardH[r.item] : 0.0f;
        out.push_back(r.stackCount > 1 ? h + kStackPeekDip : h);
    }
    return out;
}

// 通知所在行；收起时被遮住的条目映射到其组的堆叠行；找不到返回 -1。
inline int RowOfItem(const std::vector<Group>& groups, const std::vector<Row>& rows, int item) {
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        if (!rows[i].header && rows[i].item == item) return i;
    }
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const Row& r = rows[i];
        if (r.header || r.stackCount <= 1 || r.group < 0 || r.group >= static_cast<int>(groups.size())) continue;
        const auto& items = groups[r.group].items;
        if (std::find(items.begin(), items.end(), item) != items.end()) return i;
    }
    return -1;
}

// ---- 面板布局 ----
struct Layout {
    float panelW = 0.0f;
    float panelH = 0.0f;
    bool editing = false;
    float viewportTop = kHeaderBottomDip;
    float viewportBottom = 0.0f;
    std::vector<float> rowY;  // 内容坐标
    std::vector<float> rowH;
    bool showEmptyHint = false;
    RectDip emptyHint;              // x 为面板坐标，y 为内容坐标
    std::vector<RectDip> widgets;   // 同上
    float contentH = 0.0f;
    float maxScroll = 0.0f;
    RectDip editBtn;  // 面板坐标，不随滚动
    RectDip addBtn;   // 仅编辑态有效
};

inline Layout Compute(float panelW, float panelH, const std::vector<float>& rowHeights,
                      const std::vector<widget_gallery::WidgetSize>& sizes, bool editing) {
    Layout L;
    L.panelW = panelW;
    L.panelH = panelH;
    L.editing = editing;
    L.viewportBottom = std::max(L.viewportTop + 1.0f, panelH - kFooterHDip);
    const float left = kMarginDip;
    const float right = panelW - kMarginDip;

    float y = 0.0f;
    if (rowHeights.empty()) {
        L.showEmptyHint = true;
        L.emptyHint = {left, 0.0f, right, kEmptyHintHDip};
        y = kEmptyHintHDip;
    } else {
        for (size_t i = 0; i < rowHeights.size(); ++i) {
            if (i > 0) y += kRowGapDip;
            L.rowY.push_back(y);
            L.rowH.push_back(rowHeights[i]);
            y += rowHeights[i];
        }
    }

    if (!sizes.empty()) {
        const float gridTop = y + kSectionGapDip;
        const auto grid = widget_gallery::Grid(sizes, static_cast<int>(right - left), static_cast<int>(kGridGapDip));
        for (const auto& g : grid) {
            const RectDip r{left + g.x, gridTop + g.y, left + g.x + g.w, gridTop + g.y + g.h};
            L.widgets.push_back(r);
            y = std::max(y, r.b);
        }
    }
    L.contentH = y;
    L.maxScroll = std::max(0.0f, L.contentH - (L.viewportBottom - L.viewportTop));

    const float btnT = panelH - 44.0f;
    const float btnB = panelH - 14.0f;
    L.editBtn = {right - kFooterBtnWDip, btnT, right, btnB};
    if (editing) L.addBtn = {left, btnT, left + kFooterBtnWDip, btnB};
    return L;
}

inline float ClampScroll(const Layout& L, float scroll) { return std::clamp(scroll, 0.0f, L.maxScroll); }

// 分组展开/收起后保持锚点行在屏幕上的位置不跳：scroll 随锚点行内容坐标的位移同步，再按新范围夹紧。
// 任一锚点下标无效时只夹紧。
inline float AnchorScroll(const Layout& before, int beforeRow, const Layout& after, int afterRow, float scroll) {
    const bool valid = beforeRow >= 0 && beforeRow < static_cast<int>(before.rowY.size()) && afterRow >= 0 &&
                       afterRow < static_cast<int>(after.rowY.size());
    const float shifted = valid ? scroll + (after.rowY[afterRow] - before.rowY[beforeRow]) : scroll;
    return ClampScroll(after, shifted);
}

enum HitKind { HitNone = 0, HitRow, HitWidget, HitWidgetRemove, HitEdit, HitAdd, HitEmptyHint };

struct Hit {
    HitKind kind = HitNone;
    int index = -1;
    float localX = 0.0f;  // 相对命中对象左上角
    float localY = 0.0f;
};

inline bool Contains(const RectDip& r, float x, float y) { return x >= r.l && x <= r.r && y >= r.t && y <= r.b; }

inline RectDip RemoveBadge(const RectDip& w) {
    return {w.l - kRemoveBadgeOutDip, w.t - kRemoveBadgeOutDip, w.l + kRemoveBadgeInDip, w.t + kRemoveBadgeInDip};
}

// x/y 为面板坐标；scroll 为当前（已夹紧的）滚动量。
inline Hit HitTest(const Layout& L, float x, float y, float scroll) {
    if (Contains(L.editBtn, x, y)) return {HitEdit, -1, x - L.editBtn.l, y - L.editBtn.t};
    if (L.editing && Contains(L.addBtn, x, y)) return {HitAdd, -1, x - L.addBtn.l, y - L.addBtn.t};
    if (y < L.viewportTop || y > L.viewportBottom) return {};
    const float cy = y - L.viewportTop + scroll;
    if (L.editing) {
        for (int i = 0; i < static_cast<int>(L.widgets.size()); ++i) {
            if (Contains(RemoveBadge(L.widgets[i]), x, cy)) return {HitWidgetRemove, i, 0.0f, 0.0f};
        }
    }
    for (int i = 0; i < static_cast<int>(L.widgets.size()); ++i) {
        const RectDip& w = L.widgets[i];
        if (Contains(w, x, cy)) return {HitWidget, i, x - w.l, cy - w.t};
    }
    const float left = kMarginDip;
    const float right = L.panelW - kMarginDip;
    if (x >= left && x <= right) {
        for (int i = 0; i < static_cast<int>(L.rowY.size()); ++i) {
            if (cy >= L.rowY[i] && cy <= L.rowY[i] + L.rowH[i]) return {HitRow, i, x - left, cy - L.rowY[i]};
        }
    }
    if (L.showEmptyHint && Contains(L.emptyHint, x, cy)) return {HitEmptyHint, -1, x - L.emptyHint.l, cy - L.emptyHint.t};
    return {};
}

// ---- 编辑态键盘操作 ----
enum Dir { DirLeft = 0, DirRight, DirUp, DirDown };

// 键盘选择相邻组件：左右按阅读顺序（下标 ±1）；上下取上一行/下一行中垂直间距最小、其次水平中心最近者，
// 并列取较小下标。index 无效时选第一张；没有组件或该方向没有组件返回 -1。
inline int Neighbor(const Layout& L, int index, Dir dir) {
    const int n = static_cast<int>(L.widgets.size());
    if (n == 0) return -1;
    if (index < 0 || index >= n) return 0;
    if (dir == DirLeft) return index > 0 ? index - 1 : -1;
    if (dir == DirRight) return index + 1 < n ? index + 1 : -1;
    constexpr float kEps = 0.5f;
    const RectDip& cur = L.widgets[index];
    const float cx = (cur.l + cur.r) * 0.5f;
    int best = -1;
    float bestV = 0.0f, bestH = 0.0f;
    for (int j = 0; j < n; ++j) {
        if (j == index) continue;
        const RectDip& w = L.widgets[j];
        float v = 0.0f;
        if (dir == DirDown) {
            if (w.t < cur.b - kEps) continue;
            v = w.t - cur.b;
        } else {
            if (w.b > cur.t + kEps) continue;
            v = cur.t - w.b;
        }
        const float h = std::abs((w.l + w.r) * 0.5f - cx);
        if (best < 0 || v < bestV - kEps || (std::abs(v - bestV) <= kEps && h < bestH - kEps)) {
            best = j;
            bestV = v;
            bestH = h;
        }
    }
    return best;
}

// 让下标 index 的组件完整进入视口所需的滚动量（已夹紧）；比视口高时优先对齐顶部。index 无效只夹紧。
inline float RevealScroll(const Layout& L, int index, float scroll) {
    if (index < 0 || index >= static_cast<int>(L.widgets.size())) return ClampScroll(L, scroll);
    const RectDip& w = L.widgets[index];
    const float viewH = L.viewportBottom - L.viewportTop;
    if (w.b > scroll + viewH) scroll = w.b - viewH;
    if (w.t < scroll) scroll = w.t;
    return ClampScroll(L, scroll);
}

// 把 from 处元素移到 to（移动后它位于 to）；下标无效或相同返回 false 且不改动。
template <class T>
inline bool MoveElement(std::vector<T>& v, int from, int to) {
    const int n = static_cast<int>(v.size());
    if (from < 0 || to < 0 || from >= n || to >= n || from == to) return false;
    T moved = std::move(v[from]);
    v.erase(v.begin() + from);
    v.insert(v.begin() + to, std::move(moved));
    return true;
}

// 拖动重排落点：x 为面板坐标、y 为内容坐标；落在组件内取该组件，否则取中心最近者；无组件返回 -1。
inline int DropIndex(const Layout& L, float x, float contentY) {
    int best = -1;
    float bestD = 0.0f;
    for (int i = 0; i < static_cast<int>(L.widgets.size()); ++i) {
        const RectDip& w = L.widgets[i];
        if (Contains(w, x, contentY)) return i;
        const float dx = x - (w.l + w.r) * 0.5f;
        const float dy = contentY - (w.t + w.b) * 0.5f;
        const float d = dx * dx + dy * dy;
        if (best < 0 || d < bestD) {
            best = i;
            bestD = d;
        }
    }
    return best;
}

}  // namespace panel_layout
