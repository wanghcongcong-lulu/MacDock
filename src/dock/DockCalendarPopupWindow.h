#pragma once

#include <string>
#include <vector>

#include "app/Theme.h"
#include "core/Spring.h"
#include "render/GlassSurfaceWindow.h"

class CompositionHost;
class GraphicsDevice;

// macOS 液态玻璃农历日历弹窗（点击 Dock 时间/日期模块展开）：
// • 完整 6×7 月历网格：每格双行呈现公历数字（苹果等宽字体）+ 农历日期 / 节气 / 传统节日
// • 支持上月 / 下月 / 回到今天快捷切换、点击任意日期查看完整干支生肖与节日详情、底部实时数字时钟
// • 自适应底部 / 顶部 / 左侧 / 右侧 Dock 锚定位置与弹性入场动画
class DockCalendarPopupWindow {
public:
    DockCalendarPopupWindow() = default;
    DockCalendarPopupWindow(const DockCalendarPopupWindow&) = delete;
    DockCalendarPopupWindow& operator=(const DockCalendarPopupWindow&) = delete;
    ~DockCalendarPopupWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx);
    void Toggle(int anchorScreenX, int anchorScreenY, bool dropFromTop, const Theme& theme, float dpiScale,
                int sideMode = 0);
    void Hide();
    bool IsVisible() const { return m_visible; }
    HWND Hwnd() const { return m_hwnd; }

private:
    struct RectF {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    struct DayCell {
        int year = 2026;
        int month = 1;
        int day = 1;
        bool inViewMonth = true;
        bool isToday = false;
        bool isWeekend = false;
        bool hasFestival = false;
        std::wstring lunarLabel;
        RectF rc{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void BuildMonthGrid();
    void StepPopAnim();
    void Redraw();

    HWND m_hwnd = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    GlassSurfaceWindow m_glass;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_subFmt;
    winrt::com_ptr<IDWriteTextFormat> m_weekFmt;
    winrt::com_ptr<IDWriteTextFormat> m_dayFmt;
    winrt::com_ptr<IDWriteTextFormat> m_lunarFmt;
    winrt::com_ptr<IDWriteTextFormat> m_clockFmt;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    bool m_visible = false;
    bool m_popFromTop = false;
    int m_targetLeftPx = 0;
    int m_targetTopPx = 0;
    Spring m_animProgress{0.0f, 0.0f, 1.0f};

    int m_viewYear = 2026;
    int m_viewMonth = 1;
    int m_selYear = 2026;
    int m_selMonth = 1;
    int m_selDay = 1;

    std::vector<DayCell> m_cells;
    RectF m_rcPrev{};
    RectF m_rcToday{};
    RectF m_rcNext{};
    int m_hoverCell = -1;
    bool m_hoverPrev = false;
    bool m_hoverToday = false;
    bool m_hoverNext = false;
    ULONGLONG m_lastHideMs = 0;
    ULONGLONG m_openMs = 0;
};
