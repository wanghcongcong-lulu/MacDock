#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/Config.h"
#include "ui/DockLooks.h"
#include "render/GlassOptics.h"
#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/BugReportService.h"
#include "shell/IconExtractor.h"
#include "shell/UpdateChecker.h"
#include "shell/WallpaperManager.h"
#include "ui/TextEditLogic.h"

class CompositionHost;
class GraphicsDevice;

struct SettingsCallbacks {
    std::function<void(const DockConfig& updated, bool persist)> onConfigChanged;
    std::function<void()> onOpenConfigFile;
    std::function<void()> onRestoreDefaults;
    std::function<void()> onOpenControlCenter;
    std::function<void()> onOpenNotificationCenter;
    std::function<void()> onOpenLaunchpad;
    std::function<void()> onOpenSpotlight;
    std::function<void()> onOpenMissionControl;
    std::function<void()> onRestoreSystemTaskbar;
    std::function<void()> onRefreshWeather;
    std::function<void()> onAddDockItem;
    std::function<void()> onChooseMusicApp;
    std::function<void()> onResetMusicApp;
    std::function<void(HWND settingsHwnd)> onMinimizeSettings;

    // v3.3 新增回调
    std::function<void()> onOpenIPhoneMirror;
    std::function<void()> onSyncIslandHub;
    std::function<void()> onCheckUpdates;
    std::function<void()> onUpgradeNow;
    std::function<void(int index)> onSelectWallpaper;
    std::function<void()> onNextWallpaper;
    std::function<void()> onImportWallpapers;

    // v3.4.1 桌面文件夹收纳框与一键苹果字体引擎回调
    std::function<void()> onCreateDesktopBox;
    std::function<void()> onAutoOrganizeDesktop;
    std::function<void()> onImportAppleFonts;
    std::function<void()> onRestoreWindowsFonts;
    std::function<void()> onAddLaunchpadApp;

    // v3.4.8 文档映射小组件目录选择与一键删除全部桌面收纳筐回调
    std::function<void(HWND ownerHwnd)> onChooseDocWidgetFolder;
    std::function<void()> onDissolveAllDesktopBoxes;

    // v3.5.1 重载动态壁纸引擎回调
    std::function<void()> onReloadDynamicWallpaper;

    // v3.6.1 读取近期发送过通知的应用名称列表（供「按应用静默」黑名单一键勾选）
    std::function<std::vector<std::wstring>()> onQueryKnownNotifApps;

    // Item 26 重新打开交互式核心功能引导（含「偏好设置」入口位置与开启方式指引）
    std::function<void()> onOpenOnboarding;
    // 导入预设需要明确的同步保存结果，普通实时预览仍走 onConfigChanged。
    std::function<bool(const DockConfig&)> onImportPreset;
    // 仅设置页主动编辑热键时，注册与写盘均成功才返回空串。
    std::function<std::wstring(const DockConfig&)> onCommitHotkeys;
    std::function<std::wstring()> onQueryHotkeyWarning;
};

// MacDock v3.5.1 旗舰 10 分栏系统偏好设置中心（开发者：爱运动的Cc）：
// • 支持滑块、开关、分段选择、内联单/多行全功能光标文本输入框（方向键/Home/End/Delete/鼠标定位/选区/IME）、壁纸画廊网格与双收款码高清渲染
class SettingsWindow {
public:
    SettingsWindow() = default;
    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;
    ~SettingsWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    WallpaperManager* wallpaperMgr, UpdateChecker* updateChecker,
                    BugReportService* bugService, SettingsCallbacks callbacks);
    void Show(const DockConfig& config, const Theme& theme, float dpiScale, int initialTab = -1);
    void Minimize();
    void Hide();
    void ReleaseSurfaces();
    void RebuildAfterDeviceLoss(const Theme& theme);
    void ApplyTheme(const Theme& theme);
    void SyncConfig(const DockConfig& config);
    void RefreshDynamicPanels();
    void PollInstallerStatus();
    bool IsVisible() const { return m_visible; }
    bool NotifyHotkeyCollision();
    bool IsWindowMinimized() const { return m_hwnd && ::IsIconic(m_hwnd) != FALSE; }
    HWND Hwnd() const { return m_hwnd; }

