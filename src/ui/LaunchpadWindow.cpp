#include "pch.h"
#include "ui/QueryIme.h"
#include "ui/PanelFit.h"
#include "core/VeyrellCommands.h"
#include "shell/ClipboardIO.h"

#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/AppResolver.h"
#include "shell/Launcher.h"
#include "ui/ContextMenuWindow.h"
#include "ui/LaunchpadLogic.h"
#include "core/SpotlightCatalog.h"
#include "ui/LaunchpadWindow.h"
#include "ui/MacAppIcons.h"
#include "ui/MacIcons.h"
#include "ui/SearchMatchLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kLaunchpadClass[] = L"MacDockLaunchpad";
constexpr UINT_PTR kTimerLpAnimFallback = 901;
constexpr UINT_PTR kTimerLpCaret = 902;
constexpr UINT_PTR kTimerLpOutsideGuard = 903;
constexpr UINT_PTR kTimerLpIdleTrim = 904;
constexpr UINT kMsgIconsUpdated = WM_APP + 71;
constexpr UINT kMsgAppsScanned = WM_APP + 72;

constexpr float kSearchBoxWDip = 256.0f;
constexpr float kSearchBoxHDip = 34.0f;

constexpr int kTopPillBatchEnter = 1;
constexpr int kTopPillRecycleEnter = 2;
constexpr int kTopPillBatchSelectPage = 3;
constexpr int kTopPillBatchRemoveSel = 4;
constexpr int kTopPillBatchDone = 5;
constexpr int kTopPillRecycleBack = 6;
constexpr int kTopPillRecycleSelectAll = 7;
constexpr int kTopPillRecycleRestoreSel = 8;
constexpr int kTopPillAddApp = 9;

struct CatDef {
    const wchar_t* id;
    const wchar_t* label;
};

constexpr CatDef kCategories[] = {
    {launchpad_logic::kCatAll, L"全部"},
    {launchpad_logic::kCatSocial, L"💬 社交"},
    {launchpad_logic::kCatOffice, L"📄 办公"},
    {launchpad_logic::kCatDev, L"💻 开发"},
    {launchpad_logic::kCatMedia, L"🎵 影音"},
    {launchpad_logic::kCatGame, L"🎮 游戏"},
    {launchpad_logic::kCatSystem, L"⚙️ 工具"},
};

std::wstring MakeAppIconKey(const std::wstring& targetLower, const std::wstring& nameLower) {
    std::wstring key;
    key.reserve(targetLower.size() + 1 + nameLower.size());
    key.append(targetLower);
    key.push_back(L'|');
    key.append(nameLower);
    return key;
}

std::wstring MakeDecodeCacheKey(const std::wstring& iconKey, int iconPx, bool useMac) {
    std::wstring key;
    key.reserve(iconKey.size() + 12);
    key.append(iconKey);
    key.push_back(L'|');
    key.append(std::to_wstring(iconPx));
    key.push_back(useMac ? L'M' : L'W');
    return key;
}

bool IsNoiseAppName(const std::wstring& lowerName) {
    return lowerName.find(L"uninstall") != std::wstring::npos ||
           lowerName.find(L"卸载") != std::wstring::npos ||
           lowerName.find(L"readme") != std::wstring::npos ||
           lowerName.find(L"release notes") != std::wstring::npos ||
           lowerName.find(L"帮助文档") != std::wstring::npos;
}

void PopLastCodePoint(std::wstring& s) {
    if (s.empty()) return;
    if (s.size() >= 2 && s.back() >= 0xDC00 && s.back() <= 0xDFFF) {
        const wchar_t prev = s[s.size() - 2];
        if (prev >= 0xD800 && prev <= 0xDBFF) s.pop_back();
    }
    s.pop_back();
}

bool NeedsMacSquircleBacking(const IconBitmap& bmp) {
    if (bmp.Empty() || bmp.width < 16 || bmp.height < 16) return true;
    int minX = bmp.width, minY = bmp.height, maxX = 0, maxY = 0;
    size_t visiblePx = 0;
    for (int y = 0; y < bmp.height; ++y) {
        for (int x = 0; x < bmp.width; ++x) {
            const uint8_t a = bmp.bgra[(static_cast<size_t>(y) * bmp.width + x) * 4 + 3];
            if (a > 32) {
                ++visiblePx;
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
            }
        }
    }
    if (visiblePx == 0) return true;
    const float spanW = static_cast<float>(maxX - minX + 1) / bmp.width;
    const float spanH = static_cast<float>(maxY - minY + 1) / bmp.height;
    return (spanW < 0.66f || spanH < 0.66f);
}

}  // namespace

std::wstring LaunchpadWindow::ExtractPinyinInitials(const std::wstring& text) {
    return search_match::ExtractPinyinInitials(text);
}

std::wstring LaunchpadWindow::ExtractPinyinFull(const std::wstring& text) {
    return search_match::ExtractPinyinFull(text);
}

LaunchpadWindow::~LaunchpadWindow() {
    if (m_bgState) {
        m_bgState->shuttingDown.store(true);
        m_bgState->notifyHwnd.store(nullptr);
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerLpAnimFallback);
        KillTimer(m_hwnd, kTimerLpCaret);
        KillTimer(m_hwnd, kTimerLpOutsideGuard);
        KillTimer(m_hwnd, kTimerLpIdleTrim);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    // 后台线程仅持有 std::shared_ptr<SharedBgState> 而不引用 this，此处最多短暂等待 300ms 优雅退出，绝无 UAF 风险
    if (m_bgState) {
        for (int i = 0; i < 30 && (m_bgState->bgLoading.load() || m_bgState->prewarmScanning.load()); ++i) {
            Sleep(10);
        }
    }
}

size_t LaunchpadWindow::AppCount() const {
    return m_appCount.load();
}

void LaunchpadWindow::RebuildAppIndexMap() {
    // This cache describes the old index (target + display name), not the
    // per-command preference key. A re-added variant may share an icon with
    // a surviving one. Retain ready bitmaps and requeue only missing entries.
    if (m_bgState) {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        m_bgState->decodedTargets.clear();
    }
    m_appIndexByTarget.clear();
    m_appIndexByTarget.reserve(m_allApps.size());
    std::unordered_map<std::wstring,size_t> counts,ordinal;
    for (const auto& app:m_allApps) ++counts[app.nameLower];
    for (size_t i = 0; i < m_allApps.size(); ++i) {
        auto& app=m_allApps[i];
        app.stateKey=spotlight_catalog::PreferenceKey(app.targetLower,app.args);
        app.displayLabel=app.name;
        if (counts[app.nameLower]>1) app.displayLabel+=L" · "+std::to_wstring(++ordinal[app.nameLower]);
        m_appIndexByTarget[MakeAppIconKey(app.targetLower,app.nameLower)].push_back(i);
    }
    m_appCount.store(m_allApps.size());
}

size_t LaunchpadWindow::CountExistingHiddenApps() const {
    if (m_hiddenTargets.empty() || m_allApps.empty()) return 0;
    size_t count = 0;
    for (const auto& a : m_allApps) {
        if (m_hiddenTargets.count(a.stateKey) > 0) ++count;
    }
    return count;
}

void LaunchpadWindow::ReleaseIconAndGridSurfaces() {
    for (auto& a : m_allApps) {
        a.gpuBitmap = nullptr;
        a.gpuIconBrush = nullptr;
        a.gpuIconSurface = nullptr;
        a.gpuIconSurfacePx = 0;
        a.labelBrush = nullptr;
        a.labelSurface = nullptr;
        a.labelSurfW = 0;
        a.labelSurfH = 0;
        a.labelDpi = 0.0f;
        a.nameLayout = nullptr;
        a.nameLayoutWidthPx = 0.0f;
    }
    if (m_slotsLayer) m_slotsLayer.Children().RemoveAll();
    for (auto& sl : m_pageSlots) {
        sl.selectVisual = nullptr;
        sl.iconVisual = nullptr;
        sl.badgeVisual = nullptr;
        sl.labelVisual = nullptr;
        sl.labelBrush = nullptr;
        sl.labelSurface = nullptr;
        sl.labelSurfW = 0;
        sl.labelSurfH = 0;
    }
    if (m_hoverPillVisual) {
        m_hoverPillVisual.Brush(nullptr);
        m_hoverPillVisual.IsVisible(false);
    }
    if (m_focusRingVisual) {
        m_focusRingVisual.Brush(nullptr);
        m_focusRingVisual.IsVisible(false);
    }
    m_lastHoverPillVis = false;
    m_lastFocusRingVis = false;
    m_hoverPillBrush = nullptr;
    m_focusRingBrush = nullptr;
    m_selBatchBrush = nullptr;
    m_selRecycleBrush = nullptr;
    m_pinDotBrush = nullptr;
    m_checkOffBrush = nullptr;
    m_checkBatchOnBrush = nullptr;
    m_checkRecycleOnBrush = nullptr;
    m_sharedBrushesDpi = 0.0f;
    m_formatsDpi = 0.0f;
    if (m_gridVisual) m_gridVisual.Brush(nullptr);
    m_gridSurface = nullptr;
    m_gridSurfW = 0;
    m_gridSurfH = 0;
}

void LaunchpadWindow::InvalidateGpuIcons() {
    ReleaseIconAndGridSurfaces();
    m_glass.ReleaseSurfaces();
    if (m_visible && m_hwnd && m_host && m_gfx) {
        const RECT rc = PrepareWindowModeSurface();
        RebuildPageSlots();
        Redraw();
        ApplyVisualTransforms();
        CommitWindowGeometry(rc, false);
    }
}

void LaunchpadWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                 ContextMenuWindow& contextMenu, Callbacks callbacks) {
    m_host = &host;
    m_gfx = &gfx;
    m_contextMenu = &contextMenu;
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &LaunchpadWindow::WndProc;
    wc.lpszClassName = kLaunchpadClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kLaunchpadClass,
                             L"MacDockLaunchpad", WS_POPUP, 0, 0, 800, 600, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;
    if (m_bgState) m_bgState->notifyHwnd.store(m_hwnd);

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    DragAcceptFiles(m_hwnd, TRUE);
    m_glass.Attach(m_hwnd, host, gfx, true);

    // 240Hz 零重绘硬件合成网格容器（同 Dock 架构）：
    // • m_gridVisual：仅绘静态双栏容器框与空态提示，悬停期间 0 重绘；
    // • m_hoverPillVisual / m_focusRingVisual：共享 GPU 预烘焙胶囊，悬停/聚焦仅改 Offset/Size；
    // • m_slotsLayer：每格独立 GPU SpriteVisual（图标/标签/角标），鱼眼动画全程纯 GPU 矩阵变换，0 次 D2D BeginDraw！
    const auto& c = host.GetCompositor();
    m_gridContainer = c.CreateContainerVisual();
    m_gridVisual = c.CreateSpriteVisual();
    m_hoverPillVisual = c.CreateSpriteVisual();
    m_hoverPillVisual.IsVisible(false);
    m_focusRingVisual = c.CreateSpriteVisual();
    m_focusRingVisual.IsVisible(false);
    m_slotsLayer = c.CreateContainerVisual();

    m_gridContainer.Children().InsertAtTop(m_gridVisual);
    m_gridContainer.Children().InsertAtTop(m_hoverPillVisual);
    m_gridContainer.Children().InsertAtTop(m_focusRingVisual);
    m_gridContainer.Children().InsertAtTop(m_slotsLayer);
    m_glass.Root().Children().InsertAtTop(m_gridContainer);
}

bool LaunchpadWindow::IsCustomAppTarget(const std::wstring& targetLower) const {
    for (const auto& ca : m_customApps) {
        if (spotlight_catalog::PreferenceKey(AppResolver::NormalizeLower(ca.target),ca.args)==targetLower) return true;
    }
    return false;
}

void LaunchpadWindow::RemoveCustomAppByTarget(const std::wstring& targetLower) {
    bool removed = false;
    for (auto it = m_customApps.begin(); it != m_customApps.end();) {
        if (spotlight_catalog::PreferenceKey(AppResolver::NormalizeLower(it->target),it->args)==targetLower) {
            it = m_customApps.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        for (auto it = m_allApps.begin(); it != m_allApps.end();) {
            if (it->stateKey == targetLower) {
                it = m_allApps.erase(it);
            } else {
                ++it;
            }
        }
        RebuildAppIndexMap();
        m_hiddenTargets.erase(targetLower);
        PersistHiddenTargets();
        if (m_callbacks.onSyncCustomApps) {
            m_callbacks.onSyncCustomApps(m_customApps);
        }
    }
}

void LaunchpadWindow::MergeCustomAppsIntoScanned() {
    if (!m_scanned.load() || m_customApps.empty()) return;
    bool addedAny = false;
    for (const auto& ca : m_customApps) {
        if (ca.target.empty()) continue;
        const std::wstring tLow = AppResolver::NormalizeLower(ca.target);
        const std::wstring dispName = ca.name.empty() ? AppResolver::FriendlyNameForPath(ca.target) : ca.name;
        const std::wstring nLow = AppResolver::NormalizeLower(dispName);
        bool exists = false;
        for (const auto& ex : m_allApps) {
            if (ex.targetLower == tLow && ex.args==ca.args) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            AppEntry e;
            e.name = dispName;
            e.nameLower = nLow;
            e.pinyinInitials = ExtractPinyinInitials(dispName);
            e.pinyinFull = ExtractPinyinFull(dispName);
            e.target = ca.target;
            e.targetLower = tLow;
            e.args = ca.args;
            const std::filesystem::path tp(Str::ExpandEnv(ca.target));
            e.targetStemLower = AppResolver::NormalizeLower(tp.stem().wstring());
            e.autoCategory = launchpad_logic::ClassifyAppCategory(e.nameLower, e.targetLower);
            m_allApps.push_back(std::move(e));
            addedAny = true;
        }
    }
    if (addedAny) {
        std::stable_sort(m_allApps.begin(), m_allApps.end(),
                  [](const AppEntry& a, const AppEntry& b) { return a.nameLower < b.nameLower; });
        RebuildAppIndexMap();
        SyncIconLoadQueue();
    }
}

size_t LaunchpadWindow::AddCustomAppPaths(const std::vector<std::wstring>& paths) {
    size_t addedCount = 0;
    std::wstring lastAddedName;
    std::wstring lastTargetLower;
    bool hiddenChanged = false;
    bool customListChanged = false;
    bool allAppsMutated = false;
    const int iconPx = mathx::Clamp(static_cast<int>(std::lround(76.0f * m_dpiScale)), 96, 144);

    for (const auto& raw : paths) {
        const std::wstring trimmed = Str::Trim(raw);
        if (trimmed.empty()) continue;
        const std::wstring expanded = Str::ExpandEnv(trimmed);
        const DWORD attr = GetFileAttributesW(expanded.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;

        std::wstring friendly = AppResolver::FriendlyNameForPath(expanded);
        if (friendly.empty()) {
            friendly = std::filesystem::path(expanded).stem().wstring();
        }
        if (friendly.empty()) continue;

        const std::wstring tLow = AppResolver::NormalizeLower(expanded);
        const std::wstring nLow = AppResolver::NormalizeLower(friendly);

        if (m_hiddenTargets.erase(tLow) > 0) {
            hiddenChanged = true;
        }

        bool inCustom = false;
        for (const auto& ex : m_customApps) {
            if (ex.args.empty() && AppResolver::NormalizeLower(ex.target) == tLow) {
                inCustom = true;
                break;
            }
        }
        if (!inCustom) {
            m_customApps.push_back({friendly, expanded, L"", L""});
            customListChanged = true;
        }

        if (m_scanned.load()) {
            std::wstring matchedTargetLow = tLow;
            bool existsInAll = false;
            for (const auto& ex : m_allApps) {
                if (ex.targetLower == tLow && ex.args.empty()) {
                    existsInAll = true;
                    matchedTargetLow = ex.targetLower;
                    break;
                }
            }
            if (m_hiddenTargets.erase(matchedTargetLow) > 0) {
                hiddenChanged = true;
            }
            if (!existsInAll) {
                AppEntry e;
                e.name = friendly;
                e.nameLower = nLow;
                e.pinyinInitials = ExtractPinyinInitials(friendly);
                e.pinyinFull = ExtractPinyinFull(friendly);
                e.target = expanded;
                e.targetLower = tLow;
                const std::filesystem::path tp(expanded);
                e.targetStemLower = AppResolver::NormalizeLower(tp.stem().wstring());
                e.autoCategory = launchpad_logic::ClassifyAppCategory(e.nameLower, e.targetLower);
                if (paths.size() <= 6) {
                    if (m_useMacIcons) {
                        e.icon = MacAppIcons::TryRenderForTarget(expanded, friendly, iconPx);
                        if (!e.icon.Empty()) e.isMacReplaced = true;
                    }
                    if (e.icon.Empty()) {
                        e.icon = IconExtractor::Extract(expanded, iconPx);
                    }
                    e.needsSquirclePlate = !e.isMacReplaced && NeedsMacSquircleBacking(e.icon);
                    e.iconReady = !e.icon.Empty();
                }
                m_allApps.push_back(std::move(e));
                allAppsMutated = true;
            }
            lastTargetLower = matchedTargetLow;
        } else {
            lastTargetLower = tLow;
        }

        lastAddedName = friendly;
        ++addedCount;
    }

    if (allAppsMutated) {
        std::stable_sort(m_allApps.begin(), m_allApps.end(),
                  [](const AppEntry& a, const AppEntry& b) { return a.nameLower < b.nameLower; });
        RebuildAppIndexMap();
    }

    if (addedCount == 0) return 0;

    if (hiddenChanged) PersistHiddenTargets();
    if (customListChanged && m_callbacks.onSyncCustomApps) {
        m_callbacks.onSyncCustomApps(m_customApps);
    }

    if (m_visible && m_hwnd) {
        m_recycleMode = false;
        m_batchMode = false;
        m_batchSelected.clear();
        m_recycleSelected.clear();
        m_activeCategory = launchpad_logic::kCatAll;
        m_query.clear();
        m_searchEdit.ResetToEnd(0);
        RebuildFiltered();

        if (!lastTargetLower.empty()) {
            for (size_t fi = 0; fi < m_filtered.size(); ++fi) {
                const size_t appIdx = m_filtered[fi];
                if (appIdx < m_allApps.size() && m_allApps[appIdx].stateKey == lastTargetLower) {
                    const int perPage = std::max(1, ItemsPerPage());
                    m_page = static_cast<int>(fi) / perPage;
                    break;
                }
            }
        }

        RebuildPageSlots();
        m_focusCell = -1;
        if (!lastTargetLower.empty()) {
            for (size_t si = 0; si < m_pageSlots.size(); ++si) {
                const size_t appIdx = m_pageSlots[si].appIndex;
                if (appIdx < m_allApps.size() && m_allApps[appIdx].stateKey == lastTargetLower) {
                    m_focusCell = static_cast<int>(si);
                    break;
                }
            }
        }
        m_toastText = (addedCount == 1)
                          ? (L"✓ 已成功添加「" + lastAddedName + L"」到启动台")
                          : (L"✓ 已成功批量添加 " + std::to_wstring(addedCount) + L" 款应用到启动台");
        Redraw();
        ApplyVisualTransforms();
    } else if (allAppsMutated) {
        SyncIconLoadQueue();
    }
    return addedCount;
}

void LaunchpadWindow::PromptAndAddCustomApps() {
    std::vector<wchar_t> fileBuf(32768, 0);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (m_visible && m_hwnd) ? m_hwnd : nullptr;
    ofn.lpstrFilter =
        L"应用程序与快捷方式 (*.exe;*.lnk;*.bat;*.cmd;*.url)\0*.exe;*.lnk;*.bat;*.cmd;*.url\0"
        L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle = L"选择要添加到 MacDock 启动台的应用或绿色软件（支持按住 Ctrl/Shift 多选）";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_NOCHANGEDIR;

    m_fileDialogOpen = true;
    m_suppressDeactivateHide = true;
    const BOOL ok = GetOpenFileNameW(&ofn);
    m_fileDialogOpen = false;
    m_suppressDeactivateHide = false;
    m_openedTickMs = GetTickCount64();
    m_prevMouseDown =
        ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) &
         0x8000) != 0;

    if (m_visible && m_hwnd) {
        AllowSetForegroundWindow(ASFW_ANY);
        SetForegroundWindow(m_hwnd);
        SetFocus(m_hwnd);
    }
    if (!ok) return;

    std::vector<std::wstring> chosenPaths;
    const wchar_t* p = fileBuf.data();
    const std::wstring firstPart(p);
    if (!firstPart.empty()) {
        p += firstPart.size() + 1;
        if (*p == L'\0') {
            chosenPaths.push_back(firstPart);
        } else {
            while (*p != L'\0') {
                const std::wstring fileName(p);
                std::filesystem::path full = std::filesystem::path(firstPart) / fileName;
                chosenPaths.push_back(full.wstring());
                p += fileName.size() + 1;
            }
        }
    }
    AddCustomAppPaths(chosenPaths);
}

std::wstring LaunchpadWindow::EffectiveCategoryFor(const AppEntry& a) const {
    auto it = m_customCategories.find(a.stateKey);
    if (it != m_customCategories.end() && !it->second.empty()) return it->second;
    return a.autoCategory;
}

