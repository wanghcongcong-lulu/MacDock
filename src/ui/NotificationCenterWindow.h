#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "core/Spring.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/IconExtractor.h"
#include "shell/NotificationFeed.h"
#include "shell/SystemAudio.h"
#include "ui/TextEditLogic.h"
#include "widgets/PanelLayout.h"

class CompositionHost;
class GraphicsDevice;

// 100% MacDock 自有 UI 通知中心 + 顶部实时毛玻璃通知横幅（v3.5.3 全链路 240Hz 零重绘 + 真实应用图标）：
// • 绝不唤起 Windows 原生通知界面（Win+N）
// • 支持实时系统通知列表（240Hz 惯性滚轮滚动）、真实应用图标（0 阻塞两级提取）、单条并发清除与瀑布流一键清空
// • 弹出与清除动画全部接入主循环 240Hz FrameClock + DirectComposition 纯 GPU 硬件变换，0 次 SetWindowPos、0 次全量重绘
class NotificationCenterWindow {
public:
    using NoteChangedCallback = std::function<void(const std::wstring&)>;
    using ItemActivateCallback = std::function<void(const SystemNotificationItem&)>;
    using WakeCallback = std::function<void()>;
    using IconLookupCallback = std::function<IconBitmap(const SystemNotificationItem&)>;
    using ToggleDndCallback = std::function<void()>;
    using MuteAppCallback = std::function<void(const std::wstring&)>;

    // 面板内小组件实例由 DesktopWidgetsWindow 托管（无窗口、共享内容绘制），图库与配置由 DockWindow 装配。
    struct PanelWidgetHost {
        std::function<void(const std::vector<WidgetConfig>&, const std::vector<std::pair<float, float>>&, float,
                           std::function<void(size_t)>)> configure;
        std::function<void()> release;
        std::function<void(size_t, ID2D1DeviceContext*, float, float)> draw;
        std::function<void()> tick;
        std::function<void(size_t, float, float)> click;
        // 组件支持的尺寸（内置目录或第三方清单），供编辑态改尺寸菜单使用。
        std::function<std::vector<widget_gallery::WidgetSize>(const WidgetConfig&)> sizes;
    };

    NotificationCenterWindow() = default;
    NotificationCenterWindow(const NotificationCenterWindow&) = delete;
    NotificationCenterWindow& operator=(const NotificationCenterWindow&) = delete;
    ~NotificationCenterWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, NotificationFeed& feed,
                    NoteChangedCallback onNoteChanged, ItemActivateCallback onActivateItem,
                    WakeCallback onWake = {}, IconLookupCallback onLookupIcon = {});
    void SetSilenceCallbacks(ToggleDndCallback onToggleDnd, MuteAppCallback onMuteApp);
    void SetPanelWidgetHost(PanelWidgetHost host) { m_widgetHost = std::move(host); }
    void SetPanelCallbacks(std::function<std::vector<WidgetConfig>()> getWidgets,
                           std::function<void(const std::vector<WidgetConfig>&)> setWidgets,
                           std::function<void()> openGallery);
    // 外部（图库/设置）改动了通知中心布局后调用：下次显示或立即同步。
    void SyncPanelWidgets();
    void SetSilenceState(bool dndEnabled, bool quietHoursActive);
    void Toggle(const std::wstring& quickNote, HMONITOR monitor, float dpiScale, const Theme& theme);
    void Show(const std::wstring& quickNote, HMONITOR monitor, float dpiScale, const Theme& theme);
    void SyncQuickNote(const std::wstring& quickNote);
    void Hide(bool animate = true);
    void InvalidateGpuResources();

    // 接入主循环 240Hz VSync 硬件合成时钟（返回 true 表示仍有通知横幅/面板/卡片动画在进行中）
    bool Step(float dt);
    bool IsVisible() const { return m_visible && !m_panelClosing; }
    bool IsAnimating() const;

    // 弹出 MacDock 自有右上角毛玻璃实时通知横幅（240Hz 纯 GPU 滑入与左滑清除，点击直达对应窗口）。
    void ShowBanner(const SystemNotificationItem& item, HMONITOR monitor, float dpiScale, const Theme& theme);
    void HideBanner(bool animate = true);
    void HideBannerImmediate();

