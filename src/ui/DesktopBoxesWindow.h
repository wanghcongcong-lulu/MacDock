#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/Config.h"
#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/DropTarget.h"
#include "shell/IconExtractor.h"
#include "ui/BasketDissolve.h"
#include "ui/DesktopBoxLogic.h"
#include "ui/TextEditLogic.h"

class CompositionHost;
class ContextMenuWindow;
class GraphicsDevice;

// macOS Sonoma / Sequoia 风格可自由缩放桌面文件夹收纳框（#11 Desktop Folder Organizer Boxes）：
// • 存储在独立收纳目录；解散由后台线程无覆盖移回桌面，仅确认清空后移除对应配置。
// • 8 方向边缘与四角自由拖拽调整大小（如同可伸缩桌面小组件），列数随框体宽度 2~8 列智能自适应，支持滚轮翻阅。
// • 液态毛玻璃材质自动同步 Dock 主题，支持双击标题条卷起/展开、五款柔和强调色、OLE 拖放文件归档与桌面散落文件一键整理。
class DesktopBoxesWindow {
public:
    struct Callbacks {
        std::function<void(const std::vector<DesktopBoxConfig>& boxes, const std::wstring& addedId)> onBoxesChanged;
        std::function<void()> onOpenBoxSettings;
        std::function<void(const std::vector<basket::Request>& removed, size_t failed)> onBoxesDissolved;
        std::function<void(const std::wstring& usageKeyLower)> onItemLaunched;
        std::function<bool(const std::vector<DesktopBoxConfig>&)> onCommitMoveTargets;
        std::function<bool(const DesktopBoxConfig&, const std::wstring&, const std::wstring&)> onRenameBox;
    };

    DesktopBoxesWindow() = default;
    DesktopBoxesWindow(const DesktopBoxesWindow&) = delete;
    DesktopBoxesWindow& operator=(const DesktopBoxesWindow&) = delete;
    ~DesktopBoxesWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                    ContextMenuWindow& contextMenu, Callbacks callbacks);
    void Configure(bool enabled, DockConfig& config, HMONITOR monitor, float dpiScale,
                   const Theme& sysTheme);
    void ApplyTheme(const DockConfig& config, const Theme& sysTheme);
    void CreateNewBox(DockConfig& config);
    void DissolveAllBoxesToDesktop();
    void DissolveAllBoxesToDesktop(const DockConfig& config);
    void ShutdownDissolve();
    size_t AutoOrganizeDesktopFiles(DockConfig& config, size_t& failed);
    size_t ActiveBoxCount() const { return m_boxes.size(); }
    bool NeedsConfiguration() const { return m_configurationPending && !m_dispatchDepth && !m_stopping; }
    void EnsureAboveDesktopLayer();
    void ReleaseSurfaces();

    static std::wstring DesktopRootDir();
    static std::wstring BoxesStorageRootDir();
    static std::vector<DesktopBoxConfig> DefaultBoxes(float monWidthDip);