void LaunchpadWindow::PrewarmAsync(const DockConfig& config, float dpiScale) {
    if (m_scanned.load() || !m_bgState || m_bgState->shuttingDown.load()) return;
    {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        if (m_bgState->hasPendingScannedApps) return;
    }
    bool expected = false;
    if (!m_bgState->prewarmScanning.compare_exchange_strong(expected, true)) return;

    const std::vector<DockItemConfig> pinnedCopy = config.pinned;
    const std::vector<DockItemConfig> customCopy = config.launchpadCustomApps;
    const bool useMac = config.useMacSystemIcons;
    const float effDpi = std::max(1.0f, dpiScale);
    auto state = m_bgState;

    std::thread([state = std::move(state), pinnedCopy = std::move(pinnedCopy),
                 customCopy = std::move(customCopy), useMac, effDpi]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        std::vector<ScannedAppData> scannedApps;
        std::unordered_map<std::wstring, std::vector<std::wstring>> seenNames;
        std::unordered_set<std::wstring> seenTargets;
        auto addApp = [&](const std::wstring& name, const std::wstring& target, const std::wstring& args,
                          bool allowDuplicateName = false) {
            if (name.empty() || target.empty()) return;
            const std::wstring lower = AppResolver::NormalizeLower(name);
            const std::wstring tLow = AppResolver::NormalizeLower(target);
            if (IsNoiseAppName(lower)) return;
            if (!seenTargets.insert(spotlight_catalog::Key({name,Str::ExpandEnv(target),args,L""})).second) return;
            auto& sameName = seenNames[lower];
            auto resolveExe = [](const std::wstring& value) {
                if (value.rfind(L"shell:appsfolder\\", 0) == 0)
                    return AppResolver::NormalizeLower(AppResolver::ResolveAppsFolderExePath(value.substr(17)));
                return std::filesystem::path(value).extension() == L".lnk"
                    ? AppResolver::NormalizeLower(AppResolver::ResolveShortcutTarget(value)) : value;
            };
            if (!allowDuplicateName && !sameName.empty()) {
                const auto exe = resolveExe(tLow);
                for (const auto& other : sameName) {
                    if (!AppResolver::DifferentInstallations(exe, resolveExe(other))) return;
                }
            }
            sameName.push_back(tLow);

            ScannedAppData e;
            e.name = name;
            e.nameLower = lower;
            e.pinyinInitials = ExtractPinyinInitials(name);
            e.pinyinFull = ExtractPinyinFull(name);
            e.target = target;
            e.targetLower = tLow;
            e.args = args;
            const std::filesystem::path tp(Str::ExpandEnv(target));
            e.targetStemLower = AppResolver::NormalizeLower(tp.stem().wstring());
            e.autoCategory = launchpad_logic::ClassifyAppCategory(e.nameLower, e.targetLower);
            scannedApps.push_back(std::move(e));
        };

        for (const auto& ca : customCopy) {
            const std::wstring disp = ca.name.empty() ? AppResolver::FriendlyNameForPath(ca.target) : ca.name;
            addApp(disp, ca.target, ca.args, true);
        }
        for (const auto& p : pinnedCopy) {
            addApp(p.name, p.target, p.args,true);
        }

        if (!state->shuttingDown.load()) {
            winrt::com_ptr<IShellItem> appsFolder;
            if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr,
                                               IID_PPV_ARGS(appsFolder.put()))) &&
                appsFolder) {
                winrt::com_ptr<IEnumShellItems> enumerator;
                if (SUCCEEDED(appsFolder->BindToHandler(nullptr, BHID_EnumItems,
                                                        IID_PPV_ARGS(enumerator.put()))) &&
                    enumerator) {
                    PROPERTYKEY pkAumid{};
                    pkAumid.fmtid = {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
                    pkAumid.pid = 5;

                    winrt::com_ptr<IShellItem> child;
                    ULONG fetched = 0;
                    while (!state->shuttingDown.load() &&
                           enumerator->Next(1, child.put(), &fetched) == S_OK && fetched == 1) {
                        PWSTR dispName = nullptr;
                        std::wstring name;
                        if (SUCCEEDED(child->GetDisplayName(SIGDN_NORMALDISPLAY, &dispName)) && dispName) {
                            name = dispName;
                            CoTaskMemFree(dispName);
                        }
                        std::wstring target;
                        winrt::com_ptr<IShellItem2> item2;
                        if (SUCCEEDED(child->QueryInterface(IID_PPV_ARGS(item2.put()))) && item2) {
                            PWSTR aumid = nullptr;
                            if (SUCCEEDED(item2->GetString(pkAumid, &aumid)) && aumid) {
                                if (*aumid) target = std::wstring(L"shell:AppsFolder\\") + aumid;
                                CoTaskMemFree(aumid);
                            }
                        }
                        if (!name.empty() && !target.empty()) {
                            addApp(name, target, L"");
                        }
                        child = nullptr;
                        if (scannedApps.size() >= 380) break;
                    }
                }
            }
        }

        auto scanFolder = [&](REFKNOWNFOLDERID id) {
            if (state->shuttingDown.load()) return;
            const std::wstring dir = Str::KnownFolder(id);
            if (dir.empty()) return;
            try {
                std::error_code ec;
                auto it = std::filesystem::recursive_directory_iterator(
                    std::filesystem::path(dir), std::filesystem::directory_options::skip_permission_denied, ec);
                const std::filesystem::recursive_directory_iterator end;
                for (; !ec && it != end; it.increment(ec)) {
                    if (state->shuttingDown.load()) break;
                    std::error_code entryEc;
                    if (!it->is_regular_file(entryEc) || entryEc) continue;
                    const std::wstring ext = AppResolver::NormalizeLower(it->path().extension().wstring());
                    if (ext != L".lnk") continue;
                    addApp(it->path().stem().wstring(), it->path().wstring(), L"");
                    if (scannedApps.size() >= 480) break;
                }
            } catch (...) {
            }
        };

        scanFolder(FOLDERID_CommonPrograms);
        scanFolder(FOLDERID_Programs);

        std::stable_sort(scannedApps.begin(), scannedApps.end(),
                  [](const ScannedAppData& a, const ScannedAppData& b) { return a.nameLower < b.nameLower; });

        if (!state->shuttingDown.load()) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->pendingScannedApps = std::move(scannedApps);
                state->pendingScanDpi = effDpi;
                state->pendingScanUseMac = useMac;
                state->hasPendingScannedApps = true;
            }
            if (SUCCEEDED(hrCo)) CoUninitialize();
            state->prewarmScanning.store(false);
            HWND notifyHwnd = state->notifyHwnd.load();
            if (notifyHwnd && IsWindow(notifyHwnd)) {
                PostMessageW(notifyHwnd, kMsgAppsScanned, 0, 0);
            }
            return;
        }

        if (SUCCEEDED(hrCo)) CoUninitialize();
        state->prewarmScanning.store(false);
    }).detach();
}

bool LaunchpadWindow::ApplyPendingScannedApps() {
    if (!m_bgState) return false;
    std::vector<ScannedAppData> scannedData;
    float scanDpi = 1.0f;
    bool scanUseMac = true;
    {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        if (!m_bgState->hasPendingScannedApps) return false;
        scannedData = std::move(m_bgState->pendingScannedApps);
        scanDpi = m_bgState->pendingScanDpi;
        scanUseMac = m_bgState->pendingScanUseMac;
        m_bgState->hasPendingScannedApps = false;
    }

    // 先合并已在途解码完成的图标，再在主 UI 线程无损保留全部已有 GPU Surface / Brush
    DrainCompletedIcons();

    std::unordered_map<std::wstring, AppEntry> prevByKey;
    prevByKey.reserve(m_allApps.size());
    for (auto& oldApp : m_allApps) {
        const std::wstring key = MakeAppIconKey(oldApp.targetLower, oldApp.nameLower);
        prevByKey.emplace(key, std::move(oldApp));
    }

    std::vector<AppEntry> merged;
    merged.reserve(scannedData.size());
    for (auto& sd : scannedData) {
        AppEntry app;
        app.name = std::move(sd.name);
        app.nameLower = std::move(sd.nameLower);
        app.pinyinInitials = std::move(sd.pinyinInitials);
        app.pinyinFull = std::move(sd.pinyinFull);
        app.targetStemLower = std::move(sd.targetStemLower);
        app.targetLower = std::move(sd.targetLower);
        app.target = std::move(sd.target);
        app.args = std::move(sd.args);
        app.autoCategory = std::move(sd.autoCategory);

        const std::wstring iconKey = MakeAppIconKey(app.targetLower, app.nameLower);
        auto it = prevByKey.find(iconKey);
        if (it != prevByKey.end()) {
            if (it->second.iconReady) {
                app.icon = std::move(it->second.icon);
                app.isMacReplaced = it->second.isMacReplaced;
                app.needsSquirclePlate = it->second.needsSquirclePlate;
                app.iconReady = true;
                app.gpuBitmap = std::move(it->second.gpuBitmap);
                app.gpuIconSurface = std::move(it->second.gpuIconSurface);
                app.gpuIconBrush = std::move(it->second.gpuIconBrush);
                app.gpuIconSurfacePx = it->second.gpuIconSurfacePx;
                app.gpuIconHadPlate = it->second.gpuIconHadPlate;
            }
            if (it->second.labelSurface) {
                app.bakedLabel=std::move(it->second.bakedLabel);
                app.labelSurface = std::move(it->second.labelSurface);
                app.labelBrush = std::move(it->second.labelBrush);
                app.labelSurfW = it->second.labelSurfW;
                app.labelSurfH = it->second.labelSurfH;
                app.labelDark = it->second.labelDark;
                app.labelDpi = it->second.labelDpi;
            }
        }
        merged.push_back(std::move(app));
    }

    m_allApps = std::move(merged);
    RebuildAppIndexMap();
    if (!m_visible) {
        m_dpiScale = std::max(1.0f, scanDpi);
        m_useMacIcons = scanUseMac;
    }
    m_scanned.store(true);

    MergeCustomAppsIntoScanned();
    RebuildFiltered();
    RebuildPageSlots();
    return true;
}

bool LaunchpadWindow::DrainCompletedIcons() {
    if (!m_bgState) return false;
    std::vector<DecodedIconResult> batch;
    {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        if (m_bgState->completedIcons.empty()) return false;
        if (m_bgState->completedGeneration != m_bgState->iconGeneration.load()) {
            m_bgState->completedIcons.clear();
            return false;
        }
        batch.swap(m_bgState->completedIcons);
    }

    bool applied = false;
    for (auto& res : batch) {
        auto it = m_appIndexByTarget.find(res.iconKey);
        if (it != m_appIndexByTarget.end() && !it->second.empty()) {
            const auto& indices = it->second;
            for (size_t k = 0; k < indices.size(); ++k) {
                const size_t idx = indices[k];
                if (idx >= m_allApps.size()) continue;
                auto& app = m_allApps[idx];
                app.icon = (k + 1 == indices.size()) ? std::move(res.icon) : res.icon;
                app.isMacReplaced = res.isMacReplaced;
                app.needsSquirclePlate = res.needsSquirclePlate;
                app.iconReady = !app.icon.Empty();
                applied = true;
            }
        }
    }
    return applied;
}

void LaunchpadWindow::SyncIconLoadQueue() {
    if (!m_bgState || m_bgState->shuttingDown.load()) return;
    DrainCompletedIcons();

    std::vector<IconLoadJob> prioJobs;
    std::vector<IconLoadJob> normJobs;
    std::unordered_set<std::wstring> prioSet;
    std::unordered_set<std::wstring> normSet;

    if (!m_pageSlots.empty()) {
        prioJobs.reserve(m_pageSlots.size());
        for (const auto& sl : m_pageSlots) {
            if (sl.appIndex < m_allApps.size()) {
                const auto& app = m_allApps[sl.appIndex];
                const std::wstring iconKey = MakeAppIconKey(app.targetLower, app.nameLower);
                if (!app.iconReady && prioSet.insert(iconKey).second) {
                    prioJobs.push_back({iconKey, app.target, app.name, true});
                }
            }
        }
    } else {
        prioJobs.reserve(42);
        for (const auto& app : m_allApps) {
            if (prioJobs.size() >= 42) break;
            const std::wstring iconKey = MakeAppIconKey(app.targetLower, app.nameLower);
            if (!app.iconReady && m_hiddenTargets.count(app.stateKey) == 0 &&
                prioSet.insert(iconKey).second) {
                prioJobs.push_back({iconKey, app.target, app.name, true});
            }
        }
    }

    normJobs.reserve(m_allApps.size());
    for (const auto& app : m_allApps) {
        const std::wstring iconKey = MakeAppIconKey(app.targetLower, app.nameLower);
        if (!app.iconReady && prioSet.count(iconKey) == 0 && normSet.insert(iconKey).second) {
            normJobs.push_back({iconKey, app.target, app.name, false});
        }
    }

    // 逆序存放，后台线程 O(1) pop_back 即按自然顺序（当前页左上到右下 / 字母序）加载
    std::reverse(prioJobs.begin(), prioJobs.end());
    std::reverse(normJobs.begin(), normJobs.end());

    {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        m_bgState->priorityQueue = std::move(prioJobs);
        m_bgState->normalQueue = std::move(normJobs);
    }
    StartBackgroundIconLoader();
}

void LaunchpadWindow::EnsureAppsScanned(const std::vector<DockItemConfig>& pinned) {
    ApplyPendingScannedApps();
    if (m_scanned.load()) return;

    // 冷启动极速抢先打开时，绝不在主 UI 线程阻塞扫 AppsFolder / 开始菜单磁盘！
    // 立即先用内存里的自定义应用 + 固定栏应用 <1ms 上屏，并确保后台预扫描线程正在运行，扫完后无感补齐。
    if (m_allApps.empty()) {
        std::unordered_set<std::wstring> seenTargets;
        auto addSeed = [&](const std::wstring& name, const std::wstring& target, const std::wstring& args) {
            if (name.empty() || target.empty()) return;
            const std::wstring lower = AppResolver::NormalizeLower(name);
            if (IsNoiseAppName(lower) || !seenTargets.insert(spotlight_catalog::Key({name,Str::ExpandEnv(target),args,L""})).second) return;
            AppEntry e;
            e.name = name;
            e.nameLower = lower;
            e.pinyinInitials = ExtractPinyinInitials(name);
            e.pinyinFull = ExtractPinyinFull(name);
            e.target = target;
            e.targetLower = AppResolver::NormalizeLower(target);
            e.args = args;
            const std::filesystem::path tp(Str::ExpandEnv(target));
            e.targetStemLower = AppResolver::NormalizeLower(tp.stem().wstring());
            e.autoCategory = launchpad_logic::ClassifyAppCategory(e.nameLower, e.targetLower);
            m_allApps.push_back(std::move(e));
        };
        for (const auto& ca : m_customApps) {
            const std::wstring disp = ca.name.empty() ? AppResolver::FriendlyNameForPath(ca.target) : ca.name;
            addSeed(disp, ca.target, ca.args);
        }
        for (const auto& p : pinned) {
            addSeed(p.name, p.target, p.args);
        }
        std::stable_sort(m_allApps.begin(), m_allApps.end(),
                  [](const AppEntry& a, const AppEntry& b) { return a.nameLower < b.nameLower; });
        RebuildAppIndexMap();
    }

    if (m_bgState && !m_bgState->prewarmScanning.load()) {
        DockConfig seedCfg;
        seedCfg.pinned = pinned;
        seedCfg.launchpadCustomApps = m_customApps;
        seedCfg.useMacSystemIcons = m_useMacIcons;
        for (const auto& h : m_hiddenTargets) seedCfg.launchpadHiddenApps.push_back(h);
        PrewarmAsync(seedCfg, m_dpiScale);
    }
}

void LaunchpadWindow::StartBackgroundIconLoader() {
    if (!m_bgState || m_bgState->shuttingDown.load()) return;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_bgState->mutex);
        if (m_bgState->priorityQueue.empty() && m_bgState->normalQueue.empty()) return;
        bool exp = false;
        if (!m_bgState->bgLoading.compare_exchange_strong(exp, true)) return;
        gen = m_bgState->iconGeneration.load();
    }

    const int iconPx = mathx::Clamp(static_cast<int>(std::lround(76.0f * m_dpiScale)), 96, 144);
    const bool useMac = m_useMacIcons;
    auto state = m_bgState;

    std::thread([state = std::move(state), iconPx, useMac, gen]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        int visibleLoadedBatch = 0;
        bool releasedFlag = false;

        while (!state->shuttingDown.load() && state->iconGeneration.load() == gen) {
            // 启动台正在播放 240Hz 缩放/翻页/鱼眼动画时主动轻让步，避免与渲染线程争抢 CPU 和磁盘 IO
            if (state->isAnimating.load()) {
                Sleep(10);
            }

            IconLoadJob job;
            bool gotJob = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->iconGeneration.load() != gen || state->shuttingDown.load()) {
                    state->bgLoading.store(false);
                    releasedFlag = true;
                    break;
                }
                while (!state->priorityQueue.empty()) {
                    IconLoadJob cand = std::move(state->priorityQueue.back());
                    state->priorityQueue.pop_back();
                    const std::wstring cacheKey = MakeDecodeCacheKey(cand.iconKey, iconPx, useMac);
                    if (state->decodedTargets.count(cacheKey) == 0) {
                        job = std::move(cand);
                        gotJob = true;
                        break;
                    }
                }
                while (!gotJob && !state->normalQueue.empty()) {
                    IconLoadJob cand = std::move(state->normalQueue.back());
                    state->normalQueue.pop_back();
                    const std::wstring cacheKey = MakeDecodeCacheKey(cand.iconKey, iconPx, useMac);
                    if (state->decodedTargets.count(cacheKey) == 0) {
                        job = std::move(cand);
                        gotJob = true;
                        break;
                    }
                }
                if (!gotJob) {
                    state->bgLoading.store(false);
                    releasedFlag = true;
                    break;
                }
            }

            IconBitmap bmp;
            bool macRep = false;
            if (useMac) {
                bmp = MacAppIcons::TryRenderForTarget(job.target, job.name, iconPx);
                if (!bmp.Empty()) macRep = true;
            }
            if (bmp.Empty()) {
                bmp = IconExtractor::Extract(job.target, iconPx);
            }
            const bool needPlate = !macRep && NeedsMacSquircleBacking(bmp);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->shuttingDown.load() || state->iconGeneration.load() != gen) {
                    state->bgLoading.store(false);
                    releasedFlag = true;
                    break;
                }
                if (state->completedGeneration != gen) {
                    state->completedIcons.clear();
                    state->completedGeneration = gen;
                }
                // 仅当成功提取出有效位图时写入 decodedTargets（含 iconPx/useMac），失败空图不永久封禁重试
                if (!bmp.Empty()) {
                    state->decodedTargets.insert(MakeDecodeCacheKey(job.iconKey, iconPx, useMac));
                }
                state->completedIcons.push_back(
                    {std::move(job.iconKey), std::move(bmp), macRep, needPlate, job.priority});
            }
            if (job.priority && (++visibleLoadedBatch % 4 == 0)) {
                HWND notifyHwnd = state->notifyHwnd.load();
                if (notifyHwnd && IsWindow(notifyHwnd)) {
                    PostMessageW(notifyHwnd, kMsgIconsUpdated, 0, 0);
                }
            }
        }

        if (SUCCEEDED(hrCo)) CoUninitialize();
        if (!releasedFlag) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->bgLoading.store(false);
        }
        if (!state->shuttingDown.load()) {
            HWND notifyHwnd = state->notifyHwnd.load();
            if (notifyHwnd && IsWindow(notifyHwnd)) {
                PostMessageW(notifyHwnd, kMsgIconsUpdated, 1, 0);
            }
        }
    }).detach();
}

