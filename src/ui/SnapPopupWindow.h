#pragma once

#include <functional>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/ActivationPolicy.h"

class CompositionHost;
class GraphicsDevice;

// Item 1 悬停窗口「最大化按钮」弹出的 macOS Sequoia 风格液态玻璃快捷分屏选单：
// 悬停普通可缩放顶层窗口右上角最大化按钮 >= 360ms 时，在按钮正下方弹出 6 宫格微布局卡片（左半屏/右半屏/上半屏/下半屏/居中/还原），
// 全程 WS_EX_NOACTIVATE 零焦点抢夺，点击即刻无竞态完成 DWM 边框补偿分屏。
class SnapPopupWindow {
public:
    using SnapCallback = std::function<void(HWND targetHwnd, int tileMode)>;

    SnapPopupWindow() = default;
    ~SnapPopupWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, SnapCallback onSnap);
    void PollHover(bool enabled, bool suspended, float dpiScale, const Theme& theme);
    void Hide();
    bool IsVisible() const { return m_visible; }
    void ReleaseSurfaces();

private:
    struct BtnSlot {
        int mode = 1;
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        const wchar_t* label = L"";
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void ShowForWindow(HWND targetHwnd, const RECT& maxBtnRectPx, float dpiScale, const Theme& theme);
    void Redraw();
    int HitTest(float lx, float ly) const;

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    SnapCallback m_onSnap;
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    bool m_visible = false;
    HWND m_targetHwnd = nullptr;
    activation_policy::WindowKey m_targetProof{};
    activation_policy::WindowKey m_hoverProof{};
    int m_pressedBtn = -1;
    bool TargetCurrent(bool verifyAnchor) const;
    RECT m_anchorBtnRectPx{};
    HWND m_hoverCandidateHwnd = nullptr;
    RECT m_hoverCandidateBtnPx{};
    POINT m_lastPollPt{-99999, -99999};
    uint64_t m_hoverEnterMs = 0;
    uint64_t m_leaveStartMs = 0;
    int m_hoverBtn = -1;
    std::vector<BtnSlot> m_btns;
    winrt::com_ptr<IDWriteTextFormat> m_lblFmt;
};
