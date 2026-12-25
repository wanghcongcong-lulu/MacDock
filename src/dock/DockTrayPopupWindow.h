#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/Theme.h"
#include "core/Spring.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/TrayBridge.h"

class CompositionHost;
class ContextMenuWindow;
class GraphicsDevice;

// iOS 26 / macOS 液态玻璃后台应用与系统托盘抽屉（v3.4.1 升级）：
// • 三源融合完整枚举全部后台运行中应用（支持鼠标滚轮流畅滚动，绝不截断、绝不漏报为 0！）
// • 恢复所有后台应用原始彩色高清图标（STA 套间提取 + 防白块保护）
// • 每个后台应用右侧自带「固定到顶栏图钉」+「× 退出应用按钮」及右键完整菜单，支持安全优雅退出多进程应用
// • 精确锚定在触发按钮正下方（顶部菜单栏/顶部 Dock 点击）或正上方（底部 Dock 点击）
class DockTrayPopupWindow {
public:
    struct Callbacks {
        std::function<void()> onOpenWifiPanel;
        std::function<void()> onOpenBluetoothPanel;
        std::function<void()> onOpenControlCenter;
        std::function<void()> onOpenNotificationCenter;
        std::function<void()> onToggleNativeTaskbar;
        std::function<bool()> isNativeTaskbarHidden;
        std::function<bool(const std::wstring& pinKey)> isTrayAppPinned;
        std::function<void(const std::wstring& pinKey)> onTogglePinTrayApp;
        std::function<bool()> isTrayCollapsed;
        std::function<void()> onToggleTrayCollapsed;
        std::function<void()> onBgAppQuit;
    };

    enum class AnchorSource { MenuBar, Dock };

    DockTrayPopupWindow() = default;
    DockTrayPopupWindow(const DockTrayPopupWindow&) = delete;
    DockTrayPopupWindow& operator=(const DockTrayPopupWindow&) = delete;
    ~DockTrayPopupWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, Callbacks callbacks,
                    ContextMenuWindow* contextMenu = nullptr);
    void Toggle(int anchorScreenX, int anchorScreenY, bool dropFromTop, const Theme& theme, float dpiScale,
                AnchorSource anchorSource = AnchorSource::Dock, int sideMode = -1);
    void Hide();
    bool IsVisible() const { return m_visible; }
    bool IsDockAnchored() const { return m_visible && m_anchorSource == AnchorSource::Dock; }
    HWND Hwnd() const { return m_hwnd; }

private:
    struct RectF {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    struct QuickTile {
        int id = 0;
        std::wstring label;
        RectF rc{};
    };

    struct VisibleTrayHit {
        size_t appIndex = 0;
        RectF cardRc{};
        RectF pinRc{};
        RectF quitRc{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void RefreshIcons(bool useCacheFirst = false);
    void ShowAppContextMenu(const BackgroundTrayApp& app, int screenX, int screenY, bool exitRequested = false);
    void ShowTrayFallback(const BackgroundTrayApp& appCopy, int screenX, int screenY);
    void CancelTrayMenuRequest();
    int HitTrayPart(float x, float y, bool right, const BackgroundTrayApp*& app) const;
    void RebuildVisibleTrayRects();
    float MaxListScrollDip() const;
    void StepPopAnim();
    void Redraw();

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;
    ContextMenuWindow* m_contextMenu = nullptr;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_itemFmt;
    winrt::com_ptr<IDWriteTextFormat> m_centerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    bool m_visible = false;
    bool m_outsideGuardPrevDown = false;
    ULONGLONG m_openedTickMs = 0;
    ULONGLONG m_lastHideTickMs = 0;
    ULONGLONG m_lastContextMenuTickMs = 0;
    AnchorSource m_anchorSource = AnchorSource::Dock;
    int m_targetLeftPx = 0;
    int m_targetTopPx = 0;
    bool m_popFromTop = false;
    Spring m_animProgress{0.0f, 0.0f, 1.0f};

    float m_scrollDip = 0.0f;
    int m_hoverTray = -1;
    bool m_hoverPin = false;
    bool m_hoverQuit = false;
    int m_hoverTile = -1;
    bool m_hoverFooter = false;
    bool m_hoverRefresh = false;
    bool m_hoverCollapse = false;
    bool m_hoverClose = false;

    std::shared_ptr<std::atomic<bool>> m_asyncBusy = std::make_shared<std::atomic<bool>>(false);
    TrayBridge::TrayPress m_trayPress;
    TrayBridge::TrayClicks m_trayClicks;
    TrayBridge::NativeMenuRequest m_trayMenuRequest;
    bool m_exitViaTrayMenu = false;
    std::shared_ptr<std::atomic<bool>> m_trayLifetime = std::make_shared<std::atomic<bool>>(false);
    uint64_t m_trayPressEpoch = 0;
    bool m_releasingTrayCapture = false;
    std::vector<BackgroundTrayApp> m_bgApps;
    std::vector<VisibleTrayHit> m_trayHits;
    std::vector<QuickTile> m_tiles;
    RectF m_rcCollapse{};
    RectF m_rcRefresh{};
    RectF m_rcClose{};
    RectF m_rcFooter{};
    RectF m_rcListViewport{};
};