RECT LaunchpadWindow::PrepareWindowModeSurface() {
    HMONITOR mon = m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    const int monW = std::max(480, static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left));
    const int monH = std::max(360, static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top));
    const float nativeScale=panel_fit::Dpi(mon,m_dpiScale);
    m_dpiScale=m_windowed ? panel_fit::Scale(mi.rcWork,nativeScale,{760.f,480.f,18.f}) : nativeScale;
    const float roomW=static_cast<float>(mi.rcWork.right-mi.rcWork.left-2);
    const float roomH=static_cast<float>(mi.rcWork.bottom-mi.rcWork.top-2);
    const float maxWDip = std::max(760.f,std::floor(roomW/m_dpiScale-36.f));
    const float maxHDip = std::max(480.f,std::floor(roomH/m_dpiScale-36.f));

    // 轻量采样目标屏幕中心区 16x9 缩略亮度（使用 COLORONCOLOR 消除 HALFTONE 40-120ms GPU 同步回读滤波卡顿，并按显示器缓存 15s）
    const ULONGLONG nowLumMs = GetTickCount64();
    if (!m_visible && (!m_hasBgLumSample || m_sampledBgMonitor != mon || (nowLumMs - m_lastBgLumSampleMs) >= 15000ULL)) {
        if (HDC screenDc = GetDC(nullptr)) {
            HDC memDc = CreateCompatibleDC(screenDc);
            if (memDc) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = 16;
                bmi.bmiHeader.biHeight = -9;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                void* bits = nullptr;
                HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (dib && bits) {
                    HGDIOBJ old = SelectObject(memDc, dib);
                    SetStretchBltMode(memDc, COLORONCOLOR);
                    const int sx = mi.rcMonitor.left + monW / 6;
                    const int sy = mi.rcMonitor.top + monH / 6;
                    const int sw = std::max(16, (monW * 2) / 3);
                    const int sh = std::max(9, (monH * 2) / 3);
                    if (StretchBlt(memDc, 0, 0, 16, 9, screenDc, sx, sy, sw, sh, SRCCOPY)) {
                        const auto* px = static_cast<const uint8_t*>(bits);
                        double lumSum = 0.0;
                        constexpr int kTotal = 16 * 9;
                        for (int i = 0; i < kTotal; ++i) {
                            const uint8_t b = px[i * 4 + 0];
                            const uint8_t g = px[i * 4 + 1];
                            const uint8_t r = px[i * 4 + 2];
                            lumSum += static_cast<double>(launchpad_logic::ComputeRelativeLuminance(r, g, b));
                        }
                        m_sampledBgLum = static_cast<float>(lumSum / static_cast<double>(kTotal));
                        m_hasBgLumSample = true;
                        m_sampledBgMonitor = mon;
                        m_lastBgLumSampleMs = nowLumMs;
                    }
                    SelectObject(memDc, old);
                    DeleteObject(dib);
                }
                DeleteDC(memDc);
            }
            ReleaseDC(nullptr, screenDc);
        }
    }

    // 统一程序坞 (Dock) 与启动台 (Launchpad) 的液态毛玻璃光学底座公式，同时严格保留启动台独立透明度滑块控制！
    // Item 15：经 ResolveClearGlassSurface 闭环解算「iOS 26 清透」底色与白字对比度，彻底根治亮壁纸/浅色主题白底白字。
    float effAlpha = mathx::Clamp(m_glassOpacity, 0.0f, 0.92f);
    float effBlur = mathx::Clamp(m_blurRadius, 0.0f, 30.0f);
    m_theme = m_sysTheme.ResolveDockStyle(m_dockTheme, m_dockTintStyle, effAlpha);
    m_theme.transparency = m_sysTheme.transparency;

    const bool preferLightFrost = (m_dockTintStyle == L"frost_white" || m_dockTheme == L"pearl_frost");
    const auto resolved = launchpad_logic::ResolveClearGlassSurface(
        m_glassStyle, m_theme.dark, m_theme.tint.r, m_theme.tint.g, m_theme.tint.b, effAlpha,
        preferLightFrost, m_hasBgLumSample, m_sampledBgLum);
    m_theme.dark = resolved.dark;
    m_theme.tint = RgbaColor{resolved.tintR, resolved.tintG, resolved.tintB, resolved.tintA};
    effAlpha = resolved.effectiveAlpha;

    if (m_glassStyle == L"zero_pure") {
        effBlur = (m_glassOpacity < 0.02f) ? 0.0f : std::min(effBlur, 6.0f);
    } else if (m_glassStyle == L"aurora_prism") {
        effBlur = (m_blurRadius <= 0.5f) ? 0.0f : std::clamp(effBlur, 8.0f, 30.0f);
    } else if (m_glassStyle == L"frosted_silk") {
        effBlur = (m_blurRadius <= 0.5f) ? 0.0f : std::clamp(effBlur, 10.0f, 30.0f);
    } else {
        if (m_blurRadius <= 0.5f) {
            effBlur = 0.0f;
        } else {
            effBlur = std::clamp(effBlur, 8.0f, 30.0f);
        }
    }
    m_theme.tooltipText = m_theme.dark ? RgbaColor{248, 250, 255, 255} : RgbaColor{20, 22, 28, 255};
    m_theme.separator = m_theme.dark ? RgbaColor{255, 255, 255, 86} : RgbaColor{18, 24, 38, 52};

    RECT targetRc{};
    if (m_windowed) {
        m_widthDip = mathx::Clamp(m_customWidthDip, 760.0f, maxWDip);
        m_heightDip = mathx::Clamp(m_customHeightDip, 480.0f, maxHDip);
        m_glass.ConfigureCard(m_widthDip, m_heightDip, 18.0f, 22.0f, m_dpiScale, m_theme, effBlur,
                              effAlpha, true);
        const int winW = m_glass.WindowWidthPx();
        const int winH = m_glass.WindowHeightPx();
        const bool custom=m_hasCustomPos && m_customPosMonitor==m_monitor;
        const auto origin=panel_fit::Place(mi.rcWork,winW,winH,
            custom ? m_winLeftPx : mi.rcWork.left+(mi.rcWork.right-mi.rcWork.left-winW)/2,
            custom ? m_winTopPx : mi.rcWork.top+(mi.rcWork.bottom-mi.rcWork.top-winH)/2);
        const int x=origin.x, y=origin.y;
        m_winLeftPx = x;
        m_winTopPx = y;
        targetRc = {x, y, x + winW, y + winH};
    } else {
        m_widthDip = static_cast<float>(monW) / m_dpiScale;
        m_heightDip = static_cast<float>(monH) / m_dpiScale;
        m_glass.ConfigureFullWindow(monW, monH, m_dpiScale, m_theme, effBlur, effAlpha, true);
        targetRc = {mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.left + monW, mi.rcMonitor.top + monH};
    }

    const int cardWPx = std::max(1, static_cast<int>(m_glass.CardWidthPx()));
    const int cardHPx = std::max(1, static_cast<int>(m_glass.CardHeightPx()));
    if (m_host && m_gridVisual) {
        if (!m_gridSurface) {
            m_gridSurface = m_host->CreateDrawingSurface(cardWPx, cardHPx);
            auto brush = m_host->GetCompositor().CreateSurfaceBrush(m_gridSurface);
            brush.Stretch(wuc::CompositionStretch::Fill);
            m_gridVisual.Brush(brush);
        } else if (m_gridSurfW != cardWPx || m_gridSurfH != cardHPx) {
            m_gridSurface.Resize({cardWPx, cardHPx});
        }
        m_gridSurfW = cardWPx;
        m_gridSurfH = cardHPx;
        const winrt::Windows::Foundation::Numerics::float2 sz{static_cast<float>(cardWPx),
                                                              static_cast<float>(cardHPx)};
        if (m_gridContainer) m_gridContainer.Size(sz);
        m_gridVisual.Size(sz);
        if (m_slotsLayer) m_slotsLayer.Size(sz);
    }

    if (!m_searchFmt || !m_labelFmt || std::fabs(m_formatsDpi - m_dpiScale) > 0.01f) {
        m_searchFmt = m_glass.CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_searchEditFmt =
            m_glass.CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        m_labelFmt = m_glass.CreateTextFormat(12.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        m_hintFmt = m_glass.CreateTextFormat(11.6f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        m_secTitleFmt =
            m_glass.CreateTextFormat(12.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        m_formatsDpi = m_dpiScale;
    }

    // 构建分类胶囊栏热区
    m_catPills.clear();
    const float catY = m_windowed ? 62.0f : 76.0f;
    const float pillH = 26.0f;
    const float gap = 7.0f;
    constexpr size_t kCatCnt = std::size(kCategories);
    const float pillW = 68.0f;
    const float totalW = kCatCnt * pillW + (kCatCnt - 1) * gap;
    float cx = (m_widthDip - totalW) * 0.5f;
    for (const auto& cd : kCategories) {
        m_catPills.push_back({cd.id, cd.label, cx, catY, pillW, pillH});
        cx += pillW + gap;
    }

    RebuildTopActionPills();
    return targetRc;
}

void LaunchpadWindow::RebuildTopActionPills() {
    m_topPills.clear();
    const float y = m_windowed ? 19.0f : 32.0f;
    const float h = 29.0f;
    float x = m_windowed ? 74.0f : 26.0f;
    const bool compact = (m_widthDip < 980.0f);

    if (m_recycleMode) {
        const float wBack = compact ? 50.0f : 58.0f;
        const float wAll = compact ? 42.0f : 48.0f;
        const float wRes = compact ? 80.0f : 90.0f;
        const float gap = compact ? 4.0f : 5.0f;
        m_topPills.push_back({kTopPillRecycleBack, L"← 返回", x, y, wBack, h, 0});
        x += wBack + gap;
        m_topPills.push_back({kTopPillRecycleSelectAll, L"全选", x, y, wAll, h, 0});
        x += wAll + gap;
        const std::wstring resLbl =
            m_recycleSelected.empty()
                ? (compact ? L"♻️ 恢复" : L"♻️ 恢复已选")
                : (L"♻️ 恢复(" + std::to_wstring(m_recycleSelected.size()) + L")");
        m_topPills.push_back(
            {kTopPillRecycleRestoreSel, resLbl, x, y, wRes, h, m_recycleSelected.empty() ? 0 : 3});
    } else if (m_batchMode) {
        const float wPage = compact ? 50.0f : 58.0f;
        const float wRem = compact ? 78.0f : 86.0f;
        const float wDone = compact ? 44.0f : 48.0f;
        const float gap = compact ? 4.0f : 5.0f;
        m_topPills.push_back({kTopPillBatchSelectPage, L"全选页", x, y, wPage, h, 0});
        x += wPage + gap;
        const std::wstring remLbl =
            m_batchSelected.empty()
                ? (compact ? L"🗑️ 移除" : L"🗑️ 移除已选")
                : (L"🗑️ 移除(" + std::to_wstring(m_batchSelected.size()) + L")");
        m_topPills.push_back(
            {kTopPillBatchRemoveSel, remLbl, x, y, wRem, h, m_batchSelected.empty() ? 0 : 2});
        x += wRem + gap;
        m_topPills.push_back({kTopPillBatchDone, L"完成", x, y, wDone, h, 1});
    } else {
        const float wAdd = compact ? 56.0f : 86.0f;
        const float wBat = compact ? 56.0f : 86.0f;
        const float wRec = compact ? 58.0f : 98.0f;
        const float gap = compact ? 4.5f : 6.0f;
        m_topPills.push_back({kTopPillAddApp, compact ? L"＋ 添加" : L"＋ 添加应用", x, y, wAdd, h, 1});
        x += wAdd + gap;
        m_topPills.push_back({kTopPillBatchEnter, compact ? L"✂️ 批量" : L"✂️ 批量移除", x, y, wBat, h, 0});
        x += wBat + gap;
        const size_t recCount = CountExistingHiddenApps();
        const std::wstring recLbl =
            compact ? (L"♻️ " + std::to_wstring(recCount))
                    : (L"♻️ 回收站(" + std::to_wstring(recCount) + L")");
        m_topPills.push_back({kTopPillRecycleEnter, recLbl, x, y, wRec, h, 0});
    }
}

void LaunchpadWindow::PersistHiddenTargets() {
    std::vector<std::wstring> vec(m_hiddenTargets.begin(), m_hiddenTargets.end());
    std::sort(vec.begin(), vec.end());
    if (m_callbacks.onSyncHiddenApps) {
        m_callbacks.onSyncHiddenApps(vec);
    }
}

void LaunchpadWindow::UpdateFisheyeTargets(bool pointerActive) {
    if (!m_visible) {
        m_fisheyeAnimating = false;
        m_animating = false;
        if (m_bgState) m_bgState->isAnimating.store(false);
        return;
    }
    bool anyDiff = false;
    for (auto& sl : m_pageSlots) {
        const float cx = sl.xDip + sl.wDip * 0.5f;
        const float cy = sl.yDip + sl.hDip * (m_hideAppNames ? 0.50f : 0.44f);
        const bool inSameRegion =
            pointerActive && (sl.isFrequentPane == (m_dualPane && !m_recycleMode && m_cursorDipX <= m_leftPaneRectX + m_leftPaneRectW));
        const auto fe = launchpad_logic::ComputeGridFisheyeTarget(
            cx, cy, m_cursorDipX, m_cursorDipY, inSameRegion, sl.isFrequentPane ? 72.0f : 92.0f,
            sl.isFrequentPane ? 0.24f : 0.34f);
        sl.magScale.target = fe.scale;
        sl.magLift.target = fe.liftY;
        sl.pushX.target = fe.pushX;
        sl.pushY.target = fe.pushY;
        if (std::fabs(sl.magScale.value - fe.scale) > 0.002f ||
            std::fabs(sl.magLift.value - fe.liftY) > 0.08f ||
            std::fabs(sl.pushX.value - fe.pushX) > 0.08f ||
            std::fabs(sl.pushY.value - fe.pushY) > 0.08f) {
            anyDiff = true;
        }
    }
    if (anyDiff) {
        m_fisheyeAnimating = true;
        m_animating = true;
        if (m_callbacks.onWakeAnimation) m_callbacks.onWakeAnimation();
        else if (m_hwnd) SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);
    }
}

void LaunchpadWindow::CommitWindowGeometry(const RECT& targetRect, bool showAndActivate) {
    if (!m_hwnd) return;
    const int w = std::max(1, static_cast<int>(targetRect.right - targetRect.left));
    const int h = std::max(1, static_cast<int>(targetRect.bottom - targetRect.top));
    UINT flags = SWP_NOOWNERZORDER;
    if (showAndActivate) {
        flags |= SWP_SHOWWINDOW;
    } else {
        flags |= SWP_NOACTIVATE;
    }
    SetWindowPos(m_hwnd, HWND_TOPMOST, targetRect.left, targetRect.top, w, h, flags);
}

bool LaunchpadWindow::VisiblePageHasPendingIcons() const {
    std::vector<size_t> visIdx;
    visIdx.reserve(m_pageSlots.size());
    for (const auto& s : m_pageSlots) visIdx.push_back(s.appIndex);

    std::vector<bool> ready(m_allApps.size(), false);
    std::vector<bool> uploaded(m_allApps.size(), false);
    for (size_t i = 0; i < m_allApps.size(); ++i) {
        ready[i] = m_allApps[i].iconReady;
        uploaded[i] = (m_allApps[i].gpuIconSurface != nullptr) || m_allApps[i].icon.Empty();
    }
    return launchpad_logic::NeedsRedrawForVisiblePage(visIdx, ready, uploaded);
}

void LaunchpadWindow::SyncConfig(const DockConfig& config, const Theme& sysTheme) {
    const bool useMacChanged = (config.useMacSystemIcons != m_useMacIcons);
    std::unordered_set<std::wstring> prevCustomTargets;
    for (const auto& ca : m_customApps) {
        if (!ca.target.empty()) prevCustomTargets.insert(spotlight_catalog::PreferenceKey(AppResolver::NormalizeLower(ca.target),ca.args));
    }
    std::unordered_set<std::wstring> nextCustomTargets;
    for (const auto& ca : config.launchpadCustomApps) {
        if (!ca.target.empty()) nextCustomTargets.insert(spotlight_catalog::PreferenceKey(AppResolver::NormalizeLower(ca.target),ca.args));
    }

    m_sysTheme = sysTheme;
    m_dockTheme = config.dockTheme;
    m_dockTintStyle = config.dockTintStyle;
    m_dockGlassOpacity = config.glassOpacity;
    m_windowed = config.launchpadWindowed;
    m_dualPane = config.launchpadDualPane;
    m_hideAppNames = config.launchpadHideAppNames;
    m_glassStyle = config.launchpadGlassStyle;
    m_glassOpacity = config.launchpadGlassOpacity;
    m_blurRadius = config.launchpadBlurRadius;
    m_customWidthDip = config.launchpadWidthDip;
    m_customHeightDip = config.launchpadHeightDip;
    m_customApps = config.launchpadCustomApps;
    m_hiddenTargets.clear();
    for (const auto& h : config.launchpadHiddenApps) {
        m_hiddenTargets.insert(AppResolver::NormalizeLower(h));
    }
    m_customCategories = config.launchpadAppCategories;
    m_useCounts = config.launchpadUseCounts;

    // 同步移除已在设置中删除的自定义应用，避免幽灵残留
    bool removedCustom = false;
    for (const auto& oldT : prevCustomTargets) {
        if (nextCustomTargets.count(oldT) == 0) {
            for (auto it = m_allApps.begin(); it != m_allApps.end();) {
                if (it->stateKey == oldT) {
                    it = m_allApps.erase(it);
                    removedCustom = true;
                } else {
                    ++it;
                }
            }
        }
    }
    if (removedCustom) RebuildAppIndexMap();

    if (useMacChanged) {
        m_useMacIcons = config.useMacSystemIcons;
        if (m_bgState) {
            std::lock_guard<std::mutex> lock(m_bgState->mutex);
            m_bgState->iconGeneration.fetch_add(1);
            m_bgState->priorityQueue.clear();
            m_bgState->normalQueue.clear();
            m_bgState->decodedTargets.clear();
            m_bgState->completedIcons.clear();
        }
        for (auto& a : m_allApps) {
            a.iconReady = false;
            a.gpuBitmap = nullptr;
            a.gpuIconBrush = nullptr;
            a.gpuIconSurface = nullptr;
            a.gpuIconSurfacePx = 0;
        }
    }

    ApplyPendingScannedApps();
    MergeCustomAppsIntoScanned();
    if (useMacChanged) {
        SyncIconLoadQueue();
    }

    if (m_visible && m_hwnd) {
        const RECT rc = PrepareWindowModeSurface();
        RebuildFiltered();
        RebuildPageSlots();
        Redraw();
        ApplyVisualTransforms();
        CommitWindowGeometry(rc, false);
    }
}

void LaunchpadWindow::SetWindowedMode(bool windowed) {
    if (m_windowed == windowed) return;
    if (!m_visible) {
        m_windowed = windowed;
        return;
    }
    if (!m_hwnd) return;

    m_transitioningMode = true;
    m_suppressDeactivateHide = true;
    KillTimer(m_hwnd, kTimerLpAnimFallback);

    m_windowed = windowed;
    m_page = 0;
    m_hoverCell = -1;

    const RECT targetRc = PrepareWindowModeSurface();
    RebuildFiltered();
    RebuildPageSlots();

    m_openScale.Snap(0.96f);
    m_openScale.target = 1.0f;
    m_openOpacity.Snap(0.86f);
    m_openOpacity.target = 1.0f;
    m_pageOffsetDip.Snap(0.0f);
    m_pageOffsetDip.target = 0.0f;
    m_animating = true;

    Redraw();
    ApplyVisualTransforms();
    CommitWindowGeometry(targetRc, false);
    if (m_callbacks.onWakeAnimation) m_callbacks.onWakeAnimation();
    else SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);

    m_suppressDeactivateHide = false;
    m_transitioningMode = false;
}

void LaunchpadWindow::SetDualPaneMode(bool dualPane) {
    if (m_dualPane == dualPane) return;
    m_dualPane = dualPane;
    m_page = 0;
    m_hoverCell = -1;
    if (m_visible) {
        RebuildFiltered();
        RebuildPageSlots();
        m_pageOffsetDip.Snap(dualPane ? 28.0f : -28.0f);
        m_pageOffsetDip.target = 0.0f;
        m_animating = true;
        Redraw();
        ApplyVisualTransforms();
        if (m_callbacks.onWakeAnimation) m_callbacks.onWakeAnimation();
        else SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);
    }
}

void LaunchpadWindow::SetHideAppNames(bool hideAppNames) {
    if (m_hideAppNames == hideAppNames) return;
    m_hideAppNames = hideAppNames;
    if (m_visible) {
        SyncSlotVisualTree();
        ApplySlotVisualTransforms();
        Redraw();
    }
}

void LaunchpadWindow::Toggle(const DockConfig& config, HMONITOR monitor, float dpiScale,
                             const Theme& sysTheme) {
    if (m_visible) {
        Hide();
        return;
    }
    if (!m_hwnd) return;

    ApplyPendingScannedApps();
    DrainCompletedIcons();

    if (config.useMacSystemIcons != m_useMacIcons) {
        m_useMacIcons = config.useMacSystemIcons;
        if (m_bgState) {
            std::lock_guard<std::mutex> lock(m_bgState->mutex);
            m_bgState->iconGeneration.fetch_add(1);
            m_bgState->priorityQueue.clear();
            m_bgState->normalQueue.clear();
            m_bgState->decodedTargets.clear();
            m_bgState->completedIcons.clear();
        }
        for (auto& a : m_allApps) {
            a.iconReady = false;
            a.gpuBitmap = nullptr;
            a.gpuIconBrush = nullptr;
            a.gpuIconSurface = nullptr;
            a.gpuIconSurfacePx = 0;
        }
    }

    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    m_windowed = config.launchpadWindowed;
    m_dualPane = config.launchpadDualPane;
    m_hideAppNames = config.launchpadHideAppNames;
    m_glassStyle = config.launchpadGlassStyle;
    m_glassOpacity = config.launchpadGlassOpacity;
    m_blurRadius = config.launchpadBlurRadius;
    m_customWidthDip = config.launchpadWidthDip;
    m_customHeightDip = config.launchpadHeightDip;
    m_customApps = config.launchpadCustomApps;
    m_sysTheme = sysTheme;
    m_dockTheme = config.dockTheme;
    m_dockTintStyle = config.dockTintStyle;
    m_dockGlassOpacity = config.glassOpacity;
    const float prevDpiScale = m_dpiScale;
    m_dpiScale = std::max(1.0f, dpiScale);
    if (std::fabs(m_dpiScale - prevDpiScale) > 0.01f) {
        const int wantPx = mathx::Clamp(static_cast<int>(std::lround(76.0f * m_dpiScale)), 96, 144);
        for (auto& a : m_allApps) {
            if (a.iconReady && !a.icon.Empty() && std::max(a.icon.width, a.icon.height) + 8 < wantPx) {
                a.iconReady = false;
                a.gpuBitmap = nullptr;
                a.gpuIconBrush = nullptr;
                a.gpuIconSurface = nullptr;
                a.gpuIconSurfacePx = 0;
            }
        }
    }
    m_pressedAction.clear();
    m_rightAction.clear();
    m_pressedCell = -1;
    m_rightPressedCell = -2;
    m_glassMenuOpen = false;
    m_hiddenTargets.clear();
    for (const auto& h : config.launchpadHiddenApps) {
        m_hiddenTargets.insert(AppResolver::NormalizeLower(h));
    }
    m_customCategories = config.launchpadAppCategories;
    m_useCounts = config.launchpadUseCounts;
    MergeCustomAppsIntoScanned();

    m_query.clear();
    m_searchEdit.ResetToEnd(0);
    m_selectingSearch = false;
    m_resizing = false;
    m_resizeEdge = desktop_box_logic::BoxResizeEdge::None;
    m_suppressNextClickAfterDblClk = false;
    m_activeCategory = launchpad_logic::kCatAll;
    m_toastText.clear();
    m_batchMode = false;
    m_recycleMode = false;
    m_batchSelected.clear();
    m_recycleSelected.clear();
    m_page = 0;
    m_hoverCell = -1;
    m_hoverCatPill = -1;
    m_hoverTopPill = -1;
    m_searchFocused = true;
    m_caretBlinkOn = true;
    m_cursorDipX = -200.0f;
    m_cursorDipY = -200.0f;

    EnsureAppsScanned(config.pinned);
    const RECT targetRc = PrepareWindowModeSurface();

    m_openScale.Snap(0.95f);
    m_openScale.target = 1.0f;
    m_openOpacity.Snap(0.0f);
    m_openOpacity.target = 1.0f;
    m_pageOffsetDip.Snap(0.0f);
    m_pageOffsetDip.target = 0.0f;
    m_animating = true;
    m_fisheyeAnimating = false;
    m_firstOpenFrame = true;
    if (m_bgState) m_bgState->isAnimating.store(true);

    RebuildFiltered();
    RebuildPageSlots();

    Redraw();
    ApplyVisualTransforms();

    m_suppressDeactivateHide = true;
    m_suppressFocusRedraw = true;
    CommitWindowGeometry(targetRc, true);
    AllowSetForegroundWindow(ASFW_ANY);
    SetForegroundWindow(m_hwnd);
    SetFocus(m_hwnd);
    m_suppressFocusRedraw = false;
    m_suppressDeactivateHide = false;

    m_openedTickMs = GetTickCount64();
    m_prevMouseDown =
        ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) &
         0x8000) != 0;
    SetTimer(m_hwnd, kTimerLpCaret, 520, nullptr);
    SetTimer(m_hwnd, kTimerLpOutsideGuard, 35, nullptr);
    KillTimer(m_hwnd, kTimerLpIdleTrim);
    m_visible = true;
    if (m_callbacks.onWakeAnimation) m_callbacks.onWakeAnimation();
    else SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);
}

void LaunchpadWindow::Hide() {
    if (!m_visible) return;
    m_visible = false;
    m_animating = false;
    m_fisheyeAnimating = false;
    m_pendingIconUploads = false;
    if (m_bgState) m_bgState->isAnimating.store(false);
    // 立即归位各图标格鱼眼弹簧，防止 Hide() 后延迟到达的 WM_MOUSELEAVE 看到残留形变重新拉起动画！
    for (auto& sl : m_pageSlots) {
        sl.magScale.Snap(1.0f);
        sl.magLift.Snap(0.0f);
        sl.pushX.Snap(0.0f);
        sl.pushY.Snap(0.0f);
    }
    m_trackingLeave = false;
    m_selectingSearch = false;
    m_resizing = false;
    m_wheelAccum = 0;
    m_resizeEdge = desktop_box_logic::BoxResizeEdge::None;
    m_suppressNextClickAfterDblClk = false;
    m_searchEdit.imeComp.clear();
    m_batchMode = false;
    m_recycleMode = false;
    m_batchSelected.clear();
    m_recycleSelected.clear();
    m_hoverCell = -1;
    m_pressedAction.clear();
    m_rightAction.clear();
    m_pressedCell = -1;
    m_rightPressedCell = -2;
    m_focusCell = -1;
    m_glassMenuOpen = false;
    m_transitioningMode = false;
    m_suppressDeactivateHide = false;
    m_suppressFocusRedraw = false;
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->Hide();
    if (m_hwnd && GetCapture() == m_hwnd) ReleaseCapture();
    KillTimer(m_hwnd, kTimerLpAnimFallback);
    KillTimer(m_hwnd, kTimerLpCaret);
    KillTimer(m_hwnd, kTimerLpOutsideGuard);
    if (m_glass.Root()) m_glass.Root().Opacity(0.0f);
    ShowWindow(m_hwnd, SW_HIDE);
    // 12s 内二次唤出保留 GPU 表面 <0.4ms 瞬开；隐藏超 12s 后自动回收全屏毛玻璃与网格纹理，压降常驻显存/内存
    if (m_hwnd) SetTimer(m_hwnd, kTimerLpIdleTrim, 12000, nullptr);
}

void LaunchpadWindow::ApplyVisualTransforms() {
    const float op = mathx::Clamp(m_openOpacity.value, 0.0f, 1.0f);
    if (m_glass.Root()) {
        m_glass.Root().Opacity(op);
    }
    if (m_gridContainer) {
        const float padPx = m_glass.ShadowPadPx();
        const float wPx = static_cast<float>(m_gridSurfW);
        const float hPx = static_cast<float>(m_gridSurfH);
        // Item 9：保持预光栅化文字容器 1.0 原生缩放 + 整数像素滑入，彻底消除启动动画期间文字模糊与终帧清晰度跳变
        const float liftPx = std::round((1.0f - op) * 14.0f * m_dpiScale);
        m_gridContainer.CenterPoint({wPx * 0.5f, hPx * 0.5f, 0.0f});
        m_gridContainer.Scale({1.0f, 1.0f, 1.0f});
        m_gridContainer.Offset({std::round(padPx + m_pageOffsetDip.value * m_dpiScale), std::round(padPx + liftPx), 0.0f});
    }
}

bool LaunchpadWindow::Step(float dt) {
    if (!m_visible) {
        m_animating = false;
        m_fisheyeAnimating = false;
        m_pendingIconUploads = false;
        if (m_bgState) m_bgState->isAnimating.store(false);
        return false;
    }
    if ((!m_animating && !m_fisheyeAnimating && !m_pendingIconUploads) || m_transitioningMode) {
        if (m_bgState) m_bgState->isAnimating.store(false);
        return false;
    }

    float clampedDt = mathx::Clamp(dt, 0.001f, 0.033f);
    if (m_firstOpenFrame) {
        // 避免点击启动台首帧携带上一消息耗时导致跳过前几帧产生跳帧感
        clampedDt = std::min(clampedDt, 1.0f / 120.0f);
        m_firstOpenFrame = false;
    }
    const SpringParams sp = SpringParams::FromResponse(0.20f, 0.88f);
    const SpringParams opSp = SpringParams::FromResponse(0.15f, 0.94f);
    const SpringParams fishSp = SpringParams::FromResponse(0.18f, 0.76f);
    const bool scaleMoving = m_openScale.Step(clampedDt, sp, 0.0008f);
    const bool slideMoving = m_pageOffsetDip.Step(clampedDt, sp, 0.18f);
    const bool alphaMoving = m_openOpacity.Step(clampedDt, opSp, 0.004f);

    bool fisheyeMoving = false;
    if (m_fisheyeAnimating) {
        for (auto& sl : m_pageSlots) {
            fisheyeMoving |= sl.magScale.Step(clampedDt, fishSp, 0.002f);
            fisheyeMoving |= sl.magLift.Step(clampedDt, fishSp, 0.08f);
            fisheyeMoving |= sl.pushX.Step(clampedDt, fishSp, 0.08f);
            fisheyeMoving |= sl.pushY.Step(clampedDt, fishSp, 0.08f);
        }
        // 240Hz 纯 GPU 硬件变换：仅更新每格独立 SpriteVisual 的 Offset/Scale，彻底消除每帧整页 D2D 重绘掉帧！
        ApplySlotVisualTransforms();
        if (!fisheyeMoving) {
            m_fisheyeAnimating = false;
        }
    }

    ApplyVisualTransforms();

    // 分帧预算增量上传新解码好的图标至 GPU（动画期每帧 <=3 个，耗时 <1.2ms，彻底杜绝掉帧）
    if (m_pendingIconUploads) {
        m_pendingIconUploads = UploadVisibleIconsBudgeted((scaleMoving || slideMoving || alphaMoving) ? 3 : 8);
    }

    const bool stillSpring = scaleMoving || slideMoving || alphaMoving || fisheyeMoving;
    if (!stillSpring) {
        m_animating = false;
        m_openScale.Snap(1.0f);
        m_openOpacity.Snap(1.0f);
        m_pageOffsetDip.Snap(0.0f);
        ApplyVisualTransforms();
    }
    if (m_bgState) m_bgState->isAnimating.store(m_animating || m_fisheyeAnimating);

    if (!stillSpring && !m_pendingIconUploads) {
        KillTimer(m_hwnd, kTimerLpAnimFallback);
        return false;
    }
    return true;
}

