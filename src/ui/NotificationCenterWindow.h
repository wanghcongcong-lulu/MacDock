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

#include "app/Theme.h"
#include "core/Spring.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/IconExtractor.h"
#include "shell/NotificationFeed.h"
#include "shell/SystemAudio.h"
#include "ui/NotificationPress.h"
#include "ui/TextEditLogic.h"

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

    NotificationCenterWindow() = default;
    NotificationCenterWindow(const NotificationCenterWindow&) = delete;
    NotificationCenterWindow& operator=(const NotificationCenterWindow&) = delete;
    ~NotificationCenterWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, NotificationFeed& feed,
                    NoteChangedCallback onNoteChanged, ItemActivateCallback onActivateItem,
                    WakeCallback onWake = {}, IconLookupCallback onLookupIcon = {});
    void SetSilenceCallbacks(ToggleDndCallback onToggleDnd, MuteAppCallback onMuteApp);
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
    void ClearPendingBanners();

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
    void SyncCardSlots(bool snapPositions);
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
    void LayoutPanel(HMONITOR monitor, float dpiScale, bool opening);
    void LayoutBanner(HMONITOR monitor, float dpiScale, bool opening);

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

    SystemAudio m_metricsSampler;
    SystemMetrics m_metrics{};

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
    float m_bannerScale = 1.0f;
    Theme m_bannerTheme{};
    bool m_layoutPanelBusy = false;
    bool m_layoutBannerBusy = false;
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
    int m_activeTab = 0;  // 0=系统通知列表, 1=小组件与便签
    bool m_editingNote = false;
    int m_calYear = 2026;
    int m_calMonth = 1;
    std::wstring m_note;
    text_edit::TextEditState m_noteEdit{};
    text_edit::DrawEditResult m_noteCaret{};
    bool m_followNoteCaret = true;
    float m_widgetScrollDip = 0.0f;

    std::vector<SystemNotificationItem> m_items;
    std::vector<CardVisualSlot> m_cardSlots;
    Spring m_scrollSpring{0.0f, 0.0f, 0.0f};
    float m_maxScrollDip = 0.0f;
    bool m_scrollingAnim = false;
    bool m_hasDetail = false;
    SystemNotificationItem m_detailItem{};
    float m_detailScrollDip = 0.0f;
    float m_detailMaxScrollDip = 0.0f;

    notification_click::Press m_panelPress, m_bannerPress;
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
