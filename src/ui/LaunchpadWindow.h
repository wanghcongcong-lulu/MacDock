#pragma once

#include <atomic>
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
#include "ui/DesktopBoxLogic.h"
#include "ui/LaunchpadLogic.h"
#include "ui/TextEditLogic.h"

class CompositionHost;
class ContextMenuWindow;
class GraphicsDevice;

// 1:1 macOS Sequoia / Tahoe 高刷透明毛玻璃启动台（Launchpad v3.4.1）：
// • 120Hz~240Hz 原生 VSync 零重绘动画：分离静态顶栏画布与独立 GPU 图标层 (m_gridVisual)，缩放与翻页滑动全程由
//   DirectComposition 矩阵硬件合成，帧率对齐灵动岛！
// • 同步 Dock 毛玻璃主题：自动继承程序坞冰晶/凝霜/极光/黑曜石材质与浓度，通透折射桌面壁纸
// • 可选双栏布局（默认关闭）：左侧展示「常用应用」，右侧展示「全部应用」；支持七大智能分类切换与自定义分类
// • 自定义移除图标但不卸载应用：右键可一键从启动台隐藏多余图标，并支持在设置或空白处右键随时恢复
class LaunchpadWindow {
public:
    struct Callbacks {
        std::function<bool(const std::wstring& target,const std::wstring& args)> isPinned;
        std::function<bool(const DockItemConfig& item)> onTogglePin;
        std::function<void(bool windowed)> onWindowedModeChanged;
        std::function<void(bool dualPane)> onDualPaneChanged;
        std::function<void(bool hideAppNames)> onHideAppNamesChanged;
        std::function<void(const std::wstring& targetLower)> onHideApp;
        std::function<void()> onRestoreHiddenApps;
        std::function<void(const std::wstring& targetLower, const std::wstring& category)> onSetAppCategory;
        std::function<void(const std::wstring& targetLower)> onRecordAppLaunch;
        std::function<void()> onWakeAnimation;
        std::function<void(const std::wstring& glassStyle, float opacity, float blur, float wDip, float hDip)>
            onGlassAppearanceChanged;
        std::function<void(const std::vector<std::wstring>& hiddenTargets)> onSyncHiddenApps;
        std::function<void(const std::vector<DockItemConfig>& customApps)> onSyncCustomApps;
    };

    LaunchpadWindow() = default;
    LaunchpadWindow(const LaunchpadWindow&) = delete;
    LaunchpadWindow& operator=(const LaunchpadWindow&) = delete;
    ~LaunchpadWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    ContextMenuWindow& contextMenu, Callbacks callbacks);
    void PrewarmAsync(const DockConfig& config, float dpiScale);
    void Toggle(const DockConfig& config, HMONITOR monitor, float dpiScale, const Theme& sysTheme);
    void SyncConfig(const DockConfig& config, const Theme& sysTheme);
    void SetWindowedMode(bool windowed);
    void SetDualPaneMode(bool dualPane);
    void SetHideAppNames(bool hideAppNames);
    void PromptAndAddCustomApps();
    size_t AddCustomAppPaths(const std::vector<std::wstring>& paths);
    bool Step(float dt);
    void Hide();
    void InvalidateGpuIcons();
    void ReleaseIconAndGridSurfaces();
    bool IsVisible() const { return m_visible; }
    // 不可见的启动台绝不可能处于动画态：根治 Hide() 后收到延迟 WM_MOUSELEAVE 把 m_animating 锁死为 true 导致 Dock 隐藏/同步永久停摆！
    bool IsAnimating() const {
        return launchpad_logic::IsLaunchpadAnimationActive(m_visible, m_animating, m_fisheyeAnimating);
    }
    size_t AppCount() const;

    // 提取中文字符串拼音首字母（支持 GB2312 一/二级常用汉字与品牌字，供单元测试验证）。
    static std::wstring ExtractPinyinInitials(const std::wstring& text);
    // 提取中文字符串全拼（常用应用高频汉字全拼映射，支持 weixin / wangyiyun / bilibili 等全拼搜索）。
    static std::wstring ExtractPinyinFull(const std::wstring& text);