int LaunchpadWindow::TotalPages() const {
    if (m_filtered.empty()) return 1;
    const int perPage = ItemsPerPage();
    return static_cast<int>((m_filtered.size() + perPage - 1) / perPage);
}

void LaunchpadWindow::RebuildFiltered() {
    m_filtered.clear();
    m_frequentIndices.clear();
    const std::wstring qLower = AppResolver::NormalizeLower(veyrell::FoldWidth(m_query));
    const bool filterCat =
        !m_recycleMode && (!m_activeCategory.empty() && m_activeCategory != launchpad_logic::kCatAll);

    std::vector<std::pair<int, size_t>> scoredMatches;
    scoredMatches.reserve(m_allApps.size());
    std::vector<launchpad_logic::FrequentCandidate> freqCands;
    freqCands.reserve(m_allApps.size());
    for (size_t i = 0; i < m_allApps.size(); ++i) {
        const auto& a = m_allApps[i];
        const bool isHidden = (m_hiddenTargets.count(a.stateKey) > 0);
        if (m_recycleMode) {
            if (!isHidden) continue;
        } else {
            if (isHidden) continue;
        }

        const int queryScore =
            qLower.empty()
                ? 1
                : search_match::ScoreAppMatchPrecomputed(a.nameLower, a.pinyinInitials, a.pinyinFull,
                                                         a.targetStemLower, qLower);

        // 双栏模式搜索时左侧「常用应用」同步过滤匹配项，不再堆满无关应用
        if (m_dualPane && !m_recycleMode && (qLower.empty() || queryScore > 0)) {
            int cnt = 0;
            auto itCnt = m_useCounts.find(a.stateKey);
            if (itCnt != m_useCounts.end()) cnt = itCnt->second;
            const bool pinned = m_callbacks.isPinned && m_callbacks.isPinned(a.target,a.args);
            freqCands.push_back({i, cnt, pinned});
        }

        if (filterCat && EffectiveCategoryFor(a) != m_activeCategory) continue;

        if (queryScore > 0) {
            if (qLower.empty()) {
                m_filtered.push_back(i);
            } else {
                scoredMatches.push_back({queryScore, i});
            }
        }
    }

    if (!qLower.empty()) {
        std::stable_sort(scoredMatches.begin(), scoredMatches.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        m_filtered.reserve(scoredMatches.size());
        for (const auto& sm : scoredMatches) m_filtered.push_back(sm.second);
    }

    if (m_dualPane && !m_recycleMode) {
        const size_t maxFreq = static_cast<size_t>(RowsPerPage() * 2);
        m_frequentIndices = launchpad_logic::SelectFrequentApps(std::move(freqCands), maxFreq);
    }

    m_page = std::clamp(m_page, 0, std::max(0, TotalPages() - 1));
    RebuildTopActionPills();
}

void LaunchpadWindow::LaunchEntry(const std::wstring& target, const std::wstring& args,
                                  const std::wstring& key) {
    if (!Launcher::Launch(target, args)) {
        m_toastText = L"未能打开应用，请检查快捷方式或重新添加应用";
        Redraw();
        return;
    }
    spotlight_catalog::RecordUse(m_useCounts,key);
    if (m_callbacks.onRecordAppLaunch) m_callbacks.onRecordAppLaunch(key);
    Hide();
}

void LaunchpadWindow::RebuildPageSlots() {
    // 扫描结果可能在按下与松开之间重排，避免启动原位置上的另一项。
    m_pressedCell = -1;
    m_pageSlots.clear();
    const int cols = ColsPerPage();
    const int rows = RowsPerPage();
    const int perPage = cols * rows;
    const size_t start = static_cast<size_t>(m_page) * perPage;
    const size_t end = std::min(m_filtered.size(), start + perPage);

    const float topBase = m_windowed ? 104.0f : 124.0f;
    const float bottomPad = m_windowed ? 66.0f : 86.0f;
    const float availH = std::max(260.0f, m_heightDip - topBase - bottomPad);
    const float gridH = std::min(availH, m_windowed ? 476.0f : 600.0f);
    const float startY = topBase + (availH - gridH) * 0.5f;

    if (m_dualPane && !m_recycleMode) {
        const float outerMargin = m_windowed ? 42.0f : 72.0f;
        const float paneGap = m_windowed ? 20.0f : 32.0f;
        const float totalW = std::min(m_widthDip - outerMargin * 2.0f, 1340.0f);
        const float leftW = m_windowed ? 226.0f : 272.0f;
        const float rightW = std::max(320.0f, totalW - leftW - paneGap);
        const float baseX = (m_widthDip - totalW) * 0.5f;

        m_leftPaneRectX = baseX;
        m_leftPaneRectY = startY - 22.0f;
        m_leftPaneRectW = leftW;
        m_leftPaneRectH = gridH + 28.0f;

        // 1) 左栏：常用应用 (2 列 × rows 行)
        const float fCellW = (leftW - 16.0f) / 2.0f;
        const float fCellH = (gridH - 12.0f) / static_cast<float>(rows);
        for (size_t i = 0; i < m_frequentIndices.size(); ++i) {
            const int r = static_cast<int>(i) / 2;
            const int c = static_cast<int>(i) % 2;
            CellSlot slot;
            slot.appIndex = m_frequentIndices[i];
            slot.xDip = baseX + 8.0f + c * fCellW;
            slot.yDip = startY + 10.0f + r * fCellH;
            slot.wDip = fCellW;
            slot.hDip = fCellH;
            slot.isFrequentPane = true;
            m_pageSlots.push_back(slot);
        }

        // 2) 右栏：全部应用 (5 列 × rows 行)
        const float rStartX = baseX + leftW + paneGap;
        const float cellW = rightW / static_cast<float>(cols);
        const float cellH = (gridH - 12.0f) / static_cast<float>(rows);
        for (size_t i = start; i < end; ++i) {
            const size_t local = i - start;
            const int r = static_cast<int>(local) / cols;
            const int c = static_cast<int>(local) % cols;
            CellSlot slot;
            slot.appIndex = m_filtered[i];
            slot.xDip = rStartX + c * cellW;
            slot.yDip = startY + 10.0f + r * cellH;
            slot.wDip = cellW;
            slot.hDip = cellH;
            slot.isFrequentPane = false;
            m_pageSlots.push_back(slot);
        }
    } else {
        m_leftPaneRectW = 0.0f;
        const float sidePad = m_windowed ? 84.0f : 168.0f;
        const float gridW = std::min(m_widthDip - sidePad, 1140.0f);
        const float cellW = gridW / static_cast<float>(cols);
        const float cellH = gridH / static_cast<float>(rows);
        const float startX = (m_widthDip - gridW) * 0.5f;
        for (size_t i = start; i < end; ++i) {
            const size_t local = i - start;
            const int r = static_cast<int>(local) / cols;
            const int c = static_cast<int>(local) % cols;
            CellSlot slot;
            slot.appIndex = m_filtered[i];
            slot.xDip = startX + c * cellW;
            slot.yDip = startY + r * cellH;
            slot.wDip = cellW;
            slot.hDip = cellH;
            slot.isFrequentPane = false;
            m_pageSlots.push_back(slot);
        }
    }

    if (m_focusCell >= static_cast<int>(m_pageSlots.size())) {
        m_focusCell = m_pageSlots.empty() ? -1 : 0;
    }
    SyncIconLoadQueue();
}

void LaunchpadWindow::Redraw() {
    RedrawChromeOnly();
    RedrawGridOnly();
}

void LaunchpadWindow::SyncSearchImePos() {
    if (!m_hwnd) return;
    if (HIMC himc = ImmGetContext(m_hwnd)) {
        const float padPx = m_glass.ShadowPadPx();
        const float sbTopDip = m_windowed ? 18.0f : 31.0f;
        const float effSbWDip = EffectiveSearchBoxWidthDip();
        const float sbX = (m_widthDip - effSbWDip) * 0.5f;
        const LONG cx = static_cast<LONG>(
            std::lround(padPx + (sbX + 33.0f) * m_dpiScale + m_searchCaretRes.caretRelX));
        const LONG cy = static_cast<LONG>(
            std::lround(padPx + (sbTopDip + kSearchBoxHDip + 4.0f) * m_dpiScale));
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = {cx, cy};
        ImmSetCompositionWindow(himc, &cf);
        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_CANDIDATEPOS;
        cand.ptCurrentPos = {cx, cy};
        ImmSetCandidateWindow(himc, &cand);
        ImmReleaseContext(m_hwnd, himc);
    }
}

void LaunchpadWindow::RedrawChromeOnly() {
    const float s = m_dpiScale;
    const bool darkTheme = m_theme.dark;
    const D2D1_COLOR_F accentCol = D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f);
    const D2D1_COLOR_F dangerCol = D2D1::ColorF(1.0f, 59 / 255.0f, 48 / 255.0f, 0.96f);
    const D2D1_COLOR_F emeraldCol = D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f);
    RebuildTopActionPills();

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> priTxtB, dimB, whiteB, shadowTxtB, darkPillScrimB, darkPillHovScrimB,
            searchBg, searchBorder, focusBorder, caretB, dotB, dotActiveB, greenB;
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.99f, 0.995f, 1.0f, 0.99f)
                      : D2D1::ColorF(0.08f, 0.10f, 0.16f, 0.97f),
            priTxtB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.92f, 0.95f, 1.0f, 0.90f)
                      : D2D1::ColorF(0.18f, 0.22f, 0.30f, 0.80f),
            dimB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f), whiteB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.03f, 0.62f)
                      : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.55f),
            shadowTxtB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.08f, 0.14f, 0.38f), darkPillScrimB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.12f, 0.20f, 0.50f), darkPillHovScrimB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.06f, 0.09f, 0.15f, m_searchFocused ? 0.68f : 0.50f)
                      : D2D1::ColorF(1.0f, 1.0f, 1.0f, m_searchFocused ? 0.78f : 0.56f),
            searchBg.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f) : D2D1::ColorF(0.15f, 0.20f, 0.30f, 0.22f),
            searchBorder.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.24f, 0.64f, 1.0f, 0.98f), focusBorder.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.32f, 0.80f, 1.0f, 1.0f) : D2D1::ColorF(0.0f, 0.44f, 1.0f, 1.0f),
            caretB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1, 1, 1, 0.50f) : D2D1::ColorF(0.12f, 0.16f, 0.24f, 0.30f), dotB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1, 1, 1, 0.99f) : D2D1::ColorF(0.08f, 0.48f, 0.98f, 0.98f),
            dotActiveB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(52 / 255.0f, 211 / 255.0f, 102 / 255.0f, 0.98f), greenB.put());

        auto drawLaunchpadPill = [&](const D2D1_RECT_F& pr, float radius, bool hov, bool active,
                                     D2D1_COLOR_F col) {
            if (darkTheme && !active) {
                const float r = std::min(radius, std::min(pr.right - pr.left, pr.bottom - pr.top) * 0.5f);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(pr, r, r),
                                          hov ? darkPillHovScrimB.get() : darkPillScrimB.get());
            }
            LiquidGlass::DrawGlassPill(ctx, pr, radius, hov, active, col, darkTheme, s);
        };
        auto drawCrispText = [&](const wchar_t* str, UINT32 len, IDWriteTextFormat* fmt, const D2D1_RECT_F& rc,
                                 ID2D1Brush* br) {
            if (!fmt || !br) return;
            if (darkTheme && shadowTxtB) {
                const D2D1_RECT_F sh =
                    D2D1::RectF(rc.left, rc.top + 1.0f * s, rc.right, rc.bottom + 1.0f * s);
                ctx->DrawTextW(str, len, fmt, sh, shadowTxtB.get());
            }
            ctx->DrawTextW(str, len, fmt, rc, br);
        };

        if (m_windowed) {
            LiquidGlass::DrawWindowGlass(
                ctx, D2D1::RectF(0.0f, 0.0f, m_widthDip * s, m_heightDip * s), 22.0f * s, darkTheme, s,
                m_cursorDipX * s, m_cursorDipY * s, m_glassStyle == L"aurora_prism");
            LiquidGlass::DrawMacTrafficLights(ctx, 22.0f * s, 33.5f * s, 18.0f * s, 6.2f * s,
                                              m_hoverTrafficIdx >= 0, m_hoverTrafficIdx, s);
            winrt::com_ptr<ID2D1SolidColorBrush> gripArcB;
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f), gripArcB.put());
            ctx->DrawLine(D2D1::Point2F((m_widthDip - 18.0f) * s, (m_heightDip - 8.5f) * s),
                          D2D1::Point2F((m_widthDip - 8.5f) * s, (m_heightDip - 18.0f) * s), gripArcB.get(),
                          1.3f * s);
            ctx->DrawLine(D2D1::Point2F((m_widthDip - 13.0f) * s, (m_heightDip - 8.5f) * s),
                          D2D1::Point2F((m_widthDip - 8.5f) * s, (m_heightDip - 13.0f) * s), gripArcB.get(),
                          1.3f * s);
        } else {
            // 全屏启动台模式同样叠加顶部柔光高光带，与程序坞毛玻璃光学质感保持 100% 统一
            const D2D1_GRADIENT_STOP fsStops[2] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, darkTheme ? 0.08f : 0.24f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> fsCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> fsSheen;
            if (SUCCEEDED(ctx->CreateGradientStopCollection(fsStops, 2, fsCol.put())) &&
                SUCCEEDED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f),
                                                        D2D1::Point2F(0.0f, m_heightDip * 0.34f * s)),
                    fsCol.get(), fsSheen.put()))) {
                ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, m_widthDip * s, m_heightDip * 0.34f * s), fsSheen.get());
            }
        }

        // 左上角操作胶囊组：[✂️ 批量移除] + [♻️ 回收站(N)]（以及批量模式/回收站模式下的多选操作胶囊）
        for (size_t i = 0; i < m_topPills.size(); ++i) {
            const auto& tp = m_topPills[i];
            const bool hov = (static_cast<int>(i) == m_hoverTopPill);
            const bool active = (tp.accentKind != 0);
            D2D1_COLOR_F pillCol = accentCol;
            if (tp.accentKind == 2) pillCol = dangerCol;
            else if (tp.accentKind == 3) pillCol = emeraldCol;
            const D2D1_RECT_F pr =
                D2D1::RectF(tp.xDip * s, tp.yDip * s, (tp.xDip + tp.wDip) * s, (tp.yDip + tp.hDip) * s);
            drawLaunchpadPill(pr, 10.5f * s, hov, active, pillCol);
            if (m_hintFmt) {
                drawCrispText(tp.label.c_str(), static_cast<UINT32>(tp.label.size()), m_hintFmt.get(), pr,
                              active ? whiteB.get() : priTxtB.get());
            }
        }

        // 右上角按钮组：[✦ 外观] + [◫ 双栏] + [❐ 悬浮框 / ⛶ 全屏]
        const float topBtnY = (m_windowed ? 19.0f : 32.0f) * s;
        const float btnH = 29.0f * s;
        {
            const float mbW = 74.0f * s;
            const float mbX = (m_widthDip - 18.0f) * s - mbW;
            const D2D1_RECT_F mbRc = D2D1::RectF(mbX, topBtnY, mbX + mbW, topBtnY + btnH);
            drawLaunchpadPill(mbRc, 10.5f * s, m_hoverRightBtn == 3, false, accentCol);
            if (m_hintFmt) {
                const wchar_t* modeLbl = m_windowed ? L"⛶ 全屏" : L"❐ 悬浮框";
                drawCrispText(modeLbl, static_cast<UINT32>(wcslen(modeLbl)), m_hintFmt.get(), mbRc,
                              priTxtB.get());
            }

            const float dpW = 74.0f * s;
            const float dpX = mbX - 6.0f * s - dpW;
            const D2D1_RECT_F dpRc = D2D1::RectF(dpX, topBtnY, dpX + dpW, topBtnY + btnH);
            drawLaunchpadPill(dpRc, 10.5f * s, m_hoverRightBtn == 2, m_dualPane, accentCol);
            if (m_hintFmt) {
                const wchar_t* dpLbl = m_dualPane ? L"◫ 双栏开" : L"◫ 双栏";
                drawCrispText(dpLbl, static_cast<UINT32>(wcslen(dpLbl)), m_hintFmt.get(), dpRc,
                              m_dualPane ? whiteB.get() : priTxtB.get());
            }

            const float gsW = 76.0f * s;
            const float gsX = dpX - 6.0f * s - gsW;
            const D2D1_RECT_F gsRc = D2D1::RectF(gsX, topBtnY, gsX + gsW, topBtnY + btnH);
            const bool gsActive =
                m_glassMenuOpen && m_contextMenu && m_contextMenu->IsVisibleFor(ContextMenuSource::Launchpad);
            drawLaunchpadPill(gsRc, 10.5f * s, m_hoverRightBtn == 1, gsActive, accentCol);
            if (m_hintFmt) {
                const wchar_t* gsLbl = L"✦ 外观";
                drawCrispText(gsLbl, static_cast<UINT32>(wcslen(gsLbl)), m_hintFmt.get(), gsRc,
                              gsActive ? whiteB.get() : priTxtB.get());
            }
        }

        // 顶部居中交互式搜索框（全主题高对比矢量闪烁光标，默认空态与聚焦打字态均清晰可见）
        const float sbTopDip = m_windowed ? 18.0f : 31.0f;
        const float effSbWDip = EffectiveSearchBoxWidthDip();
        const float sbW = effSbWDip * s;
        const float sbH = kSearchBoxHDip * s;
        const float sbX = (m_widthDip * s - sbW) * 0.5f;
        const float sbY = sbTopDip * s;
        const D2D1_RECT_F sbRectPx = D2D1::RectF(sbX, sbY, sbX + sbW, sbY + sbH);
        const D2D1_ROUNDED_RECT sbRR = D2D1::RoundedRect(sbRectPx, 11.0f * s, 11.0f * s);
        ctx->FillRoundedRectangle(sbRR, searchBg.get());
        if (m_searchFocused) ctx->DrawRoundedRectangle(sbRR, focusBorder.get(), 1.5f * s);
        MacIcons::DrawSearch(ctx, sbX + 17.0f * s, sbY + sbH * 0.5f, 14.0f * s,
                             m_searchFocused ? focusBorder.get() : dimB.get());

        IDWriteTextFormat* editFmt = m_searchEditFmt ? m_searchEditFmt.get() : m_searchFmt.get();
        if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
            const std::wstring placeholder =
                m_recycleMode ? L"搜索回收站图标…"
                              : (effSbWDip < 240.0f ? L"搜索应用或拼音" : L"搜索应用（中英 / 拼音首字母）");
            const D2D1_RECT_F txtRc = D2D1::RectF(sbX + 33.0f * s, sbY, sbX + sbW - 28.0f * s, sbY + sbH);
            m_searchCaretRes = text_edit::DrawEditableText(
                ctx, m_gfx->DWriteFactory(), editFmt, txtRc, m_query, placeholder, m_searchEdit,
                m_searchFocused, m_caretBlinkOn, false, darkTheme, s, priTxtB.get(), dimB.get(), caretB.get());
        }
        if (!m_query.empty()) {
            const float cx = sbX + sbW - 15.0f * s;
            const float cy = sbY + sbH * 0.5f;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.2f * s, 7.2f * s), searchBorder.get());
            const float d = 2.8f * s;
            ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), priTxtB.get(), 1.3f * s);
            ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), priTxtB.get(), 1.3f * s);
        }

        // 七大分类胶囊切换条（带 macOS 原生内凹毛玻璃轨道槽）
        if (m_recycleMode) {
            const float catY = (m_windowed ? 62.0f : 76.0f) * s;
            const std::wstring rbBanner =
                L"♻️ 启动台图标回收站 · 共 " + std::to_wstring(CountExistingHiddenApps()) +
                L" 个已移除图标（左键勾选多选恢复，双击或右键单个图标立即恢复）";
            if (m_hintFmt) {
                ctx->DrawTextW(rbBanner.c_str(), static_cast<UINT32>(rbBanner.size()), m_hintFmt.get(),
                               D2D1::RectF(24.0f * s, catY, (m_widthDip - 24.0f) * s, catY + 26.0f * s),
                               greenB.get());
            }
        } else {
            for (size_t i = 0; i < m_catPills.size(); ++i) {
                const auto& cp = m_catPills[i];
                const bool active = (cp.id == m_activeCategory);
                const bool hov = (static_cast<int>(i) == m_hoverCatPill);
                const D2D1_RECT_F pr =
                    D2D1::RectF(cp.xDip * s, cp.yDip * s, (cp.xDip + cp.wDip) * s, (cp.yDip + cp.hDip) * s);
                if (active) LiquidGlass::DrawVibrantSelectionRow(ctx,pr,13.f*s,false,s);
                else if (hov) LiquidGlass::DrawGlassPill(ctx,pr,13.f*s,true,false,accentCol,darkTheme,s);
                if (m_hintFmt) {
                    ctx->DrawTextW(cp.label.c_str(), static_cast<UINT32>(cp.label.size()), m_hintFmt.get(), pr,
                                   active ? whiteB.get() : priTxtB.get());
                }
            }
        }

        if (!m_toastText.empty() && m_hintFmt) {
            const float ty = (m_windowed ? 91.0f : 106.0f) * s;
            ctx->DrawTextW(m_toastText.c_str(), static_cast<UINT32>(m_toastText.size()), m_hintFmt.get(),
                           D2D1::RectF(0.0f, ty, m_widthDip * s, ty + 18.0f * s), greenB.get());
        }

        // 左右两侧“<”“>”液态玻璃翻页按钮 + 底部页码指示与翻页胶囊条（支持首页/末页置灰与当前页胶囊高亮）
        const int pages = TotalPages();
        const auto pag = launchpad_logic::ComputePaginationLayout(m_widthDip, m_heightDip, m_windowed, m_page, pages);
        winrt::com_ptr<ID2D1SolidColorBrush> navDisabledB, navEnabledB;
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.38f) : D2D1::ColorF(0.15f, 0.20f, 0.30f, 0.26f),
            navDisabledB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f) : D2D1::ColorF(0.10f, 0.14f, 0.22f, 0.94f),
            navEnabledB.put());

        auto drawChevron = [&](float cxPx, float cyPx, float armPx, bool isLeft, ID2D1Brush* br, float strokePx) {
            const float dir = isLeft ? -1.0f : 1.0f;
            ctx->DrawLine(D2D1::Point2F(cxPx - dir * armPx * 0.45f, cyPx - armPx),
                          D2D1::Point2F(cxPx + dir * armPx * 0.55f, cyPx), br, strokePx);
            ctx->DrawLine(D2D1::Point2F(cxPx + dir * armPx * 0.55f, cyPx),
                          D2D1::Point2F(cxPx - dir * armPx * 0.45f, cyPx + armPx), br, strokePx);
        };

        // 仅有一页时不显示失效的翻页控件。
        if (pages>1) {
            const D2D1_RECT_F lRc = D2D1::RectF(pag.sidePrevX * s, pag.sidePrevY * s,
                                                (pag.sidePrevX + pag.sidePrevW) * s,
                                                (pag.sidePrevY + pag.sidePrevH) * s);
            const bool lHov =
                pag.canPrev && (m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::SidePrev));
            drawLaunchpadPill(lRc, 14.0f * s, lHov, false, accentCol);
            drawChevron((pag.sidePrevX + pag.sidePrevW * 0.5f) * s, (pag.sidePrevY + pag.sidePrevH * 0.5f) * s,
                        6.2f * s, true, pag.canPrev ? (lHov ? whiteB.get() : navEnabledB.get()) : navDisabledB.get(),
                        2.1f * s);

            const D2D1_RECT_F rRc = D2D1::RectF(pag.sideNextX * s, pag.sideNextY * s,
                                                (pag.sideNextX + pag.sideNextW) * s,
                                                (pag.sideNextY + pag.sideNextH) * s);
            const bool rHov =
                pag.canNext && (m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::SideNext));
            drawLaunchpadPill(rRc, 14.0f * s, rHov, false, accentCol);
            drawChevron((pag.sideNextX + pag.sideNextW * 0.5f) * s, (pag.sideNextY + pag.sideNextH * 0.5f) * s,
                        6.2f * s, false, pag.canNext ? (rHov ? whiteB.get() : navEnabledB.get()) : navDisabledB.get(),
                        2.1f * s);
        }

        // 2) 底部页码指示与翻页胶囊条（< + 页码点/当前页胶囊 + >）
        if (pages>1) {
            const D2D1_RECT_F barRc = D2D1::RectF(pag.barX * s, pag.barY * s,
                                                  (pag.barX + pag.barW) * s, (pag.barY + pag.barH) * s);
            const bool barHov = (m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::BottomPrev) ||
                                 m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::BottomNext) ||
                                 m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::PageDot));
            drawLaunchpadPill(barRc, 12.0f * s, barHov, false, accentCol);

            const bool bPrevHov =
                pag.canPrev && (m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::BottomPrev));
            const bool bNextHov =
                pag.canNext && (m_hoverPaginationKind == static_cast<int>(launchpad_logic::PaginationHitKind::BottomNext));
            drawChevron((pag.botPrevX + pag.botPrevW * 0.5f) * s, pag.dotCenterY * s, 4.2f * s, true,
                        pag.canPrev ? (bPrevHov ? whiteB.get() : navEnabledB.get()) : navDisabledB.get(), 1.8f * s);
            drawChevron((pag.botNextX + pag.botNextW * 0.5f) * s, pag.dotCenterY * s, 4.2f * s, false,
                        pag.canNext ? (bNextHov ? whiteB.get() : navEnabledB.get()) : navDisabledB.get(), 1.8f * s);

            for (int i = 0; i < pag.dotVisibleCount; ++i) {
                const int p = pag.dotFirstPage + i;
                const float cxPx = (pag.dotsStartX + (static_cast<float>(i) + 0.5f) * pag.dotSlotW) * s;
                const float cyPx = pag.dotCenterY * s;
                if (p == pag.currentPage) {
                    const float hw = 6.4f * s;
                    const float hh = 3.6f * s;
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cxPx - hw, cyPx - hh, cxPx + hw, cyPx + hh), hh, hh),
                        dotActiveB.get());
                } else {
                    const float r = 3.2f * s;
                    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cxPx, cyPx), r, r), dotB.get());
                }
            }

            if (m_hintFmt) {
                const std::wstring pageBadge =
                    std::to_wstring(pag.currentPage + 1) + L" / " + std::to_wstring(pag.totalPages);
                const D2D1_RECT_F badgeRc = D2D1::RectF((pag.barX + pag.barW + 8.0f) * s, pag.barY * s,
                                                        (pag.barX + pag.barW + 62.0f) * s, (pag.barY + pag.barH) * s);
                drawCrispText(pageBadge.c_str(), static_cast<UINT32>(pageBadge.size()), m_hintFmt.get(), badgeRc,
                              dimB.get());
            }
        }

        if (m_hintFmt) {
            std::wstring hint;
            if (m_recycleMode) {
                hint = L"选择后点“恢复”，或双击单个应用恢复";
            } else if (m_batchMode) {
                hint = L"选择要隐藏的应用，再点“移除”。可随时从启动台回收站恢复。";
            } else {
                hint = L"拖入应用或快捷方式即可添加　·　右键整理应用　·　Esc 返回";
            }
            drawCrispText(hint.c_str(), static_cast<UINT32>(hint.size()), m_hintFmt.get(),
                          D2D1::RectF(12.0f * s, (m_heightDip - (m_windowed ? 28.0f : 36.0f)) * s,
                                      (m_widthDip - 12.0f) * s, (m_heightDip - 8.0f) * s),
                          dimB.get());
        }
    });
}

