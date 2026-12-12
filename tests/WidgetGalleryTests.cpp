#include "widgets/WidgetGallery.h"
#include "widgets/WidgetCardLayout.h"
#include "widgets/PanelLayout.h"
#include "widgets/GalleryLayout.h"
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace widget_gallery;
static void check(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
static bool near(float a, float b) { return std::fabs(a - b) < 0.01f; }
static bool inside(const widget_card_layout::RectDip& r, float w, float h) {
    return r.l >= 0.0f && r.t >= 0.0f && r.r <= w && r.b <= h && r.l < r.r && r.t < r.b;
}
static void ClockLayoutTests() {
    using namespace widget_card_layout;
    // 原生 280×134：与旧桌面绘制逐像素一致
    const ClockLayout n = Clock(280.0f, 134.0f, 14.0f);
    check(near(n.cx, 62.0f) && near(n.cy, 67.0f) && near(n.radius, 43.0f) && near(n.scale, 1.0f), "native dial unchanged");
    check(n.showDigital && n.showPeriod && near(n.time.l, 116.0f) && near(n.time.t, 38.0f) && near(n.time.r, 266.0f) &&
              near(n.time.b, 82.0f) && near(n.period.l, 118.0f) && near(n.datePill.t, 88.0f) && near(n.datePill.r, 264.0f),
          "native text column unchanged");
    // 小号 132×132：只有居中表盘 + 底部日期
    const ClockLayout s = Clock(132.0f, 132.0f, 14.0f);
    check(!s.showDigital && !s.showPeriod && near(s.cx, 66.0f), "small clock is dial only");
    check(s.cx - s.radius >= 8.0f && s.cx + s.radius <= 124.0f && s.cy - s.radius >= 8.0f, "small dial inside card");
    check(inside(s.date, 132.0f, 132.0f) && s.date.t >= s.cy + s.radius, "small date below dial");
    // 中号 280×132：左表盘，右侧数字列
    const ClockLayout m = Clock(280.0f, 132.0f, 14.0f);
    check(m.showDigital && m.cy + m.radius <= 128.0f && m.cy - m.radius >= 4.0f, "medium dial fits height");
    check(m.time.l >= m.cx + m.radius && inside(m.time, 280.0f, 132.0f) && inside(m.datePill, 280.0f, 132.0f), "medium text right of dial");
    // 大号 280×280：上方大表盘，下方数字时间与日期胶囊
    const ClockLayout l = Clock(280.0f, 280.0f, 14.0f);
    check(l.showDigital && near(l.cx, 140.0f) && l.radius > 60.0f && l.scale > 1.4f, "large dial grows");
    check(l.time.t >= l.cy + l.radius && inside(l.time, 280.0f, 280.0f) && inside(l.datePill, 280.0f, 280.0f) &&
              l.datePill.t >= l.time.b,
          "large text stacked below dial");
}
static void CalendarLayoutTests() {
    using namespace widget_card_layout;
    // 原生 280×214：与旧桌面月历逐像素一致
    const CalendarLayout n = Calendar(280.0f, 214.0f, 14.0f, 5);
    check(!n.dayMode && n.hasNav && !n.showLunarInCells && !n.compact, "native calendar is plain month");
    check(near(n.header.l, 18.0f) && near(n.header.t, 14.0f) && near(n.header.r, 212.0f) && near(n.header.b, 36.0f) &&
              near(n.prev.l, 216.0f) && near(n.prev.r, 240.0f) && near(n.next.l, 242.0f) && near(n.next.r, 266.0f),
          "native header unchanged");
    check(near(n.gridLeft, 14.0f) && near(n.gridTop, 60.0f) && near(n.rowH, 24.5f) && near(n.colW, 250.0f / 7.0f) &&
              near(n.weekdayTop, 40.0f) && near(n.weekdayBottom, 58.0f),
          "native grid unchanged");
    // 小号 132×132：今日卡（星期 + 大号日期 + 农历 + 节日/节气），无翻月
    const CalendarLayout s = Calendar(132.0f, 132.0f, 14.0f, 6);
    check(s.dayMode && !s.hasNav, "small calendar is today card");
    check(inside(s.weekday, 132.0f, 132.0f) && inside(s.dayNumber, 132.0f, 132.0f) && inside(s.lunar, 132.0f, 132.0f) &&
              inside(s.festival, 132.0f, 132.0f) && s.dayNumber.t >= s.weekday.t && s.lunar.t >= s.dayNumber.b - 0.01f &&
              s.festival.t >= s.lunar.b - 0.01f,
          "small today card stacked");
    check(CalendarHit(s, 66.0f, 20.0f) == 0, "small calendar has no nav hit");
    // 中号 280×132：左今日信息 + 右紧凑月历（6 行也装得下）
    const CalendarLayout m = Calendar(280.0f, 132.0f, 14.0f, 6);
    check(!m.dayMode && m.hasNav && m.compact && m.todayPanel, "medium calendar = today + compact month");
    check(m.dayNumber.r <= m.gridLeft && m.gridTop + 6.0f * m.rowH <= 128.0f && m.gridLeft + 7.0f * m.colW <= 266.01f &&
              inside(m.prev, 280.0f, 132.0f) && inside(m.next, 280.0f, 132.0f) && inside(m.lunar, 280.0f, 132.0f),
          "medium month fits");
    // 大号 280×280：完整月历，格内显示农历/节气
    const CalendarLayout l = Calendar(280.0f, 280.0f, 14.0f, 6);
    check(!l.dayMode && l.hasNav && l.showLunarInCells && l.rowH >= 30.0f && l.gridTop + 6.0f * l.rowH <= 272.0f,
          "large month with lunar cells");
    // 翻月命中：按布局矩形（含 2 DIP 容差）
    for (const CalendarLayout* c : {&n, &m, &l}) {
        check(CalendarHit(*c, (c->prev.l + c->prev.r) * 0.5f, (c->prev.t + c->prev.b) * 0.5f) == -1, "prev hit");
        check(CalendarHit(*c, (c->next.l + c->next.r) * 0.5f, (c->next.t + c->next.b) * 0.5f) == 1, "next hit");
        check(CalendarHit(*c, c->gridLeft + 2.0f, c->gridTop + 2.0f) == 0, "grid is not nav");
    }
    check(CalendarRows(0, 31) == 5 && CalendarRows(6, 31) == 6 && CalendarRows(0, 28) == 4, "month row count");
}
static void MusicLayoutTests() {
    using namespace widget_card_layout;
    // 原生 280×144：逐像素保持旧桌面外观与命中区
    const MusicLayout n = Music(280.0f, 144.0f, 14.0f);
    check(n.showText && n.showLyric && n.hasControls, "native music has text and controls");
    check(near(n.cx, 46.0f) && near(n.cy, 50.0f) && near(n.radius, 26.0f) && near(n.holeRadius, 7.5f), "native disc unchanged");
    check(near(n.title.l, 82.0f) && near(n.title.t, 22.0f) && near(n.title.r, 266.0f) && near(n.title.b, 44.0f) &&
              near(n.lyric.t, 48.0f) && near(n.lyric.b, 74.0f),
          "native text unchanged");
    check(near(n.bar.l, 18.0f) && near(n.bar.t, 96.0f) && near(n.bar.r, 264.0f) && near(n.bar.b, 132.0f) &&
              near(n.btnY, 114.0f) && near(n.btnStep, 246.0f * 0.27f),
          "native control bar unchanged");
    check(MusicHit(n, 30.0f, 114.0f) == MusicPrev && MusicHit(n, 141.0f, 114.0f) == MusicToggle &&
              MusicHit(n, 250.0f, 114.0f) == MusicNext && MusicHit(n, 141.0f, 136.0f) == MusicToggle &&
              MusicHit(n, 141.0f, 93.0f) == MusicNone && MusicHit(n, 141.0f, 137.0f) == MusicNone &&
              MusicHit(n, 60.0f, 50.0f) == MusicNone,
          "native music hit zones");
    // 小号 132×132：封面 + 播放状态，无控制条
    const MusicLayout s = Music(132.0f, 132.0f, 14.0f);
    check(!s.hasControls && !s.showLyric && s.showText && near(s.cx, 66.0f), "small music is cover only");
    check(s.cy - s.radius >= 0.0f && s.title.t >= s.cy + s.radius && inside(s.title, 132.0f, 132.0f), "small title below cover");
    check(MusicHit(s, 66.0f, 66.0f) == MusicNone, "small music has no control hits");
    // 中号 280×132：封面左、曲名歌手右、可点击控制条
    const MusicLayout m = Music(280.0f, 132.0f, 14.0f);
    check(m.hasControls && m.showLyric && m.title.l >= m.cx + m.radius && inside(m.title, 280.0f, 132.0f) &&
              inside(m.lyric, 280.0f, 132.0f) && inside(m.bar, 280.0f, 132.0f) && m.bar.t >= m.lyric.b,
          "medium music fits");
    check(MusicHit(m, (m.bar.l + m.bar.r) * 0.5f, m.btnY) == MusicToggle, "medium toggle hit");
    // 大号 280×280：大封面居中，文字与控制条在下
    const MusicLayout l = Music(280.0f, 280.0f, 14.0f);
    check(l.hasControls && l.radius >= 50.0f && near(l.cx, 140.0f) && l.title.t >= l.cy + l.radius &&
              l.bar.t >= l.lyric.b && inside(l.bar, 280.0f, 280.0f),
          "large music stacks cover, text, controls");
}
static void NoteHeaderTests() {
    using namespace widget_card_layout;
    // 原生 280×174：标题与按钮逐像素保持
    const NoteHeaderLayout n = NoteHeader(280.0f, 14.0f, false);
    check(!n.compact && n.showTitle && near(n.title.l, 16.0f) && near(n.title.r, 190.0f) && near(n.editBtn.l, 194.0f) &&
              near(n.editBtn.r, 266.0f) && near(n.editBtn.t, 11.0f) && near(n.editBtn.b, 33.0f),
          "native note header unchanged");
    const NoteHeaderLayout ne = NoteHeader(280.0f, 14.0f, true);
    check(ne.showTitle && near(ne.title.r, 166.0f) && near(ne.clearBtn.l, 170.0f) && near(ne.clearBtn.r, 214.0f) &&
              near(ne.doneBtn.l, 218.0f) && near(ne.doneBtn.r, 266.0f),
          "native note editing header unchanged");
    // 小号 132：短标题 + 窄编辑按钮；编辑态隐藏标题，保留清空/完成
    const NoteHeaderLayout s = NoteHeader(132.0f, 14.0f, false);
    check(s.compact && s.showTitle && s.title.r <= s.editBtn.l && s.title.r - s.title.l >= 40.0f &&
              inside(s.editBtn, 132.0f, 132.0f),
          "small note header fits");
    const NoteHeaderLayout se = NoteHeader(132.0f, 14.0f, true);
    check(se.compact && !se.showTitle && inside(se.clearBtn, 132.0f, 132.0f) && inside(se.doneBtn, 132.0f, 132.0f) &&
              se.clearBtn.r <= se.doneBtn.l && se.clearBtn.l >= 8.0f,
          "small note editing keeps buttons");
}
static void PanelLayoutTests() {
    using namespace panel_layout;
    using widget_card_layout::RectDip;
    auto rectIs = [](const RectDip& r, float l, float t, float rr, float b) {
        return near(r.l, l) && near(r.t, t) && near(r.r, rr) && near(r.b, b);
    };
    // 按应用分组：组按最新一条出现的顺序，组内保持新→旧
    const auto groups = GroupByApp({L"微信", L"邮件", L"微信", L""});
    check(groups.size() == 3 && groups[0].app == L"微信" && groups[0].items.size() == 2 && groups[0].items[0] == 0 &&
              groups[0].items[1] == 2 && groups[1].app == L"邮件" && groups[2].items[0] == 3,
          "group by app keeps newest-first order");
    // 收起：多条只显示最新一条并带条数；展开：组头 + 全部条目
    const auto collapsed = BuildRows(groups, {});
    check(collapsed.size() == 3 && !collapsed[0].header && collapsed[0].item == 0 && collapsed[0].stackCount == 2 &&
              collapsed[1].item == 1 && collapsed[1].stackCount == 0,
          "collapsed stack shows newest with count");
    const auto expanded = BuildRows(groups, {L"微信"});
    check(expanded.size() == 5 && expanded[0].header && expanded[0].group == 0 && expanded[1].item == 0 &&
              expanded[1].stackCount == 0 && expanded[2].item == 2 && expanded[3].item == 1,
          "expanded group lists header and every item");

    // 640 高面板：固定顶部 92、固定底栏「编辑小组件」、中间统一滚动内容
    const Layout a = Compute(352.0f, 640.0f, {74.0f, 64.0f}, {Small, Small, Medium}, false);
    check(near(a.viewportTop, 92.0f) && near(a.viewportBottom, 588.0f) && rectIs(a.editBtn, 218.0f, 596.0f, 338.0f, 626.0f),
          "fixed header and footer");
    check(a.rowY.size() == 2 && near(a.rowY[0], 0.0f) && near(a.rowY[1], 82.0f) && !a.showEmptyHint, "rows stacked");
    check(a.widgets.size() == 3 && rectIs(a.widgets[0], 14.0f, 162.0f, 171.0f, 319.0f) &&
              rectIs(a.widgets[1], 181.0f, 162.0f, 338.0f, 319.0f) && rectIs(a.widgets[2], 14.0f, 329.0f, 338.0f, 486.0f),
          "widget grid below notifications");
    check(near(a.contentH, 486.0f) && near(a.maxScroll, 0.0f), "content fits");
    // 零通知只留一行提示
    const Layout e = Compute(352.0f, 640.0f, {}, {Small, Small, Medium}, false);
    check(e.showEmptyHint && rectIs(e.emptyHint, 14.0f, 0.0f, 338.0f, 36.0f) && near(e.widgets[0].t, 52.0f),
          "empty notifications collapse to one line");

    // 集成边界①：短屏清除最后一条通知后，面板级滚动范围仍能滚到并点中最后一张组件
    const Layout s1 = Compute(352.0f, 320.0f, {74.0f}, {Small, Small, Medium}, false);
    check(near(s1.viewportBottom, 268.0f) && near(s1.maxScroll, 238.0f), "short screen scroll covers widgets");
    const Layout s2 = Compute(352.0f, 320.0f, {}, {Small, Small, Medium}, false);
    const float sc = ClampScroll(s2, 238.0f);
    check(near(sc, 200.0f), "scroll clamps after last notification cleared");
    const Hit last = HitTest(s2, 170.0f, 263.0f, sc);
    check(last.kind == HitWidget && last.index == 2 && near(last.localX, 156.0f) && near(last.localY, 152.0f),
          "last widget reachable and clickable");

    // 命中：通知行、视口外、底栏
    check(HitTest(a, 100.0f, 102.0f, 0.0f).kind == HitRow && HitTest(a, 100.0f, 102.0f, 0.0f).index == 0, "row hit");
    check(HitTest(a, 100.0f, 50.0f, 0.0f).kind == HitNone, "header is not content");
    check(HitTest(a, 100.0f, 591.0f, 0.0f).kind == HitNone, "gap above footer is inert");
    check(HitTest(a, 300.0f, 610.0f, 300.0f).kind == HitEdit, "edit button ignores scroll");
    check(HitTest(a, 50.0f, 610.0f, 0.0f).kind == HitNone, "no add button outside edit mode");
    check(HitTest(e, 100.0f, 110.0f, 0.0f).kind == HitEmptyHint, "empty hint hit");
    // 编辑态：左上角移除徽标、底栏「添加小组件」
    const Layout ed = Compute(352.0f, 640.0f, {74.0f, 64.0f}, {Small, Small, Medium}, true);
    check(ed.editing && rectIs(ed.addBtn, 14.0f, 596.0f, 134.0f, 626.0f), "edit mode add button");
    check(HitTest(ed, 50.0f, 610.0f, 0.0f).kind == HitAdd, "add button hit");
    const Hit rm = HitTest(ed, 12.0f, 92.0f + 160.0f, 0.0f);
    check(rm.kind == HitWidgetRemove && rm.index == 0, "remove badge hit in edit mode");
    check(HitTest(a, 16.0f, 92.0f + 164.0f, 0.0f).kind == HitWidget, "no remove badge outside edit mode");
    // 拖动重排落点
    check(DropIndex(ed, 200.0f, 200.0f) == 1 && DropIndex(ed, 100.0f, 400.0f) == 2 && DropIndex(ed, 100.0f, 900.0f) == 2 &&
              DropIndex(ed, 20.0f, 170.0f) == 0,
          "drop index follows grid");
    // 移空后保持为空
    const Layout none = Compute(352.0f, 640.0f, {}, {}, true);
    check(none.widgets.empty() && near(none.contentH, 36.0f) && DropIndex(none, 10.0f, 10.0f) == -1, "empty grid stays empty");
}
static void PanelRowTests() {
    using namespace panel_layout;
    const auto groups = GroupByApp({L"微信", L"邮件", L"微信", L""});
    const auto collapsed = BuildRows(groups, {});
    const auto expanded = BuildRows(groups, {L"微信"});
    const std::vector<float> cardH{74.0f, 64.0f, 90.0f, 64.0f};  // 按通知下标
    // 行高：堆叠行 = 最新卡 + 底部露出条；组头固定高
    const auto hc = RowHeights(collapsed, cardH);
    check(hc.size() == 3 && near(hc[0], 74.0f + kStackPeekDip) && near(hc[1], 64.0f) && near(hc[2], 64.0f),
          "collapsed row heights include stack peek");
    const auto he = RowHeights(expanded, cardH);
    check(he.size() == 5 && near(he[0], kGroupHeaderHDip) && near(he[1], 74.0f) && near(he[2], 90.0f) && near(he[4], 64.0f),
          "expanded rows use card heights and header height");
    // 通知所在行：收起时被遮住的条目映射到组的堆叠行
    check(RowOfItem(groups, collapsed, 2) == 0 && RowOfItem(groups, collapsed, 1) == 1 && RowOfItem(groups, expanded, 2) == 2 &&
              RowOfItem(groups, expanded, 3) == 4 && RowOfItem(groups, collapsed, 9) == -1,
          "row of item follows stacking");
    // 展开/收起时保持锚点行的屏幕位置不跳，并按新范围夹紧
    const Layout before = Compute(352.0f, 320.0f, hc, {WidgetSize::Small}, false);
    const Layout after = Compute(352.0f, 320.0f, he, {WidgetSize::Small}, false);
    check(near(before.rowY[1], 90.0f) && near(after.rowY[3], 216.0f) && near(after.maxScroll, 349.0f) &&
              near(before.maxScroll, 223.0f),
          "anchor fixture geometry");
    check(near(AnchorScroll(before, 1, after, 3, 50.0f), 176.0f), "expand keeps anchor row in place");
    check(near(AnchorScroll(after, 3, before, 1, 300.0f), 174.0f), "collapse keeps anchor row in place");
    check(near(AnchorScroll(after, 3, before, 1, 50.0f), 0.0f), "anchor scroll clamps at top");
    check(near(AnchorScroll(after, 0, before, -1, 300.0f), 223.0f), "missing anchor only clamps");
}
static void PanelKeyboardTests() {
    using namespace panel_layout;
    // 两张小卡并排 + 一张中卡：0=(14,162,171,319) 1=(181,162,338,319) 2=(14,329,338,486)
    const Layout a = Compute(352.0f, 640.0f, {74.0f, 64.0f}, {Small, Small, Medium}, false);
    check(Neighbor(a, -1, DirRight) == 0 && Neighbor(a, -1, DirDown) == 0, "no selection picks first widget");
    check(Neighbor(a, 0, DirRight) == 1 && Neighbor(a, 1, DirRight) == 2 && Neighbor(a, 2, DirRight) == -1,
          "right follows reading order");
    check(Neighbor(a, 1, DirLeft) == 0 && Neighbor(a, 0, DirLeft) == -1, "left follows reading order");
    check(Neighbor(a, 0, DirDown) == 2 && Neighbor(a, 1, DirDown) == 2 && Neighbor(a, 2, DirDown) == -1,
          "down picks next row");
    check(Neighbor(a, 2, DirUp) == 0 && Neighbor(a, 0, DirUp) == -1, "up picks previous row, ties to lower index");
    const Layout none = Compute(352.0f, 640.0f, {74.0f}, {}, true);
    check(Neighbor(none, -1, DirDown) == -1 && Neighbor(none, 0, DirRight) == -1, "no widgets no neighbor");

    check(NextSize({Small, Medium, Large}, Medium) == Large && NextSize({Small, Medium, Large}, Large) == Small,
          "next size wraps");
    check(NextSize({Medium}, Small) == Medium && NextSize({}, Large) == Large, "unsupported current snaps to first");

    // 400 高：视口 92..348（256），内容 486，maxScroll 230
    const Layout s = Compute(352.0f, 400.0f, {74.0f, 64.0f}, {Small, Small, Medium}, true);
    check(near(s.maxScroll, 230.0f), "short panel scrolls");
    check(near(RevealScroll(s, 2, 0.0f), 230.0f), "reveal scrolls down to bottom card");
    check(near(RevealScroll(s, 0, 230.0f), 162.0f), "reveal scrolls up to top card");
    check(near(RevealScroll(s, 0, 100.0f), 100.0f), "visible card keeps scroll");
    check(near(RevealScroll(s, 9, 999.0f), 230.0f), "invalid index only clamps");

    std::vector<int> v{10, 20, 30};
    check(MoveElement(v, 0, 2) && v == std::vector<int>({20, 30, 10}), "move forward");
    check(MoveElement(v, 2, 0) && v == std::vector<int>({10, 20, 30}), "move back");
    check(!MoveElement(v, 1, 1) && !MoveElement(v, 0, 3) && !MoveElement(v, -1, 0) && v == std::vector<int>({10, 20, 30}),
          "invalid move leaves order");
}

static void GalleryHitTests() {
    using namespace gallery_layout;
    const auto rows = Rows({2, 2, 3});
    check(rows.size() == 3 && near(rows[1].row.t, 94.0f) && rows[2].chips.size() == 3, "gallery rows are list-relative");
    auto h = HitTest(rows, 460.0f, 172.0f + 44.0f, 0.0f, 640.0f);
    check(h.entry == 0 && h.kind == HitKind::Add, "add button of first row hits first row");
    h = HitTest(rows, 460.0f, 172.0f + 94.0f + 44.0f, 0.0f, 640.0f);
    check(h.entry == 1 && h.kind == HitKind::Add, "add button of second row");
    h = HitTest(rows, 162.0f, 172.0f + 56.0f + 11.0f, 0.0f, 640.0f);
    check(h.entry == 0 && h.kind == HitKind::Chip && h.chip == 1, "second size chip");
    h = HitTest(rows, 460.0f, 172.0f + 44.0f, 94.0f, 640.0f);
    check(h.entry == 1 && h.kind == HitKind::Add, "scroll shifts rows");
    h = HitTest(rows, 460.0f, 150.0f, 94.0f, 640.0f);
    check(h.entry == -1, "above list viewport never hits a scrolled-out row");
    const auto many = Rows(std::vector<size_t>(10, 1));
    h = HitTest(many, 460.0f, 600.0f, 0.0f, 640.0f);
    check(h.entry == -1, "below list viewport is clipped");
    check(near(ContentH(many), 940.0f) && near(ContentH({}), 0.0f), "content height");
    h = HitTest(rows, 300.0f, 172.0f + 10.0f, 0.0f, 640.0f);
    check(h.entry == 0 && h.kind == HitKind::Row, "plain row area");
}
int main() {
    auto g = Grid({Small, Small, Medium, Large, Small}, 324, 10);
    check(g.size()==5 && g[0].w==157 && g[1].x==167 && g[1].y==0,"two small cards share row");
    check(g[2].w==324 && g[2].y==167 && g[3].h==324 && g[4].y==668,"family geometry");
    check(Grid({Small, Large},324,10)[1].y==167,"wide card after incomplete row");
    check(Grid({},324,10).empty(),"empty remains empty");
    check(Builtins().size()==12,"catalog covers existing apps");
    check(FindBuiltin(L"pomodoro") && !Supports(*FindBuiltin(L"pomodoro"), Small) && Supports(*FindBuiltin(L"pomodoro"), Medium),"pomodoro declares no small layout (start button would be negative width)");
    check(SafeToken(L"org.example") && !SafeToken(L"..") && !SafeToken(L"a/b") && !SafeToken(L"C:foo") && !SafeToken(L"CON"),"provider namespace");
    ClockLayoutTests();
    CalendarLayoutTests();
    MusicLayoutTests();
    NoteHeaderTests();
    PanelLayoutTests();
    PanelRowTests();
    GalleryHitTests();
    PanelKeyboardTests();
    std::cout << "Widget gallery tests passed\n";
}