private:
    struct FileItem {
        std::wstring name;
        std::wstring extLower;
        std::wstring fullPath;
        std::wstring usageKeyLower;
        std::wstring resolvedTargetLower;
        bool isDirectory = false;
        uint64_t writeTimeKey = 0;
        IconBitmap icon;
        winrt::com_ptr<ID2D1Bitmap1> gpuBmp;
    };

    using StorageIdentity = basket::StorageIdentity;

    struct ItemBinding {
        int slot;
        std::wstring path;
        StorageIdentity item;
        StorageIdentity storage;
        UINT_PTR generation;
        uint64_t epoch;
    };

    struct BoxInstance {
        DesktopBoxesWindow* owner = nullptr;
        DesktopBoxConfig cfg;
        std::wstring folderPath;
        // A busy marker lets us remember the physical directory, but only a
        // successful exact-owner read authorizes it for a live dissolve request.
        std::optional<StorageIdentity> storageIdentity;
        bool storageOwnerVerified = false;
        bool returnBusyNotified = false;
        std::weak_ptr<const void> returnNotice;
        HWND hwnd = nullptr;
        GlassSurfaceWindow glass;
        DockDropTarget* dropTarget = nullptr;
        UINT_PTR dropGeneration = 0;

        winrt::com_ptr<IDWriteTextFormat> titleFmt;
        winrt::com_ptr<IDWriteTextFormat> titleEditFmt;
        winrt::com_ptr<IDWriteTextFormat> badgeFmt;
        winrt::com_ptr<IDWriteTextFormat> itemFmt;
        winrt::com_ptr<IDWriteTextFormat> hintFmt;

        std::vector<FileItem> items;
        uint64_t dirSignature = 0;
        float scrollDip = 0.0f;
        float maxScrollDip = 0.0f;
        int sortMode = 0;        // 0: 智能排序(常用优先), 1: 按名称, 2: 按修改时间, 3: 按文件类型
        int hoverItemIdx = -1;
        int selectedItemIdx = -1;
        int hoverHeaderBtn = 0;  // 常态: 1=⋯更多菜单, 3=▴/▾卷起展开; 重命名态: 7=✓确认, 8=×取消
        bool hoverCollapsed = false;
        bool dropHighlight = false;
        std::optional<StorageIdentity> dropStorageIdentity;
        std::wstring dropTitle;
        bool magnetSnapped = false;
        bool effectiveDark = true;
        std::optional<bool> sampledLightText; // This instance only; HWNDs may be reused.
        HMONITOR instMonitor = nullptr;
        float instDpiScale = 1.0f;
        bool renaming = false;
        bool enteringRename = false;
        bool selectingRename = false;
        bool renameCaretOn = true;
        text_edit::TextEditState renameEdit;
        text_edit::DrawEditResult renameCaretRes{};
        std::wstring renameDraft;
        std::wstring renameImeComp;

        // Item gestures bind the original file, not whichever row later
        // occupies its position after a refresh, sort or nested message.
        uint64_t itemEpoch = 0;
        std::optional<ItemBinding> itemPress;
        std::optional<ItemBinding> itemClick;
        int pressedItemIdx = -1;
        bool draggingItem = false;
        bool draggingMove = false;
        bool movedDuringDrag = false;
        bool resizing = false;
        desktop_box_logic::BoxResizeEdge resizeEdge = desktop_box_logic::BoxResizeEdge::None;
        POINT dragStartScreen{};
        desktop_box_logic::BoxRectDip resizeStartDip{};
        POINT moveWindowOffset{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, BoxInstance& box, UINT msg, WPARAM wParam, LPARAM lParam);

    void SyncDockGlassStyle(const DockConfig& config, const Theme& sysTheme);
    bool RefreshBoxAdaptiveContrast(BoxInstance& box, bool allowRedraw);
    static std::optional<StorageIdentity> ItemIdentityAt(const std::wstring& path);
    std::optional<ItemBinding> BindItem(BoxInstance& box, int slot);
    bool MatchesItem(BoxInstance& box, const ItemBinding& bound, int slot);
    void ResortVisibleItems(BoxInstance& box);
    int LookupItemUseCount(const FileItem& item) const;
    void RecordItemLaunch(BoxInstance& box, size_t itemIdx);
    void SortBoxItems(BoxInstance& box);
    static void DetachBox(BoxInstance& box);
    static void DestroyBox(BoxInstance& box);
    static LRESULT CALLBACK DissolveWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void StartDissolve(std::vector<basket::Request> targets);
    void FinishDissolve();
    void DestroyAllBoxes();
    void CreateBoxInstance(const DesktopBoxConfig& cfg,
                           std::optional<StorageIdentity> previousStorage = std::nullopt,
                           bool previousOwnerVerified = false);
    void RefreshBoxDirectory(BoxInstance& box, bool forceReloadIcons = false);
    void RedrawBox(BoxInstance& box);
    void ApplyBoxWindowGeometry(BoxInstance& box, bool redraw = true);
    void PersistAllBoxes(const std::wstring& addedId = {});
    int HitTestFileItem(const BoxInstance& box, float localX, float localY) const;
    int HitTestHeaderButton(const BoxInstance& box, float localX, float localY) const;
    void ShowBoxContextMenu(BoxInstance& box, int itemIdx, int screenX, int screenY);
    bool CommitMoveTargets(const BoxInstance* selected = nullptr);
    bool ImportFilesIntoBox(BoxInstance& box, const std::vector<std::wstring>& paths, bool copy);
    void MoveItemBackToDesktop(BoxInstance& box, size_t itemIdx);
    void MoveItemBackToDesktopByPath(BoxInstance& box, const std::wstring& srcPath,
                                     basket::StorageIdentity expectedItem);
    void DissolveBoxToDesktop(const std::wstring& boxId);
    void ToggleBoxCollapsed(BoxInstance& box);
    void BeginBoxRename(BoxInstance& box);
    void CommitBoxRename(BoxInstance& box, bool apply);
    void RebuildBoxFonts(BoxInstance& box);
    BoxInstance* FindBoxById(const std::wstring& boxId);
    std::wstring AllocateUniqueBoxFolderName(const std::wstring& rawTitle,
                                             const std::wstring& excludeBoxId) const;
    static std::wstring ResolveAndMigrateBoxStorageFolder(const std::wstring& title, const std::wstring& id);
    float EffectiveWidthDip(const DesktopBoxConfig& cfg) const {
        return std::clamp(cfg.width, 196.0f, 1120.0f);
    }
    float EffectiveHeightDip(const DesktopBoxConfig& cfg) const {
        return cfg.collapsed ? desktop_box_logic::kRolledUpBarHDip
                             : std::clamp(cfg.height, 132.0f, 920.0f);
    }

    HINSTANCE m_hInst = nullptr;
    CompositionHost* m_host = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    ContextMenuWindow* m_contextMenu = nullptr;
    Callbacks m_callbacks;

    bool m_enabled = false;
    bool m_useAppleFont = true;
    bool m_sysThemeDark = true;
    HMONITOR m_monitor = nullptr;
    float m_dpiScale = 1.0f;
    int m_monLeftPx = 0;
    int m_monTopPx = 0;
    float m_monWidthDip = 1920.0f;
    float m_monHeightDip = 1080.0f;
    Theme m_resolvedTheme{};
    bool m_glassEnabled = true;
    bool m_auroraStyle = false;
    bool m_pureLiquidStyle = false;
    float m_cornerRadiusDip = 22.0f;
    float m_blurSigmaDip = 28.0f;
    float m_tintAlpha = 0.24f;
    std::unordered_map<std::wstring, int> m_useCounts;

    basket::Operation m_dissolve;
    HWND m_dissolveWindow = nullptr;
    bool m_stopping = false;
    unsigned m_dispatchDepth = 0;
    bool m_configurationPending = false;
    UINT_PTR m_nextDropGeneration = 0;
    std::shared_ptr<std::atomic_uint> m_fileOps = std::make_shared<std::atomic_uint>(0);
    std::vector<std::unique_ptr<BoxInstance>> m_boxes;
};