void LaunchpadWindow::EnsureSharedSlotBrushes() {
    if (!m_host) return;
    const bool darkTheme = m_theme.dark;
    if (m_hoverPillBrush && m_sharedBrushesDark == darkTheme &&
        std::fabs(m_sharedBrushesDpi - m_dpiScale) < 0.01f) {
        return;
    }
    m_sharedBrushesDark = darkTheme;
    m_sharedBrushesDpi = m_dpiScale;
    const float s = m_dpiScale;
    const auto& c = m_host->GetCompositor();

    auto makeNineGridPill = [&](int side, float radiusPx, D2D1_COLOR_F fill, D2D1_COLOR_F stroke,
                                float strokeW) -> wuc::CompositionBrush {
        auto surf = m_host->CreateDrawingSurface(side, side);
        m_host->Draw(surf, side, side, [&](ID2D1DeviceContext* ctx) {
            ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
            const float pad = std::max(1.0f, strokeW * 0.5f);
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(pad, pad, side - pad, side - pad), radiusPx, radiusPx);
            if (fill.a > 0.001f) {
                winrt::com_ptr<ID2D1SolidColorBrush> fb;
                ctx->CreateSolidColorBrush(fill, fb.put());
                if (fb) ctx->FillRoundedRectangle(rr, fb.get());
            }
            if (stroke.a > 0.001f && strokeW > 0.1f) {
                winrt::com_ptr<ID2D1SolidColorBrush> sb;
                ctx->CreateSolidColorBrush(stroke, sb.put());
                if (sb) ctx->DrawRoundedRectangle(rr, sb.get(), strokeW);
            }
        });
        auto sb = c.CreateSurfaceBrush(surf);
        sb.Stretch(wuc::CompositionStretch::Fill);
        auto ng = c.CreateNineGridBrush();
        ng.Source(sb);
        const float inset = std::min(radiusPx + 2.0f, side * 0.45f);
        ng.SetInsets(inset);
        return ng;
    };

    const int pillSide = std::max(44, static_cast<int>(std::ceil(36.0f * s)));
    const float pillRad = 14.0f * s;
    m_hoverPillBrush = makeNineGridPill(
        pillSide, pillRad,
        darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.045f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f),
        D2D1::ColorF(0, 0, 0, 0), 0.0f);
    m_focusRingBrush = makeNineGridPill(
        pillSide, pillRad,
        D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.06f),
        D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.92f), 1.5f * s);
    m_selBatchBrush = makeNineGridPill(
        pillSide, pillRad,
        D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.17f),
        D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), 1.8f * s);
    m_selRecycleBrush = makeNineGridPill(
        pillSide, pillRad,
        D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.17f),
        D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), 1.8f * s);

    auto makeCircleBadge = [&](int dim, int kind) -> wuc::CompositionBrush {
        auto surf = m_host->CreateDrawingSurface(dim, dim);
        m_host->Draw(surf, dim, dim, [&](ID2D1DeviceContext* ctx) {
            ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
            const float cx = dim * 0.5f;
            const float cy = dim * 0.5f;
            const float r = dim * 0.42f;
            winrt::com_ptr<ID2D1SolidColorBrush> fillB, ringB, whiteB;
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f), whiteB.put());
            if (kind == 0) {
                ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f), fillB.put());
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), fillB.get());
            } else if (kind == 1) {
                ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), fillB.put());
                ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f), ringB.put());
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), fillB.get());
                ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), ringB.get(), 1.4f * s);
            } else {
                const D2D1_COLOR_F col = (kind == 3)
                                             ? D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f)
                                             : D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.96f);
                ctx->CreateSolidColorBrush(col, fillB.put());
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), fillB.get());
                ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), whiteB.get(), 1.2f * s);
                ctx->DrawLine(D2D1::Point2F(cx - 3.8f * s, cy + 0.2f * s),
                              D2D1::Point2F(cx - 0.8f * s, cy + 3.2f * s), whiteB.get(), 1.9f * s);
                ctx->DrawLine(D2D1::Point2F(cx - 0.8f * s, cy + 3.2f * s),
                              D2D1::Point2F(cx + 4.2f * s, cy - 2.8f * s), whiteB.get(), 1.9f * s);
            }
        });
        auto sb = c.CreateSurfaceBrush(surf);
        sb.Stretch(wuc::CompositionStretch::Fill);
        return sb;
    };

    const int dotDim = std::max(12, static_cast<int>(std::ceil(10.0f * s)));
    const int chkDim = std::max(24, static_cast<int>(std::ceil(22.0f * s)));
    m_pinDotBrush = makeCircleBadge(dotDim, 0);
    m_checkOffBrush = makeCircleBadge(chkDim, 1);
    m_checkBatchOnBrush = makeCircleBadge(chkDim, 2);
    m_checkRecycleOnBrush = makeCircleBadge(chkDim, 3);

    if (m_hoverPillVisual) m_hoverPillVisual.Brush(m_hoverPillBrush);
    if (m_focusRingVisual) m_focusRingVisual.Brush(m_focusRingBrush);
}

void LaunchpadWindow::EnsureAppIconSurface(AppEntry& app, int targetPx) {
    if (!m_host || app.icon.Empty()) return;
    const int dim = std::clamp(targetPx, 64, 160);
    if (app.gpuIconSurface && app.gpuIconBrush && app.gpuIconSurfacePx == dim &&
        app.gpuIconHadPlate == app.needsSquirclePlate) {
        return;
    }

    auto surf = m_host->CreateDrawingSurface(dim, dim);
    const bool needPlate = app.needsSquirclePlate;
    const IconBitmap& srcBmp = app.icon;
    m_host->Draw(surf, dim, dim, [&](ID2D1DeviceContext* ctx) {
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        const auto bmpProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::com_ptr<ID2D1Bitmap1> bmp;
        if (FAILED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(srcBmp.width),
                                                 static_cast<UINT32>(srcBmp.height)),
                                     srcBmp.bgra.data(), static_cast<UINT32>(srcBmp.width) * 4,
                                     bmpProps, bmp.put())) ||
            !bmp) {
            return;
        }
        const float sz = static_cast<float>(dim);
        if (needPlate) {
            winrt::com_ptr<ID2D1SolidColorBrush> plateBg, plateRim;
            ctx->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.95f), plateBg.put());
            ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.44f), plateRim.put());
            const float pPad = sz * 0.06f;
            const float pRad = sz * 0.225f;
            const D2D1_RECT_F pRc = D2D1::RectF(pPad, pPad, sz - pPad, sz - pPad);
            if (plateBg) ctx->FillRoundedRectangle(D2D1::RoundedRect(pRc, pRad, pRad), plateBg.get());
            if (plateRim) ctx->DrawRoundedRectangle(D2D1::RoundedRect(pRc, pRad, pRad), plateRim.get(), 1.2f);
            const float inner = sz * 0.74f;
            const float off = (sz - inner) * 0.5f;
            const D2D1_RECT_F dst{off, off, off + inner, off + inner};
            ctx->DrawBitmap(bmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            const D2D1_RECT_F dst{0.0f, 0.0f, sz, sz};
            ctx->DrawBitmap(bmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
    });
    auto brush = m_host->GetCompositor().CreateSurfaceBrush(surf);
    brush.Stretch(wuc::CompositionStretch::Fill);
    brush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
    app.gpuIconSurface = std::move(surf);
    app.gpuIconBrush = std::move(brush);
    app.gpuIconSurfacePx = dim;
    app.gpuIconHadPlate = needPlate;
}

