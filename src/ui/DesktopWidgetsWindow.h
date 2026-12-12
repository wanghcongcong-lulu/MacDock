#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/ClipboardService.h"
#include "shell/IslandHubService.h"
#include "shell/MediaSession.h"
#include "shell/SystemAudio.h"
#include "shell/WeatherService.h"
#include "ui/TextEditLogic.h"
#include "widgets/ProviderStore.h"

class CompositionHost;
class ContextMenuWindow;
class GraphicsDevice;

// macOS 桌面级多小组件与智能堆叠管理器（v3.4 扩充至 9 款可交互组件 + 原生组件堆叠 Smart Stack）：
// 1. clock    - 指针表盘 + 数字时间双显时钟
// 2. weather  - 实时城市天气与温湿度
// 3. calendar - 可翻月当月日历
// 4. sysmon   - CPU / 内存实时进度监控
// 5. note     - 桌面快捷便签（支持直接点击进入中英文/IME/粘贴实时打字编辑）
// 6. battery  - 电池电量圆环、电源状态与预计充满所需时间
// 7. music    - 黑胶唱片封面、同步歌词与切歌播放控制
// 8. pomodoro - macOS 专注番茄钟（25:00 环形倒计时，点击开始/暂停/重置）
// 9. ai       - 桌面 AI 用量监控（单组件同时展示 3 个 AI 服务额度，支持翻页浏览全部 7 大服务）
// 10. docs     - macOS 文档目录映射小组件（实时映射任意文件夹、真实图标列表、滚轮浏览、拖拽归档与一键打开）
// 11. clipboard - 全能分类粘贴板小组件
// 12. aviation  - 航空仪表盘实时硬件遥测小组件（三半圆弧表盘 + 10 分钟折线趋势 + 四项使用率进度条 + 频率/功耗/温度）
class DesktopWidgetsWindow {
public:
    struct Callbacks {
        std::function<void(const std::wstring& id, float xDip, float yDip)> onWidgetMoved;
        std::function<void(const std::wstring& srcId, const std::wstring& dstId)> onWidgetsStacked;
        std::function<void(const std::wstring& id)> onUnstackWidget;
        std::function<void(const std::wstring& stackId)> onDissolveStack;
        std::function<void(const std::wstring& id)> onRemoveWidget;
        std::function<void()> onOpenWidgetManager;
        std::function<void()> onOpenAiSettings;
        std::function<void(const std::wstring& note)> onNoteChanged;
        std::function<void()> onOpenMusicPlayer;
        std::function<void(const std::wstring& newFolder)> onDocFolderChanged;
        std::function<void()> onAutoArrangeWidgets;
        std::function<void()> onBatteryPowerSaverToggled;
        std::function<void(const std::wstring& newCity)> onWeatherCityChanged;
        std::function<void(const std::wstring& id, bool toggleGlobal)> onToggleTransparent;
    };

    DesktopWidgetsWindow() = default;
    DesktopWidgetsWindow(const DesktopWidgetsWindow&) = delete;
    DesktopWidgetsWindow& operator=(const DesktopWidgetsWindow&) = delete;
    ~DesktopWidgetsWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, WeatherService& weather,
                    MediaSession& media, ContextMenuWindow& contextMenu, Callbacks callbacks,
                    ClipboardService* clipboard = nullptr);
    void Configure(bool enabled, const std::vector<WidgetConfig>& widgets, const std::wstring& weatherCity,
                   const std::wstring& quickNote, HMONITOR monitor, float dpiScale, const Theme& theme,
                   const std::wstring& docFolderPath = L"", bool globalTransparent = false,
                   float widgetOpacity = 0.36f, bool pureLiquidStyle = false);
    void ApplyTheme(const Theme& theme, bool globalTransparent = false, float widgetOpacity = 0.36f,
                    bool pureLiquidStyle = false);
    void SyncQuickNote(const std::wstring& quickNote);
    void SetDocFolderPath(const std::wstring& docFolderPath);
    void ChooseDocsMappedFolder(HWND ownerHwnd);
    void UpdateAiSnapshot(const IslandHubSnapshot& snap);
    void RefreshClipboardWidgets();
    void RefreshBatteryWidgets();
    void EnsureAboveDesktopLayer();
    void ReleaseSurfaces();
    size_t ActiveWidgetCount() const;

    // ---- 通知中心面板宿主：无窗口实例，内容绘制与桌面共用 DrawWidgetContent ----
    // sizesDip 为面板网格给出的每张卡片 DIP 尺寸（与 widgets 一一对应）；onDirty 在某张需要重绘时回调其下标。
    void ConfigurePanel(const std::vector<WidgetConfig>& widgets, const std::vector<std::pair<float, float>>& sizesDip,
                        float dpiScale, std::function<void(size_t index)> onDirty);
    void ReleasePanel();
    size_t PanelWidgetCount() const { return m_panelInstances.size(); }
    // ctx 原点为卡片左上角，wPx/hPx 为卡片像素尺寸。
    void DrawPanelWidget(size_t index, ID2D1DeviceContext* ctx, float wPx, float hPx);
    // 面板可见时的周期刷新（时钟/番茄钟/音乐等），需要重绘的实例经 onDirty 回调。
    void TickPanelWidgets();
    // 面板内组件被点击：局部 DIP 坐标，只处理不依赖窗口的交互（播放控制/翻月/番茄钟/AI 翻页）。
    void PanelWidgetClick(size_t index, float localX, float localY);
    // 第三方基础卡片：宿主共享提供方存储（清单发现/数据读取与快照缓存）。
    void SetProviderStore(widget_providers::ProviderStore* store) { m_providerStore = store; }
    std::vector<widget_gallery::WidgetSize> PanelWidgetSizes(const WidgetConfig& cfg) const;

