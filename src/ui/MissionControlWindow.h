#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/WindowTracker.h"
#include "ui/MissionControlLayout.h"

class CompositionHost;
class GraphicsDevice;

// 1:1 仿 macOS 调度中心（Mission Control）：
// 全屏毛玻璃暗色蒙版 + 所有运行窗口实时 DWM 缩略图智能平铺 + 悬停高亮/红叉关闭 + 点击瞬切窗口。
class MissionControlWindow {
public:
    struct Callbacks {
        std::function<void(HWND)> onActivateWindow;
        std::function<void(HWND)> onCloseWindow;
        std::function<void()> onToggleStageManager;
        std::function<bool()> isStageManagerEnabled;
    };

    MissionControlWindow() = default;
    MissionControlWindow(const MissionControlWindow&) = delete;
    MissionControlWindow& operator=(const MissionControlWindow&) = delete;
    ~MissionControlWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, Callbacks callbacks);
    void Toggle(const std::vector<TrackedApp>& apps, HMONITOR monitor, float dpiScale, const Theme& theme);
    void Hide();
    bool IsVisible() const { return m_visible; }

private:
    struct TileEntry {
        TrackedWindow win;
        std::wstring appName;
        HTHUMBNAIL thumb = nullptr;
        MissionTileRect rect{};
        float closeCx = 0.0f;
        float closeCy = 0.0f;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void UnregisterThumbnails();
    void RebuildVisiblePage();
    void RelayoutCurrentTiles();
    void Redraw();
    int HitTestTile(float dipX, float dipY, bool& outHitClose) const;

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;
    winrt::com_ptr<IDWriteTextFormat> m_headerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_pillFmt;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    float m_widthDip = 1280.0f;
    float m_heightDip = 800.0f;
    bool m_visible = false;

    std::vector<TileEntry> m_allEntries;
    int m_page = 0;
    size_t m_tilesPerPage = 18;
    std::vector<TileEntry> m_tiles;
    int m_closeVerifyTries = 0;
    int m_hoverIndex = -1;
    int m_pressedIndex = -1;
    HWND m_pressedHwnd = nullptr;
    bool m_pressedClose = false;
    bool m_pressActive = false;
    bool m_hoverClose = false;
    bool m_hoverStagePill = false;
    bool m_pressedStagePill = false;
    MissionTileRect m_stagePillRect{};
};