private:
    struct RectF {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        bool Contains(float px, float py) const {
            return px >= x && px <= x + w && py >= y && py <= y + h;
        }
    };

    enum class ControlKind {
        TrafficBtn,
        TabBtn,
        Slider,
        Toggle,
        Segment,
        ActionBtn,
        TextInput,
        WallpaperTile,
    };

    struct ControlItem {
        ControlKind kind = ControlKind::Toggle;
        int id = 0;
        std::wstring label;
        std::wstring subtitle;
        std::wstring placeholder;
        RectF rect{};
        RectF interactiveRect{};
        float minVal = 0.0f;
        float maxVal = 1.0f;
        float step = 0.0f;
        int segmentIndex = 0;
        bool primary = false;
        bool fixedSidebar = false;
        bool secretMask = false;
        bool multiline = false;
        std::wstring payload;
        bool disabled = false;
    };

    struct InfoLine {
        std::wstring text;
        float yDip = 0.0f;
        bool dim = true;
        bool insideCard = false;
    };

    struct RowDivider {
        float x1 = 0.0f;
        float x2 = 0.0f;
        float yDip = 0.0f;
    };

    struct SettingsSearchHit {
        int tabIndex = 0;
        std::wstring title;
        std::wstring subtitle;
        std::wstring sectionKeyword;
    };

    struct AsyncUiBridge {
        std::atomic<bool> alive{true};
        std::mutex mu;
        std::deque<std::function<void()>> queue;
        HWND hwnd = nullptr;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void BuildLayout();
    bool UpdatePanelHeightForMonitor(HMONITOR mon);
    void RecreateTextFormats();
    void RebuildPresentation(HMONITOR targetMon);
    void CenterOnCurrentMonitor();
    void RedrawContent();
    void LoadDonationQrBitmaps();
    static void PostUiTaskToBridge(const std::shared_ptr<AsyncUiBridge>& bridge, std::function<void()> fn);
    void PostUiTask(std::function<void()> fn);
    void DrainUiTasks();
    void ScheduleTextCommitDebounce();
    void FlushPendingTextCommit();
    void FocusTextInput(int id, bool selectAll = false);
    void BlurTextInput();
    void ResetCaretBlink();
    void SyncFocusedImePos();
    const ControlItem* FindControlById(int id) const;
    void LoadAiQuotaDrafts();

    float GetSliderValue(int id) const;
    void SetSliderValue(int id, float value, bool persist);
    bool GetToggleValue(int id) const;
    void ToggleItem(int id);
    bool IsWidgetTypeActive(const std::wstring& type) const;
    void ToggleWidgetType(const std::wstring& type);
    int GetSegmentSelected(int id) const;
    void SelectSegment(int id, int segIndex);
    std::wstring FormatSliderValue(int id, float value) const;
    std::wstring GetTextInputValue(int id) const;
    void SetTextInputValue(int id, const std::wstring& val, bool persist);
    static std::wstring* HotkeyFieldForSlot(DockConfig& config, int slot);
    void CommitHotkeyEdit(DockConfig proposed, std::wstring success = {}, int slot = -1);
    bool HandleHotkeyRecordKey(WPARAM wParam);
    void UpdateSliderFromDipX(int controlIdx, float dipX, bool persist);
    int HitTestControl(float dipX, float dipY) const;

    void LoadEmailDraftFromSelection();
    void ApplyWeatherCitySearch(const std::wstring& rawCity);
    void JumpToSearchResult(SettingsSearchHit hit);
    void NavigateSettings(int tab, float scroll=0.f, bool remember=true);
    void BrowseSettings(bool forward);
    void EndSettingsSearch();
    void HighlightSearchResult(int index);
    std::vector<SettingsSearchHit> QuerySettingsSearch(const std::wstring& query) const;

    HWND m_hwnd = nullptr;
    HINSTANCE m_hInst = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    GlassSurfaceWindow m_glass;
    WallpaperManager* m_wallpaperMgr = nullptr;
    UpdateChecker* m_updateChecker = nullptr;
    BugReportService* m_bugService = nullptr;
    SettingsCallbacks m_callbacks;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_headerTitleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_sectionFmt;
    winrt::com_ptr<IDWriteTextFormat> m_labelFmt;
    winrt::com_ptr<IDWriteTextFormat> m_editFmt;
    winrt::com_ptr<IDWriteTextFormat> m_subFmt;
    winrt::com_ptr<IDWriteTextFormat> m_valueFmt;
    winrt::com_ptr<IDWriteTextFormat> m_centerFmt;
    winrt::com_ptr<IDWriteTextFormat> m_tabFmt, m_selectedTabFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallCenterFmt;

    IconBitmap m_wechatQrBmp;
    IconBitmap m_alipayQrBmp;
    winrt::com_ptr<ID2D1Bitmap1> m_wechatQrGpu;
    winrt::com_ptr<ID2D1Bitmap1> m_alipayQrGpu;
    std::unordered_map<std::wstring, winrt::com_ptr<ID2D1Bitmap1>> m_wpThumbGpuCache;

    bool m_visible = false;
    bool m_autoStart = false;
    int m_activeTab = 0;  // 0..9 十大分栏
    bool m_awaitingInstallerStatus = false;
    ULONGLONG m_lastInstallerStatusPoll = 0;
    int m_selectedAiIdx = 0;
    std::wstring m_draftAiTotal;
    std::wstring m_draftAiUsed;
    int m_selectedEmailIdx = 0;
    std::wstring m_draftEmailAddr;
    std::wstring m_draftEmailHost;
    std::wstring m_draftEmailAuth;
    int m_bugCategoryIdx = 0;
    std::wstring m_bugTitleDraft;
    std::wstring m_bugDescDraft;
    std::wstring m_bugContactDraft;
    std::wstring m_adminKeyDraft;
    std::wstring m_muteAppDraft;
    std::wstring m_settingsSearchDraft;
    std::wstring m_weatherCityDraft;
    std::wstring m_weatherSearchHint;
    std::vector<SettingsSearchHit> m_searchHits;
    int m_searchSelection=0;
    float m_beforeSearchScroll=0.f;
    struct Location { int tab; float scroll; };
    std::deque<Location> m_back, m_forward;
    struct Press { int id=-1, segment=-1; std::wstring payload, label; };
    Press m_press, m_rightPress;
    bool m_showAdminLoginBox = false;
    std::wstring m_bugLocalHint;
    std::vector<BugImageAttachment> m_bugAttachments;
    std::vector<winrt::com_ptr<ID2D1Bitmap1>> m_bugAttachGpus;
    float m_bugThumbYDip = -1.0f;
    int m_focusedInputId = 0;
    int m_recordingHotkeySlot = -1;
    std::wstring m_hotkeyRecordHint;
    int m_hotkeyFeedbackSlot = -1;
    text_edit::TextEditState m_editState;
    text_edit::DrawEditResult m_lastCaretRes{};
    bool m_caretBlinkOn = true;
    bool m_selectingText = false;
    bool m_textInputDirty = false;
    wchar_t m_pendingHighSurrogate = 0;
    float m_donateQrYDip = -1.0f;

    std::shared_ptr<AsyncUiBridge> m_asyncBridge = std::make_shared<AsyncUiBridge>();

    Theme m_theme{};
    DockConfig m_config{};
    dock_looks::History m_lookHistory;
    float m_dpiScale = 1.0f;

    float m_panelW = 890.0f;
    float m_panelH = 724.0f;
    float m_sidebarW = 224.0f;
    float m_shadowPad = 14.0f;
    float m_scrollDip = 0.0f;
    float m_maxScrollDip = 0.0f;

    std::vector<RowDivider> m_rowDividers;
    std::vector<std::pair<std::wstring, float>> m_sectionHeaders;
    std::vector<InfoLine> m_infoLines;
    std::vector<ControlItem> m_controls;

    int m_hoverCtrl = -1;
    LiquidGlass::optics::Transition m_lensTravel;
    bool m_lensIsTab = false;
    bool m_hoverTrafficGroup = false;
    int m_activeSliderCtrl = -1;
    bool m_draggingWindow = false;
    bool m_draggingScrollbar = false;
    POINT m_dragWindowOffset{};
};