private:
    struct ScannedAppData {
        std::wstring name;
        std::wstring nameLower;
        std::wstring pinyinInitials;
        std::wstring pinyinFull;
        std::wstring targetStemLower;
        std::wstring targetLower;
        std::wstring target;
        std::wstring args;
        std::wstring autoCategory;
    };

    struct IconLoadJob {
        std::wstring iconKey;
        std::wstring target;
        std::wstring name;
        bool priority = false;
    };

    struct DecodedIconResult {
        std::wstring iconKey;
        IconBitmap icon;
        bool isMacReplaced = false;
        bool needsSquirclePlate = false;
        bool isPriority = false;
    };

    struct SharedBgState {
        std::mutex mutex;
        std::atomic<bool> shuttingDown{false};
        std::atomic<bool> bgLoading{false};
        std::atomic<bool> prewarmScanning{false};
        std::atomic<bool> isAnimating{false};
        std::atomic<uint64_t> iconGeneration{0};
        std::atomic<HWND> notifyHwnd{nullptr};

        bool hasPendingScannedApps = false;
        std::vector<ScannedAppData> pendingScannedApps;
        float pendingScanDpi = 1.0f;
        bool pendingScanUseMac = true;

        std::vector<IconLoadJob> priorityQueue;
        std::vector<IconLoadJob> normalQueue;
        std::unordered_set<std::wstring> decodedTargets;
        std::vector<DecodedIconResult> completedIcons;
        uint64_t completedGeneration = 0;
    };

    struct AppEntry {
        std::wstring stateKey;
        std::wstring displayLabel;
        std::wstring bakedLabel;
        std::wstring name;
        std::wstring nameLower;
        std::wstring pinyinInitials;
        std::wstring pinyinFull;
        std::wstring targetStemLower;
        std::wstring targetLower;
        std::wstring target;
        std::wstring args;
        std::wstring autoCategory;
        IconBitmap icon;
        winrt::com_ptr<ID2D1Bitmap1> gpuBitmap;
        wuc::CompositionDrawingSurface gpuIconSurface{nullptr};
        wuc::CompositionSurfaceBrush gpuIconBrush{nullptr};
        int gpuIconSurfacePx = 0;
        bool gpuIconHadPlate = false;
        wuc::CompositionDrawingSurface labelSurface{nullptr};
        wuc::CompositionSurfaceBrush labelBrush{nullptr};
        int labelSurfW = 0;
        int labelSurfH = 0;
        bool labelDark = true;
        float labelDpi = 0.0f;
        winrt::com_ptr<IDWriteTextLayout> nameLayout;
        float nameLayoutWidthPx = 0.0f;
        bool isMacReplaced = false;
        bool needsSquirclePlate = false;
        bool iconReady = false;
    };

    struct CellSlot {
        size_t appIndex = 0;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 112.0f;
        float hDip = 112.0f;
        bool isFrequentPane = false;
        bool pinned = false;
        bool selectedInMode = false;
        Spring magScale{1.0f, 0.0f, 1.0f};
        Spring magLift{0.0f, 0.0f, 0.0f};
        Spring pushX{0.0f, 0.0f, 0.0f};
        Spring pushY{0.0f, 0.0f, 0.0f};
        wuc::SpriteVisual selectVisual{nullptr};
        wuc::SpriteVisual iconVisual{nullptr};
        wuc::SpriteVisual badgeVisual{nullptr};
        wuc::SpriteVisual labelVisual{nullptr};
        wuc::CompositionDrawingSurface labelSurface{nullptr};
        wuc::CompositionSurfaceBrush labelBrush{nullptr};
        int labelSurfW = 0;
        int labelSurfH = 0;
        bool hasVisibleBadge = false;
        bool cachedSelectVis = false;
        bool slotVisCacheInit = false;
        float cachedBaseIconPx = -1.0f;
    };

    struct CategoryPillRect {
        std::wstring id;
        std::wstring label;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 0.0f;
        float hDip = 0.0f;
    };

    struct TopActionPill {
        int id = 0;
        std::wstring label;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 0.0f;
        float hDip = 29.0f;
        int accentKind = 0;  // 0=normal, 1=blue, 2=dangerRed, 3=emeraldGreen
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void EnsureAppsScanned(const std::vector<DockItemConfig>& pinned);
    bool ApplyPendingScannedApps();
    bool DrainCompletedIcons();
    void SyncIconLoadQueue();
    void RebuildAppIndexMap();
    size_t CountExistingHiddenApps() const;
    void StartBackgroundIconLoader();
    void RebuildFiltered();
    void RebuildPageSlots();
    void LaunchEntry(const std::wstring& target, const std::wstring& args, const std::wstring& key);
    void RebuildTopActionPills();
    void UpdateFisheyeTargets(bool pointerActive);
    void PersistHiddenTargets();
    void ApplyVisualTransforms();
    void EnsureSharedSlotBrushes();
    void EnsureAppIconSurface(AppEntry& app, int targetPx);
    void EnsureAppLabelSurface(AppEntry& app, int lw, int lh, bool darkTheme, float dpiScale);
    bool UploadVisibleIconsBudgeted(int maxCount);
    int EffectiveIconTexPx() const {
        return std::clamp(static_cast<int>(std::ceil(68.0f * 1.38f * m_dpiScale)), 96, 144);
    }
    void SyncSlotVisualTree();
    void ApplySlotVisualTransforms();
    void Redraw();
    void RedrawChromeOnly();
    void RedrawGridOnly();
    void SyncSearchImePos();
    std::wstring ActionAt(float x, float y) const;
    int HitTestCell(float dipX, float dipY) const;
    int HitTestCategoryPill(float dipX, float dipY) const;
    int HitTestTopPill(float dipX, float dipY) const;
    bool IsPointInSearchBox(float dipX, float dipY, bool& outHitClear) const;
    bool IsPointInDualPaneButton(float dipX, float dipY) const;
    bool IsPointInGlassStyleButton(float dipX, float dipY) const;
    void ShowAppContextMenu(size_t appIdx, int screenX, int screenY);
    void ShowBlankContextMenu(int screenX, int screenY);
    void ShowGlassStyleMenu(int screenX, int screenY);
    RECT PrepareWindowModeSurface();
    void CommitWindowGeometry(const RECT& targetRect, bool showAndActivate);
    bool VisiblePageHasPendingIcons() const;
    int ColsPerPage() const {
        if (m_dualPane && !m_recycleMode) return m_widthDip >= 1220.0f ? 6 : 5;
        if (m_windowed) {
            return std::clamp(static_cast<int>(std::floor((m_widthDip - 72.0f) / 138.0f)), 5, 9);
        }
        return 7;
    }
    int RowsPerPage() const {
        if (m_windowed) {
            return std::clamp(static_cast<int>(std::floor((m_heightDip - 168.0f) / 118.0f)), 3, 6);
        }
        return 5;
    }
    int ItemsPerPage() const { return ColsPerPage() * RowsPerPage(); }
    float EffectiveSearchBoxWidthDip() const { return m_widthDip < 940.0f ? 228.0f : 256.0f; }
    bool IsPointInModeButton(float dipX, float dipY) const;
    bool IsPointInCloseButton(float dipX, float dipY) const;
    int HitTestTrafficLight(float dipX, float dipY) const;
    bool IsCustomAppTarget(const std::wstring& targetLower) const;
    void RemoveCustomAppByTarget(const std::wstring& targetLower);
    void MergeCustomAppsIntoScanned();
    void FlipToPage(int targetPage);
    std::wstring EffectiveCategoryFor(const AppEntry& a) const;

    int TotalPages() const;

    HWND m_hwnd = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    ContextMenuWindow* m_contextMenu = nullptr;
    GlassSurfaceWindow m_glass;
    wuc::ContainerVisual m_gridContainer{nullptr};
    wuc::SpriteVisual m_gridVisual{nullptr};
    wuc::SpriteVisual m_hoverPillVisual{nullptr};
    wuc::SpriteVisual m_focusRingVisual{nullptr};
    wuc::ContainerVisual m_slotsLayer{nullptr};
    wuc::CompositionDrawingSurface m_gridSurface{nullptr};
    wuc::CompositionBrush m_hoverPillBrush{nullptr};
    wuc::CompositionBrush m_focusRingBrush{nullptr};
    wuc::CompositionBrush m_selBatchBrush{nullptr};
    wuc::CompositionBrush m_selRecycleBrush{nullptr};
    wuc::CompositionBrush m_pinDotBrush{nullptr};
    wuc::CompositionBrush m_checkOffBrush{nullptr};
    wuc::CompositionBrush m_checkBatchOnBrush{nullptr};
    wuc::CompositionBrush m_checkRecycleOnBrush{nullptr};
    bool m_sharedBrushesDark = true;
    float m_sharedBrushesDpi = 0.0f;
    int m_gridSurfW = 0;
    int m_gridSurfH = 0;
    Callbacks m_callbacks;

    winrt::com_ptr<IDWriteTextFormat> m_searchFmt;
    winrt::com_ptr<IDWriteTextFormat> m_searchEditFmt;
    winrt::com_ptr<IDWriteTextFormat> m_labelFmt;
    winrt::com_ptr<IDWriteTextFormat> m_hintFmt;
    winrt::com_ptr<IDWriteTextFormat> m_secTitleFmt;

    std::shared_ptr<SharedBgState> m_bgState = std::make_shared<SharedBgState>();
    std::atomic<bool> m_scanned{false};
    std::atomic<size_t> m_appCount{0};
    std::unordered_map<std::wstring, std::vector<size_t>> m_appIndexByTarget;
    float m_formatsDpi = 0.0f;
    bool m_suppressFocusRedraw = false;
    bool m_firstOpenFrame = false;
    bool m_pendingIconUploads = false;
    bool m_suppressNextClickAfterDblClk = false;

    Theme m_sysTheme{};
    Theme m_theme{};
    float m_sampledBgLum = 0.78f;
    bool m_hasBgLumSample = false;
    HMONITOR m_sampledBgMonitor = nullptr;
    ULONGLONG m_lastBgLumSampleMs = 0;
    std::wstring m_dockTheme = L"sequoia_glass";
    std::wstring m_dockTintStyle = L"ice_crystal";
    float m_dockGlassOpacity = 0.22f;
    std::wstring m_glassStyle = L"ios26_clear";
    float m_glassOpacity = 0.06f;
    float m_blurRadius = 15.0f;
    float m_customWidthDip = 1080.0f;
    float m_customHeightDip = 684.0f;
    float m_cursorDipX = -100.0f;
    float m_cursorDipY = -100.0f;
    bool m_hasCustomPos = false;
    HMONITOR m_customPosMonitor = nullptr;
    int m_winLeftPx = 0;
    int m_winTopPx = 0;
    int m_wheelAccum = 0;
    ULONGLONG m_lastWheelFlipMs = 0;
    bool m_resizing = false;
    desktop_box_logic::BoxResizeEdge m_resizeEdge = desktop_box_logic::BoxResizeEdge::None;
    POINT m_resizeStartScreen{};
    desktop_box_logic::BoxRectDip m_resizeStartDip{};
    float m_dpiScale = 1.0f;
    float m_widthDip = 1280.0f;
    float m_heightDip = 800.0f;
    float m_leftPaneRectX = 0.0f;
    float m_leftPaneRectY = 0.0f;
    float m_leftPaneRectW = 0.0f;
    float m_leftPaneRectH = 0.0f;
    int m_monLeftPx = 0;
    int m_monTopPx = 0;
    HMONITOR m_monitor = nullptr;
    bool m_windowed = true;
    bool m_dualPane = false;
    bool m_hideAppNames = false;
    bool m_useMacIcons = true;
    bool m_visible = false;
    bool m_suppressDeactivateHide = false;
    bool m_fileDialogOpen = false;
    bool m_transitioningMode = false;
    bool m_animating = false;
    bool m_fisheyeAnimating = false;
    bool m_trackingLeave = false;
    bool m_batchMode = false;
    bool m_recycleMode = false;
    bool m_prevMouseDown = false;
    uint64_t m_openedTickMs = 0;
    int m_hoverTopPill = -1;

    bool m_searchFocused = true;
    bool m_caretBlinkOn = true;
    bool m_selectingSearch = false;
    text_edit::TextEditState m_searchEdit;
    text_edit::DrawEditResult m_searchCaretRes{};
    std::wstring m_query;
    std::wstring m_activeCategory = L"all";
    std::wstring m_toastText;
    int m_page = 0;
    int m_hoverCell = -1;
    std::wstring m_pressedAction, m_rightAction;
    int m_pressedCell = -1;
    int m_rightPressedCell = -2;
    int m_focusCell = -1;
    int m_hoverCatPill = -1;
    int m_hoverRightBtn = 0;
    int m_hoverTrafficIdx = -1;
    int m_hoverPaginationKind = 0;
    bool m_glassMenuOpen = false;

    std::vector<DockItemConfig> m_customApps;
    std::unordered_set<std::wstring> m_hiddenTargets;
    std::unordered_set<std::wstring> m_batchSelected;
    std::unordered_set<std::wstring> m_recycleSelected;
    std::unordered_map<std::wstring, std::wstring> m_customCategories;
    std::unordered_map<std::wstring, int> m_useCounts;

    Spring m_openScale{0.95f, 0.0f, 1.0f};
    Spring m_openOpacity{1.0f, 0.0f, 1.0f};
    Spring m_pageOffsetDip{0.0f, 0.0f, 0.0f};

    std::vector<TopActionPill> m_topPills;
    std::vector<CategoryPillRect> m_catPills;
    std::vector<AppEntry> m_allApps;
    std::vector<size_t> m_filtered;
    std::vector<size_t> m_frequentIndices;
    std::vector<CellSlot> m_pageSlots;
    bool m_lastHoverPillVis = false;
    bool m_lastFocusRingVis = false;
};
