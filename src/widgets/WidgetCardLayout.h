#pragma once

// 小组件卡片按尺寸的几何布局（DIP，纯逻辑）：桌面宿主与通知中心宿主共用，
// 绘制端只负责把这些矩形乘以 DPI 缩放后画出来。

#include <algorithm>

namespace widget_card_layout {

struct RectDip {
    float l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
};

// 宽 ≥ 200 视为中/原生/大号横向卡；高 ≥ 200 视为大号
inline bool IsWide(float w) { return w >= 200.0f; }
inline bool IsTall(float h) { return h >= 200.0f; }

struct ClockLayout {
    float cx = 0.0f, cy = 0.0f, radius = 43.0f;
    float scale = 1.0f;          // 相对原生表盘（半径 43）的指针/刻度缩放
    bool showDigital = true;     // 数字时间
    bool showPeriod = true;      // 「上午 · 12秒」
    bool showDatePill = true;    // 日期胶囊底
    RectDip period, time, datePill, date;  // date = 日期文字区
};

inline ClockLayout Clock(float w, float h, float rightSafe) {
    ClockLayout c;
    if (IsWide(w) && !IsTall(h)) {
        // 原生 280×134 / 中号 280×132：左表盘 + 右侧数字列（保持旧桌面外观）
        c.cx = 62.0f;
        c.cy = h * 0.5f;
        c.radius = 43.0f;
        c.period = {118.0f, 21.0f, w - rightSafe, 37.0f};
        c.time = {116.0f, 38.0f, w - rightSafe, 82.0f};
        c.datePill = {116.0f, 88.0f, w - rightSafe - 2.0f, 112.0f};
        c.date = {c.datePill.l + 8.0f, c.datePill.t + 4.0f, c.datePill.r - 6.0f, c.datePill.b - 2.0f};
    } else if (IsTall(h)) {
        // 大号：上方大表盘，下方数字时间 + 日期胶囊
        c.showPeriod = false;
        c.datePill = {w * 0.5f - 72.0f, h - 38.0f, w * 0.5f + 72.0f, h - 14.0f};
        c.time = {16.0f, h - 90.0f, w - 16.0f, h - 44.0f};
        c.radius = std::max(20.0f, std::min(w * 0.5f - 24.0f, (c.time.t - 8.0f - 16.0f) * 0.5f));
        c.cx = w * 0.5f;
        c.cy = 16.0f + c.radius;
        c.date = {c.datePill.l + 8.0f, c.datePill.t + 4.0f, c.datePill.r - 8.0f, c.datePill.b - 2.0f};
    } else {
        // 小号：居中表盘 + 底部日期文字
        c.showDigital = false;
        c.showPeriod = false;
        c.showDatePill = false;
        c.date = {10.0f, h - 28.0f, w - 10.0f, h - 10.0f};
        c.datePill = c.date;
        c.radius = std::max(16.0f, std::min(w * 0.5f - 10.0f, (c.date.t - 4.0f - 10.0f) * 0.5f));
        c.cx = w * 0.5f;
        c.cy = 10.0f + c.radius;
    }
    c.scale = c.radius / 43.0f;
    return c;
}

// 月历行数（首日星期 0=周日，当月天数）
inline int CalendarRows(int firstWeekday, int daysInMonth) { return (firstWeekday + daysInMonth + 6) / 7; }

struct CalendarLayout {
    bool dayMode = false;           // 小号：今日卡
    bool hasNav = true;             // 有翻月按钮
    bool todayPanel = false;        // 中号：左侧今日信息
    bool compact = false;           // 中号：紧凑月历（小字）
    bool showLunarInCells = false;  // 大号：格内农历/节气
    RectDip header, prev, next;     // 年月标题与翻月
    RectDip weekday, dayNumber, lunar, festival;  // 今日卡/今日面板
    float gridLeft = 14.0f, gridTop = 60.0f, colW = 0.0f, rowH = 24.5f;
    float weekdayTop = 40.0f, weekdayBottom = 58.0f;
};

inline CalendarLayout Calendar(float w, float h, float rightSafe, int rows) {
    CalendarLayout c;
    rows = std::clamp(rows, 4, 6);
    const float calR = w - rightSafe;
    if (!IsWide(w)) {
        // 小号今日卡
        c.dayMode = true;
        c.hasNav = false;
        c.weekday = {12.0f, 12.0f, w - 12.0f, 32.0f};
        c.dayNumber = {8.0f, 32.0f, w - 8.0f, 84.0f};
        c.lunar = {8.0f, 84.0f, w - 8.0f, 104.0f};
        c.festival = {8.0f, 104.0f, w - 8.0f, 122.0f};
        return c;
    }
    if (!IsTall(h)) {
        // 中号：左今日面板 + 右紧凑月历
        c.todayPanel = true;
        c.compact = true;
        c.weekday = {14.0f, 12.0f, 100.0f, 30.0f};
        c.dayNumber = {14.0f, 30.0f, 100.0f, 82.0f};
        c.lunar = {14.0f, 84.0f, 100.0f, 102.0f};
        c.festival = {14.0f, 102.0f, 100.0f, 120.0f};
        c.gridLeft = 108.0f;
        c.header = {c.gridLeft, 6.0f, calR - 48.0f, 26.0f};
        c.prev = {calR - 46.0f, 6.0f, calR - 24.0f, 26.0f};
        c.next = {calR - 22.0f, 6.0f, calR, 26.0f};
        c.weekdayTop = 28.0f;
        c.weekdayBottom = 40.0f;
        c.gridTop = 42.0f;
        c.colW = (calR - c.gridLeft) / 7.0f;
        c.rowH = (h - c.gridTop - 6.0f) / static_cast<float>(rows);
        return c;
    }
    // 原生 280×214 / 大号 280×280：标题 + 翻月 + 星期行 + 月格（保持旧桌面外观）
    c.header = {18.0f, 14.0f, calR - 54.0f, 36.0f};
    c.prev = {calR - 50.0f, 12.0f, calR - 26.0f, 34.0f};
    c.next = {calR - 24.0f, 12.0f, calR, 34.0f};
    c.colW = (w - 30.0f) / 7.0f;
    if (h >= 260.0f) {
        c.showLunarInCells = true;
        c.rowH = (h - c.gridTop - 10.0f) / static_cast<float>(rows);
    }
    return c;
}

// 翻月命中：-1 上一月，+1 下一月，0 无（含 2 DIP 容差）
inline int CalendarHit(const CalendarLayout& c, float x, float y) {
    if (!c.hasNav) return 0;
    auto in = [&](const RectDip& r) {
        return x >= r.l - 2.0f && x <= r.r + 2.0f && y >= r.t - 2.0f && y <= r.b + 2.0f;
    };
    if (in(c.prev)) return -1;
    if (in(c.next)) return 1;
    return 0;
}

// ---------------- 音乐 ----------------
enum MusicAction { MusicNone = 0, MusicPrev, MusicToggle, MusicNext };

struct MusicLayout {
    float cx = 46.0f, cy = 50.0f, radius = 26.0f, holeRadius = 7.5f;  // 黑胶封面
    bool showText = true;      // 曲名
    bool showLyric = true;     // 歌手/歌词行
    bool hasControls = true;   // 上一首/播放/下一首控制条
    bool centeredText = false; // 小号/大号文字居中
    RectDip title, lyric, bar;
    float btnY = 114.0f, btnStep = 0.0f;
};

inline MusicLayout Music(float w, float h, float rightSafe) {
    MusicLayout m;
    const float textR = w - rightSafe;
    const float barR = w - rightSafe - 2.0f;
    if (!IsWide(w)) {
        // 小号：封面 + 播放状态 + 曲名一行，无控制条（点击交给打开播放器）
        m.hasControls = false;
        m.showLyric = false;
        m.centeredText = true;
        m.radius = 38.0f;
        m.cx = w * 0.5f;
        m.cy = 12.0f + m.radius;
        m.title = {10.0f, h - 34.0f, w - 10.0f, h - 12.0f};
    } else if (IsTall(h)) {
        // 大号：大封面居中，下接曲名、歌手、控制条
        m.centeredText = true;
        m.radius = 60.0f;
        m.cx = w * 0.5f;
        m.cy = 16.0f + m.radius;
        m.title = {18.0f, 148.0f, textR, 172.0f};
        m.lyric = {18.0f, 174.0f, textR, 198.0f};
        m.bar = {18.0f, h - 58.0f, barR, h - 22.0f};
    } else if (h >= 140.0f) {
        // 原生 280×144：保持旧桌面外观
        m.title = {82.0f, 22.0f, textR, 44.0f};
        m.lyric = {82.0f, 48.0f, textR, 74.0f};
        m.bar = {18.0f, 96.0f, barR, 132.0f};
    } else {
        // 中号 280×132：封面左、文字右、控制条在下
        m.cx = 44.0f;
        m.cy = 44.0f;
        m.title = {82.0f, 16.0f, textR, 38.0f};
        m.lyric = {82.0f, 40.0f, textR, 64.0f};
        m.bar = {18.0f, 82.0f, barR, 118.0f};
    }
    m.holeRadius = m.radius * (7.5f / 26.0f);
    if (m.hasControls) {
        m.btnY = (m.bar.t + m.bar.b) * 0.5f;
        m.btnStep = (m.bar.r - m.bar.l) * 0.27f;
    }
    return m;
}

// 控制条命中：纵向 [bar.t-2, bar.b+4]，横向按旧桌面三等分（中段宽 0.27）
inline MusicAction MusicHit(const MusicLayout& m, float x, float y) {
    if (!m.hasControls) return MusicNone;
    if (y < m.bar.t - 2.0f || y > m.bar.b + 4.0f) return MusicNone;
    const float barCx = (m.bar.l + m.bar.r) * 0.5f;
    const float halfStep = (m.bar.r - m.bar.l) * 0.135f;
    if (x >= m.bar.l && x <= barCx - halfStep) return MusicPrev;
    if (x > barCx - halfStep && x <= barCx + halfStep) return MusicToggle;
    if (x > barCx + halfStep && x <= m.bar.r) return MusicNext;
    return MusicNone;
}

// ---------------- 便签表头 ----------------
// 正文区本就随实例宽高自适应；此处只解决小号宽度下标题与按钮互相挤压。
// 按钮以右缘为锚点，与 HandleMessage 中既有「清空/完成」命中区一致。
struct NoteHeaderLayout {
    bool compact = false;    // 小号：短标题「便签」+ 窄「编辑」按钮
    bool showTitle = true;   // 小号编辑态隐藏标题，给清空/完成让位
    RectDip title, editBtn, clearBtn, doneBtn;
};

inline NoteHeaderLayout NoteHeader(float w, float rightSafe, bool editing) {
    NoteHeaderLayout n;
    const float noteR = w - rightSafe;
    n.compact = !IsWide(w);
    n.clearBtn = {noteR - 96.0f, 11.0f, noteR - 52.0f, 33.0f};
    n.doneBtn = {noteR - 48.0f, 11.0f, noteR, 33.0f};
    if (n.compact) {
        n.showTitle = !editing;
        n.title = {12.0f, 12.0f, noteR - 48.0f, 34.0f};
        n.editBtn = {noteR - 44.0f, 11.0f, noteR, 33.0f};
    } else {
        n.title = {16.0f, 12.0f, editing ? (noteR - 100.0f) : (noteR - 76.0f), 34.0f};
        n.editBtn = {noteR - 72.0f, 11.0f, noteR, 33.0f};
    }
    return n;
}

}  // namespace widget_card_layout