void LaunchpadWindow::EnsureAppLabelSurface(AppEntry& app, int lw, int lh, bool darkTheme, float dpiScale) {
    if (!m_host || !m_labelFmt) return;
    // 拖拽缩放窗口期间优先复用已有标签表面，并将宽度按 8px 步进量化以杜绝每 2 DIP 重烤 4 遍 DirectWrite 文字
    const int quantW = std::max(16, ((lw + 7) / 8) * 8);
    if (app.labelSurface && app.labelBrush && app.bakedLabel==app.displayLabel && app.labelDark == darkTheme &&
        std::fabs(app.labelDpi - dpiScale) < 0.01f &&
        (m_resizing || (app.labelSurfW == quantW && app.labelSurfH == lh))) {
        return;
    }
    const int drawW = quantW;
    auto surf = m_host->CreateDrawingSurface(drawW, lh);
    const std::wstring& nameRef = app.displayLabel;
    m_host->Draw(surf, drawW, lh, [&](ID2D1DeviceContext* ctx) {
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        winrt::com_ptr<ID2D1SolidColorBrush> lblTxtB, shadowPrimaryB, shadowHaloB;
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f)
                      : D2D1::ColorF(0.08f, 0.11f, 0.16f, 0.98f),
            lblTxtB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.03f, 0.84f)
                      : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.78f),
            shadowPrimaryB.put());
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.0f, 0.0f, 0.03f, 0.44f)
                      : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f),
            shadowHaloB.put());
        const float wF = static_cast<float>(drawW);
        const float hF = static_cast<float>(lh);
        const D2D1_RECT_F shRc = D2D1::RectF(0.0f, 1.15f * dpiScale, wF, hF);
        const D2D1_RECT_F txtRc = D2D1::RectF(0.0f, 0.0f, wF, hF - 1.0f * dpiScale);
        if (darkTheme && shadowHaloB) {
            const float dx = 0.65f * dpiScale;
            const float dy = 0.65f * dpiScale;
            ctx->DrawTextW(nameRef.c_str(), static_cast<UINT32>(nameRef.size()), m_labelFmt.get(),
                           D2D1::RectF(-dx, dy, wF - dx, hF), shadowHaloB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            ctx->DrawTextW(nameRef.c_str(), static_cast<UINT32>(nameRef.size()), m_labelFmt.get(),
                           D2D1::RectF(dx, dy, wF + dx, hF), shadowHaloB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (shadowPrimaryB) {
            ctx->DrawTextW(nameRef.c_str(), static_cast<UINT32>(nameRef.size()), m_labelFmt.get(),
                           shRc, shadowPrimaryB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (lblTxtB) {
            ctx->DrawTextW(nameRef.c_str(), static_cast<UINT32>(nameRef.size()), m_labelFmt.get(),
                           txtRc, lblTxtB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    });
    auto brush = m_host->GetCompositor().CreateSurfaceBrush(surf);
    brush.Stretch(wuc::CompositionStretch::Fill);
    app.bakedLabel=app.displayLabel;
    app.labelSurface = std::move(surf);
    app.labelBrush = std::move(brush);
    app.labelSurfW = drawW;
    app.labelSurfH = lh;
    app.labelDark = darkTheme;
    app.labelDpi = dpiScale;
}

bool LaunchpadWindow::UploadVisibleIconsBudgeted(int maxCount) {
    if (!m_host || m_pageSlots.empty()) return false;
    DrainCompletedIcons();
    const int iconTexPx = EffectiveIconTexPx();
    int uploaded = 0;
    bool hasRemaining = false;

    for (auto& slot : m_pageSlots) {
        if (!slot.iconVisual || slot.appIndex >= m_allApps.size()) continue;
        auto& app = m_allApps[slot.appIndex];
        if (app.gpuIconBrush && app.gpuIconSurfacePx == iconTexPx &&
            app.gpuIconHadPlate == app.needsSquirclePlate) {
            if (!slot.iconVisual.IsVisible()) {
                slot.iconVisual.Brush(app.gpuIconBrush);
                slot.iconVisual.IsVisible(true);
            }
            continue;
        }
        if (app.iconReady && !app.icon.Empty()) {
            if (uploaded >= maxCount) {
                hasRemaining = true;
                continue;
            }
            EnsureAppIconSurface(app, iconTexPx);
            if (app.gpuIconBrush) {
                slot.iconVisual.Brush(app.gpuIconBrush);
                slot.iconVisual.IsVisible(true);
                ++uploaded;
            }
        }
    }
    return hasRemaining;
}

void LaunchpadWindow::SyncSlotVisualTree() {
    if (!m_host || !m_slotsLayer) return;
    DrainCompletedIcons();
    EnsureSharedSlotBrushes();

    const auto& c = m_host->GetCompositor();
    const float s = m_dpiScale;
    const bool darkTheme = m_theme.dark;
    const int iconTexPx = EffectiveIconTexPx();
    // 12s 回收后重开首帧同步上传当前可见页全部已就绪图标（消除 29 个图标空壳分 10 帧蹦出的闪烁）
    const int iconUploadBudget = std::max<int>(48, static_cast<int>(m_pageSlots.size()));
    int uploadedNow = 0;
    bool moreIconsPending = false;

    m_slotsLayer.Children().RemoveAll();

    for (auto& slot : m_pageSlots) {
        if (slot.appIndex >= m_allApps.size()) continue;
        auto& app = m_allApps[slot.appIndex];

        const int lw = std::max(16, static_cast<int>(std::ceil((slot.wDip - 8.0f) * s)));
        const int lh = std::max(14, static_cast<int>(std::ceil(20.0f * s)));

        slot.pinned = !m_recycleMode && m_callbacks.isPinned && m_callbacks.isPinned(app.target,app.args);
        slot.selectedInMode =
            m_recycleMode ? (m_recycleSelected.count(app.stateKey) > 0)
                          : (m_batchMode && m_batchSelected.count(app.stateKey) > 0);

        // 1. 选中底衬层
        if (!slot.selectVisual) slot.selectVisual = c.CreateSpriteVisual();
        slot.selectVisual.Brush(m_recycleMode ? m_selRecycleBrush : m_selBatchBrush);
        slot.selectVisual.IsVisible(slot.selectedInMode);
        m_slotsLayer.Children().InsertAtTop(slot.selectVisual);

        // 2. 独立 GPU 图标层（缓存直用；未缓存按帧预算在主 UI 线程烘焙，彻底消除首开掉帧与跨线程竞态）
        wuc::CompositionSurfaceBrush cachedIconBrush{nullptr};
        if (app.gpuIconBrush && app.gpuIconSurfacePx == iconTexPx &&
            app.gpuIconHadPlate == app.needsSquirclePlate) {
            cachedIconBrush = app.gpuIconBrush;
        } else if (app.iconReady && !app.icon.Empty()) {
            if (uploadedNow < iconUploadBudget) {
                EnsureAppIconSurface(app, iconTexPx);
                if (app.gpuIconBrush) {
                    cachedIconBrush = app.gpuIconBrush;
                    ++uploadedNow;
                }
            } else {
                moreIconsPending = true;
            }
        }
        if (!slot.iconVisual) slot.iconVisual = c.CreateSpriteVisual();
        slot.iconVisual.Brush(cachedIconBrush);
        slot.iconVisual.IsVisible(cachedIconBrush != nullptr);
        m_slotsLayer.Children().InsertAtTop(slot.iconVisual);

        // 3. 右上角已固定蓝点 / 勾选圆环角标
        if (!slot.badgeVisual) slot.badgeVisual = c.CreateSpriteVisual();
        if (m_batchMode || m_recycleMode) {
            slot.badgeVisual.Brush(slot.selectedInMode
                                       ? (m_recycleMode ? m_checkRecycleOnBrush : m_checkBatchOnBrush)
                                       : m_checkOffBrush);
            slot.badgeVisual.IsVisible(true);
            slot.hasVisibleBadge = true;
        } else if (slot.pinned) {
            slot.badgeVisual.Brush(m_pinDotBrush);
            slot.badgeVisual.IsVisible(true);
            slot.hasVisibleBadge = true;
        } else {
            slot.badgeVisual.IsVisible(false);
            slot.hasVisibleBadge = false;
        }
        slot.slotVisCacheInit = false;
        slot.cachedBaseIconPx = -1.0f;
        m_slotsLayer.Children().InsertAtTop(slot.badgeVisual);

        // 4. 独立 GPU 标签文字层（隐藏名称模式跳过绘制；拖拽缩放时复用已有表面，避免高频 DirectWrite 抖动）
        if (!m_hideAppNames) {
            EnsureAppLabelSurface(app, lw, lh, darkTheme, s);
        }
        wuc::CompositionSurfaceBrush cachedLabelBrush = app.labelBrush;
        if (!slot.labelVisual) slot.labelVisual = c.CreateSpriteVisual();
        slot.labelSurfW = lw;
        slot.labelSurfH = lh;
        slot.labelBrush = cachedLabelBrush;
        slot.labelVisual.Brush(cachedLabelBrush);
        slot.labelVisual.Size({static_cast<float>(lw), static_cast<float>(lh)});
        slot.labelVisual.IsVisible(!m_hideAppNames && cachedLabelBrush != nullptr);
        m_slotsLayer.Children().InsertAtTop(slot.labelVisual);
    }

    if (moreIconsPending) {
        m_pendingIconUploads = true;
    }
}

void LaunchpadWindow::ApplySlotVisualTransforms() {
    const float s = m_dpiScale;
    constexpr float kLabelGapDip = 6.0f;
    constexpr float kLabelHeightDip = 16.0f;
    constexpr float kTilePadYDip = 8.0f;

    bool hoverPlaced = false;
    bool focusPlaced = false;

    for (size_t i = 0; i < m_pageSlots.size(); ++i) {
        auto& slot = m_pageSlots[i];
        const float baseIconDip = slot.isFrequentPane ? 56.0f : (m_windowed ? 62.0f : 68.0f);
        const float baseContentHDip = m_hideAppNames ? baseIconDip : (baseIconDip + kLabelGapDip + kLabelHeightDip);
        const float baseTopMarginDip = std::max(8.0f, (slot.hDip - baseContentHDip) * 0.5f);

        const float magScale = mathx::Clamp(slot.magScale.value, 0.85f, 1.50f);
        const float baseIconPx = baseIconDip * s;
        const float iconSz = (baseIconDip * magScale) * s;
        const float cx = (slot.xDip + slot.wDip * 0.5f + slot.pushX.value) * s;
        const float extraGrowDip = baseIconDip * (magScale - 1.0f);
        const float iconY =
            (slot.yDip + baseTopMarginDip + slot.magLift.value + slot.pushY.value - extraGrowDip * 0.42f) * s;
        const float lblTop =
            std::max((slot.yDip + baseTopMarginDip + baseIconDip + kLabelGapDip + slot.pushY.value) * s,
                     iconY + iconSz + (kLabelGapDip - 1.0f) * s);
        const float lblBot = lblTop + kLabelHeightDip * s;

        const float tileHalfW =
            std::min((slot.wDip * 0.5f - 7.0f) * s, std::max(iconSz * 0.5f + 14.0f * s, 45.0f * s));
        const float padYPx = kTilePadYDip * s;
        const float tileX = cx - tileHalfW;
        const float tileY = iconY - padYPx;
        const float tileW = std::max(1.0f, tileHalfW * 2.0f);
        const float tileH = m_hideAppNames ? std::max(1.0f, iconSz + padYPx * 2.0f)
                                           : std::max(1.0f, (lblBot + padYPx) - tileY);

        if (slot.selectVisual) {
            if (!slot.slotVisCacheInit || slot.cachedSelectVis != slot.selectedInMode) {
                slot.selectVisual.IsVisible(slot.selectedInMode);
                slot.cachedSelectVis = slot.selectedInMode;
            }
            if (slot.selectedInMode) {
                slot.selectVisual.Offset({tileX, tileY, 0.0f});
                slot.selectVisual.Size({tileW, tileH});
            }
        }
        if (static_cast<int>(i) == m_focusCell && !slot.selectedInMode && m_focusRingVisual) {
            m_focusRingVisual.Offset({tileX, tileY, 0.0f});
            m_focusRingVisual.Size({tileW, tileH});
            if (!m_lastFocusRingVis) {
                m_focusRingVisual.IsVisible(true);
                m_lastFocusRingVis = true;
            }
            focusPlaced = true;
        } else if (static_cast<int>(i) == m_hoverCell && !slot.selectedInMode && m_hoverPillVisual) {
            m_hoverPillVisual.Offset({tileX, tileY, 0.0f});
            m_hoverPillVisual.Size({tileW, tileH});
            if (!m_lastHoverPillVis) {
                m_hoverPillVisual.IsVisible(true);
                m_lastHoverPillVis = true;
            }
            hoverPlaced = true;
        }

        if (slot.iconVisual) {
            // 纯 GPU Scale + Offset：Size 与 CenterPoint 仅在基线变化时写入一次，每帧省去 70+ 次 WinRT COM 调用！
            if (!slot.slotVisCacheInit || std::fabs(slot.cachedBaseIconPx - baseIconPx) > 0.2f) {
                slot.iconVisual.Size({baseIconPx, baseIconPx});
                slot.iconVisual.CenterPoint({baseIconPx * 0.5f, 0.0f, 0.0f});
                slot.cachedBaseIconPx = baseIconPx;
            }
            slot.iconVisual.Scale({magScale, magScale, 1.0f});
            slot.iconVisual.Offset({cx - baseIconPx * 0.5f, iconY, 0.0f});
        }
        if (slot.badgeVisual && slot.hasVisibleBadge) {
            const float bDim = (m_batchMode || m_recycleMode) ? (20.0f * s) : (8.4f * s);
            const float bcx = cx + iconSz * ((m_batchMode || m_recycleMode) ? 0.36f : 0.40f);
            const float bcy = iconY + iconSz * ((m_batchMode || m_recycleMode) ? 0.16f : 0.14f);
            slot.badgeVisual.Size({bDim, bDim});
            slot.badgeVisual.Offset({bcx - bDim * 0.5f, bcy - bDim * 0.5f, 0.0f});
        }
        if (slot.labelVisual) {
            const float leftPx = (slot.xDip + 4.0f + slot.pushX.value) * s;
            slot.labelVisual.Offset({leftPx, lblTop, 0.0f});
        }
        slot.slotVisCacheInit = true;
    }

    if (m_hoverPillVisual && !hoverPlaced && m_lastHoverPillVis) {
        m_hoverPillVisual.IsVisible(false);
        m_lastHoverPillVis = false;
    }
    if (m_focusRingVisual && !focusPlaced && m_lastFocusRingVis) {
        m_focusRingVisual.IsVisible(false);
        m_lastFocusRingVis = false;
    }
}

void LaunchpadWindow::RedrawGridOnly() {
    if (!m_host || !m_gridSurface || m_gridSurfW <= 0 || m_gridSurfH <= 0) return;

    const float s = m_dpiScale;
    const bool darkTheme = m_theme.dark;

    // 静态网格底板层：仅在翻页、换分类、双栏切换、搜索变更时重绘双栏子舱与空态提示（悬停期间零调用！）
    m_host->Draw(m_gridSurface, m_gridSurfW, m_gridSurfH, [&](ID2D1DeviceContext* ctx) {
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> secHdrB;
        ctx->CreateSolidColorBrush(
            darkTheme ? D2D1::ColorF(0.94f, 0.97f, 1.0f, 0.92f)
                      : D2D1::ColorF(0.14f, 0.18f, 0.26f, 0.88f),
            secHdrB.put());

        if (m_dualPane && !m_recycleMode && m_leftPaneRectW > 10.0f) {
            const D2D1_RECT_F lpRc = D2D1::RectF(
                m_leftPaneRectX * s, m_leftPaneRectY * s,
                (m_leftPaneRectX + m_leftPaneRectW) * s,
                (m_leftPaneRectY + m_leftPaneRectH) * s);
            const float divider = std::round(lpRc.right + 5.0f * s) + 0.5f;
            LiquidGlass::lens::Fill(ctx, D2D1::RectF(divider - 0.5f, lpRc.top, divider + 0.5f, lpRc.bottom), 0,
                darkTheme ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0.04f, 0.11f, 0.21f, 0.12f));
            if (m_secTitleFmt && secHdrB) {
                const wchar_t* fHdr = L"🔥 常用应用";
                ctx->DrawTextW(fHdr, static_cast<UINT32>(wcslen(fHdr)), m_secTitleFmt.get(),
                               D2D1::RectF((m_leftPaneRectX + 14.0f) * s, (m_leftPaneRectY + 6.0f) * s,
                                           (m_leftPaneRectX + m_leftPaneRectW - 10.0f) * s,
                                           (m_leftPaneRectY + 28.0f) * s),
                               secHdrB.get());
                const std::wstring allHdr =
                    L"全部应用 (" + std::to_wstring(m_filtered.size()) + L")";
                const float rx = (m_leftPaneRectX + m_leftPaneRectW + (m_windowed ? 24.0f : 36.0f)) * s;
                ctx->DrawTextW(allHdr.c_str(), static_cast<UINT32>(allHdr.size()), m_secTitleFmt.get(),
                               D2D1::RectF(rx, (m_leftPaneRectY + 6.0f) * s, (m_widthDip - 24.0f) * s,
                                           (m_leftPaneRectY + 28.0f) * s),
                               secHdrB.get());
            }
        }

        if (m_filtered.empty() && m_hintFmt && secHdrB) {
            std::wstring emptyTxt;
            if (m_recycleMode) {
                emptyTxt = m_query.empty() ? L"♻️ 启动台回收站为空（移除的图标将显示在此处，支持多选或单选恢复）"
                                           : (L"回收站中未找到匹配「" + m_query + L"」的图标");
            } else {
                emptyTxt = m_query.empty() ? L"这个分类里还没有应用。右键其他应用即可更改分类。"
                                           : (L"未找到匹配「" + m_query + L"」的应用");
            }
            ctx->DrawTextW(emptyTxt.c_str(), static_cast<UINT32>(emptyTxt.size()), m_hintFmt.get(),
                           D2D1::RectF(0.0f, m_heightDip * 0.48f * s, m_widthDip * s,
                                       (m_heightDip * 0.48f + 32.0f) * s),
                           secHdrB.get());
        }
    });

    SyncSlotVisualTree();
    ApplySlotVisualTransforms();
}

std::wstring LaunchpadWindow::ActionAt(float x, float y) const {
    if (IsPointInGlassStyleButton(x,y)) return L"appearance";
    const auto traffic=HitTestTrafficLight(x,y);
    if (traffic>=0) return L"light:"+std::to_wstring(traffic);
    const auto layout=launchpad_logic::ComputePaginationLayout(m_widthDip,m_heightDip,m_windowed,m_page,TotalPages());
    const auto page=launchpad_logic::HitTestPagination(layout,x,y);
    if (page.kind!=launchpad_logic::PaginationHitKind::None)
        return L"page:"+std::to_wstring(static_cast<int>(page.kind))+L":"+std::to_wstring(page.targetPage);
    const int pill=HitTestTopPill(x,y);
    if (pill>=0 && static_cast<size_t>(pill)<m_topPills.size()) return L"tool:"+std::to_wstring(m_topPills[pill].id);
    if (IsPointInModeButton(x,y)) return L"mode";
    if (IsPointInDualPaneButton(x,y)) return L"pane";
    const int category=HitTestCategoryPill(x,y);
    if (category>=0 && static_cast<size_t>(category)<m_catPills.size()) return L"category:"+m_catPills[category].id;
    bool clear=false;
    if (IsPointInSearchBox(x,y,clear)) return clear ? L"clear:"+m_query : L"search";
    const int cell=HitTestCell(x,y);
    if (cell>=0 && static_cast<size_t>(cell)<m_pageSlots.size()) {
        const auto index=m_pageSlots[cell].appIndex;
        if (index<m_allApps.size()) {
            const auto& app=m_allApps[index];
            return (m_batchMode ? L"select:" : m_recycleMode ? L"restore:" : L"launch:")+
                app.target+L'\0'+app.args;
        }
    }
    return L"background";
}

int LaunchpadWindow::HitTestCell(float dipX, float dipY) const {
    for (size_t i = 0; i < m_pageSlots.size(); ++i) {
        const auto& c = m_pageSlots[i];
        if (dipX >= c.xDip + 4.0f && dipX <= c.xDip + c.wDip - 4.0f && dipY >= c.yDip + 2.0f &&
            dipY <= c.yDip + c.hDip - 2.0f) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int LaunchpadWindow::HitTestCategoryPill(float dipX, float dipY) const {
    if (m_recycleMode) return -1;
    for (size_t i = 0; i < m_catPills.size(); ++i) {
        const auto& p = m_catPills[i];
        if (dipX >= p.xDip && dipX <= p.xDip + p.wDip && dipY >= p.yDip && dipY <= p.yDip + p.hDip) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int LaunchpadWindow::HitTestTopPill(float dipX, float dipY) const {
    for (size_t i = 0; i < m_topPills.size(); ++i) {
        const auto& tp = m_topPills[i];
        if (dipX >= tp.xDip && dipX <= tp.xDip + tp.wDip && dipY >= tp.yDip && dipY <= tp.yDip + tp.hDip) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool LaunchpadWindow::IsPointInSearchBox(float dipX, float dipY, bool& outHitClear) const {
    outHitClear = false;
    const float sbTopDip = m_windowed ? 18.0f : 31.0f;
    const float sbWDip = EffectiveSearchBoxWidthDip();
    const float sbX = (m_widthDip - sbWDip) * 0.5f;
    if (dipX >= sbX && dipX <= sbX + sbWDip && dipY >= sbTopDip &&
        dipY <= sbTopDip + kSearchBoxHDip) {
        if (!m_query.empty() && dipX >= sbX + sbWDip - 28.0f) {
            outHitClear = true;
        }
        return true;
    }
    return false;
}

bool LaunchpadWindow::IsPointInModeButton(float dipX, float dipY) const {
    const float mbW = 74.0f;
    const float mbH = 29.0f;
    const float mbX = m_widthDip - 18.0f - mbW;
    const float mbY = m_windowed ? 19.0f : 32.0f;
    return dipX >= mbX && dipX <= mbX + mbW && dipY >= mbY && dipY <= mbY + mbH;
}

bool LaunchpadWindow::IsPointInDualPaneButton(float dipX, float dipY) const {
    const float mbW = 74.0f;
    const float mbX = m_widthDip - 18.0f - mbW;
    const float dpW = 74.0f;
    const float dpH = 29.0f;
    const float dpX = mbX - 6.0f - dpW;
    const float dpY = m_windowed ? 19.0f : 32.0f;
    return dipX >= dpX && dipX <= dpX + dpW && dipY >= dpY && dipY <= dpY + dpH;
}

bool LaunchpadWindow::IsPointInGlassStyleButton(float dipX, float dipY) const {
    const float mbW = 74.0f;
    const float mbX = m_widthDip - 18.0f - mbW;
    const float dpW = 74.0f;
    const float dpX = mbX - 6.0f - dpW;
    const float gsW = 76.0f;
    const float gsH = 29.0f;
    const float gsX = dpX - 6.0f - gsW;
    const float gsY = m_windowed ? 19.0f : 32.0f;
    return dipX >= gsX && dipX <= gsX + gsW && dipY >= gsY && dipY <= gsY + gsH;
}

int LaunchpadWindow::HitTestTrafficLight(float dipX, float dipY) const {
    if (!m_windowed) return -1;
    if (dipY < 21.0f || dipY > 46.0f) return -1;
    for (int i = 0; i < 3; ++i) {
        const float cx = 22.0f + i * 18.0f;
        const float dx = dipX - cx;
        const float dy = dipY - 33.5f;
        if (dx * dx + dy * dy <= 8.5f * 8.5f) return i;
    }
    return -1;
}

bool LaunchpadWindow::IsPointInCloseButton(float dipX, float dipY) const {
    if (!m_windowed) return false;
    return dipX >= 12.0f && dipX <= 68.0f && dipY >= 20.0f && dipY <= 46.0f;
}

void LaunchpadWindow::FlipToPage(int targetPage) {
    if (!m_visible) return;
    const int pages = TotalPages();
    const int next = std::clamp(targetPage, 0, std::max(0, pages - 1));
    if (next == m_page) return;

    const bool forward = (next > m_page);
    m_page = next;
    m_hoverCell = -1;
    m_pressedAction.clear();
    m_rightAction.clear();
    m_pressedCell = -1;
    m_rightPressedCell = -2;
    m_focusCell = -1;
    m_glassMenuOpen = false;
    const float amp = (m_dualPane && !m_recycleMode) ? 42.0f : 84.0f;
    m_pageOffsetDip.Snap(forward ? amp : -amp);
    m_pageOffsetDip.target = 0.0f;
    m_animating = true;
    RebuildPageSlots();
    Redraw();
    ApplyVisualTransforms();
    if (m_callbacks.onWakeAnimation) {
        m_callbacks.onWakeAnimation();
    } else if (m_hwnd) {
        SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);
    }
}

void LaunchpadWindow::ShowGlassStyleMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    std::vector<ContextMenuItem> menu = {
        {101, L"✦ iOS 26 清透液态玻璃框（默认推荐）", true, m_glassStyle == L"ios26_clear", false, false},
        {102, L"💎 全透无雾水晶框（0% 雾度纯透边缘折射）", true, m_glassStyle == L"zero_pure", false, false},
        {103, L"🌈 极光流彩棱镜液态框", true, m_glassStyle == L"aurora_prism", false, false},
        {104, L"❄️ 柔雾丝滑磨砂玻璃", true, m_glassStyle == L"frosted_silk", false, false},
        {105, L"🎨 跟随程序坞 (Dock) 材质主题", true, m_glassStyle == L"sync_dock", false, false},
        ContextMenuItem::Separator(),
        {111, L"透明度：0% 全透明无底色", true, m_glassOpacity < 0.02f, false, false},
        {112, L"透明度：6% 清透液态（推荐）", true, m_glassOpacity >= 0.02f && m_glassOpacity <= 0.10f, false, false},
        {113, L"透明度：16% 润泽微透", true, m_glassOpacity > 0.10f && m_glassOpacity <= 0.22f, false, false},
        {114, L"透明度：32% 柔雾磨砂", true, m_glassOpacity > 0.22f, false, false},
        ContextMenuItem::Separator(),
        {121, L"光学折射：0px 纯透无模糊（直视壁纸）", true, m_blurRadius < 2.0f, false, false},
        {122, L"光学折射：10px 轻柔边缘透镜", true, m_blurRadius >= 2.0f && m_blurRadius <= 12.0f, false, false},
        {123, L"光学折射：16px 标准液态折射（推荐）", true, m_blurRadius > 12.0f && m_blurRadius <= 22.0f, false, false},
        {124, L"光学折射：30px 深度高斯散射", true, m_blurRadius > 22.0f, false, false},
        ContextMenuItem::Separator(),
        {131, L"重置启动台悬浮框为默认标准尺寸 (1080×684)", m_windowed, false, false, false},
    };

    m_suppressDeactivateHide = true;
    m_glassMenuOpen = true;
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this](int id) {
        m_suppressDeactivateHide = false;
        m_glassMenuOpen = false;
        if (id == 101) {
            m_glassStyle = L"ios26_clear"; m_blurRadius = 24.0f;
            m_toastText = L"✦ 已切换外观：iOS 26 清透液态玻璃框（保留当前自定义透明度）";
        } else if (id == 102) {
            m_glassStyle = L"zero_pure"; m_blurRadius = 6.0f;
            m_toastText = L"💎 已切换外观：全透无雾水晶框";
        } else if (id == 103) {
            m_glassStyle = L"aurora_prism"; m_blurRadius = 24.0f;
            m_toastText = L"🌈 已切换外观：极光流彩棱镜液态框";
        } else if (id == 104) {
            m_glassStyle = L"frosted_silk"; m_blurRadius = 28.0f;
            m_toastText = L"❄️ 已切换外观：柔雾丝滑磨砂玻璃";
        } else if (id == 105) {
            m_glassStyle = L"sync_dock";
            m_glassOpacity = m_dockGlassOpacity;
            m_blurRadius = 28.0f;
            m_toastText = L"🎨 已同步程序坞 (Dock) 毛玻璃透明度与光学外观";
        } else if (id == 111) {
            m_glassOpacity = 0.0f;
            m_toastText = L"✦ 已应用启动台透明度：0% 全透明无底色";
        } else if (id == 112) {
            m_glassOpacity = 0.06f;
            m_toastText = L"✦ 已应用启动台透明度：6% 清透液态";
        } else if (id == 113) {
            m_glassOpacity = 0.16f;
            m_toastText = L"✦ 已应用启动台透明度：16% 润泽微透";
        } else if (id == 114) {
            m_glassOpacity = 0.32f;
            m_toastText = L"✦ 已应用启动台透明度：32% 柔雾磨砂";
        } else if (id == 121) {
            m_blurRadius = 0.0f;
            m_toastText = L"✦ 已应用光学折射：0px 纯透无模糊";
        } else if (id == 122) {
            m_blurRadius = 10.0f;
            m_toastText = L"✦ 已应用光学折射：10px 轻柔边缘透镜";
        } else if (id == 123) {
            m_blurRadius = 16.0f;
            m_toastText = L"✦ 已应用光学折射：16px 标准液态折射";
        } else if (id == 124) {
            m_blurRadius = 30.0f;
            m_toastText = L"✦ 已应用光学折射：30px 深度高斯散射";
        } else if (id == 131) {
            m_customWidthDip = 1080.0f;
            m_customHeightDip = 684.0f;
            m_hasCustomPos = false;
            m_toastText = L"✦ 已重置启动台悬浮框为默认尺寸 (1080×684)";
        } else {
            if (m_visible) Redraw();
            return;
        }

        if (m_callbacks.onGlassAppearanceChanged) {
            m_callbacks.onGlassAppearanceChanged(m_glassStyle, m_glassOpacity, m_blurRadius,
                                                 m_customWidthDip, m_customHeightDip);
        }
        if (m_visible && m_hwnd) {
            const RECT rc = PrepareWindowModeSurface();
            RebuildFiltered();
            RebuildPageSlots();
            Redraw();
            ApplyVisualTransforms();
            CommitWindowGeometry(rc, false);
            SetForegroundWindow(m_hwnd);
            SetFocus(m_hwnd);
        }
    }, ContextMenuSource::Launchpad);
}

void LaunchpadWindow::ShowBlankContextMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    const size_t recCount = CountExistingHiddenApps();
    std::vector<ContextMenuItem> menu = {
        {9, L"＋ 添加应用 / 绿色软件到启动台…", true, false, false, false},
        ContextMenuItem::Separator(),
        {10, L"✦ 自定义 iOS 26 液态玻璃外观与透明度…", true, false, false, false},
        ContextMenuItem::Separator(),
        {20, m_batchMode ? L"✓ 退出批量移除图标模式" : L"✂️ 开启批量移除图标模式（多选移入回收站）", true,
         m_batchMode, false, false},
        {21, m_recycleMode ? L"← 返回启动台全部应用" : (L"♻️ 打开图标回收站 (" + std::to_wstring(recCount) + L" 个可单选/多选恢复)"),
         true, m_recycleMode, false, false},
        ContextMenuItem::Separator(),
        {1, m_dualPane ? L"关闭双栏布局（仅展示全部应用）" : L"开启双栏布局（左侧常用 + 右侧全部）", true,
         m_dualPane, false, false},
        {4, m_hideAppNames ? L"✓ 隐藏应用名称（当前仅显示图标）" : L"隐藏应用名称（仅显示纯净图标）", true,
         m_hideAppNames, false, false},
        {2, m_windowed ? L"切换为全屏启动台" : L"切换为透明液态玻璃悬浮启动台框", true, false, false, false},
    };
    if (recCount > 0) {
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({3, L"一键恢复回收站内全部图标 (" + std::to_wstring(recCount) + L" 个)",
                        true, false, false, false});
    }

    m_suppressDeactivateHide = true;
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this, screenX, screenY](int id) {
        m_suppressDeactivateHide = false;
        if (id == 9) {
            PromptAndAddCustomApps();
        } else if (id == 10) {
            ShowGlassStyleMenu(screenX, screenY);
        } else if (id == 20) {
            m_recycleMode = false;
            m_batchMode = !m_batchMode;
            m_batchSelected.clear();
            m_toastText.clear();
            RebuildFiltered();
            RebuildPageSlots();
            if (m_visible) Redraw();
        } else if (id == 21) {
            m_batchMode = false;
            m_recycleMode = !m_recycleMode;
            m_recycleSelected.clear();
            m_query.clear();
            m_searchEdit.ResetToEnd(0);
            m_page = 0;
            m_toastText.clear();
            RebuildFiltered();
            RebuildPageSlots();
            if (m_visible) Redraw();
        } else if (id == 1) {
            const bool next = !m_dualPane;
            SetDualPaneMode(next);
            if (m_callbacks.onDualPaneChanged) m_callbacks.onDualPaneChanged(next);
        } else if (id == 4) {
            const bool next = !m_hideAppNames;
            SetHideAppNames(next);
            if (m_callbacks.onHideAppNamesChanged) m_callbacks.onHideAppNamesChanged(next);
        } else if (id == 2) {
            const bool next = !m_windowed;
            SetWindowedMode(next);
            if (m_callbacks.onWindowedModeChanged) m_callbacks.onWindowedModeChanged(next);
        } else if (id == 3) {
            m_hiddenTargets.clear();
            m_recycleSelected.clear();
            if (m_recycleMode) {
                m_recycleMode = false;
                m_query.clear();
                m_searchEdit.ResetToEnd(0);
                m_page = 0;
            }
            if (m_callbacks.onRestoreHiddenApps) m_callbacks.onRestoreHiddenApps();
            m_toastText = L"已恢复回收站中全部图标到启动台";
            RebuildFiltered();
            RebuildPageSlots();
            if (m_visible) {
                SetForegroundWindow(m_hwnd);
                SetFocus(m_hwnd);
                Redraw();
            }
        }
    }, ContextMenuSource::Launchpad);
}

void LaunchpadWindow::ShowAppContextMenu(size_t appIdx, int screenX, int screenY) {
    if (!m_contextMenu) return;

    if (appIdx >= m_allApps.size()) return;
    const std::wstring name = m_allApps[appIdx].name;
    const std::wstring displayLabel=m_allApps[appIdx].displayLabel;
    const std::wstring target = m_allApps[appIdx].target;
    const std::wstring targetLower = m_allApps[appIdx].stateKey;
    const std::wstring args = m_allApps[appIdx].args;
    const std::wstring curCat = EffectiveCategoryFor(m_allApps[appIdx]);

    if (m_recycleMode) {
        std::vector<ContextMenuItem> rMenu = {
            {30, L"♻️ 立即恢复「" + name + L"」到启动台", true, false, false, false},
        };
        if (!m_recycleSelected.empty()) {
            rMenu.push_back({31, L"♻️ 恢复已多选勾选的 " + std::to_wstring(m_recycleSelected.size()) + L" 个图标",
                             true, false, false, false});
        }
        rMenu.push_back(ContextMenuItem::Separator());
        rMenu.push_back({1, L"打开“" + displayLabel + L"”", true, false, false, false});
        rMenu.push_back({2, L"打开文件所在位置", true, false, false, false});

        m_suppressDeactivateHide = true;
        m_contextMenu->Show(screenX, screenY, rMenu, m_theme, m_dpiScale,
                            [this, name, target, targetLower, args](int id) {
                                m_suppressDeactivateHide = false;
                                if (id == 30) {
                                    m_hiddenTargets.erase(targetLower);
                                    m_recycleSelected.erase(targetLower);
                                    PersistHiddenTargets();
                                    m_toastText = L"已从回收站恢复「" + name + L"」";
                                    if (CountExistingHiddenApps() == 0) {
                                        m_recycleMode = false;
                                        m_query.clear();
                                        m_searchEdit.ResetToEnd(0);
                                        m_page = 0;
                                    }
                                    RebuildFiltered();
                                    RebuildPageSlots();
                                    if (m_visible) Redraw();
                                } else if (id == 31 && !m_recycleSelected.empty()) {
                                    std::vector<std::wstring> vec(m_recycleSelected.begin(), m_recycleSelected.end());
                                    const size_t cnt = launchpad_logic::BatchRestoreHiddenTargets(m_hiddenTargets, vec);
                                    m_recycleSelected.clear();
                                    PersistHiddenTargets();
                                    m_toastText = L"已从回收站批量恢复 " + std::to_wstring(cnt) + L" 个图标";
                                    if (CountExistingHiddenApps() == 0) {
                                        m_recycleMode = false;
                                        m_query.clear();
                                        m_searchEdit.ResetToEnd(0);
                                        m_page = 0;
                                    }
                                    RebuildFiltered();
                                    RebuildPageSlots();
                                    if (m_visible) Redraw();
                                } else if (id == 1) {
                                    LaunchEntry(target, args, targetLower);
                                } else if (id == 2) {
                                    Hide();
                                    Launcher::OpenFileLocation(target);
                                }
                            }, ContextMenuSource::Launchpad);
        return;
    }

    const bool pinned = m_callbacks.isPinned && m_callbacks.isPinned(target,args);
    std::vector<ContextMenuItem> menu = {
        {1, L"打开“" + displayLabel + L"”", true, false, false, false},
        {2, L"打开文件所在位置", true, false, false, false},
        {3, pinned ? L"从程序坞取消固定" : L"固定到程序坞", true, pinned, false, false},
        ContextMenuItem::Separator(),
    };
    for (size_t c = 1; c < std::size(kCategories); ++c) {
        menu.push_back({10 + static_cast<int>(c), std::wstring(L"归类到：") + kCategories[c].label, true,
                        curCat == kCategories[c].id, false, false});
    }
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({6, L"选择多个应用…", true, false, false, false});
    menu.push_back({5, L"移到启动台回收站", true, false, false, false});
    if (IsCustomAppTarget(targetLower)) {
        menu.push_back({7, L"从自定义列表移除", true, false, true, false});
    }
    menu.push_back({4, L"卸载「" + name + L"」…", true, false, true, false});

    m_suppressDeactivateHide = true;
    m_contextMenu->Show(
        screenX, screenY, menu, m_theme, m_dpiScale,
        [this, name, target, targetLower, args](int id) {
            m_suppressDeactivateHide = false;
            if (id == 1) {
                LaunchEntry(target, args, targetLower);
            } else if (id == 2) {
                Hide();
                Launcher::OpenFileLocation(target);
            } else if (id == 3 && m_callbacks.onTogglePin) {
                const bool nowPin = m_callbacks.onTogglePin({name, target, args, L""});
                m_toastText = nowPin ? (L"已固定「" + name + L"」到程序坞")
                                     : (L"已从程序坞取消固定「" + name + L"」");
                if (m_visible) {
                    SetForegroundWindow(m_hwnd);
                    SetFocus(m_hwnd);
                    Redraw();
                }
            } else if (id >= 11 && id < 10 + static_cast<int>(std::size(kCategories))) {
                const auto& cat = kCategories[id - 10];
                m_customCategories[targetLower] = cat.id;
                if (m_callbacks.onSetAppCategory) m_callbacks.onSetAppCategory(targetLower, cat.id);
                m_toastText = L"已将「" + name + L"」归入 " + cat.label;
                RebuildFiltered();
                RebuildPageSlots();
                if (m_visible) {
                    SetForegroundWindow(m_hwnd);
                    SetFocus(m_hwnd);
                    Redraw();
                }
            } else if (id == 6) {
                m_recycleMode = false;
                m_batchMode = true;
                m_batchSelected.insert(targetLower);
                m_toastText = L"已选中，可继续选择其他应用";
                RebuildTopActionPills();
                if (m_visible) Redraw();
            } else if (id == 5) {
                m_hiddenTargets.insert(targetLower);
                if (m_callbacks.onHideApp) m_callbacks.onHideApp(targetLower);
                m_toastText = L"已隐藏“" + name + L"”，可在回收站恢复";
                RebuildFiltered();
                RebuildPageSlots();
                if (m_visible) {
                    SetForegroundWindow(m_hwnd);
                    SetFocus(m_hwnd);
                    Redraw();
                }
            } else if (id == 7) {
                RemoveCustomAppByTarget(targetLower);
                m_toastText = L"已从启动台移除自定义应用「" + name + L"」";
                RebuildFiltered();
                RebuildPageSlots();
                if (m_visible) {
                    SetForegroundWindow(m_hwnd);
                    SetFocus(m_hwnd);
                    Redraw();
                }
            } else if (id == 4) {
                Hide();
                Launcher::UninstallApp(name, target, nullptr);
            }
        }, ContextMenuSource::Launchpad);
}

LRESULT CALLBACK LaunchpadWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    LaunchpadWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<LaunchpadWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<LaunchpadWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT LaunchpadWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgAppsScanned) {
        ApplyPendingScannedApps();
        if (m_visible && !m_transitioningMode) {
            RedrawGridOnly();
            RedrawChromeOnly();
            if (m_pendingIconUploads && m_callbacks.onWakeAnimation) {
                m_callbacks.onWakeAnimation();
            }
        }
        return 0;
    }
    if (msg == kMsgIconsUpdated) {
        DrainCompletedIcons();
        if (m_visible && !m_transitioningMode) {
            // 仅增量按预算绑定新就绪图标至既有 SpriteVisual，绝不整页重建视觉树与 35 张文字 Surface！
            const bool more = UploadVisibleIconsBudgeted(m_animating ? 3 : 8);
            if (more) {
                m_pendingIconUploads = true;
                if (m_callbacks.onWakeAnimation) m_callbacks.onWakeAnimation();
                else SetTimer(m_hwnd, kTimerLpAnimFallback, 16, nullptr);
            }
        }
        StartBackgroundIconLoader();
        return 0;
    }

    switch (msg) {
        case WM_CANCELMODE:
        case WM_CAPTURECHANGED: {
            m_pressedAction.clear();
            m_rightAction.clear();
            m_pressedCell=m_rightPressedCell=-1;
            const bool wasResizing = m_resizing;
            m_resizing = false;
            m_resizeEdge = desktop_box_logic::BoxResizeEdge::None;
            m_selectingSearch = false;
            if (wasResizing && m_callbacks.onGlassAppearanceChanged) {
                m_callbacks.onGlassAppearanceChanged(m_glassStyle, m_glassOpacity, m_blurRadius,
                                                     m_customWidthDip, m_customHeightDip);
            }
            return 0;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            if (hDrop) {
                const UINT cnt = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                std::vector<std::wstring> dropped;
                dropped.reserve(cnt);
                wchar_t pathBuf[MAX_PATH * 2]{};
                for (UINT i = 0; i < cnt; ++i) {
                    if (DragQueryFileW(hDrop, i, pathBuf, ARRAYSIZE(pathBuf)) > 0) {
                        dropped.emplace_back(pathBuf);
                    }
                }
                DragFinish(hDrop);
                AddCustomAppPaths(dropped);
            }
            return 0;
        }

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && !m_suppressDeactivateHide && !m_fileDialogOpen &&
                !m_transitioningMode) {
                Hide();
            }
            return 0;

        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0) == SC_MINIMIZE) {
                Hide();
                return 0;
            }
            break;

        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED && m_visible) {
                Hide();
                return 0;
            }
            return 0;

        case WM_SETFOCUS:
            if (m_visible && !m_suppressFocusRedraw) {
                m_caretBlinkOn = true;
                SetTimer(hwnd, kTimerLpCaret, 520, nullptr);
                RedrawChromeOnly();
            }
            return 0;

        case WM_SETTINGCHANGE:
            if (wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DISPLAYCHANGE:
            if (m_visible) {
                m_monitor=MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
                const RECT rc=PrepareWindowModeSurface();
                RebuildPageSlots();
                Redraw();
                ApplyVisualTransforms();
                CommitWindowGeometry(rc,false);
            }
            return 0;
        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wParam);
            const float nextScale = std::max(1.0f, static_cast<float>(newDpi > 0 ? newDpi : 96) / 96.0f);
            if (std::fabs(nextScale - m_dpiScale) > 0.01f) {
                m_dpiScale = nextScale;
                m_monitor = lParam ? MonitorFromRect(reinterpret_cast<const RECT*>(lParam),MONITOR_DEFAULTTONEAREST)
                                   : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                if (m_visible && m_windowed && m_hasCustomPos) {
                    if (const auto* suggested = reinterpret_cast<const RECT*>(lParam)) {
                        m_winLeftPx = suggested->left;
                        m_winTopPx = suggested->top;
                        m_customPosMonitor = m_monitor;
                    }
                }
                const int wantPx = mathx::Clamp(static_cast<int>(std::lround(76.0f * m_dpiScale)), 96, 144);
                for (auto& a : m_allApps) {
                    if (a.iconReady && !a.icon.Empty() && std::max(a.icon.width, a.icon.height) + 8 < wantPx) {
                        a.iconReady = false;
                        a.gpuBitmap = nullptr;
                        a.gpuIconBrush = nullptr;
                        a.gpuIconSurface = nullptr;
                        a.gpuIconSurfacePx = 0;
                    }
                }
                if (m_visible) {
                    const RECT rc = PrepareWindowModeSurface();
                    RebuildPageSlots();
                    Redraw();
                    ApplyVisualTransforms();
                    CommitWindowGeometry(rc, false);
                }
            }
            return 0;
        }

        case WM_KILLFOCUS:
            KillTimer(hwnd, kTimerLpCaret);
            if (GetCapture() == hwnd) ReleaseCapture();
            m_selectingSearch = false;
            m_pressedCell = -1;
            m_rightPressedCell = -2;
            if (m_visible && !m_suppressDeactivateHide) {
                m_searchEdit.imeComp.clear();
                m_caretBlinkOn = false;
                RedrawChromeOnly();
            }
            return 0;

        case WM_TIMER:
            if (wParam == kTimerLpIdleTrim) {
                KillTimer(hwnd, kTimerLpIdleTrim);
                if (!m_visible) {
                    // Win10 仅跳过卸载 HostBackdrop Surface（避开 WCA 死锁），照常回收全部图标/标签/网格 DXGI 表面根治显存终身泄漏
                    static const bool isWin11 = []() {
                        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
                        RTL_OSVERSIONINFOW rovi{};
                        rovi.dwOSVersionInfoSize = sizeof(rovi);
                        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
                            if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
                                if (fn(&rovi) == 0) return rovi.dwBuildNumber >= 22000;
                            }
                        }
                        return true;
                    }();
                    if (isWin11) {
                        InvalidateGpuIcons();
                    } else {
                        ReleaseIconAndGridSurfaces();
                    }
                }
                return 0;
            } else if (wParam == kTimerLpAnimFallback) {
                Step(0.016f);
            } else if (wParam == kTimerLpCaret) {
                if (launchpad_logic::ShouldBlinkCaretRedraw(m_visible, m_searchFocused, !m_query.empty(),
                                                            m_animating)) {
                    m_caretBlinkOn = !m_caretBlinkOn;
                    RedrawChromeOnly();
                }
            } else if (wParam == kTimerLpOutsideGuard) {
                // #2 根治「启动台有时候点击外部桌面或其他页面无法收回」：
                // 1) 右键菜单关闭后自动复位 m_suppressDeactivateHide 与外观菜单激活态，彻底消除取消菜单后按钮卡死蓝色！
                // 2) 不依赖可能被 ForegroundLock 拦截的 WM_ACTIVATE，直接精确检测鼠标在启动台悬浮框外按下即自动收起！
                if (!m_visible || m_transitioningMode || m_resizing || m_fileDialogOpen) return 0;
                const bool menuOpen = (m_contextMenu && m_contextMenu->IsVisibleFor(ContextMenuSource::Launchpad));
                const bool nowDown =
                    ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) |
                      GetAsyncKeyState(VK_MBUTTON)) &
                     0x8000) != 0;
                if (menuOpen) {
                    m_prevMouseDown = nowDown;
                    return 0;
                }
                if (m_glassMenuOpen) {
                    m_glassMenuOpen = false;
                    RedrawChromeOnly();
                }
                m_suppressDeactivateHide = false;
                if (nowDown && !m_prevMouseDown && (GetTickCount64() - m_openedTickMs >= 180)) {
                    POINT pt{};
                    RECT wr{};
                    if (GetCursorPos(&pt) && GetWindowRect(hwnd, &wr)) {
                        const int pad = static_cast<int>(m_glass.ShadowPadPx());
                        const int left = wr.left + pad - 6;
                        const int top = wr.top + pad - 6;
                        const int right = wr.right - pad + 6;
                        const int bottom = wr.bottom - pad + 6;
                        if (pt.x < left || pt.x > right || pt.y < top || pt.y > bottom) {
                            m_prevMouseDown = nowDown;
                            Hide();
                            return 0;
                        }
                    }
                }
                m_prevMouseDown = nowDown;
            }
            return 0;

        case WM_IME_SETCONTEXT:
            return DefWindowProcW(hwnd,msg,wParam,query_ime::InlineContext(lParam));

        case WM_IME_STARTCOMPOSITION: {
            SyncSearchImePos();
            if (m_searchFocused) return 0;
            break;
        }

        case WM_IME_COMPOSITION: {
            if (m_searchFocused) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    if (lParam & GCS_COMPSTR) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (bytes > 0) {
                            std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                            while (!comp.empty() && comp.back() == L'\0') comp.pop_back();
                            m_searchEdit.imeComp = std::move(comp);
                        } else {
                            m_searchEdit.imeComp.clear();
                        }
                        m_caretBlinkOn = true;
                        RedrawChromeOnly();
                        SyncSearchImePos();
                    }
                    if (lParam & GCS_RESULTSTR) {
                        m_searchEdit.imeComp.clear();
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;
        }

        case WM_IME_ENDCOMPOSITION: {
            if (!m_searchEdit.imeComp.empty()) {
                m_searchEdit.imeComp.clear();
                RedrawChromeOnly();
            }
            break;
        }

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            auto resetCaret = [&]() {
                m_searchFocused = true;
                m_caretBlinkOn = true;
                SetTimer(hwnd, kTimerLpCaret, 520, nullptr);
            };
            auto refreshAfterQueryEdit = [&]() {
                m_page = 0;
                m_hoverCell = -1;
                m_focusCell = -1;
                resetCaret();
                RebuildFiltered();
                RebuildPageSlots();
                Redraw();
                SyncSearchImePos();
            };

            if (wParam == VK_ESCAPE) {
                if (m_batchMode || m_recycleMode) {
                    m_batchMode = false;
                    m_recycleMode = false;
                    m_batchSelected.clear();
                    m_recycleSelected.clear();
                    m_query.clear();
                    m_searchEdit.ResetToEnd(0);
                    m_page = 0;
                    m_toastText.clear();
                    RebuildFiltered();
                    RebuildPageSlots();
                    Redraw();
                } else if (!m_query.empty()) {
                    m_query.clear();
                    m_searchEdit.ResetToEnd(0);
                    refreshAfterQueryEdit();
                } else {
                    Hide();
                }
                return 0;
            }
            if (ctrl && wParam == 'A' && m_searchFocused && !m_query.empty()) {
                text_edit::SelectAll(m_query, m_searchEdit);
                resetCaret();
                RedrawChromeOnly();
                return 0;
            }
            if (ctrl && (wParam == 'C' || wParam == 'X') && m_searchFocused && m_searchEdit.HasSelection()) {
                const std::wstring sel = text_edit::GetSelectedText(m_query, m_searchEdit);
                if (sel.empty() || !clipboard_io::WriteText(hwnd, sel)) {
                    MessageBeep(MB_ICONWARNING);
                    return 0;
                }
                if (wParam == 'X' && text_edit::DeleteSelection(m_query, m_searchEdit)) {
                    refreshAfterQueryEdit();
                }
                return 0;
            }
            if (wParam == VK_HOME && m_searchFocused && !m_query.empty()) {
                text_edit::MoveHome(m_query, m_searchEdit, shift, false);
                resetCaret();
                RedrawChromeOnly();
                SyncSearchImePos();
                return 0;
            }
            if (wParam == VK_END && m_searchFocused && !m_query.empty()) {
                text_edit::MoveEnd(m_query, m_searchEdit, shift, false);
                resetCaret();
                RedrawChromeOnly();
                SyncSearchImePos();
                return 0;
            }
            if (wParam == VK_DELETE && m_searchFocused && !m_query.empty()) {
                if (text_edit::DeleteForward(m_query, m_searchEdit)) {
                    refreshAfterQueryEdit();
                }
                return 0;
            }
            if ((wParam == VK_LEFT || wParam == VK_RIGHT) && m_searchFocused && m_focusCell < 0 &&
                !m_query.empty()) {
                if (wParam == VK_LEFT) text_edit::MoveLeft(m_query, m_searchEdit, shift);
                else text_edit::MoveRight(m_query, m_searchEdit, shift);
                resetCaret();
                RedrawChromeOnly();
                SyncSearchImePos();
                return 0;
            }
            if ((wParam == VK_UP || wParam == VK_DOWN || wParam == VK_TAB) && !m_pageSlots.empty()) {
                const int cols = std::max(1, ColsPerPage());
                const int n = static_cast<int>(m_pageSlots.size());
                int freqCount = 0;
                while (freqCount < n && m_pageSlots[freqCount].isFrequentPane) ++freqCount;
                if (m_focusCell < 0 || m_focusCell >= n) {
                    // UX-16：双栏搜索态下按 ↓ 直接定位到右侧搜索结果第一项，而非误落到左侧常用应用！
                    if (wParam == VK_TAB && shift) {
                        m_focusCell = n - 1;
                    } else if (!m_query.empty() && freqCount > 0 && freqCount < n) {
                        m_focusCell = freqCount;
                    } else {
                        m_focusCell = (m_hoverCell >= 0 && m_hoverCell < n) ? m_hoverCell : 0;
                    }
                } else if (wParam == VK_TAB) {
                    m_focusCell = (m_focusCell + (shift ? n - 1 : 1)) % n;
                } else {
                    const bool inLeftPane = m_pageSlots[m_focusCell].isFrequentPane;
                    const int step = inLeftPane ? 2 : cols;
                    const int paneStart = inLeftPane ? 0 : freqCount;
                    const int paneEnd = inLeftPane ? freqCount : n;
                    if (paneStart < paneEnd) {
                        if (wParam == VK_DOWN) {
                            m_focusCell = std::min(paneEnd - 1, m_focusCell + step);
                        } else if (wParam == VK_UP) {
                            m_focusCell = std::max(paneStart, m_focusCell - step);
                        }
                    }
                }
                ApplySlotVisualTransforms();
                return 0;
            }
            if (wParam == VK_LEFT && !m_pageSlots.empty() && m_focusCell >= 0 &&
                m_focusCell < static_cast<int>(m_pageSlots.size())) {
                const int n = static_cast<int>(m_pageSlots.size());
                int freqCount = 0;
                while (freqCount < n && m_pageSlots[freqCount].isFrequentPane) ++freqCount;
                const bool inLeftPane = m_pageSlots[m_focusCell].isFrequentPane;
                if (inLeftPane) {
                    if (m_focusCell > 0) --m_focusCell;
                } else if (m_focusCell > freqCount) {
                    --m_focusCell;
                } else if (freqCount > 0) {
                    // 从右栏首格安全跨到左栏最后一格（绝不越界）
                    m_focusCell = freqCount - 1;
                }
                ApplySlotVisualTransforms();
                return 0;
            }
            if (wParam == VK_RIGHT && !m_pageSlots.empty() && m_focusCell >= 0 &&
                m_focusCell + 1 < static_cast<int>(m_pageSlots.size())) {
                ++m_focusCell;
                ApplySlotVisualTransforms();
                return 0;
            }
            if (wParam == VK_LEFT && m_page > 0) {
                FlipToPage(m_page - 1);
                return 0;
            }
            if (wParam == VK_RIGHT && m_page + 1 < TotalPages()) {
                FlipToPage(m_page + 1);
                return 0;
            }
            if (wParam == VK_RETURN && !m_filtered.empty()) {
                const size_t chosenAppIdx = launchpad_logic::EnterTarget(m_pageSlots, m_focusCell);
                if (chosenAppIdx >= m_allApps.size()) return 0;
                if (m_batchMode || m_recycleMode) {
                    const std::wstring tLow = m_allApps[chosenAppIdx].stateKey;
                    if (!tLow.empty()) {
                        auto& sel = m_recycleMode ? m_recycleSelected : m_batchSelected;
                        if (sel.count(tLow) > 0) sel.erase(tLow);
                        else sel.insert(tLow);
                        Redraw();
                    }
                    return 0;
                }
                const std::wstring target = m_allApps[chosenAppIdx].target;
                const std::wstring targetLower = m_allApps[chosenAppIdx].stateKey;
                const std::wstring args = m_allApps[chosenAppIdx].args;
                LaunchEntry(target, args, targetLower);
                return 0;
            }
            if (wParam == VK_BACK && !m_query.empty()) {
                if (text_edit::Backspace(m_query, m_searchEdit)) {
                    refreshAfterQueryEdit();
                }
                return 0;
            }
            if (wParam == 'V' && ctrl) {
                {
                    const auto piece = clipboard_io::ReadText(hwnd, 42);
                    if (!piece.empty() && text_edit::InsertText(m_query, m_searchEdit, piece, 42)) {
                        refreshAfterQueryEdit();
                    }
                }
                return 0;
            }
            break;
        }

        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch >= 32 && ch != 127) {
                m_searchEdit.imeComp.clear();
                if (text_edit::InsertChar(m_query, m_searchEdit, ch, 42)) {
                    m_page = 0;
                    m_hoverCell = -1;
                    m_focusCell = -1;
                    m_searchFocused = true;
                    m_caretBlinkOn = true;
                    SetTimer(hwnd, kTimerLpCaret, 520, nullptr);
                    RebuildFiltered();
                    RebuildPageSlots();
                    Redraw();
                    SyncSearchImePos();
                }
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            // UX-16：累加滚轮刻度（±120 阈值）并加入 220ms 翻页冷却，避免精密触控板/无极滚轮一滑跳过多页
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if ((delta > 0 && m_wheelAccum < 0) || (delta < 0 && m_wheelAccum > 0)) {
                m_wheelAccum = 0;
            }
            m_wheelAccum += delta;
            const ULONGLONG nowMs = GetTickCount64();
            if (std::abs(m_wheelAccum) >= WHEEL_DELTA) {
                if (nowMs - m_lastWheelFlipMs >= 220ULL) {
                    const int step = (m_wheelAccum < 0) ? 1 : -1;
                    m_lastWheelFlipMs = nowMs;
                    m_wheelAccum = 0;
                    FlipToPage(m_page + step);
                } else {
                    m_wheelAccum = 0;
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            m_trackingLeave = false;
            m_cursorDipX = -200.0f;
            m_cursorDipY = -200.0f;
            if (!m_visible) {
                m_animating = false;
                m_fisheyeAnimating = false;
                if (m_bgState) m_bgState->isAnimating.store(false);
                return 0;
            }
            const bool chromeHoverChanged =
                (m_hoverTopPill != -1 || m_hoverCatPill != -1 || m_hoverRightBtn != 0 ||
                 m_hoverTrafficIdx != -1 || m_hoverPaginationKind != 0);
            const bool cellHoverChanged = (m_hoverCell != -1);
            m_hoverCell = -1;
            m_hoverTopPill = -1;
            m_hoverCatPill = -1;
            m_hoverRightBtn = 0;
            m_hoverTrafficIdx = -1;
            m_hoverPaginationKind = 0;
            if (chromeHoverChanged) {
                RedrawChromeOnly();
            }
            if (cellHoverChanged) {
                ApplySlotVisualTransforms();
            }
            UpdateFisheyeTargets(false);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            m_suppressNextClickAfterDblClk = false;
            const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            m_pressedCell = HitTestCell(dipX, dipY);
            m_pressedAction=ActionAt(dipX,dipY);

            // 搜索框点击/拖拽精确定位光标与框选文字
            bool hitClearBtn = false;
            if (IsPointInSearchBox(dipX, dipY, hitClearBtn) && !hitClearBtn) {
                m_searchFocused = true;
                m_focusCell = -1;
                m_caretBlinkOn = true;
                SetFocus(hwnd);
                SetTimer(hwnd, kTimerLpCaret, 520, nullptr);
                IDWriteTextFormat* editFmt = m_searchEditFmt ? m_searchEditFmt.get() : m_searchFmt.get();
                if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const float effSbWDip = EffectiveSearchBoxWidthDip();
                    const float sbX = (m_widthDip - effSbWDip) * 0.5f;
                    const float txtLeftPx = (sbX + 33.0f) * m_dpiScale;
                    const float relX = std::max(0.0f, dipX * m_dpiScale - txtLeftPx + m_searchEdit.scrollX);
                    const size_t idx = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, m_query,
                        (effSbWDip - 61.0f) * m_dpiScale, kSearchBoxHDip * m_dpiScale,
                        relX, kSearchBoxHDip * 0.5f * m_dpiScale, false);
                    m_searchEdit.caret = idx;
                    if ((GetKeyState(VK_SHIFT) & 0x8000) == 0) m_searchEdit.anchor = idx;
                    m_selectingSearch = true;
                    SetCapture(hwnd);
                }
                RedrawChromeOnly();
                SyncSearchImePos();
                return 0;
            }

            if (m_windowed) {
                const auto edge = desktop_box_logic::HitTestResizeEdge(dipX, dipY, m_widthDip, m_heightDip, false, 9.5f);
                if (edge != desktop_box_logic::BoxResizeEdge::None && !IsPointInCloseButton(dipX, dipY)) {
                    m_resizing = true;
                    m_resizeEdge = edge;
                    GetCursorPos(&m_resizeStartScreen);
                    RECT wr{};
                    GetWindowRect(hwnd, &wr);
                    const float padPx = m_glass.ShadowPadPx();
                    m_resizeStartDip = {(static_cast<float>(wr.left) + padPx) / m_dpiScale,
                                        (static_cast<float>(wr.top) + padPx) / m_dpiScale,
                                        m_widthDip, m_heightDip};
                    SetCapture(hwnd);
                    return 0;
                }
                bool dummyClear = false;
                if (dipY >= 0.0f && dipY <= 56.0f && HitTestTopPill(dipX, dipY) < 0 &&
                    !IsPointInSearchBox(dipX, dipY, dummyClear) && !IsPointInModeButton(dipX, dipY) &&
                    !IsPointInDualPaneButton(dipX, dipY) && !IsPointInGlassStyleButton(dipX, dipY) &&
                    !IsPointInCloseButton(dipX, dipY) && HitTestTrafficLight(dipX,dipY)<0) {
                    m_pressedAction.clear();
                    ReleaseCapture();
                    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                    RECT wr{};
                    if (m_visible && GetWindowRect(hwnd, &wr)) {
                        m_winLeftPx = wr.left;
                        m_winTopPx = wr.top;
                        m_hasCustomPos = true;
                        HMONITOR newMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                        if (newMon) {
                            m_customPosMonitor = newMon;
                            UINT dpiX = 96, dpiY = 96;
                            float newDpiScale = m_dpiScale;
                            if (SUCCEEDED(GetDpiForMonitor(newMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX > 0) {
                                newDpiScale = std::max(1.0f, static_cast<float>(dpiX) / 96.0f);
                            }
                            const bool monChanged = (newMon != m_monitor);
                            const bool dpiChanged = (std::fabs(newDpiScale - m_dpiScale) > 0.01f);
                            m_monitor = newMon;
                            if (dpiChanged) {
                                m_dpiScale = newDpiScale;
                            }
                            if (monChanged || dpiChanged) {
                                const RECT rc = PrepareWindowModeSurface();
                                RebuildPageSlots();
                                Redraw();
                                ApplyVisualTransforms();
                                CommitWindowGeometry(rc, false);
                            }
                        }
                    }
                    return 0;
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!m_visible) return 0;
            if (m_selectingSearch) {
                const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
                IDWriteTextFormat* editFmt = m_searchEditFmt ? m_searchEditFmt.get() : m_searchFmt.get();
                if (editFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const float effSbWDip = EffectiveSearchBoxWidthDip();
                    const float sbX = (m_widthDip - effSbWDip) * 0.5f;
                    const float txtLeftPx = (sbX + 33.0f) * m_dpiScale;
                    const float relX = std::max(0.0f, dipX * m_dpiScale - txtLeftPx + m_searchEdit.scrollX);
                    m_searchEdit.caret = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), editFmt, m_query,
                        (effSbWDip - 61.0f) * m_dpiScale, kSearchBoxHDip * m_dpiScale,
                        relX, kSearchBoxHDip * 0.5f * m_dpiScale, false);
                    m_caretBlinkOn = true;
                    RedrawChromeOnly();
                }
                return 0;
            }
            if (!m_trackingLeave && !m_resizing) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                m_trackingLeave = true;
            }
            if (m_resizing && m_windowed) {
                POINT pt{};
                GetCursorPos(&pt);
                const float dxDip = static_cast<float>(pt.x - m_resizeStartScreen.x) / m_dpiScale;
                const float dyDip = static_cast<float>(pt.y - m_resizeStartScreen.y) / m_dpiScale;
                const auto next = desktop_box_logic::ApplyBoxResizeDelta(
                    m_resizeStartDip, dxDip, dyDip, m_resizeEdge, 760.0f, 1680.0f, 480.0f, 1080.0f);
                if (std::fabs(next.w - m_customWidthDip) > 6.0f || std::fabs(next.h - m_customHeightDip) > 6.0f) {
                    m_customWidthDip = next.w;
                    m_customHeightDip = next.h;
                    const int padPx = static_cast<int>(m_glass.ShadowPadPx());
                    m_winLeftPx = static_cast<int>(std::lround(next.x * m_dpiScale)) - padPx;
                    m_winTopPx = static_cast<int>(std::lround(next.y * m_dpiScale)) - padPx;
                    m_hasCustomPos = true;
                    m_customPosMonitor = m_monitor;
                    const RECT rc = PrepareWindowModeSurface();
                    RebuildPageSlots();
                    Redraw();
                    ApplyVisualTransforms();
                    CommitWindowGeometry(rc, false);
                }
                return 0;
            }

            const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            m_cursorDipX = dipX;
            m_cursorDipY = dipY;

            if (m_windowed) {
                const auto edge = desktop_box_logic::HitTestResizeEdge(dipX, dipY, m_widthDip, m_heightDip, false, 9.5f);
                if (edge != desktop_box_logic::BoxResizeEdge::None && !IsPointInCloseButton(dipX, dipY)) {
                    using desktop_box_logic::BoxResizeEdge;
                    LPCWSTR cur = IDC_ARROW;
                    if (edge == BoxResizeEdge::TopLeft || edge == BoxResizeEdge::BottomRight) cur = IDC_SIZENWSE;
                    else if (edge == BoxResizeEdge::TopRight || edge == BoxResizeEdge::BottomLeft) cur = IDC_SIZENESW;
                    else if (edge == BoxResizeEdge::Left || edge == BoxResizeEdge::Right) cur = IDC_SIZEWE;
                    else if (edge == BoxResizeEdge::Top || edge == BoxResizeEdge::Bottom) cur = IDC_SIZENS;
                    SetCursor(LoadCursorW(nullptr, cur));
                    UpdateFisheyeTargets(false);
                    return 0;
                }
            }

            const int hitTraffic = HitTestTrafficLight(dipX, dipY);
            const int hitTop = HitTestTopPill(dipX, dipY);
            int rightBtn = 0;
            if (IsPointInGlassStyleButton(dipX, dipY)) rightBtn = 1;
            else if (IsPointInDualPaneButton(dipX, dipY)) rightBtn = 2;
            else if (IsPointInModeButton(dipX, dipY)) rightBtn = 3;

            const auto pag =
                launchpad_logic::ComputePaginationLayout(m_widthDip, m_heightDip, m_windowed, m_page, TotalPages());
            const auto pagHit = launchpad_logic::HitTestPagination(pag, dipX, dipY);
            const int pagKind = static_cast<int>(pagHit.kind);

            if (hitTop != m_hoverTopPill || rightBtn != m_hoverRightBtn || pagKind != m_hoverPaginationKind ||
                hitTraffic != m_hoverTrafficIdx) {
                m_hoverTopPill = hitTop;
                m_hoverRightBtn = rightBtn;
                m_hoverPaginationKind = pagKind;
                m_hoverTrafficIdx = hitTraffic;
                RedrawChromeOnly();
            }

            bool dummyClear = false;
            if (hitTop >= 0 || rightBtn != 0 || IsPointInCloseButton(dipX, dipY)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                UpdateFisheyeTargets(false);
                return 0;
            }
            if (pagHit.kind != launchpad_logic::PaginationHitKind::None) {
                SetCursor(LoadCursorW(nullptr, pagHit.enabled ? IDC_HAND : IDC_ARROW));
                if (m_hoverCell != -1) {
                    m_hoverCell = -1;
                    ApplySlotVisualTransforms();
                }
                UpdateFisheyeTargets(false);
                return 0;
            }
            const int hitCat = HitTestCategoryPill(dipX, dipY);
            if (hitCat != m_hoverCatPill) {
                m_hoverCatPill = hitCat;
                RedrawChromeOnly();
            }
            if (hitCat >= 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                if (m_hoverCell != -1) {
                    m_hoverCell = -1;
                    ApplySlotVisualTransforms();
                }
                UpdateFisheyeTargets(false);
                return 0;
            }
            if (IsPointInSearchBox(dipX, dipY, dummyClear)) {
                SetCursor(LoadCursorW(nullptr, dummyClear ? IDC_HAND : IDC_IBEAM));
                if (m_hoverCell != -1) {
                    m_hoverCell = -1;
                    ApplySlotVisualTransforms();
                }
                UpdateFisheyeTargets(false);
                return 0;
            }

            const int hit = HitTestCell(dipX, dipY);
            SetCursor(LoadCursorW(nullptr, hit >= 0 ? IDC_HAND : IDC_ARROW));
            const bool gridArea = (dipY >= (m_windowed ? 94.0f : 112.0f) && dipY <= m_heightDip - 40.0f);
            if (hit != m_hoverCell) {
                m_hoverCell = hit;
                ApplySlotVisualTransforms();
            }
            UpdateFisheyeTargets(gridArea);
            return 0;
        }

        case WM_RBUTTONDOWN: {
            if (!m_visible) return 0;
            const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            m_rightPressedCell = HitTestCell(dipX, dipY);
            m_rightAction=ActionAt(dipX,dipY);
            return 0;
        }

        case WM_RBUTTONUP: {
            if (!m_visible) return 0;
            const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &pt);
            const int hit = HitTestCell(dipX, dipY);
            const auto action=std::exchange(m_rightAction,{});
            if (action.empty() || action!=ActionAt(dipX,dipY)) return 0;
            const int rPressedCell = m_rightPressedCell;
            m_rightPressedCell = -2;
            if (hit >= 0 && rPressedCell == hit &&
                static_cast<size_t>(hit) < m_pageSlots.size()) {
                ShowAppContextMenu(m_pageSlots[hit].appIndex, pt.x, pt.y);
            } else {
                ShowBlankContextMenu(pt.x, pt.y);
            }
            return 0;
        }

        case WM_CONTEXTMENU: {
            if (!m_visible) return 0;
            if (lParam == static_cast<LPARAM>(-1)) {
                const int cell = (m_focusCell >= 0) ? m_focusCell : m_hoverCell;
                if (cell >= 0 && static_cast<size_t>(cell) < m_pageSlots.size()) {
                    const auto& sl = m_pageSlots[static_cast<size_t>(cell)];
                    POINT pt{
                        static_cast<LONG>(std::lround((sl.xDip + sl.wDip * 0.5f) * m_dpiScale + m_glass.ShadowPadPx())),
                        static_cast<LONG>(std::lround((sl.yDip + sl.hDip * 0.5f) * m_dpiScale + m_glass.ShadowPadPx())),
                    };
                    ClientToScreen(hwnd, &pt);
                    ShowAppContextMenu(sl.appIndex, pt.x, pt.y);
                } else {
                    POINT pt{static_cast<LONG>(m_widthDip * 0.5f * m_dpiScale),
                             static_cast<LONG>(m_heightDip * 0.5f * m_dpiScale)};
                    ClientToScreen(hwnd, &pt);
                    ShowBlankContextMenu(pt.x, pt.y);
                }
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            if (m_recycleMode) {
                const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
                const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
                const int hit = HitTestCell(dipX, dipY);
                if (hit >= 0 && static_cast<size_t>(hit) < m_pageSlots.size()) {
                    const size_t appIdx = m_pageSlots[hit].appIndex;
                    if (appIdx >= m_allApps.size()) return 0;
                    const std::wstring name = m_allApps[appIdx].name;
                    const std::wstring targetLower = m_allApps[appIdx].stateKey;
                    m_hiddenTargets.erase(targetLower);
                    m_recycleSelected.erase(targetLower);
                    PersistHiddenTargets();
                    m_toastText = L"已从回收站单独恢复「" + name + L"」";
                    m_suppressNextClickAfterDblClk = true;
                    if (CountExistingHiddenApps() == 0) {
                        m_recycleMode = false;
                        m_query.clear();
                        m_searchEdit.ResetToEnd(0);
                        m_page = 0;
                    }
                    RebuildFiltered();
                    RebuildPageSlots();
                    Redraw();
                    return 0;
                }
            }
            break;
        }

        case WM_LBUTTONUP: {
            if (m_suppressNextClickAfterDblClk) {
                m_suppressNextClickAfterDblClk = false;
                return 0;
            }
            if (m_selectingSearch) {
                m_selectingSearch = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (m_resizing) {
                m_resizing = false;
                m_resizeEdge = desktop_box_logic::BoxResizeEdge::None;
                if (GetCapture() == hwnd) ReleaseCapture();
                // 拖拽结束后精确重烤最终尺寸的标签文字与视觉树
                if (m_visible) {
                    RedrawGridOnly();
                }
                if (m_callbacks.onGlassAppearanceChanged) {
                    m_callbacks.onGlassAppearanceChanged(m_glassStyle, m_glassOpacity, m_blurRadius,
                                                         m_customWidthDip, m_customHeightDip);
                }
                return 0;
            }

            const float dipX = (static_cast<float>(GET_X_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;
            const float dipY = (static_cast<float>(GET_Y_LPARAM(lParam)) - m_glass.ShadowPadPx()) / m_dpiScale;

            const auto action=std::exchange(m_pressedAction,{});
            if (action.empty() || action!=ActionAt(dipX,dipY)) {
                m_pressedCell=-1;
                return 0;
            }

            // 优先响应右上角「✦ 外观」按钮：直接锚定在按钮正下方弹出液态玻璃外观配置菜单！
            if (IsPointInGlassStyleButton(dipX, dipY)) {
                const float mbW = 74.0f;
                const float mbX = m_widthDip - 18.0f - mbW;
                const float dpW = 74.0f;
                const float dpX = mbX - 6.0f - dpW;
                const float gsW = 76.0f;
                const float gsH = 29.0f;
                const float gsX = dpX - 6.0f - gsW;
                const float gsY = m_windowed ? 19.0f : 32.0f;
                POINT pt{static_cast<LONG>(std::lround(gsX * m_dpiScale + m_glass.ShadowPadPx())),
                         static_cast<LONG>(std::lround((gsY + gsH + 4.0f) * m_dpiScale + m_glass.ShadowPadPx()))};
                ClientToScreen(hwnd, &pt);
                ShowGlassStyleMenu(pt.x, pt.y);
                if (m_visible) Redraw();
                return 0;
            }

            if (m_contextMenu && m_contextMenu->IsVisible()) {
                m_contextMenu->Hide();
                m_suppressDeactivateHide = false;
                if (m_visible) Redraw();
                return 0;
            }

            const int trafficHit = HitTestTrafficLight(dipX, dipY);
            if (trafficHit == 0 || trafficHit == 1) {
                Hide();
                return 0;
            }
            if (trafficHit == 2) {
                const bool nextWindowed = !m_windowed;
                SetWindowedMode(nextWindowed);
                if (m_callbacks.onWindowedModeChanged) m_callbacks.onWindowedModeChanged(nextWindowed);
                return 0;
            }

            // 响应左右“<”“>”翻页按钮及底部页码指示区域点击翻页
            {
                const auto pag =
                    launchpad_logic::ComputePaginationLayout(m_widthDip, m_heightDip, m_windowed, m_page, TotalPages());
                const auto pagHit = launchpad_logic::HitTestPagination(pag, dipX, dipY);
                if (pagHit.kind != launchpad_logic::PaginationHitKind::None) {
                    if (pagHit.enabled && pagHit.targetPage >= 0 && pagHit.targetPage != m_page) {
                        FlipToPage(pagHit.targetPage);
                    }
                    return 0;
                }
            }

            const int hitTop = HitTestTopPill(dipX, dipY);
            if (hitTop >= 0 && static_cast<size_t>(hitTop) < m_topPills.size()) {
                const int actId = m_topPills[hitTop].id;
                if (actId == kTopPillAddApp) {
                    PromptAndAddCustomApps();
                    return 0;
                }
                if (actId == kTopPillBatchEnter) {
                    m_recycleMode = false;
                    m_batchMode = true;
                    m_batchSelected.clear();
                    m_toastText = L"选择应用后，点“移除”即可隐藏";
                } else if (actId == kTopPillRecycleEnter) {
                    m_batchMode = false;
                    m_recycleMode = true;
                    m_recycleSelected.clear();
                    m_query.clear();
                    m_searchEdit.ResetToEnd(0);
                    m_page = 0;
                    m_toastText.clear();
                } else if (actId == kTopPillBatchDone) {
                    m_batchMode = false;
                    m_batchSelected.clear();
                    m_toastText.clear();
                } else if (actId == kTopPillBatchSelectPage) {
                    bool allPageSel = !m_pageSlots.empty();
                    std::vector<std::wstring> pageTargets;
                    for (const auto& sl : m_pageSlots) {
                        if (sl.appIndex < m_allApps.size()) {
                            const auto& tl = m_allApps[sl.appIndex].stateKey;
                            pageTargets.push_back(tl);
                            if (m_batchSelected.count(tl) == 0) allPageSel = false;
                        }
                    }
                    for (const auto& tl : pageTargets) {
                        if (allPageSel) m_batchSelected.erase(tl);
                        else m_batchSelected.insert(tl);
                    }
                } else if (actId == kTopPillBatchRemoveSel) {
                    if (!m_batchSelected.empty()) {
                        std::vector<std::wstring> vec(m_batchSelected.begin(), m_batchSelected.end());
                        const size_t cnt = vec.size();
                        launchpad_logic::BatchAddHiddenTargets(m_hiddenTargets, vec);
                        m_batchSelected.clear();
                        PersistHiddenTargets();
                        m_toastText = L"已批量将 " + std::to_wstring(cnt) +
                                      L" 个图标移入回收站（可在左上角「♻️ 回收站」多选或单选恢复）";
                    } else {
                        m_toastText = L"请先选择要移除的应用";
                    }
                } else if (actId == kTopPillRecycleBack) {
                    m_recycleMode = false;
                    m_recycleSelected.clear();
                    m_query.clear();
                    m_searchEdit.ResetToEnd(0);
                    m_page = 0;
                    m_toastText.clear();
                } else if (actId == kTopPillRecycleSelectAll) {
                    bool allRecSel = !m_filtered.empty();
                    std::vector<std::wstring> recTargets;
                    for (size_t idx : m_filtered) {
                        if (idx < m_allApps.size()) {
                            const auto& tl = m_allApps[idx].stateKey;
                            recTargets.push_back(tl);
                            if (m_recycleSelected.count(tl) == 0) allRecSel = false;
                        }
                    }
                    for (const auto& tl : recTargets) {
                        if (allRecSel) m_recycleSelected.erase(tl);
                        else m_recycleSelected.insert(tl);
                    }
                } else if (actId == kTopPillRecycleRestoreSel) {
                    if (!m_recycleSelected.empty()) {
                        std::vector<std::wstring> vec(m_recycleSelected.begin(), m_recycleSelected.end());
                        const size_t cnt = launchpad_logic::BatchRestoreHiddenTargets(m_hiddenTargets, vec);
                        m_recycleSelected.clear();
                        PersistHiddenTargets();
                        m_toastText = L"已从回收站成功恢复 " + std::to_wstring(cnt) + L" 个图标！";
                        if (m_hiddenTargets.empty() || CountExistingHiddenApps() == 0) {
                            m_recycleMode = false;
                            m_query.clear();
                            m_searchEdit.ResetToEnd(0);
                            m_page = 0;
                        }
                    } else {
                        m_toastText = L"请先选择要恢复的应用";
                    }
                }
                RebuildFiltered();
                RebuildPageSlots();
                Redraw();
                return 0;
            }

            if (IsPointInModeButton(dipX, dipY)) {
                const bool nextWindowed = !m_windowed;
                SetWindowedMode(nextWindowed);
                if (m_callbacks.onWindowedModeChanged) m_callbacks.onWindowedModeChanged(nextWindowed);
                return 0;
            }
            if (IsPointInDualPaneButton(dipX, dipY)) {
                const bool nextDual = !m_dualPane;
                SetDualPaneMode(nextDual);
                if (m_callbacks.onDualPaneChanged) m_callbacks.onDualPaneChanged(nextDual);
                return 0;
            }

            const int hitCat = HitTestCategoryPill(dipX, dipY);
            if (hitCat >= 0 && static_cast<size_t>(hitCat) < m_catPills.size()) {
                if (m_activeCategory != m_catPills[hitCat].id) {
                    m_activeCategory = m_catPills[hitCat].id;
                    m_page = 0;
                    m_hoverCell = -1;
                    m_toastText.clear();
                    RebuildFiltered();
                    RebuildPageSlots();
                    Redraw();
                }
                return 0;
            }

            bool hitClear = false;
            if (IsPointInSearchBox(dipX, dipY, hitClear)) {
                m_searchFocused = true;
                m_focusCell = -1;
                m_caretBlinkOn = true;
                SetTimer(hwnd, kTimerLpCaret, 520, nullptr);
                if (hitClear) {
                    m_query.clear();
                    m_searchEdit.ResetToEnd(0);
                    m_page = 0;
                    RebuildFiltered();
                    RebuildPageSlots();
                    Redraw();
                } else {
                    RedrawChromeOnly();
                }
                SetFocus(hwnd);
                return 0;
            }

            const int hit = HitTestCell(dipX, dipY);
            const int pressedCell = m_pressedCell;
            m_pressedCell = -1;
            if (hit >= 0 && hit == pressedCell && static_cast<size_t>(hit) < m_pageSlots.size()) {
                const size_t appIdx = m_pageSlots[hit].appIndex;
                if (appIdx >= m_allApps.size()) return 0;
                const std::wstring target = m_allApps[appIdx].target;
                const std::wstring targetLower = m_allApps[appIdx].stateKey;
                const std::wstring args = m_allApps[appIdx].args;
                if (m_batchMode) {
                    if (!m_batchSelected.insert(targetLower).second) {
                        m_batchSelected.erase(targetLower);
                    }
                    RebuildTopActionPills();
                    Redraw();
                    return 0;
                }
                if (m_recycleMode) {
                    if (!m_recycleSelected.insert(targetLower).second) {
                        m_recycleSelected.erase(targetLower);
                    }
                    RebuildTopActionPills();
                    Redraw();
                    return 0;
                }
                LaunchEntry(target, args, targetLower);
            } else if (!m_windowed && !m_batchMode && !m_recycleMode) {
                if (m_dualPane && dipX >= m_leftPaneRectX && dipX <= m_leftPaneRectX + m_leftPaneRectW &&
                    dipY >= m_leftPaneRectY && dipY <= m_leftPaneRectY + m_leftPaneRectH) {
                    return 0;
                }
                Hide();
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
