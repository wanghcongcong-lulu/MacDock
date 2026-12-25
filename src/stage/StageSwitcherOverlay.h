#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/WindowTracker.h"

class CompositionHost;
class GraphicsDevice;

// 以台前调度替代 Windows 原生 Alt+Tab 的居中毛玻璃任务切换器：
// 展示所有运行中应用分组的 DWM 实时缩略图卡片，支持连续 Tab / Shift+Tab 切换、松开 Alt 确认、鼠标点击或 Esc 取消。
class StageSwitcherOverlay {
public:
    using CommitCallback = std::function<void(const TrackedApp&)>;

    StageSwitcherOverlay() = default;
    StageSwitcherOverlay(const StageSwitcherOverlay&) = delete;
    StageSwitcherOverlay& operator=(const StageSwitcherOverlay&) = delete;
    ~StageSwitcherOverlay();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, CommitCallback onCommit);

    // 首次按下打开切换器并选中下一个应用，重复按下循环前后切换。
    void Step(const std::vector<TrackedApp>& apps, bool reverse, HMONITOR monitor, float dpiScale,
              const Theme& theme);
    void Commit();
    void Cancel();
    bool IsVisible() const { return m_visible; }

private:
    struct CardSlot {
        TrackedApp app;
        HTHUMBNAIL thumb = nullptr;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 196.0f;
        float hDip = 148.0f;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool ArmAltGuard();
    void UnregisterThumbnails();
    void Redraw();
    int HitTestCard(float lx, float ly) const;

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    CommitCallback m_onCommit;

    winrt::com_ptr<IDWriteTextFormat> m_headerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_hintFmt;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    float m_panelW = 640.0f;
    float m_panelH = 240.0f;
    bool m_visible = false;
    uint64_t m_switcherGeneration = 0;
    UINT_PTR m_altGuardSerial = 0;
    UINT_PTR m_altGuardTimer = 0;
    int m_selectedIndex = 0;
    int m_pressedIndex = -1;
    std::wstring m_pressedKey;
    std::vector<CardSlot> m_cards;
};