private:
    struct PomodoroState {
        bool running = false;
        bool breakMode = false;
        int remainSec = 25 * 60;
        ULONGLONG endTickMs = 0;
    };

    struct DocMappedEntry {
        std::wstring name;
        std::wstring fullPath;
        std::wstring metaText;
        bool isDirectory = false;
        uint64_t writeTimeKey = 0;
        IconBitmap icon;
        winrt::com_ptr<ID2D1Bitmap1> gpuBmp;
    };

    struct WidgetInstance {
        DesktopWidgetsWindow* owner = nullptr;
        WidgetConfig cfg;
        std::vector<WidgetConfig> members;
        int activeMember = 0;

        HWND hwnd = nullptr;
        GlassSurfaceWindow glass;
        winrt::com_ptr<IDWriteTextFormat> bigFmt;
        winrt::com_ptr<IDWriteTextFormat> titleFmt;
        winrt::com_ptr<IDWriteTextFormat> bodyFmt;
        winrt::com_ptr<IDWriteTextFormat> smallFmt;
        winrt::com_ptr<IDWriteTextFormat> tinyFmt;
        winrt::com_ptr<IDWriteTextFormat> centerFmt;
        winrt::com_ptr<IDWriteTextFormat> avTitleFmt;
        winrt::com_ptr<IDWriteTextFormat> avValFmt;
        winrt::com_ptr<IDWriteTextFormat> avBotValFmt;
        winrt::com_ptr<IDWriteTextFormat> avRightSmallFmt;
        winrt::com_ptr<IDWriteTextFormat> avRightTinyFmt;
        winrt::com_ptr<IDWriteTextFormat> avCenterTinyFmt;
        float widthDip = 280.0f;
        float heightDip = 148.0f;
        bool mouseDown = false;
        bool dragging = false;
        POINT pressScreenPt{};
        POINT dragOffset{};
        int calYear = 2026;
        int calMonth = 1;
        int aiPage = 0;
        // 第三方基础卡片实例状态
        std::wstring providerAppName;
        std::wstring providerWidgetName;
        std::wstring providerTemplate;
        widget_providers::CardData providerData;
        bool providerHasData = false;
        bool providerMissing = false;
        bool providerStale = false;
        ULONGLONG providerNextPollMs = 0;
        std::wstring providerImageKey;
        winrt::com_ptr<ID2D1Bitmap1> providerImageBmp;
        int aviationPage = 0;  // 0: 内存, 1: 处理器, 2: 独显, 3: 集显

        // 便签组件直接编辑状态
        bool editingNote = false;
        bool enteringEditNote = false;
        bool caretVisible = true;
        bool selectingNote = false;
        float noteScrollDip = 0.0f;
        text_edit::TextEditState noteEdit;
        text_edit::DrawEditResult noteCaretRes{};
        winrt::com_ptr<IDWriteTextFormat> noteEditFmt;

        // 天气小组件内联城市搜索状态
        bool editingWeatherCity = false;
        bool enteringWeatherEdit = false;
        std::wstring weatherCityDraft;
        text_edit::TextEditState weatherEdit;
        text_edit::DrawEditResult weatherCaretRes{};
        winrt::com_ptr<IDWriteTextFormat> weatherEditFmt;

        // 专注番茄钟状态（时间戳驱动，切页与 Configure 期间无损保留）
        bool pomoRunning = false;
        bool pomoBreakMode = false;
        int pomoRemainSec = 25 * 60;
        ULONGLONG pomoEndTickMs = 0;

        // macOS 文档映射小组件状态
        std::vector<DocMappedEntry> docEntries;
        uint64_t docDirSig = 0;
        std::wstring lastWeatherSig;
        float docScrollDip = 0.0f;
        float docMaxScrollDip = 0.0f;
        int docHoverIdx = -1;
        int docHoverBtn = 0;  // 1: 更改目录, 2: 打开文件夹

        // 全能分类粘贴板小组件状态（文字 / 链接 / 图片 / 文件 / 视频）
        clipboard_logic::ClipboardCategory clipCategory = clipboard_logic::ClipboardCategory::All;
        float clipScrollDip = 0.0f;
        float clipMaxScrollDip = 0.0f;
        int clipHoverIdx = -1;
        int clipHoverAction = 0;  // 0: row, 1: pin, 2: open, 3: delete
        int clipHoverTab = -1;
        std::wstring clipJustCopiedId;
        ULONGLONG clipJustCopiedUntilMs = 0;
        std::unordered_map<std::wstring, winrt::com_ptr<ID2D1Bitmap1>> clipThumbGpu;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, WidgetInstance& w, UINT msg, WPARAM wParam, LPARAM lParam);

    void SwitchStackMember(WidgetInstance& w, int nextIdx);
    void BeginEditNote(WidgetInstance& w);
    void EndEditNote(WidgetInstance& w);
    void BeginEditWeatherCity(WidgetInstance& w);
    void EndEditWeatherCity(WidgetInstance& w, bool commit);
    void RefreshDocsWidgetEntries(WidgetInstance& w, bool forceReload = false);
    std::wstring EffectiveDocFolderPath() const;
    WidgetInstance* FindInstanceByWidgetId(const std::wstring& widgetId);
    std::vector<AiQuotaStatusItem> BuildEffectiveAiList() const;
    void SyncPomodoroFromClock(WidgetInstance& w);
    void SavePomodoroState(const WidgetInstance& w);
    void LoadPomodoroState(WidgetInstance& w);
    void CheckBackgroundPomodoroAlarms();
    void SampleAndPushAviation();
    void LoadProviderInstance(WidgetInstance& w);
    bool RefreshProviderCard(WidgetInstance& w, bool force);
    void DrawProviderCard(ID2D1DeviceContext* ctx, WidgetInstance& w, float s, float wPx, float hPx,
                          ID2D1SolidColorBrush* textB, ID2D1SolidColorBrush* subB,
                          ID2D1SolidColorBrush* accentB);
    void PruneClipboardThumbCache(WidgetInstance& w);
    void DestroyAllInstances();
    void CreateInstance(const std::vector<WidgetConfig>& groupMembers);
    void CreateInstanceFormats(WidgetInstance& w);
    void RedrawWidget(WidgetInstance& w);
    void DrawWidgetContent(ID2D1DeviceContext* ctx, WidgetInstance& w, float s, float wPx, float hPx);
    bool IsInstanceTransparent(const WidgetInstance& w) const;
    void ComputeCardBlurAndAlpha(const WidgetInstance& w, float& outBlurDip, float& outCardAlpha) const;

    HINSTANCE m_hInst = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    WeatherService* m_weather = nullptr;
    MediaSession* m_media = nullptr;
    ClipboardService* m_clipboard = nullptr;
    ContextMenuWindow* m_contextMenu = nullptr;
    Callbacks m_callbacks;
    std::function<void(WidgetInstance&)> m_onPanelWidgetDirty;  // 无窗口（面板）实例需要重绘时通知面板宿主

    SystemAudio m_sampler;
    SystemMetrics m_metrics{};
    BatteryInfo m_battery{};
    AviationTelemetrySnapshot m_aviation{};
    std::vector<float> m_avHistRam;
    std::vector<float> m_avHistCpu;
    std::vector<float> m_avHistDgpu;
    std::vector<float> m_avHistIgpu;
    MediaSnapshot m_mediaSnap{};
    IslandHubSnapshot m_aiSnap{};
    bool m_enabled = false;
    bool m_globalTransparent = false;
    bool m_pureLiquidStyle = false;
    float m_widgetOpacity = 0.36f;
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    HMONITOR m_monitor = nullptr;
    int m_monLeftPx = 0;
    int m_monTopPx = 0;
    int m_workLeftPx = 0;
    int m_workTopPx = 0;
    int m_workRightPx = 1920;
    int m_workBottomPx = 1080;
    std::wstring m_weatherCity;
    std::wstring m_quickNote;
    std::wstring m_docFolderPath;
    std::unordered_map<std::wstring, PomodoroState> m_pomoStates;

    std::vector<std::unique_ptr<WidgetInstance>> m_instances;
    std::vector<std::unique_ptr<WidgetInstance>> m_panelInstances;  // 通知中心面板内（无 HWND）
    widget_providers::ProviderStore* m_providerStore = nullptr;
    float m_panelDpiScale = 1.0f;
};
