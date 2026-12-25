#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/Theme.h"
#include "dock/DockDisplayLogic.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/WindowTracker.h"

class CompositionHost;
class GraphicsDevice;

// 悬停运行中应用时浮现的实时 DWM 窗口缩略图预览卡片（支持多窗口切换与关闭按钮）。
class DockPreviewWindow {
public:
    struct Callbacks {
        std::function<void(HWND)> onActivateWindow;
        std::function<void(HWND)> onCloseWindow;
        std::function<void()> onPointerLeave;
    };

    DockPreviewWindow() = default;
    DockPreviewWindow(const DockPreviewWindow&) = delete;
    DockPreviewWindow& operator=(const DockPreviewWindow&) = delete;
    ~DockPreviewWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, Callbacks callbacks);

    // 在锚点旁展示该应用的所有窗口实时缩略图（sideMode: 0=Bottom, 1=Top, 2=Left, 3=Right）。
    void Show(const std::wstring& appName, const std::vector<TrackedWindow>& windows, int anchorScreenX,
              int anchorScreenY, const Theme& theme, float dpiScale, int sideMode = 0,
              HMONITOR owner = nullptr);
    bool MatchesWindows(const std::vector<TrackedWindow>& windows, float dpiScale) const;
    void Hide();
    bool IsVisible() const { return m_visible; }
    bool IsPointerOver() const {
        if (!m_visible || !m_hwnd) return false;
        POINT pt{};
        RECT rc{};
        if (GetCursorPos(&pt) && GetWindowRect(m_hwnd, &rc)) {
            return PtInRect(&rc, pt) != FALSE;
        }
        return m_pointerOver;
    }
    HWND Hwnd() const { return m_hwnd; }

private:
    struct CardSlot {
        TrackedWindow win;
        HTHUMBNAIL thumb = nullptr;
        bool ready = false;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 200.0f;
        float hDip = 148.0f;
        float closeCxDip = 0.0f;
        float closeCyDip = 0.0f;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void CancelPress();
    void UnregisterThumbnails();
    void RefreshThumbnails();
    void Redraw();
    int HitTestCard(float localDipX, float localDipY, bool& outHitClose) const;

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    uint64_t m_placement = 0;
    bool m_visible = false;
    bool m_pointerOver = false;
    int m_hoverCard = -1;
    bool m_hoverClose = false;
    dock_display::PreviewPress m_press{};
    std::wstring m_appName;
    std::vector<CardSlot> m_cards;
    unsigned m_thumbRetries = 0;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
};