private:
    enum class BannerAnimPhase { None, Entering, Idle, ExitingLeft };

    struct RectF {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    // 独立 GPU 卡片视觉槽：每张通知卡片拥有独立 SpriteVisual + 预烘焙 Surface，清除/补位/滚动全程 0 次 D2D 重绘！
    struct CardVisualSlot {
        uint64_t id = 0;
        SystemNotificationItem item{};
        std::wstring cleanBody;
        float rawMeasuredBodyHeightDip = 0.0f;  // DirectWrite 原始实测正文高度
        float layoutBodyHeightDip = 0.0f;       // 经 ComputeListLayout 夹紧后的布局正文高度
        float bodyTopOffsetDip = 48.0f;
        float cardHeightDip = 76.0f;
        Spring yDip{0.0f, 0.0f, 0.0f};
        bool yInitialized = false;
        bool dismissing = false;
        float dismissElapsedSec = 0.0f;
        float dismissDelaySec = 0.0f;
        bool hovered = false;
        bool hoverClose = false;
        bool hoverMute = false;
        int itemIndex = -1;   // 在 m_items 中的下标
        int stackCount = 0;   // 收起堆叠的条数
        bool surfaceDirty = true;
        int surfWPx = 0;
        int surfHPx = 0;
        wuc::SpriteVisual visual{nullptr};
        wuc::CompositionDrawingSurface surface{nullptr};
    };

    struct SharedIconState {
        std::atomic<bool> shuttingDown{false};
        mutable std::mutex iconMutex;
        std::unordered_map<std::wstring, IconBitmap> iconCache;
        std::unordered_set<std::wstring> iconPendingKeys;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BannerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleBannerMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void WakeAnimLoop();
    void EnsurePanelFormats();
    void EnsureBannerFormats();
    void RefreshNotifications(bool triggerAsyncFetch = false);
    float MeasureBodyHeightDip(const std::wstring& body, float maxWidthDip) const;
    void SyncCardSlots(bool snapPositions, int anchorItem = -1);
    void ReloadPanelWidgets();
    void ConfigurePanelHost();
    void DrawPanelWidgets(ID2D1DeviceContext* ctx);
    void DrawPanelScaffold(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* textB, ID2D1SolidColorBrush* subB,
                           ID2D1SolidColorBrush* accentB, ID2D1SolidColorBrush* redB);
    int WidgetIndexAt(float x, float y) const;
    void CommitPanelWidgets();
    void FinishWidgetDrag();
    void RevealPanelWidget(int index);
    void RedrawSingleCardSlot(CardVisualSlot& slot);
    void ApplyCardSlotTransforms();
    void ClearCardSlotVisuals();
    void FinishHideImmediate();

    std::wstring BuildIconCacheKey(const SystemNotificationItem& item) const;
    bool ResolveNotificationIcon(const SystemNotificationItem& item, IconBitmap& outBmp);
    void RequestAsyncIconExtract(const std::wstring& cacheKey, const SystemNotificationItem& item);

    struct PendingBanner {
        SystemNotificationItem item{};
        HMONITOR monitor = nullptr;
        float dpiScale = 1.0f;
        Theme theme{};
    };

    void ShowBannerInternal(const SystemNotificationItem& item, HMONITOR monitor, float dpiScale, const Theme& theme);
    void Redraw();
    void RedrawBanner();

    HWND m_hwnd = nullptr;
    HWND m_bannerHwnd = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    NotificationFeed* m_feed = nullptr;
    GlassSurfaceWindow m_glass;
    GlassSurfaceWindow m_bannerGlass;
    wuc::ContainerVisual m_cardsViewport{nullptr};
    wuc::InsetClip m_cardsClip{nullptr};
    NoteChangedCallback m_onNoteChanged;
    ItemActivateCallback m_onActivateItem;
    WakeCallback m_onWake;
    IconLookupCallback m_onLookupIcon;
    ToggleDndCallback m_onToggleDnd;
    MuteAppCallback m_onMuteApp;
    bool m_dndEnabled = false;
    bool m_quietHoursActive = false;
    bool m_contextMenuOpen = false;

    winrt::com_ptr<IDWriteTextFormat> m_bigClockFmt;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bodyFmt;
    winrt::com_ptr<IDWriteTextFormat> m_centerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallLeadFmt;
    winrt::com_ptr<IDWriteTextFormat> m_badgeFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bannerTitleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bannerBodyFmt;
    winrt::com_ptr<IDWriteTextFormat> m_bannerBadgeFmt;
    float m_panelFormatsDpi = 0.0f;
    float m_bannerFormatsDpi = 0.0f;

    Theme m_theme{};
    float m_dpiScale = 1.0f;
    float m_panelHDip = 640.0f;
    bool m_panelConfigured = false;
    bool m_bannerConfigured = false;
    bool m_visible = false;
    bool m_panelClosing = false;
    bool m_panelAnimating = false;
    bool m_panelPointerOver = false;
    Spring m_panelSlide{0.0f, 0.0f, 1.0f};
    float m_panelCloseSec = 0.0f;

    bool m_bannerVisible = false;
    bool m_bannerExitExpanded = false;
    panel_layout::Layout m_panelLayout;
    std::vector<panel_layout::Group> m_groups;
    std::vector<panel_layout::Row> m_rows;
    std::vector<std::wstring> m_expandedApps;
    std::vector<WidgetConfig> m_panelWidgets;
    std::vector<widget_gallery::WidgetSize> m_panelSizes;
    bool m_editingWidgets = false;
    int m_hoverWidget = -1;
    bool m_keyFocus = false;  // 编辑态键盘选中：仅键盘操作后显示焦点描边，鼠标移动即交还悬停
    int m_dragWidget = -1;
    int m_dropWidget = -1;
    float m_dragStartX = 0.0f;
    float m_dragStartY = 0.0f;
    bool m_dragMoved = false;
    float m_panelMouseX = 0.0f;
    float m_panelMouseY = 0.0f;
    PanelWidgetHost m_widgetHost;
    std::function<std::vector<WidgetConfig>()> m_getPanelWidgets;
    std::function<void(const std::vector<WidgetConfig>&)> m_setPanelWidgets;
    std::function<void()> m_onOpenWidgetGallery;
    std::vector<std::wstring> m_panelHostTypes;
    std::vector<std::pair<float, float>> m_panelHostDims;
    float m_panelHostDpi = 0.0f;
    std::wstring m_itemsSig;

    std::vector<SystemNotificationItem> m_items;
    std::vector<CardVisualSlot> m_cardSlots;
    Spring m_scrollSpring{0.0f, 0.0f, 0.0f};
    float m_maxScrollDip = 0.0f;
    bool m_scrollingAnim = false;
    bool m_hasDetail = false;
    SystemNotificationItem m_detailItem{};

    SystemNotificationItem m_bannerItem{};
    std::deque<PendingBanner> m_bannerQueue;
    bool m_bannerHoverClose = false;
    bool m_bannerPointerOver = false;
    int m_bannerTargetLeftPx = 0;
    int m_bannerTargetTopPx = 0;
    BannerAnimPhase m_bannerPhase = BannerAnimPhase::None;
    Spring m_bannerSlide{0.0f, 0.0f, 1.0f};
    float m_bannerExitSec = 0.0f;

    // 0 阻塞两级图标缓存（内存缓存 + 后台异步提取队列；由 shared_ptr 托管防止后台线程析构 UAF）
    std::shared_ptr<SharedIconState> m_iconState = std::make_shared<SharedIconState>();
};
