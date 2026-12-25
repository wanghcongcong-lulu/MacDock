#include "pch.h"
#include "shell/MessagePreview.h"

#include "app/DesignTokens.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "core/SpotlightCatalog.h"
#include "dock/DockAppRetention.h"
#include "dock/DockWindow.h"
#if !defined(MACDOCK_INTERNAL_VERIFY) && !defined(MACDOCK_TEST_SOURCE_ROOT)
#include "core/InstanceGate.h"
#endif
#include "dock/DockDisplayLogic.h"
#include "shell/ActivationClick.h"
#include "shell/ActivationTray.h"
#include "render/FontManager.h"
#include "render/LiquidGlass.h"
#include "resource.h"
#include "shell/AutoStart.h"
#include "shell/IconCache.h"
#include "shell/CompatRules.h"
#include "shell/GameWindowLogic.h"
#include "shell/IslandIpc.h"
#include "shell/NotificationActivation.h"
#include "shell/Launcher.h"
#include "shell/SystemAudio.h"
#include "shell/SystemControl.h"
#include "shell/TrayWakeLogic.h"
#include "shell/WatchdogGuard.h"
#include "shell/WorkAreaLogic.h"
#include "ui/MacAppIcons.h"
#include "ui/NotificationLayout.h"
#include "ui/WidgetLayoutLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kRenderClass[] = L"MacDockRenderWindow";
constexpr wchar_t kInputClass[] = L"MacDockInputWindow";

bool SubmitTrashImage(std::function<void()> fn) {
    auto work = std::make_unique<std::function<void()>>(std::move(fn));
    const auto run = [](PTP_CALLBACK_INSTANCE, void* data) {
        const std::unique_ptr<std::function<void()>> callback(static_cast<std::function<void()>*>(data));
        (*callback)();
    };
    if (!TrySubmitThreadpoolCallback(run, work.get(), nullptr)) return false;
    work.release();
    return true;
}

trash_image::Rendered LoadTrashImage(const trash_image::Request& key) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)key;
    return {}; // Offline client never uses a real custom file or Shell icon.
#else
    const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return {};
    struct Leave { ~Leave() { CoUninitialize(); } } leave;
    const IconCache::ScopedDirectory directory(key.directory);
    if (!key.custom.empty()) {
        auto icon = IconExtractor::ExtractFileImage(key.custom, key.pixels);
        if (icon.Empty()) icon = IconExtractor::ExtractFromIconResource(key.custom, key.pixels);
        if (!icon.Empty()) return {std::move(icon), true};
    }
    if (!key.mac)
        return {IconExtractor::ExtractStock(key.full ? SIID_RECYCLERFULL : SIID_RECYCLER, key.pixels), false};
    return {}; // The UI already has its local vector fallback.
#endif
}
// Trash image provider end

constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kRecycleMessage = WM_APP + 2;
constexpr UINT kRecycleReady = WM_APP + 116;
constexpr UINT kWindowEventMessage = WM_APP + 3;
constexpr UINT kToastInterceptedMessage = WM_APP + 4;
constexpr UINT kAttentionPopupMessage = WM_APP + 5;
constexpr UINT kAudioPulseReady = WM_APP + 117;
constexpr UINT kIslandHubMessage = WM_APP + 6;
constexpr UINT kUpdateCheckMessage = WM_APP + 7;
constexpr UINT kWindowShakeAlertMessage = WM_APP + 8;
constexpr UINT kBugServiceMessage = WM_APP + 11;
constexpr UINT kBugNewPushMessage = WM_APP + 12;
constexpr UINT kBugMyReplyPushMessage = WM_APP + 22;
constexpr UINT kMsgSyncIslandConfigFromDisk = WM_APP + 108;
constexpr UINT kMsgTriggerSplitScreen = WM_APP + 109;
constexpr UINT kMsgForceQuitDone = WM_APP + 110;
constexpr UINT kMsgIslandPipeCommand = WM_APP + 111;
constexpr UINT kMsgConfigSaveFailed = WM_APP + 112;
constexpr UINT kTrayId = 1001;

constexpr UINT_PTR kTimerWindowSync = 1;
constexpr UINT_PTR kTimerOcclusion = 2;
constexpr UINT_PTR kTimerToastFetch = 3;
constexpr UINT_PTR kTimerToastDispatch = 4;
constexpr UINT_PTR kTimerEdgeReveal = 5;
constexpr UINT_PTR kTimerLpPrewarm = 6;
constexpr UINT_PTR kTimerSnapHover = 7;
constexpr UINT_PTR kTimerSnapCache = 8;
constexpr UINT_PTR kTimerRefitWorkArea = 9;
constexpr UINT_PTR kTimerOnboarding = 10;
constexpr UINT_PTR kTimerBootShellReady = 11;
constexpr UINT_PTR kTimerActivationReceipt = 21;

float QueryMaxMonitorDpiScale(float fallbackScale) {
    float maxScale = std::max(1.0f, fallbackScale);
    const auto mons = multi_monitor_logic::EnumerateAllMonitorsSorted();
    for (const auto& md : mons) {
        if (!md.handle) continue;
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(GetDpiForMonitor(md.handle, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
            maxScale = std::max(maxScale, static_cast<float>(dx) / 96.0f);
        }
    }
    return mathx::Clamp(maxScale, 1.0f, 3.5f);
}

bool FindLiveExplorerDesktopViews(HWND& outProgman, HWND& outDefView, HWND& outListView) {
    outProgman = FindWindowW(L"Progman", nullptr);
    outDefView = nullptr;
    outListView = nullptr;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray || !IsWindow(tray) || IsHungAppWindow(tray)) return false;
    if (!outProgman || !IsWindow(outProgman) || IsHungAppWindow(outProgman)) return false;

    outDefView = FindWindowExW(outProgman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!outDefView) {
        struct SearchCtx {
            HWND defView = nullptr;
        } sctx;
        EnumWindows(
            [](HWND top, LPARAM lp) -> BOOL {
                wchar_t cls[64]{};
                if (GetClassNameW(top, cls, ARRAYSIZE(cls)) > 0 && wcscmp(cls, L"WorkerW") == 0) {
                    if (HWND dv = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
                        reinterpret_cast<SearchCtx*>(lp)->defView = dv;
                        return FALSE;
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&sctx));
        outDefView = sctx.defView;
    }
    if (!outDefView || !IsWindow(outDefView) || IsHungAppWindow(outDefView)) return false;
    outListView = FindWindowExW(outDefView, nullptr, L"SysListView32", nullptr);
    return (outListView != nullptr && IsWindow(outListView));
}

bool IsExplorerDesktopShellReady() {
    HWND progman = nullptr, defView = nullptr, listView = nullptr;
    return FindLiveExplorerDesktopViews(progman, defView, listView);
}

void HealExplorerDesktopSurface() {
    HWND progman = nullptr, defView = nullptr, listView = nullptr;
    if (!FindLiveExplorerDesktopViews(progman, defView, listView)) return;
    if (progman && IsIconic(progman)) {
        ShowWindowAsync(progman, SW_RESTORE);
    }
    if (defView && !IsWindowVisible(defView)) {
        ShowWindowAsync(defView, SW_SHOWNOACTIVATE);
    }
    if (HWND host = GetParent(defView); host && IsWindow(host)) {
        RedrawWindow(host, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    } else if (progman) {
        RedrawWindow(progman, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
}

constexpr float kMusicCapsuleWidthDip = 216.0f;

notif_layout::NotificationSilenceDecision EvaluateCurrentNotifSilence(
    const DockConfig& cfg, const std::wstring& appName, const std::wstring& appId = {},
    const std::wstring& exePath = {}, bool quietHoursOverridden = false) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const int curMin = static_cast<int>(st.wHour) * 60 + static_cast<int>(st.wMinute);
    return notif_layout::EvaluateNotificationSilence(
        appName, appId, exePath, cfg.notificationMutedApps, cfg.notificationDndEnabled,
        cfg.notificationQuietHoursEnabled, cfg.notificationQuietStartMin, cfg.notificationQuietEndMin, curMin,
        quietHoursOverridden);
}

constexpr int kMenuCmdOpen = 100;
constexpr int kMenuCmdPinToggle = 101;
constexpr int kMenuCmdOpenLocation = 102;
constexpr int kMenuCmdCloseApp = 103;
constexpr int kMenuCmdForceQuit = 104;
constexpr int kMenuCmdEmptyTrash = 105;
constexpr int kMenuCmdChooseIcon = 106;
constexpr int kMenuCmdResetIcon = 107;
constexpr int kMenuCmdOpenFolder = 108;
constexpr int kMenuCmdUninstall = 109;
constexpr int kMenuCmdMinimizeApp = 110;
constexpr int kMenuCmdMaximizeApp = 111;
constexpr int kMenuCmdRestoreApp = 112;
constexpr int kMenuCmdMusicPrev = 120;
constexpr int kMenuCmdMusicPlay = 121;
constexpr int kMenuCmdMusicNext = 122;
constexpr int kMenuCmdMusicOpenPlayer = 123;
constexpr int kMenuCmdMusicChooseApp = 124;
constexpr int kMenuCmdMusicCycleSkin = 125;
constexpr int kMenuCmdMusicCycleAccent = 126;
constexpr int kMenuCmdMusicCycleSize = 127;
constexpr int kMenuCmdMoveLeft = 130;
constexpr int kMenuCmdMoveRight = 131;
constexpr int kMenuCmdHideRightMod = 132;
constexpr int kMenuCmdChooseStackFolder = 133;
constexpr int kMenuCmdResetStackFolder = 134;
constexpr int kMenuCmdChooseModIcon = 135;
constexpr int kMenuCmdResetModIcon = 136;
constexpr int kMenuCmdWindowBase = 1000;

constexpr int kGlobalCmdSettings = 2000;
constexpr int kGlobalCmdStageManager = 2001;
constexpr int kGlobalCmdMenuBar = 2002;
constexpr int kGlobalCmdControlCenter = 2003;
constexpr int kGlobalCmdMissionControl = 2004;
constexpr int kGlobalCmdLaunchpad = 2005;
constexpr int kGlobalCmdTaskbarKeep = 2006;
constexpr int kGlobalCmdTaskbarAppBar = 2007;
constexpr int kGlobalCmdTaskbarHide = 2008;
constexpr int kGlobalCmdSmartHide = 2009;
constexpr int kGlobalCmdReload = 2010;
constexpr int kGlobalCmdExit = 2011;
constexpr int kGlobalCmdWidgets = 2012;
constexpr int kGlobalCmdNotifCenter = 2013;
constexpr int kGlobalCmdAddDockItem = 2014;
constexpr int kGlobalCmdDynamicIsland = 2015;
constexpr int kGlobalCmdSpotlight = 2016;
constexpr int kGlobalCmdQuickSearch = 2026;
constexpr int kGlobalCmdDesktopBoxes = 2017;
constexpr int kGlobalCmdDesktopIcons = 2018;
constexpr int kGlobalCmdRestoreRightMods = 2019;
constexpr int kGlobalCmdIPhoneMirror = 2020;
constexpr int kGlobalCmdWallpapers = 2021;
constexpr int kGlobalCmdCheckUpdates = 2022;
constexpr int kGlobalCmdShowUnpinned = 2023;
constexpr int kGlobalCmdHideOnMaximized = 2024;
constexpr int kGlobalCmdDockHideOnMaximized = 2025;
constexpr int kGlobalCmdOnboarding = 2027;
constexpr int kGlobalCmdUndoPin = 2028;
constexpr int kMenuCmdAddLaunchpadApp = 137;

constexpr uint32_t kSuiteMenuBar = 1u << 0;
constexpr uint32_t kSuiteIsland = 1u << 1;
constexpr uint32_t kSuiteHub = 1u << 2;
constexpr uint32_t kSuiteStage = 1u << 3;
constexpr uint32_t kSuiteWidgets = 1u << 4;
constexpr uint32_t kSuiteBoxes = 1u << 5;
constexpr uint32_t kSuiteNotif = 1u << 6;
constexpr uint32_t kSuiteWallpaper = 1u << 7;
constexpr uint32_t kSuiteHotkeys = 1u << 8;

float ComputeContainerThicknessDip(const DockConfig& cfg) {
    const float maxIcon = cfg.iconSize * cfg.magnification;
    return cfg.bottomMargin + cfg.paddingY * 2.0f + maxIcon + 116.0f;
}

TaskbarMode ParseTaskbarMode(const std::wstring& s) {
    if (s == L"hide") return TaskbarMode::Hide;
    if (s == L"appbar") return TaskbarMode::AppBar;
    return TaskbarMode::Keep;
}

bool IsExistingDirectoryPath(const std::wstring& target) {
    const std::wstring expanded = Str::ExpandEnv(target);
    if (expanded.size() < 2 || expanded[1] != L':') return false;
    const DWORD attr = GetFileAttributesW(expanded.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsBuiltinProceduralSlot(DockSlotKind k) {
    return k == DockSlotKind::Launchpad || k == DockSlotKind::Music || k == DockSlotKind::IPhoneMirror ||
           k == DockSlotKind::Tray || k == DockSlotKind::Power || k == DockSlotKind::Clock;
}

bool IsRightAnchorSlot(DockSlotKind k) {
    return k == DockSlotKind::Music || k == DockSlotKind::IPhoneMirror || k == DockSlotKind::Stack ||
           k == DockSlotKind::Tray || k == DockSlotKind::Power || k == DockSlotKind::Clock ||
           k == DockSlotKind::Trash;
}

bool IsDraggableSlot(DockSlotKind k) {
    return k == DockSlotKind::Pinned || k == DockSlotKind::Recent || IsRightAnchorSlot(k);
}

bool IsMessagingOrMailIdentity(const ResolvedAppIdentity& id) {
    const std::wstring hay =
        AppResolver::NormalizeLower(id.exePathLower + L"|" + id.aumidLower + L"|" + id.displayName + L"|" +
                                    id.canonicalKey);
    for (const wchar_t* kw :
         {L"weixin", L"wechat", L"微信", L"qq.exe", L"qqnt", L"qqsclauncher", L"qqlauncher", L"|qq",
          L"tim.exe", L"timsclauncher", L"telegram", L"discord", L"slack", L"teams", L"dingtalk", L"钉钉",
          L"feishu", L"lark", L"飞书", L"whatsapp", L"signal", L"thunderbird", L"outlook", L"hxoutlook",
          L"foxmail", L"mail", L"邮箱", L"douyin", L"抖音", L"bilibili", L"哔哩", L"aliim", L"aliworkbench",
          L"qianniu", L"千牛"}) {
        if (hay.find(kw) != std::wstring::npos) return true;
    }
    return false;
}

std::wstring RightModuleIdForSlot(DockSlotKind k) {
    switch (k) {
        case DockSlotKind::Music: return L"music";
        case DockSlotKind::IPhoneMirror: return L"iphone";
        case DockSlotKind::Stack: return L"downloads";
        case DockSlotKind::Tray: return L"tray";
        case DockSlotKind::Power: return L"power";
        case DockSlotKind::Clock: return L"clock";
        case DockSlotKind::Trash: return L"trash";
        default: return L"";
    }
}

bool AiProvidersChanged(const std::vector<AiQuotaProviderConfig>& a,
                        const std::vector<AiQuotaProviderConfig>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].enabled != b[i].enabled || a[i].endpoint != b[i].endpoint ||
            a[i].apiKey != b[i].apiKey || std::fabs(a[i].totalQuota - b[i].totalQuota) > 0.001 ||
            std::fabs(a[i].usedQuota - b[i].usedQuota) > 0.001 || a[i].unit != b[i].unit) {
            return true;
        }
    }
    return false;
}

bool WidgetsChanged(const std::vector<WidgetConfig>& a, const std::vector<WidgetConfig>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].type != b[i].type || a[i].size != b[i].size ||
            a[i].monitorId != b[i].monitorId || a[i].enabled != b[i].enabled ||
            a[i].transparent != b[i].transparent || a[i].stackId != b[i].stackId ||
            a[i].stackOrder != b[i].stackOrder || std::fabs(a[i].x - b[i].x) > 1.0f ||
            std::fabs(a[i].y - b[i].y) > 1.0f) {
            return true;
        }
    }
    return false;
}

bool EmailAccountsChanged(const std::vector<EmailAccountConfig>& a,
                          const std::vector<EmailAccountConfig>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].address != b[i].address || a[i].imapHost != b[i].imapHost ||
            a[i].imapPort != b[i].imapPort || a[i].authCode != b[i].authCode ||
            a[i].enabled != b[i].enabled || a[i].confirmed != b[i].confirmed) {
            return true;
        }
    }
    return false;
}

bool DesktopBoxesChanged(const std::vector<DesktopBoxConfig>& a,
                         const std::vector<DesktopBoxConfig>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].title != b[i].title || a[i].accent != b[i].accent ||
            a[i].pendingStorageRename != b[i].pendingStorageRename ||
            a[i].monitorId != b[i].monitorId ||
            a[i].collapsed != b[i].collapsed || a[i].enabled != b[i].enabled ||
            std::fabs(a[i].x - b[i].x) > 1.0f || std::fabs(a[i].y - b[i].y) > 1.0f ||
            std::fabs(a[i].width - b[i].width) > 1.0f || std::fabs(a[i].height - b[i].height) > 1.0f) {
            return true;
        }
    }
    return false;
}

void EnableRenderHwndHostBackdrop(HWND hwnd) {
    if (!hwnd) return;
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    const BOOL enableHostBackdrop = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableHostBackdrop,
                                        sizeof(enableHostBackdrop)))) {
        return;
    }

    struct AccentPolicy {
        int AccentState;
        int AccentFlags;
        uint32_t GradientColor;
        int AnimationId;
    };
    struct WinCompAttrData {
        int Attribute;
        PVOID Data;
        SIZE_T SizeOfData;
    };
    using SetWcaFn = BOOL(WINAPI*)(HWND, WinCompAttrData*);
    static SetWcaFn fn = []() -> SetWcaFn {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        return u32 ? reinterpret_cast<SetWcaFn>(GetProcAddress(u32, "SetWindowCompositionAttribute")) : nullptr;
    }();
    if (fn) {
        AccentPolicy policy{5 /* ACCENT_ENABLE_HOSTBACKDROP */, 2 /* 全窗口透传不画生硬外框 */, 0, 0};
        WinCompAttrData data{19 /* WCA_ACCENT_POLICY */, &policy, sizeof(policy)};
        fn(hwnd, &data);
    }
}

bool RegisterSessionChangeNotification(HWND hwnd) {
    if (!hwnd) return false;
    using FnWtsReg = BOOL(WINAPI*)(HWND, DWORD);
    static FnWtsReg fn = []() -> FnWtsReg {
        HMODULE mod = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<FnWtsReg>(GetProcAddress(mod, "WTSRegisterSessionNotification")) : nullptr;
    }();
    return fn && (fn(hwnd, 0 /* NOTIFY_FOR_THIS_SESSION */) != FALSE);
}

void UnregisterSessionChangeNotification(HWND hwnd) {
    if (!hwnd) return;
    using FnWtsUnreg = BOOL(WINAPI*)(HWND);
    static FnWtsUnreg fn = []() -> FnWtsUnreg {
        HMODULE mod = GetModuleHandleW(L"wtsapi32.dll");
        return mod ? reinterpret_cast<FnWtsUnreg>(GetProcAddress(mod, "WTSUnRegisterSessionNotification")) : nullptr;
    }();
    if (fn) fn(hwnd);
}

}  // namespace

DockWindow::~DockWindow() {
    m_updateChecker.BeginShutdown();
    m_trashImages.Cancel();
    m_shellCallbacksReady = false;
    m_closingDisplays = true;
    RetireSecondInstanceWake();
    // Stop holding the D2D device via the UI thread's TLS caches before
    // WinRT teardown. Releasing the last brush/device at TLS teardown
    // can stall driver shutdown. Include early return and failed startup.
    struct ClearRenderCaches {
        ~ClearRenderCaches() { LiquidGlass::ClearBrushCache(); }
    } clearRenderCaches;
#ifdef MACDOCK_INTERNAL_VERIFY
    if (m_internalProbe) {
        // Only the fixture's private save worker can have been started.
        ShutdownConfigSaveThread();
        return; // native HWND lifetime belongs to the isolated verifier
    }
#endif
    island_ipc::HostPipeServer::Instance().Stop();
    SystemAudio::ShutdownTelemetryWorker();
    m_doubleCtrl.Shutdown();
    m_fileIndex.Shutdown();
    m_bugService.Shutdown();
    m_clipboardService.Shutdown();
    m_desktopBoxes.ShutdownDissolve();
    ShutdownConfigSaveThread();
    StopAudioPulseWatch();
    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_powerSchemeNotify) {
        UnregisterPowerSettingNotification(m_powerSchemeNotify);
        m_powerSchemeNotify = nullptr;
    }
    if (m_wtsRegistered && m_renderHwnd) {
        UnregisterSessionChangeNotification(m_renderHwnd);
        m_wtsRegistered = false;
    }
    if (m_shellHookRegistered && m_renderHwnd) {
        DeregisterShellHookWindow(m_renderHwnd);
        m_shellHookRegistered = false;
    }
    m_iphoneMirror.StopEngine();
    m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0);
    m_hotkeys.ConfigureStageSwitcher(false, L"alt+tab");
    m_windowTracker.Stop();
    m_recycleBin.Unregister();
    m_stageManager.RestoreAllManagedWindows();
    ShutdownSecondaryDisplays();
    m_menuBar.Shutdown();
    m_taskbar.RestoreAll();
    RevokeExternalDropTarget();
    RemoveTrayIcon();
    if (m_inputHwnd) DestroyWindow(m_inputHwnd);
    if (m_renderHwnd) DestroyWindow(m_renderHwnd);
    Log::Shutdown();
}

void DockWindow::EnqueueConfigSave(const DockConfig& cfg) {
    std::unique_lock<std::mutex> lk(m_saveMutex);
    if (m_saveStop) {
        lk.unlock();
        SaveConfigSync(cfg);
        return;
    }
    m_pendingSaveConfig = cfg;
    ++m_saveEpoch;
    if (!m_saveThread.joinable()) {
        try {
            m_saveThread = std::thread([this, notifyHwnd = m_renderHwnd]() {
                struct ApartmentGuard {
                    bool inited = false;
                    ApartmentGuard() {
                        try {
                            winrt::init_apartment(winrt::apartment_type::multi_threaded);
                            inited = true;
                        } catch (...) {
                            // The request receives ERROR_NOT_READY below.
                        }
                    }
                    ~ApartmentGuard() {
                        if (inited) winrt::uninit_apartment();
                    }
                } apt;
                for (;;) {
                    std::unique_lock<std::mutex> ul(m_saveMutex);
                    m_saveCv.wait(ul, [this] { return m_saveStop || m_pendingSaveConfig.has_value(); });
                    if (!m_pendingSaveConfig) break;
                    auto next = std::move(*m_pendingSaveConfig);
                    m_pendingSaveConfig.reset();
                    const auto epoch = m_saveEpoch;
                    for (unsigned retry = 0; ; ++retry) {
                        // A synchronous edit may be attempting a commit while this
                        // ticket is backing off. Retire it only after a successful
                        // replacement, not on a refused or contended edit.
                        m_saveDoneCv.wait(ul, [this] { return !m_saveInFlight; });
                        if (epoch != m_saveEpoch) break;
                        m_saveInFlight = true;
                        const auto attempt = m_saveWarnings.Begin();
                        ul.unlock();
                        unsigned long error = ERROR_NOT_READY;
                        const bool saved = apt.inited && next.SaveWithStatus(error);
                        if (saved) m_saveWarnings.Saved(attempt,next);
                        ul.lock();
                        // A different revision or refused write requires an actionable warning.
                        const bool warn = !saved && epoch == m_saveEpoch &&
                                          (error != ERROR_BUSY || retry >= (m_saveStop ? 2u : 5u));
                        if (warn) {
                            ul.unlock();
                            // Keep exclusive write admission until publication, not a locked UI mutex.
                            PublishConfigSaveFailure(notifyHwnd, error, attempt, next);
                            ul.lock();
                        }
                        m_saveInFlight = false;
                        m_saveDoneCv.notify_all();
                        if (saved || warn || m_saveEpoch != epoch) break;
                        const bool draining = m_saveStop;
                        m_saveCv.wait_for(ul, std::chrono::milliseconds(8u << retry),
                            [this,epoch,draining] { return m_saveEpoch != epoch || draining != m_saveStop; });
                        if (m_saveEpoch != epoch) break;
                    }
                }
            });
        } catch (const std::system_error&) {
            m_pendingSaveConfig.reset();
            const auto attempt = m_saveWarnings.Begin();
            lk.unlock();
            PublishConfigSaveFailure(m_renderHwnd, ERROR_NOT_READY, attempt, cfg);
            return;
        }
    }
    lk.unlock();
    m_saveCv.notify_one();
}

void DockWindow::PublishConfigSaveFailure(HWND hwnd, unsigned long error,
                                          config_save_receipt::Warnings<DockConfig>::Ticket attempt,
                                          const DockConfig& cfg) {
    if (!hwnd) return;
    const auto receipt = m_saveWarnings.Failed(attempt,cfg);
    if (!PostMessageW(hwnd,kMsgConfigSaveFailed,error,static_cast<LPARAM>(receipt))) m_saveWarnings.Consume(receipt);
}

bool DockWindow::SaveConfigSync(const DockConfig& cfg) {
    unsigned long error = ERROR_BUSY;
    std::unique_lock<std::mutex> lk(m_saveMutex);
    const bool mayWrite=m_saveDoneCv.wait_for(lk, std::chrono::milliseconds(600),
                                             [this] { return !m_saveInFlight; });
    const auto attempt=m_saveWarnings.Begin();
    if (mayWrite) {
        const auto epoch = m_saveEpoch;
        m_saveInFlight = true;
        lk.unlock();
        // Neither disk I/O nor full snapshot comparisons hold m_saveMutex.
        const bool saved = cfg.SaveWithStatus(error);
        if (saved) m_saveWarnings.Saved(attempt,cfg);
        else PublishConfigSaveFailure(m_renderHwnd,error,attempt,cfg);
        lk.lock();
        if (saved && epoch == m_saveEpoch) {
            ++m_saveEpoch;
            m_pendingSaveConfig.reset();
        }
        m_saveInFlight = false;
        lk.unlock();
        m_saveDoneCv.notify_all();
        m_saveCv.notify_all();
        return saved;
    }
    lk.unlock();
    PublishConfigSaveFailure(m_renderHwnd,error,attempt,cfg);
    return false;
}

void DockWindow::ShutdownConfigSaveThread() {
    {
        std::lock_guard<std::mutex> lk(m_saveMutex);
        m_saveStop = true;
    }
    m_saveCv.notify_all();
    if (m_saveThread.joinable()) {
        m_saveThread.join();
    }
    m_saveWarnings.Clear();
}

void DockWindow::Create(HINSTANCE hInst, const DockConfig& config, WakeCallback onWake) {
    m_hInst = hInst;
    m_config = config;
    m_onWake = std::move(onWake);
    m_theme = Theme::Detect();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &DockWindow::RenderWndProc;
    wc.lpszClassName = kRenderClass;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = &DockWindow::InputWndProc;
    wc.lpszClassName = kInputClass;
    RegisterClassExW(&wc);

    // 关键跨进程穿透修复：DComp 渲染宿主窗口必须同时具备 WS_EX_LAYERED | WS_EX_TRANSPARENT，
    // 确保底托四周透明画布在 Win32 内核层 100% 穿透至下方外部软件窗口，仅由 m_inputHwnd 精确承接底托点击！
    m_renderHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
            WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kRenderClass, L"MacDock", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_renderHwnd) winrt::throw_last_error();

    // 输入捕获透明窗采用 WS_EX_LAYERED (alpha=1)，绝不使用无 Composition 目标的空 WS_EX_NOREDIRECTIONBITMAP
    m_inputHwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kInputClass, L"MacDockInput", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_inputHwnd) winrt::throw_last_error();
    SetLayeredWindowAttributes(m_inputHwnd, 0, 1, LWA_ALPHA);

    // 激活 DWM HostBackdrop 桌面/窗口像素透传，彻底修复深色系统下 Dock 毛玻璃变纯黑问题！
    EnableRenderHwndHostBackdrop(m_renderHwnd);

    // 注册 Win32 ShellHook 接收后台软件 FlashWindowEx (HSHELL_FLASH) 消息，触发 macOS 弹跳与红点提醒
    m_shellHookMsg = RegisterWindowMessageW(L"SHELLHOOK");
    m_secondInstanceWakeMsg = RegisterWindowMessageW(L"MacDock_SecondInstanceWake");
#if !defined(MACDOCK_INTERNAL_VERIFY) && !defined(MACDOCK_TEST_SOURCE_ROOT)
    if (m_secondInstanceWakeMsg && !instance_gate::Publish(m_inputHwnd))
        LOG(L"Single instance: wake marker unavailable");
#endif
    m_shellHookRegistered = (RegisterShellHookWindow(m_renderHwnd) != FALSE);

    // 启动主进程 <-> 独立灵动岛双向命名管道 IPC（单真源串行落盘 config.json + FIFO 无丢事件通道）
    island_ipc::HostPipeServer::Instance().Start(
        [this](const std::wstring& key, bool val) {
            {
                std::lock_guard<std::mutex> lk(m_islandPipeCmdMutex);
                m_pendingIslandBoolCmds.emplace_back(key, val);
            }
            if (m_renderHwnd && IsWindow(m_renderHwnd)) {
                PostMessageW(m_renderHwnd, kMsgIslandPipeCommand, 0, 0);
            }
        },
        [this](const std::wstring& key, const std::wstring& val) {
            {
                std::lock_guard<std::mutex> lk(m_islandPipeCmdMutex);
                m_pendingIslandStrCmds.emplace_back(key, val);
            }
            if (m_renderHwnd && IsWindow(m_renderHwnd)) {
                PostMessageW(m_renderHwnd, kMsgIslandPipeCommand, 0, 0);
            }
        });

    UpdateMonitorMetrics();

    m_gfx.Create();
    FontManager::Initialize(m_gfx.DWriteFactory(), m_config.useAppleFont, m_config.syncSystemAppleFont);
    m_comp.Initialize(m_renderHwnd, m_gfx);

    const auto& c = m_comp.GetCompositor();
    m_dockStage = c.CreateContainerVisual();
    m_plate.Initialize(m_comp);
    m_reflectionsLayer = c.CreateContainerVisual();
    m_reflectionClipGeo = c.CreateRoundedRectangleGeometry();
    m_reflectionsLayer.Clip(c.CreateGeometricClip(m_reflectionClipGeo));
    m_itemsLayer = c.CreateContainerVisual();
    m_dragLayer = c.CreateContainerVisual();
    const Theme initDockTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_effects.Initialize(m_comp, QueryMaxMonitorDpiScale(m_dpiScale), initDockTheme);
    m_effects.SetIndicatorStyle(m_config.indicatorStyle);
    m_tooltip.Initialize(m_comp, m_gfx, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_contextMenu.Initialize(hInst, m_comp, m_gfx);
    m_contextMenu.SetVisibilityCallback([this](bool vis, HWND menuHwnd, ContextMenuSource) {
        m_stageManager.SetMenuOverlayActive(vis, menuHwnd);
        Wake();
    });
    m_genie.Initialize(hInst, m_comp, m_gfx, [this]() { Wake(); });
    m_genie.SetDeviceLostCallback([this]() { HandleDeviceLost(); });
    m_genie.SetDockPosition(m_config.dockPosition);
    m_genie.SetDurationSec(m_config.genieDurationSec);

    m_wallpaperMgr.SetNotifyTarget(m_renderHwnd, kUpdateCheckMessage);
    m_iphoneMirror.Initialize(hInst, m_comp, m_gfx, {
        [this](const DockConfig& updated, bool persist) {
            DockConfig merged = m_config;
            merged.phoneMirrorTab = updated.phoneMirrorTab;
            merged.iphoneMirrorName = updated.iphoneMirrorName;
            merged.iphoneMirrorMode = updated.iphoneMirrorMode;
            merged.iphoneMirrorAutoCrop = updated.iphoneMirrorAutoCrop;
            merged.iphoneMirrorAutoFold = updated.iphoneMirrorAutoFold;
            merged.androidMirrorMode = updated.androidMirrorMode;
            merged.androidWirelessAddr = updated.androidWirelessAddr;
            merged.androidTurnScreenOff = updated.androidTurnScreenOff;
            merged.androidStayOnTop = updated.androidStayOnTop;
            merged.harmonyMirrorMode = updated.harmonyMirrorMode;
            merged.harmonyWirelessAddr = updated.harmonyWirelessAddr;
            merged.harmonyTurnScreenOff = updated.harmonyTurnScreenOff;
            merged.harmonyStayOnTop = updated.harmonyStayOnTop;
            ApplyLiveConfig(merged, persist);
        },
    });

    m_preview.Initialize(hInst, m_comp, m_gfx, {
        [this](HWND h) {
            DismissPreview(true);
            RestoreOrActivateWindow(h);
        },
        [this](HWND h) {
            DismissPreview(true);
            Launcher::CloseWindowGracefully(h);
            SetTimer(m_renderHwnd, kTimerWindowSync, 100, nullptr);
        },
        [this]() {
            // UX-13 + Item 8(a)：离开预览卡片时同时检查主屏与所有副屏 Dock 热区，交由 220ms 缓冲平滑判定
            POINT cur{};
            RECT inRc{};
            bool overAnyDock =
                m_inputHwnd && GetCursorPos(&cur) && GetWindowRect(m_inputHwnd, &inRc) && PtInRect(&inRc, cur);
            if (!overAnyDock && GetCursorPos(&cur)) {
                for (const auto& sd : m_secondaryDocks) {
                    if (sd && sd->IsPointInInteractiveZone(cur)) {
                        overAnyDock = true;
                        break;
                    }
                }
            }
            if (!overAnyDock) {
                if (m_dragPhase != DragPhase::Active && !m_extDropActive) {
                    m_pointerInside = false;
                    m_trackingLeave = false;
                }
                Wake();
            }
        },
    });

    m_musicPopup.Initialize(hInst, m_comp, m_gfx, m_mediaSession, {
        [this]() {
            // UX-13：同理交由 UpdateMusicPopupHover 240ms 缓冲关闭，跨越音乐图标与弹窗缝隙零闪退
            POINT cur{};
            RECT inRc{};
            const bool overInput =
                m_inputHwnd && GetCursorPos(&cur) && GetWindowRect(m_inputHwnd, &inRc) && PtInRect(&inRc, cur);
            if (!overInput) {
                if (m_dragPhase != DragPhase::Active && !m_extDropActive) {
                    m_pointerInside = false;
                    m_trackingLeave = false;
                }
                Wake();
            }
        },
        [this]() { RefreshMusicSlotIfChanged(); },
        [this]() { OpenAssociatedMusicPlayer(); },
    });

    m_trayPopup.Initialize(hInst, m_comp, m_gfx, {
        [this]() { ToggleControlPanel(ControlPanelMode::Wifi, -1); },
        [this]() { ToggleControlPanel(ControlPanelMode::Bluetooth, -1); },
        [this]() { ToggleControlCenter(); },
        [this]() { ToggleNotificationCenter(); },
        [this]() { ToggleNativeTaskbarTemporary(); },
        [this]() { return m_taskbar.IsSystemTaskbarHidden(); },
        [this](const std::wstring& pinKey) { return IsTrayAppPinned(pinKey); },
        [this](const std::wstring& pinKey) { TogglePinTrayApp(pinKey); },
        [this]() { return m_config.menuBarTrayCollapsed; },
        [this]() { SetTrayCollapsed(!m_config.menuBarTrayCollapsed); },
        [this]() {
            m_menuBar.RefreshStatus();
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->RefreshStatus();
            }
            m_windowTracker.Refresh();
            SyncRunningApps();
        },
    }, &m_contextMenu);

    m_stackPopup.Initialize(hInst, m_comp, m_gfx);
    m_calendarPopup.Initialize(hInst, m_comp, m_gfx);
    m_floatingTip.Initialize(hInst, m_gfx);

    m_settings.Initialize(hInst, m_comp, m_gfx, &m_wallpaperMgr, &m_updateChecker, &m_bugService, {
        [this](const DockConfig& updated, bool persist) { ApplyLiveConfig(updated, persist); },
        []() { Launcher::Launch(DockConfig::ConfigPath()); },
        [this]() {
            // Item 22：一键恢复全部默认设置（保留当前已生效系统自启与桌面收纳筐物理文件安全，立即全模块热刷新并原子落盘）
            DockConfig def = DockConfig::Defaults();
            // An explicit reset is still a transaction on this profile.
            // Retain its revision and stamps, not an unchecked factory write.
            def.runtimeRevision = m_config.runtimeRevision;
            def.runtimeIslandView = m_config.runtimeIslandView;
            def.lastAppliedAppVersion = m_config.lastAppliedAppVersion;
            def.onboardingSeenVersion = m_config.onboardingSeenVersion;
            def.launchAtLogin = AutoStart::IsEnabled(true);
            def.launchAtLoginConfigured = true;
            if (!SaveConfigSync(def)) return;
            FontManager::SetUseAppleFont(m_gfx.DWriteFactory(), def.useAppleFont);
            FontManager::ApplySystemWindowMetricsFont(false);
            SystemControl::SetDesktopIconsVisible(true);
            m_desktopIconHideRetries = 0;
            ReloadConfig(def);
            RefreshAllTypography();
            m_launchpad.SyncConfig(m_config, m_theme);
            m_notificationCenter.SyncQuickNote(m_config.quickNote);
            m_settings.SyncConfig(m_config);
        },
        [this]() { ToggleControlCenter(); },
        [this]() { ToggleNotificationCenter(); },
        [this]() { ToggleLaunchpad(); },
        [this]() { ToggleSpotlight(); },
        [this]() { ToggleMissionControl(); },
        [this]() { RestoreSystemTaskbarPermanent(); },
        [this]() { m_weatherService.RequestRefresh(m_config.weatherCity, true); },
        [this]() { ChooseAndAddDockItem(); },
        [this]() { ChoosePreferredMusicApp(); },
        [this]() { ResetPreferredMusicApp(); },
        [this](HWND settingsHwnd) {
            if (m_config.enableMinimizeAnim) {
                HMONITOR dstMon = m_monitor;
                int dstX = 0, dstY = 0;
                ResolveDockTargetForHwnd(settingsHwnd, dstMon, dstX, dstY);
                if (m_genie.MinimizeWindowWithGenie(settingsHwnd, dstX, dstY, dstMon)) {
                    Wake();
                } else {
                    ShowWindow(settingsHwnd, SW_MINIMIZE);
                }
            } else {
                ShowWindow(settingsHwnd, SW_MINIMIZE);
            }
        },
        // v3.3 / v3.4 扩展回调（从设置页点击「打开 iPhone 镜像控台并启动投屏」始终确保展开并启动，绝不反向关闭！）
        [this]() {
            m_trayPopup.Hide();
            m_spotlight.Hide();
            m_iphoneMirror.Show(m_config, m_monitor, m_dpiScale, m_theme);
        },
        [this]() { m_islandHub.RequestSyncNow(); },
        [this]() { m_updateChecker.CheckAsync(m_renderHwnd, kUpdateCheckMessage, true); },
        [this]() { m_updateChecker.DownloadAndUpgradeAsync(m_renderHwnd, kUpdateCheckMessage); },
        [this](int wpIdx) {
            if (m_wallpaperMgr.ApplyByIndex(wpIdx)) {
                m_config.wallpaperIndex = wpIdx;
                if (m_config.wallpaperMode == L"off") m_config.wallpaperMode = L"fixed";
                const auto entries = m_wallpaperMgr.EntriesMeta();
                if (wpIdx >= 0 && static_cast<size_t>(wpIdx) < entries.size()) {
                    m_config.fixedWallpaperPath = entries[wpIdx].path;
                }
                SaveConfigSync(m_config);
                m_settings.SyncConfig(m_config);
            }
        },
        [this]() {
            const int nextIdx = m_wallpaperMgr.NextWallpaper();
            if (nextIdx >= 0) {
                m_config.wallpaperIndex = nextIdx;
                if (m_config.wallpaperMode == L"off") m_config.wallpaperMode = L"fixed";
                const std::wstring curPath = m_wallpaperMgr.CurrentWallpaperPath();
                if (!curPath.empty()) m_config.fixedWallpaperPath = curPath;
                SaveConfigSync(m_config);
                m_settings.SyncConfig(m_config);
            }
        },
        [this]() { ImportWallpapersInteractive(); },
        [this]() {
            m_desktopBoxes.CreateNewBox(m_config);
            SaveConfigSync(m_config);
            if (!m_desktopBoxes.ActiveBoxCount()) ApplySuiteModules(kSuiteBoxes);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            // Persist a usable list before creating storage. Configure can suffix
            // colliding titles, so the move itself must still check live targets.
            if (!m_config.desktopBoxesEnabled || m_config.desktopBoxes.empty() || !m_desktopBoxes.ActiveBoxCount()) {
                auto prepared = m_config;
                prepared.desktopBoxesEnabled = true;
                if (prepared.desktopBoxes.empty()) {
                    const float width = std::max(640.f, static_cast<float>(m_monitorRightPx - m_monitorLeftPx) /
                                                        std::max(1.f, m_dpiScale));
                    prepared.desktopBoxes = DesktopBoxesWindow::DefaultBoxes(width);
                }
                if (!SaveConfigSync(prepared)) {
                    m_settings.SyncConfig(m_config);
                    return;
                }
                m_config.desktopBoxesEnabled = true;
                m_config.desktopBoxes = std::move(prepared.desktopBoxes);
                ApplySuiteModules(kSuiteBoxes);
            }
            size_t failed = 0;
            const size_t moved = m_desktopBoxes.AutoOrganizeDesktopFiles(m_config, failed);
            m_settings.SyncConfig(m_config);
            std::wstring msg = L"已将 " + std::to_wstring(moved) + L" 个项目移入桌面收纳筐。";
            if (failed) {
                msg += L"\n部分项目无法读取或移动。请检查桌面和收纳筐中的文件，关闭占用程序后重试。";
            } else if (!moved) {
                msg = L"当前桌面没有需要归类的散落文件。";
            }
            MessageBoxW(m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd, msg.c_str(),
                        L"桌面收纳筐智能归类", MB_OK | (failed ? MB_ICONWARNING : MB_ICONINFORMATION));
        },
        [this]() {
            HWND owner = m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd;
            const size_t imported = FontManager::ImportFontFilesInteractive(
                owner, m_gfx.DWriteFactory(), m_config.syncSystemAppleFont);
            if (imported > 0) {
                m_config.useAppleFont = true;
                SaveConfigSync(m_config);
                RefreshAllTypography();
                m_settings.SyncConfig(m_config);
                const std::wstring msg = L"已成功导入 " + std::to_wstring(imported) +
                                         L" 个字体文件并实时切换为苹果级排版！";
                MessageBoxW(owner, msg.c_str(), L"苹果字体导入成功", MB_OK | MB_ICONINFORMATION);
            }
        },
        [this]() {
            m_config.useAppleFont = false;
            m_config.syncSystemAppleFont = false;
            SaveConfigSync(m_config);
            FontManager::RestoreSystemDefaultFont();
            RefreshAllTypography();
            m_settings.SyncConfig(m_config);
            MessageBoxW(m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd,
                        L"已 100% 无损恢复 Windows 默认字体排版！", L"字体已还原",
                        MB_OK | MB_ICONINFORMATION);
        },
        [this]() {
            if (!m_launchpad.IsVisible()) ToggleLaunchpad();
            m_launchpad.PromptAndAddCustomApps();
            m_settings.SyncConfig(m_config);
        },
        [this](HWND ownerHwnd) {
            m_desktopWidgets.ChooseDocsMappedFolder(ownerHwnd ? ownerHwnd : m_renderHwnd);
        },
        [this]() {
            // #511: disabled boxes do not need windows, shell migration or icon loads.
            m_desktopBoxes.DissolveAllBoxesToDesktop(m_config);
        },
        [this]() {
            m_wallpaperMgr.ReloadDynamicWallpaper();
        },
        [this]() {
            return m_notificationFeed.KnownAppNames();
        },
        [this]() {
            ShowOnboardingGuide(1);
        },
        [this](const DockConfig& imported) { return ApplyLiveConfig(imported, true, true); },
        [this](const DockConfig& proposed) {
            auto failure = m_hotkeys.CommitSettings(m_config, proposed,
                [this](const DockConfig& updated) { return SaveConfigSync(updated); });
            if (failure.empty()) {
                ApplySuiteModules(kSuiteHotkeys);
                UpdateClipboardCaptureGate();
            }
            return failure;
        },
        [this]() { return m_hotkeys.RegistrationWarning(); },
    });

    m_bugService.Start(
        [this]() {
            if (m_renderHwnd && IsWindow(m_renderHwnd)) {
                PostMessageW(m_renderHwnd, kBugServiceMessage, 0, 0);
            }
        },
        [this](const BugReportEntry& item) {
            {
                std::lock_guard<std::mutex> lk(m_bugPushMutex);
                m_pendingBugPushes.push_back(item);
            }
            if (m_renderHwnd && IsWindow(m_renderHwnd)) {
                PostMessageW(m_renderHwnd, kBugNewPushMessage, 0, 0);
            }
        },
        [this](const BugReportEntry& item) {
            {
                std::lock_guard<std::mutex> lk(m_bugPushMutex);
                m_pendingMyBugReplies.push_back(item);
            }
            if (m_renderHwnd && IsWindow(m_renderHwnd)) {
                PostMessageW(m_renderHwnd, kBugMyReplyPushMessage, 0, 0);
            }
        });

    m_taskbar.Initialize(hInst, m_inputHwnd);
    m_stageManager.Initialize(hInst, m_comp, m_gfx, [this]() { Wake(); });
    m_snapPopup.Initialize(hInst, m_comp, m_gfx, [this](HWND target, int tileMode) {
        const auto proof = Launcher::CurrentWindowKey(target);
        if (!proof || InputSuppressed() || !m_config.enableSnapHotkeys ||
            Launcher::IsElevatedWindow(target) || GetForegroundWindow() != target) return;
        m_stageManager.RegisterSnappedWindowExempt(target);
        if (InputSuppressed() || GetForegroundWindow() != target ||
            !activation_policy::Same(proof, Launcher::CurrentWindowKey(target))) return;
        Launcher::TileWindow(target, tileMode);
        SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
    });
    m_stageSwitcher.Initialize(hInst, m_comp, m_gfx, [this](const TrackedApp& chosen) {
        if (chosen.windows.empty() || !chosen.windows.front().IsCurrent() || HotkeyInputSuppressed()) return;
        auto fallbackActivate = [&]() {
            // Item 6 修复：先以非激活方式恢复副窗口（逆序），最后激活主窗口 chosen.windows[0]，避免主窗被副窗或置顶微信抢回！
            for (size_t idx = chosen.windows.size(); idx > 1; --idx) {
                HWND sub = chosen.windows[idx - 1].hwnd;
                if (sub && chosen.windows[idx - 1].IsCurrent() && IsIconic(sub)) {
                    ShowWindowAsync(sub, SW_SHOWNOACTIVATE);
                }
            }
            if (chosen.windows.front().IsCurrent() && !HotkeyInputSuppressed()) {
                RestoreOrActivateWindow(chosen.windows.front().hwnd, 0, 0, nullptr, chosen.key);
            }
        };
        if (m_config.stageManagerEnabled) {
            m_stageManager.UpdateApps(m_windowTracker.Apps());
            if (!chosen.windows.front().IsCurrent() || HotkeyInputSuppressed()) return;
            if (!m_stageManager.ActivateAppGroup(chosen.key, false, /*skipFlyAnim=*/true, chosen.windows.front().hwnd)) {
                fallbackActivate();
            }
        } else {
            fallbackActivate();
        }
    });

    m_spotlight.Initialize(hInst, m_comp, m_gfx, {
        [this]() { ToggleStageManager(); },
        [this]() {
            ApplyTheme(!m_theme.dark ? Theme::Dark(m_theme.transparency) : Theme::Light(m_theme.transparency));
        },
        [this]() { ToggleDesktopIcons(); },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale); },
        [this]() { ToggleLaunchpad(); },
    });

    m_menuBar.Initialize(hInst, m_comp, m_gfx, m_contextMenu, MakeMenuBarCallbacks());

    m_controlCenter.Initialize(hInst, m_comp, m_gfx, m_mediaSession, {
        [this]() { ToggleStageManager(); },
        [this]() {
            m_config.smartHide = !m_config.smartHide;
            SaveConfigSync(m_config);
            CheckOcclusion();
            m_settings.SyncConfig(m_config);
            Wake();
        },
        [this]() { ToggleNativeTaskbarTemporary(); },
        [this]() { ToggleDesktopBoxes(); },
        [this]() {
            m_config.desktopWidgetsEnabled = !m_config.desktopWidgetsEnabled;
            SaveConfigSync(m_config);
            ApplySuiteModules();
            m_settings.SyncConfig(m_config);
        },
        [this]() { ToggleDesktopIcons(); },
        [this](bool dark) {
            ApplyTheme(dark ? Theme::Dark(m_theme.transparency) : Theme::Light(m_theme.transparency));
        },
        [this]() { OpenAssociatedMusicPlayer(); },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 2); },
        [this]() {
            m_menuBar.RefreshStatus(true);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->RefreshStatus(true);
            }
            m_desktopWidgets.RefreshBatteryWidgets();
        },
        [this](float vol, bool muted) {
            m_menuBar.SyncVolumeState(vol, muted);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->SyncVolumeState(vol, muted);
            }
        },
    });

    m_missionControl.Initialize(hInst, m_comp, m_gfx, {
        [](HWND h) { Launcher::ActivateWindow(h); },
        [this](HWND h) {
            Launcher::CloseWindowGracefully(h);
            SetTimer(m_renderHwnd, kTimerWindowSync, 100, nullptr);
        },
        [this]() { ToggleStageManager(); },
        [this]() { return m_config.stageManagerEnabled; },
    });

    m_launchpad.Initialize(hInst, m_comp, m_gfx, m_contextMenu, {
        [this](const std::wstring& target,const std::wstring& args) { return IsTargetPinned(target,&args); },
        [this](const DockItemConfig& cfg) { return TogglePinFromLaunchpad(cfg); },
        [this](bool windowed) {
            m_config.launchpadWindowed = windowed;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](bool dualPane) {
            m_config.launchpadDualPane = dualPane;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](bool hideAppNames) {
            m_config.launchpadHideAppNames = hideAppNames;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& targetLower) {
            if (!targetLower.empty() &&
                std::find(m_config.launchpadHiddenApps.begin(), m_config.launchpadHiddenApps.end(),
                          targetLower) == m_config.launchpadHiddenApps.end()) {
                m_config.launchpadHiddenApps.push_back(targetLower);
                SaveConfigSync(m_config);
                m_settings.SyncConfig(m_config);
            }
        },
        [this]() {
            m_config.launchpadHiddenApps.clear();
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& targetLower, const std::wstring& category) {
            if (targetLower.empty()) return;
            if (category.empty()) m_config.launchpadAppCategories.erase(targetLower);
            else m_config.launchpadAppCategories[targetLower] = category;
            SaveConfigSync(m_config);
        },
        [this](const std::wstring& targetLower) {
            if (!targetLower.empty()) {
                spotlight_catalog::RecordUse(m_config.launchpadUseCounts,targetLower);
                SaveConfigSync(m_config);
            }
        },
        [this]() { Wake(); },
        [this](const std::wstring& glassStyle, float opacity, float blur, float wDip, float hDip) {
            m_config.launchpadGlassStyle = glassStyle;
            m_config.launchpadGlassOpacity = opacity;
            m_config.launchpadBlurRadius = blur;
            m_config.launchpadWidthDip = wDip;
            m_config.launchpadHeightDip = hDip;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::vector<std::wstring>& hiddenTargets) {
            m_config.launchpadHiddenApps = hiddenTargets;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::vector<DockItemConfig>& customApps) {
            m_config.launchpadCustomApps = customApps;
            SaveConfigSync(m_config);
            m_spotlight.InvalidateIndex();
            m_settings.SyncConfig(m_config);
        },
    });

    m_notificationCenter.Initialize(
        hInst, m_comp, m_gfx, m_notificationFeed,
        [this](const std::wstring& note) {
            m_config.quickNote = note;
            EnqueueConfigSave(m_config);
            m_desktopWidgets.SyncQuickNote(note);
            m_settings.SyncConfig(m_config);
        },
        [this](const SystemNotificationItem& item) { ActivateNotificationSource(item); },
        [this]() { Wake(); },
        [this](const SystemNotificationItem& notif) -> IconBitmap {
            // L0 零阻塞内存快查：优先复用 Dock 已缓存高清图标 -> 后台托盘图标 -> macOS 原生系统图标 -> MacDock 本体图标
            const std::wstring exeLow = AppResolver::NormalizeLower(notif.exePath);
            for (const auto& it : m_items) {
                if (!it || it->kind == DockSlotKind::Separator || it->bitmap.Empty()) continue;
                if ((!exeLow.empty() && AppResolver::Matches(it->identity, exeLow, L"", notif.appName)) ||
                    AppResolver::MatchesNotificationApp(it->identity, notif.appName, notif.appId)) {
                    return it->bitmap;
                }
            }
            auto tryTrayList = [&](const std::vector<BackgroundTrayApp>& list) -> IconBitmap {
                for (const auto& bg : list) {
                    if (bg.colorIcon.Empty()) continue;
                    const std::wstring bgExeLow = AppResolver::NormalizeLower(bg.exePath);
                    if ((!exeLow.empty() && !bgExeLow.empty() && exeLow == bgExeLow) ||
                        (!notif.appId.empty() && !bg.pinKey.empty() &&
                         AppResolver::CanonicalAppKey(notif.appId) == AppResolver::CanonicalAppKey(bg.pinKey)) ||
                        (!notif.appName.empty() && !bg.name.empty() &&
                         _wcsicmp(notif.appName.c_str(), bg.name.c_str()) == 0)) {
                        return bg.colorIcon;
                    }
                }
                return {};
            };
            if (auto bmp = tryTrayList(m_menuBar.BackgroundApps()); !bmp.Empty()) return bmp;
            if (auto bmp = tryTrayList(TrayBridge::GetCachedBackgroundApps()); !bmp.Empty()) return bmp;

            const std::wstring targetProbe = !notif.exePath.empty() ? notif.exePath : notif.appId;
            if (auto macBmp = MacAppIcons::TryRenderForTarget(targetProbe, notif.appName, 96); !macBmp.Empty()) {
                return macBmp;
            }
            if (AppResolver::CanonicalAppKey(notif.appId) == L"macdock" ||
                AppResolver::CanonicalAppKey(notif.appName) == L"macdock" ||
                notif.launchUri.rfind(L"macdock://", 0) == 0) {
                wchar_t selfPath[MAX_PATH]{};
                if (GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath)) > 0) {
                    if (auto selfBmp = IconExtractor::Extract(selfPath, 96); !selfBmp.Empty()) {
                        return selfBmp;
                    }
                }
            }
            return {};
        });
    m_notificationCenter.SetSilenceCallbacks(
        [this]() {
            // 模块7 #3：若当前正处于定时静默时段且手动免打扰未开，点击「静默时段中」立刻临时解除本次静默（时段结束后自动复原）
            const auto rawSil = EvaluateCurrentNotifSilence(m_config, L"", L"", L"", false);
            if (!m_config.notificationDndEnabled && rawSil.quietHoursActive && !m_quietHoursManuallyOverridden) {
                m_quietHoursManuallyOverridden = true;
            } else {
                m_config.notificationDndEnabled = !m_config.notificationDndEnabled;
                if (m_config.notificationDndEnabled) {
                    m_quietHoursManuallyOverridden = false;
                }
                SaveConfigSync(m_config);
            }
            ApplySuiteModules(kSuiteNotif);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& appName) {
            const std::wstring clean = Str::Trim(appName);
            if (clean.empty()) return;
            if (!notif_layout::MatchesMutedNotificationApp(clean, clean, clean, m_config.notificationMutedApps)) {
                m_config.notificationMutedApps.push_back(clean);
                SaveConfigSync(m_config);
                ApplySuiteModules(kSuiteNotif);
                m_settings.SyncConfig(m_config);
            }
            m_menuBar.ClearTrayAppAttention(clean, clean);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->ClearTrayAppAttention(clean, clean);
            }
            for (auto& entryPtr : m_items) {
                if (entryPtr && entryPtr->needsAttention &&
                    AppResolver::MatchesNotificationApp(entryPtr->identity, clean, clean)) {
                    ClearAttentionForItem(*entryPtr);
                }
            }
        });

    m_clipboardService.Initialize(hInst, [this]() {
        m_desktopWidgets.RefreshClipboardWidgets();
        m_quickSearch.NotifyClipboardChanged();
    });
    UpdateClipboardCaptureGate();

    m_quickSearch.Initialize(hInst, m_comp, m_gfx, &m_fileIndex, &m_clipboardService, {
        [this]() { m_doubleCtrl.ResetState(); },
    });
    m_doubleCtrl.Initialize(hInst, [this]() { ToggleQuickSearch(); },
                            [this](DWORD time) { m_quickSearch.OnPendingEscape(time); });

    m_desktopWidgets.Initialize(hInst, m_comp, m_gfx, m_weatherService, m_mediaSession, m_contextMenu, {
        [this](const std::wstring& id, float xDip, float yDip, const std::wstring& monitorId) {
            std::wstring movedStackId;
            for (auto& w : m_config.widgets) {
                if (w.id == id) {
                    w.x = xDip;
                    w.y = yDip;
                    w.monitorId = monitorId;
                    movedStackId = w.stackId;
                    break;
                }
            }
            if (!movedStackId.empty()) {
                for (auto& w : m_config.widgets) {
                    if (w.stackId == movedStackId) {
                        w.x = xDip;
                        w.y = yDip;
                        w.monitorId = monitorId;
                    }
                }
            }
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& srcId, const std::wstring& dstId) {
            // 将拖拽源小组件合并进目标小组件的堆叠组 (Widget Stack)
            std::wstring targetStack;
            std::wstring targetMonitorId;
            std::wstring targetSize;
            float anchorX = 36.0f;
            float anchorY = 56.0f;
            int maxOrder = 0;
            for (auto& w : m_config.widgets) {
                if (w.id == dstId) {
                    if (w.stackId.empty()) {
                        w.stackId = L"stack_" + w.id;
                        w.stackOrder = 0;
                    }
                    targetStack = w.stackId;
                    targetMonitorId = w.monitorId;
                    targetSize = w.size;
                    anchorX = w.x;
                    anchorY = w.y;
                    break;
                }
            }
            if (targetStack.empty()) return;
            for (const auto& w : m_config.widgets) {
                if (w.stackId == targetStack) maxOrder = std::max(maxOrder, w.stackOrder + 1);
            }
            std::wstring oldSrcStack;
            for (const auto& w : m_config.widgets) {
                if (w.id == srcId) {
                    oldSrcStack = w.stackId;
                    break;
                }
            }
            for (auto& w : m_config.widgets) {
                if (w.id == srcId || (!oldSrcStack.empty() && w.stackId == oldSrcStack)) {
                    w.stackId = targetStack;
                    w.stackOrder = maxOrder++;
                    w.x = anchorX;
                    w.y = anchorY;
                    w.monitorId = targetMonitorId;
                    if (!targetSize.empty()) w.size = targetSize;
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules();
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& id) {
            for (auto& w : m_config.widgets) {
                if (w.id == id) {
                    w.stackId.clear();
                    w.stackOrder = 0;
                    w.x += 34.0f;
                    w.y += 28.0f;
                    break;
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules();
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& stackId) {
            int offset = 0;
            for (auto& w : m_config.widgets) {
                if (w.stackId == stackId) {
                    w.stackId.clear();
                    w.stackOrder = 0;
                    w.x += offset * 28.0f;
                    w.y += offset * 24.0f;
                    ++offset;
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules();
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& id) {
            for (auto& w : m_config.widgets) {
                if (w.id == id) {
                    w.enabled = false;
                    break;
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules();
            m_settings.SyncConfig(m_config);
        },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 4); },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 2); },
        [this](const std::wstring& note) {
            m_config.quickNote = note;
            EnqueueConfigSave(m_config);
            m_notificationCenter.SyncQuickNote(note);
            m_settings.SyncConfig(m_config);
        },
        [this]() { OpenAssociatedMusicPlayer(); },
        [this](const std::wstring& newFolder) {
            m_config.docWidgetFolderPath = newFolder;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            MONITORINFO mi{sizeof(mi)};
            float wkL = 0.0f, wkT = 36.0f, wkR = 1920.0f, wkB = 980.0f;
            if (m_monitor && GetMonitorInfoW(m_monitor, &mi)) {
                wkL = static_cast<float>(mi.rcWork.left - mi.rcMonitor.left) / m_dpiScale;
                wkT = static_cast<float>(mi.rcWork.top - mi.rcMonitor.top) / m_dpiScale;
                wkR = static_cast<float>(mi.rcWork.right - mi.rcMonitor.left) / m_dpiScale;
                wkB = static_cast<float>(mi.rcWork.bottom - mi.rcMonitor.top) / m_dpiScale;
            }
            if (!widget_layout::AutoArrangeWidgets(m_config.widgets, wkL, wkT, wkR, wkB, true, 16.0f, 20.0f)) {
                MessageBoxW(m_renderHwnd, L"当前工作区放不下所有组件，已保留原布局。请缩小、堆叠或减少组件后重试。",
                            L"无法自动整理", MB_OK | MB_ICONINFORMATION);
                return;
            }
            for (auto& w : m_config.widgets) {
                if (w.enabled) w.monitorId.clear();
            }
            EnqueueConfigSave(m_config);
            ApplySuiteModules(kSuiteWidgets);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            m_menuBar.RefreshStatus();
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->RefreshStatus();
            }
            if (m_controlCenter.IsVisible()) {
                m_controlCenter.RefreshBatteryState();
            }
        },
        [this](const std::wstring& newCity) {
            m_config.weatherCity = newCity;
            SaveConfigSync(m_config);
            m_weatherService.RequestRefresh(m_config.weatherCity, true);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& wid, bool toggleGlobal) {
            if (toggleGlobal) {
                m_config.widgetTransparent = !m_config.widgetTransparent;
                if (!m_config.widgetTransparent && m_config.widgetOpacity < 0.02f) {
                    m_config.widgetOpacity = 0.36f;
                }
            } else {
                for (auto& w : m_config.widgets) {
                    if (w.id == wid) {
                        w.transparent = !w.transparent;
                        break;
                    }
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules(kSuiteWidgets);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& wid, const std::wstring& newSize) {
            const std::wstring normSz = widget_layout::NormalizeWidgetSize(newSize);
            std::wstring stackId;
            for (auto& w : m_config.widgets) {
                if (w.id == wid) {
                    w.size = normSz;
                    stackId = w.stackId;
                    break;
                }
            }
            if (!stackId.empty()) {
                for (auto& w : m_config.widgets) {
                    if (w.stackId == stackId) {
                        w.size = normSz;
                    }
                }
            }
            SaveConfigSync(m_config);
            ApplySuiteModules(kSuiteWidgets);
            m_settings.SyncConfig(m_config);
        },
    }, &m_clipboardService);

    m_desktopBoxes.Initialize(hInst, m_comp, m_gfx, m_contextMenu, {
        [this](const std::vector<DesktopBoxConfig>& boxes, const std::wstring& addedId) {
            basket::MergeCurrent(m_config.desktopBoxes, boxes, addedId);
            EnqueueConfigSave(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 4); },
        [this](const std::vector<basket::Request>& removed, size_t failed) {
            // Only remove matching successful identities, not a stale copy of the full config.
            if (basket::RemoveCompleted(m_config.desktopBoxes, removed)) {
                if (m_config.desktopBoxes.empty()) m_config.desktopBoxesEnabled = false;
                EnqueueConfigSave(m_config);
                m_settings.SyncConfig(m_config);
            }
            if (failed) {
                SystemNotificationItem notice;
                notice.appId = L"macdock";
                notice.appName = L"MacDock";
                notice.title = std::to_wstring(failed) + L" 个收纳筐未能解散";
                notice.body = L"已保留配置。部分文件可能已移回桌面。请检查两处文件，等待文件操作结束并解除占用后重试。";
                m_notificationFeed.RecordHistoryItem(notice);
                if (m_config.showNotificationBanners && Str::EnvVar(L"MACDOCK_TEST_BOXES") != L"1") {
                    m_notificationCenter.ShowBanner(notice, m_monitor, m_dpiScale, m_theme);
                }
            }
        },
        [this](const std::wstring& usageKeyLower) {
            if (usageKeyLower.empty()) return;
            spotlight_catalog::RecordUse(m_config.launchpadUseCounts,usageKeyLower);
            EnqueueConfigSave(m_config);
        },
        [this](const std::vector<DesktopBoxConfig>& targets) {
            if (!m_config.desktopBoxesEnabled || targets.empty() || m_closingDisplays ||
                m_sessionLocked || m_systemSleeping || !m_displayAvailable) return false;
            const auto& boxes = m_config.desktopBoxes;
            for (const auto& t : targets) {
                const auto matchesId = [&](const auto& c) { return c.id == t.id; };
                const auto saved = std::find_if(boxes.begin(), boxes.end(), matchesId);
                if (t.id.empty() || t.title.empty() || saved == boxes.end() || saved->title != t.title ||
                    std::count_if(boxes.begin(), boxes.end(), matchesId) != 1) return false;
            }
            return SaveConfigSync(m_config);
        },
        [this](const DesktopBoxConfig& before, const std::wstring& title, const std::wstring& ticket) {
            if (title.empty() || before.id.empty() || !m_config.desktopBoxesEnabled ||
                m_closingDisplays || m_sessionLocked || m_systemSleeping || !m_displayAvailable) return false;
            auto prepared = m_config;
            const auto matchesId = [&](const auto& b) { return b.id == before.id; };
            auto& boxes = prepared.desktopBoxes;
            const auto row = std::find_if(boxes.begin(), boxes.end(), matchesId);
            if (row == boxes.end() || row->title != before.title ||
                std::count_if(boxes.begin(), boxes.end(), matchesId) != 1) return false;
            row->title = title;
            row->pendingStorageRename = ticket;
            if (!SaveConfigSync(prepared)) return false;
            if (ticket.empty()) m_config.desktopBoxes = std::move(prepared.desktopBoxes);
            return true;
        },
    });

    m_hotkeys.Initialize(m_renderHwnd, [this](HotkeyAction act) { HandleHotkeyAction(act); });

    m_dockStage.Children().InsertAtTop(m_plate.Root());
    m_dockStage.Children().InsertAtTop(m_reflectionsLayer);
    m_dockStage.Children().InsertAtTop(m_itemsLayer);
    m_dockStage.Children().InsertAtTop(m_dragLayer);

    m_comp.Root().Children().InsertAtTop(m_dockStage);
    m_comp.Root().Children().InsertAtTop(m_effects.Root());
    m_comp.Root().Children().InsertAtTop(m_tooltip.Root());

    m_recycleBin.Register(m_renderHwnd, kRecycleMessage, kRecycleReady);
    RegisterExternalDropTarget();

    // #501: begin reversible, nonblocking shell takeover once the renderer
    // is ready and before our first windows, settings and startup enumeration.
    const bool bootHide = ParseTaskbarMode(m_config.taskbarMode) == TaskbarMode::Hide;
    if (bootHide && m_displayAvailable) m_taskbar.PrepareHiddenStartup();
    LOG(L"BootGuard: surfaces ready at %llu ms; hide requested=%d, Explorer tray present=%d",
        GetTickCount64(), bootHide ? 1 : 0, FindWindowW(L"Shell_TrayWnd", nullptr) ? 1 : 0);
    if (m_displayAvailable) {
        ShowWindow(m_renderHwnd, SW_SHOWNOACTIVATE);
        // The first complete layout positions the hidden input before it can receive hits.
    }

    FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
    RebuildVisuals();

    // Windows and the installer own the current login choice. An earlier
    // backup (or a portable copy) must not re-register an explicitly disabled
    // task, remove another installation's task, or trigger UAC during startup.
    {
        wchar_t instTag[32]{};
        wchar_t dataDirTag[64]{};
        const bool isTestSandbox =
            (GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", instTag, ARRAYSIZE(instTag)) != 0) ||
            (GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", dataDirTag, ARRAYSIZE(dataDirTag)) != 0);
        if (!isTestSandbox) {
            const bool sysAuto = AutoStart::IsEnabled(true);
            if (!m_config.launchAtLoginConfigured || m_config.launchAtLogin != sysAuto) {
                m_config.launchAtLogin = sysAuto;
                m_config.launchAtLoginConfigured = true;
                EnqueueConfigSave(m_config);
            }
        }
    }

    // Item 8 核心修复（图3）：开机自启时若 Explorer 桌面壳层 (Shell_TrayWnd / Progman / SHELLDLL_DefView / SysListView32)
    // 尚未完全就绪，先仅启动非桌面侵入的核心 UI（程序坞 + 顶部菜单栏 + 灵动岛），延后桌面 Z-Order 锚定、壁纸接管、
    // 工作区 SPI_SETWORKAREA 及 0x7402 桌面图标隐藏，待桌面壳层就绪后再平滑挂载并自愈刷新壁纸/右键层！
    m_bootShellReady = IsExplorerDesktopShellReady();
    LOG(L"BootGuard: shell probe at %llu ms; desktop ready=%d", GetTickCount64(), m_bootShellReady ? 1 : 0);
    m_bootShellWaitTicks = 0;
    if (m_bootShellReady) {
        ApplySuiteModules();
        ApplyTaskbarMode();
    } else {
        LOG(L"BootGuard: Explorer desktop shell not ready yet; deferring desktop layers & work-area mutation...");
        ApplySuiteModules(kSuiteMenuBar | kSuiteIsland | kSuiteHub | kSuiteNotif | kSuiteHotkeys);
        // BUG-15：在 Win10 IoT LTSC 等延迟或精简桌面视图环境下，只要 Shell_TrayWnd 已存在即先行接管隐藏任务栏，无需干等 12.25s！
        if (ParseTaskbarMode(m_config.taskbarMode) == TaskbarMode::Hide) {
            if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr); primary && !IsHungAppWindow(primary)) {
                ApplyTaskbarMode();
            }
        }
        SetTimer(m_renderHwnd, kTimerBootShellReady, 350, nullptr);
    }

    m_mediaSession.RequestRefresh();
    m_notificationFeed.RequestRefresh();
    // UX-09：启动时后台预热显示器硬件亮度能力探测（WMI/DDC），确保首次打开控制中心即有亮度滑块且无高度跳变
    {
        HMONITOR initMon = m_monitor;
        std::thread([initMon]() {
            float dummyBri = 0.75f;
            SystemControl::QueryHardwareBrightness(initMon, dummyBri);
        }).detach();
    }

    m_windowTracker.Start(m_renderHwnd, kWindowEventMessage);
    SyncRunningApps();

    SetTimer(m_renderHwnd, kTimerOcclusion, 220, nullptr);
    SetTimer(m_renderHwnd, kTimerSnapHover, 220, nullptr);
    // 冷启动 1.4 秒后在后台低优先级预扫描启动台应用列表与首屏图标，实现首次打开启动台 0ms 瞬开零掉帧
    SetTimer(m_renderHwnd, kTimerLpPrewarm, 1400, nullptr);
    // Item 20：新下载或版本升级时在启动 1.2 秒后非阻塞弹出一次性引导弹窗（自动化测试实例自动跳过）
    m_onboarding.Initialize(hInst, m_comp, m_gfx, [this](bool openSettings) {
        if (m_config.onboardingSeenVersion != kMacDockVersionStr) {
            m_config.onboardingSeenVersion = kMacDockVersionStr;
            m_config.runtimeStartupOnboardingMode = 0;
            SaveConfigSync(m_config);
            if (m_settings.IsVisible()) m_settings.SyncConfig(m_config);
        }
        if (openSettings) {
            m_settings.Show(m_config, m_theme, m_dpiScale, 0);
        }
    });
    if (m_config.runtimeStartupOnboardingMode != 0) {
        wchar_t instTag[32]{};
        if (GetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", instTag, ARRAYSIZE(instTag)) == 0) {
            m_onboardingDeferCount = 0;
            SetTimer(m_renderHwnd, kTimerOnboarding, 1200, nullptr);
        }
    }
    // 监听 Windows 节能模式与电源计划切换，插拔电源或开关节能模式时瞬间热切换毛玻璃、清透降级态与三端电池状态（杜绝变黑！）
    m_powerNotify = RegisterPowerSettingNotification(m_renderHwnd, &GUID_POWER_SAVING_STATUS,
                                                     DEVICE_NOTIFY_WINDOW_HANDLE);
    m_powerSchemeNotify = RegisterPowerSettingNotification(m_renderHwnd, &GUID_POWERSCHEME_PERSONALITY,
                                                           DEVICE_NOTIFY_WINDOW_HANDLE);
    // 监听锁屏 / 解锁会话切换，锁屏或解锁瞬间立即清空低级键盘钩子 Win 修饰键缓存，杜绝解锁后按 1-9 / 输入法选词误触 Dock！
    m_wtsRegistered = RegisterSessionChangeNotification(m_renderHwnd);
    // 开机自启动时严格恢复用户持久化的「隐藏桌面图标」偏好（仅在 Explorer 桌面壳就绪后安全发送 0x7402，杜绝图3黑屏/右键无响应）
    if (m_bootShellReady && m_config.hideDesktopIcons) {
        if (!SystemControl::SetDesktopIconsVisible(false)) {
            m_desktopIconHideRetries = 24;
        } else {
            m_desktopIconHideRetries = 6;
        }
    }
    CreateTrayIcon();
    try {
        StartAudioPulseWatch();
    } catch (const std::exception&) {
        LOG(L"Audio hints are unavailable; continuing with the regular notification feed.");
    }
    m_shellCallbacksReady = true;
    if (m_secondInstanceWakePending && !m_closingDisplays) {
        m_secondInstanceWakePending=false;
        HandleSecondInstanceWake();
    }
    if (m_shellRebindPending) QueueExplorerRebind();
    if (m_displayRefreshPending) {
        m_displayRefreshPending = false;
        PostMessageW(m_renderHwnd, WM_DISPLAYCHANGE, 0, 0);
    }
    Wake();
}

// This worker owns only a cancellable watch. Neither a delayed audio provider
// nor its COM cleanup can block destruction of the render window.
void DockWindow::StartAudioPulseWatch() {
#ifdef MACDOCK_INTERNAL_VERIFY
    return;  // no audio providers on the offline entry
#else
    if (m_audioPulseWatch || !m_renderHwnd || m_closingDisplays) return;
    struct Job {
        std::shared_ptr<audio_pulse::Watch> watch;
        HWND window;
        DWORD thread;
    };
    auto execute = [](PTP_CALLBACK_INSTANCE instance, void* raw) noexcept {
        const std::unique_ptr<Job> job(static_cast<Job*>(raw));
        if (instance) CallbackMayRunLong(instance);
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) {
            OutputDebugStringW(L"MacDock: notification audio monitor unavailable.\n");
            return;
        }
        bool reported = false;
        try {
            std::uint64_t epoch = 0;
            while (job->watch->Next(epoch)) {
                try {
                    const auto events = SystemAudio::PollBackgroundMessagingAudioPulses();
                    reported = false;
                    if (events.empty()) continue;
                    job->watch->Publish(epoch, [&](std::uintptr_t ticket) {
                        DWORD pid = 0;
                        return GetWindowThreadProcessId(job->window, &pid) == job->thread &&
                               pid == GetCurrentProcessId() &&
                               PostMessageW(job->window, kAudioPulseReady, ticket, 0);
                    });
                } catch (...) {
                    SystemAudio::ReleaseThreadAudioCache();
                    if (!reported) OutputDebugStringW(L"MacDock: reset unavailable notification audio source.\n");
                    reported = true;
                }
            }
        } catch (...) {
            OutputDebugStringW(L"MacDock: notification audio monitor stopped.\n");
        }
        SystemAudio::ReleaseThreadAudioCache();
        CoUninitialize();
    };
    auto watch = std::make_shared<audio_pulse::Watch>(
        m_sessionLocked || m_systemSleeping || m_gameModeActive || m_fullscreenActive);
    auto task = std::make_unique<Job>(Job{watch, m_renderHwnd, GetCurrentThreadId()});
    if (!TrySubmitThreadpoolCallback(execute, task.get(), nullptr)) {
        LOG(L"Could not schedule audio hints: %lu", GetLastError());
        return;
    }
    task.release();
    m_audioPulseWatch = std::move(watch);
#endif
}

void DockWindow::PauseAudioPulseIfNeeded() {
    if (m_audioPulseWatch)
        m_audioPulseWatch->Pause(m_sessionLocked || m_systemSleeping || m_gameModeActive || m_fullscreenActive);
}

void DockWindow::StopAudioPulseWatch() {
    if (auto watch = std::exchange(m_audioPulseWatch, {})) watch->Close();
}

void DockWindow::ReloadConfig(const DockConfig& config) {
    CancelDrag();
    m_contextMenu.Hide();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_calendarPopup.Hide();
    m_stackPopup.Hide();
    m_spotlight.Hide();
    m_tooltip.HideImmediately();
    m_config = config;
    m_genie.SetDockPosition(m_config.dockPosition);
    FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
    UpdateClipboardCaptureGate();
    UpdateMonitorMetrics(m_monitor);
    RebuildVisuals();
    ApplySuiteModules();
    ApplyTaskbarMode();
    SyncRunningApps();
    CheckOcclusion();
    m_iphoneMirror.SyncConfig(m_config);
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::HandleDeviceLost() {
    if (m_closingDisplays || m_recoveringDevice) return;
    m_recoveringDevice = true;
    struct ResetRecovery { bool& flag; ~ResetRecovery() { flag = false; } } reset{m_recoveringDevice};
    LOG(L"Handling D3D11/D2D device lost...");
    const bool settingsWasVisible = m_settings.IsVisible();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_calendarPopup.Hide();
    m_stackPopup.Hide();
    m_stageSwitcher.Cancel();
    m_contextMenu.Hide();
    m_contextMenu.ReleaseSurfaces();
    m_controlCenter.Hide();
    m_controlCenter.ReleaseSurfaces();
    m_desktopWidgets.ReleaseSurfaces();
    m_spotlight.Hide();
    m_missionControl.Hide();
    m_menuBar.ReleaseSurfaces();
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->ReleaseSurfaces();
    }
    // The last release can synchronously dispatch ABM_REMOVE. Retire the
    // whole list before the first callback, including externally held docks.
    {
        const auto retiring = std::exchange(m_secondaryDocks, {});
        for (const auto& sd : retiring) if (sd) sd->Shutdown();
    }
    if (m_closingDisplays) return;
    m_stageManager.ReleaseSurfaces();
    m_snapPopup.ReleaseSurfaces();
    m_genie.OnDeviceLost();
    m_settings.ReleaseSurfaces();
    m_onboarding.Hide(false, false);
    m_iphoneMirror.ReleaseSurfaces();
    m_effects.ReleaseSurfaces();
    LiquidGlass::ClearBrushCache();

    m_comp.ClearDeviceLost();
    try {
        m_gfx.Create();
        m_comp.SetRenderingDevice(m_gfx);
    } catch (const winrt::hresult_error& e) {
        LOG(L"DockWindow: HandleDeviceLost recovery deferred (0x%08X)",
            static_cast<unsigned>(e.code().value));
        m_comp.MarkDeviceLost();
        if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 250, nullptr);
        return;
    }
    m_plate.Redraw();
    const Theme lostDockTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_effects.RebuildResources(QueryMaxMonitorDpiScale(m_dpiScale), lostDockTheme);
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_launchpad.InvalidateGpuIcons();
    m_notificationCenter.InvalidateGpuResources();
    m_musicTitleFmt = nullptr;
    m_musicLyricFmt = nullptr;
    m_lastMusicSig.clear();
    for (auto& item : m_items) {
        if (item->kind != DockSlotKind::Separator) {
            UploadItemSurface(*item);
            if (item->indicatorVisual) {
                item->indicatorVisual.Brush(m_effects.IndicatorBrush());
            }
            item->badgeSurface = nullptr;
            item->badgeSurfaceBrush = nullptr;
            item->renderedBadgeCount = -1;
            if (item->unreadCount > 0) {
                UpdateItemUnreadBadgeSurface(*item);
            } else if (item->badgeVisual) {
                item->badgeVisual.Brush(m_effects.AttentionBadgeBrush());
            }
        }
    }
    // 模块7 #5：GPU 设备重建后同步重传副屏独立槽位 (m_offPrimaryItems) 表面，彻底消灭副屏图标全白！
    for (auto& off : m_offPrimaryItems) {
        if (off && off->kind != DockSlotKind::Separator) {
            UploadItemSurface(*off);
            off->badgeSurface = nullptr;
            off->badgeSurfaceBrush = nullptr;
            off->renderedBadgeCount = -1;
            if (off->unreadCount > 0) {
                UpdateItemUnreadBadgeSurface(*off);
            }
        }
    }
    if (m_draggedItem) UploadItemSurface(*m_draggedItem);
    if (m_closingDisplays) return;
    m_recoveringDevice = false;
    ApplySuiteModules();
    if (m_closingDisplays) return;
    if (settingsWasVisible) {
        m_settings.RebuildAfterDeviceLoss(m_theme);
    }
    m_wallpaperMgr.OnDisplayOrDeviceChanged();
    Wake();
}

void DockWindow::UpdateMonitorMetrics(HMONITOR preferredMonitor) {
    if (m_updatingMonitor) {
        m_displayRefreshPending = true;
        return;
    }
    m_updatingMonitor = true;
    struct Reset { bool& flag; ~Reset(){ flag = false; } } reset{m_updatingMonitor};
    const HotkeyTransitionScope shortcuts{*this};
    const auto unavailable = [this]() {
        // A handle may expire between enumeration, DPI lookup and placement.
        // Never commit a synthetic 0x0 monitor or leave a stale clickable window.
        const bool wasAvailable = m_displayAvailable;
        m_displayAvailable = false;
        m_displayRefreshPending = true;
        if (wasAvailable && m_shellCallbacksReady) ResetInteractionAfterTransition();
        if (m_inputHwnd) ShowWindow(m_inputHwnd, SW_HIDE);
        if (m_renderHwnd) ShowWindow(m_renderHwnd, SW_HIDE);
        SetEdgePolling(false);
    };
    const auto allMons = multi_monitor_logic::EnumerateAllMonitorsSorted();
    const auto assign = multi_monitor_logic::AssignMonitors(allMons, m_config.dockMonitorMode);
    const HMONITOR monitor = assign.mainDockMonitor ? assign.mainDockMonitor :
        (preferredMonitor ? preferredMonitor : MonitorFromPoint(POINT{0,0}, MONITOR_DEFAULTTOPRIMARY));
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi) || mi.rcMonitor.right <= mi.rcMonitor.left ||
        mi.rcMonitor.bottom <= mi.rcMonitor.top) {
        unavailable();
        return;
    }
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) || dpiX == 0) {
        dpiX = GetDpiForWindow(m_renderHwnd);
        if (dpiX == 0) dpiX = 96;
    }
    const float dpiScale = static_cast<float>(dpiX) / 96.0f;
    const int monitorLeftPx = mi.rcMonitor.left;
    const int monitorTopPx = mi.rcMonitor.top;
    const int monitorRightPx = mi.rcMonitor.right;
    const int monitorBottomPx = mi.rcMonitor.bottom;
    int windowLeftPx{}, windowTopPx{}, windowWidthPx{}, windowHeightPx{};
    const int monW = monitorRightPx - monitorLeftPx;
    const int monH = monitorBottomPx - monitorTopPx;

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const float thickDip = ComputeContainerThicknessDip(m_config);
    const int thickPx = std::max(120, static_cast<int>(std::ceil(thickDip * dpiScale)));

    if (ori == DockOrientation::Bottom) {
        windowLeftPx = monitorLeftPx;
        windowWidthPx = monW;
        windowHeightPx = std::min(monH, thickPx);
        windowTopPx = monitorBottomPx - windowHeightPx;
    } else if (ori == DockOrientation::Top) {
        const int topMenuOffset =
            (m_config.menuBarEnabled && !m_config.menuBarAutoHide)
                ? (m_menuBar.HeightPx() > 0 ? m_menuBar.HeightPx()
                                            : static_cast<int>(std::ceil(28.0f * dpiScale)))
                : 0;
        windowLeftPx = monitorLeftPx;
        windowWidthPx = monW;
        windowHeightPx = std::min(monH, thickPx);
        windowTopPx = monitorTopPx + std::clamp(topMenuOffset, 0, monH - windowHeightPx);
    } else if (ori == DockOrientation::Left) {
        windowLeftPx = monitorLeftPx;
        windowTopPx = monitorTopPx;
        windowWidthPx = std::min(monW, thickPx);
        windowHeightPx = monH;
    } else {
        windowWidthPx = std::min(monW, thickPx);
        windowLeftPx = monitorRightPx - windowWidthPx;
        windowTopPx = monitorTopPx;
        windowHeightPx = monH;
    }

    const float containerDipW = static_cast<float>(windowWidthPx) / dpiScale;
    const float containerDipH = static_cast<float>(windowHeightPx) / dpiScale;

    const bool recover = !m_displayAvailable;
    const UINT flags = SWP_NOACTIVATE | (m_shellCallbacksReady ? SWP_NOZORDER : 0U) |
        ((recover && m_shellCallbacksReady) ? SWP_SHOWWINDOW : 0U);
    if (!SetWindowPos(m_renderHwnd, HWND_TOPMOST, windowLeftPx, windowTopPx,
                      windowWidthPx, windowHeightPx, flags)) {
        unavailable();
        return;
    }
    // Commit the transform only after Win32 accepts the move.
    m_monitor = monitor;
    m_dpiScale = dpiScale;
    m_monitorLeftPx = monitorLeftPx;
    m_monitorTopPx = monitorTopPx;
    m_monitorRightPx = monitorRightPx;
    m_monitorBottomPx = monitorBottomPx;
    m_windowLeftPx = windowLeftPx;
    m_windowTopPx = windowTopPx;
    m_windowWidthPx = windowWidthPx;
    m_windowHeightPx = windowHeightPx;
    m_containerDipW = containerDipW;
    m_containerDipH = containerDipH;
    m_displayAvailable = true;
    {
        uint64_t topoSig = 14695981039346656037ULL;
        for (const auto& md : allMons) {
            topoSig = (topoSig ^ reinterpret_cast<uintptr_t>(md.handle)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.left)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.top)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.right)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.bottom)) * 1099511628211ULL;
            topoSig = (topoSig ^ (md.isPrimary ? 1ULL : 0ULL)) * 1099511628211ULL;
        }
        m_lastMonitorTopologySig = topoSig;
    }
    m_lastInputRectPx = {};
    m_dockForceLayoutPass = true;
}

void DockWindow::RefreshDisplayTopology() {
    if (!m_shellCallbacksReady || m_updatingMonitor || m_changingDisplays ||
        m_checkingOcclusion || m_syncingTopology || m_routingScreenshots || m_recoveringDevice ||
        m_sessionLocked || m_systemSleeping) {
        m_displayRefreshPending = true;
        return;
    }
    m_changingDisplays = true;
    struct Reset { bool& flag; ~Reset(){ flag = false; } } reset{m_changingDisplays};
    const HotkeyTransitionScope shortcuts{*this};
    m_displayRefreshPending = false;
    m_workAreaRepairRetries = 0;
    ResetInteractionAfterTransition();
    m_contextMenu.Hide();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_calendarPopup.Hide();
    m_stackPopup.Hide();
    m_stageSwitcher.Cancel();
    m_tooltip.HideImmediately();
    UpdateMonitorMetrics(m_monitor);
    if (!m_displayAvailable) return;
    RebuildVisuals();
    ApplySuiteModules();
    if (m_closingDisplays) return;
    ApplyTaskbarMode();
    if (m_closingDisplays) return;
    m_wallpaperMgr.OnDisplayOrDeviceChanged();
    m_windowTracker.Refresh();
    SyncRunningApps();
    m_effects.EnsureSurfacesHealthy(true);
    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->EnsureIndicatorHealthy();
    }
    m_dockForceLayoutPass = true;
    Wake();
}

// Route screenshot input per display. A primary overlay may cover none,
// some, or all secondary monitors. Keep each dock and its menu in sync.
bool DockWindow::SyncScreenshotPassThrough(HWND candidate, bool temporaryTaskbar, bool patrol) {
    if (m_routingScreenshots || m_closingDisplays) return true;
    m_routingScreenshots = true;
    struct ResetRouting { bool& flag; ~ResetRouting() { flag = false; } } reset{m_routingScreenshots};
    const auto current = [this] {
        return !m_closingDisplays && m_displayAvailable && !m_displayRefreshPending &&
               !m_sessionLocked && !m_systemSleeping;
    };
    const HWND primary = workarea_logic::ScreenshotOverlayForMonitor(candidate, m_monitor);
    if (m_previewOwnerMon && m_previewOwnerMon != m_monitor &&
        workarea_logic::ScreenshotOverlayForMonitor(candidate, m_previewOwnerMon)) {
        DismissPreview(false);
    }
    if (primary) {
        const bool changed = !m_screenshotPassThroughActive || m_screenshotOverlayHwnd != primary;
        m_screenshotPassThroughActive = true;
        if (changed) ResetInteractionAfterTransition(m_previewOwnerMon && m_previewOwnerMon != m_monitor);
        m_screenshotOverlayHwnd = primary;
        if (!m_previewOwnerMon || m_previewOwnerMon == m_monitor) m_preview.Hide();
        m_tooltip.HideImmediately();
        if (m_renderHwnd) dock_display::RepairDockLayer(m_renderHwnd, primary, true);
        if (changed) m_lastInputRectPx = {};
        SyncInputWindowBounds(m_layout);
        if (m_inputHwnd && IsWindowVisible(m_inputHwnd))
            dock_display::RepairDockLayer(m_inputHwnd, primary, true);
        m_menuBar.SetTemporaryInputPassThrough(true, primary);
    } else if (m_screenshotPassThroughActive) {
        const HotkeyTransitionScope shortcuts{*this};
        m_screenshotPassThroughActive = false;
        m_screenshotOverlayHwnd = nullptr;
        m_menuBar.SetTemporaryInputPassThrough(false);
        m_lastInputRectPx = {};
        SyncInputWindowBounds(m_layout);
    }
    if (!current()) return true;
    for (size_t i = 0; i < m_secondaryMenuBars.size(); ++i) {
        const auto bar = m_secondaryMenuBars[i];
        if (!bar) continue;
        const HWND local = workarea_logic::ScreenshotOverlayForMonitor(candidate, bar->Monitor());
        if (local || bar->TemporaryInputPassThrough())
            bar->SetTemporaryInputPassThrough(local != nullptr, local);
        if (!current()) return true;
    }
    // The regular patrol visits secondary docks below when primary is clear.
    if (!patrol || primary) {
        for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
            const auto sd = m_secondaryDocks[i];
            if (!sd) continue;
            const HWND local = workarea_logic::ScreenshotOverlayForMonitor(candidate, sd->Monitor());
            if (primary || local || sd->ScreenshotPassThrough())
                sd->CheckOcclusion(m_gameModeActive, temporaryTaskbar, local);
            if (!current()) return true;
        }
        RefreshEdgePolling();
    }
    return primary != nullptr;
}

void DockWindow::ApplyTaskbarMode() {
    if (m_closingDisplays || !m_displayAvailable) return;
    const int reservePx = static_cast<int>(
        std::ceil((m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 4.0f) * m_dpiScale));
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    UINT edge = ABE_BOTTOM;
    if (ori == DockOrientation::Top) edge = ABE_TOP;
    else if (ori == DockOrientation::Left) edge = ABE_LEFT;
    else if (ori == DockOrientation::Right) edge = ABE_RIGHT;

    // 当开启「总是自动隐藏程序坞」或「窗口最大化时隐藏程序坞（含仅隐藏Dock / 双栏同隐）」时不强占边缘工作区，让软件最大化纵向铺满到底边！
    const HWND captureCandidate = workarea_logic::FindActiveScreenshotOverlayWindow();
    const bool tempTaskbarVis = m_taskbar.IsSystemTaskbarTemporaryVisible();
    if (SyncScreenshotPassThrough(captureCandidate, tempTaskbarVis, false)) return;

    const bool effDockHideMax = dock_hide_logic::EffectiveDockHideOnMaximized(
        m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool effReserve = m_config.dockReserveWorkArea && !m_config.alwaysAutoHide && !effDockHideMax;
    // BUG-1 修复：切分辨率瞬间若仍处于全屏态（m_fullscreenHidden == true），仍传入顶栏真实配置预留厚度，
    // 绝不因瞬态全屏把 TaskbarController::m_menuReservePx 覆写为脏值 0！
    const int menuReservePx =
        m_menuBar.ShouldOccupyWorkAreaWhenNotFullscreen() ? m_menuBar.ThicknessPx() : 0;
    const UINT menuEdge = m_menuBar.Edge();
    m_taskbar.Apply(ParseTaskbarMode(m_config.taskbarMode), effReserve, m_renderHwnd, m_monitor, reservePx,
                    edge, menuReservePx, menuEdge);
    if (effDockHideMax && m_renderHwnd) {
        // 释放底部工作区后延时 220ms 自动将已最大化窗口贴合新底边并复查隐藏态
        SetTimer(m_renderHwnd, kTimerRefitWorkArea, 220, nullptr);
    }
}

void DockWindow::ApplySuiteModules(uint32_t mask) {
    if (m_closingDisplays) return;
    const bool effMenuReserveTop = dock_hide_logic::EffectiveMenuBarReserveOnMaximized(
        m_config.menuBarReserveTop, m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool menuOccupyingTop = m_config.menuBarEnabled && !m_config.menuBarAutoHide &&
                                  !m_config.hideOnMaximized && (m_config.menuBarPosition == L"top");
    if ((mask & kSuiteIsland) != 0) {
        m_islandProcess.SyncState(m_config.dynamicIslandEnabled);
    }

    if ((mask & kSuiteMenuBar) != 0) {
        const menu_clock::MenuBarClockOptions clockOpt{
            m_config.menuBarClockDateStyle, m_config.menuBarClockWeekdayStyle,
            m_config.menuBarClockUse24Hour, m_config.menuBarClockAmPmStyle,
            m_config.menuBarClockShowSeconds, m_config.menuBarClockCustomFormat};
        m_menuBar.SetVisualPersonalization(m_config.menuBarBlurRadius, m_config.menuBarTextColorMode,
                                           m_config.menuBarCustomTextColor, m_config.menuBarBorderOpacity);
        m_menuBar.SetClockFormat(clockOpt);
        m_menuBar.Configure(m_config.menuBarEnabled, effMenuReserveTop,
                            m_monitor, m_dpiScale, m_theme, m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps,
                            m_config.menuBarOpacity, m_config.menuBarAutoHide, m_config.menuBarStyle,
                            m_config.menuBarHiddenItems, m_config.menuBarScale, m_config.menuBarPosition);
        // 若独立灵动岛位于屏幕顶部居中，向主屏 Finder 栏同步避让半宽，防止窄屏/大缩放下「前往」按钮右侧被灵动岛遮裁！
        // UX-20：不再依赖刚 PostMessage 后的异步窗口位置竞态；若灵动岛已启用且非明确停靠于底栏上方，直接计算避让半宽
        float islandExclDip = 0.0f;
        if (m_config.dynamicIslandEnabled && m_config.menuBarPosition == L"top") {
            bool dockedAtBottom = false;
            if (HWND hIsl = island_ipc::FindManagedIslandWindow(); hIsl && IsWindowVisible(hIsl)) {
                RECT islRc{};
                if (GetWindowRect(hIsl, &islRc) && islRc.top > m_monitorTopPx + static_cast<int>(120 * m_dpiScale)) {
                    dockedAtBottom = true;
                }
            }
            if (!dockedAtBottom) {
                islandExclDip = m_config.islandAutoLineMode ? 80.0f : 108.0f;
            }
        }
        m_menuBar.SetCenterExclusion(islandExclDip);
        if (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top) {
            UpdateMonitorMetrics(m_monitor);
        }
    }
    // A game-mode transition changes only hotkey policy, not monitor ownership.
    if (mask != kSuiteHotkeys || !m_checkingOcclusion) SyncMultiMonitorTopology();
    if (m_closingDisplays) return;

    if ((mask & kSuiteHub) != 0) {
        m_islandHub.Configure(m_config, m_renderHwnd, kIslandHubMessage);
        const auto hubSnap = m_islandHub.Snapshot();
        m_desktopWidgets.UpdateAiSnapshot(hubSnap);
    }
    if ((mask & kSuiteStage) != 0) {
        m_stageManager.Configure(m_config.stageManagerEnabled, m_config.stageManagerAutoHide,
                                 m_config.stageManagerMaxGroups, m_monitor, m_dpiScale, m_theme,
                                 menuOccupyingTop, m_config.useMacSystemIcons);
    }
    if ((mask & kSuiteWidgets) != 0) {
        Theme widgetTheme = m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle,
                                                     std::max(m_config.glassOpacity, 0.22f));
        widgetTheme.transparency = m_config.dockGlassEnabled && m_theme.transparency;
        m_desktopWidgets.Configure(m_config.desktopWidgetsEnabled, m_config.widgets, m_config.weatherCity,
                                   m_config.quickNote, m_monitor, m_dpiScale, widgetTheme,
                                   m_config.docWidgetFolderPath, m_config.widgetTransparent,
                                   m_config.widgetOpacity, m_config.dockTheme == L"lume_liquid");
        m_desktopWidgets.UpdateAiSnapshot(m_islandHub.Snapshot());
    }
    if ((mask & kSuiteBoxes) != 0) {
        m_desktopBoxes.Configure(m_config.desktopBoxesEnabled, m_config, m_monitor, m_dpiScale, m_theme);
    }
    if ((mask & kSuiteNotif) != 0) {
        m_notificationFeed.SetMutedApps(m_config.notificationMutedApps);
        const auto sil = EvaluateCurrentNotifSilence(m_config, L"", L"", L"", m_quietHoursManuallyOverridden);
        m_notificationCenter.SetSilenceState(m_config.notificationDndEnabled, sil.quietHoursActive);
        m_notificationFeed.ConfigureNativeToastSuppression(
            m_config.suppressNativeToast, m_renderHwnd, kToastInterceptedMessage,
            m_gameModeActive ? false : m_config.relocateThirdPartyPopups, menuOccupyingTop,
            kAttentionPopupMessage, kWindowShakeAlertMessage);
    }
    UpdateClipboardCaptureGate();
    if ((mask & kSuiteWallpaper) != 0) {
        m_wallpaperMgr.SetRotationSelection(m_config.wallpaperRotateSelectionCustom,
                                            m_config.wallpaperRotateSelectedIds);
        m_wallpaperMgr.Configure(m_config.wallpaperMode, m_config.wallpaperIndex, m_config.fixedWallpaperPath,
                                 m_config.wallpaperRotateMinutes, m_config.customWallpaperDir);
    }
    if ((mask & kSuiteHotkeys) != 0) {
        m_hotkeys.ConfigureBindings(m_config);
        RefreshWinDigitTargets();
        m_hotkeys.SetWinDigitSwitchEnabled(m_gameModeActive ? false : m_config.enableWinDigitHotkeys);
        m_hotkeys.SetMouseSideButtonSnapEnabled(m_gameModeActive ? false : m_config.enableMouseSideSnap);
        m_hotkeys.SetHotCornersEnabled(m_gameModeActive ? false : m_config.enableHotCorners);
        m_doubleCtrl.SetGameModeSuspended(m_gameModeActive);
        const bool useDoubleCtrlMode =
            m_config.enableDoubleCtrlSearch &&
            (m_config.quickSearchHotkey.empty() || m_config.quickSearchHotkey == L"double_ctrl");
        m_doubleCtrl.SetEnabled(m_gameModeActive ? false : useDoubleCtrlMode);
    }
}

void DockWindow::RebuildPlate() {
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    PlateMetrics pm;
    pm.vertical = DockLayout::IsVertical(ori);
    pm.thickness = static_cast<int>(std::lround((m_config.iconSize + m_config.paddingY * 2.0f) * m_dpiScale));
    pm.radius = std::round(m_config.cornerRadius * m_dpiScale);
    pm.blurSigma = m_config.blurRadius * m_dpiScale;
    pm.shadowSigma = std::max(3.0f, 7.2f * m_dpiScale);
    pm.shadowOffsetY = std::round(3.0f * m_dpiScale);
    pm.hairline = std::max(1, static_cast<int>(std::lround(1.0f * m_dpiScale)));
    pm.maxLength = pm.vertical ? m_windowHeightPx : m_windowWidthPx;
    pm.glassEnabled = m_config.dockGlassEnabled;
    pm.tintStyle = m_config.dockTintStyle;
    pm.stylePreset = m_config.dockTheme;
    m_plate.Rebuild(pm, m_theme.WithGlassOpacity(m_config.glassOpacity));
    m_effects.SetIndicatorStyle(m_config.indicatorStyle);
}

bool DockWindow::ApplyLiveConfig(const DockConfig& updated, bool persist, bool importingPreset) {
    m_workAreaRepairRetries = 0;
    const bool structuralChanged = (updated.showLaunchpadIcon != m_config.showLaunchpadIcon) ||
                                   (updated.showDockMusic != m_config.showDockMusic) ||
                                   (updated.showDockIPhoneMirror != m_config.showDockIPhoneMirror) ||
                                   (updated.showDockTray != m_config.showDockTray) ||
                                   (updated.showDockPower != m_config.showDockPower) ||
                                   (updated.showDockClock != m_config.showDockClock) ||
                                   (updated.showRecycleBin != m_config.showRecycleBin) ||
                                   (updated.showDownloadsStack != m_config.showDownloadsStack) ||
                                   (updated.dockPosition != m_config.dockPosition) ||
                                   (updated.dockMonitorMode != m_config.dockMonitorMode) ||
                                   (updated.useMacSystemIcons != m_config.useMacSystemIcons);
    const bool unpinnedChanged = (updated.showRunningUnpinned != m_config.showRunningUnpinned) ||
                                 (updated.enableMinimizeAnim != m_config.enableMinimizeAnim) ||
                                 (updated.minimizeToAppIcon != m_config.minimizeToAppIcon) ||
                                 (updated.dockPerMonitorApps != m_config.dockPerMonitorApps);
    const bool taskbarModeChanged = (updated.taskbarMode != m_config.taskbarMode) ||
                                (updated.dockReserveWorkArea != m_config.dockReserveWorkArea) ||
                                (updated.alwaysAutoHide != m_config.alwaysAutoHide) ||
                                (updated.hideOnMaximized != m_config.hideOnMaximized) ||
                                (updated.dockHideOnMaximized != m_config.dockHideOnMaximized) ||
                                (updated.menuBarEnabled != m_config.menuBarEnabled) ||
                                (updated.menuBarAutoHide != m_config.menuBarAutoHide) ||
                                (updated.menuBarReserveTop != m_config.menuBarReserveTop) ||
                                (updated.menuBarPosition != m_config.menuBarPosition);
    const bool menuScaleChanged = updated.menuBarScale != m_config.menuBarScale;
    const bool taskbarGeometryChanged = menuScaleChanged || updated.bottomMargin != m_config.bottomMargin;
    // Configure 会重新注册顶部 AppBar。拖动期间设置面板仍显示当前比例，松手时统一更新桌面。
    if (!persist && menuScaleChanged) m_pendingMenuScaleCommit = true;
    const bool commitMenuScale = persist && (menuScaleChanged || m_pendingMenuScaleCommit);
    if (persist) m_pendingMenuScaleCommit = false;
    const bool gameAppsChanged = (updated.gameModeApps != m_config.gameModeApps);
    const bool hideChanged = (updated.smartHide != m_config.smartHide) ||
                             (updated.alwaysAutoHide != m_config.alwaysAutoHide) ||
                             (updated.hideOnMaximized != m_config.hideOnMaximized) ||
                             (updated.dockHideOnMaximized != m_config.dockHideOnMaximized) ||
                             (updated.hideOnFullscreen != m_config.hideOnFullscreen) ||
                             (updated.gameModeAutoDetect != m_config.gameModeAutoDetect) ||
                             gameAppsChanged;
    const bool menuHiddenItemsChanged = (updated.menuBarHiddenItems != m_config.menuBarHiddenItems);
    const bool musicVisualChanged = (updated.musicSkin != m_config.musicSkin) ||
                                    (updated.musicAccent != m_config.musicAccent) ||
                                    (updated.musicSizeMode != m_config.musicSizeMode) ||
                                    (updated.musicShowLyrics != m_config.musicShowLyrics) ||
                                    (updated.musicShowEqualizer != m_config.musicShowEqualizer);
    const bool plateChanged = (std::fabs(updated.iconSpacing - m_config.iconSpacing) > 0.01f) ||
                              (std::fabs(updated.paddingX - m_config.paddingX) > 0.01f) ||
                              (std::fabs(updated.paddingY - m_config.paddingY) > 0.01f) ||
                              (std::fabs(updated.iconSize - m_config.iconSize) > 0.01f) ||
                              (std::fabs(updated.bottomMargin - m_config.bottomMargin) > 0.05f) ||
                              (std::fabs(updated.cornerRadius - m_config.cornerRadius) > 0.01f) ||
                              (std::fabs(updated.magnification - m_config.magnification) > 0.01f) ||
                              (std::fabs(updated.blurRadius - m_config.blurRadius) > 0.01f) ||
                              (std::fabs(updated.glassOpacity - m_config.glassOpacity) > 0.004f) ||
                              (updated.dockGlassEnabled != m_config.dockGlassEnabled) ||
                              (updated.dockTintStyle != m_config.dockTintStyle) ||
                              (updated.enableIconReflections != m_config.enableIconReflections) ||
                              (updated.dockTheme != m_config.dockTheme) ||
                              (updated.indicatorStyle != m_config.indicatorStyle);
    const bool menuStyleOnly = (updated.menuBarStyle != m_config.menuBarStyle) &&
                               (updated.menuBarEnabled == m_config.menuBarEnabled) &&
                               (updated.menuBarAutoHide == m_config.menuBarAutoHide) &&
                               (updated.hideOnMaximized == m_config.hideOnMaximized) &&
                               (updated.dockHideOnMaximized == m_config.dockHideOnMaximized) &&
                               (updated.menuBarReserveTop == m_config.menuBarReserveTop) &&
                               (updated.menuBarPosition == m_config.menuBarPosition) &&
                               (std::fabs(updated.menuBarScale - m_config.menuBarScale) <= 0.005f);
    const bool launchpadChanged =
        (updated.launchpadWindowed != m_config.launchpadWindowed) ||
        (updated.launchpadDualPane != m_config.launchpadDualPane) ||
        (updated.launchpadHideAppNames != m_config.launchpadHideAppNames) ||
        (updated.launchpadGlassStyle != m_config.launchpadGlassStyle) ||
        (std::fabs(updated.launchpadGlassOpacity - m_config.launchpadGlassOpacity) > 0.004f) ||
        (std::fabs(updated.launchpadBlurRadius - m_config.launchpadBlurRadius) > 0.05f) ||
        (std::fabs(updated.launchpadWidthDip - m_config.launchpadWidthDip) > 0.5f) ||
        (std::fabs(updated.launchpadHeightDip - m_config.launchpadHeightDip) > 0.5f) ||
        (updated.launchpadHiddenApps != m_config.launchpadHiddenApps) ||
        (updated.launchpadCustomApps.size() != m_config.launchpadCustomApps.size()) ||
        (updated.dockTheme != m_config.dockTheme) ||
        (updated.dockTintStyle != m_config.dockTintStyle) ||
        (std::fabs(updated.glassOpacity - m_config.glassOpacity) > 0.004f) ||
        (std::fabs(updated.blurRadius - m_config.blurRadius) > 0.01f);
    const bool menuOpacityOnly = (std::fabs(updated.menuBarOpacity - m_config.menuBarOpacity) > 0.004f) &&
                                 (updated.menuBarEnabled == m_config.menuBarEnabled) &&
                                 (updated.menuBarAutoHide == m_config.menuBarAutoHide) &&
                                 (updated.hideOnMaximized == m_config.hideOnMaximized) &&
                                 (updated.dockHideOnMaximized == m_config.dockHideOnMaximized) &&
                                 (updated.menuBarReserveTop == m_config.menuBarReserveTop) &&
                                 (updated.menuBarPosition == m_config.menuBarPosition) &&
                                 (std::fabs(updated.menuBarScale - m_config.menuBarScale) <= 0.005f);
    const bool menuPersonalizationChanged =
        (std::fabs(updated.menuBarBlurRadius - m_config.menuBarBlurRadius) > 0.05f) ||
        (updated.menuBarTextColorMode != m_config.menuBarTextColorMode) ||
        (updated.menuBarCustomTextColor != m_config.menuBarCustomTextColor) ||
        (std::fabs(updated.menuBarBorderOpacity - m_config.menuBarBorderOpacity) > 0.004f);
    const bool menuClockChanged =
        (updated.menuBarClockDateStyle != m_config.menuBarClockDateStyle) ||
        (updated.menuBarClockWeekdayStyle != m_config.menuBarClockWeekdayStyle) ||
        (updated.menuBarClockUse24Hour != m_config.menuBarClockUse24Hour) ||
        (updated.menuBarClockAmPmStyle != m_config.menuBarClockAmPmStyle) ||
        (updated.menuBarClockShowSeconds != m_config.menuBarClockShowSeconds) ||
        (updated.menuBarClockCustomFormat != m_config.menuBarClockCustomFormat);
    uint32_t suiteMask = 0;
    const bool closeManualIsland = persist && m_config.dynamicIslandEnabled && !updated.dynamicIslandEnabled;
    const bool menuBarChanged = (updated.menuBarEnabled != m_config.menuBarEnabled) ||
                                (updated.menuBarAutoHide != m_config.menuBarAutoHide) ||
                                (updated.hideOnMaximized != m_config.hideOnMaximized) ||
                                (updated.dockHideOnMaximized != m_config.dockHideOnMaximized) ||
                                (updated.menuBarReserveTop != m_config.menuBarReserveTop) ||
                                (updated.menuBarPosition != m_config.menuBarPosition) ||
                                commitMenuScale;
    if (menuBarChanged) {
        suiteMask |= kSuiteMenuBar | kSuiteNotif;
        if (updated.stageManagerEnabled || m_config.stageManagerEnabled) suiteMask |= kSuiteStage;
    }
    if ((updated.dynamicIslandEnabled != m_config.dynamicIslandEnabled) ||
        (updated.islandStyle != m_config.islandStyle) ||
        (updated.islandAutoCollapse != m_config.islandAutoCollapse) ||
        (updated.islandAutoLineMode != m_config.islandAutoLineMode) ||
        (updated.islandWeChatAlert != m_config.islandWeChatAlert) ||
        (updated.gameModeAutoDetect != m_config.gameModeAutoDetect) ||
        gameAppsChanged) {
        suiteMask |= kSuiteIsland;
        if (updated.islandWeChatAlert != m_config.islandWeChatAlert) {
            suiteMask |= kSuiteHub;
        }
        if ((updated.dynamicIslandEnabled != m_config.dynamicIslandEnabled) ||
            (updated.islandStyle != m_config.islandStyle)) {
            suiteMask |= kSuiteMenuBar;
        }
    }
    if ((updated.stageManagerEnabled != m_config.stageManagerEnabled) ||
        (updated.stageManagerAutoHide != m_config.stageManagerAutoHide) ||
        (updated.stageManagerMaxGroups != m_config.stageManagerMaxGroups)) {
        suiteMask |= kSuiteStage;
    }
    const bool fontChanged = (updated.useAppleFont != m_config.useAppleFont) ||
                             (updated.syncSystemAppleFont != m_config.syncSystemAppleFont);
    if ((updated.desktopBoxesEnabled != m_config.desktopBoxesEnabled) ||
        DesktopBoxesChanged(updated.desktopBoxes, m_config.desktopBoxes)) {
        suiteMask |= kSuiteBoxes;
    }
    if ((std::fabs(updated.aiLowQuotaWarnPct - m_config.aiLowQuotaWarnPct) > 0.1f) ||
        AiProvidersChanged(updated.aiProviders, m_config.aiProviders) ||
        EmailAccountsChanged(updated.emailAccounts, m_config.emailAccounts) ||
        (updated.emailEnabled != m_config.emailEnabled) ||
        (updated.emailAddress != m_config.emailAddress) ||
        (updated.emailImapHost != m_config.emailImapHost) ||
        (updated.emailImapPort != m_config.emailImapPort) ||
        (updated.emailAuthCode != m_config.emailAuthCode)) {
        suiteMask |= kSuiteHub;
    }
    if ((updated.suppressNativeToast != m_config.suppressNativeToast) ||
        (updated.relocateThirdPartyPopups != m_config.relocateThirdPartyPopups) ||
        (updated.notificationDndEnabled != m_config.notificationDndEnabled) ||
        (updated.notificationQuietHoursEnabled != m_config.notificationQuietHoursEnabled) ||
        (updated.notificationQuietStartMin != m_config.notificationQuietStartMin) ||
        (updated.notificationQuietEndMin != m_config.notificationQuietEndMin) ||
        (updated.notificationMutedApps != m_config.notificationMutedApps)) {
        suiteMask |= kSuiteNotif;
    }
    if ((updated.replaceAltTabWithStage != m_config.replaceAltTabWithStage) ||
        (updated.stageSwitcherHotkey != m_config.stageSwitcherHotkey) ||
        (updated.launchpadHotkey != m_config.launchpadHotkey) ||
        (updated.spotlightHotkey != m_config.spotlightHotkey) ||
        (updated.missionControlHotkey != m_config.missionControlHotkey) ||
        (updated.stageManagerHotkey != m_config.stageManagerHotkey) ||
        (updated.controlCenterHotkey != m_config.controlCenterHotkey) ||
        (updated.notificationCenterHotkey != m_config.notificationCenterHotkey) ||
        (updated.toggleTaskbarHotkey != m_config.toggleTaskbarHotkey) ||
        (updated.enableGlobalHotkeys != m_config.enableGlobalHotkeys) ||
        (updated.enableWinDigitHotkeys != m_config.enableWinDigitHotkeys) ||
        (updated.enableMouseSideSnap != m_config.enableMouseSideSnap) ||
        (updated.enableSnapHotkeys != m_config.enableSnapHotkeys) ||
        (updated.enableDoubleCtrlSearch != m_config.enableDoubleCtrlSearch) ||
        (updated.quickSearchHotkey != m_config.quickSearchHotkey) ||
        (updated.enableHotCorners != m_config.enableHotCorners)) {
        suiteMask |= kSuiteHotkeys;
    }
    if ((updated.wallpaperMode != m_config.wallpaperMode) ||
        (updated.wallpaperIndex != m_config.wallpaperIndex) ||
        (updated.fixedWallpaperPath != m_config.fixedWallpaperPath) ||
        (updated.wallpaperRotateMinutes != m_config.wallpaperRotateMinutes) ||
        (updated.customWallpaperDir != m_config.customWallpaperDir) ||
        (updated.wallpaperRotateSelectionCustom != m_config.wallpaperRotateSelectionCustom) ||
        (updated.wallpaperRotateSelectedIds != m_config.wallpaperRotateSelectedIds)) {
        suiteMask |= kSuiteWallpaper;
    }
    const bool widgetStyleOnlyChanged =
        (updated.widgetTransparent != m_config.widgetTransparent) ||
        (std::fabs(updated.widgetOpacity - m_config.widgetOpacity) > 0.004f);
    if ((updated.desktopWidgetsEnabled != m_config.desktopWidgetsEnabled) ||
        (updated.weatherCity != m_config.weatherCity) ||
        (updated.docWidgetFolderPath != m_config.docWidgetFolderPath) ||
        WidgetsChanged(updated.widgets, m_config.widgets)) {
        suiteMask |= kSuiteWidgets;
    }

    // Item 9 核心防线：SettingsWindow 不编辑程序坞固定项与自定义图标，严禁其陈旧配置快照覆盖用户已保存的 customIcon 与 moduleCustomIcons！
    DockConfig safeUpdated = updated;
    safeUpdated.pinned = m_config.pinned;
    // The settings snapshot does not own tray pins. Only the explicit
    // sanitized-preset path may import a new collapsed state.
    safeUpdated.pinnedTrayApps = m_config.pinnedTrayApps;
    if (!importingPreset) safeUpdated.menuBarTrayCollapsed = m_config.menuBarTrayCollapsed;
    const bool trayCollapseChanged = safeUpdated.menuBarTrayCollapsed != m_config.menuBarTrayCollapsed;
    // 设置面板不编辑便签或应用使用计数。切换选项时不得把较旧的快照写回。
    safeUpdated.quickNote = m_config.quickNote;
    safeUpdated.launchpadUseCounts = m_config.launchpadUseCounts;
    safeUpdated.moduleCustomIcons = m_config.moduleCustomIcons;
    if (safeUpdated.onboardingSeenVersion.empty() && !m_config.onboardingSeenVersion.empty()) {
        safeUpdated.onboardingSeenVersion = m_config.onboardingSeenVersion;
    }

    if (structuralChanged) {
        m_pendingPlateCommit = m_pendingTaskbarCommit = m_pendingMenuScaleCommit = false;
        m_config = std::move(safeUpdated);
        const bool saved = !persist || SaveConfigSync(m_config);
        ReloadConfig(m_config);
        m_launchpad.SyncConfig(m_config, m_theme);
        return saved;
    }

    m_config = std::move(safeUpdated);
    if (gameAppsChanged) {
        FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
    }
    m_genie.SetDurationSec(m_config.genieDurationSec);
    m_genie.SetDockPosition(m_config.dockPosition);
    m_iphoneMirror.SyncConfig(m_config);
    UpdateClipboardCaptureGate();
    if (menuStyleOnly && m_config.menuBarEnabled) {
        m_menuBar.SetBarStyle(m_config.menuBarStyle);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SetBarStyle(m_config.menuBarStyle);
        }
    }
    if (menuPersonalizationChanged) {
        m_menuBar.SetVisualPersonalization(m_config.menuBarBlurRadius, m_config.menuBarTextColorMode,
                                           m_config.menuBarCustomTextColor, m_config.menuBarBorderOpacity);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) {
                sb->SetVisualPersonalization(m_config.menuBarBlurRadius, m_config.menuBarTextColorMode,
                                             m_config.menuBarCustomTextColor, m_config.menuBarBorderOpacity);
            }
        }
    }
    if (menuClockChanged) {
        const menu_clock::MenuBarClockOptions clockOpt{
            m_config.menuBarClockDateStyle, m_config.menuBarClockWeekdayStyle,
            m_config.menuBarClockUse24Hour, m_config.menuBarClockAmPmStyle,
            m_config.menuBarClockShowSeconds, m_config.menuBarClockCustomFormat};
        m_menuBar.SetClockFormat(clockOpt);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SetClockFormat(clockOpt);
        }
    }
    if (menuOpacityOnly && m_config.menuBarEnabled) {
        m_menuBar.SetOpacity(m_config.menuBarOpacity);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SetOpacity(m_config.menuBarOpacity);
        }
    }
    if (trayCollapseChanged && m_config.menuBarEnabled) {
        m_menuBar.SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
        }
    }
    if (menuHiddenItemsChanged && m_config.menuBarEnabled) {
        m_menuBar.SyncHiddenSystemItems(m_config.menuBarHiddenItems);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SyncHiddenSystemItems(m_config.menuBarHiddenItems);
        }
    }
    if (launchpadChanged) {
        m_launchpad.SyncConfig(m_config, m_theme);
        if (m_config.desktopBoxesEnabled) {
            m_desktopBoxes.ApplyTheme(m_config, m_theme);
        }
    }
    if (fontChanged) {
        FontManager::SetUseAppleFont(m_gfx.DWriteFactory(), m_config.useAppleFont);
        FontManager::ApplySystemWindowMetricsFont(m_config.useAppleFont && m_config.syncSystemAppleFont);
        RefreshAllTypography();
    }
    if (plateChanged || musicVisualChanged) {
        if (plateChanged) {
            UpdateMonitorMetrics(m_monitor);
            RebuildPlate();
            const Theme effDockTheme =
                m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
            m_effects.ApplyTheme(effDockTheme);
            for (auto& item : m_items) {
                if (item && item->kind == DockSlotKind::Separator && item->separatorBrush) {
                    item->separatorBrush.Color(effDockTheme.separator.ToWinRT());
                }
            }
            RefreshSecondaryDockConfig();
            if (m_config.desktopBoxesEnabled) {
                m_desktopBoxes.ApplyTheme(m_config, m_theme);
            }
            if (m_config.desktopWidgetsEnabled) {
                Theme widgetTheme = m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle,
                                                             std::max(m_config.glassOpacity, 0.22f));
                widgetTheme.transparency = m_config.dockGlassEnabled && m_theme.transparency;
                m_desktopWidgets.ApplyTheme(widgetTheme, m_config.widgetTransparent, m_config.widgetOpacity,
                                            m_config.dockTheme == L"lume_liquid");
            }
        }
        m_lastMusicSig.clear();
        const int musicIdx = FindMusicIndex();
        if (musicIdx >= 0) {
            RenderMusicSlotSurface(*m_items[musicIdx], m_mediaSession.Snapshot());
            SyncSecondaryDockSlots();
        }
        m_layoutStructureChanged = true;
        m_dockForceLayoutPass = true;
    }
    // 关键修复（Item 2 灵动岛样式实时切换）：必须在通知 MacDockIsland.exe 重载前先同步落盘 config.json，
    // 等待任何后台 in-flight 异步写盘完成并取消待写快照后再同步写入，彻底消除磁盘乱序竞态！
    const bool saveNow = persist && (importingPreset || (suiteMask & kSuiteIsland) != 0);
    const bool saved = !saveNow || SaveConfigSync(m_config);
    // 关键顺序修复：必须先更新菜单栏/灵动岛等模块状态（使 m_menuBar.IsOccupyingTopWorkArea() 反映最新开关值），
    // 再更新底部 AppBar 与工作区，彻底根除顶部 28px 旧值残存引发的 ABN_POSCHANGED 死循环卡死！
    if (widgetStyleOnlyChanged && (suiteMask & kSuiteWidgets) == 0 && m_config.desktopWidgetsEnabled) {
        Theme widgetTheme = m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle,
                                                     std::max(m_config.glassOpacity, 0.22f));
        widgetTheme.transparency = m_config.dockGlassEnabled && m_theme.transparency;
        m_desktopWidgets.ApplyTheme(widgetTheme, m_config.widgetTransparent, m_config.widgetOpacity,
                                    m_config.dockTheme == L"lume_liquid");
    }
    if (closeManualIsland && saved) m_islandProcess.RequestManualClose();
    if (suiteMask != 0) ApplySuiteModules(suiteMask);
    // 拖动时仅预览尺寸。松开时即使与最后预览值相同，也要校准一次工作区。
    if (!persist && plateChanged) m_pendingPlateCommit = true;
    if (!persist && taskbarGeometryChanged) m_pendingTaskbarCommit = true;
    const bool commitPlate = persist && (plateChanged || m_pendingPlateCommit);
    const bool commitTaskbar = persist && (taskbarGeometryChanged || m_pendingTaskbarCommit);
    if (persist) m_pendingPlateCommit = m_pendingTaskbarCommit = false;
    if (taskbarModeChanged || commitTaskbar ||
        (commitPlate && (m_config.dockReserveWorkArea || m_config.taskbarMode == L"appbar"))) {
        ApplyTaskbarMode();
    }
    if (unpinnedChanged) SyncRunningApps();
    if ((hideChanged || taskbarModeChanged || commitTaskbar) && !plateChanged) {
        RefreshSecondaryDockConfig();
    }
    if (hideChanged) CheckOcclusion();
    m_genie.UpdatePreSuppressedForegroundWindow(
        GetForegroundWindow(), m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive);
    if (persist && !saveNow) EnqueueConfigSave(m_config);
    Wake();
    return saved;
}

IconBitmap DockWindow::ExtractItemIcon(const DockItemConfig& cfg, int extractPx) {
    if (!cfg.customIcon.empty()) {
        if (IconBitmap custom = IconExtractor::ExtractFileImage(cfg.customIcon, extractPx); !custom.Empty()) {
            return custom;
        }
        if (IconBitmap customRes = IconExtractor::ExtractFromIconResource(cfg.customIcon, extractPx);
            !customRes.Empty()) {
            return customRes;
        }
    }
    if (m_config.useMacSystemIcons ||
        MacAppIcons::Identify(cfg.target, cfg.name) == MacSystemIconKind::DynamicIslandApp) {
        const bool isFolder = IsExistingDirectoryPath(cfg.target);
        if (IconBitmap macBmp = MacAppIcons::TryRenderForTarget(cfg.target, cfg.name, extractPx, isFolder);
            !macBmp.Empty()) {
            return macBmp;
        }
    }
    return IconExtractor::Extract(cfg.target, extractPx);
}

std::unique_ptr<DockWindow::ItemEntry> DockWindow::CreateIconEntry(DockSlotKind kind,
                                                                   const DockItemConfig& cfg,
                                                                   IconBitmap bmp) {
    const auto& c = m_comp.GetCompositor();
    auto entry = std::make_unique<ItemEntry>();
    entry->activationId = ++m_nextActivationId;
    entry->kind = kind;
    entry->config = cfg;
    if (kind == DockSlotKind::Pinned || kind == DockSlotKind::Recent) {
        entry->identity = AppResolver::ResolveConfigTarget(cfg.target, cfg.name);
    }
    entry->bitmap = std::move(bmp);

    entry->visual = c.CreateSpriteVisual();
    entry->brush = c.CreateSurfaceBrush();
    entry->brush.Stretch(wuc::CompositionStretch::Fill);
    entry->brush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
    entry->visual.Brush(entry->brush);
    UploadItemSurface(*entry);

    // 程序坞图标玻璃倒影（共享同一个 SurfaceBrush + 纵向柔和衰减蒙版，零额外纹理开销）
    entry->reflectionVisual = c.CreateSpriteVisual();
    auto reflMask = c.CreateMaskBrush();
    reflMask.Source(entry->brush);
    reflMask.Mask(m_effects.ReflectionMaskBrush());
    entry->reflectionVisual.Brush(reflMask);
    entry->reflectionVisual.Opacity(0.0f);
    entry->reflectionVisual.IsVisible(false);

    // 运行状态小圆点
    entry->indicatorVisual = c.CreateSpriteVisual();
    entry->indicatorVisual.Brush(m_effects.IndicatorBrush());
    entry->indicatorVisual.Size(
        {m_effects.IndicatorWidthDip() * m_dpiScale, m_effects.IndicatorHeightDip() * m_dpiScale});
    entry->indicatorVisual.Opacity(0.0f);
    entry->indicatorVisual.IsVisible(false);

    // 后台新消息 macOS 右上角红点角标
    entry->badgeVisual = c.CreateSpriteVisual();
    entry->badgeVisual.Brush(m_effects.AttentionBadgeBrush());
    const float badgePx = m_effects.AttentionBadgeSizeDip() * m_dpiScale;
    entry->badgeVisual.Size({badgePx, badgePx});
    entry->badgeVisual.Opacity(0.0f);
    entry->badgeVisual.IsVisible(false);
    return entry;
}

std::unique_ptr<DockWindow::ItemEntry> DockWindow::CreateSeparatorEntry() {
    const auto& c = m_comp.GetCompositor();
    auto entry = std::make_unique<ItemEntry>();
    entry->kind = DockSlotKind::Separator;
    entry->visual = c.CreateSpriteVisual();
    entry->separatorBrush = c.CreateColorBrush(m_theme.separator.ToWinRT());
    entry->visual.Brush(entry->separatorBrush);
    return entry;
}

void DockWindow::ReconcileVisualTree() {
    if (!m_itemsLayer || !m_reflectionsLayer || !m_dragLayer) return;

    // 彻底杜绝任何孤立残留 SpriteVisual：直接以当前 m_items 为唯一事实来源重建视觉层顺序
    m_reflectionsLayer.Children().RemoveAll();
    m_itemsLayer.Children().RemoveAll();
    if (m_dragPhase != DragPhase::Active) {
        m_dragLayer.Children().RemoveAll();
    }

    for (const auto& item : m_items) {
        if (!item) continue;
        if (item->reflectionVisual && item->kind != DockSlotKind::Separator) {
            m_reflectionsLayer.Children().InsertAtTop(item->reflectionVisual);
        }
    }
    for (const auto& item : m_items) {
        if (item && item->visual) {
            m_itemsLayer.Children().InsertAtTop(item->visual);
        }
    }
    for (const auto& item : m_items) {
        if (!item || item->kind == DockSlotKind::Separator) continue;
        if (item->indicatorVisual) m_itemsLayer.Children().InsertAtTop(item->indicatorVisual);
        if (item->badgeVisual) m_itemsLayer.Children().InsertAtTop(item->badgeVisual);
    }
}

void DockWindow::EnsureSeparator() {
    bool hasLeft = false;
    bool hasRight = false;
    int sepIdx = -1;
    size_t firstRightIdx = m_items.size();

    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto k = m_items[i]->kind;
        if (k == DockSlotKind::Launchpad || k == DockSlotKind::Pinned) {
            hasLeft = true;
        } else if (k == DockSlotKind::Separator) {
            sepIdx = static_cast<int>(i);
        } else {
            hasRight = true;
            if (firstRightIdx == m_items.size()) firstRightIdx = i;
        }
    }

    const bool needSep = hasLeft && hasRight;
    if (needSep && sepIdx < 0) {
        auto sep = CreateSeparatorEntry();
        m_items.insert(m_items.begin() + static_cast<ptrdiff_t>(firstRightIdx), std::move(sep));
        ReconcileVisualTree();
    } else if (!needSep && sepIdx >= 0) {
        m_items.erase(m_items.begin() + sepIdx);
        ReconcileVisualTree();
    }
}

void DockWindow::RenderBuiltinIconSurface(ItemEntry& item) {
    if (item.kind == DockSlotKind::Music) {
        RenderMusicSlotSurface(item, m_mediaSession.Snapshot());
        return;
    }
    if (item.kind == DockSlotKind::Clock) {
        RenderClockSlotSurface(item);
        return;
    }

    const float maxMonDpi = QueryMaxMonitorDpiScale(m_dpiScale);
    const int sz = mathx::Clamp(
        static_cast<int>(std::lround(std::max(160.0f, m_config.iconSize * m_config.magnification * maxMonDpi))),
        160, 320);
    const float fSz = 160.0f;
    if (!item.surface) {
        item.surface = m_comp.CreateDrawingSurface(sz, sz);
    } else {
        item.surface.Resize({sz, sz});
    }

    m_comp.Draw(item.surface, sz, sz, [&](ID2D1DeviceContext* ctx) {
        const float kUnitScale = static_cast<float>(sz) / 160.0f;
        CompositionHost::ScopedTransform unitScaleGuard(ctx, D2D1::Matrix3x2F::Scale(kUnitScale, kUnitScale));
        // 与 macOS HIG 统一 85% 超椭圆光学网格严格对齐 (pad = 7.5% = 12/160)
        const float pad = 12.0f;
        const float r = 32.0f;
        const D2D1_ROUNDED_RECT outerRR =
            D2D1::RoundedRect(D2D1::RectF(pad, pad, fSz - pad, fSz - pad), r, r);

        if (item.kind == DockSlotKind::Launchpad) {
            // macOS Sequoia 启动台 3x3 缤纷水晶网格图标
            const D2D1_GRADIENT_STOP bgStops[2] = {
                {0.0f, D2D1::ColorF(0.20f, 0.24f, 0.34f, 0.98f)},
                {1.0f, D2D1::ColorF(0.10f, 0.12f, 0.18f, 0.98f)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> col;
            winrt::com_ptr<ID2D1LinearGradientBrush> bg;
            if (FAILED(ctx->CreateGradientStopCollection(bgStops, 2, col.put())) || !col ||
                FAILED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, pad), D2D1::Point2F(0, fSz - pad)),
                    col.get(), bg.put())) ||
                !bg) {
                return;
            }
            winrt::com_ptr<ID2D1SolidColorBrush> border;
            if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.32f), border.put())) || !border) {
                return;
            }
            ctx->FillRoundedRectangle(outerRR, bg.get());
            ctx->DrawRoundedRectangle(outerRR, border.get(), 2.5f);

            static const D2D1_COLOR_F kColors[9] = {
                D2D1::ColorF(1.0f, 0.36f, 0.38f, 1.0f), D2D1::ColorF(1.0f, 0.64f, 0.16f, 1.0f),
                D2D1::ColorF(1.0f, 0.84f, 0.18f, 1.0f), D2D1::ColorF(0.24f, 0.84f, 0.44f, 1.0f),
                D2D1::ColorF(0.12f, 0.72f, 0.96f, 1.0f), D2D1::ColorF(0.22f, 0.50f, 1.0f, 1.0f),
                D2D1::ColorF(0.68f, 0.38f, 1.0f, 1.0f), D2D1::ColorF(0.98f, 0.32f, 0.68f, 1.0f),
                D2D1::ColorF(0.86f, 0.90f, 0.96f, 1.0f),
            };
            const float cell = 28.0f;
            const float gap = 11.0f;
            const float total = cell * 3.0f + gap * 2.0f;
            const float sx = (fSz - total) * 0.5f;
            const float sy = (fSz - total) * 0.5f;
            for (int row = 0; row < 3; ++row) {
                for (int c0 = 0; c0 < 3; ++c0) {
                    winrt::com_ptr<ID2D1SolidColorBrush> tb;
                    if (FAILED(ctx->CreateSolidColorBrush(kColors[row * 3 + c0], tb.put())) || !tb) continue;
                    const float x = sx + c0 * (cell + gap);
                    const float y = sy + row * (cell + gap);
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(x, y, x + cell, y + cell), 8.0f, 8.0f), tb.get());
                }
            }
        } else if (item.kind == DockSlotKind::IPhoneMirror) {
            // macOS Sequoia iPhone Mirroring 钛金属机身 + 灵动岛炫彩屏幕图标
            const D2D1_GRADIENT_STOP bgStops[2] = {
                {0.0f, D2D1::ColorF(0.96f, 0.97f, 1.0f, 0.98f)},
                {1.0f, D2D1::ColorF(0.83f, 0.88f, 0.96f, 0.98f)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> bgCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> bg;
            if (FAILED(ctx->CreateGradientStopCollection(bgStops, 2, bgCol.put())) || !bgCol ||
                FAILED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, pad), D2D1::Point2F(0, fSz - pad)),
                    bgCol.get(), bg.put())) ||
                !bg) {
                return;
            }
            winrt::com_ptr<ID2D1SolidColorBrush> border, frameB, islandB, waveB;
            if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.85f), border.put())) || !border ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.11f, 0.13f, 0.18f, 0.98f), frameB.put())) || !frameB ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.05f, 0.08f, 0.98f), islandB.put())) ||
                !islandB ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), waveB.put())) || !waveB) {
                return;
            }
            ctx->FillRoundedRectangle(outerRR, bg.get());
            ctx->DrawRoundedRectangle(outerRR, border.get(), 2.5f);

            const D2D1_ROUNDED_RECT phoneOuter =
                D2D1::RoundedRect(D2D1::RectF(47.0f, 24.0f, 113.0f, 136.0f), 16.0f, 16.0f);
            ctx->FillRoundedRectangle(phoneOuter, frameB.get());

            const D2D1_GRADIENT_STOP scrStops[3] = {
                {0.0f, D2D1::ColorF(0.14f, 0.56f, 1.0f, 1.0f)},
                {0.55f, D2D1::ColorF(0.46f, 0.34f, 0.98f, 1.0f)},
                {1.0f, D2D1::ColorF(0.96f, 0.42f, 0.62f, 1.0f)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> scrCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> scrB;
            if (SUCCEEDED(ctx->CreateGradientStopCollection(scrStops, 3, scrCol.put())) && scrCol &&
                SUCCEEDED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(52, 29), D2D1::Point2F(108, 131)),
                    scrCol.get(), scrB.put())) &&
                scrB) {
                const D2D1_ROUNDED_RECT phoneInner =
                    D2D1::RoundedRect(D2D1::RectF(52.0f, 29.0f, 108.0f, 131.0f), 12.0f, 12.0f);
                ctx->FillRoundedRectangle(phoneInner, scrB.get());
            }

            // 手机顶部灵动岛胶囊 + 屏幕中央镜像双窗符号
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(69.0f, 34.0f, 91.0f, 40.5f), 3.2f, 3.2f), islandB.get());
            ctx->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(62.0f, 64.0f, 92.0f, 88.0f), 4.5f, 4.5f), waveB.get(), 2.4f);
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(69.0f, 74.0f, 99.0f, 98.0f), 4.5f, 4.5f), waveB.get());
            ctx->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(68.0f, 123.0f, 92.0f, 126.2f), 1.6f, 1.6f), waveB.get());
        } else if (item.kind == DockSlotKind::Tray) {
            winrt::com_ptr<ID2D1SolidColorBrush> bg, border, fg, greenB;
            if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.36f, 0.72f, 0.96f), bg.put())) || !bg ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.28f), border.put())) || !border ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.96f), fg.put())) || !fg ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 1.0f),
                                                  greenB.put())) ||
                !greenB) {
                return;
            }
            ctx->FillRoundedRectangle(outerRR, bg.get());
            ctx->DrawRoundedRectangle(outerRR, border.get(), 2.5f);

            const float sq = 32.0f;
            const float gap = 14.0f;
            const float sx = (fSz - (sq * 2.0f + gap)) * 0.5f;
            const float sy = (fSz - (sq * 2.0f + gap)) * 0.5f;
            for (int r0 = 0; r0 < 2; ++r0) {
                for (int c0 = 0; c0 < 2; ++c0) {
                    const float x = sx + c0 * (sq + gap);
                    const float y = sy + r0 * (sq + gap);
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(x, y, x + sq, y + sq), 9.0f, 9.0f),
                        (r0 == 1 && c0 == 1) ? greenB.get() : fg.get());
                }
            }
        } else if (item.kind == DockSlotKind::Power) {
            winrt::com_ptr<ID2D1SolidColorBrush> bg, border, redB;
            if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.14f, 0.18f, 0.96f), bg.put())) || !bg ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.36f, 0.32f, 0.45f), border.put())) || !border ||
                FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.30f, 0.28f, 0.98f), redB.put())) || !redB) {
                return;
            }
            ctx->FillRoundedRectangle(outerRR, bg.get());
            ctx->DrawRoundedRectangle(outerRR, border.get(), 2.5f);

            const float cx = fSz * 0.5f;
            const float cy = fSz * 0.52f;
            const float rad = 36.0f;
            const int segs = 40;
            const float a0 = -mathx::kPi * 0.25f;
            const float a1 = mathx::kPi * 1.25f;
            for (int i = 0; i < segs; ++i) {
                const float t0 = a0 + (a1 - a0) * (static_cast<float>(i) / segs);
                const float t1 = a0 + (a1 - a0) * (static_cast<float>(i + 1) / segs);
                ctx->DrawLine(D2D1::Point2F(cx + std::cos(t0) * rad, cy + std::sin(t0) * rad),
                              D2D1::Point2F(cx + std::cos(t1) * rad, cy + std::sin(t1) * rad), redB.get(),
                              10.0f);
            }
            ctx->DrawLine(D2D1::Point2F(cx, cy - rad - 8.0f), D2D1::Point2F(cx, cy - 2.0f), redB.get(), 10.5f);
        }
    });
    item.brush.Surface(item.surface);
}

float DockWindow::CurrentMusicSlotWidthDip() const {
    if (m_config.musicSkin == L"minimal_icon") return m_config.iconSize;
    if (m_config.musicSizeMode == L"compact") return 174.0f;
    if (m_config.musicSizeMode == L"wide") return 268.0f;
    return kMusicCapsuleWidthDip;
}

float DockWindow::CurrentClockSlotWidthDip() const {
    return std::max(78.0f, m_config.iconSize * 1.56f);
}

void DockWindow::RenderClockSlotSurface(ItemEntry& item) {
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    const float wDip = vertical ? m_config.iconSize : CurrentClockSlotWidthDip();
    const float hDip = m_config.iconSize;
    const float maxMonDpi = QueryMaxMonitorDpiScale(m_dpiScale);
    const float s = std::max(2.0f, maxMonDpi * 2.0f);
    const int surfW = std::max(96, static_cast<int>(std::lround(wDip * s)));
    const int surfH = std::max(96, static_cast<int>(std::lround(hDip * s)));

    if (!item.surface) item.surface = m_comp.CreateDrawingSurface(surfW, surfH);
    else item.surface.Resize({surfW, surfH});

    SYSTEMTIME st{};
    GetLocalTime(&st);
    m_lastClockMinuteKey = static_cast<int>(st.wYear) * 535680 + static_cast<int>(st.wMonth) * 44640 +
                           static_cast<int>(st.wDay) * 1440 + static_cast<int>(st.wHour) * 60 +
                           static_cast<int>(st.wMinute);

    static constexpr const wchar_t* kWkShort[7] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
    wchar_t timeBuf[16]{};
    swprintf_s(timeBuf, L"%02u:%02u", st.wHour, st.wMinute);
    wchar_t dateBuf[32]{};
    if (vertical) {
        swprintf_s(dateBuf, L"%u/%u", st.wMonth, st.wDay);
    } else {
        swprintf_s(dateBuf, L"%u月%u日 %s", st.wMonth, st.wDay, kWkShort[st.wDayOfWeek % 7]);
    }

    m_comp.Draw(item.surface, surfW, surfH, [&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const float fw = static_cast<float>(surfW);
        const float fh = static_cast<float>(surfH);
        const float pad = vertical ? (fh * 0.075f) : (fh * 0.06f);
        const float rad = vertical ? (fh * 0.22f) : (fh * 0.26f);
        const D2D1_RECT_F rc = D2D1::RectF(pad, pad, fw - pad, fh - pad);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, rad, rad);

        const D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, m_theme.dark ? D2D1::ColorF(0.18f, 0.21f, 0.28f, 0.88f)
                                : D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.90f)},
            {1.0f, m_theme.dark ? D2D1::ColorF(0.10f, 0.12f, 0.17f, 0.92f)
                                : D2D1::ColorF(0.89f, 0.92f, 0.97f, 0.92f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> col;
        winrt::com_ptr<ID2D1LinearGradientBrush> bg;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(stops, 2, col.put())) && col &&
            SUCCEEDED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, pad), D2D1::Point2F(0, fh - pad)),
                col.get(), bg.put())) &&
            bg) {
            ctx->FillRoundedRectangle(rr, bg.get());
        }
        winrt::com_ptr<ID2D1SolidColorBrush> borderB, timeB, dateB;
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.28f) : D2D1::ColorF(1, 1, 1, 0.86f), borderB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f) : D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.96f),
            timeB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(0.76f, 0.82f, 0.92f, 0.88f) : D2D1::ColorF(0.24f, 0.28f, 0.36f, 0.88f),
            dateB.put());
        if (borderB) ctx->DrawRoundedRectangle(rr, borderB.get(), std::max(1.5f, s * 0.75f));

        if (auto* dw = m_gfx.DWriteFactory()) {
            const float timeFontPx = (vertical ? 14.0f : 16.5f) * s;
            const float dateFontPx = (vertical ? 8.8f : 9.4f) * s;
            auto tFmt = FontManager::CreateAppleTextFormat(
                dw, timeFontPx, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
            auto dFmt = FontManager::CreateAppleTextFormat(
                dw, dateFontPx, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
            if (tFmt && timeB) {
                ctx->DrawTextW(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), tFmt.get(),
                               D2D1::RectF(pad + 2.0f, pad + fh * 0.10f, fw - pad - 2.0f, pad + fh * 0.54f),
                               timeB.get());
            }
            if (dFmt && dateB) {
                ctx->DrawTextW(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), dFmt.get(),
                               D2D1::RectF(pad + 2.0f, pad + fh * 0.52f, fw - pad - 2.0f, fh - pad - fh * 0.06f),
                               dateB.get());
            }
        }
    });
    item.brush.Surface(item.surface);
}

void DockWindow::RefreshDockClockSurfaceIfNeeded(bool force) {
    if (!m_config.showDockClock) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const int minKey = static_cast<int>(st.wYear) * 535680 + static_cast<int>(st.wMonth) * 44640 +
                       static_cast<int>(st.wDay) * 1440 + static_cast<int>(st.wHour) * 60 +
                       static_cast<int>(st.wMinute);
    if (!force && minKey == m_lastClockMinuteKey) return;
    for (auto& ptr : m_items) {
        if (ptr && ptr->kind == DockSlotKind::Clock) {
            RenderClockSlotSurface(*ptr);
            SyncSecondaryDockSlots();
            break;
        }
    }
}

void DockWindow::RenderMusicSlotSurface(ItemEntry& item, const MediaSnapshot& snap) {
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    const bool minimalIcon = vertical || (m_config.musicSkin == L"minimal_icon");
    const float s = QueryMaxMonitorDpiScale(m_dpiScale);

    if (minimalIcon) {
        const int sz = mathx::Clamp(
            static_cast<int>(std::lround(std::max(160.0f, m_config.iconSize * m_config.magnification * s))),
            160, 320);
        if (!item.surface) item.surface = m_comp.CreateDrawingSurface(sz, sz);
        else item.surface.Resize({sz, sz});
        m_comp.Draw(item.surface, sz, sz, [&](ID2D1DeviceContext* ctx) {
            const float kUnitScale = static_cast<float>(sz) / 160.0f;
            CompositionHost::ScopedTransform unitScaleGuard(ctx, D2D1::Matrix3x2F::Scale(kUnitScale, kUnitScale));
            const D2D1_ROUNDED_RECT rr =
                D2D1::RoundedRect(D2D1::RectF(10.0f, 10.0f, 150.0f, 150.0f), 34.0f, 34.0f);
            bool drewArt = false;
            if (!snap.albumArt.Empty()) {
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                winrt::com_ptr<ID2D1Bitmap1> bmp;
                if (SUCCEEDED(ctx->CreateBitmap(
                        D2D1::SizeU(static_cast<UINT32>(snap.albumArt.width),
                                    static_cast<UINT32>(snap.albumArt.height)),
                        snap.albumArt.bgra.data(), static_cast<UINT32>(snap.albumArt.width) * 4, props,
                        bmp.put())) &&
                    bmp) {
                    winrt::com_ptr<ID2D1BitmapBrush1> bb;
                    if (SUCCEEDED(ctx->CreateBitmapBrush(bmp.get(), bb.put())) && bb) {
                        bb->SetTransform(
                            D2D1::Matrix3x2F::Scale(140.0f / snap.albumArt.width, 140.0f / snap.albumArt.height) *
                            D2D1::Matrix3x2F::Translation(10.0f, 10.0f));
                        bb->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                        ctx->FillRoundedRectangle(rr, bb.get());
                        drewArt = true;
                    }
                }
            }
            if (!drewArt) {
                winrt::com_ptr<ID2D1SolidColorBrush> pinkB, whiteB;
                if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.24f, 0.42f, 0.96f), pinkB.put())) ||
                    !pinkB ||
                    FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put())) || !whiteB) {
                    return;
                }
                ctx->FillRoundedRectangle(rr, pinkB.get());
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(62.0f, 102.0f), 14.0f, 11.0f), whiteB.get());
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(104.0f, 92.0f), 14.0f, 11.0f), whiteB.get());
                ctx->DrawLine(D2D1::Point2F(74.0f, 100.0f), D2D1::Point2F(74.0f, 52.0f), whiteB.get(), 8.0f);
                ctx->DrawLine(D2D1::Point2F(116.0f, 90.0f), D2D1::Point2F(116.0f, 44.0f), whiteB.get(), 8.0f);
                ctx->DrawLine(D2D1::Point2F(74.0f, 52.0f), D2D1::Point2F(116.0f, 44.0f), whiteB.get(), 11.0f);
            }
        });
        item.brush.Surface(item.surface);
        return;
    }

    const float wDip = CurrentMusicSlotWidthDip();
    const float hDip = std::max(40.0f, m_config.iconSize);
    const int wPx = std::max(140, static_cast<int>(std::lround(wDip * s)));
    const int hPx = std::max(40, static_cast<int>(std::lround(hDip * s)));

    if (!m_musicTitleFmt && m_gfx.DWriteFactory()) {
        m_musicTitleFmt =
            FontManager::CreateTextFormat(m_gfx.DWriteFactory(), 12.0f * s, DWRITE_FONT_WEIGHT_BOLD);
        if (m_musicTitleFmt) {
            m_musicTitleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_musicTitleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_musicTitleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            winrt::com_ptr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_gfx.DWriteFactory()->CreateEllipsisTrimmingSign(m_musicTitleFmt.get(), ell.put()))) {
                m_musicTitleFmt->SetTrimming(&trim, ell.get());
            }
        }
    }
    if (!m_musicLyricFmt && m_gfx.DWriteFactory()) {
        m_musicLyricFmt =
            FontManager::CreateTextFormat(m_gfx.DWriteFactory(), 10.6f * s, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (m_musicLyricFmt) {
            m_musicLyricFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_musicLyricFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_musicLyricFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            winrt::com_ptr<IDWriteInlineObject> ell;
            if (SUCCEEDED(m_gfx.DWriteFactory()->CreateEllipsisTrimmingSign(m_musicLyricFmt.get(), ell.put()))) {
                m_musicLyricFmt->SetTrimming(&trim, ell.get());
            }
        }
    }

    if (!item.surface) item.surface = m_comp.CreateDrawingSurface(wPx, hPx);
    else item.surface.Resize({wPx, hPx});

    m_comp.Draw(item.surface, wPx, hPx, [&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const float fw = static_cast<float>(wPx);
        const float fh = static_cast<float>(hPx);

        // 根据用户自由搭配的材质皮肤 (musicSkin) 生成胶囊底色渐变
        D2D1_COLOR_F topCol = D2D1::ColorF(0.10f, 0.13f, 0.20f, 0.90f);
        D2D1_COLOR_F botCol = D2D1::ColorF(0.05f, 0.07f, 0.12f, 0.94f);
        if (m_config.musicSkin == L"frosted_glass") {
            // 通透毛玻璃皮肤：透出底层 Dock 真毛玻璃光泽，带柔和暗色对比衬底保证文字锐利清晰
            topCol = D2D1::ColorF(0.14f, 0.19f, 0.28f, 0.48f);
            botCol = D2D1::ColorF(0.08f, 0.12f, 0.20f, 0.58f);
        } else if (m_config.musicSkin == L"aurora") {
            topCol = D2D1::ColorF(0.22f, 0.14f, 0.44f, 0.86f);
            botCol = D2D1::ColorF(0.07f, 0.22f, 0.36f, 0.90f);
        } else if (m_config.musicSkin == L"album_tint") {
            if (!snap.albumArt.Empty() && snap.albumArt.bgra.size() >= 16) {
                uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
                const size_t stepPx = std::max<size_t>(1, (snap.albumArt.bgra.size() / 4) / 64);
                for (size_t p = 0; p + 3 < snap.albumArt.bgra.size(); p += stepPx * 4) {
                    const uint8_t a = snap.albumArt.bgra[p + 3];
                    if (a > 40) {
                        sb += snap.albumArt.bgra[p + 0];
                        sg += snap.albumArt.bgra[p + 1];
                        sr += snap.albumArt.bgra[p + 2];
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    const float rAvg = mathx::Clamp((sr / static_cast<float>(cnt)) / 255.0f * 0.62f, 0.08f, 0.52f);
                    const float gAvg = mathx::Clamp((sg / static_cast<float>(cnt)) / 255.0f * 0.62f, 0.08f, 0.52f);
                    const float bAvg = mathx::Clamp((sb / static_cast<float>(cnt)) / 255.0f * 0.62f, 0.10f, 0.56f);
                    topCol = D2D1::ColorF(rAvg * 1.15f, gAvg * 1.15f, bAvg * 1.15f, 0.86f);
                    botCol = D2D1::ColorF(rAvg * 0.65f, gAvg * 0.65f, bAvg * 0.65f, 0.92f);
                }
            } else {
                topCol = D2D1::ColorF(0.36f, 0.13f, 0.24f, 0.86f);
                botCol = D2D1::ColorF(0.16f, 0.08f, 0.16f, 0.92f);
            }
        }

        // 根据用户自由搭配的强调色 (musicAccent) 渲染同步歌词与音柱
        D2D1_COLOR_F accentCol = D2D1::ColorF(0.46f, 0.91f, 1.0f, 0.99f);  // cyan
        if (m_config.musicAccent == L"emerald") accentCol = D2D1::ColorF(0.24f, 0.94f, 0.56f, 0.99f);
        else if (m_config.musicAccent == L"pink") accentCol = D2D1::ColorF(1.0f, 0.50f, 0.72f, 0.99f);
        else if (m_config.musicAccent == L"gold") accentCol = D2D1::ColorF(1.0f, 0.84f, 0.36f, 0.99f);
        else if (m_config.musicAccent == L"white") accentCol = D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.98f);

        const D2D1_GRADIENT_STOP capStops[2] = {{0.0f, topCol}, {1.0f, botCol}};
        winrt::com_ptr<ID2D1GradientStopCollection> capCol;
        winrt::com_ptr<ID2D1LinearGradientBrush> capBg;
        if (FAILED(ctx->CreateGradientStopCollection(capStops, 2, capCol.put())) || !capCol ||
            FAILED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, fh)),
                capCol.get(), capBg.put())) ||
            !capBg) {
            return;
        }

        winrt::com_ptr<ID2D1SolidColorBrush> outerDarkB, innerRimB, shadowB, textB, subB, pinkB, lyricB, whiteB;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.32f), outerDarkB.put())) ||
            !outerDarkB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), innerRimB.put())) || !innerRimB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.62f), shadowB.put())) || !shadowB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f), textB.put())) || !textB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.86f, 0.90f, 0.98f, 0.94f), subB.put())) || !subB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.24f, 0.44f, 0.98f), pinkB.put())) || !pinkB ||
            FAILED(ctx->CreateSolidColorBrush(accentCol, lyricB.put())) || !lyricB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.98f), whiteB.put())) || !whiteB) {
            return;
        }

        const float r = std::min(14.5f * s, fh * 0.32f);
        const D2D1_ROUNDED_RECT capRR =
            D2D1::RoundedRect(D2D1::RectF(1.0f * s, 1.0f * s, fw - 1.0f * s, fh - 1.0f * s), r, r);
        ctx->FillRoundedRectangle(capRR, capBg.get());
        ctx->DrawRoundedRectangle(capRR, outerDarkB.get(), 1.0f * s);
        ctx->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(1.8f * s, 1.8f * s, fw - 1.8f * s, fh - 1.8f * s), r - 0.8f * s,
                              r - 0.8f * s),
            innerRimB.get(), 0.9f * s);

        const float artPad = 5.0f * s;
        const float artSz = std::max(24.0f, fh - artPad * 2.0f);
        const D2D1_RECT_F artRc = D2D1::RectF(artPad, artPad, artPad + artSz, artPad + artSz);
        const D2D1_ROUNDED_RECT artRR = D2D1::RoundedRect(artRc, 8.5f * s, 8.5f * s);
        bool drewArt = false;
        if (!snap.albumArt.Empty()) {
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            winrt::com_ptr<ID2D1Bitmap1> bmp;
            if (SUCCEEDED(ctx->CreateBitmap(
                    D2D1::SizeU(static_cast<UINT32>(snap.albumArt.width),
                                static_cast<UINT32>(snap.albumArt.height)),
                    snap.albumArt.bgra.data(), static_cast<UINT32>(snap.albumArt.width) * 4, props,
                    bmp.put())) &&
                bmp) {
                winrt::com_ptr<ID2D1BitmapBrush1> bb;
                if (SUCCEEDED(ctx->CreateBitmapBrush(bmp.get(), bb.put())) && bb) {
                    bb->SetTransform(
                        D2D1::Matrix3x2F::Scale(artSz / snap.albumArt.width, artSz / snap.albumArt.height) *
                        D2D1::Matrix3x2F::Translation(artRc.left, artRc.top));
                    bb->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    ctx->FillRoundedRectangle(artRR, bb.get());
                    drewArt = true;
                }
            }
        }
        if (!drewArt) {
            ctx->FillRoundedRectangle(artRR, pinkB.get());
            const float cx = (artRc.left + artRc.right) * 0.5f;
            const float cy = (artRc.top + artRc.bottom) * 0.5f;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.5f * s, cy + 5.0f * s), 3.0f * s, 2.4f * s),
                             whiteB.get());
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.5f * s, cy + 3.2f * s), 3.0f * s, 2.4f * s),
                             whiteB.get());
            ctx->DrawLine(D2D1::Point2F(cx - 1.8f * s, cy + 4.6f * s),
                          D2D1::Point2F(cx - 1.8f * s, cy - 6.8f * s), whiteB.get(), 1.8f * s);
            ctx->DrawLine(D2D1::Point2F(cx + 7.2f * s, cy + 2.8f * s),
                          D2D1::Point2F(cx + 7.2f * s, cy - 8.5f * s), whiteB.get(), 1.8f * s);
            ctx->DrawLine(D2D1::Point2F(cx - 1.8f * s, cy - 6.8f * s),
                          D2D1::Point2F(cx + 7.2f * s, cy - 8.5f * s), whiteB.get(), 2.8f * s);
        }

        const bool showEq = m_config.musicShowEqualizer && snap.playing;
        const float tx0 = artRc.right + 8.5f * s;
        const float tx1 = fw - (showEq ? 22.0f : 9.0f) * s;
        const std::wstring title =
            (snap.hasSession && !snap.title.empty()) ? snap.title : L"尚未播放";
        std::wstring line2;
        if (m_config.musicShowLyrics && !snap.currentLyric.empty()) {
            line2 = L"♪ " + snap.currentLyric;
        } else if (snap.hasSession && !snap.artist.empty()) {
            line2 = snap.artist;
        } else if (snap.hasSession && !snap.sourceApp.empty()) {
            line2 = snap.sourceApp;
        } else {
            line2 = L"点按打开播放器";
        }

        if (m_musicTitleFmt) {
            ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_musicTitleFmt.get(),
                           D2D1::RectF(tx0, 4.5f * s, tx1, fh * 0.53f), shadowB.get());
            ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_musicTitleFmt.get(),
                           D2D1::RectF(tx0, 3.5f * s, tx1, fh * 0.52f), textB.get());
        }
        if (m_musicLyricFmt) {
            const bool useAccent = m_config.musicShowLyrics && (snap.hasSyncedLyrics || !snap.currentLyric.empty());
            ctx->DrawTextW(line2.c_str(), static_cast<UINT32>(line2.size()), m_musicLyricFmt.get(),
                           D2D1::RectF(tx0, fh * 0.49f, tx1, fh - 3.0f * s), shadowB.get());
            ctx->DrawTextW(line2.c_str(), static_cast<UINT32>(line2.size()), m_musicLyricFmt.get(),
                           D2D1::RectF(tx0, fh * 0.48f, tx1, fh - 4.0f * s),
                           useAccent ? lyricB.get() : subB.get());
        }

        if (showEq) {
            const float eqBaseX = fw - 16.5f * s;
            const float eqCy = fh * 0.5f;
            static constexpr float kBarHeights[3] = {7.0f, 12.5f, 9.0f};
            for (int b = 0; b < 3; ++b) {
                const float bx = eqBaseX + b * 3.6f * s;
                const float bh = kBarHeights[b] * s;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(bx, eqCy - bh * 0.5f, bx + 2.1f * s, eqCy + bh * 0.5f),
                                      1.0f * s, 1.0f * s),
                    lyricB.get());
            }
        }
    });
    item.brush.Surface(item.surface);
}

void DockWindow::RefreshMusicSlotIfChanged() {
    const int idx = FindMusicIndex();
    if (idx < 0) return;

    const MediaSnapshot snap = m_mediaSession.Snapshot();
    const std::wstring sig =
        std::wstring(snap.hasSession ? L"1|" : L"0|") + (snap.playing ? L"P|" : L"S|") + snap.title + L"|" +
        snap.artist + L"|" + snap.currentLyric + L"|" + (snap.hasSyncedLyrics ? L"L" : L"N");
    if (sig == m_lastMusicSig && snap.artRevision == m_lastMusicArtRev) return;

    m_lastMusicSig = sig;
    m_lastMusicArtRev = snap.artRevision;
    auto& entry = *m_items[idx];
    entry.running = snap.playing;
    entry.config.name = snap.hasSession && !snap.title.empty() ? snap.title : L"音乐与歌词";
    RenderMusicSlotSurface(entry, snap);
    SyncSecondaryDockSlots();
    Wake();
}

void DockWindow::RebuildVisuals() {
    ++m_trashEpoch;
    m_trashImages.Cancel();
    m_reflectionsLayer.Children().RemoveAll();
    m_itemsLayer.Children().RemoveAll();
    m_dragLayer.Children().RemoveAll();
    m_items.clear();
    m_offPrimaryItems.clear();
    m_secHoverMon = nullptr;
    m_secHoverToken = -1;
    m_musicTitleFmt = nullptr;
    m_musicLyricFmt = nullptr;
    m_lastMusicSig.clear();

    RebuildPlate();

    const float maxMonDpi = QueryMaxMonitorDpiScale(m_dpiScale);
    const Theme effDockTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_effects.RebuildResources(maxMonDpi, effDockTheme);
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * maxMonDpi)), 160, 256);

    // 1. 最左侧固定启动台图标
    if (m_config.showLaunchpadIcon) {
        DockItemConfig lpCfg{L"启动台 (全部应用)", L"macdock:launchpad", L"", L""};
        auto lp = CreateIconEntry(DockSlotKind::Launchpad, lpCfg, {});
        m_items.push_back(std::move(lp));
    }

    // 2. 用户固定应用
    for (const auto& itemCfg : m_config.pinned) {
        auto entry = CreateIconEntry(DockSlotKind::Pinned, itemCfg, ExtractItemIcon(itemCfg, extractPx));
        m_items.push_back(std::move(entry));
    }

    // 3. 右侧可自由拖动排序与编辑的功能模块（音乐、iPhone 镜像、下载堆栈、系统托盘、电源中心、废纸篓）
    auto loadModCustomIcon = [&](const std::wstring& modId) -> IconBitmap {
        auto it = m_config.moduleCustomIcons.find(modId);
        if (it != m_config.moduleCustomIcons.end() && !it->second.empty()) {
            IconBitmap bmp = IconExtractor::ExtractFileImage(it->second, extractPx);
            if (bmp.Empty()) bmp = IconExtractor::ExtractFromIconResource(it->second, extractPx);
            return bmp;
        }
        return {};
    };

    std::vector<std::wstring> modOrder = m_config.rightModules;
    for (const wchar_t* defId : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
        if (std::find(modOrder.begin(), modOrder.end(), defId) == modOrder.end()) {
            modOrder.push_back(defId);
        }
    }

    for (const auto& modId : modOrder) {
        if (modId == L"music" && m_config.showDockMusic) {
            DockItemConfig musicCfg{L"音乐与歌词", L"macdock:music", L"", L""};
            auto music = CreateIconEntry(DockSlotKind::Music, musicCfg, {});
            m_items.push_back(std::move(music));
        } else if (modId == L"iphone" && m_config.showDockIPhoneMirror) {
            DockItemConfig ipCfg{L"iPhone 屏幕镜像", L"macdock:iphone", L"", L""};
            auto ip = CreateIconEntry(DockSlotKind::IPhoneMirror, ipCfg, loadModCustomIcon(L"iphone"));
            m_items.push_back(std::move(ip));
        } else if (modId == L"downloads" && m_config.showDownloadsStack) {
            std::wstring dlDir = !m_config.downloadsStackPath.empty() ? m_config.downloadsStackPath
                                                                      : Str::KnownFolder(FOLDERID_Downloads);
            if (dlDir.empty() || GetFileAttributesW(Str::ExpandEnv(dlDir).c_str()) == INVALID_FILE_ATTRIBUTES) {
                dlDir = Str::KnownFolder(FOLDERID_Downloads);
            }
            if (!dlDir.empty()) {
                const std::wstring dlName =
                    !m_config.downloadsStackName.empty() ? m_config.downloadsStackName : L"下载";
                DockItemConfig dlCfg{dlName, dlDir, L"", L""};
                IconBitmap dlBmp = loadModCustomIcon(L"downloads");
                if (dlBmp.Empty()) {
                    dlBmp = m_config.useMacSystemIcons
                                ? MacAppIcons::Render(MacSystemIconKind::DownloadsFolder, extractPx)
                                : IconExtractor::Extract(dlDir, extractPx);
                }
                auto dl = CreateIconEntry(DockSlotKind::Stack, dlCfg, std::move(dlBmp));
                m_items.push_back(std::move(dl));
            }
        } else if (modId == L"tray" && m_config.showDockTray) {
            DockItemConfig trayCfg{L"系统托盘", L"macdock:tray", L"", L""};
            auto tray = CreateIconEntry(DockSlotKind::Tray, trayCfg, loadModCustomIcon(L"tray"));
            m_items.push_back(std::move(tray));
        } else if (modId == L"power" && m_config.showDockPower) {
            DockItemConfig pwrCfg{L"电源中心", L"macdock:power", L"", L""};
            auto pwr = CreateIconEntry(DockSlotKind::Power, pwrCfg, loadModCustomIcon(L"power"));
            m_items.push_back(std::move(pwr));
        } else if (modId == L"clock" && m_config.showDockClock) {
            DockItemConfig clkCfg{L"时间与农历日历", L"macdock:clock", L"", L""};
            auto clk = CreateIconEntry(DockSlotKind::Clock, clkCfg, {});
            m_items.push_back(std::move(clk));
        } else if (modId == L"trash" && m_config.showRecycleBin) {
            const bool hasTrash = m_recycleBin.HasItems();
            DockItemConfig trashCfg{L"废纸篓", L"shell:RecycleBinFolder", L"", L""};
            auto trashBmp = PrepareTrashIcon(hasTrash, extractPx);
            auto trash = CreateIconEntry(DockSlotKind::Trash, trashCfg, std::move(trashBmp));
            m_items.push_back(std::move(trash));
        }
    }

    EnsureSeparator();
    ReconcileVisualTree();

    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    std::vector<DockSlotInput> inputs(m_items.size());
    for (size_t i = 0; i < m_items.size(); ++i) {
        inputs[i].kind = m_items[i]->kind;
        if (!vertical && m_items[i]->kind == DockSlotKind::Music) {
            inputs[i].customWidth = CurrentMusicSlotWidthDip();
        } else if (!vertical && m_items[i]->kind == DockSlotKind::Clock) {
            inputs[i].customWidth = CurrentClockSlotWidthDip();
        }
    }
    m_layout = DockLayout::Compute(inputs, m_containerDipW, m_containerDipH, m_config);
    for (size_t i = 0; i < m_items.size() && i < m_layout.items.size(); ++i) {
        m_items[i]->prevLayoutX = m_layout.items[i].baseX;
        m_items[i]->hasPrevLayoutX = true;
    }
    ApplyLayout(m_layout);
    SyncInputWindowBounds(m_layout);
    SyncSecondaryDockSlots();
}

void DockWindow::UploadItemSurface(ItemEntry& item) {
    if (IsBuiltinProceduralSlot(item.kind) &&
        (item.kind == DockSlotKind::Music || item.kind == DockSlotKind::Clock || item.bitmap.Empty())) {
        RenderBuiltinIconSurface(item);
        return;
    }
    if (item.bitmap.Empty()) return;

    if (item.kind == DockSlotKind::Minimized && !item.bitmap.Empty()) {
        const float maxMonDpi = QueryMaxMonitorDpiScale(m_dpiScale);
        const int drawPx = mathx::Clamp(
            static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * maxMonDpi)), 128, 320);
        if (!item.surface) {
            item.surface = m_comp.CreateDrawingSurface(drawPx, drawPx);
        } else {
            item.surface.Resize({drawPx, drawPx});
        }
        winrt::com_ptr<ID2D1Bitmap1> srcBitmap;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(m_gfx.ResourceContext()->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(item.bitmap.width), static_cast<UINT32>(item.bitmap.height)),
                item.bitmap.bgra.data(), static_cast<UINT32>(item.bitmap.width) * 4, props, srcBitmap.put())) &&
            srcBitmap) {
            m_comp.Draw(item.surface, drawPx, drawPx, [&](ID2D1DeviceContext* ctx) {
                // 1:1 macOS 最小化窗口卡片：浅色毛玻璃迷你窗口 + 顶部三色小圆点 + 右下角应用徽标
                const float sz = static_cast<float>(drawPx);
                const float cardL = sz * 0.075f;
                const float cardR = sz * 0.925f;
                const float cardT = sz * 0.135f;
                const float cardB = sz * 0.855f;
                const float rad = sz * 0.095f;
                const D2D1_ROUNDED_RECT cardRR =
                    D2D1::RoundedRect(D2D1::RectF(cardL, cardT, cardR, cardB), rad, rad);

                winrt::com_ptr<ID2D1SolidColorBrush> shBrush, bgBrush, barBrush, rimBrush, lineBrush;
                if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), shBrush.put())) ||
                    !shBrush ||
                    FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.99f, 0.94f), bgBrush.put())) ||
                    !bgBrush ||
                    FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.87f, 0.92f, 0.96f), barBrush.put())) ||
                    !barBrush ||
                    FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f), rimBrush.put())) ||
                    !rimBrush ||
                    FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.68f, 0.72f, 0.80f, 0.55f), lineBrush.put())) ||
                    !lineBrush) {
                    return;
                }

                // 柔和底座阴影 + 窗口卡片主体
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cardL, cardT + sz * 0.025f, cardR, cardB + sz * 0.03f), rad, rad),
                    shBrush.get());
                ctx->FillRoundedRectangle(cardRR, bgBrush.get());

                // 顶部迷你标题栏与三色灯
                const float barH = sz * 0.145f;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cardL, cardT, cardR, cardT + barH), rad * 0.7f, rad * 0.7f),
                    barBrush.get());
                const D2D1_COLOR_F dotCols[3] = {
                    D2D1::ColorF(1.0f, 0.37f, 0.34f, 1.0f),
                    D2D1::ColorF(1.0f, 0.74f, 0.18f, 1.0f),
                    D2D1::ColorF(0.16f, 0.79f, 0.25f, 1.0f),
                };
                for (int di = 0; di < 3; ++di) {
                    winrt::com_ptr<ID2D1SolidColorBrush> db;
                    if (FAILED(ctx->CreateSolidColorBrush(dotCols[di], db.put())) || !db) continue;
                    ctx->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F(cardL + sz * (0.095f + di * 0.075f), cardT + barH * 0.50f),
                                      sz * 0.024f, sz * 0.024f),
                        db.get());
                }

                // 迷你窗口内容占位横线
                const float lX = cardL + sz * 0.08f;
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(lX, cardT + barH + sz * 0.085f, cardR - sz * 0.18f,
                                                  cardT + barH + sz * 0.14f),
                                      sz * 0.02f, sz * 0.02f),
                    lineBrush.get());
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(lX, cardT + barH + sz * 0.195f, cardR - sz * 0.34f,
                                                  cardT + barH + sz * 0.245f),
                                      sz * 0.02f, sz * 0.02f),
                    lineBrush.get());
                ctx->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(lX, cardT + barH + sz * 0.305f, cardR - sz * 0.44f,
                                                  cardT + barH + sz * 0.355f),
                                      sz * 0.02f, sz * 0.02f),
                    lineBrush.get());

                ctx->DrawRoundedRectangle(cardRR, rimBrush.get(), std::max(1.2f, sz * 0.012f));

                // 右下角叠放原应用高清图标徽标（1:1 复刻 macOS 最小化缩略图标识）
                const float badgeSz = sz * 0.50f;
                const D2D1_RECT_F badgeDst{sz - badgeSz - sz * 0.03f, sz - badgeSz - sz * 0.04f,
                                           sz - sz * 0.03f, sz - sz * 0.04f};
                const D2D1_RECT_F src{0.0f, 0.0f, static_cast<float>(item.bitmap.width),
                                      static_cast<float>(item.bitmap.height)};
                ctx->DrawBitmap(srcBitmap.get(), &badgeDst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
            });
            item.brush.Surface(item.surface);
            return;
        }
    }

    // 自动低对比度保护（BUG-15）：仅对“透明底 + 纯白线稿/单色白标”（如 ChatGPT 白色标志在浅色雪山壁纸下）
    // 自动补一层极轻 macOS 暗色超椭圆微托底，其余彩色/实底图标 100% 保持原样。
    bool needsContrastPlate = false;
    if ((item.kind == DockSlotKind::Pinned || item.kind == DockSlotKind::Recent) &&
        item.bitmap.width >= 16 && item.bitmap.height >= 16 &&
        item.bitmap.bgra.size() >= static_cast<size_t>(item.bitmap.width) * item.bitmap.height * 4) {
        const int w = item.bitmap.width;
        const int h = item.bitmap.height;
        const int step = std::max(1, std::min(w, h) / 32);
        int totalSample = 0;
        int opaqueSample = 0;
        int visibleSample = 0;
        double lumSum = 0.0;
        double satSum = 0.0;
        for (int y = 0; y < h; y += step) {
            const uint8_t* row = item.bitmap.bgra.data() + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; x += step) {
                ++totalSample;
                const uint8_t* px = row + static_cast<size_t>(x) * 4;
                const uint32_t a = px[3];
                if (a >= 200) ++opaqueSample;
                if (a >= 48) {
                    ++visibleSample;
                    const uint32_t b = std::min<uint32_t>(255, (static_cast<uint32_t>(px[0]) * 255 + a / 2) / a);
                    const uint32_t g = std::min<uint32_t>(255, (static_cast<uint32_t>(px[1]) * 255 + a / 2) / a);
                    const uint32_t r = std::min<uint32_t>(255, (static_cast<uint32_t>(px[2]) * 255 + a / 2) / a);
                    lumSum += 0.299 * r + 0.587 * g + 0.114 * b;
                    const uint32_t cMax = std::max({r, g, b});
                    const uint32_t cMin = std::min({r, g, b});
                    satSum += static_cast<double>(cMax - cMin);
                }
            }
        }
        if (totalSample > 0 && visibleSample >= 6) {
            const double opaqueRatio = static_cast<double>(opaqueSample) / totalSample;
            const double avgLum = lumSum / visibleSample;
            const double avgSat = satSum / visibleSample;
            if (opaqueRatio < 0.58 && avgLum > 218.0 && avgSat < 28.0) {
                needsContrastPlate = true;
            }
        }
    }

    const int targetPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 64, 256);

    if (needsContrastPlate || item.bitmap.width > targetPx || item.bitmap.height > targetPx) {
        const int drawPx = needsContrastPlate ? targetPx : targetPx;
        if (!item.surface) {
            item.surface = m_comp.CreateDrawingSurface(drawPx, drawPx);
        } else {
            item.surface.Resize({drawPx, drawPx});
        }
        winrt::com_ptr<ID2D1Bitmap1> srcBitmap;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(m_gfx.ResourceContext()->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(item.bitmap.width), static_cast<UINT32>(item.bitmap.height)),
                item.bitmap.bgra.data(), static_cast<UINT32>(item.bitmap.width) * 4, props, srcBitmap.put())) &&
            srcBitmap) {
            m_comp.Draw(item.surface, drawPx, drawPx, [&](ID2D1DeviceContext* ctx) {
                const float sz = static_cast<float>(drawPx);
                if (needsContrastPlate) {
                    const float pad = sz * 0.075f;
                    const float radius = (sz - pad * 2.0f) * 0.235f;
                    const D2D1_ROUNDED_RECT rr =
                        D2D1::RoundedRect(D2D1::RectF(pad, pad, sz - pad, sz - pad), radius, radius);
                    winrt::com_ptr<ID2D1SolidColorBrush> fillBrush;
                    winrt::com_ptr<ID2D1SolidColorBrush> rimBrush;
                    if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.07f, 0.09f, 0.13f, 0.44f),
                                                             fillBrush.put()))) {
                        ctx->FillRoundedRectangle(rr, fillBrush.get());
                    }
                    if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f),
                                                             rimBrush.put()))) {
                        ctx->DrawRoundedRectangle(rr, rimBrush.get(), std::max(1.0f, sz * 0.012f));
                    }
                }
                const float inset = needsContrastPlate ? sz * 0.165f : 0.0f;
                const D2D1_RECT_F dst{inset, inset, sz - inset, sz - inset};
                const D2D1_RECT_F src{0.0f, 0.0f, static_cast<float>(item.bitmap.width),
                                      static_cast<float>(item.bitmap.height)};
                ctx->DrawBitmap(srcBitmap.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
            });
            item.brush.Surface(item.surface);
            return;
        }
    }

    if (!item.surface) {
        item.surface = m_comp.CreateDrawingSurface(item.bitmap.width, item.bitmap.height);
    } else {
        item.surface.Resize({item.bitmap.width, item.bitmap.height});
    }
    m_comp.Upload(item.surface, item.bitmap.width, item.bitmap.height, item.bitmap.bgra.data());
    item.brush.Surface(item.surface);
}

void DockWindow::UpdateItemUnreadBadgeSurface(ItemEntry& item) {
    if (!item.badgeVisual) return;
    if (item.unreadCount <= 0) {
        return;
    }
    const float baseHDip = mathx::Clamp(std::round(m_config.iconSize * 0.41f), 18.0f, 23.0f);
    const auto pill = notif_layout::ComputeIosBadgeSizeDip(item.unreadCount, baseHDip);
    constexpr float kShadowPadDip = 2.0f;
    item.badgeWidthDip = pill.widthDip + kShadowPadDip * 2.0f;
    item.badgeHeightDip = pill.heightDip + kShadowPadDip * 2.0f;

    if (item.renderedBadgeCount == item.unreadCount && item.badgeSurface && item.badgeSurfaceBrush) {
        item.badgeVisual.Brush(item.badgeSurfaceBrush);
        return;
    }
    item.renderedBadgeCount = item.unreadCount;

    const float ss = std::max(2.0f, m_dpiScale * 2.0f);
    const int texW = std::max(16, static_cast<int>(std::ceil(item.badgeWidthDip * ss)));
    const int texH = std::max(16, static_cast<int>(std::ceil(item.badgeHeightDip * ss)));

    if (!item.badgeSurface) {
        item.badgeSurface = m_comp.CreateDrawingSurface(texW, texH);
    } else {
        item.badgeSurface.Resize({texW, texH});
    }
    if (!item.badgeSurfaceBrush) {
        item.badgeSurfaceBrush = m_comp.GetCompositor().CreateSurfaceBrush(item.badgeSurface);
        item.badgeSurfaceBrush.Stretch(wuc::CompositionStretch::Fill);
        item.badgeSurfaceBrush.BitmapInterpolationMode(wuc::CompositionBitmapInterpolationMode::Linear);
    } else {
        item.badgeSurfaceBrush.Surface(item.badgeSurface);
    }

    const std::wstring label = notif_layout::FormatIosBadgeCount(item.unreadCount);
    m_comp.Draw(item.badgeSurface, texW, texH, [&](ID2D1DeviceContext* ctx) {
        ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        const float padPx = kShadowPadDip * ss;
        const float wPx = pill.widthDip * ss;
        const float hPx = pill.heightDip * ss;
        const float radPx = hPx * 0.5f;

        // 柔和底部投影，增强在亮色/花哨应用图标右上角的层次感
        winrt::com_ptr<ID2D1SolidColorBrush> shadowB, whiteB;
        if (FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f), shadowB.put())) || !shadowB ||
            FAILED(ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.99f), whiteB.put())) || !whiteB) {
            return;
        }
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(padPx, padPx + 1.0f * ss, padPx + wPx, padPx + hPx + 1.0f * ss),
                              radPx, radPx),
            shadowB.get());

        // iOS 原生 #FF3B30 鲜红圆点 / 圆角胶囊
        const D2D1_GRADIENT_STOP stops[2] = {
            {0.0f, D2D1::ColorF(1.0f, 0.266f, 0.224f, 1.0f)},  // #FF4439
            {1.0f, D2D1::ColorF(1.0f, 0.220f, 0.176f, 1.0f)},  // #FF382D
        };
        winrt::com_ptr<ID2D1GradientStopCollection> col;
        winrt::com_ptr<ID2D1LinearGradientBrush> redBg;
        if (FAILED(ctx->CreateGradientStopCollection(stops, 2, col.put())) || !col ||
            FAILED(ctx->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, padPx), D2D1::Point2F(0, padPx + hPx)),
                col.get(), redBg.put())) ||
            !redBg) {
            return;
        }

        const D2D1_RECT_F pillRc = D2D1::RectF(padPx, padPx, padPx + wPx, padPx + hPx);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(pillRc, radPx, radPx), redBg.get());

        if (m_gfx.DWriteFactory() && !label.empty()) {
            const float fontDip = (label.size() >= 5) ? (pill.heightDip * 0.57f) : (pill.heightDip * 0.62f);
            auto fmt = FontManager::CreateAppleTextFormat(m_gfx.DWriteFactory(), fontDip * ss,
                                                          DWRITE_FONT_WEIGHT_BOLD);
            if (fmt) {
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                const D2D1_RECT_F txtRc =
                    D2D1::RectF(padPx, padPx - 0.35f * ss, padPx + wPx, padPx + hPx - 0.35f * ss);
                ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), fmt.get(), txtRc,
                               whiteB.get());
            }
        }
    });

    item.badgeVisual.Brush(item.badgeSurfaceBrush);
}

IconBitmap DockWindow::PrepareTrashIcon(bool hasItems, int extractPx) {
    ++m_trashEpoch;
    struct Preparing {
        bool& active;
        bool previous;
        ~Preparing() { active = previous; }
    } guard{m_preparingTrashImage, std::exchange(m_preparingTrashImage, true)};
    const auto it = m_config.moduleCustomIcons.find(L"trash");
    const auto path = it == m_config.moduleCustomIcons.end() ? std::wstring{} : it->second;
    if (path.empty() && m_config.useMacSystemIcons) {
        m_trashImages.Cancel();
    } else {
        trash_image::Request key{path, IconCache::CaptureDirectory(), extractPx, hasItems, m_config.useMacSystemIcons};
        m_trashImages.RequestImage(key, LoadTrashImage, SubmitTrashImage);
        if (const auto* previous = m_trashImages.Cached(key)) return *previous;
    }
    // Immediate local image; the original configured image retains priority.
    return MacAppIcons::Render(hasItems ? MacSystemIconKind::TrashFull : MacSystemIconKind::TrashEmpty, extractPx);
}

void DockWindow::CollectTrashIcon() {
    if (m_preparingTrashImage || m_closingDisplays || m_recoveringDevice || m_displayRefreshPending ||
        m_sessionLocked || m_systemSleeping || !m_displayAvailable || !m_config.showRecycleBin) return;
    const auto* result = m_trashImages.Collect(SubmitTrashImage);
    if (!result) return;
    if (result->image.bitmap.Empty()) {
        LOG(L"Trash icon unavailable; keeping the local fallback");
        return;
    }
    const auto& key = result->request;
    const auto it = m_config.moduleCustomIcons.find(L"trash");
    if (key.full != m_recycleBin.HasItems() || key.mac != m_config.useMacSystemIcons ||
        (it == m_config.moduleCustomIcons.end() ? !key.custom.empty() : it->second != key.custom)) return;
    for (auto& item : m_items) {
        if (item->kind != DockSlotKind::Trash) continue;
        item->bitmap = result->image.bitmap;
        UploadItemSurface(*item);
        SyncSecondaryDockSlots();
        Wake();
        break;
    }
}

void DockWindow::RefreshTrashIcon(bool hasItems) {
    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);

    if (!m_config.showRecycleBin || m_closingDisplays) return;
    const auto epoch = m_trashEpoch + 1;
    auto image = PrepareTrashIcon(hasItems, extractPx);
    // A local graphics callback can pump a settings or display transition.
    // Never keep an item reference across that work.
    if (epoch != m_trashEpoch || m_closingDisplays || !m_config.showRecycleBin) return;
    for (auto& item : m_items) {
        if (item->kind != DockSlotKind::Trash) continue;
        item->bitmap = std::move(image);
        UploadItemSurface(*item);
        SyncSecondaryDockSlots();
        Wake();
        break;
    }
}

namespace {
// A desktop image says nothing about the account, document or profile
// requested by a parameterized pin. A PWA has its own matching app ID.
bool UsesOriginalDockEntry(const ResolvedAppIdentity& identity, DockSlotKind kind,
                           const std::wstring& args) {
    return kind == DockSlotKind::Pinned && (identity.hasEntryArguments || !args.empty()) &&
           !AppResolver::IsBrowserProxyExe(identity.exeNameLower) &&
           !AppResolver::IsBrowserPwaAumid(identity.aumidLower, identity.exeNameLower);
}

bool IsDockPrimaryPanel(const ResolvedAppIdentity& identity, DockSlotKind kind, const TrackedWindow& window) {
    if (kind != DockSlotKind::Pinned) return true;
    if (!activation_tray::IsMainPanelTitle(identity.exeNameLower, window.title)) return false;
    if (window.exePathLower.empty()) return true;
    const auto slash = window.exePathLower.find_last_of(L"\\/");
    const auto name = window.exePathLower.substr(slash == std::wstring::npos ? 0 : slash + 1);
    return activation_tray::IsMainPanelTitle(name, window.title);
}

// Generic restore must not fall through to a detached conversation. The
// explicitly named window commands below still act on the chosen window.
const TrackedWindow* DockRestoreWindow(const ResolvedAppIdentity& identity, DockSlotKind kind,
                                        const std::vector<TrackedWindow>& windows, size_t preferred) {
    if (preferred < windows.size() && IsDockPrimaryPanel(identity, kind, windows[preferred]))
        return &windows[preferred];
    for (const auto& window : windows) {
        if (IsDockPrimaryPanel(identity, kind, window)) return &window;
    }
    return nullptr;
}

// A UI group can have several installations. Never extend a click, a
// window menu or a close command from the group's first image to a sibling.
bool MatchesDockActivationTarget(const ResolvedAppIdentity& identity, DockSlotKind kind,
                                 const TrackedWindow& window) {
    if (!window.host) return false;
    if (window.exePathLower.empty() && window.aumidLower.empty()) {
        // A running Recent item can designate its own host/content keys.
        // A generic pin cannot inherit the group's display-only PID fallback.
        return kind == DockSlotKind::Recent;
    }
    if (kind == DockSlotKind::Recent && !identity.exePathLower.empty() &&
        window.exePathLower == identity.exePathLower && window.aumidLower == identity.aumidLower) {
        return true;  // Includes a running generic host, not a pinned script.
    }
    return AppResolver::MatchesActivationTarget(identity, window.exePathLower, window.aumidLower);
}

std::vector<TrackedWindow> DockActivationWindows(const ResolvedAppIdentity& identity, DockSlotKind kind,
                                                 const std::wstring& args, const std::vector<TrackedWindow>& windows) {
    if (UsesOriginalDockEntry(identity, kind, args)) return {};
    std::vector<TrackedWindow> selected;
    selected.reserve(windows.size());
    for (const auto& window : windows) {
        if (MatchesDockActivationTarget(identity, kind, window)) selected.push_back(window);
    }
    return selected;
}
}  // namespace

void DockWindow::SyncRunningApps() {
    const auto& tracked = m_windowTracker.Apps();
    const std::wstring fgAppName = m_windowTracker.ForegroundAppName();
    m_menuBar.SetActiveAppName(fgAppName);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->SetActiveAppName(fgAppName);
    }
    if (m_menuBar.HasFlashingTrayApps()) {
        for (const auto& app : tracked) {
            if (app.HasForeground()) {
                m_menuBar.ClearTrayAppAttention(app.displayName, app.aumidLower, app.exePathLower,
                                                app.pids.empty() ? 0 : app.pids.front());
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) {
                        sb->ClearTrayAppAttention(app.displayName, app.aumidLower, app.exePathLower,
                                                  app.pids.empty() ? 0 : app.pids.front());
                    }
                }
            }
        }
    }
    m_stageManager.UpdateApps(tracked);
    m_genie.UpdatePreSuppressedForegroundWindow(
        GetForegroundWindow(), m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive);
    // 性能优化：移除每次切换/开关软件时在 UI 线程同步执行 1600x1600 GDI BitBlt 全屏回读（曾造成 DWM 管线 Stall 卡顿），
    // 神奇沙漏最小化前会即时捕获单帧，彻底消除开关软件时的主线程冻结！

    if (m_config.enableMinimizeAnim) {
        if (HWND minHwnd = m_windowTracker.TakeLastMinimizedHwnd()) {
            TriggerMinimizeTrailForHwnd(minHwnd);
        }
    } else {
        m_windowTracker.TakeLastMinimizedHwnd();
    }

    // 若被用户手动拖出隐藏的近期应用已彻底退出，自动解除抑制，下次重新启动时正常显示
    if (!m_suppressedRecentKeys.empty()) {
        std::unordered_set<std::wstring> liveKeys;
        for (const auto& app : tracked) liveKeys.insert(app.key);
        for (auto it = m_suppressedRecentKeys.begin(); it != m_suppressedRecentKeys.end();) {
            if (liveKeys.count(*it) == 0) it = m_suppressedRecentKeys.erase(it);
            else ++it;
        }
    }

    std::vector<bool> claimed(tracked.size(), false);
    bool changed = false;

    const uint64_t nowMs = GetTickCount64();

    const bool perMonMode = m_config.dockPerMonitorApps && (m_monitor != nullptr);
    auto matchPinned = [&](ItemEntry& item) {
        const bool wasRunning = item.running;
        item.windows.clear();
        item.allWindows.clear();
        item.pids.clear();
        bool hasFg = false;
        const bool originalEntry = UsesOriginalDockEntry(item.identity, item.kind, item.config.args);

        for (size_t t = 0; !originalEntry && t < tracked.size(); ++t) {
            const auto& app = tracked[t];
            if (!AppResolver::MatchesActivationTarget(item.identity, app.exePathLower, app.aumidLower)) continue;
            for (const auto& window : app.windows) {
                if (!MatchesDockActivationTarget(item.identity, item.kind, window)) continue;
                claimed[t] = true;
                hasFg |= window.foreground;
                item.allWindows.push_back(window);
                if (!perMonMode || !window.monitor || window.monitor == m_monitor) {
                    item.windows.push_back(window);
                }
                if (std::find(item.pids.begin(), item.pids.end(), window.pid) == item.pids.end()) {
                    item.pids.push_back(window.pid);
                }
            }
        }

        const bool isWeChat =
            (item.identity.canonicalKey == L"wechat" || item.identity.exeNameLower == L"weixin.exe" ||
             item.identity.exeNameLower == L"wechat.exe");
        const bool isQqFamily =
            (item.identity.canonicalKey == L"qq" || item.identity.canonicalKey == L"tim" ||
             item.identity.exeNameLower == L"qq.exe" || item.identity.exeNameLower == L"tim.exe");
        const HWND fgNow = GetForegroundWindow();
        if (hasFg && item.needsAttention) {
            bool shouldClear = false;
            if (!isWeChat) {
                // Item 10D 修复：QQ 等单主窗应用任一窗口切到前台即刻清除红点，绝不被陈旧次窗口 lastAttentionHwnd 锁死！
                shouldClear = true;
            } else if (item.lastAttentionHwnd != nullptr) {
                shouldClear = !IsWindow(item.lastAttentionHwnd) || !IsWindowVisible(item.lastAttentionHwnd) ||
                              (fgNow == item.lastAttentionHwnd);
            } else if (!item.lastAttentionSession.empty()) {
                for (const auto& w : item.windows) {
                    if ((w.foreground || (fgNow && w.hwnd == fgNow)) &&
                        w.title.find(item.lastAttentionSession) != std::wstring::npos) {
                        shouldClear = true;
                        break;
                    }
                }
            } else {
                for (const auto& w : item.windows) {
                    if (w.foreground || (fgNow && w.hwnd == fgNow)) {
                        wchar_t cls[96]{};
                        if (w.hwnd) GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
                        if (dock_sync::IsWeChatMainWindowCandidate(cls, w.title)) {
                            shouldClear = true;
                            break;
                        }
                    }
                }
            }
            if (shouldClear) {
                ClearAttentionForItem(item);
            }
        } else if (!item.windows.empty()) {
            // Item 10C 核心修复：QQ 群聊窗口标题尾部的 "(8)" 为群人数/会话数而非未读消息数！
            // 点击桌面图标失焦瞬间绝不可把 QQ 标题括号数字误判成未读红点！
            const bool allowParen = !isQqFamily && IsMessagingOrMailIdentity(item.identity);
            int titleUnread = 0;
            HWND titleAttnHwnd = nullptr;
            for (const auto& w : item.windows) {
                if (w.foreground || (fgNow && w.hwnd == fgNow)) continue;
                const int cnt = notif_layout::ExtractUnreadCountFromText(w.title, allowParen);
                if (cnt > titleUnread) {
                    titleUnread = cnt;
                    titleAttnHwnd = w.hwnd;
                }
            }
            if (titleUnread > item.unreadCount) {
                item.unreadCount = titleUnread;
                item.needsAttention = true;
                if (titleAttnHwnd) item.lastAttentionHwnd = titleAttnHwnd;
                item.badgeOpacity.target = 1.0f;
                UpdateItemUnreadBadgeSurface(item);
                m_menuBar.TriggerTrayAppAttention(item.config.name, L"", item.identity.exePathLower,
                                                  item.pids.empty() ? 0 : item.pids.front());
                Wake();
            }
        }

        item.running = !item.windows.empty();
        item.backgroundAlive = !originalEntry && !item.running && IsBackgroundTrayAliveForIdentity(item.identity);
        if (item.running) item.lastActiveTickMs = nowMs;
        if (!wasRunning && item.running) {
            if (!item.needsAttention && item.bouncesRemaining > 1) item.bouncesRemaining = 1;
            changed = true;
        } else if (wasRunning != item.running) {
            changed = true;
        }
    };

    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Pinned) matchPinned(*item);
    }
    if (m_draggedItem && m_draggedItem->kind == DockSlotKind::Pinned) {
        matchPinned(*m_draggedItem);
    }

    // 右侧未固定运行应用区（Recent）+ 最小化窗口去重策略：
    // 1) 若未固定非 PWA 应用存在多个窗口键（如窗口 1 带 AUMID、窗口 2 仅带 exe），按相同规范键/exe 自动合并为单个槽位，绝不生成重复图标；
    // 2) 若启用「将窗口最小化到应用程序图标」(minimizeToAppIcon=true，默认开启)，最小化后直接吸入对应 Pinned/Recent 图标，不在右侧生成第二个重复图标；
    // 3) 即便用户手动关闭 minimizeToAppIcon 使用右侧最小化卡片，当未固定应用全部窗口均最小化时也自动隐藏重复的 Recent 槽位，杜绝左右双图标！
    std::vector<dock_sync::MinimizedSlotDecision> minDecisions(tracked.size());
    for (size_t t = 0; t < tracked.size(); ++t) {
        const auto& app = tracked[t];
        bool hasNormal = false;
        bool hasMin = false;
        for (const auto& w : app.windows) {
            if (!w.hwnd || !IsWindow(w.hwnd)) continue;
            if (w.minimized || IsIconic(w.hwnd)) hasMin = true;
            else hasNormal = true;
        }
        minDecisions[t] = dock_sync::DecideMinimizedSlotBehavior(
            m_config.stageManagerEnabled, m_config.showRunningUnpinned, m_config.minimizeToAppIcon,
            claimed[t], hasNormal, hasMin);
    }

    std::unordered_map<std::wstring, TrackedApp> mergedUnpinnedStorage;
    std::unordered_map<std::wstring, const TrackedApp*> activeUnpinned;
    std::vector<const TrackedApp*> orderedUnpinned;
    auto isAlwaysVisibleGameApp = [](const TrackedApp& app) -> bool {
        if (app.key == L"canon:leagueoflegends_game" || game_logic::IsLolGameExecutable(app.exePathLower)) {
            return true;
        }
        for (const auto& w : app.windows) {
            if (!w.hwnd || !IsWindow(w.hwnd)) continue;
            wchar_t wcls[64]{};
            GetClassNameW(w.hwnd, wcls, ARRAYSIZE(wcls));
            if (game_logic::IsLolGameWindowOrExe(wcls, app.exePathLower)) return true;
        }
        return false;
    };
    {
        constexpr size_t kMaxRecent = 24;
        // A canonical alias may describe several installations. Keep a
        // small bucket of actual candidates (bounded by kMaxRecent).
        std::unordered_map<std::wstring, std::vector<TrackedApp*>> aliasGroups;
        for (size_t t = 0; t < tracked.size(); ++t) {
            const auto& app = tracked[t];
            if (!m_config.showRunningUnpinned && !isAlwaysVisibleGameApp(app)) continue;
            if (claimed[t] || m_suppressedRecentKeys.count(app.key) > 0) continue;
            if (minDecisions[t].suppressRecentDuplicate) continue;
            std::wstring dedupAlias;
            if (app.aumidLower.find(L'!') != std::wstring::npos) {
                dedupAlias = L"aumid:" + app.aumidLower;
            } else if (!app.isBrowserPwa) {
                if (!app.exePathLower.empty()) {
                    const std::wstring canon = AppResolver::CanonicalAppKey(app.exePathLower);
                    if (!canon.empty()) {
                        dedupAlias = L"canon:" + canon;
                    } else {
                        const size_t sl = app.exePathLower.find_last_of(L"\\/");
                        const std::wstring fn =
                            (sl == std::wstring::npos) ? app.exePathLower : app.exePathLower.substr(sl + 1);
                        const bool isGeneric =
                            (fn == L"javaw.exe" || fn == L"java.exe" || fn == L"python.exe" ||
                             fn == L"pythonw.exe" || fn == L"node.exe" || fn == L"dotnet.exe" ||
                             fn == L"cmd.exe" || fn == L"powershell.exe" || fn == L"pwsh.exe" ||
                             fn == L"electron.exe" || fn == L"applicationframehost.exe");
                        if (!isGeneric) {
                            dedupAlias = L"exe:" + app.exePathLower;
                        }
                    }
                } else if (!app.aumidLower.empty()) {
                    const std::wstring canon = AppResolver::CanonicalAppKey(app.aumidLower);
                    if (!canon.empty()) dedupAlias = L"canon:" + canon;
                }
            }
            if (!dedupAlias.empty()) {
                TrackedApp* match = nullptr;
                if (auto it = aliasGroups.find(dedupAlias); it != aliasGroups.end()) {
                    for (auto* candidate : it->second) {
                        if (AppResolver::DifferentInstallations(candidate->exePathLower, app.exePathLower)) continue;
                        match = candidate;
                        break;
                    }
                }
                if (match) {
                    auto& primary = *match;
                    primary.windows.insert(primary.windows.end(), app.windows.begin(), app.windows.end());
                    for (DWORD pid : app.pids) {
                        if (std::find(primary.pids.begin(), primary.pids.end(), pid) == primary.pids.end()) {
                            primary.pids.push_back(pid);
                        }
                    }
                    continue;
                }
            }
            if (orderedUnpinned.size() >= kMaxRecent) continue;
            auto [insIt, inserted] = mergedUnpinnedStorage.emplace(app.key, app);
            if (!inserted) continue;
            if (!dedupAlias.empty()) {
                aliasGroups[dedupAlias].push_back(&insIt->second);
            }
            activeUnpinned.emplace(app.key, &insIt->second);
            orderedUnpinned.push_back(&insIt->second);
        }
    }

    // Item 8(b)：当开启「各屏幕 Dock 仅显示当前屏幕已打开应用」时，将未固定应用的窗口按显示器拆分：
    // 主屏 m_items 仅显示归属 m_monitor 的 Recent；其他屏幕的 Recent 归入 m_offPrimaryItems 供对应副屏 Dock 显示！
    std::unordered_map<std::wstring, TrackedApp> primaryUnpinnedStorage;
    std::unordered_map<std::wstring, const TrackedApp*> primaryActiveUnpinned;
    std::vector<const TrackedApp*> primaryOrderedUnpinned;
    struct OffMonAppRec {
        HMONITOR mon = nullptr;
        TrackedApp app;
    };
    std::vector<OffMonAppRec> offPrimaryRecentApps;
    if (perMonMode) {
        for (const TrackedApp* app : orderedUnpinned) {
            TrackedApp onPrimary = *app;
            onPrimary.windows.clear();
            std::unordered_map<HMONITOR, TrackedApp> bySecMon;
            for (const auto& w : app->windows) {
                HMONITOR wm = w.monitor ? w.monitor : m_monitor;
                if (wm == m_monitor) {
                    onPrimary.windows.push_back(w);
                } else {
                    auto& secApp = bySecMon[wm];
                    if (secApp.key.empty()) {
                        secApp = *app;
                        secApp.windows.clear();
                    }
                    secApp.windows.push_back(w);
                }
            }
            if (!onPrimary.windows.empty()) {
                auto [it, ok] = primaryUnpinnedStorage.emplace(onPrimary.key, std::move(onPrimary));
                if (ok) {
                    primaryActiveUnpinned.emplace(it->first, &it->second);
                    primaryOrderedUnpinned.push_back(&it->second);
                }
            }
            for (auto& kv : bySecMon) {
                if (!kv.second.windows.empty()) {
                    offPrimaryRecentApps.push_back({kv.first, std::move(kv.second)});
                }
            }
        }
    }
    const auto& effActiveUnpinned = perMonMode ? primaryActiveUnpinned : activeUnpinned;
    const auto& effOrderedUnpinned = perMonMode ? primaryOrderedUnpinned : orderedUnpinned;

    auto matchesAnyPinned = [&](const ItemEntry& recentItem) -> bool {
        for (const auto& p : m_items) {
            if (!p || p->kind != DockSlotKind::Pinned) continue;
            if (AppResolver::Matches(p->identity, recentItem.identity.exePathLower,
                                     recentItem.identity.aumidLower, recentItem.identity.displayName)) {
                return true;
            }
        }
        return false;
    };

    std::vector<size_t> recentIndices;
    std::vector<dock_sync::RecentSlotState> recentStates;
    for (size_t i = 0; i < m_items.size(); ++i) {
        auto& item = m_items[i];
        if (!item || item->kind != DockSlotKind::Recent) continue;
        recentIndices.push_back(i);

        auto it = effActiveUnpinned.find(item->recentKey);
        const bool hasWin = (it != effActiveUnpinned.end());
        const bool isAlwaysVisGame =
            (item->recentKey == L"canon:leagueoflegends_game" ||
             item->identity.canonicalKey == L"leagueoflegends_game" ||
             game_logic::IsLolGameExecutable(item->identity.exePathLower));
        // 结构不变量防线：若 hasWin == true，说明该应用已通过 matchPinned 验证未被任何固定槽位认领（!claimed[t]）；
        // 严禁此时再由 matchesAnyPinned 误判为 suppressed 导致「删除 -> 30行后重建 appearance=0.05」无限闪烁震荡！
        const bool suppressed = (!m_config.showRunningUnpinned && !isAlwaysVisGame) ||
                                m_suppressedRecentKeys.count(item->recentKey) > 0 ||
                                (!hasWin && matchesAnyPinned(*item));

        dock_sync::RecentSlotState st;
        st.key = item->recentKey;
        st.hasVisibleWindow = hasWin;
        // 未固定在程序坞的软件（Recent）：打开窗口时出现在程序坞，关闭窗口后（!hasWin）立即从程序坞移除，绝不在程序坞残留堆积！
        st.aliveInBackgroundTray = false;
        st.suppressedByUser = suppressed;
        st.lastActiveTickMs = hasWin ? nowMs : item->lastActiveTickMs;
        recentStates.push_back(std::move(st));
    }

    const auto keepMask = dock_sync::ComputeRecentRetentionMask(recentStates, 0);

    std::unordered_set<std::wstring> existingKeys;
    for (size_t k = recentIndices.size(); k > 0; --k) {
        const size_t idx = recentIndices[k - 1];
        auto& item = m_items[idx];
        if (!keepMask[k - 1]) {
            m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(idx));
            changed = true;
            continue;
        }
        auto it = effActiveUnpinned.find(item->recentKey);
        const bool wasRunning = item->running;
        if (it != effActiveUnpinned.end()) {
            item->windows = it->second->windows;
            item->allWindows = it->second->windows;
            item->pids = it->second->pids;
            item->running = true;
            item->backgroundAlive = false;
            item->lastActiveTickMs = nowMs;
            if (it->second->HasForeground() && item->needsAttention) {
                ClearAttentionForItem(*item);
            }
        } else {
            item->windows.clear();
            item->pids.clear();
            item->running = false;
            item->backgroundAlive = recentStates[k - 1].aliveInBackgroundTray;
        }
        if (wasRunning != item->running) changed = true;
        existingKeys.insert(item->recentKey);
    }
    if (m_draggedItem && m_draggedItem->kind == DockSlotKind::Recent && !m_draggedItem->recentKey.empty()) {
        existingKeys.insert(m_draggedItem->recentKey);
    }

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);

    for (const TrackedApp* app : effOrderedUnpinned) {
        if (existingKeys.count(app->key) > 0) continue;

        DockItemConfig cfg;
        cfg.name = app->displayName;
        const bool preferPath = !app->isBrowserPwa &&
            AppResolver::UseDesktopPath(app->exePathLower, app->aumidLower);
        cfg.target = !preferPath && !app->aumid.empty() ? (L"shell:AppsFolder\\" + app->aumid) : app->exePath;
        // Steam 子进程 steamwebhelper.exe 与 Windhawk 子目录 UI\windhawk.exe 归一至稳定主程序路径，确保固定到 Dock 后点击可正常启动与匹配！
        if (!cfg.target.empty() && _wcsnicmp(cfg.target.c_str(), L"shell:AppsFolder\\", 17) != 0) {
            const std::wstring steamFixed = tray_wake::NormalizeSteamExePath(cfg.target);
            if (steamFixed != cfg.target && GetFileAttributesW(steamFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
                cfg.target = steamFixed;
                cfg.name = L"Steam";
            }
            const std::wstring whFixed = tray_wake::NormalizeWindhawkExePath(cfg.target);
            if (whFixed != cfg.target && GetFileAttributesW(whFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
                cfg.target = whFixed;
                cfg.name = L"Windhawk";
            }
        }
        if (app->isBrowserPwa) {
            // 若该 Edge/Chrome PWA 未注册到开始菜单 AppsFolder，则保留窗口级 RelaunchCommand 与图标路径，
            // 确保「在 Dock 中保留」后点击仍能精准启动该网页应用且高清显示站点图标，永不退化回浏览器首页！
            std::wstring afExe, afArgs;
            const bool inAppsFolder =
                !app->aumid.empty() && AppResolver::ResolveAppsFolderLaunchInfo(app->aumid, afExe, afArgs) &&
                !afArgs.empty();
            if (!inAppsFolder && !app->relaunchCommand.empty()) {
                cfg.args = app->relaunchCommand;
            }
            if (!inAppsFolder && !app->relaunchIconResource.empty()) {
                cfg.customIcon = app->relaunchIconResource;
            }
        }

        IconBitmap bmp;
        if (m_config.useMacSystemIcons && !app->isBrowserPwa) {
            bmp = MacAppIcons::TryRenderForTarget(cfg.target, cfg.name, extractPx);
        }
        if (bmp.Empty() && !app->relaunchIconResource.empty()) {
            bmp = IconExtractor::ExtractFromIconResource(app->relaunchIconResource, extractPx);
        }
        if (bmp.Empty()) {
            bmp = IconExtractor::ExtractForWindow(app->PrimaryHwnd(), app->exePath, app->aumid, extractPx);
        }
        auto entry = CreateIconEntry(DockSlotKind::Recent, cfg, std::move(bmp));
        entry->recentKey = app->key;
        entry->identity = AppResolver::ResolveConfigTarget(cfg.target, cfg.name);
        if (app->isBrowserPwa && !app->aumidLower.empty() && entry->identity.aumidLower.empty()) {
            entry->identity.aumidLower = app->aumidLower;
            entry->identity.canonicalKey.clear();
        }
        entry->windows = app->windows;
        entry->allWindows = app->windows;
        entry->pids = app->pids;
        entry->running = true;
        entry->lastActiveTickMs = nowMs;
        entry->appearance.Snap(0.05f);
        entry->indicatorOpacity.Snap(0.0f);

        const int anchorIdx = FindRightAnchorIndex();
        if (anchorIdx >= 0) {
            m_items.insert(m_items.begin() + anchorIdx, std::move(entry));
        } else {
            m_items.push_back(std::move(entry));
        }
        changed = true;
    }

    // 右侧最小化窗口管理区（默认 minimizeToAppIcon=true 时直接最小化到应用自身图标，不创建重复槽位；
    // 仅当用户主动关闭「将窗口最小化到应用程序图标」时，才按 DecideMinimizedSlotBehavior 在右侧显示独立缩略卡片）：
    std::unordered_map<HWND, std::pair<const TrackedApp*, const TrackedWindow*>> activeMinimized;
    std::vector<HWND> orderedMinimized;
    struct OffMonMinRec {
        HMONITOR mon = nullptr;
        const TrackedApp* app = nullptr;
        const TrackedWindow* win = nullptr;
    };
    std::vector<OffMonMinRec> offPrimaryMinimized;
    if (!m_config.stageManagerEnabled && !m_config.minimizeToAppIcon) {
        for (size_t t = 0; t < tracked.size(); ++t) {
            if (!minDecisions[t].createMinimizedTiles) continue;
            const auto& app = tracked[t];
            if (m_suppressedRecentKeys.count(app.key) > 0) continue;
            for (const auto& w : app.windows) {
                if (w.minimized && w.hwnd && IsWindow(w.hwnd) && IsIconic(w.hwnd)) {
                    HMONITOR wm = w.monitor ? w.monitor : m_monitor;
                    if (perMonMode && wm != m_monitor) {
                        if (offPrimaryMinimized.size() < 12) {
                            offPrimaryMinimized.push_back({wm, &app, &w});
                        }
                    } else if (orderedMinimized.size() < 6) {
                        activeMinimized.emplace(w.hwnd, std::make_pair(&app, &w));
                        orderedMinimized.push_back(w.hwnd);
                    }
                }
            }
        }
    }

    std::unordered_set<HWND> existingMin;
    for (size_t i = m_items.size(); i > 0; --i) {
        auto& item = m_items[i - 1];
        if (!item || item->kind != DockSlotKind::Minimized) continue;
        auto it = activeMinimized.find(item->minimizedHwnd);
        if (it == activeMinimized.end()) {
            m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(i - 1));
            changed = true;
        } else {
            item->config.name = L"已最小化：" + it->second.second->title;
            existingMin.insert(item->minimizedHwnd);
        }
    }

    for (HWND h : orderedMinimized) {
        if (existingMin.count(h) > 0) continue;
        const auto [app, win] = activeMinimized[h];
        DockItemConfig cfg;
        cfg.name = L"已最小化：" + win->title;
        const bool preferPath = !app->isBrowserPwa &&
            AppResolver::UseDesktopPath(app->exePathLower, app->aumidLower);
        cfg.target = !preferPath && !app->aumid.empty() ? (L"shell:AppsFolder\\" + app->aumid) : app->exePath;
        IconBitmap bmp;
        if (m_config.useMacSystemIcons && !app->isBrowserPwa) {
            bmp = MacAppIcons::TryRenderForTarget(cfg.target, app->displayName, extractPx);
        }
        if (bmp.Empty() && !app->relaunchIconResource.empty()) {
            bmp = IconExtractor::ExtractFromIconResource(app->relaunchIconResource, extractPx);
        }
        if (bmp.Empty()) {
            bmp = IconExtractor::ExtractForWindow(h, app->exePath, app->aumid, extractPx);
        }
        auto entry = CreateIconEntry(DockSlotKind::Minimized, cfg, std::move(bmp));
        entry->minimizedHwnd = h;
        entry->identity = AppResolver::ResolveConfigTarget(cfg.target, app->displayName);
        if (entry->identity.canonicalKey.empty()) {
            entry->identity.canonicalKey = app->key;
        }
        entry->windows.push_back(*win);
        entry->running = false;
        entry->appearance.Snap(0.05f);

        const int anchorIdx = FindRightAnchorIndex();
        if (anchorIdx >= 0) {
            m_items.insert(m_items.begin() + anchorIdx, std::move(entry));
        } else {
            m_items.push_back(std::move(entry));
        }
        changed = true;
    }

    // Item 8(b)：构建/复用非主屏独立 Recent 与 Minimized 槽位（共享 GPU 表面，不挂入主屏视觉树）
    if (!perMonMode) {
        m_offPrimaryItems.clear();
    } else {
        std::vector<std::unique_ptr<ItemEntry>> nextOff;
        nextOff.reserve(offPrimaryRecentApps.size() + offPrimaryMinimized.size());
        auto findExistingOffRecent = [&](HMONITOR mon, const std::wstring& rKey) -> std::unique_ptr<ItemEntry> {
            for (auto& up : m_offPrimaryItems) {
                if (up && up->kind == DockSlotKind::Recent && up->ownedMonitor == mon && up->recentKey == rKey) {
                    return std::move(up);
                }
            }
            return nullptr;
        };
        auto findExistingOffMin = [&](HMONITOR mon, HWND mh) -> std::unique_ptr<ItemEntry> {
            for (auto& up : m_offPrimaryItems) {
                if (up && up->kind == DockSlotKind::Minimized && up->ownedMonitor == mon && up->minimizedHwnd == mh) {
                    return std::move(up);
                }
            }
            return nullptr;
        };
        for (const auto& rec : offPrimaryRecentApps) {
            auto entry = findExistingOffRecent(rec.mon, rec.app.key);
            if (!entry) {
                DockItemConfig cfg;
                cfg.name = rec.app.displayName;
                cfg.target = !rec.app.aumid.empty() ? (L"shell:AppsFolder\\" + rec.app.aumid) : rec.app.exePath;
                IconBitmap bmp;
                if (m_config.useMacSystemIcons && !rec.app.isBrowserPwa) {
                    bmp = MacAppIcons::TryRenderForTarget(cfg.target, cfg.name, extractPx);
                }
                if (bmp.Empty() && !rec.app.relaunchIconResource.empty()) {
                    bmp = IconExtractor::ExtractFromIconResource(rec.app.relaunchIconResource, extractPx);
                }
                if (bmp.Empty()) {
                    bmp = IconExtractor::ExtractForWindow(rec.app.PrimaryHwnd(), rec.app.exePath, rec.app.aumid,
                                                          extractPx);
                }
                entry = CreateIconEntry(DockSlotKind::Recent, cfg, std::move(bmp));
                entry->recentKey = rec.app.key;
                entry->identity = AppResolver::ResolveConfigTarget(cfg.target, cfg.name);
                if (rec.app.isBrowserPwa && !rec.app.aumidLower.empty() && entry->identity.aumidLower.empty()) {
                    entry->identity.aumidLower = rec.app.aumidLower;
                    entry->identity.canonicalKey.clear();
                }
            }
            entry->ownedMonitor = rec.mon;
            entry->windows = rec.app.windows;
            entry->allWindows = rec.app.windows;
            entry->pids = rec.app.pids;
            entry->running = true;
            entry->lastActiveTickMs = nowMs;
            nextOff.push_back(std::move(entry));
        }
        for (const auto& rec : offPrimaryMinimized) {
            auto entry = findExistingOffMin(rec.mon, rec.win->hwnd);
            if (!entry) {
                DockItemConfig cfg;
                cfg.name = L"已最小化：" + rec.win->title;
                cfg.target = !rec.app->aumid.empty() ? (L"shell:AppsFolder\\" + rec.app->aumid) : rec.app->exePath;
                IconBitmap bmp;
                if (m_config.useMacSystemIcons && !rec.app->isBrowserPwa) {
                    bmp = MacAppIcons::TryRenderForTarget(cfg.target, rec.app->displayName, extractPx);
                }
                if (bmp.Empty() && !rec.app->relaunchIconResource.empty()) {
                    bmp = IconExtractor::ExtractFromIconResource(rec.app->relaunchIconResource, extractPx);
                }
                if (bmp.Empty()) {
                    bmp = IconExtractor::ExtractForWindow(rec.win->hwnd, rec.app->exePath, rec.app->aumid, extractPx);
                }
                entry = CreateIconEntry(DockSlotKind::Minimized, cfg, std::move(bmp));
                entry->minimizedHwnd = rec.win->hwnd;
                entry->identity = AppResolver::ResolveConfigTarget(cfg.target, rec.app->displayName);
                if (entry->identity.canonicalKey.empty()) entry->identity.canonicalKey = rec.app->key;
            }
            entry->ownedMonitor = rec.mon;
            entry->config.name = L"已最小化：" + rec.win->title;
            entry->windows.assign(1, *rec.win);
            entry->allWindows = entry->windows;
            entry->running = false;
            nextOff.push_back(std::move(entry));
        }
        m_offPrimaryItems = std::move(nextOff);
    }

    EnsureSeparator();
    if (changed) {
        ReconcileVisualTree();
        m_layoutStructureChanged = true;
        m_dockForceLayoutPass = true;
    }
    SyncSecondaryDockSlots();
    if (changed) {
        Wake();
    }
}

void DockWindow::ClearAttentionForItem(ItemEntry& item) {
    m_menuBar.ClearTrayAppAttention(item.config.name, L"", item.identity.exePathLower,
                                    item.pids.empty() ? 0 : item.pids.front());
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) {
            sb->ClearTrayAppAttention(item.config.name, L"", item.identity.exePathLower,
                                      item.pids.empty() ? 0 : item.pids.front());
        }
    }
    IslandHubService::NotifyIslandAppHandled(
        item.identity.canonicalKey.empty() ? item.config.name : item.identity.canonicalKey);
    if (item.lastAttentionHwnd) {
        m_latchedFlashHwnds.erase(reinterpret_cast<uintptr_t>(item.lastAttentionHwnd));
    }
    for (const auto& w : item.windows) {
        if (w.hwnd) m_latchedFlashHwnds.erase(reinterpret_cast<uintptr_t>(w.hwnd));
    }
    if (!item.needsAttention && item.unreadCount <= 0 && item.badgeOpacity.target <= 0.0f &&
        item.lastAttentionHwnd == nullptr && item.lastAttentionSession.empty()) {
        return;
    }
    item.needsAttention = false;
    item.unreadCount = 0;
    item.lastAttentionHwnd = nullptr;
    item.lastAttentionSession.clear();
    item.attentionCooldownSec = 0.0f;
    item.nextAttentionBounceTickMs = 0;
    item.badgeOpacity.target = 0.0f;
    if (item.bouncesRemaining > 0) {
        item.bouncesRemaining = 0;
        item.bounceElapsed = -1.0f;
    }
    SyncSecondaryDockSlots();
    Wake();
}

void DockWindow::TriggerAttentionForApp(const std::wstring& appName, const std::wstring& appId, int unreadHint,
                                        HWND targetHwnd, const std::wstring& sessionHint,
                                        const std::wstring& notifTitle, const std::wstring& notifBody) {
    if (appName.empty() && appId.empty()) return;
    if (EvaluateCurrentNotifSilence(m_config, appName, appId, L"", m_quietHoursManuallyOverridden).suppressDockAttention) {
        return;
    }
    HWND fg = GetForegroundWindow();
    wchar_t fgTitleBuf[256]{};
    if (fg && IsWindow(fg)) InternalGetWindowText(fg, fgTitleBuf, ARRAYSIZE(fgTitleBuf));
    const std::wstring fgTitle(fgTitleBuf);
    bool anyFg = false;
    std::wstring matchedExePath;
    int bestUnread = std::max(1, unreadHint);
    const uint64_t nowTick = GetTickCount64();

    for (auto& ptr : m_items) {
        if (!ptr || (ptr->kind != DockSlotKind::Pinned && ptr->kind != DockSlotKind::Recent)) continue;
        if (!AppResolver::MatchesNotificationApp(ptr->identity, appName, appId)) continue;

        bool isFg = false;
        if (targetHwnd != nullptr) {
            isFg = (fg && targetHwnd == fg);
        } else if (!sessionHint.empty()) {
            isFg = (fg && fgTitle.find(sessionHint) != std::wstring::npos);
        } else {
            for (const auto& w : ptr->windows) {
                if (w.foreground || (fg && w.hwnd == fg)) {
                    isFg = true;
                    break;
                }
            }
        }
        if (isFg) {
            anyFg = true;
            continue;
        }

        if (targetHwnd && IsWindow(targetHwnd)) {
            ptr->lastAttentionHwnd = targetHwnd;
        }
        if (!sessionHint.empty()) {
            ptr->lastAttentionSession = sessionHint;
        }

        // 持久保留右上角红点数字角标，同时在开启弹跳提醒时轻跳 2 次引起注意！
        ptr->unreadCount = std::clamp(std::max(ptr->unreadCount + 1, unreadHint), 1, 99999);
        bestUnread = std::max(bestUnread, ptr->unreadCount);
        if (matchedExePath.empty() && !ptr->identity.exePathLower.empty()) {
            matchedExePath = ptr->identity.exePathLower;
        }
        ptr->needsAttention = true;
        ptr->badgeOpacity.target = 1.0f;
        UpdateItemUnreadBadgeSurface(*ptr);
        if (m_config.attentionBounce && m_config.enableBounce &&
            (nowTick - ptr->nextAttentionBounceTickMs >= 2000)) {
            ptr->nextAttentionBounceTickMs = nowTick;
            ptr->bouncesRemaining = std::max(ptr->bouncesRemaining, 2);
            if (ptr->bounceElapsed < 0.0f) ptr->bounceElapsed = 0.0f;
        }
        SyncSecondaryDockSlots();
        Wake();
    }
    // 无论该软件是否固定在底部 Dock，只要不在前台，Finder 栏对应后台图标与灵动岛旁侧圆形应用图标同步提醒！
    if (!anyFg) {
        m_menuBar.TriggerTrayAppAttention(appName, appId);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->TriggerTrayAppAttention(appName, appId);
        }
        if (m_config.dynamicIslandEnabled && m_config.islandWeChatAlert) {
            const std::wstring dispName = appName.empty() ? appId : appName;
            std::wstring normKey = AppResolver::CanonicalAppKey(appId);
            if (normKey.empty()) normKey = AppResolver::CanonicalAppKey(matchedExePath);
            if (normKey.empty()) normKey = AppResolver::CanonicalAppKey(dispName);
            if (appId == L"mail") normKey = L"mail";
            // Item 11A 核心修复：透传来自 WPN Toast / UIA 的真实消息标题与正文，绝不再用占位文案覆盖！
            const std::wstring effTitle = !notifTitle.empty() ? notifTitle : (dispName + L"新消息");
            const std::wstring effBody =
                !notifBody.empty() ? notifBody : (sessionHint.empty() ? L"点击查看最新消息" : sessionHint);
            IslandHubService::WriteIslandLiveEventJson(
                L"im", !normKey.empty() ? normKey : (appId.empty() ? dispName : appId), dispName,
                notification_activation::SourceHint(appId, matchedExePath), effTitle, effBody,
                reinterpret_cast<uintptr_t>(targetHwnd));
        }
    }
}

void DockWindow::ActivateNotificationSource(const SystemNotificationItem& item) {
    auto clearMatchingAttention = [&](HWND activatedHwnd) {
        m_menuBar.ClearTrayAppAttention(item.appName, item.appId);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->ClearTrayAppAttention(item.appName, item.appId);
        }
        IslandHubService::NotifyIslandAppHandled(item.appId.empty() ? item.appName : item.appId);
        for (auto& entryPtr : m_items) {
            if (!entryPtr || (entryPtr->kind != DockSlotKind::Pinned && entryPtr->kind != DockSlotKind::Recent)) {
                continue;
            }
            bool matched = false;
            if (activatedHwnd) {
                for (const auto& w : entryPtr->windows) {
                    if (w.hwnd == activatedHwnd) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && (!item.appName.empty() || !item.appId.empty())) {
                matched = AppResolver::MatchesNotificationApp(entryPtr->identity, item.appName, item.appId);
            }
            if (matched) ClearAttentionForItem(*entryPtr);
        }
    };

    // 来源与正文分离。兼容历史中明确的应用内导航，但不执行正文、猜测的 URL 或任意协议。
    namespace na = notification_activation;
    const bool own = na::Same(item.appId, L"macdock") ||
                     (item.appId.empty() && na::Same(item.appName, L"MacDock"));
    if (own) {
        int tab = -1;
        if (item.launchUri == L"macdock://updates") tab = 7;
        if (item.launchUri == L"macdock://bugs") tab = 9;
        if (item.launchUri == L"macdock://settings") tab = 0;
        if (tab >= 0) {
            clearMatchingAttention(nullptr);
            m_settings.Show(m_config, m_theme, m_dpiScale, tab);
        }
        return;
    }
    auto source = na::Source(na::SourceHint(item.appId, item.exePath));
    if (item.declaredLaunch && na::SupportedProtocol(item.launchUri) &&
        !na::Same(item.launchUri, L"ms-screenclip:")) {
        source = na::Source(item.launchUri);
    }
    // 应用标识优先于模糊标题或同名图标，截图工具打开来源本身而非发起一次新截图。
    if (source.kind == na::Kind::Package || source.kind == na::Kind::Protocol) {
        na::OpenAsync(m_renderHwnd, std::move(source));
        return;
    }

    // A notification carries at most one intent. Resolve its exact executable, window
    // generation and account first. A rejected activation is not a second launch request.
    const auto& targetExe = source.kind == na::Kind::Executable ? source.value : item.exePath;
    const bool byPath = na::IsExecutable(targetExe);
    const auto unavailable = [this](bool ambiguous = false) {
        PostMessageW(m_renderHwnd, notification_activation::kFailed, ambiguous ? 3 : 2, 0);
    };
    const auto activate = [&](activation_policy::WindowKey expected) {
        const auto hwnd = reinterpret_cast<HWND>(expected.hwnd);
        if (!activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd))) return unavailable();
        if (IsHungAppWindow(hwnd)) {
            PostMessageW(m_renderHwnd, notification_activation::kFailed, 4, 0);
            return;
        }
        const auto intent = Launcher::BeginIntent();
        if (Launcher::ActivateTrayIfCurrent(expected, intent)) {
            clearMatchingAttention(hwnd);
        } else if (!activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd))) {
            unavailable();
        }
        // The launcher owns foreground denial, pending and completion receipts.
    };

    // A notification for a concrete window must not be reinterpreted as the
    // first same-name window. A hidden, still-current target may use its own tray.
    if (item.targetHwnd) {
        HWND target = reinterpret_cast<HWND>(item.targetHwnd);
        if (item.targetProof.hwnd != item.targetHwnd ||
            !activation_policy::Same(item.targetProof, Launcher::CurrentWindowKey(target))) return unavailable();
        if (IsWindowVisible(target)) {
            if (!na::MatchesWindow(target, targetExe)) return unavailable();
            wchar_t cls[96]{};
            wchar_t ttl[160]{};
            GetClassNameW(target, cls, ARRAYSIZE(cls));
            InternalGetWindowText(target, ttl, ARRAYSIZE(ttl));
            if (notif_layout::IsInternalTrayOrAuxiliaryWindow(cls, ttl, true)) return unavailable();
            return activate(item.targetProof);
        }
        if (!byPath) return unavailable();
    }

    const auto sessionHint = notif_layout::ExtractWeChatSessionHint(item.title);
    activation_policy::WindowKey best{};
    DWORD selectedPid = 0;
    int rank = 0;
    bool stale = false;
    bool ambiguous = false;
    auto consider = [&](const std::vector<TrackedWindow>& windows, bool isWeChat) {
        for (const auto& w : windows) {
            if (byPath && !w.exePathLower.empty() && !na::Same(targetExe, w.exePathLower)) continue;
            if (!w.IsCurrent() || !IsWindowVisible(w.hwnd)) { stale = true; continue; }
            if (byPath && w.exePathLower.empty() && !na::MatchesWindow(w.hwnd, targetExe)) {
                stale = true;
                continue;
            }
            const DWORD pid = w.pid ? w.pid : w.host.pid;
            if (selectedPid && pid != selectedPid) ambiguous = true;
            selectedPid = pid;
            int score = 1;
            if (!sessionHint.empty() && w.title.find(sessionHint) != std::wstring::npos) {
                score = 3;
            } else if (isWeChat) {
                wchar_t cls[96]{};
                GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
                if (dock_sync::IsWeChatMainWindowCandidate(cls, w.title)) score = 2;
                else if (sessionHint.empty()) { stale = true; continue; }
            }
            if (score > rank) { best = w.host; rank = score; }
        }
    };
    if (!item.targetHwnd) {
        for (const auto& ptr : m_items) {
            if (!ptr || (ptr->kind != DockSlotKind::Pinned && ptr->kind != DockSlotKind::Recent)) continue;
            const auto& id = ptr->identity;
            if (!(byPath && na::Same(targetExe, id.exePathLower)) &&
                !AppResolver::MatchesNotificationApp(id, item.appName, item.appId)) continue;
            consider(ptr->windows, id.canonicalKey == L"wechat" || id.exeNameLower == L"weixin.exe" ||
                                   id.exeNameLower == L"wechat.exe");
        }
        for (const auto& app : m_windowTracker.Apps()) {
            const auto id = AppResolver::ResolveConfigTarget(app.exePath, app.displayName);
            const bool byId = !item.appId.empty() && !app.aumidLower.empty() &&
                              AppResolver::NormalizeLower(item.appId) == app.aumidLower;
            if (!(byPath && na::Same(targetExe, app.exePath)) && !byId &&
                !AppResolver::MatchesNotificationApp(id, item.appName, item.appId)) continue;
            consider(app.windows, id.canonicalKey == L"wechat" || id.exeNameLower == L"weixin.exe" ||
                                  id.exeNameLower == L"wechat.exe");
        }
        if (ambiguous) return unavailable(true);
        if (best) return activate(best);
    }

    // Only use the selected application's unambiguous live tray slot.
    // Menu and worker snapshots are alternate views, not two dispatch attempts.
    std::optional<BackgroundTrayApp> choice;
    const auto collect = [&](const std::vector<BackgroundTrayApp>& list) {
        for (const auto& bg : list) {
            if (item.targetHwnd && bg.pid != item.targetProof.pid &&
                !activation_policy::Same(bg.mainProof, item.targetProof)) continue;
            if (byPath) {
                if (!na::Same(targetExe, bg.exePath)) continue;
            } else {
                const auto id = AppResolver::ResolveConfigTarget(bg.exePath, bg.name);
                if (!AppResolver::MatchesNotificationApp(id, item.appName, item.appId)) continue;
            }
            if (!bg.pid || bg.exePath.empty()) { stale = true; continue; }
            if (item.targetHwnd &&
                (bg.mainProof || bg.isMultiInstanceAccount || bg.pinKey.find(L'#') != std::wstring::npos) &&
                !activation_policy::Same(bg.mainProof, item.targetProof)) {
                // The same host can serve several windows or account slots.
                // A stale peer must not shadow a subsequent exact binding.
                stale = true;
                continue;
            }
            if (choice && (bg.pid != choice->pid || bg.pinKey != choice->pinKey ||
                           !na::Same(bg.exePath, choice->exePath) ||
                           (bg.processBirth && choice->processBirth && bg.processBirth != choice->processBirth) ||
                           bg.notifyUid != choice->notifyUid || bg.notifyUidKnown != choice->notifyUidKnown ||
                           (bg.mainProof && choice->mainProof &&
                            !activation_policy::Same(bg.mainProof, choice->mainProof)) ||
                           (bg.callbackProof && choice->callbackProof &&
                            !activation_policy::Same(bg.callbackProof, choice->callbackProof)))) {
                ambiguous = true;
                break;
            }
            choice = bg;
        }
    };
    collect(m_menuBar.BackgroundApps());
    collect(TrayBridge::GetCachedBackgroundApps());
    if (ambiguous) return unavailable(true);
    if (item.targetHwnd && !activation_policy::Same(item.targetProof, Launcher::CurrentWindowKey(
            reinterpret_cast<HWND>(item.targetHwnd)))) return unavailable();
    if (choice) {
        if (TrayBridge::ActivateOrLaunchBackgroundApp(*choice)) clearMatchingAttention(nullptr);
        return;
    }
    if (stale || item.targetHwnd) return unavailable();
    na::OpenAsync(m_renderHwnd, std::move(source));
}

void DockWindow::ClearAttentionForHwndOrPid(HWND hwnd, DWORD pid) {
    if (hwnd) {
        m_latchedFlashHwnds.erase(reinterpret_cast<uintptr_t>(hwnd));
    }
    if (pid == 0 && hwnd && IsWindow(hwnd)) {
        GetWindowThreadProcessId(hwnd, &pid);
    }
    std::wstring exeLower;
    if (pid != 0) {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            wchar_t buf[MAX_PATH * 2]{};
            DWORD len = ARRAYSIZE(buf);
            if (QueryFullProcessImageNameW(hProc, 0, buf, &len) && len > 0) {
                exeLower = AppResolver::NormalizeLower(std::wstring(buf, len));
            }
            CloseHandle(hProc);
        }
    }
    m_menuBar.ClearTrayAppAttention(L"", L"", exeLower, pid);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->ClearTrayAppAttention(L"", L"", exeLower, pid);
    }
    for (auto& ptr : m_items) {
        if (!ptr || !ptr->needsAttention) continue;
        bool matched = false;
        if (hwnd && ptr->lastAttentionHwnd == hwnd) matched = true;
        else if (pid != 0 && std::find(ptr->pids.begin(), ptr->pids.end(), pid) != ptr->pids.end()) matched = true;
        else if (!exeLower.empty() && AppResolver::Matches(ptr->identity, exeLower, L"")) matched = true;
        if (matched) ClearAttentionForItem(*ptr);
    }
}

void DockWindow::ReconcileRemoteReadAttention() {
    bool anyMenuBarFlashing = m_menuBar.HasFlashingTrayApps();
    if (!anyMenuBarFlashing) {
        for (const auto& sb : m_secondaryMenuBars) {
            if (sb && sb->HasFlashingTrayApps()) {
                anyMenuBarFlashing = true;
                break;
            }
        }
    }
    bool anyDockAttention = false;
    for (const auto& ptr : m_items) {
        if (ptr && ptr->needsAttention) {
            anyDockAttention = true;
            break;
        }
    }
    if (!anyMenuBarFlashing && !anyDockAttention) {
        if (!m_remoteReadWatches.empty()) m_remoteReadWatches.clear();
        return;
    }

    // 枚举所有顶层窗口（含隐藏到托盘的后台主窗如 Weixin.exe / QQ.exe），采集每个进程最新的窗口标题未读数
    std::unordered_map<DWORD, int> maxUnreadByPid;
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* mapPtr = reinterpret_cast<std::unordered_map<DWORD, int>*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == 0) return TRUE;
            wchar_t wTitle[256]{};
            if (InternalGetWindowText(h, wTitle, ARRAYSIZE(wTitle)) > 0) {
                // Item 23：QQ/TIM 群聊窗口标题尾部的 "(8)" 为群成员人数而非未读消息数，严禁开启宽松括号解析！
                const std::wstring exeLow =
                    AppResolver::NormalizeLower(workarea_logic::QueryProcessExeNameSafe(pid));
                const bool isQqProc = (exeLow == L"qq.exe" || exeLow == L"tim.exe");
                const int cnt = notif_layout::ExtractUnreadCountFromText(wTitle, !isQqProc);
                if (cnt > 0) {
                    auto& cur = (*mapPtr)[pid];
                    if (cnt > cur) cur = cnt;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&maxUnreadByPid));

    DWORD fgPid = 0;
    if (HWND fg = GetForegroundWindow()) {
        GetWindowThreadProcessId(fg, &fgPid);
    }

    const auto hubSnap = m_islandHub.Snapshot();
    const uint64_t nowMs = GetTickCount64();

    // 合并主/副菜单栏当前闪烁的 pinKey -> 最早触发时间戳
    std::unordered_map<std::wstring, uint64_t> activeFlashes;
    for (const auto& kv : m_menuBar.FlashingPinStates()) {
        activeFlashes.emplace(kv.first, kv.second);
    }
    for (const auto& sb : m_secondaryMenuBars) {
        if (!sb) continue;
        for (const auto& kv : sb->FlashingPinStates()) {
            auto it = activeFlashes.find(kv.first);
            if (it == activeFlashes.end() || kv.second < it->second) {
                activeFlashes[kv.first] = kv.second;
            }
        }
    }

    // 清理已不再闪烁的观察快照
    for (auto it = m_remoteReadWatches.begin(); it != m_remoteReadWatches.end();) {
        if (activeFlashes.find(it->first) == activeFlashes.end()) {
            it = m_remoteReadWatches.erase(it);
        } else {
            ++it;
        }
    }

    const auto& mbBg = m_menuBar.BackgroundApps();
    const auto cachedBg = mbBg.empty() ? TrayBridge::GetCachedBackgroundApps() : std::vector<BackgroundTrayApp>{};
    const auto& bgList = mbBg.empty() ? cachedBg : mbBg;

    for (const auto& [pinKey, startMs] : activeFlashes) {
        bool isFg = false;
        int winUnread = 0;
        bool isWeChat = (pinKey == L"weixin" || pinKey == L"wechat" ||
                         pinKey.rfind(L"weixin#", 0) == 0 || pinKey.rfind(L"wechat#", 0) == 0);
        std::wstring bgName;
        std::wstring bgExeLower;

        for (const auto& bg : bgList) {
            if (bg.pinKey != pinKey) continue;
            bgName = bg.name;
            bgExeLower = AppResolver::NormalizeLower(bg.exePath);
            if (notif_layout::IsWeChatProcessPath(bgExeLower)) isWeChat = true;
            if (fgPid != 0 && (bg.pid == fgPid ||
                               std::find(bg.pids.begin(), bg.pids.end(), fgPid) != bg.pids.end())) {
                isFg = true;
            }
            if (bg.pid != 0) {
                auto uIt = maxUnreadByPid.find(bg.pid);
                if (uIt != maxUnreadByPid.end()) winUnread = std::max(winUnread, uIt->second);
            }
            for (DWORD p : bg.pids) {
                auto uIt = maxUnreadByPid.find(p);
                if (uIt != maxUnreadByPid.end()) winUnread = std::max(winUnread, uIt->second);
            }
            break;
        }

        auto& watch = m_remoteReadWatches[pinKey];
        if (winUnread > 0) watch.sawWindowTitleUnread = true;
        watch.currentWindowTitleUnread = winUnread;
        if (isWeChat) {
            const bool wxUnread = (hubSnap.wechatUnreadHint > 0);
            if (wxUnread) watch.sawWeChatUnread = true;
            watch.currentWeChatUnread = wxUnread;
        }
        watch.elapsedMs = (nowMs >= startMs) ? (nowMs - startMs) : 0;

        if (isFg || notif_layout::ShouldAutoClearRemoteReadAttention(watch)) {
            m_menuBar.ClearTrayAppAttentionByPinKey(pinKey);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->ClearTrayAppAttentionByPinKey(pinKey);
            }
            // 关键修复：16 秒超时仅用于停止顶部菜单栏图标闪烁，绝不无故擦除程序坞右上角未读数字红点角标！
            // 仅当用户真正切到该软件前台，或明确观测到窗口标题 (N)/微信未读计数已归零时才清除程序坞角标。
            const bool confirmedRead =
                isFg || (watch.sawWindowTitleUnread && watch.currentWindowTitleUnread == 0) ||
                (watch.sawWeChatUnread && !watch.currentWeChatUnread);
            m_remoteReadWatches.erase(pinKey);
            if (confirmedRead) {
                for (auto& ptr : m_items) {
                    if (!ptr || !ptr->needsAttention) continue;
                    if ((!bgExeLower.empty() && AppResolver::Matches(ptr->identity, bgExeLower, L"", bgName)) ||
                        AppResolver::MatchesNotificationApp(ptr->identity, bgName, pinKey)) {
                        ClearAttentionForItem(*ptr);
                    }
                }
            }
        }
    }

    // 同步检查仅固定在 Dock 上的未读角标：若其窗口标题曾带 (N) 未读且在手机查看后归零，同步清除红点
    for (auto& ptr : m_items) {
        if (!ptr || !ptr->needsAttention) continue;
        int winUnread = 0;
        for (DWORD p : ptr->pids) {
            auto uIt = maxUnreadByPid.find(p);
            if (uIt != maxUnreadByPid.end()) winUnread = std::max(winUnread, uIt->second);
        }
        const std::wstring itemKey = L"dock:" + (ptr->identity.canonicalKey.empty()
                                                     ? ptr->identity.exeNameLower
                                                     : ptr->identity.canonicalKey);
        auto& dWatch = m_remoteReadWatches[itemKey];
        if (winUnread > 0) dWatch.sawWindowTitleUnread = true;
        dWatch.currentWindowTitleUnread = winUnread;
        if (dWatch.sawWindowTitleUnread && dWatch.currentWindowTitleUnread == 0) {
            ClearAttentionForItem(*ptr);
            m_remoteReadWatches.erase(itemKey);
        }
    }
}

void DockWindow::ShowOnboardingGuide(int mode) {
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_onboarding.Show(mode, m_theme, actMon, actDpi, m_config.useAppleFont);
}

void DockWindow::TriggerAttentionForHwndOrPid(HWND hwnd, DWORD pid, bool isShake, bool fromShellFlash) {
    // 用户刚点击或右击顶部 Finder 栏后台托盘图标时，彻底屏蔽由跨进程焦点切换派生的虚假 HSHELL_FLASH 闪烁与假通知！
    if (TrayBridge::IsWithinUserTrayClickSuppressionWindow()) {
        return;
    }
    if (hwnd != nullptr) {
        if (!IsWindow(hwnd)) return;
        wchar_t cls[128]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        wchar_t wTitle[256]{};
        InternalGetWindowText(hwnd, wTitle, ARRAYSIZE(wTitle));
        // 彻底拦截不可见的后台托盘消息回调窗、隐藏的 NTQQ Chrome_WidgetWin_1 壳窗及右键菜单弹窗；
        // 但显式放行微信自绘通知卡片 ToastWnd / WeChatNotifyWndForPC。
        const bool isExplicitToast = (wcscmp(cls, L"ToastWnd") == 0 || wcscmp(cls, L"WeChatNotifyWndForPC") == 0);
        const bool visibleNow = (IsWindowVisible(hwnd) != FALSE);
        const bool isHiddenChromeShell =
            !visibleNow && (wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"Chrome_WidgetWin_0") == 0);
        const bool isAuxEvenIfVisible =
            !isExplicitToast && notif_layout::IsInternalTrayOrAuxiliaryWindow(cls, wTitle, true);
        if (isAuxEvenIfVisible || isHiddenChromeShell || (!visibleNow && wTitle[0] == L'\0')) {
            return;
        }
    }
    if (pid == 0 && hwnd && IsWindow(hwnd)) {
        GetWindowThreadProcessId(hwnd, &pid);
    }
    HWND fg = GetForegroundWindow();
    if (hwnd && hwnd == fg && !isShake) return;

    std::wstring exeLower;
    if (pid != 0) {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            wchar_t buf[MAX_PATH * 2]{};
            DWORD len = ARRAYSIZE(buf);
            if (QueryFullProcessImageNameW(hProc, 0, buf, &len) && len > 0) {
                exeLower = AppResolver::NormalizeLower(std::wstring(buf, len));
            }
            CloseHandle(hProc);
        }
    }
    if (notif_layout::IsWeChatProcessPath(exeLower) && GetTickCount64() < m_wechatDetailUntil) return;
    const bool isQqFamily =
        (exeLower.find(L"\\qq.exe") != std::wstring::npos || exeLower == L"qq.exe" ||
         exeLower.find(L"\\tim.exe") != std::wstring::npos || exeLower == L"tim.exe" ||
         exeLower.find(L"qqnt") != std::wstring::npos);

    // Item 23 核心防线（图9/图10）：
    // 1) 按住鼠标左键拖动任意其他软件窗口期间，彻底拦截针对 QQ/TIM 派生的重排闪烁与假注意事件；
    if (!isShake && isQqFamily && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0)) {
        return;
    }
    // 2) Windows FlashWindowEx 每次闪烁周期都会重复发送 HSHELL_FLASH(0x8006)；对同一闪烁会话闩锁去重，
    //    直到该窗口进入前台或已读归零前绝不重复累加角标（根治单条消息或拖窗后角标从 1 累加到 8）！
    if (fromShellFlash && hwnd != nullptr) {
        const uintptr_t hKey = reinterpret_cast<uintptr_t>(hwnd);
        if (m_latchedFlashHwnds.count(hKey) > 0) {
            return;
        }
        if (m_latchedFlashHwnds.size() > 128) {
            m_latchedFlashHwnds.clear();
        }
        m_latchedFlashHwnds.insert(hKey);
    }

    // Item 10C 修复：补齐免打扰/静默时段/黑名单拦截，与 TriggerAttentionForApp 保持一致！
    if (!exeLower.empty()) {
        const auto identChk = AppResolver::ResolveConfigTarget(exeLower, L"");
        const auto silChk = EvaluateCurrentNotifSilence(m_config, identChk.displayName, identChk.canonicalKey,
                                                        exeLower, m_quietHoursManuallyOverridden);
        if (silChk.suppressDockAttention) {
            return;
        }
    }

    // 同步触发顶部菜单栏对应后台常驻图标闪烁（不仅支持微信，所有后台托盘软件来通知均闪烁提醒！）
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (isShake || pid == 0 || pid != fgPid) {
        m_menuBar.TriggerTrayAppAttention(L"", L"", exeLower, pid);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->TriggerTrayAppAttention(L"", L"", exeLower, pid);
        }
    }

    bool sentIslandEvent = false;

    // 关键多窗口修复：仅当未指定具体 hwnd 且该应用已有前台窗口时才跳过；
    // 若明确传入后台聊天窗口 hwnd（如多开微信窗口 B 闪烁/抖动，而窗口 A 在前台），必须正常触发并精准记录 lastAttentionHwnd！
    for (auto& ptr : m_items) {
        if (!ptr || (ptr->kind != DockSlotKind::Pinned && ptr->kind != DockSlotKind::Recent)) continue;
        bool matched = false;
        if (pid != 0 && std::find(ptr->pids.begin(), ptr->pids.end(), pid) != ptr->pids.end()) {
            matched = true;
        } else if (!exeLower.empty() && AppResolver::Matches(ptr->identity, exeLower, L"")) {
            matched = true;
        }
        if (!matched) continue;

        if (!hwnd && !isShake) {
            bool anyFg = false;
            for (const auto& w : ptr->windows) {
                if (w.foreground || (fg && w.hwnd == fg)) {
                    anyFg = true;
                    break;
                }
            }
            if (anyFg) continue;
        }

        if (!IsMessagingOrMailIdentity(ptr->identity)) continue;
        if (hwnd && IsWindow(hwnd)) {
            ptr->lastAttentionHwnd = hwnd;
            wchar_t attnTitle[256]{};
            InternalGetWindowText(hwnd, attnTitle, ARRAYSIZE(attnTitle));
            const std::wstring cleanSession = notif_layout::NormalizePreviewBody(attnTitle, true);
            if (!cleanSession.empty() && cleanSession != L"微信" && cleanSession != L"WeChat" &&
                cleanSession != L"Weixin" && cleanSession != L"QQ" && cleanSession != L"TIM") {
                ptr->lastAttentionSession = cleanSession;
            }
        }
        const uint64_t nowTick = GetTickCount64();
        if (nowTick - ptr->nextAttentionBounceTickMs < 2000) continue;
        ptr->nextAttentionBounceTickMs = nowTick;

        if (isQqFamily) {
            // Item 23：QQ/TIM 在窗口闪烁事件中不盲目 +1 累加，仅提取严格未读数（禁用宽松括号防群人数 (8) 误判）或置首条提醒为 1；
            // 多条真实新消息的数字累加统一由 WPN Toast (DispatchPendingNotifications) 精确驱动！
            int strictTitleUnread = 0;
            if (hwnd && IsWindow(hwnd)) {
                wchar_t flashTitle[256]{};
                InternalGetWindowText(hwnd, flashTitle, ARRAYSIZE(flashTitle));
                strictTitleUnread = notif_layout::ExtractUnreadCountFromText(flashTitle, false);
            }
            if (strictTitleUnread > 0) {
                ptr->unreadCount = std::clamp(std::max(ptr->unreadCount, strictTitleUnread), 1, 99999);
            } else if (ptr->unreadCount <= 0) {
                ptr->unreadCount = 1;
            }
        } else {
            ptr->unreadCount = std::clamp(ptr->unreadCount + 1, 1, 99999);
        }
        ptr->needsAttention = true;
        ptr->badgeOpacity.target = 1.0f;
        UpdateItemUnreadBadgeSurface(*ptr);
        SyncSecondaryDockSlots();
        // 每次来新消息（冷却窗口外）均触发轻巧 2 次弹跳提醒并持久保留右上角数字角标！
        if (m_config.attentionBounce && m_config.enableBounce) {
            ptr->bouncesRemaining = std::max(ptr->bouncesRemaining, 2);
            if (ptr->bounceElapsed < 0.0f) ptr->bounceElapsed = 0.0f;
        }
        if (m_config.dynamicIslandEnabled && m_config.islandWeChatAlert && !sentIslandEvent) {
            sentIslandEvent = true;
            const std::wstring dispName = ptr->config.name.empty() ? ptr->identity.displayName : ptr->config.name;
            const std::wstring keyId =
                ptr->identity.canonicalKey.empty() ? dispName : ptr->identity.canonicalKey;
            IslandHubService::WriteIslandLiveEventJson(
                L"im", keyId, dispName,
                !exeLower.empty() ? exeLower : ptr->identity.exePathLower,
                L"💬 " + dispName + (isShake ? L" 窗口抖动" : L" 新消息"),
                ptr->lastAttentionSession.empty() ? L"点击灵动岛立即打开查看" : ptr->lastAttentionSession,
                reinterpret_cast<uintptr_t>(hwnd));
        }
        Wake();
    }

    // 若该通讯软件未固定在 Dock 上（仅驻留在后台托盘），来消息时同样同步点亮灵动岛提醒与旁侧圆形应用图标！
    if (m_config.dynamicIslandEnabled && m_config.islandWeChatAlert && !sentIslandEvent && !exeLower.empty() &&
        (isShake || pid == 0 || pid != fgPid)) {
        const auto ident = AppResolver::ResolveConfigTarget(exeLower, L"");
        if (IsMessagingOrMailIdentity(ident)) {
            const std::wstring dispName =
                ident.displayName.empty() ? ident.canonicalKey : ident.displayName;
            IslandHubService::WriteIslandLiveEventJson(
                L"im", ident.canonicalKey.empty() ? dispName : ident.canonicalKey, dispName, exeLower,
                L"💬 " + dispName + L" 新消息", L"点击灵动岛查看最新消息",
                reinterpret_cast<uintptr_t>(hwnd));
        }
    }

    // #7 完善 Windows 微信（及聊天窗口抖动）同步：已打开多个聊天窗口或后台收到音频/Toast 脉冲时精准推送至通知中心！
    const bool isWeChatWin = notif_layout::IsWeChatProcessPath(exeLower);
    const bool validWindowTarget = (hwnd && IsWindow(hwnd));
    if ((validWindowTarget && (isWeChatWin || isShake)) || (!validWindowTarget && isWeChatWin && pid != 0 && pid != fgPid)) {
        if (!m_fullscreenActive) {
            wchar_t cls[96]{};
            if (validWindowTarget) GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
            // 排除右下角已独立处理的 ToastWnd 气泡，仅针对聊天窗口、主窗口或微信后台脉冲
            if (!validWindowTarget ||
                (wcscmp(cls, L"ToastWnd") != 0 && wcscmp(cls, L"WeChatNotifyWndForPC") != 0 &&
                 wcscmp(cls, L"SysShadow") != 0 && wcscmp(cls, L"tooltips_class32") != 0)) {
                const uint64_t nowMs = GetTickCount64();
                const uintptr_t key =
                    validWindowTarget ? reinterpret_cast<uintptr_t>(hwnd) : (static_cast<uintptr_t>(pid) | 0x1ULL);
                auto itCd = m_hwndAlertCooldownMs.find(key);
                if (itCd == m_hwndAlertCooldownMs.end() || nowMs - itCd->second >= 3200) {
                    if (m_hwndAlertCooldownMs.size() > 64) m_hwndAlertCooldownMs.clear();
                    m_hwndAlertCooldownMs[key] = nowMs;

                    wchar_t wTitle[256]{};
                    if (validWindowTarget) InternalGetWindowText(hwnd, wTitle, ARRAYSIZE(wTitle));

                    SystemNotificationItem winAlert;
                    winAlert.id = NotificationFeed::AllocateLocalId();
                    winAlert.targetHwnd = validWindowTarget ? reinterpret_cast<uintptr_t>(hwnd) : 0;
                    if (validWindowTarget) {
                        const auto keyAtCapture = Launcher::CurrentWindowKey(hwnd);
                        if (keyAtCapture.pid == pid) winAlert.targetProof = keyAtCapture;
                    }
                    winAlert.exePath = exeLower;
                    FILETIME ft{};
                    GetSystemTimeAsFileTime(&ft);
                    winAlert.arrivalFileTime =
                        static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
                    if (isWeChatWin) {
                        winAlert.appId = L"wechat";
                        winAlert.previewUnavailable = true;
                        notif_layout::FormatWeChatWindowNotification(wTitle, isShake, winAlert.appName,
                                                                     winAlert.title, winAlert.body);
                    } else {
                        if (!exeLower.empty()) {
                            winAlert.appId = AppResolver::CanonicalAppKey(exeLower);
                        }
                        const std::wstring cleanT = notif_layout::NormalizePreviewBody(wTitle, true);
                        winAlert.appName = cleanT.empty() ? L"消息窗口抖动" : cleanT;
                        winAlert.title = L"💬 [" + (cleanT.empty() ? std::wstring(L"聊天窗口") : cleanT) +
                                         L"] 触发窗口抖动提醒";
                        winAlert.body = L"点击此通知立即切换并前置该聊天窗口";
                    }

                    m_notificationFeed.RecordHistoryItem(winAlert);
                    if (m_config.showNotificationBanners) {
                        m_notificationCenter.ShowBanner(winAlert, m_monitor, m_dpiScale, m_theme);
                    }
                    m_menuBar.RefreshStatus();
                }
            }
        }
    }
}

namespace {
bool ShouldBypassGenieMinimize(HWND hwnd, const std::wstring& appKey = L"");
bool ShouldBypassGenieRestore(HWND hwnd, const std::wstring& appKey = L"");
}  // namespace

bool DockWindow::IsBackgroundTrayAliveForIdentity(const ResolvedAppIdentity& identity) const {
    auto matchesList = [&](const std::vector<BackgroundTrayApp>& list) {
        for (const auto& bg : list) {
            if (AppResolver::MatchesTrayApp(identity, bg.exePath, bg.name, bg.pinKey)) {
                return true;
            }
        }
        return false;
    };
    const auto& mbApps = m_menuBar.BackgroundApps();
    if (!mbApps.empty() && matchesList(mbApps)) return true;
    return matchesList(TrayBridge::GetCachedBackgroundApps());
}

bool DockWindow::TryWakeBackgroundTrayApp(const ItemEntry& item) {
    // 飞书 / 豆包 / 豆包工作等 Chromium/Electron 单实例应用不走托盘消息轰炸与隐藏壳窗强显，
    // 返回 false 交由 Launcher::Launch 通过原生单实例引导器干净恢复，彻底杜绝打开卡死！
    if (tray_wake::IsElectronSingleInstanceRelaunchPreferred(item.identity.exeNameLower,
                                                             item.identity.canonicalKey)) {
        return false;
    }
    const auto identity = item.identity;
    auto tryWakeFrom = [&](const std::vector<BackgroundTrayApp>& list) {
        for (const auto& bg : list) {
            if (AppResolver::MatchesTrayApp(identity, bg.exePath, bg.name, bg.pinKey)) {
                if (TrayBridge::ActivateOrLaunchBackgroundApp(bg)) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto mbApps = m_menuBar.BackgroundApps();
    if (!mbApps.empty() && tryWakeFrom(mbApps)) return true;
    // 严禁在 UI 主线程同步调用 TrayBridge::EnumerateBackgroundApps()（跨进程 UIA 扫描会导致 1~2 秒卡死）！
    // 仅查询零阻塞内存缓存；未命中则交由后续 Launcher::Launch 异步通道处理。
    return tryWakeFrom(TrayBridge::GetCachedBackgroundApps());
}

void DockWindow::DispatchPendingNotifications() {
    if (m_fullscreenActive) return;

    SystemNotificationItem banner;
    int dispatched = 0;
    while (dispatched < 3 && m_notificationFeed.PopNewBanner(banner)) {
        ++dispatched;
        const auto sil = EvaluateCurrentNotifSilence(m_config, banner.appName, banner.appId, banner.exePath,
                                                     m_quietHoursManuallyOverridden);
        if (sil.suppressBanner) {
            m_menuBar.RefreshStatus();
            continue;
        }
        const bool wechat = banner.appName == L"微信" || AppResolver::CanonicalAppKey(banner.appId) == L"wechat";
        if (wechat) {
            const auto now = GetTickCount64();
            const bool generic = message_preview::IsFallback(banner.body);
            banner.previewUnavailable = generic;
            if (banner.appId.empty()) banner.appId = L"wechat";
            if (now < m_wechatDetailUntil && (generic ||
                (banner.title == m_lastWeChatTitle && banner.body == m_lastWeChatBody))) continue;
            if (!generic) {
                m_wechatDetailUntil = now + 4800;
                m_lastWeChatTitle = banner.title;
                m_lastWeChatBody = banner.body;
            }
        }
        if (banner.fromPopup && !sil.suppressListAndHistory) m_notificationFeed.RecordHistoryItem(banner);
        const int hint = std::max(notif_layout::ExtractUnreadCountFromText(banner.title, false),
                                  notif_layout::ExtractUnreadCountFromText(banner.body, false));
        const std::wstring sessionHint = notif_layout::ExtractWeChatSessionHint(banner.title);
        const auto& sourceId = banner.appId.empty() && notification_activation::IsExecutable(banner.exePath)
                                   ? banner.exePath : banner.appId;
        TriggerAttentionForApp(banner.appName, sourceId, hint,
                               reinterpret_cast<HWND>(banner.targetHwnd), sessionHint,
                               banner.title, banner.body);
        if (m_config.showNotificationBanners) {
            m_notificationCenter.ShowBanner(banner, m_monitor, m_dpiScale, m_theme);
        }
        m_menuBar.RefreshStatus();
    }
}

void DockWindow::PollBackgroundFeeds() {
    m_settings.PollInstallerStatus();
    ++m_bgPollTick;
    if (m_bgPollTick % 20 == 0) {
        m_recycleBin.RetryUnavailable();
        m_shellMaintenancePending = true;
        Wake();
    }
    const bool genieActive = m_genie.IsAnimating();
    const bool pauseDistractions = m_gameModeActive || m_fullscreenActive;

    // 0. 覆盖升级欢迎提示与启动/定期自动检测官方宣传网站新版本推送
    if (!m_startupUpgradeNotified && m_bgPollTick == 4 && !pauseDistractions) {
        m_startupUpgradeNotified = true;
        wchar_t envBuf[8]{};
        if (GetEnvironmentVariableW(L"MACDOCK_UPGRADE_NOTIFY", envBuf, ARRAYSIZE(envBuf)) > 0 &&
            envBuf[0] == L'1') {
            SetEnvironmentVariableW(L"MACDOCK_UPGRADE_NOTIFY", nullptr);
            SystemNotificationItem upg;
            upg.appName = L"MacDock";
            upg.launchUri = L"macdock://settings";
            upg.title = std::wstring(L"MacDock 已更新至 ") + kMacDockVersionStr;
            upg.body = L"点此通知打开偏好设置，查看本次更新。";
            m_notificationFeed.RecordHistoryItem(upg);
            m_notificationCenter.ShowBanner(upg, m_monitor, m_dpiScale, m_theme);
        }
    }
    if ((!m_startupUpdateChecked && m_bgPollTick == 20) || (m_bgPollTick % 6900 == 0)) {
        m_startupUpdateChecked = true;
        if (m_config.autoCheckUpdates && !pauseDistractions) {
            m_updateChecker.CheckAsync(m_renderHwnd, kUpdateCheckMessage, false);
        }
    }

    const bool stageFlying = m_stageManager.IsFlyAnimating();
    const bool dockAnimBusy = m_dockForceLayoutPass || (m_dragPhase != DragPhase::None) ||
                              m_launchpad.IsAnimating();
    const bool dockHoverOrAnimBusy = dockAnimBusy || m_pointerInside;

    // 顶部菜单栏全屏自适应顶色采样（Genie/Dock 交互动画期间暂停耗时 GDI 桌面采色）
    if (m_config.menuBarEnabled && !pauseDistractions && !genieActive && !dockHoverOrAnimBusy &&
        (m_bgPollTick % 4 == 0)) {
        m_menuBar.RefreshAdaptiveColor();
        if (m_bgPollTick % 20 == 0) {
            HWND fgMonWnd = m_windowTracker.ForegroundWindow();
            HMONITOR fgMon = fgMonWnd ? MonitorFromWindow(fgMonWnd, MONITOR_DEFAULTTONEAREST) : nullptr;
            for (auto& sb : m_secondaryMenuBars) {
                if (sb && sb->Monitor() != fgMon) sb->RefreshAdaptiveColor();
            }
        }
    }

    // 1. 通知与后台消息探测：游戏模式或全屏状态期间彻底静默，避免弹窗或音频扫描扰动玩家帧率！
    if (!pauseDistractions && !genieActive && !dockAnimBusy) {
        if ((m_bgPollTick % 8 == 0) && m_config.suppressNativeToast &&
            m_notificationFeed.SuppressVisibleNativeToasts()) {
            m_notificationFeed.RequestRefresh();
        }
        if ((m_bgPollTick % 4 == 0) && m_notificationFeed.PollWpnFileChanged()) {
            m_notificationFeed.RequestRefresh();
        }
    }
    if (m_bgPollTick % 20 == 0) {
        const auto rawSil = EvaluateCurrentNotifSilence(m_config, L"", L"", L"", false);
        if (!rawSil.quietHoursActive && m_quietHoursManuallyOverridden) {
            m_quietHoursManuallyOverridden = false;
        }
        const auto sil = EvaluateCurrentNotifSilence(m_config, L"", L"", L"", m_quietHoursManuallyOverridden);
        m_notificationCenter.SetSilenceState(m_config.notificationDndEnabled, sil.quietHoursActive);
    }

    // 2. 媒体与低延迟同步歌词（每 260ms 刷新）；同时通过命名管道将最新媒体快照单真源推送给独立灵动岛，消灭双进程重复轮询 SMTC！
    const bool islandPipeConnected = island_ipc::HostPipeServer::Instance().IsClientConnected();
    if ((m_config.showDockMusic || islandPipeConnected) && !pauseDistractions && !genieActive) {
        m_mediaSession.RequestRefresh();
        if (m_config.showDockMusic && !dockAnimBusy) {
            RefreshMusicSlotIfChanged();
        }
        if (islandPipeConnected) {
            const MediaSnapshot ms = m_mediaSession.Snapshot();
            const ULONGLONG nowPipeMs = GetTickCount64();
            const std::wstring sig =
                (ms.hasSession ? L"1|" : L"0|") + std::wstring(ms.playing ? L"1|" : L"0|") + ms.title + L"|" +
                ms.artist + L"|" + ms.sourceApp + L"|" + ms.currentLyric + L"|" + ms.nextLyric + L"|" +
                std::to_wstring(static_cast<int>(ms.positionSec)) + L"|" +
                std::to_wstring(static_cast<int>(ms.durationSec)) + L"|" +
                std::to_wstring(ms.artRevision);
            if (sig != m_lastPipeMediaSig || (ms.playing && nowPipeMs - m_lastPipeMediaPushMs >= 1000)) {
                m_lastPipeMediaSig = sig;
                m_lastPipeMediaPushMs = nowPipeMs;
                island_ipc::HostPipeServer::Instance().EnqueueFrame(
                    island_ipc::BuildMediaFrame(ms.hasSession, ms.playing, ms.title, ms.artist, ms.sourceApp,
                                                ms.positionSec, ms.durationSec, ms.currentLyric, ms.nextLyric,
                                                ms.hasSyncedLyrics, ms.artRevision),
                    /*coalesceMedia=*/true);
            }
        }
    }

    // 3. 微信未读消息轻量探测（660ms 与 ~450ms 托盘闪烁互质采样，零漏检真闪烁且彻底过滤免打扰静默红点）+ 桌面组件 AI/邮箱提醒分发
    if (m_bgPollTick % 3 == 0 && !pauseDistractions && !genieActive && !dockAnimBusy) {
        m_islandHub.PollWeChatLightweight();
        const auto hubSnap = m_islandHub.Snapshot();
        m_desktopWidgets.UpdateAiSnapshot(hubSnap);
        IslandHubAlert alert;
        while (m_islandHub.PopPendingAlert(alert)) {
            if (alert.kind == IslandHubAlert::Kind::WeChatReadCleared) {
                m_menuBar.ClearTrayAppAttention(L"微信", L"wechat");
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->ClearTrayAppAttention(L"微信", L"wechat");
                }
                for (auto& ptr : m_items) {
                    if (ptr && ptr->needsAttention &&
                        AppResolver::MatchesNotificationApp(ptr->identity, L"微信", L"wechat")) {
                        ClearAttentionForItem(*ptr);
                    }
                }
                continue;
            }
            if (alert.kind == IslandHubAlert::Kind::EmailReadCleared) {
                m_menuBar.ClearTrayAppAttention(L"邮件", L"mail");
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->ClearTrayAppAttention(L"邮件", L"mail");
                }
                for (auto& ptr : m_items) {
                    if (ptr && ptr->needsAttention &&
                        AppResolver::MatchesNotificationApp(ptr->identity, L"邮件", L"mail")) {
                        ClearAttentionForItem(*ptr);
                    }
                }
                continue;
            }
            if (alert.kind == IslandHubAlert::Kind::WeChatMessage) {
                if (alert.popup && m_notificationFeed.QueueWeChatPopup(alert.popup, alert.popupPid)) continue;
                if (alert.popup || GetTickCount64() < m_wechatDetailUntil) continue;
                TriggerAttentionForApp(L"微信", L"wechat", hubSnap.wechatUnreadHint, nullptr, L"",
                                       alert.title, alert.body);
            } else if (alert.kind == IslandHubAlert::Kind::NewEmail) {
                TriggerAttentionForApp(L"邮件", L"mail", hubSnap.unreadEmails, nullptr, L"",
                                       alert.title, alert.body);
            }
            SystemNotificationItem hubNotif;
            hubNotif.appName = (alert.kind == IslandHubAlert::Kind::WeChatMessage)
                                   ? L"微信"
                                   : ((alert.kind == IslandHubAlert::Kind::NewEmail) ? L"新邮件提醒" : L"MacDock 提醒");
            if (alert.kind == IslandHubAlert::Kind::WeChatMessage) {
                hubNotif.appId = L"wechat";
                hubNotif.previewUnavailable = true;
            }
            hubNotif.title = alert.title;
            hubNotif.body = alert.body;
            const auto hubSil = EvaluateCurrentNotifSilence(m_config, hubNotif.appName, L"", L"",
                                                            m_quietHoursManuallyOverridden);
            if (!hubSil.suppressListAndHistory) {
                m_notificationFeed.RecordHistoryItem(hubNotif);
            }
            if (m_config.showNotificationBanners && !hubSil.suppressBanner) {
                m_notificationCenter.ShowBanner(hubNotif, m_monitor, m_dpiScale, m_theme);
            }
        }
        ReconcileRemoteReadAttention();
    }

    // 3b. 多显示器 / 虚拟显示器（如 GameViewer / 投屏副屏）热插拔拓扑自愈巡检（约每 1.8s 亚微秒校验一次）
    if (m_bgPollTick % 8 == 0 && !genieActive && !dockAnimBusy) {
        const auto mons = multi_monitor_logic::EnumerateAllMonitorsSorted();
        uint64_t topoSig = 14695981039346656037ULL;
        for (const auto& md : mons) {
            topoSig = (topoSig ^ reinterpret_cast<uintptr_t>(md.handle)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.left)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.top)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.right)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.bottom)) * 1099511628211ULL;
            topoSig = (topoSig ^ (md.isPrimary ? 1ULL : 0ULL)) * 1099511628211ULL;
        }
        if (m_lastMonitorTopologySig == 0) {
            m_lastMonitorTopologySig = topoSig;
        } else if (topoSig != m_lastMonitorTopologySig) {
            RefreshDisplayTopology();
        }
    }

    // 4. 壁纸自动轮换计时检查与 30fps 动态壁纸状态同步（全屏游戏瞬间暂停、返回桌面立即恢复）
    if (m_config.wallpaperMode != L"off" && (m_bgPollTick % 8 == 0)) {
        m_wallpaperMgr.TickDynamicLiveFrame();
    }
    if (m_bgPollTick % 12 == 0 && !pauseDistractions && !genieActive && !dockAnimBusy) {
        if (m_config.wallpaperMode == L"rotate") {
            int newWpIdx = -1;
            if (m_wallpaperMgr.TickRotation(newWpIdx) && newWpIdx >= 0) {
                m_config.wallpaperIndex = newWpIdx;
                m_config.fixedWallpaperPath = m_wallpaperMgr.CurrentWallpaperPath();
                EnqueueConfigSave(m_config);
                if (m_settings.IsVisible()) m_settings.SyncConfig(m_config);
            }
        }
    }

    // 5. 低频空闲态前台快照缓存（前台切换已由 kTimerSnapCache 350ms 即时补拍，此处仅每 ~4.8s 兜底，内部 15s 静态去重）
    if (m_config.enableMinimizeAnim && !genieActive && !stageFlying && !pauseDistractions &&
        !dockHoverOrAnimBusy && !m_launchpad.IsVisible() && (m_bgPollTick % 12 == 0)) {
        if (HWND fg = m_windowTracker.ForegroundWindow()) {
            if (!(ShouldBypassGenieMinimize(fg) && ShouldBypassGenieRestore(fg))) {
                m_genie.CacheWindowSnapshot(fg);
            }
        }
    }

    // 6. 窗口存活兜底（SetWinEventHook 已实时监听窗口开关，空载每 ~4.8s 轻量复核，大幅降低空载 CPU — BUG-11）
    if (m_bgPollTick % 12 == 0) {
        if (genieActive || stageFlying) {
            m_deferredWindowSyncWhileGenie = true;
        } else if (dockAnimBusy && m_deferredInteractivePollTicks < 3) {
            ++m_deferredInteractivePollTicks;
        } else {
            m_deferredInteractivePollTicks = 0;
            m_windowTracker.Refresh();
            SyncRunningApps();
        }
    }
    if (m_bgPollTick % 18 == 0) {
        // A stop/restart in flight is not a user-requested shutdown inside the companion.
        if (!m_islandProcess.IsTransitioning()) {
            const bool islandAlive = m_islandProcess.IsRunning();
            const bool aliveChanged = (islandAlive != m_lastIslandAlive);
            if (!m_config.dynamicIslandEnabled && islandAlive) {
                // 用户从 Dock 图标启动了独立灵动岛，同步开启主程序状态
                m_config.dynamicIslandEnabled = true;
                SaveConfigSync(m_config);
                ApplySuiteModules(kSuiteMenuBar);
                if (m_settings.IsVisible()) m_settings.SyncConfig(m_config);
            } else if (m_config.dynamicIslandEnabled && m_lastIslandAlive && !islandAlive) {
                // 用户在独立灵动岛右键菜单中主动点击了「关闭灵动岛」退出子进程，同步主程序开关状态
                m_config.dynamicIslandEnabled = false;
                SaveConfigSync(m_config);
                ApplySuiteModules(kSuiteMenuBar);
                if (m_settings.IsVisible()) m_settings.SyncConfig(m_config);
            } else if (aliveChanged) {
                ApplySuiteModules(kSuiteMenuBar);
            }
            m_lastIslandAlive = islandAlive;
        }
        m_notificationFeed.RequestRefresh();
    }
    DispatchPendingNotifications();
}

bool DockWindow::ReadDockButton(int vk) const {
#ifdef MACDOCK_INTERNAL_VERIFY
    if (m_internalProbe) return vk == VK_LBUTTON && m_probeButtonDown;
#endif
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool DockWindow::ReadPrimaryButton() const {
#ifdef MACDOCK_INTERNAL_VERIFY
    if (m_internalProbe) return m_probeButtonDown;
#endif
    return ReadDockButton(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON);
}

bool DockWindow::ReadDockCursor(POINT& cursor) const {
#ifdef MACDOCK_INTERNAL_VERIFY
    if (m_internalProbe) {
        cursor = m_probeCursor;
        return true;
    }
#endif
    return GetCursorPos(&cursor) != FALSE;
}

bool DockWindow::CanWakeDockAtEdge() const {
    return m_occludedHide && !m_revealState.revealActive && !m_gameModeActive &&
           !m_screenshotPassThroughActive && !m_taskbar.IsSystemTaskbarTemporaryVisible() &&
           !m_sessionLocked && !m_systemSleeping && m_displayAvailable && !m_updatingMonitor && !m_changingDisplays;
}

void DockWindow::WakeDockAtEdge(const POINT* queuedOrigin) {
    if (!CanWakeDockAtEdge()) return;
    const dock_hide_logic::DockScreenMetrics sm{
        DockLayout::ParseOrientation(m_config.dockPosition), m_dpiScale,
        m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
        m_windowLeftPx, m_windowTopPx};
    // An edge guard belongs to Explorer, not necessarily this Dock's monitor.
    // Recheck both endpoints: the cursor can move while the event is queued.
    POINT live{};
    if ((queuedOrigin && !dock_hide_logic::IsPointAtDockWakeEdge(*queuedOrigin, sm)) ||
        !ReadDockCursor(live) || !dock_hide_logic::IsPointAtDockWakeEdge(live, sm)) {
        return;
    }
    m_pointerDipX = static_cast<float>(live.x - m_windowLeftPx) / m_dpiScale;
    m_pointerDipY = static_cast<float>(live.y - m_windowTopPx) / m_dpiScale;
    m_pointerInside = true;
    if (m_revealState.revealPending) return;
    m_revealState.revealPending = true;
    // SyncInputWindowBounds restores a retracted fullscreen input on demand.
    // Do not reorder all topmost windows on every posted hover or timer tick.
    m_dockForceLayoutPass = true;
    Wake();
}

void DockWindow::SetEdgePolling(bool enabled) {
    if (enabled == m_edgePollArmed) return;
    if (enabled) {
        // Repeated SetTimer on this id resets its deadline and can starve a
        // legitimate edge wake during a stream of occlusion notifications.
        m_edgePollArmed = m_renderHwnd && SetTimer(m_renderHwnd, kTimerEdgeReveal, 60, nullptr) != 0;
    } else {
        if (m_renderHwnd) KillTimer(m_renderHwnd, kTimerEdgeReveal);
        m_edgePollArmed = false;
    }
}

void DockWindow::RefreshEdgePolling() {
    const bool available = m_shellCallbacksReady && !m_sessionLocked && !m_systemSleeping &&
        !m_taskbar.IsSystemTaskbarTemporaryVisible();
    SetEdgePolling(available && (CanWakeDockAtEdge() ||
        std::any_of(m_secondaryDocks.begin(), m_secondaryDocks.end(),
                    [](const auto& sd) { return sd && sd->NeedsEdgePoll(); })));
}

bool DockWindow::InputSuppressed() const {
    return m_gameModeActive || m_screenshotPassThroughActive || m_sessionLocked || m_systemSleeping ||
           !m_displayAvailable || m_updatingMonitor || m_changingDisplays;
}

bool DockWindow::HotkeyInputSuppressed() const {
    return m_hotkeyTransitionDepth != 0 || InputSuppressed();
}

void DockWindow::EndHotkeyTransition() {
    // The exit boundary matters: key messages posted while the UI was still
    // restoring its state must not become eligible once the guard drops.
    m_hotkeyTransitionTick = GetTickCount64();
    m_hotkeys.CancelQueuedWinDigitRequests();
    --m_hotkeyTransitionDepth;
}

bool DockWindow::CanDeliverQueuedHotkey(HWND hwnd, DWORD queuedAt) const {
    if (hwnd != m_renderHwnd || !m_shellCallbacksReady || HotkeyInputSuppressed()) return false;
    if (!m_hotkeyTransitionTick) return true;
    const uint64_t now = GetTickCount64();
    const DWORD queuedAge = static_cast<DWORD>(now) - queuedAt;
    // Message time is a DWORD uptime clock. Compare bounded ages across wrap,
    // and cancel equal-tick messages when their order cannot be proven.
    return now >= *m_hotkeyTransitionTick && queuedAge < 0x80000000u &&
           static_cast<uint64_t>(queuedAge) < now - *m_hotkeyTransitionTick;
}

void DockWindow::ResetInteractionAfterTransition(bool preserveOtherPreview) {
    const HotkeyTransitionScope shortcuts{*this};
    ++m_inputEpoch;
    m_sizeDrag.reset();
    m_dividerTap=0;
    m_inputSurface.passive = {};
    m_hotkeyTransitionTick = GetTickCount64();
    m_hotkeys.CancelQueuedWinDigitRequests();
    m_stageSwitcher.Cancel();
    if (m_dropTarget) m_dropTarget->CancelDragSession();
    SetEdgePolling(false);
    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->ResetInteractionAfterTransition(m_sessionLocked || m_systemSleeping);
    }
    if (m_dragPhase == DragPhase::Active || m_draggedItem) CancelDrag();
    if (m_extDropActive) HandleExternalDragLeave();
    m_dragPhase = DragPhase::None;
    m_pressedIndex = -1;
    m_pressedId = 0;
    m_middlePressedId = 0;
    m_rightPressedId = 0;
    m_rightPressedBlank = false;
    if (m_inputHwnd && GetCapture() == m_inputHwnd) {
        m_releasingCapture = true;
        ReleaseCapture();
        m_releasingCapture = false;
    }
    m_pointerInside = false;
    m_trackingLeave = false;
    m_revealState = {};
    m_lastInputRectPx = {};
    m_dockForceLayoutPass = true;
    if (!preserveOtherPreview) DismissPreview(false);
    m_tooltip.HideImmediately();
}

// The 220 ms occlusion patrol is slower than edge polling but can be
// faster than the user's requested reveal delay. A stationary edge outside
// the plate is a valid pending contact, not a missing mouse-leave event.
bool DockWindow::ApplyDockHideState(bool wantHide, bool effectiveFullscreen, const RECT& dockVisualRect) {
    const auto liveContact = [&](POINT cursor) {
        if ((!m_revealState.revealPending && !m_revealState.revealActive) || InputSuppressed() ||
            m_taskbar.IsSystemTaskbarTemporaryVisible()) return false;
        const dock_hide_logic::DockScreenMetrics sm{
            DockLayout::ParseOrientation(m_config.dockPosition), m_dpiScale,
            m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
            m_windowLeftPx, m_windowTopPx};
        return dock_hide_logic::IsPointAtDockWakeEdge(cursor, sm);
    };
    if (wantHide != m_occludedHide || effectiveFullscreen != m_fullscreenActive) {
        m_occludedHide = wantHide;
        m_fullscreenActive = effectiveFullscreen;
        if (!wantHide) {
            m_revealState = {};
            m_dockForceLayoutPass = true;
            // Never expose the transparent visual host before its input.
            if (!effectiveFullscreen && m_renderHwnd && !m_layout.items.empty()) SyncInputWindowBounds(m_layout);
        } else if (m_dragPhase != DragPhase::Active && !m_extDropActive && m_pressedIndex < 0) {
            POINT cursor{};
            const bool present = ReadDockCursor(cursor);
            if (!present || !liveContact(cursor)) {
                m_revealState = {};
                if (present && !PtInRect(&dockVisualRect, cursor)) {
                    m_pointerInside = false;
                    m_trackingLeave = false;
                }
            }
            m_dockForceLayoutPass = true;
        }
        return true;
    }
    if (wantHide && m_pointerInside && m_dragPhase != DragPhase::Active && !m_extDropActive &&
        m_pressedIndex < 0 && !m_contextMenu.IsVisibleFor(ContextMenuSource::Dock) &&
        !m_preview.IsVisible() && !m_musicPopup.IsVisible() && !m_trayPopup.IsDockAnchored() &&
        !m_stackPopup.IsVisible()) {
        POINT cursor{};
        if (ReadDockCursor(cursor) && !PtInRect(&dockVisualRect, cursor) && !liveContact(cursor)) {
            m_pointerInside = false;
            m_trackingLeave = false;
            Wake();
        }
    }
    return false;
}

void DockWindow::CheckOcclusion() {
    // Appbar and focus callbacks may synchronously redispatch window messages.
    // The outer pass reads the live state; the regular timer covers later changes.
    if (m_checkingOcclusion || m_syncingTopology || m_routingScreenshots || m_recoveringDevice || m_changingDisplays ||
        m_closingDisplays || m_displayRefreshPending || m_sessionLocked || m_systemSleeping ||
        !m_displayAvailable || m_updatingMonitor) return;
    m_checkingOcclusion = true;
    struct ResetCheck { bool& flag; ~ResetCheck() { flag = false; } } reset{m_checkingOcclusion};
    // Hold the active child across callbacks. Session teardown can clear the
    // owning vectors immediately; a hotplug must cancel this stale pass too.
    const auto current = [this] {
        return !m_closingDisplays && m_displayAvailable && !m_displayRefreshPending &&
               !m_sessionLocked && !m_systemSleeping;
    };
    const int plateThick =
        static_cast<int>(std::ceil((m_config.iconSize + m_config.paddingY * 2.0f) * m_dpiScale));
    const int margin = static_cast<int>(std::ceil(m_config.bottomMargin * m_dpiScale));
    // 智能隐藏「靠近」感知缓冲（20 DIP）：窗口尚未压住图标、刚接近程序坞边缘时即灵敏收起！
    const int proximityPx = std::max(14, static_cast<int>(std::lround(20.0f * m_dpiScale)));
    const int sidePadPx = std::max(8, static_cast<int>(std::lround(12.0f * m_dpiScale)));
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    RECT dockVisualRect{};
    RECT dockRect{};
    if (ori == DockOrientation::Bottom) {
        const bool hasPlate = (m_layout.plateWidth >= 16.0f);
        const int l = hasPlate
                          ? (m_windowLeftPx + static_cast<int>(std::floor(m_layout.plateX * m_dpiScale)))
                          : (m_monitorLeftPx + (m_monitorRightPx - m_monitorLeftPx) / 6);
        const int r = hasPlate
                          ? (m_windowLeftPx +
                             static_cast<int>(std::ceil((m_layout.plateX + m_layout.plateWidth) * m_dpiScale)))
                          : (m_monitorRightPx - (m_monitorRightPx - m_monitorLeftPx) / 6);
        dockVisualRect = {l, m_monitorBottomPx - margin - plateThick, r, m_monitorBottomPx};
        dockRect = {std::max<LONG>(m_monitorLeftPx, l - sidePadPx),
                    std::max<LONG>(m_monitorTopPx, dockVisualRect.top - proximityPx),
                    std::min<LONG>(m_monitorRightPx, r + sidePadPx), m_monitorBottomPx};
    } else if (ori == DockOrientation::Top) {
        const bool hasPlate = (m_layout.plateWidth >= 16.0f);
        const int l = hasPlate
                          ? (m_windowLeftPx + static_cast<int>(std::floor(m_layout.plateX * m_dpiScale)))
                          : (m_monitorLeftPx + (m_monitorRightPx - m_monitorLeftPx) / 6);
        const int r = hasPlate
                          ? (m_windowLeftPx +
                             static_cast<int>(std::ceil((m_layout.plateX + m_layout.plateWidth) * m_dpiScale)))
                          : (m_monitorRightPx - (m_monitorRightPx - m_monitorLeftPx) / 6);
        dockVisualRect = {l, m_windowTopPx, r, m_windowTopPx + margin + plateThick};
        dockRect = {std::max<LONG>(m_monitorLeftPx, l - sidePadPx), m_windowTopPx,
                    std::min<LONG>(m_monitorRightPx, r + sidePadPx),
                    std::min<LONG>(m_monitorBottomPx, dockVisualRect.bottom + proximityPx)};
    } else if (ori == DockOrientation::Left) {
        const bool hasPlate = (m_layout.plateHeight >= 16.0f);
        const int t = hasPlate
                          ? (m_windowTopPx + static_cast<int>(std::floor(m_layout.plateY * m_dpiScale)))
                          : (m_monitorTopPx + (m_monitorBottomPx - m_monitorTopPx) / 6);
        const int b = hasPlate
                          ? (m_windowTopPx +
                             static_cast<int>(std::ceil((m_layout.plateY + m_layout.plateHeight) * m_dpiScale)))
                          : (m_monitorBottomPx - (m_monitorBottomPx - m_monitorTopPx) / 6);
        dockVisualRect = {m_monitorLeftPx, t, m_monitorLeftPx + margin + plateThick, b};
        dockRect = {m_monitorLeftPx, std::max<LONG>(m_monitorTopPx, t - sidePadPx),
                    std::min<LONG>(m_monitorRightPx, dockVisualRect.right + proximityPx),
                    std::min<LONG>(m_monitorBottomPx, b + sidePadPx)};
    } else {
        const bool hasPlate = (m_layout.plateHeight >= 16.0f);
        const int t = hasPlate
                          ? (m_windowTopPx + static_cast<int>(std::floor(m_layout.plateY * m_dpiScale)))
                          : (m_monitorTopPx + (m_monitorBottomPx - m_monitorTopPx) / 6);
        const int b = hasPlate
                          ? (m_windowTopPx +
                             static_cast<int>(std::ceil((m_layout.plateY + m_layout.plateHeight) * m_dpiScale)))
                          : (m_monitorBottomPx - (m_monitorBottomPx - m_monitorTopPx) / 6);
        dockVisualRect = {m_monitorRightPx - margin - plateThick, t, m_monitorRightPx, b};
        dockRect = {std::max<LONG>(m_monitorLeftPx, dockVisualRect.left - proximityPx),
                    std::max<LONG>(m_monitorTopPx, t - sidePadPx), m_monitorRightPx,
                    std::min<LONG>(m_monitorBottomPx, b + sidePadPx)};
    }

    const HWND captureCandidate = workarea_logic::FindActiveScreenshotOverlayWindow();
    const bool tempTaskbarVis = m_taskbar.IsSystemTaskbarTemporaryVisible();
    if (SyncScreenshotPassThrough(captureCandidate, tempTaskbarVis, true)) return;

    const bool effDockHideMax = dock_hide_logic::EffectiveDockHideOnMaximized(
        m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool effMenuReserveTop = dock_hide_logic::EffectiveMenuBarReserveOnMaximized(
        m_config.menuBarReserveTop, m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const int topBarHeightPx =
        (m_menuBar.IsEnabled() && m_menuBar.Position() == L"top") ? m_menuBar.HeightPx() : 0;
    const OcclusionState st = FullscreenDetector::Detect(m_monitor, dockRect, m_config.smartHide,
                                                         effDockHideMax, topBarHeightPx);
    const bool wantGameMode = m_config.gameModeAutoDetect && st.gameMode;
    const bool effectiveFullscreen = st.fullscreen || wantGameMode;

    if (wantGameMode != m_gameModeActive) {
        const HotkeyTransitionScope shortcuts{*this};
        m_gameModeActive = wantGameMode;
        PauseAudioPulseIfNeeded();
        ResetInteractionAfterTransition();
        perf_state::SetFullscreenOrGameActive(m_gameModeActive || m_fullscreenActive);
        if (m_lastPipeGameMode != m_gameModeActive) {
            m_lastPipeGameMode = m_gameModeActive;
            island_ipc::HostPipeServer::Instance().EnqueueFrame(
                island_ipc::BuildGameModeFrame(m_gameModeActive));
        }
        m_hotkeys.SetGameModeSuspended(m_gameModeActive);
        m_doubleCtrl.SetGameModeSuspended(m_gameModeActive);
        const bool menuOccupyingTop = m_config.menuBarEnabled && !m_config.menuBarAutoHide &&
                                      !m_config.hideOnMaximized && (m_config.menuBarPosition == L"top");
        if (m_gameModeActive) {
            LOG(L"DockWindow: Game Mode ACTIVATED (hotkeys/hotcorners/notifications paused)");
            ApplySuiteModules(kSuiteHotkeys);
            m_notificationFeed.ConfigureNativeToastSuppression(
                m_config.suppressNativeToast, m_renderHwnd, kToastInterceptedMessage, false,
                menuOccupyingTop, kAttentionPopupMessage, kWindowShakeAlertMessage);
            m_notificationCenter.ClearPendingBanners();
            m_snapPopup.Hide();
            m_quickSearch.Hide();
            m_revealState = {};
            m_pointerInside = false;
        } else {
            LOG(L"DockWindow: Game Mode DEACTIVATED (normal features restored)");
            ApplySuiteModules(kSuiteHotkeys);
            m_notificationFeed.ConfigureNativeToastSuppression(
                m_config.suppressNativeToast, m_renderHwnd, kToastInterceptedMessage,
                m_config.relocateThirdPartyPopups, menuOccupyingTop, kAttentionPopupMessage,
                kWindowShakeAlertMessage);
        }
    }
    if (effectiveFullscreen && !m_fullscreenActive) {
        m_notificationCenter.ClearPendingBanners();
    }

    // Follow the Dock monitor even when it is not Explorer's primary monitor.
    const HWND monitorTray = dock_display::TrayOnDockMonitor(m_monitor);

    // Item 4：仅在全屏游戏模式下禁用底边触边唤出；普通全屏应用（浏览器 F11 / 全屏办公 / 播放器）允许触边滑出 Dock 切换应用或退出全屏！
    const bool suppressDockEdgeInput = m_gameModeActive;
    const bool hideInputWhileFullRetracted =
        m_config.hideOnFullscreen && effectiveFullscreen && m_inputSurface.shape.collapsed;
    if (suppressDockEdgeInput || hideInputWhileFullRetracted) {
        if (suppressDockEdgeInput) {
            m_revealState = {};
            m_pointerInside = false;
        }
        if (m_inputHwnd && IsWindowVisible(m_inputHwnd)) {
            ShowWindow(m_inputHwnd, SW_HIDE);
        }
    } else if (m_inputHwnd) {
        const RECT render{m_windowLeftPx, m_windowTopPx, m_windowLeftPx + m_windowWidthPx, m_windowTopPx + m_windowHeightPx};
        if (!m_inputSurface.Healthy(m_inputHwnd, m_lastInputRectPx, m_screenshotPassThroughActive || m_inputSurface.shape.collapsed) ||
            !dock_display::MatchesPlacement(m_renderHwnd, render)) {
            // Let layout seat the input window and show it in the same move.
            m_dockForceLayoutPass = true;
            m_taskbar.RefreshEdgeGuardOrder();
            Wake();
        } else if (tempTaskbarVis) {
            dock_display::RepairDockLayer(m_renderHwnd, monitorTray, true);
            dock_display::RepairDockLayer(m_inputHwnd, monitorTray, true);
            SyncInputWindowBounds(m_layout);
        } else if (!m_contextMenu.IsVisible() && !m_preview.IsVisible() && !m_musicPopup.IsVisible() &&
                   !m_trayPopup.IsVisible() && !m_stackPopup.IsVisible()) {
            // Repair an actual inversion against this monitor's taskbar only.
            // A different topmost utility is not a reason to race Z order.
            dock_display::RepairDockLayer(m_renderHwnd, monitorTray, false);
            dock_display::RepairDockLayer(m_inputHwnd, monitorTray, false);
            if (!dock_display::PairedZ(m_inputHwnd, m_renderHwnd)) SyncInputWindowBounds(m_layout);
        }
    }

    const bool wasFullscreenBefore = m_fullscreenActive.load(std::memory_order_acquire);
    if (effectiveFullscreen) {
        m_taskbar.SetFullscreenPaused(true);
        m_menuBar.SetFullscreenHidden(true);
    } else {
        m_menuBar.SetFullscreenHidden(false);
        m_taskbar.SetFullscreenPaused(false);
        if (wasFullscreenBefore) {
            m_workAreaRepairRetries = 0;
            ApplyTaskbarMode();
            if (m_renderHwnd) {
                SetTimer(m_renderHwnd, kTimerRefitWorkArea, 420, nullptr);
            }
        }
    }
    // 当开启「预留顶栏工作区」或「窗口最大化时仅隐藏 Dock（保留菜单栏）」时，顶栏绝不因窗口最大化而隐藏；
    // 若有刚最大化的窗口尚未对齐顶栏下沿，立即自适应重对齐工作区，彻底杜绝遮挡右上角最小化/最大化/关闭按钮！
    const bool keepMenuOnMax = effMenuReserveTop && (m_menuBar.Position() == L"top");
    const bool finderMaxHide = dock_hide_logic::ShouldAutoHideMenuBarForState(
        false, m_config.hideOnMaximized, st.hasMaximized,
        (m_menuBar.Position() == L"top" && st.topBarOverlapped), keepMenuOnMax);
    m_menuBar.SetMaximizedAutoHide(finderMaxHide);
    m_stageManager.SetFullscreenHidden(effectiveFullscreen);

    if (!effectiveFullscreen && m_config.menuBarEnabled && !m_menuBar.EffectiveAutoHide()) {
        m_menuBar.EnsureTopmostAboveNormalWindows();
        if (effMenuReserveTop && (m_bgPollTick % 6 == 0) && m_monitor) {
            MONITORINFO miChk{sizeof(miChk)};
            if (GetMonitorInfoW(m_monitor, &miChk)) {
                const UINT mbEdge = m_menuBar.Edge();
                const int mbThick = m_menuBar.ThicknessPx();
                const bool menuWorkLost =
                    (mbEdge == ABE_TOP && miChk.rcWork.top < miChk.rcMonitor.top + mbThick - 1) ||
                    (mbEdge == ABE_LEFT && miChk.rcWork.left < miChk.rcMonitor.left + mbThick - 1) ||
                    (mbEdge == ABE_RIGHT && miChk.rcWork.right > miChk.rcMonitor.right - mbThick + 1);
                if (menuWorkLost) {
                    // Item 19 & BUG-1：限制单次拓扑/配置周期内连续工作区修复重试上限（<=3 次），
                    // 修复时必须先调 m_menuBar.EnsureWorkAreaReserved() 补注册顶栏 AppBar，再调 ApplyTaskbarMode()！
                    if (m_workAreaRepairRetries < 3) {
                        ++m_workAreaRepairRetries;
                        m_menuBar.EnsureWorkAreaReserved();
                        ApplyTaskbarMode();
                    }
                } else {
                    m_workAreaRepairRetries = 0;
                    if (st.topBarOverlapped) {
                        TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
                    }
                }
            }
        }
    }

    // 副屏菜单栏各自独立检测该屏幕全屏与最大化状态，副屏全屏/最大化时仅隐藏该副屏顶栏，绝不影响主屏办公！
    if (!current()) return;
    for (size_t i = 0; i < m_secondaryMenuBars.size(); ++i) {
        const auto sb = m_secondaryMenuBars[i];
        if (!sb || !sb->IsEnabled() || sb->TemporaryInputPassThrough()) continue;
        HMONITOR smon = sb->Monitor();
        if (!smon && sb->Hwnd()) smon = MonitorFromWindow(sb->Hwnd(), MONITOR_DEFAULTTONULL);
        const int secTopBarPx = (sb->Position() == L"top") ? sb->HeightPx() : 0;
        const OcclusionState secSt =
            smon ? FullscreenDetector::Detect(smon, RECT{0, 0, 1, 1}, false, effDockHideMax,
                                              secTopBarPx)
                 : OcclusionState{};
        const bool secFull = secSt.fullscreen || (m_config.gameModeAutoDetect && secSt.gameMode);
        sb->SetFullscreenHidden(secFull);
        if (!current()) return;
        const bool secKeepMenuOnMax = effMenuReserveTop && (sb->Position() == L"top");
        sb->SetMaximizedAutoHide(dock_hide_logic::ShouldAutoHideMenuBarForState(
            false, m_config.hideOnMaximized, secSt.hasMaximized,
            (sb->Position() == L"top" && secSt.topBarOverlapped), secKeepMenuOnMax));
        if (!current()) return;
        if (!secFull && !sb->EffectiveAutoHide()) {
            sb->EnsureTopmostAboveNormalWindows();
            if (!current()) return;
            if (effMenuReserveTop && (m_bgPollTick % 6 == 0) && smon) {
                MONITORINFO miSec{sizeof(miSec)};
                if (GetMonitorInfoW(smon, &miSec)) {
                    const UINT secEdge = sb->Edge();
                    const int secThick = sb->ThicknessPx();
                    const bool secWorkLost =
                        (secEdge == ABE_TOP && miSec.rcWork.top < miSec.rcMonitor.top + secThick - 1) ||
                        (secEdge == ABE_LEFT && miSec.rcWork.left < miSec.rcMonitor.left + secThick - 1) ||
                        (secEdge == ABE_RIGHT && miSec.rcWork.right > miSec.rcMonitor.right - secThick + 1);
                    int& secRetries = m_secondaryWorkAreaRepairRetries[smon];
                    if (secWorkLost) {
                        if (secRetries < 3) {
                            ++secRetries;
                            sb->EnsureWorkAreaReserved();
                            if (!current()) return;
                        }
                    } else {
                        secRetries = 0;
                        if (secKeepMenuOnMax && secSt.topBarOverlapped) {
                            TaskbarController::RefitMaximizedWindowsToWorkArea(smon);
                            if (!current()) return;
                        }
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
        const auto sd = m_secondaryDocks[i];
        if (sd) sd->CheckOcclusion(m_gameModeActive, tempTaskbarVis,
                                   workarea_logic::ScreenshotOverlayForMonitor(captureCandidate, sd->Monitor()));
        if (!current()) return;
    }

    const bool wantHide = dock_hide_logic::ShouldHideDockForState(
        m_config.alwaysAutoHide, m_config.hideOnFullscreen, effDockHideMax, m_config.smartHide,
        wantGameMode, effectiveFullscreen, st.hasMaximized, st.occluded);

    if (ApplyDockHideState(wantHide, effectiveFullscreen, dockVisualRect)) {
        PauseAudioPulseIfNeeded();
        const bool isFullOrGameNow = (m_gameModeActive || m_fullscreenActive);
        perf_state::SetFullscreenOrGameActive(isFullOrGameNow);
        // Item 6：向独立灵动岛进程实时推送主进程游戏模式/全屏遮挡判定，确保灵动岛自动避让与恢复 100% 同步！
        if (HWND hIsl = island_ipc::FindManagedIslandWindow()) {
            PostMessageW(hIsl, WM_APP + 215, isFullOrGameNow ? 1 : 0, m_gameModeActive ? 1 : 0);
        }
        LOG(L"DockWindow: occludedHide=%d (max=%d[%s] occ=%d[%s] full=%d smart=%d dockHideMax=%d hideBothMax=%d always=%d dockRc=[%ld,%ld,%ld,%ld])",
            m_occludedHide ? 1 : 0, st.hasMaximized ? 1 : 0, st.maximizedReason.c_str(),
            st.occluded ? 1 : 0, st.occludedReason.c_str(), effectiveFullscreen ? 1 : 0,
            m_config.smartHide ? 1 : 0, m_config.dockHideOnMaximized ? 1 : 0,
            m_config.hideOnMaximized ? 1 : 0, m_config.alwaysAutoHide ? 1 : 0,
            dockRect.left, dockRect.top, dockRect.right, dockRect.bottom);
        Wake();
    }
    RefreshEdgePolling();
}

MenuBarWindow::Callbacks DockWindow::MakeMenuBarCallbacks() {
    return {
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale); },
        [this](int tabIdx) { m_settings.Show(m_config, m_theme, m_dpiScale, tabIdx); },
        [this]() { ToggleIPhoneMirror(); },
        [this]() {
            DockConfig next = m_config;
            next.menuBarEnabled = false;
            ApplyLiveConfig(next, true);
            m_settings.SyncConfig(m_config);
        },
        [this](ControlPanelMode mode, int anchorX, int anchorY) { ToggleControlPanel(mode, anchorX, anchorY); },
        [this]() { ToggleNotificationCenter(); },
        [this]() { ToggleSpotlight(); },
        [this]() { ToggleLaunchpad(); },
        [this]() { ToggleMissionControl(); },
        [this]() { ToggleStageManager(); },
        [this]() { ToggleDesktopBoxes(); },
        [this]() { ToggleDesktopIcons(); },
        [this]() { ToggleNativeTaskbarTemporary(); },
        [this](int ax, int ay) {
            const int sm = (m_config.menuBarPosition == L"left")
                               ? 2
                               : ((m_config.menuBarPosition == L"right") ? 3 : 1);
            ToggleTrayPopupAt(ax, ay, sm == 1, DockTrayPopupWindow::AnchorSource::MenuBar, sm);
        },
        [this](bool collapsed) { SetTrayCollapsed(collapsed); },
        [this](const std::wstring& pinKey) { TogglePinTrayApp(pinKey); },
        [this](bool autoHide) {
            m_config.menuBarAutoHide = autoHide;
            SaveConfigSync(m_config);
            ApplySuiteModules();
            ApplyTaskbarMode();
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& barStyle) {
            m_config.menuBarStyle = barStyle;
            SaveConfigSync(m_config);
            m_menuBar.SetBarStyle(m_config.menuBarStyle);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->SetBarStyle(m_config.menuBarStyle);
            }
            m_settings.SyncConfig(m_config);
        },
        [this](float scale) {
            DockConfig next = m_config;
            next.menuBarScale = mathx::Clamp(scale, 0.80f, 1.45f);
            ApplyLiveConfig(next, true);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& pos) {
            DockConfig next = m_config;
            next.menuBarPosition = (pos == L"left" || pos == L"right") ? pos : L"top";
            ApplyLiveConfig(next, true);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& itemKey) {
            if (itemKey.empty()) return;
            const std::wstring keyLow = AppResolver::NormalizeLower(itemKey);
            auto it = std::find(m_config.menuBarHiddenItems.begin(), m_config.menuBarHiddenItems.end(), keyLow);
            if (it != m_config.menuBarHiddenItems.end()) {
                m_config.menuBarHiddenItems.erase(it);
            } else {
                m_config.menuBarHiddenItems.push_back(keyLow);
            }
            SaveConfigSync(m_config);
            m_menuBar.SyncHiddenSystemItems(m_config.menuBarHiddenItems);
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->SyncHiddenSystemItems(m_config.menuBarHiddenItems);
            }
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            if (!m_config.menuBarHiddenItems.empty()) {
                m_config.menuBarHiddenItems.clear();
                SaveConfigSync(m_config);
                m_menuBar.SyncHiddenSystemItems(m_config.menuBarHiddenItems);
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->SyncHiddenSystemItems(m_config.menuBarHiddenItems);
                }
                m_settings.SyncConfig(m_config);
            }
        },
        [this]() { return m_taskbar.IsSystemTaskbarHidden(); },
        [this]() { return m_config.stageManagerEnabled; },
        [this]() { return m_config.desktopBoxesEnabled; },
        [this]() { return m_config.hideOnMaximized; },
        [this](bool hideOnMax) {
            DockConfig next = m_config;
            next.hideOnMaximized = hideOnMax;
            if (hideOnMax) next.dockHideOnMaximized = false;
            ApplyLiveConfig(next, true);
            m_settings.SyncConfig(m_config);
        },
        [this]() { return m_config.dockHideOnMaximized; },
        [this](bool dockOnlyMax) {
            DockConfig next = m_config;
            next.dockHideOnMaximized = dockOnlyMax;
            if (dockOnlyMax) next.hideOnMaximized = false;
            ApplyLiveConfig(next, true);
            m_settings.SyncConfig(m_config);
        },
        [this]() { return m_notificationFeed.UnreadCount(); },
        [this]() { return m_windowTracker.ForegroundWindow(); },
        [this]() { return m_windowTracker.LastMinimizedOrActiveWindow(); },
        [this](const BackgroundTrayApp& bg) -> bool {
            // Keep the minimized-window animation only for this exact tray slot.
            // A family PID, a matching basename, or another account is not a
            // substitute for the captured HWND. The caller owns the fallback.
            const HWND selected = bg.mainHwnd;
            if (!selected || !IsWindowVisible(selected) ||
                (!bg.isVirtualGameWindow && !IsIconic(selected)) ||
                !TrayBridge::HasUniqueTrayMain(bg)) return false;
            RestoreOrActivateWindow(selected, 0, 0, nullptr, bg.pinKey);
            return true;
        },
        [this](HWND hwnd) {
            if (hwnd && IsWindow(hwnd)) RestoreOrActivateWindow(hwnd);
        },
        [this](HWND hwnd) {
            if (!hwnd || !IsWindow(hwnd)) return;
            if (m_config.enableMinimizeAnim) {
                MinimizeHwndToDockWithGenie(hwnd);
            } else {
                Launcher::MinimizeWindow(hwnd);
            }
        },
        [this]() -> int {
            return m_controlCenter.IsVisible() ? static_cast<int>(m_controlCenter.CurrentMode()) : -1;
        },
        [this]() -> bool { return m_notificationCenter.IsVisible(); },
        [this]() -> bool { return m_trayPopup.IsVisible(); },
        [this]() {
            m_updateChecker.BeginShutdown();
            m_shellCallbacksReady = false;
            m_closingDisplays = true;
            RetireSecondInstanceWake();
            m_islandProcess.Stop();
            m_iphoneMirror.StopEngine();
            m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0, 0);
            m_hotkeys.DisableAll();
            m_stageManager.RestoreAllManagedWindows();
            ShutdownSecondaryDisplays();
            m_taskbar.RestoreAll();
            PostQuitMessage(0);
        },
    };
}

HMONITOR DockWindow::ResolveActiveCursorMonitor(float& outDpiScale) const {
    POINT cur{};
    HMONITOR mon = m_monitor;
    if (GetCursorPos(&cur)) {
        if (HMONITOR cMon = MonitorFromPoint(cur, MONITOR_DEFAULTTONULL)) {
            mon = cMon;
        }
    }
    if (!mon) mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
        outDpiScale = static_cast<float>(dx) / 96.0f;
    } else {
        outDpiScale = m_dpiScale;
    }
    return mon;
}

// Updating an existing dock registers/repositions an AppBar just like the
// full topology pass. Protect the fast settings/theme path without enumerating
// monitors for every slider tick. A nested change is retried by the same timer.
void DockWindow::RefreshSecondaryDockConfig() {
    if (m_closingDisplays || m_displayRefreshPending) return;
    if (m_syncingTopology || m_checkingOcclusion || m_routingScreenshots ||
        m_changingDisplays || m_updatingMonitor || !m_displayAvailable ||
        m_sessionLocked || m_systemSleeping) {
        m_displayRefreshPending = true;
        return;
    }
    m_syncingTopology = true;
    struct ResetSync { bool& flag; ~ResetSync() { flag = false; } } reset{m_syncingTopology};
    for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
        const auto sd = m_secondaryDocks[i];
        if (!sd) continue;
        sd->UpdateConfigAndTheme(m_config, m_theme, QuerySecondaryTopMenuReservePx(sd->Monitor()));
        if (m_closingDisplays || m_displayRefreshPending || m_sessionLocked ||
            m_systemSleeping || !m_displayAvailable) return;
    }
}

void DockWindow::ShutdownSecondaryDisplays() {
    // Unregister/revoke/destroy can enter another exit path. Neither list may
    // remain visible to a nested shutdown once retirement has begun.
    const auto docks = std::exchange(m_secondaryDocks, {});
    const auto bars = std::exchange(m_secondaryMenuBars, {});
    for (const auto& sd : docks) if (sd) sd->Shutdown();
    for (const auto& sb : bars) if (sb) sb->Shutdown();
}

void DockWindow::SyncMultiMonitorTopology() {
    if (m_closingDisplays || !m_hInst || !m_renderHwnd) return;
    // A synchronous AppBar call can reenter via settings or resume, not just
    // WM_DISPLAYCHANGE. Coalesce both routes on the existing occlusion timer.
    if (m_checkingOcclusion || m_syncingTopology || m_routingScreenshots || m_recoveringDevice || m_updatingMonitor) {
        m_displayRefreshPending = true;
        return;
    }
    m_syncingTopology = true;
    struct ResetSync { bool& flag; ~ResetSync() { flag = false; } } resetSync{m_syncingTopology};
    const auto allMons = multi_monitor_logic::EnumerateAllMonitorsSorted();
    {
        uint64_t topoSig = 14695981039346656037ULL;
        for (const auto& md : allMons) {
            topoSig = (topoSig ^ reinterpret_cast<uintptr_t>(md.handle)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.left)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.top)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.right)) * 1099511628211ULL;
            topoSig = (topoSig ^ static_cast<uint64_t>(md.bounds.bottom)) * 1099511628211ULL;
            topoSig = (topoSig ^ (md.isPrimary ? 1ULL : 0ULL)) * 1099511628211ULL;
        }
        m_lastMonitorTopologySig = topoSig;
    }
    const auto assign = multi_monitor_logic::AssignMonitors(allMons, m_config.dockMonitorMode);
    // A secondary Dock queries Explorer during Initialize. If the main Dock
    // just moved off that monitor, querying before ABM_REMOVE can make the
    // new bar permanently stack one Dock thickness above the old one.
    if (!assign.secondaryDockMonitors.empty() &&
        !m_taskbar.ReleaseForMonitorMove(assign.mainDockMonitor)) {
        m_displayRefreshPending = true;
        return;
    }
    if (m_closingDisplays) return;
    // A detached monitor must not inherit an exhausted repair budget on return.
    const auto& targets = assign.extraMenuBarMonitors;
    std::erase_if(m_secondaryWorkAreaRepairRetries, [&](const auto& entry) {
        return !m_config.menuBarEnabled || std::find(targets.begin(), targets.end(), entry.first) == targets.end();
    });

    // 1. 多显示器 Finder 菜单栏：除主菜单栏所在屏幕外，其余所有扩展屏幕均独立常驻一条 Finder 菜单栏！
    const auto retire = [](auto& windows) {
        // Detach first: Shutdown itself can pump AppBar/end-session messages.
        const auto retired = std::exchange(windows, {});
        for (const auto& child : retired) if (child) child->Shutdown();
    };
    if (!m_config.menuBarEnabled || assign.extraMenuBarMonitors.empty()) {
        retire(m_secondaryMenuBars);
        if (m_closingDisplays) return;
    } else {
        while (m_secondaryMenuBars.size() > assign.extraMenuBarMonitors.size()) {
            auto bar = std::move(m_secondaryMenuBars.back());
            m_secondaryMenuBars.pop_back();
            if (bar) bar->Shutdown();
            if (m_closingDisplays) return;
        }
        while (m_secondaryMenuBars.size() < assign.extraMenuBarMonitors.size()) {
            auto bar = std::make_shared<MenuBarWindow>();
            bar->Initialize(m_hInst, m_comp, m_gfx, m_contextMenu, MakeMenuBarCallbacks());
            if (m_closingDisplays) return;
            m_secondaryMenuBars.push_back(std::move(bar));
        }
        const std::wstring fgApp = m_windowTracker.ForegroundAppName();
        for (size_t i = 0; i < assign.extraMenuBarMonitors.size(); ++i) {
            HMONITOR extMon = assign.extraMenuBarMonitors[i];
            UINT dx = 96, dy = 96;
            float extDpi = m_dpiScale;
            if (SUCCEEDED(GetDpiForMonitor(extMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
                extDpi = static_cast<float>(dx) / 96.0f;
            }
            if (m_closingDisplays) return;
            const auto bar = m_secondaryMenuBars[i];
            bar->SetVisualPersonalization(
                m_config.menuBarBlurRadius, m_config.menuBarTextColorMode, m_config.menuBarCustomTextColor,
                m_config.menuBarBorderOpacity);
            if (m_closingDisplays) return;
            bar->SetClockFormat(
                {m_config.menuBarClockDateStyle, m_config.menuBarClockWeekdayStyle,
                 m_config.menuBarClockUse24Hour, m_config.menuBarClockAmPmStyle,
                 m_config.menuBarClockShowSeconds, m_config.menuBarClockCustomFormat});
            if (m_closingDisplays) return;
            bar->Configure(
                true,
                dock_hide_logic::EffectiveMenuBarReserveOnMaximized(
                    m_config.menuBarReserveTop, m_config.hideOnMaximized, m_config.dockHideOnMaximized),
                extMon, extDpi, m_theme,
                m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps, m_config.menuBarOpacity,
                m_config.menuBarAutoHide, m_config.menuBarStyle, m_config.menuBarHiddenItems,
                m_config.menuBarScale, m_config.menuBarPosition);
            if (m_closingDisplays) return;
            bar->SetCenterExclusion(0.0f);
            if (m_closingDisplays) return;
            bar->SetActiveAppName(fgApp);
            if (m_closingDisplays) return;
        }
    }

    // 2. 多显示器程序坞（"all" 主副屏同时显示模式下为每个副屏建立独立毛玻璃程序坞，0 跳屏、0 重排！）
    auto clearSecondaryHover = [this]() {
        m_secHoverMon = nullptr;
        m_secHoverToken = -1;
        DismissPreview(false);
        m_musicPopup.Hide();
        m_musicOwnerMon = nullptr;
        m_musicHoverSec = m_musicGraceSec = 0.0f;
    };
    if (assign.secondaryDockMonitors.empty()) {
        if (!m_secondaryDocks.empty()) clearSecondaryHover();
        retire(m_secondaryDocks);
        if (m_closingDisplays) return;
    } else {
        bool sameTopology = (m_secondaryDocks.size() == assign.secondaryDockMonitors.size());
        if (sameTopology) {
            for (size_t i = 0; i < assign.secondaryDockMonitors.size(); ++i) {
                if (!m_secondaryDocks[i] || m_secondaryDocks[i]->Monitor() != assign.secondaryDockMonitors[i]) {
                    sameTopology = false;
                    break;
                }
            }
        }
        if (!sameTopology) {
            clearSecondaryHover();
            retire(m_secondaryDocks);
            if (m_closingDisplays) return;
            for (HMONITOR secMon : assign.secondaryDockMonitors) {
                auto sd = std::make_shared<SecondaryDockWindow>();
                sd->Initialize(m_hInst, m_comp, m_gfx, secMon, m_config, m_theme,
                               {
                                   [this](int sourceToken, uint64_t activationId, int cx, int ay, HMONITOR mon) {
                                       if (ItemEntry* entry = ResolveItemBySlotToken(sourceToken);
                                           entry && activation_click::Matches(activationId, entry->activationId)) {
                                           HandleItemEntryLeftClick(*entry, cx, ay, mon);
                                       }
                                   },
                                   [this](int sourceToken, uint64_t activationId, HMONITOR mon) {
                                       if (ItemEntry* it = ResolveItemBySlotToken(sourceToken);
                                           it && activation_click::Matches(activationId, it->activationId)) {
                                           if ((it->kind == DockSlotKind::Pinned || it->kind == DockSlotKind::Recent) &&
                                               !it->config.target.empty()) {
                                               const auto config = it->config;
                                               Launcher::Launch(config.target, config.args, mon, config.name);
                                               BounceIfStillCurrent(activationId, 1);
                                               Wake();
                                           }
                                       }
                                   },
                                   [this](int sourceToken, uint64_t activationId, int sx, int sy, HMONITOR mon) {
                                       auto* entry = ResolveItemBySlotToken(sourceToken);
                                       if (entry && activation_click::Matches(activationId, entry->activationId))
                                           ShowItemContextMenuForEntry(*entry, sourceToken, sx, sy, mon);
                                   },
                                   [this](int sx, int sy) { ShowGlobalContextMenu(sx, sy); },
                                   [this](POINT, const std::vector<std::wstring>& paths, int hitToken,
                                          uint64_t activationId, HMONITOR secMon) -> bool {
                                       if (paths.empty()) return false;
                                       auto* target = ResolveItemBySlotToken(hitToken);
                                       if (hitToken != -1 &&
                                           (!target || !activation_click::Matches(activationId, target->activationId)))
                                           return false;
                                       if (hitToken == -1 && activationId) return false;
                                       if (target && target->kind == DockSlotKind::Trash)
                                           return Launcher::MoveFilesToRecycleBin(paths, m_renderHwnd);
                                       if (target && !dock_drop_logic::AnySoftwareOrShortcutDrop(paths) &&
                                           (target->kind == DockSlotKind::Pinned || target->kind == DockSlotKind::Recent) &&
                                           !target->config.target.empty() &&
                                           !IsExistingDirectoryPath(target->config.target)) {
                                           const auto app = target->config.target;
                                           if (!Launcher::OpenFilesWithApp(app, paths, secMon)) return false;
                                           BounceIfStillCurrent(activationId, 1);
                                           Wake();
                                           return true;
                                       }
                                       return PinDroppedItems(paths, static_cast<int>(FirstPinnedIndex() + PinnedCount()));
                                   },
                                   [this](HMONITOR mon, int sourceToken, int ax, int ay, int sideMode, float dpi) {
                                       if (sourceToken != -1) {
                                           if (m_secHoverMon == mon && m_secHoverToken == sourceToken &&
                                               m_secHoverAnchorX == ax && m_secHoverAnchorY == ay &&
                                               m_secHoverSideMode == sideMode && m_secHoverDpi == dpi) return;
                                           m_secHoverMon = mon;
                                           m_secHoverToken = sourceToken;
                                           m_secHoverAnchorX = ax;
                                           m_secHoverAnchorY = ay;
                                           m_secHoverSideMode = sideMode;
                                           m_secHoverDpi = dpi;
                                           Wake();
                                       } else if (m_secHoverMon == mon) {
                                           m_secHoverMon = nullptr;
                                           m_secHoverToken = -1;
                                           Wake();
                                       }
                                   },
                                   [this]() { Wake(); },
                               },
                               QuerySecondaryTopMenuReservePx(secMon));
                if (m_closingDisplays) return;
                m_secondaryDocks.push_back(std::move(sd));
            }
        } else {
            for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
                const int secTopPx = QuerySecondaryTopMenuReservePx(assign.secondaryDockMonitors[i]);
                const auto sd = m_secondaryDocks[i];
                sd->UpdateConfigAndTheme(m_config, m_theme, secTopPx);
                if (m_closingDisplays) return;
            }
        }
        SyncSecondaryDockSlots();
    }
}

int DockWindow::QuerySecondaryTopMenuReservePx(HMONITOR secMon) const {
    if (!secMon) return 0;
    for (const auto& sb : m_secondaryMenuBars) {
        if (sb && sb->Monitor() == secMon && sb->IsOccupyingTopWorkArea()) {
            return sb->HeightPx();
        }
    }
    return 0;
}

void DockWindow::SyncSecondaryDockSlots() {
    if (m_secondaryDocks.empty()) return;
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));

    auto makeView = [&](const ItemEntry& entry, int token, bool runningOverride) {
        SecondaryDockSlotView v;
        v.kind = entry.kind;
        v.sourceToken = token;
        v.activationId = entry.activationId;
        v.name = entry.config.name;
        v.running = runningOverride;
        v.needsAttention = entry.needsAttention;
        v.unreadCount = entry.unreadCount;
        v.badgeWidthDip = entry.badgeWidthDip;
        v.badgeHeightDip = entry.badgeHeightDip;
        if (!vertical && entry.kind == DockSlotKind::Music) {
            v.customWidthDip = CurrentMusicSlotWidthDip();
        } else if (!vertical && entry.kind == DockSlotKind::Clock) {
            v.customWidthDip = CurrentClockSlotWidthDip();
        }
        v.iconSurface = entry.surface;
        v.badgeSurface = entry.badgeSurface;
        return v;
    };

    if (!m_config.dockPerMonitorApps) {
        std::vector<SecondaryDockSlotView> views;
        views.reserve(m_items.size());
        for (size_t i = 0; i < m_items.size(); ++i) {
            if (!m_items[i]) continue;
            views.push_back(makeView(*m_items[i], static_cast<int>(i), m_items[i]->running));
        }
        for (size_t dockIndex = 0; dockIndex < m_secondaryDocks.size(); ++dockIndex) {
            const auto sd = m_secondaryDocks[dockIndex];
            if (sd) sd->SyncSlots(views);
            if (dockIndex >= m_secondaryDocks.size() || m_secondaryDocks[dockIndex] != sd) return;
        }
        return;
    }

    // Item 8(b)：多屏独立应用模式——为每块副屏分别组装「固定项（仅当该屏有窗口时亮运行指示灯）+ 本屏 Recent + 右侧模块 + 本屏 Minimized」
    auto hasWindowOnMonitor = [](const std::vector<TrackedWindow>& wins, HMONITOR mon) -> bool {
        for (const auto& w : wins) {
            if (w.monitor == mon) return true;
        }
        return false;
    };

    for (size_t dockIndex = 0; dockIndex < m_secondaryDocks.size(); ++dockIndex) {
        const auto sd = m_secondaryDocks[dockIndex];
        if (!sd) continue;
        const HMONITOR secMon = sd->Monitor();
        std::vector<SecondaryDockSlotView> views;
        views.reserve(m_items.size() + m_offPrimaryItems.size() + 2);

        // 1. 左侧 Launchpad + Pinned
        for (size_t i = 0; i < m_items.size(); ++i) {
            if (!m_items[i]) continue;
            if (m_items[i]->kind == DockSlotKind::Launchpad) {
                views.push_back(makeView(*m_items[i], static_cast<int>(i), false));
            } else if (m_items[i]->kind == DockSlotKind::Pinned) {
                const bool runOnSec = hasWindowOnMonitor(m_items[i]->allWindows, secMon);
                views.push_back(makeView(*m_items[i], static_cast<int>(i), runOnSec));
            }
        }

        // 2. 本屏专属未固定运行中应用 (Recent)
        bool addedSecRecent = false;
        for (size_t j = 0; j < m_offPrimaryItems.size(); ++j) {
            const auto& off = m_offPrimaryItems[j];
            if (!off || off->kind != DockSlotKind::Recent || off->ownedMonitor != secMon) continue;
            if (!addedSecRecent && !views.empty()) {
                SecondaryDockSlotView sep;
                sep.kind = DockSlotKind::Separator;
                sep.sourceToken = -1;
                views.push_back(std::move(sep));
                addedSecRecent = true;
            }
            views.push_back(makeView(*off, -(static_cast<int>(j) + 2), true));
        }

        // 3. 右侧系统功能模块与本屏最小化卡片
        bool addedRightSep = false;
        auto pushRightSep = [&]() {
            if (!addedRightSep && !views.empty() && views.back().kind != DockSlotKind::Separator) {
                SecondaryDockSlotView sep;
                sep.kind = DockSlotKind::Separator;
                sep.sourceToken = -1;
                views.push_back(std::move(sep));
                addedRightSep = true;
            }
        };
        for (size_t j = 0; j < m_offPrimaryItems.size(); ++j) {
            const auto& off = m_offPrimaryItems[j];
            if (!off || off->kind != DockSlotKind::Minimized || off->ownedMonitor != secMon) continue;
            pushRightSep();
            views.push_back(makeView(*off, -(static_cast<int>(j) + 2), false));
        }
        for (size_t i = 0; i < m_items.size(); ++i) {
            if (!m_items[i]) continue;
            const auto k = m_items[i]->kind;
            if (k == DockSlotKind::Music || k == DockSlotKind::IPhoneMirror || k == DockSlotKind::Stack ||
                k == DockSlotKind::Tray || k == DockSlotKind::Power || k == DockSlotKind::Clock ||
                k == DockSlotKind::Trash) {
                pushRightSep();
                views.push_back(makeView(*m_items[i], static_cast<int>(i), m_items[i]->running));
            }
        }
        sd->SyncSlots(views);
        if (dockIndex >= m_secondaryDocks.size() || m_secondaryDocks[dockIndex] != sd) return;
    }
}

DockWindow::ItemEntry* DockWindow::ResolveItemBySlotToken(int token) {
    if (token >= 0 && static_cast<size_t>(token) < m_items.size()) {
        return m_items[static_cast<size_t>(token)].get();
    }
    if (token <= -2) {
        const size_t idx = static_cast<size_t>(-(token + 2));
        if (idx < m_offPrimaryItems.size()) return m_offPrimaryItems[idx].get();
    }
    return nullptr;
}

const DockWindow::ItemEntry* DockWindow::ResolveItemBySlotToken(int token) const {
    if (token >= 0 && static_cast<size_t>(token) < m_items.size()) {
        return m_items[static_cast<size_t>(token)].get();
    }
    if (token <= -2) {
        const size_t idx = static_cast<size_t>(-(token + 2));
        if (idx < m_offPrimaryItems.size()) return m_offPrimaryItems[idx].get();
    }
    return nullptr;
}

bool DockWindow::ResolveDockTargetForHwnd(HWND hwnd, HMONITOR& outMonitor, int& outScreenX, int& outScreenY) const {
    // Item 8(c)：精准解析窗口真实所属显示器并定位该屏 Dock 槽位中心（非主屏窗口直接飞向对应副屏 Dock！）
    HMONITOR winMon = nullptr;
    if (hwnd && IsWindow(hwnd)) {
        if (!IsIconic(hwnd) && IsWindowVisible(hwnd)) {
            winMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        } else {
            winMon = m_genie.SavedMonitorForHwnd(hwnd);
            if (!winMon) {
                WINDOWPLACEMENT wp{sizeof(wp)};
                if (GetWindowPlacement(hwnd, &wp) && (wp.rcNormalPosition.right > wp.rcNormalPosition.left)) {
                    RECT normalScreen = wp.rcNormalPosition;
                    if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
                        if (HMONITOR pm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                            MONITORINFO pmi{sizeof(pmi)};
                            if (GetMonitorInfoW(pm, &pmi)) {
                                OffsetRect(&normalScreen, pmi.rcWork.left - pmi.rcMonitor.left,
                                           pmi.rcWork.top - pmi.rcMonitor.top);
                            }
                        }
                    }
                    winMon = MonitorFromRect(&normalScreen, MONITOR_DEFAULTTONEAREST);
                }
            }
            if (!winMon) winMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        }
    }
    if (!winMon) winMon = m_monitor;

    // 1. 若窗口所在屏幕存在对应的副屏 Dock，直接锁定该副屏 Dock 的匹配图标槽位或底托中心！
    if (winMon && winMon != m_monitor) {
        for (const auto& sd : m_secondaryDocks) {
            if (!sd || sd->Monitor() != winMon) continue;
            int matchedToken = -1;
            if (hwnd) {
                for (size_t j = 0; j < m_offPrimaryItems.size(); ++j) {
                    const auto& off = m_offPrimaryItems[j];
                    if (!off || off->ownedMonitor != winMon) continue;
                    if (off->kind == DockSlotKind::Minimized && off->minimizedHwnd == hwnd) {
                        matchedToken = -(static_cast<int>(j) + 2);
                        break;
                    }
                    for (const auto& w : off->windows) {
                        if (w.hwnd == hwnd) {
                            matchedToken = -(static_cast<int>(j) + 2);
                            break;
                        }
                    }
                    if (matchedToken != -1) break;
                }
                if (matchedToken == -1) {
                    for (size_t i = 0; i < m_items.size(); ++i) {
                        if (!m_items[i]) continue;
                        if (m_items[i]->kind == DockSlotKind::Minimized && m_items[i]->minimizedHwnd == hwnd) {
                            matchedToken = static_cast<int>(i);
                            break;
                        }
                        const auto& checkList =
                            !m_items[i]->allWindows.empty() ? m_items[i]->allWindows : m_items[i]->windows;
                        for (const auto& w : checkList) {
                            if (w.hwnd == hwnd) {
                                matchedToken = static_cast<int>(i);
                                break;
                            }
                        }
                        if (matchedToken != -1) break;
                    }
                }
            }
            if ((matchedToken != -1 && sd->GetSlotScreenCenterByToken(matchedToken, outScreenX, outScreenY)) ||
                sd->GetPlateScreenCenter(outScreenX, outScreenY)) {
                outMonitor = winMon;
                return true;
            }
        }
    }

    // 2. 回退到主屏 Dock
    outMonitor = m_monitor;
    outScreenX = m_windowLeftPx +
                 static_cast<int>(std::lround((m_layout.plateX + m_layout.plateWidth * 0.5f) * m_dpiScale));
    outScreenY = m_windowTopPx +
                 static_cast<int>(std::lround((m_layout.plateY + m_layout.plateHeight * 0.5f) * m_dpiScale));
    if (!hwnd) return true;
    for (size_t i = 0; i < m_items.size() && i < m_layout.items.size(); ++i) {
        if (m_items[i] && m_items[i]->kind == DockSlotKind::Minimized && m_items[i]->minimizedHwnd == hwnd) {
            outScreenX = m_windowLeftPx + static_cast<int>(std::lround(m_layout.items[i].centerX * m_dpiScale));
            outScreenY = m_windowTopPx + static_cast<int>(std::lround(m_layout.items[i].centerY * m_dpiScale));
            return true;
        }
        const auto& checkList = !m_items[i]->allWindows.empty() ? m_items[i]->allWindows : m_items[i]->windows;
        for (const auto& w : checkList) {
            if (w.hwnd == hwnd) {
                outScreenX = m_windowLeftPx + static_cast<int>(std::lround(m_layout.items[i].centerX * m_dpiScale));
                outScreenY = m_windowTopPx + static_cast<int>(std::lround(m_layout.items[i].centerY * m_dpiScale));
                return true;
            }
        }
    }
    return true;
}

void DockWindow::GetDockTargetScreenPointForHwnd(HWND hwnd, int& outScreenX, int& outScreenY) const {
    HMONITOR dummyMon = m_monitor;
    ResolveDockTargetForHwnd(hwnd, dummyMon, outScreenX, outScreenY);
}

namespace {
bool IsQqProcessHwnd(HWND hwnd, const std::wstring& appKey = L"") {
    if (appKey == L"qq" || appKey == L"tim") return true;
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"TXGuiFoundation") == 0) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return false;
    const std::wstring exeLow = Str::ToLower(workarea_logic::QueryProcessExeNameSafe(pid));
    return exeLow == L"qq.exe" || exeLow == L"tim.exe";
}

// 最小化吸入动画守卫：优先读取外置热更新 compat_rules.json，兜底豁免全屏游戏窗口与已知易死锁的 QQ/TIM，
// 确保 Chrome/Edge/微信/资源管理器/所有常用软件 100% 播放神奇沙漏吸入动画！
bool ShouldBypassGenieMinimize(HWND hwnd, const std::wstring& appKey) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (Launcher::IsElevatedWindow(hwnd)) return true;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (game_logic::IsKnownGameWindowClass(cls)) return true;
    const auto rule = CompatRules::EvaluateHwnd(hwnd, appKey);
    if (rule.matched && rule.bypassGenieMinimize) return true;
    return IsQqProcessHwnd(hwnd, appKey);
}

// 反向吐出恢复守卫：优先查询外置热更新 compat_rules.json，精准保护高权限 UIPI 窗口（Taskmgr/LOL 管理员/WeGame 管理员）及易冲突的 QQ/TIM、拼多多、微信 Qt6、WPS、飞书、ChatGPT 与全屏游戏，
// 放行 Chrome / Edge / 资源管理器 / 系统设置 / 记事本 / 终端 / 编辑器等全部日常应用播放丝滑反向吐出动画！
bool ShouldBypassGenieRestore(HWND hwnd, const std::wstring& appKey) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (Launcher::IsElevatedWindow(hwnd)) return true;
    if (IsQqProcessHwnd(hwnd, appKey)) return true;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (game_logic::IsKnownGameWindowClass(cls)) return true;
    const auto rule = CompatRules::EvaluateHwnd(hwnd, appKey);
    if (rule.matched && rule.bypassGenieRestore) return true;
    return false;
}
}  // namespace

void DockWindow::MinimizeHwndToDockWithGenie(HWND hwnd) {
    const auto expected = Launcher::CurrentWindowKey(hwnd);
    if (!expected || Launcher::IsElevatedWindow(hwnd)) return;
    const auto sameWindow = [&] { return activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd)); };
    if (ShouldBypassGenieMinimize(hwnd)) {
        if (sameWindow()) Launcher::MinimizeWindow(hwnd);
        return;
    }
    HMONITOR dstMon = m_monitor;
    int dstX = 0;
    int dstY = 0;
    ResolveDockTargetForHwnd(hwnd, dstMon, dstX, dstY);
    if (!sameWindow()) return;
    if (m_genie.MinimizeWindowWithGenie(hwnd, dstX, dstY, dstMon)) {
        Wake();
    } else if (sameWindow()) {
        Launcher::MinimizeWindow(hwnd);
    }
}

void DockWindow::RestoreOrActivateWindow(HWND hwnd, int anchorCenterX, int anchorEdgeY,
                                         HMONITOR clickMonitor, const std::wstring& appKey) {
    const auto expected = Launcher::CurrentWindowKey(hwnd);
    if (!expected) return;
    const auto sameWindow = [&] { return activation_policy::Same(expected, Launcher::CurrentWindowKey(hwnd)); };

    // 开启台前调度时点击 Dock 图标 / 预览缩略图 / 最小化卡片，优先交由 StageManager::ActivateAppGroup
    // （支持按 TrackedApp::key / canonicalKey / HWND 全链路精准匹配）；若该窗口不在台前调度屏幕内则自动回退常规激活！
    if (m_config.stageManagerEnabled) {
        const bool shiftAddStage = ((GetKeyState(VK_SHIFT) & 0x8000) != 0);
        if (m_stageManager.ActivateAppGroup(appKey, shiftAddStage, false, hwnd)) {
            return;
        }
    }

    // BUG 5 + 工单 #134 + 需求 4 + v4.0.0 QQ 防线：
    // QQ NT/老版 QQ、微信 Qt6、游戏窗口、Electron/Chromium、UWP/MSIX、WPS 等硬件加速窗口
    // 跳过 DWMWA_TRANSITIONS_FORCEDISABLED + 顶层 D3D11 全窗遮罩恢复，直接走干净的 Launcher::ActivateWindow！
    if (!sameWindow()) return;
    const bool bypassGenieRestore = ShouldBypassGenieRestore(hwnd, appKey);

    if (!bypassGenieRestore && m_config.enableMinimizeAnim && m_config.enableRestoreAnim && IsIconic(hwnd) &&
        !m_gameModeActive && !m_config.stageManagerEnabled) {
        // 问题 2 多屏修复：已最小化窗口位于 (-32000,-32000)，严禁调用 MonitorFromWindow(hwnd)！
        // 改为从 GetWindowPlacement(rcNormalPosition) 或 Genie 缓存解析真实所在屏！
        HMONITOR realWinMon = m_genie.SavedMonitorForHwnd(hwnd);
        if (!realWinMon) {
            WINDOWPLACEMENT wp{sizeof(wp)};
            if (GetWindowPlacement(hwnd, &wp) &&
                (wp.rcNormalPosition.right > wp.rcNormalPosition.left)) {
                RECT normalScreen = wp.rcNormalPosition;
                if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
                    if (HMONITOR pm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                        MONITORINFO pmi{sizeof(pmi)};
                        if (GetMonitorInfoW(pm, &pmi)) {
                            OffsetRect(&normalScreen, pmi.rcWork.left - pmi.rcMonitor.left,
                                       pmi.rcWork.top - pmi.rcMonitor.top);
                        }
                    }
                }
                realWinMon = MonitorFromRect(&normalScreen, MONITOR_DEFAULTTONEAREST);
            }
        }
        const HMONITOR genieMon = clickMonitor ? clickMonitor : (realWinMon ? realWinMon : m_monitor);
        const bool crossMonitor = (clickMonitor != nullptr && realWinMon != nullptr && realWinMon != clickMonitor);
        if (!crossMonitor) {
            int srcX = anchorCenterX;
            int srcY = anchorEdgeY;
            HMONITOR effGenieMon = genieMon;
            if (srcX == 0 && srcY == 0) {
                ResolveDockTargetForHwnd(hwnd, effGenieMon, srcX, srcY);
            }
            if (!sameWindow()) return;
            if (m_genie.RestoreWindowWithGenie(hwnd, srcX, srcY, effGenieMon)) {
                Wake();
                return;
            }
        }
    }
    const HMONITOR targetMon = (clickMonitor && clickMonitor != m_monitor) ? clickMonitor : nullptr;
    if (sameWindow()) Launcher::ActivateWindow(hwnd, targetMon);
}

void DockWindow::TriggerMinimizeTrailForSlot(size_t slotIndex, HWND hwnd) {
    if (!m_config.enableMinimizeAnim || slotIndex >= m_items.size() || slotIndex >= m_layout.items.size())
        return;
    HMONITOR dstMon = m_monitor;
    const uint64_t activationId = m_items[slotIndex] ? m_items[slotIndex]->activationId : 0;
    int dstX = m_windowLeftPx + static_cast<int>(std::lround(m_layout.items[slotIndex].centerX * m_dpiScale));
    int dstY = m_windowTopPx + static_cast<int>(std::lround(m_layout.items[slotIndex].centerY * m_dpiScale));
    ResolveDockTargetForHwnd(hwnd, dstMon, dstX, dstY);

    // 无论当前是否正在播其他动画，都进入 PlayGenieForMinimizedHwnd 以便抢救转存快照到 m_minimizedSnaps
    if (m_genie.PlayGenieForMinimizedHwnd(hwnd, dstX, dstY, dstMon)) {
        Wake();
        return;
    }

    // 修复图2半透明巨大图标重叠 Bug：不再在相邻图标上方绘制 1.55x 半透明残影，改为目标槽位轻巧轻弹一次反馈！
    if (m_config.enableBounce) {
        BounceIfStillCurrent(activationId, 1);
        Wake();
    }
}

void DockWindow::TriggerMinimizeTrailForHwnd(HWND hwnd) {
    const auto original = Launcher::CurrentWindowKey(hwnd);
    if (!original) return;
    // 台前调度自动收起非活跃窗口，或游戏/QQ 窗口，不触发 Genie 跨进程动画
    if (m_stageManager.WasRecentlyMinimizedByStage(hwnd)) return;
    if (ShouldBypassGenieMinimize(hwnd) ||
        !activation_policy::Same(original, Launcher::CurrentWindowKey(hwnd))) return;

    HMONITOR dstMon = m_monitor;
    int dstX = 0;
    int dstY = 0;
    ResolveDockTargetForHwnd(hwnd, dstMon, dstX, dstY);
    if (!activation_policy::Same(original, Launcher::CurrentWindowKey(hwnd))) return;
    if (m_genie.PlayGenieForMinimizedHwnd(hwnd, dstX, dstY, dstMon)) {
        Wake();
        return;
    }
    if (dstMon == m_monitor && activation_policy::Same(original, Launcher::CurrentWindowKey(hwnd))) {
        for (size_t i = 0; i < m_items.size(); ++i) {
            if (!m_items[i]) continue;
            for (const auto& w : m_items[i]->windows) {
                if (w.hwnd == hwnd && activation_policy::Same(original, w.host)) {
                    if (m_config.enableBounce) {
                        m_items[i]->bouncesRemaining = 1;
                        m_items[i]->bounceElapsed = 0.0f;
                        Wake();
                    }
                    return;
                }
            }
        }
    }
}

bool DockWindow::CanShowHoverPopup(HMONITOR mon) const {
    if (!mon) return false;
    if (mon == m_monitor) return !m_screenshotPassThroughActive && !m_gameModeActive;
    for (const auto& sd : m_secondaryDocks) {
        if (sd && sd->Monitor() == mon) return sd->AllowsHoverPopup();
    }
    return false;  // Monitor removed between frames.
}

void DockWindow::DismissPreview(bool suppressUntilLeave) {
    if (suppressUntilLeave) {
        if (m_previewShownIdx != -1) {
            m_previewSuppressedSlot = m_previewShownIdx;
            m_previewSuppressedMon = m_previewOwnerMon;
        } else if (m_previewCandidateIdx != -1) {
            m_previewSuppressedSlot = m_previewCandidateIdx;
            m_previewSuppressedMon = m_previewCandidateMon;
        } else if (m_pressedIndex >= 0) {
            m_previewSuppressedSlot = m_pressedIndex;
            m_previewSuppressedMon = m_monitor;
        }
    } else {
        m_previewSuppressedSlot = -1;
        m_previewSuppressedMon = nullptr;
    }
    m_preview.Hide();
    m_previewOwnerMon = nullptr;
    m_previewCandidateMon = nullptr;
    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->SetExternalPreviewVisible(false);
    }
    m_previewCandidateIdx = -1;
    m_previewShownIdx = -1;
    m_previewHoverSec = 0.0f;
    m_previewGraceSec = 0.0f;
}

void DockWindow::UpdateWindowPreviewHover(int hoverIdx, float dt) {
    if (!m_config.enableWindowPreview || m_dragPhase == DragPhase::Active || m_contextMenu.IsVisible() ||
        m_stackPopup.IsVisible() || m_trayPopup.IsVisible() || m_extDropActive) {
        DismissPreview(false);
        return;
    }

    // Item 8(a)：统一汇聚主屏 Dock 与所有副屏 Dock 的悬停槽位，驱动同一共享 DockPreviewWindow！
    int activeToken = -1;
    HMONITOR activeMon = nullptr;
    int activeAnchorX = 0;
    int activeAnchorY = 0;
    int activeSideMode = 0;
    float activeDpi = m_dpiScale;
    if (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_items.size() &&
        static_cast<size_t>(hoverIdx) < m_layout.items.size()) {
        activeToken = hoverIdx;
        activeMon = m_monitor;
        const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
        activeSideMode = (ori == DockOrientation::Top) ? 1
                       : (ori == DockOrientation::Left) ? 2
                       : (ori == DockOrientation::Right) ? 3 : 0;
        const auto& l = m_layout.items[hoverIdx];
        const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                          : (ori == DockOrientation::Right) ? l.x : l.centerX;
        const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                          : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
        activeAnchorX = m_windowLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
        activeAnchorY = m_windowTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
    } else if (m_secHoverMon != nullptr && m_secHoverToken != -1) {
        activeToken = m_secHoverToken;
        activeMon = m_secHoverMon;
        activeAnchorX = m_secHoverAnchorX;
        activeAnchorY = m_secHoverAnchorY;
        activeSideMode = m_secHoverSideMode;
        activeDpi = m_secHoverDpi;
    }

    if (m_preview.IsVisible() && !CanShowHoverPopup(m_previewOwnerMon)) DismissPreview(false);
    if (activeToken != -1 && !CanShowHoverPopup(activeMon)) activeToken = -1;
    if (m_previewSuppressedSlot != -1 &&
        (activeToken != m_previewSuppressedSlot || activeMon != m_previewSuppressedMon)) {
        m_previewSuppressedSlot = -1;
        m_previewSuppressedMon = nullptr;
    }

    const ItemEntry* hoverEntry =
        (activeToken != -1 && activeToken != m_previewSuppressedSlot) ? ResolveItemBySlotToken(activeToken) : nullptr;
    std::vector<TrackedWindow> previewWindows;
    if (hoverEntry) {
        if (m_config.dockPerMonitorApps && activeMon && hoverEntry->kind == DockSlotKind::Pinned) {
            for (const auto& w : hoverEntry->allWindows) {
                if (!w.monitor || w.monitor == activeMon) previewWindows.push_back(w);
            }
        } else {
            previewWindows = hoverEntry->windows;
        }
    }
    const bool validRunning = hoverEntry && hoverEntry->kind != DockSlotKind::Music && !previewWindows.empty();

    if (validRunning) {
        m_previewGraceSec = 0.0f;
        // #504: a candidate does not own the visible HWND until it has actually been positioned.
        if (activeToken == m_previewShownIdx && activeMon == m_previewOwnerMon &&
            m_preview.MatchesWindows(previewWindows, activeDpi)) {
            m_previewCandidateIdx = -1;
            m_previewCandidateMon = nullptr;
            m_previewHoverSec = 0.0f;
            return;
        }
        if (activeToken != m_previewCandidateIdx || activeMon != m_previewCandidateMon) {
            m_previewCandidateIdx = activeToken;
            m_previewCandidateMon = activeMon;
            m_previewHoverSec = 0.0f;
        } else {
            m_previewHoverSec += dt;
            if (m_previewHoverSec >= 0.26f) {
                // LOCAL-317: popup/capture callbacks may dismiss this request or replace the slot.
                const uint64_t candidateId = hoverEntry->activationId;
                const auto previewName = hoverEntry->config.name;
                const auto stillCurrent = [&]() {
                    if (m_previewCandidateIdx != activeToken || m_previewCandidateMon != activeMon) return false;
                    const auto* current = ResolveItemBySlotToken(activeToken);
                    if (current && activation_click::Matches(candidateId, current->activationId) &&
                        CanShowHoverPopup(activeMon)) return true;
                    DismissPreview(false);
                    return false;
                };
                m_tooltip.HideImmediately();
                if (!stillCurrent()) return;
                m_musicPopup.Hide();
                if (!stillCurrent()) return;
                m_preview.Show(previewName, previewWindows, activeAnchorX, activeAnchorY, m_theme,
                               activeDpi, activeSideMode, activeMon);
                if (!stillCurrent()) return;
                if (!m_preview.IsVisible()) {
                    DismissPreview(false);
                    m_previewSuppressedMon = activeMon;
                    m_previewSuppressedSlot = activeToken;  // Retry on the next genuine crossing, not every frame.
                    return;
                }
                m_previewCandidateIdx = -1;
                m_previewCandidateMon = nullptr;
                m_previewHoverSec = 0.0f;
                m_previewShownIdx = activeToken;
                m_previewOwnerMon = activeMon;
                for (auto& sd : m_secondaryDocks) {
                    if (sd) sd->SetExternalPreviewVisible(sd->Monitor() == activeMon);
                }
            }
        }
    } else {
        m_previewCandidateIdx = -1;
        m_previewCandidateMon = nullptr;
        m_previewHoverSec = 0.0f;
        if (!m_preview.IsVisible() || m_preview.IsPointerOver()) {
            m_previewGraceSec = 0.0f;
        } else {
            m_previewGraceSec += dt;
            if (m_previewGraceSec >= 0.22f) {
                m_preview.Hide();
                m_previewOwnerMon = nullptr;
                for (auto& sd : m_secondaryDocks) {
                    if (sd) sd->SetExternalPreviewVisible(false);
                }
                m_previewShownIdx = -1;
                m_previewGraceSec = 0.0f;
            }
        }
    }
}

void DockWindow::UpdateMusicPopupHover(int hoverIdx, float dt) {
    if (!m_config.showDockMusic || m_dragPhase == DragPhase::Active || m_contextMenu.IsVisible() ||
        m_stackPopup.IsVisible() || m_trayPopup.IsVisible()) {
        if (m_musicPopup.IsVisible()) m_musicPopup.Hide();
        m_musicFailedMon = nullptr;
        m_musicHoverSec = 0.0f;
        m_musicGraceSec = 0.0f;
        return;
    }

    if (m_musicPopup.IsVisible() && !CanShowHoverPopup(m_musicOwnerMon)) {
        m_musicPopup.Hide();
        m_musicHoverSec = m_musicGraceSec = 0.0f;
    }
    const bool overPrimaryMusic = (hoverIdx >= 0 && CanShowHoverPopup(m_monitor) &&
                                   static_cast<size_t>(hoverIdx) < m_items.size() &&
                                   static_cast<size_t>(hoverIdx) < m_layout.items.size() &&
                                   m_items[hoverIdx]->kind == DockSlotKind::Music);
    const ItemEntry* secHoverItem =
        (m_secHoverMon && m_secHoverToken != -1) ? ResolveItemBySlotToken(m_secHoverToken) : nullptr;
    const bool overSecMusic = hoverIdx < 0 && secHoverItem && secHoverItem->kind == DockSlotKind::Music &&
                              CanShowHoverPopup(m_secHoverMon);

    if (overPrimaryMusic || overSecMusic) {
        m_musicGraceSec = 0.0f;
        const HMONITOR musicMon = overPrimaryMusic ? m_monitor : m_secHoverMon;
        // LOCAL-313: do not poll audio and reposition indefinitely after a failed Show.
        if (m_musicFailedMon == musicMon) return;
        m_musicFailedMon = nullptr;
        const float ownerDpi = overPrimaryMusic ? m_dpiScale : std::max(1.0f, m_secHoverDpi);
        if (m_musicPopup.IsVisible() && m_musicOwnerMon == musicMon && m_musicOwnerDpi == ownerDpi) {
            m_musicHoverSec = 0.0f;
            return;
        }
        m_musicHoverSec += dt;
        if (m_musicPopup.IsVisible() || m_musicHoverSec >= 0.16f) {
            int anchorX = 0, anchorY = 0, sideMode = 0;
            float popupDpi = m_dpiScale;
            if (overPrimaryMusic) {
                const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
                sideMode = (ori == DockOrientation::Top) ? 1
                         : (ori == DockOrientation::Left) ? 2
                         : (ori == DockOrientation::Right) ? 3 : 0;
                const auto& l = m_layout.items[hoverIdx];
                const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                                  : (ori == DockOrientation::Right) ? l.x : l.centerX;
                const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                                  : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
                anchorX = m_windowLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
                anchorY = m_windowTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
            } else {
                anchorX = m_secHoverAnchorX;
                anchorY = m_secHoverAnchorY;
                sideMode = m_secHoverSideMode;
                popupDpi = std::max(1.0f, m_secHoverDpi);
            }
            m_tooltip.HideImmediately();
            DismissPreview(false);
            m_musicPopup.Show(anchorX, anchorY, m_theme, popupDpi, sideMode, musicMon);
            m_musicOwnerMon = m_musicPopup.IsVisible() ? musicMon : nullptr;
            if (!m_musicOwnerMon) m_musicFailedMon = musicMon;
            m_musicOwnerDpi = ownerDpi;
            m_musicHoverSec = 0.0f;
        }
    } else {
        m_musicFailedMon = nullptr;
        m_musicHoverSec = 0.0f;
        if (!m_musicPopup.IsVisible() || m_musicPopup.IsPointerOver()) {
            m_musicGraceSec = 0.0f;
        } else {
            m_musicGraceSec += dt;
            if (m_musicGraceSec >= 0.24f) {
                m_musicPopup.Hide();
                m_musicGraceSec = 0.0f;
            }
        }
    }
}

size_t DockWindow::FirstPinnedIndex() const {
    size_t idx = 0;
    while (idx < m_items.size() && (!m_items[idx] || m_items[idx]->kind == DockSlotKind::Launchpad)) ++idx;
    return idx;
}

size_t DockWindow::PinnedCount() const {
    size_t cnt = 0;
    for (size_t i = FirstPinnedIndex(); i < m_items.size(); ++i) {
        if (m_items[i] && m_items[i]->kind == DockSlotKind::Pinned) ++cnt;
        else break;
    }
    return cnt;
}

int DockWindow::FindRightAnchorIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i] && IsRightAnchorSlot(m_items[i]->kind)) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindTrashIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i] && m_items[i]->kind == DockSlotKind::Trash) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindMusicIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i] && m_items[i]->kind == DockSlotKind::Music) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindTrayIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i] && m_items[i]->kind == DockSlotKind::Tray) return static_cast<int>(i);
    }
    return -1;
}

void DockWindow::BeginDragFrom(size_t index, float dipX, float dipY) {
    const auto epoch = m_inputEpoch;
    const auto pressed = m_pressedId;
    const auto pressedAt = m_pressDownMs;
    const HWND input = m_inputHwnd;
    const HMONITOR monitor = m_monitor;
    const auto stillPressed = [&] {
        return input && m_inputHwnd == input && m_monitor == monitor && GetCapture() == input &&
               epoch == m_inputEpoch && !InputSuppressed() &&
               m_dragPhase == DragPhase::Pending && !m_draggedItem &&
               m_pressedId == pressed && pressedAt == m_pressDownMs &&
               m_pressedIndex == static_cast<int>(index) &&
               index < m_items.size() && index < m_layout.items.size() && m_items[index] &&
               activation_click::Matches(pressed, DisplayedActivationId(static_cast<int>(index))) &&
               IsDraggableSlot(m_items[index]->kind);
    };
    if (!stillPressed()) return;

    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_calendarPopup.Hide();
    m_stackPopup.Hide();
    m_stageSwitcher.Cancel();
    m_contextMenu.Hide();
    // Popup and stage cleanup may re-enter and replace the item at this index.
    if (!stillPressed()) return;
    const auto l = m_layout.items[index];

    m_draggingRightModule = IsRightAnchorSlot(m_items[index]->kind);
    m_draggingRecentItem = (m_items[index]->kind == DockSlotKind::Recent);
    m_draggedItem = std::move(m_items[index]);
    m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(index));
    m_layoutStructureChanged = true;

    m_draggedItem->indicatorVisual.IsVisible(false);
    if (m_draggedItem->reflectionVisual) m_draggedItem->reflectionVisual.IsVisible(false);
    if (m_draggedItem->badgeVisual) m_draggedItem->badgeVisual.IsVisible(false);
    ReconcileVisualTree();
    m_dragLayer.Children().RemoveAll();
    m_dragLayer.Children().InsertAtTop(m_draggedItem->visual);

    m_dragOriginalSlot = static_cast<int>(index);
    m_insertGapSlot = static_cast<int>(index);
    m_dragDetached = false;
    m_dragDrawSizeDip = l.height;
    m_dragDrawWidthDip = l.width;
    m_dragDrawHeightDip = l.height;
    m_dragGrabOffsetX = dipX - l.centerX;
    m_dragGrabOffsetY = dipY - l.centerY;
    m_dragCurCenterDipX = l.centerX;
    m_dragCurCenterDipY = l.centerY;

    m_draggedItem->scale.Snap(l.scale * 1.05f);
    m_draggedItem->pressDim.Snap(1.0f);
    m_dragOpacity.Snap(0.96f);
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    const float slotSpan = (!vertical && m_draggedItem->kind == DockSlotKind::Music)
                               ? CurrentMusicSlotWidthDip()
                               : ((!vertical && m_draggedItem->kind == DockSlotKind::Clock)
                                      ? CurrentClockSlotWidthDip()
                                      : (m_config.iconSize * l.scale));
    m_insertGapWidth.Snap(slotSpan + m_config.iconSpacing);

    m_dragPhase = DragPhase::Active;
    Wake();
}

void DockWindow::UpdateDrag(float dipX, float dipY, bool notifyWake) {
    if (m_dragPhase != DragPhase::Active || !m_draggedItem) return;

    m_dragCurCenterDipX = dipX - m_dragGrabOffsetX;
    m_dragCurCenterDipY = dipY - m_dragGrabOffsetY;

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const bool vertical = DockLayout::IsVertical(ori);
    bool detach = false;
    if (ori == DockOrientation::Bottom) {
        detach = (m_dragCurCenterDipY < m_layout.plateY - 44.0f);
    } else if (ori == DockOrientation::Top) {
        detach = (m_dragCurCenterDipY > m_layout.plateY + m_layout.plateHeight + 44.0f);
    } else if (ori == DockOrientation::Left) {
        detach = (m_dragCurCenterDipX > m_layout.plateX + m_layout.plateWidth + 44.0f);
    } else {
        detach = (m_dragCurCenterDipX < m_layout.plateX - 44.0f);
    }
    m_dragDetached = detach;

    if (detach) {
        m_insertGapWidth.target = 0.0f;
        m_dragOpacity.target = 0.72f;
        m_draggedItem->scale.target = 1.0f;
    } else {
        const float axisCoord = vertical ? m_dragCurCenterDipY : m_dragCurCenterDipX;
        if (m_draggingRightModule) {
            int firstRight = FindRightAnchorIndex();
            if (firstRight < 0) firstRight = static_cast<int>(m_items.size());
            const int maxRight = static_cast<int>(m_items.size());
            m_insertGapSlot = DockLayout::ComputeDragInsertSlotInRange(m_layout, axisCoord, firstRight, maxRight);
        } else if (m_draggingRecentItem) {
            int sepSlot = -1;
            for (size_t i = 0; i < m_layout.items.size(); ++i) {
                if (m_layout.items[i].kind == DockSlotKind::Separator) {
                    sepSlot = static_cast<int>(i);
                    break;
                }
            }
            const float sepAxis = (sepSlot >= 0)
                                      ? (vertical ? m_layout.items[sepSlot].centerY : m_layout.items[sepSlot].centerX)
                                      : -1e9f;
            if (sepSlot >= 0 && axisCoord < sepAxis) {
                m_insertGapSlot = DockLayout::ComputeDragInsertSlot(m_layout, axisCoord, PinnedCount());
            } else {
                const int rightAnchor = FindRightAnchorIndex();
                const int maxRecent = (rightAnchor >= 0) ? rightAnchor : static_cast<int>(m_items.size());
                const int minRecent = (sepSlot >= 0) ? (sepSlot + 1) : static_cast<int>(FirstPinnedIndex() + PinnedCount());
                m_insertGapSlot = std::clamp(m_dragOriginalSlot, minRecent, std::max(minRecent, maxRecent));
            }
        } else {
            const size_t pCount = PinnedCount();
            m_insertGapSlot = DockLayout::ComputeDragInsertSlot(m_layout, axisCoord, pCount);
        }
        const float slotSpan = (!vertical && m_draggedItem->kind == DockSlotKind::Music)
                                   ? CurrentMusicSlotWidthDip()
                                   : ((!vertical && m_draggedItem->kind == DockSlotKind::Clock)
                                          ? CurrentClockSlotWidthDip()
                                          : m_config.iconSize);
        m_insertGapWidth.target = slotSpan + m_config.iconSpacing;
        m_dragOpacity.target = 0.96f;
        const bool isWideDragSlot = !vertical &&
                                    (m_draggedItem->kind == DockSlotKind::Music ||
                                     m_draggedItem->kind == DockSlotKind::Clock);
        m_draggedItem->scale.target = isWideDragSlot ? 1.04f : std::max(1.12f, m_config.magnification * 0.80f);
    }
    if (notifyWake) Wake();
}

void DockWindow::FinishDrag(bool commit) {
    if (m_dragPhase != DragPhase::Active || !m_draggedItem) {
        m_dragLayer.Children().RemoveAll();
        m_draggedItem.reset();
        m_dragPhase = DragPhase::None;
        m_draggingRightModule = false;
        m_draggingRecentItem = false;
        return;
    }

    const bool wasRight = m_draggingRightModule;
    const bool wasRecent = m_draggingRecentItem;
    const int origSlot = m_dragOriginalSlot;
    const int gapSlot = m_insertGapSlot;
    const bool detached = m_dragDetached;

    m_dragPhase = DragPhase::None;
    m_draggingRightModule = false;
    m_draggingRecentItem = false;
    m_dragOriginalSlot = -1;
    m_insertGapSlot = -1;
    m_dragDetached = false;
    m_insertGapWidth.Snap(0.0f);
    m_dragLayer.Children().RemoveAll();

    if (commit && detached) {
        const DockSlotKind removedKind = m_draggedItem->kind;
        if (removedKind==DockSlotKind::Pinned && origSlot>=0)
            RememberRemoval(m_draggedItem->config,static_cast<size_t>(origSlot));
        m_effects.SpawnPuff(m_dragCurCenterDipX, m_dragCurCenterDipY, m_dragDrawSizeDip,
                            m_draggedItem->brush);
        if (!wasRight) {
            // UX-21：拖出移除「固定」应用时，如果该软件当前仍在运行，不将其加入 m_suppressedRecentKeys，
            // 让它自然退回运行中区域并保留运行胶囊与最小化卡片，避免运行中软件在 Dock 上“彻底隐身”！
            if (wasRecent && !m_draggedItem->recentKey.empty()) {
                m_suppressedRecentKeys.insert(m_draggedItem->recentKey);
            }
        }
        m_draggedItem.reset();
        m_layoutStructureChanged = true;
        if (wasRight) {
            SetRightModuleVisible(removedKind, false);
        } else {
            SyncPinnedToConfig();
            EnsureSeparator();
            SyncRunningApps();
            ReconcileVisualTree();
            m_settings.SyncConfig(m_config);
        }
    } else {
        int dst = 0;
        bool promotedRecentToPin = false;
        if (wasRight) {
            int minSlot = FindRightAnchorIndex();
            if (minSlot < 0) minSlot = static_cast<int>(m_items.size());
            const int maxSlot = static_cast<int>(m_items.size());
            dst = commit ? std::clamp(gapSlot, minSlot, maxSlot) : std::clamp(origSlot, minSlot, maxSlot);
        } else if (wasRecent) {
            const int firstPin = static_cast<int>(FirstPinnedIndex());
            const int maxPin = firstPin + static_cast<int>(PinnedCount());
            if (commit && gapSlot >= firstPin && gapSlot <= maxPin) {
                m_draggedItem->kind = DockSlotKind::Pinned;
                m_draggedItem->recentKey.clear();
                dst = gapSlot;
                promotedRecentToPin = true;
            } else {
                const int rightAnchor = FindRightAnchorIndex();
                const int maxRecent = (rightAnchor >= 0) ? rightAnchor : static_cast<int>(m_items.size());
                int minRecent = maxPin;
                if (minRecent < static_cast<int>(m_items.size()) &&
                    m_items[minRecent]->kind == DockSlotKind::Separator) {
                    ++minRecent;
                }
                dst = std::clamp(origSlot, minRecent, std::max(minRecent, maxRecent));
            }
        } else {
            const int minSlot = static_cast<int>(FirstPinnedIndex());
            const int maxSlot = minSlot + static_cast<int>(PinnedCount());
            dst = commit ? std::clamp(gapSlot, minSlot, maxSlot) : std::clamp(origSlot, minSlot, maxSlot);
        }

        const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
        m_draggedItem->prevLayoutX =
            (vertical ? m_dragCurCenterDipY : m_dragCurCenterDipX) -
            (vertical ? m_dragDrawHeightDip : m_dragDrawWidthDip) * 0.5f;
        m_draggedItem->hasPrevLayoutX = true;
        m_draggedItem->visual.Opacity(1.0f);
        m_draggedItem->pressDim.Snap(1.0f);
        m_draggedItem->scale.target = 1.0f;

        dst = std::clamp(dst, 0, static_cast<int>(m_items.size()));
        m_items.insert(m_items.begin() + dst, std::move(m_draggedItem));
        EnsureSeparator();
        ReconcileVisualTree();
        m_layoutStructureChanged = true;

        if (promotedRecentToPin || (commit && dst != origSlot)) {
            if (wasRight) {
                SyncRightModulesToConfig();
            } else {
                SyncPinnedToConfig();
            }
            m_settings.SyncConfig(m_config);
        }
        SyncSecondaryDockSlots();
    }

    Wake();
}

void DockWindow::CancelDrag() {
    if (m_dragPhase == DragPhase::Active || m_draggedItem) {
        m_dragPhase = DragPhase::Active;
        FinishDrag(false);
    } else {
        m_dragLayer.Children().RemoveAll();
        m_dragPhase = DragPhase::None;
        m_draggingRightModule = false;
        m_draggingRecentItem = false;
    }
    m_pressedIndex = -1;
}

void DockWindow::SyncPinnedToConfig() {
    m_config.pinned.clear();
    for (const auto& item : m_items) {
        if (item->kind == DockSlotKind::Pinned) {
            m_config.pinned.push_back(item->config);
        }
    }
    // 防御性保护：若拖拽中的固定图标仍在手势过程里未提交移除，绝不丢失其持久化条目
    if (m_draggedItem && m_draggedItem->kind == DockSlotKind::Pinned && !m_dragDetached) {
        m_config.pinned.push_back(m_draggedItem->config);
    }
    SaveConfigSync(m_config);
}

void DockWindow::SyncRightModulesToConfig() {
    std::vector<std::wstring> newOrder;
    for (const auto& item : m_items) {
        const std::wstring id = RightModuleIdForSlot(item->kind);
        if (!id.empty() && std::find(newOrder.begin(), newOrder.end(), id) == newOrder.end()) {
            newOrder.push_back(id);
        }
    }
    // 保留当前已隐藏模块的原有相对顺序，便于重新开启时按原位恢复
    for (const auto& oldId : m_config.rightModules) {
        if (std::find(newOrder.begin(), newOrder.end(), oldId) == newOrder.end()) {
            newOrder.push_back(oldId);
        }
    }
    for (const wchar_t* defId : {L"music", L"iphone", L"downloads", L"tray", L"power", L"trash"}) {
        if (std::find(newOrder.begin(), newOrder.end(), defId) == newOrder.end()) {
            newOrder.push_back(defId);
        }
    }
    m_config.rightModules = std::move(newOrder);
    SaveConfigSync(m_config);
}

void DockWindow::MoveRightModule(DockSlotKind kind, int delta) {
    const int firstRight = FindRightAnchorIndex();
    if (firstRight < 0) return;
    int cur = -1;
    for (int i = firstRight; i < static_cast<int>(m_items.size()); ++i) {
        if (m_items[i] && m_items[i]->kind == kind) {
            cur = i;
            break;
        }
    }
    if (cur < 0) return;
    const int dst = std::clamp(cur + delta, firstRight, static_cast<int>(m_items.size()) - 1);
    if (dst == cur) return;
    std::swap(m_items[cur], m_items[dst]);
    ReconcileVisualTree();
    m_layoutStructureChanged = true;
    SyncRightModulesToConfig();
    SyncSecondaryDockSlots();
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::SetRightModuleVisible(DockSlotKind kind, bool visible) {
    switch (kind) {
        case DockSlotKind::Music: m_config.showDockMusic = visible; break;
        case DockSlotKind::IPhoneMirror: m_config.showDockIPhoneMirror = visible; break;
        case DockSlotKind::Stack: m_config.showDownloadsStack = visible; break;
        case DockSlotKind::Tray: m_config.showDockTray = visible; break;
        case DockSlotKind::Power: m_config.showDockPower = visible; break;
        case DockSlotKind::Clock: m_config.showDockClock = visible; break;
        case DockSlotKind::Trash: m_config.showRecycleBin = visible; break;
        default: return;
    }
    SaveConfigSync(m_config);
    if (!visible) {
        // 拖出移除或右键隐藏时走增量无感剔除，绝不在鼠标事件栈内调用全量 ReloadConfig 重建工作区！
        m_items.erase(std::remove_if(m_items.begin(), m_items.end(),
                                     [kind](const std::unique_ptr<ItemEntry>& it) {
                                         return it && it->kind == kind;
                                     }),
                      m_items.end());
        EnsureSeparator();
        ReconcileVisualTree();
        SyncSecondaryDockSlots();
        m_layoutStructureChanged = true;
        m_settings.SyncConfig(m_config);
        Wake();
        return;
    }
    ReloadConfig(m_config);
}

void DockWindow::ImportWallpapersInteractive() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd;
    ofn.lpstrFilter =
        L"壁纸包或高清图片 (*.zip;*.jpg;*.jpeg;*.png;*.webp;*.bmp)\0*.zip;*.jpg;*.jpeg;*.png;*.webp;*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = ARRAYSIZE(fileBuf);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    ofn.lpstrTitle = L"导入 wallpapers.zip 壁纸压缩包或单张壁纸";
    if (!GetOpenFileNameW(&ofn)) return;

    int imported = 0;
    std::wstring first;
    if (WallpaperManager::ImportArchiveOrImage(fileBuf, imported, &first) && imported > 0) {
        m_wallpaperMgr.SetNotifyTarget(m_renderHwnd, kUpdateCheckMessage);
        // The catalog is sorted and may end with a different custom folder.
        // A count cannot identify what the user just imported.
        if (!first.empty() && m_wallpaperMgr.RefreshCatalog(m_config.customWallpaperDir)) {
            const auto rows = m_wallpaperMgr.EntriesMeta();
            const auto hit = std::find_if(rows.begin(), rows.end(), [&](const WallpaperEntry& e) {
                return !e.isCloud && !e.builtIn && e.isDownloaded && _wcsicmp(first.c_str(), e.path.c_str()) == 0;
            });
            if (hit != rows.end()) {
                const int index = static_cast<int>(hit - rows.begin());
                if (m_wallpaperMgr.ApplyByIndex(index)) {
                    m_config.wallpaperIndex = index;
                    m_config.fixedWallpaperPath = hit->path;
                    if (m_config.wallpaperMode == L"off") m_config.wallpaperMode = L"fixed";
                    SaveConfigSync(m_config);
                }
            }
        }
        m_settings.SyncConfig(m_config);
        m_settings.RefreshDynamicPanels();
    }
}

void DockWindow::ChooseDownloadsStackFolder() {
    winrt::com_ptr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dlg.put()))) ||
        !dlg) {
        return;
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择 Dock 右侧堆栈文件夹");
    if (FAILED(dlg->Show(m_renderHwnd))) return;

    winrt::com_ptr<IShellItem> item;
    if (FAILED(dlg->GetResult(item.put())) || !item) return;
    PWSTR rawPath = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) || !rawPath) return;
    const std::wstring chosen(rawPath);
    CoTaskMemFree(rawPath);

    if (!chosen.empty()) {
        m_config.downloadsStackPath = chosen;
        const std::wstring folderName = std::filesystem::path(chosen).filename().wstring();
        m_config.downloadsStackName = folderName.empty() ? L"文件夹" : folderName;
        SaveConfigSync(m_config);
        ReloadConfig(m_config);
    }
}

void DockWindow::ChooseModuleCustomIcon(const std::wstring& moduleId) {
    if (moduleId.empty()) return;
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_renderHwnd;
    ofn.lpstrFilter = L"图标与图片 (*.png;*.ico;*.jpg;*.bmp)\0*.png;*.ico;*.jpg;*.jpeg;*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = ARRAYSIZE(fileBuf);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    ofn.lpstrTitle = L"为 Dock 模块选择自定义图标";
    if (!GetOpenFileNameW(&ofn)) return;

    // Item 9 核心修复：校验可解码后持久化拷贝到 %APPDATA%\MacDock\custom_icons\，并同步刷新 SettingsWindow 快照
    const std::wstring persisted = IconExtractor::PersistCustomIconCopy(fileBuf);
    m_config.moduleCustomIcons[moduleId] = persisted;
    SaveConfigSync(m_config);
    m_settings.SyncConfig(m_config);
    ReloadConfig(m_config);
}

void DockWindow::ClearModuleCustomIcon(const std::wstring& moduleId) {
    if (m_config.moduleCustomIcons.erase(moduleId) > 0) {
        SaveConfigSync(m_config);
        m_settings.SyncConfig(m_config);
        ReloadConfig(m_config);
    }
}

static DWORD QueryTokenIntegrityRid(HANDLE hProc) {
    if (!hProc) return 0;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &tok) || !tok) return 0;
    DWORD len = 0;
    GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
        if (GetTokenInformation(tok, TokenIntegrityLevel, til, len, &len) && til->Label.Sid) {
            const DWORD subCnt = *GetSidSubAuthorityCount(til->Label.Sid);
            if (subCnt > 0) rid = *GetSidSubAuthority(til->Label.Sid, subCnt - 1);
        }
    }
    CloseHandle(tok);
    return rid;
}

// 精准比较本进程与桌面 Shell (explorer.exe) 的完整性级别：
// 仅当自身完整性级别严格高于 explorer.exe（标准 UAC 跨级提权）时才禁用 OLE RegisterDragDrop；
// 普通权限（双 Medium）与内置 Administrator（双 High）下 OLE 拖放完全畅通！
static bool IsProcessIntegrityHigherThanExplorer() {
    const DWORD selfRid = QueryTokenIntegrityRid(GetCurrentProcess());
    if (selfRid == 0) return false;
    HWND shellHwnd = GetShellWindow();
    DWORD shellPid = 0;
    if (shellHwnd) GetWindowThreadProcessId(shellHwnd, &shellPid);
    if (shellPid == 0) return false;
    DWORD shellRid = 0;
    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid)) {
        shellRid = QueryTokenIntegrityRid(hp);
        CloseHandle(hp);
    }
    return (shellRid != 0) && (selfRid > shellRid);
}

void DockWindow::RegisterExternalDropTarget() {
    if (!m_inputHwnd) return;
    // 关键 UIPI 放行：无论 MacDock 是普通权限还是管理员计划任务自启，均允许从桌面/资源管理器/磁盘拖入文件！
    ChangeWindowMessageFilterEx(m_inputHwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_inputHwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(m_inputHwnd, 0x0049 /*WM_COPYGLOBALDATA*/, MSGFLT_ALLOW, nullptr);
    DragAcceptFiles(m_inputHwnd, TRUE);

    // 仅在自身完整性级别严格高于 explorer.exe 时跳过 OLE RegisterDragDrop（防止 UIPI 返回 ACCESS_DENIED）；
    // 同级权限（含普通用户双 Medium 及内置 Administrator 双 High）下 100% 启用原生 OLE IDropTarget！
    if (IsProcessIntegrityHigherThanExplorer() || m_dropTarget) return;
    DropCallbacks cbs;
    cbs.onDragOver = [this](POINT pt, const std::vector<std::wstring>& paths) {
        return HandleExternalDragOver(pt, paths);
    };
    cbs.onDragLeave = [this]() { HandleExternalDragLeave(); };
    cbs.onMove = [this](POINT pt, const std::vector<std::wstring>& paths) {
        return HandleExternalDrop(pt, paths, ExternalDropKind::Move);
    };
    cbs.onCopy = [this](POINT pt, const std::vector<std::wstring>& paths) {
        return HandleExternalDrop(pt, paths, ExternalDropKind::Copy);
    };
    m_dropTarget = new DockDropTarget(std::move(cbs));
    const HRESULT hr = RegisterDragDrop(m_inputHwnd, m_dropTarget);
    if (FAILED(hr)) {
        LOG(L"RegisterDragDrop failed (0x%08X)", static_cast<unsigned>(hr));
        m_dropTarget->Release();
        m_dropTarget = nullptr;
    }
}

void DockWindow::RevokeExternalDropTarget() {
    if (m_dropTarget) {
        m_dropTarget->Detach();
        if (m_inputHwnd) RevokeDragDrop(m_inputHwnd);
        m_dropTarget->Release();
        m_dropTarget = nullptr;
    }
}

int DockWindow::ExternalDropHit(float dipX, float dipY, bool allowAppAssist) const {
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    int hit = activation_click::Hit(m_layout, dipX, dipY);
    // 拖拽普通文件时放宽边缘吸附热区，避免在图标边缘稍微偏移就落空误把文件固定到 Dock 上
    if (hit < 0 && allowAppAssist && !m_layout.items.empty()) {
        const float maxDist = std::max(34.0f, m_config.iconSize * 0.72f);
        float bestDist = maxDist;
        for (size_t i = 0; i < m_layout.items.size() && i < m_items.size(); ++i) {
            if (!m_items[i] || m_items[i]->kind == DockSlotKind::Separator) continue;
            const auto& lay = m_layout.items[i];
            const float dAxis = vertical ? std::fabs(dipY - lay.centerY) : std::fabs(dipX - lay.centerX);
            const float dCross = vertical ? std::fabs(dipX - lay.centerX) : std::fabs(dipY - lay.centerY);
            if (dAxis < bestDist && dCross <= std::max(lay.width, lay.height) * 0.95f + 22.0f) {
                bestDist = dAxis;
                hit = static_cast<int>(i);
            }
        }
    }

    return hit;
}

// Destructive drops require both the moving bounds and the rounded, settled
// physical icon. Neither nearest-neighbor nor edge assistance counts.
bool DockWindow::ExactDropIcon(int hit, POINT screenPt) const {
    const float px = static_cast<float>(screenPt.x - m_windowLeftPx);
    const float py = static_cast<float>(screenPt.y - m_windowTopPx);
    if (hit < 0 || activation_click::ExactHit(m_layout, px / m_dpiScale, py / m_dpiScale) != hit)
        return false;
    const auto& entry = m_layout.items[static_cast<size_t>(hit)];
    return dock_display::SpritePixels(entry.x * m_dpiScale, entry.y * m_dpiScale,
                                      entry.width * m_dpiScale, entry.height * m_dpiScale, true)
        .Contains(px, py);
}

DWORD DockWindow::HandleExternalDragOver(POINT screenPt, const std::vector<std::wstring>& paths) {
    const auto epoch = m_inputEpoch;
    if (paths.empty() || InputSuppressed()) {
        if (m_extDropActive) HandleExternalDragLeave();
        return DROPEFFECT_NONE;
    }

    const float dipX = static_cast<float>(screenPt.x - m_windowLeftPx) / m_dpiScale;
    const float dipY = static_cast<float>(screenPt.y - m_windowTopPx) / m_dpiScale;
    m_pointerDipX = dipX;
    m_pointerDipY = dipY;
    m_pointerInside = true;
    m_extDropActive = true;
    m_extDropStaleSec = 0.0f;
    m_revealState.revealActive = true;
    m_revealState.hideCooldownSec = 0.0f;
    m_tooltip.HideImmediately();
    DismissPreview(false);
    m_musicPopup.Hide();
    if (epoch != m_inputEpoch || InputSuppressed()) return DROPEFFECT_NONE;

    const bool hasSoftware = dock_drop_logic::AnySoftwareOrShortcutDrop(paths);
    auto isDroppableOpenTarget = [&](int idx) -> bool {
        if (idx < 0 || static_cast<size_t>(idx) >= m_items.size() || !m_items[static_cast<size_t>(idx)]) {
            return false;
        }
        const auto& item = *m_items[static_cast<size_t>(idx)];
        if (item.kind != DockSlotKind::Pinned && item.kind != DockSlotKind::Recent) {
            return false;
        }
        if (item.config.target.empty() || IsExistingDirectoryPath(item.config.target)) return false;
        const std::wstring tLow = AppResolver::NormalizeLower(item.config.target);
        if (tLow.rfind(L"ms-", 0) == 0 || tLow.rfind(L"http://", 0) == 0 || tLow.rfind(L"https://", 0) == 0) {
            return false;
        }
        return true;
    };

    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    const int hit = ExternalDropHit(dipX, dipY, !hasSoftware);

    const int trashIdx = FindTrashIndex();
    if (trashIdx >= 0 && hit == trashIdx) {
        if (!ExactDropIcon(hit, screenPt) || !DisplayedActivationId(hit)) {
            HandleExternalDragLeave();
            return DROPEFFECT_NONE;
        }
        m_extDropOverTrash = true;
        m_extDropTargetAppIdx = -1;
        m_extDropTargetId = DisplayedActivationId(hit);
        m_extDropHoverAppIdx = -1;
        m_extDropHoverStartMs = 0;
        m_insertGapSlot = -1;
        m_insertGapWidth.target = 0.0f;
        Wake();
        return DROPEFFECT_MOVE;
    }

    m_extDropOverTrash = false;
    if (!hasSoftware && isDroppableOpenTarget(hit)) {
        const uint64_t shown = DisplayedActivationId(hit);
        if (!shown) {
            HandleExternalDragLeave();
            return DROPEFFECT_NONE;
        }
        if (m_extDropTargetId != shown) m_extDropHoverAppIdx = -1;
        m_extDropTargetAppIdx = hit;
        m_extDropTargetId = shown;
        m_insertGapSlot = -1;
        m_insertGapWidth.target = 0.0f;

        // macOS Spring-Loaded Dock：拖着文件悬停在运行中 App 图标（如微信/QQ/Telegram/Chrome/WPS）满 450ms 自动唤出窗口到前台，
        // 方便用户直接将文件拖进聊天框或编辑区！
        const uint64_t nowMs = GetTickCount64();
        if (m_extDropHoverAppIdx != hit) {
            m_extDropHoverAppIdx = hit;
            m_extDropHoverStartMs = nowMs;
            m_extDropHoverActivatedIdx = -1;
        } else if (m_extDropHoverActivatedIdx != hit && nowMs - m_extDropHoverStartMs >= 450) {
            m_extDropHoverActivatedIdx = hit;
            auto& hoverItem = *m_items[static_cast<size_t>(hit)];
            HWND wakeHwnd = nullptr;
            for (const auto& w : hoverItem.windows) {
                if (w.IsCurrent() && IsWindowVisible(w.hwnd)) {
                    wakeHwnd = w.hwnd;
                    if (!IsIconic(w.hwnd)) break;
                }
            }
            if (wakeHwnd) {
                Launcher::ActivateWindow(wakeHwnd);
            } else if (hoverItem.backgroundAlive || IsBackgroundTrayAliveForIdentity(hoverItem.identity)) {
                TryWakeBackgroundTrayApp(hoverItem);
            }
        }
        Wake();
        return DROPEFFECT_COPY;
    }

    m_extDropTargetAppIdx = -1;
    m_extDropTargetId = 0;
    m_extDropHoverAppIdx = -1;
    m_extDropHoverStartMs = 0;
    m_insertGapSlot = DockLayout::ComputeDragInsertSlot(m_layout, vertical ? dipY : dipX, PinnedCount());
    m_insertGapWidth.target = m_config.iconSize + m_config.iconSpacing;
    Wake();
    return DROPEFFECT_COPY;
}

void DockWindow::HandleExternalDragLeave() {
    m_extDropActive = false;
    m_extDropStaleSec = 0.0f;
    m_extDropOverTrash = false;
    m_extDropTargetAppIdx = -1;
    m_extDropTargetId = 0;
    m_extDropHoverAppIdx = -1;
    m_extDropHoverActivatedIdx = -1;
    m_extDropHoverStartMs = 0;
    m_pointerInside = false;
    m_insertGapWidth.target = 0.0f;
    m_insertGapSlot = -1;
    Wake();
}

bool DockWindow::HandleExternalDrop(POINT screenPt, const std::vector<std::wstring>& paths,
                                    ExternalDropKind kind) {
    const bool preview = m_extDropActive;
    const bool trash = m_extDropOverTrash;
    const uint64_t previewId = m_extDropTargetId;
    const int gap = m_insertGapSlot;
    const bool previewApp = m_extDropTargetAppIdx >= 0;
    const auto epoch = m_inputEpoch;
    HandleExternalDragLeave();
    if (paths.empty() || InputSuppressed() || epoch != m_inputEpoch) return false;

    const float x = static_cast<float>(screenPt.x - m_windowLeftPx) / m_dpiScale;
    const float y = static_cast<float>(screenPt.y - m_windowTopPx) / m_dpiScale;
    const bool hasSoftware = dock_drop_logic::AnySoftwareOrShortcutDrop(paths);
    const int hit = ExternalDropHit(x, y, !hasSoftware);
    const uint64_t shown = DisplayedActivationId(hit);
    const int bin = FindTrashIndex();
    const bool onBin = bin >= 0 && hit == bin && shown && ExactDropIcon(hit, screenPt);
    if (kind == ExternalDropKind::Move) {
        if (!preview || !trash || !onBin || !activation_click::Matches(previewId, shown)) return false;
        return Launcher::MoveFilesToRecycleBin(paths, m_renderHwnd);
    }
    if (kind == ExternalDropKind::Copy && (!preview || trash || onBin)) return false;
    if (kind == ExternalDropKind::Native && onBin)
        return Launcher::MoveFilesToRecycleBin(paths, m_renderHwnd);
    if (hit >= 0 && (hit == bin || !shown)) return false;
    if (kind == ExternalDropKind::Copy && previewApp && !activation_click::Matches(previewId, shown))
        return false;

    if (!hasSoftware && shown && (kind == ExternalDropKind::Native || previewApp)) {
        const auto& selected = *m_items[static_cast<size_t>(hit)];
        if ((selected.kind == DockSlotKind::Pinned || selected.kind == DockSlotKind::Recent) &&
            !selected.config.target.empty() && !IsExistingDirectoryPath(selected.config.target)) {
            const auto target = selected.config.target;
            if (!Launcher::OpenFilesWithApp(target, paths, m_monitor)) return false;
            BounceIfStillCurrent(shown, 1);
            Wake();
            return true;
        }
    }
    if (kind == ExternalDropKind::Copy && previewApp) return false;
    const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
    const int insertAt = (kind == ExternalDropKind::Copy && gap >= 0) ? gap :
                         DockLayout::ComputeDragInsertSlot(m_layout, vertical ? y : x, PinnedCount());
    return PinDroppedItems(paths, insertAt);
}

void DockWindow::BounceIfStillCurrent(uint64_t activationId, int count) {
    if (!m_config.enableBounce || !activationId) return;
    for (const auto* entries : {&m_items, &m_offPrimaryItems}) {
        for (const auto& current : *entries) {
            if (current && activation_click::Matches(activationId, current->activationId)) {
                current->bouncesRemaining = count;
                current->bounceElapsed = 0.0f;
                return;
            }
        }
    }
}

bool DockWindow::PinDroppedItems(const std::vector<std::wstring>& paths, int insertAt) {
    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);

    int offset = 0;
    bool added = false;
    bool bouncedExisting = false;
    for (const auto& p : paths) {
        if (p.empty()) continue;

        DockItemConfig cfg;
        if (!AppResolver::ResolveDroppedItemForPin(p, cfg) || cfg.target.empty()) continue;

        if (IsTargetPinned(cfg.target) || IsTargetPinned(p)) {
            // 已固定在程序坞：轻弹已有图标予以反馈，杜绝重复固定
            if (m_config.enableBounce) {
                const std::wstring targetLow = AppResolver::NormalizeLower(cfg.target);
                const std::wstring canon = AppResolver::CanonicalAppKey(targetLow);
                for (auto& existing : m_items) {
                    if (!existing || existing->kind != DockSlotKind::Pinned) continue;
                    if (AppResolver::NormalizeLower(existing->config.target) == targetLow ||
                        (!canon.empty() && existing->identity.canonicalKey == canon)) {
                        existing->bouncesRemaining = 1;
                        existing->bounceElapsed = 0.0f;
                        bouncedExisting = true;
                        break;
                    }
                }
            }
            continue;
        }

        auto entry = CreateIconEntry(DockSlotKind::Pinned, cfg, ExtractItemIcon(cfg, extractPx));
        entry->appearance.Snap(0.05f);
        const int first = static_cast<int>(FirstPinnedIndex());
        const int last = std::min<int>(static_cast<int>(m_items.size()), first + static_cast<int>(PinnedCount()));
        const int position = std::clamp(insertAt + offset, std::min(first, last), last);
        m_items.insert(m_items.begin() + position, std::move(entry));
        ++offset;
        added = true;
    }

    if (bouncedExisting && !added) {
        Wake();
    }

    if (added) {
        SyncPinnedToConfig();
        EnsureSeparator();
        SyncRunningApps();
        ReconcileVisualTree();
        SyncSecondaryDockSlots();
        m_settings.SyncConfig(m_config);
        Wake();
    }
    return added || bouncedExisting;
}

bool DockWindow::IsTargetPinned(const std::wstring& target,const std::wstring* args) const {
    if (target.empty()) return false;
    const std::wstring lower = AppResolver::NormalizeLower(target);
    const std::wstring targetCanon = AppResolver::CanonicalAppKey(lower);
    const bool shortcut = lower.size() >= 4 && lower.compare(lower.size() - 4, 4, L".lnk") == 0;
    std::wstring targetAumidLower;
    if (lower.rfind(L"shell:appsfolder\\", 0) == 0) {
        targetAumidLower = lower.substr(17);
    }
    const std::wstring targetStem = AppResolver::NormalizeLower(std::filesystem::path(lower).stem().wstring());

    // 极速 O(N) 纯内存匹配：零 COM / 零 Shell API / 零 .lnk 磁盘解析，彻底根治启动台翻页/开启动画卡顿！
    for (const auto& item : m_items) {
        if (item->kind != DockSlotKind::Pinned || (args && item->config.args!=*args)) continue;
        if (AppResolver::NormalizeLower(item->config.target) == lower) return true;
        const auto& id = item->identity;
        if (!id.targetPath.empty() && AppResolver::NormalizeLower(id.targetPath) == lower) return true;
        if (!id.exePathLower.empty() && id.exePathLower == lower) return true;
        if (shortcut || AppResolver::DifferentInstallations(id.exePathLower, lower)) continue;
        if (!targetAumidLower.empty() && !id.aumidLower.empty() && id.aumidLower == targetAumidLower) return true;
        if (!targetCanon.empty() && !id.canonicalKey.empty() && id.canonicalKey == targetCanon) return true;
        if (!targetStem.empty() && !id.exeNameLower.empty()) {
            const size_t dot = id.exeNameLower.rfind(L'.');
            const std::wstring itemExeStem = (dot == std::wstring::npos) ? id.exeNameLower : id.exeNameLower.substr(0, dot);
            if (!itemExeStem.empty() && itemExeStem == targetStem &&
                itemExeStem != L"python" && itemExeStem != L"pythonw" && itemExeStem != L"node" &&
                itemExeStem != L"java" && itemExeStem != L"javaw" && itemExeStem != L"electron" &&
                itemExeStem != L"cmd" && itemExeStem != L"powershell" &&
                itemExeStem != L"msedge_proxy" && itemExeStem != L"chrome_proxy") {
                return true;
            }
        }
    }
    return false;
}

bool DockWindow::TogglePinFromLaunchpad(const DockItemConfig& cfg) {
    const std::wstring lower = AppResolver::NormalizeLower(cfg.target);
    const ResolvedAppIdentity probe = AppResolver::ResolveConfigTarget(cfg.target, cfg.name);
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i]->kind != DockSlotKind::Pinned || m_items[i]->config.args!=cfg.args) continue;
        const bool same =
            (AppResolver::NormalizeLower(m_items[i]->config.target) == lower) ||
            ((!probe.exePathLower.empty() || !probe.aumidLower.empty()) &&
             AppResolver::Matches(m_items[i]->identity, probe.exePathLower, probe.aumidLower, probe.displayName));
        if (same) {
            UnpinItem(i, false, false);
            return false;
        }
    }

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);
    auto entry = CreateIconEntry(DockSlotKind::Pinned, cfg, ExtractItemIcon(cfg, extractPx));
    entry->appearance.Snap(0.05f);

    const size_t insertPos = FirstPinnedIndex() + PinnedCount();
    m_items.insert(m_items.begin() + static_cast<ptrdiff_t>(insertPos), std::move(entry));
    SyncPinnedToConfig();
    EnsureSeparator();
    SyncRunningApps();
    ReconcileVisualTree();
    m_settings.SyncConfig(m_config);
    Wake();
    return true;
}

void DockWindow::ChooseAndAddDockItem() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd;
    ofn.lpstrFilter =
        L"应用程序与快捷方式 (*.exe;*.lnk;*.url;*.bat)\0*.exe;*.lnk;*.url;*.bat\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = ARRAYSIZE(fileBuf);
    ofn.lpstrTitle = L"选择要添加到 MacDock 的应用或文件";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    DockItemConfig cfg;
    if (!AppResolver::ResolveDroppedItemForPin(fileBuf, cfg) || cfg.target.empty()) return;
    if (IsTargetPinned(cfg.target) || IsTargetPinned(fileBuf)) return;

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);
    auto entry = CreateIconEntry(DockSlotKind::Pinned, cfg, ExtractItemIcon(cfg, extractPx));
    entry->appearance.Snap(0.05f);

    const size_t insertPos = FirstPinnedIndex() + PinnedCount();
    m_items.insert(m_items.begin() + static_cast<ptrdiff_t>(insertPos), std::move(entry));
    SyncPinnedToConfig();
    EnsureSeparator();
    SyncRunningApps();
    ReconcileVisualTree();
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::OpenAssociatedMusicPlayer() {
    if (!m_mediaSession.ActivateOrLaunchPlayer(m_config.preferredMusicApp)) {
        ChoosePreferredMusicApp();
    }
}

void DockWindow::ChoosePreferredMusicApp() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd;
    ofn.lpstrFilter = L"音乐播放软件 (*.exe;*.lnk)\0*.exe;*.lnk\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = ARRAYSIZE(fileBuf);
    ofn.lpstrTitle = L"选择点击 Dock 音乐图标调起的默认音乐软件（如网易云音乐 cloudmusic.exe）";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    m_config.preferredMusicApp = fileBuf;
    m_config.preferredMusicAppName = AppResolver::FriendlyNameForPath(fileBuf);
    SaveConfigSync(m_config);
    m_settings.SyncConfig(m_config);
}

void DockWindow::ResetPreferredMusicApp() {
    m_config.preferredMusicApp.clear();
    m_config.preferredMusicAppName.clear();
    SaveConfigSync(m_config);
    m_settings.SyncConfig(m_config);
}

void DockWindow::PinRecentItem(size_t index) {
    if (index >= m_items.size() || m_items[index]->kind != DockSlotKind::Recent) return;

    auto item = std::move(m_items[index]);
    m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(index));
    if (!item->recentKey.empty()) m_suppressedRecentKeys.erase(item->recentKey);
    item->kind = DockSlotKind::Pinned;
    item->recentKey.clear();

    // 规范化固定目标路径：
    // 1) Steam (steamwebhelper.exe -> steam.exe)、Windhawk (UI\windhawk.exe -> windhawk.exe)
    // 2) MSIX / Store 应用（如 Spotify）：若 target 落到带版本号的 WindowsApps\*.exe，强制转写为稳定的 shell:AppsFolder\<AUMID>
    if (!item->config.target.empty() && _wcsnicmp(item->config.target.c_str(), L"shell:AppsFolder\\", 17) != 0) {
        const std::wstring steamFixed = tray_wake::NormalizeSteamExePath(item->config.target);
        if (steamFixed != item->config.target && GetFileAttributesW(steamFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
            item->config.target = steamFixed;
            if (item->config.name.empty() || item->config.name.find(L"steamwebhelper") != std::wstring::npos) {
                item->config.name = L"Steam";
            }
        }
        const std::wstring whFixed = tray_wake::NormalizeWindhawkExePath(item->config.target);
        if (whFixed != item->config.target && GetFileAttributesW(whFixed.c_str()) != INVALID_FILE_ATTRIBUTES) {
            item->config.target = whFixed;
            if (item->config.name.empty()) item->config.name = L"Windhawk";
        }
        if (tray_wake::IsMsixProtectedExePath(item->config.target)) {
            std::wstring msixAumid;
            for (DWORD pid : item->pids) {
                if (pid <= 4) continue;
                if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                    UINT32 aLen = 0;
                    if (GetApplicationUserModelId(hp, &aLen, nullptr) == ERROR_INSUFFICIENT_BUFFER && aLen > 1) {
                        std::wstring raw(aLen, L'\0');
                        if (GetApplicationUserModelId(hp, &aLen, raw.data()) == ERROR_SUCCESS) {
                            while (!raw.empty() && raw.back() == L'\0') raw.pop_back();
                            if (!raw.empty()) {
                                msixAumid = std::move(raw);
                                CloseHandle(hp);
                                break;
                            }
                        }
                    }
                    CloseHandle(hp);
                }
            }
            if (msixAumid.empty() && !item->identity.aumidLower.empty()) {
                msixAumid = item->identity.aumidLower;
            }
            if (!msixAumid.empty()) {
                item->config.target = L"shell:AppsFolder\\" + msixAumid;
            }
        }
        item->identity = AppResolver::ResolveConfigTarget(item->config.target, item->config.name);
    }

    const size_t insertPos = FirstPinnedIndex() + PinnedCount();
    m_items.insert(m_items.begin() + static_cast<ptrdiff_t>(insertPos), std::move(item));
    SyncPinnedToConfig();
    EnsureSeparator();
    ReconcileVisualTree();
    SyncSecondaryDockSlots();
    m_layoutStructureChanged = true;
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::RememberRemoval(const DockItemConfig& item, size_t slot) {
    const size_t first=FirstPinnedIndex();
    m_lastRemoval=dock_undo::Removed{item,slot>first?slot-first:0,GetTickCount64()};
    if (!m_fullscreenActive && !m_gameModeActive)
        m_floatingTip.ShowTip(L"已取消固定 · 6 秒内右键分隔线或空白处撤销",m_monitor,m_config.dockPosition,
                              m_config.iconSize,m_config.bottomMargin,m_theme,m_config.useAppleFont);
}

void DockWindow::RestoreRemoval(uint64_t timestamp) {
    // The user may keep the menu open. Restore only the entry offered by that menu.
    if (!m_lastRemoval || timestamp!=m_lastRemoval->at || m_dragPhase!=DragPhase::None) return;
    const auto pos=m_lastRemoval->Position(m_config.pinned);
    if (!pos || *pos>PinnedCount()) return;
    const auto item=m_lastRemoval->item;
    const int px=mathx::Clamp(static_cast<int>(std::ceil(m_config.iconSize*m_config.magnification*m_dpiScale)),128,256);
    auto entry=CreateIconEntry(DockSlotKind::Pinned,item,ExtractItemIcon(item,px));
    entry->appearance.Snap(.05f);
    m_items.insert(m_items.begin()+static_cast<ptrdiff_t>(FirstPinnedIndex()+*pos),std::move(entry));
    m_lastRemoval.reset();
    SyncPinnedToConfig();
    EnsureSeparator();
    SyncRunningApps();
    ReconcileVisualTree();
    SyncSecondaryDockSlots();
    m_layoutStructureChanged=true;
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::UnpinItem(size_t index, bool withPuff, bool suppressRecent) {
    if (index >= m_items.size() || m_items[index]->kind != DockSlotKind::Pinned) return;
    (void)suppressRecent;
    RememberRemoval(m_items[index]->config,index);

    if (withPuff && index < m_layout.items.size()) {
        const auto& l = m_layout.items[index];
        m_effects.SpawnPuff(l.centerX, l.centerY, l.width, m_items[index]->brush);
    }

    // UX-21：取消固定仍在运行的软件时，不抑制其出现在「正在运行」区，确保运行中窗口依然可见可切！
    m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(index));
    SyncPinnedToConfig();
    EnsureSeparator();
    SyncRunningApps();
    ReconcileVisualTree();
    m_layoutStructureChanged = true;
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::HideRecentItem(size_t index, bool withPuff) {
    if (index >= m_items.size() || m_items[index]->kind != DockSlotKind::Recent) return;

    if (withPuff && index < m_layout.items.size()) {
        const auto& l = m_layout.items[index];
        m_effects.SpawnPuff(l.centerX, l.centerY, l.width, m_items[index]->brush);
    }
    if (!m_items[index]->recentKey.empty()) {
        m_suppressedRecentKeys.insert(m_items[index]->recentKey);
    }
    m_items.erase(m_items.begin() + static_cast<ptrdiff_t>(index));
    EnsureSeparator();
    ReconcileVisualTree();
    SyncSecondaryDockSlots();
    m_layoutStructureChanged = true;
    Wake();
}

void DockWindow::ChooseCustomIcon(const std::wstring& pinnedTarget) {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_renderHwnd;
    ofn.lpstrFilter =
        L"图标与图片 (*.png;*.ico;*.jpg;*.bmp)\0*.png;*.ico;*.jpg;*.jpeg;*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = ARRAYSIZE(fileBuf);
    ofn.lpstrTitle = L"选择自定义图标";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);
    const std::wstring persisted = IconExtractor::PersistCustomIconCopy(fileBuf);
    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Pinned && item->config.target == pinnedTarget) {
            item->config.customIcon = persisted;
            item->bitmap = ExtractItemIcon(item->config, extractPx);
            UploadItemSurface(*item);
            SyncPinnedToConfig();
            m_settings.SyncConfig(m_config);
            SyncSecondaryDockSlots();
            Wake();
            break;
        }
    }
}

void DockWindow::ClearCustomIcon(const std::wstring& pinnedTarget) {
    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);
    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Pinned && item->config.target == pinnedTarget) {
            item->config.customIcon.clear();
            item->bitmap = ExtractItemIcon(item->config, extractPx);
            UploadItemSurface(*item);
            SyncPinnedToConfig();
            m_settings.SyncConfig(m_config);
            SyncSecondaryDockSlots();
            Wake();
            break;
        }
    }
}

void DockWindow::ShowPowerMenu(int anchorScreenX, int anchorScreenY) {
    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();

    std::vector<ContextMenuItem> menu = {
        {1, L"锁定屏幕", true, false, false, false},
        {2, L"睡眠", true, false, false, false},
        {3, L"注销当前账户…", true, false, false, false},
        ContextMenuItem::Separator(),
        {4, L"重启", true, false, true, false},
        {5, L"关机", true, false, true, false},
    };

    m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [](int id) {
        auto reportPowerFailure = [](const wchar_t* actionName, const std::wstring& err) {
            const std::wstring msg =
                std::wstring(L"无法执行「") + actionName + L"」操作。\n\n原因：" +
                (err.empty() ? L"系统权限不足或策略限制，请尝试以管理员身份运行 MacDock。" : err);
            MessageBoxW(nullptr, msg.c_str(), L"MacDock 电源控制失败",
                        MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
        };
        std::wstring err;
        switch (id) {
            case 1:
                if (!SystemAudio::LockScreen(&err)) reportPowerFailure(L"锁定屏幕", err);
                break;
            case 2:
                if (!SystemAudio::SleepSystem(&err)) reportPowerFailure(L"睡眠", err);
                break;
            case 3:
                if (MessageBoxW(nullptr, L"确定要注销当前 Windows 登录账户吗？", L"MacDock 电源中心",
                                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST) ==
                    IDYES) {
                    if (!SystemAudio::SignOutUser(&err)) reportPowerFailure(L"注销当前账户", err);
                }
                break;
            case 4:
                // Item 4：取消「重启」二次确认弹窗，点击后直达系统重启指令
                if (!SystemAudio::RestartSystem(&err)) reportPowerFailure(L"重启", err);
                break;
            case 5:
                // Item 4：取消「关机」二次确认弹窗，点击后直达系统关机指令
                if (!SystemAudio::ShutdownSystem(&err)) reportPowerFailure(L"关机", err);
                break;
        }
    });
}

static void CloseSelectedWindows(const std::vector<TrackedWindow>& selected) {
    std::unordered_set<HWND> seen;
    bool refused = false;
    for (const auto& w : selected) {
        if (!seen.insert(w.hwnd).second) continue;
        if (!w.IsCurrent() || !Launcher::CloseWindowGracefully(w.hwnd)) refused = true;
    }
    if (refused) Launcher::ReportExitUnverified();
}

void DockWindow::ShowItemContextMenu(size_t index, int anchorScreenX, int anchorScreenY) {
    if (index >= m_items.size() || !m_items[index] || m_items[index]->kind == DockSlotKind::Separator)
        return;
    const auto requested = m_items[index]->activationId;
    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();
    if (index >= m_items.size() || !m_items[index] ||
        !activation_click::Matches(requested, m_items[index]->activationId)) return;
    const auto& item = *m_items[index];

    std::vector<ContextMenuItem> menu;
    if (item.kind == DockSlotKind::Launchpad) {
        menu.push_back({kMenuCmdOpen, L"打开启动台 (支持右上角切换窗口化)", true, false, false, false});
        menu.push_back({kMenuCmdAddLaunchpadApp, L"＋ 添加应用 / 绿色软件到启动台…", true, false, false, false});
        menu.push_back({kMenuCmdPinToggle,
                        m_config.launchpadWindowed ? L"启动台窗口化模式（已开启）" : L"启用启动台窗口化模式",
                        true, m_config.launchpadWindowed, false, false});
        menu.push_back({kGlobalCmdSpotlight, L"打开 Spotlight 聚焦搜索", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kGlobalCmdSettings, L"启动台与快捷键设置…", true, false, false, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this](int id) {
            if (id == kMenuCmdOpen) ToggleLaunchpad();
            else if (id == kMenuCmdAddLaunchpadApp) {
                if (!m_launchpad.IsVisible()) ToggleLaunchpad();
                m_launchpad.PromptAndAddCustomApps();
                m_settings.SyncConfig(m_config);
            } else if (id == kMenuCmdPinToggle) {
                m_config.launchpadWindowed = !m_config.launchpadWindowed;
                SaveConfigSync(m_config);
                m_settings.SyncConfig(m_config);
                if (m_launchpad.IsVisible()) {
                    m_launchpad.SetWindowedMode(m_config.launchpadWindowed);
                }
            } else if (id == kGlobalCmdSpotlight) ToggleSpotlight();
            else if (id == kGlobalCmdSettings) m_settings.Show(m_config, m_theme, m_dpiScale, 6);
        });
        return;
    }

    if (item.kind == DockSlotKind::IPhoneMirror) {
        const bool hasCustom = m_config.moduleCustomIcons.count(L"iphone") > 0;
        menu.push_back({kMenuCmdOpen, L"打开 iPhone 屏幕镜像 (无线 AirPlay / USB)", true, false, false, false});
        menu.push_back({kGlobalCmdSettings, L"iPhone 镜像画质与连接设置…", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdChooseModIcon, L"更改自定义图标…", true, false, false, false});
        if (hasCustom) menu.push_back({kMenuCmdResetModIcon, L"恢复默认图标", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏 iPhone 镜像", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this](int id) {
            if (id == kMenuCmdOpen) ToggleIPhoneMirror();
            else if (id == kGlobalCmdSettings) m_settings.Show(m_config, m_theme, m_dpiScale, 5);
            else if (id == kMenuCmdMoveLeft) MoveRightModule(DockSlotKind::IPhoneMirror, -1);
            else if (id == kMenuCmdMoveRight) MoveRightModule(DockSlotKind::IPhoneMirror, 1);
            else if (id == kMenuCmdChooseModIcon) ChooseModuleCustomIcon(L"iphone");
            else if (id == kMenuCmdResetModIcon) ClearModuleCustomIcon(L"iphone");
            else if (id == kMenuCmdHideRightMod) SetRightModuleVisible(DockSlotKind::IPhoneMirror, false);
        });
        return;
    }

    if (item.kind == DockSlotKind::Music) {
        const std::wstring playerLabel =
            L"打开音乐播放器 (" + MediaSession::DetectInstalledMusicPlayerName(m_config.preferredMusicApp) + L")";
        menu.push_back({kMenuCmdMusicOpenPlayer, playerLabel, true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMusicPlay, L"播放 / 暂停", true, false, false, false});
        menu.push_back({kMenuCmdMusicPrev, L"上一首", true, false, false, false});
        menu.push_back({kMenuCmdMusicNext, L"下一首", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMusicCycleSkin, L"切换胶囊材质皮肤（毛玻璃 / 黑曜 / 封面流光 / 极光 / 纯图标）",
                        true, false, false, false});
        menu.push_back({kMenuCmdMusicCycleAccent, L"切换歌词与音柱强调色（冰蓝 / 翡翠 / 樱粉 / 流金 / 雪白）",
                        true, false, false, false});
        menu.push_back({kMenuCmdMusicCycleSize, L"切换播放器胶囊宽度（紧凑 / 标准 / 宽屏）", true, false, false,
                        false});
        menu.push_back({kMenuCmdMusicChooseApp, L"选择默认音乐软件…", true, false, false, false});
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏音乐模块", true, false, true, false});
        menu.push_back({kGlobalCmdSettings, L"音乐外观…", true, false, false, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this](int id) {
            if (id == kMenuCmdMusicOpenPlayer) OpenAssociatedMusicPlayer();
            else if (id == kMenuCmdMusicPlay) m_mediaSession.TogglePlayPause();
            else if (id == kMenuCmdMusicPrev) m_mediaSession.PrevTrack();
            else if (id == kMenuCmdMusicNext) m_mediaSession.NextTrack();
            else if (id == kMenuCmdMusicCycleSkin) {
                static const wchar_t* kSkins[] = {L"frosted_glass", L"obsidian", L"album_tint", L"aurora",
                                                  L"minimal_icon"};
                int cur = 0;
                for (int i = 0; i < 5; ++i) {
                    if (m_config.musicSkin == kSkins[i]) cur = i;
                }
                DockConfig next = m_config;
                next.musicSkin = kSkins[(cur + 1) % 5];
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                return;
            } else if (id == kMenuCmdMusicCycleAccent) {
                static const wchar_t* kAcc[] = {L"cyan", L"emerald", L"pink", L"gold", L"white"};
                int cur = 0;
                for (int i = 0; i < 5; ++i) {
                    if (m_config.musicAccent == kAcc[i]) cur = i;
                }
                DockConfig next = m_config;
                next.musicAccent = kAcc[(cur + 1) % 5];
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                return;
            } else if (id == kMenuCmdMusicCycleSize) {
                static const wchar_t* kSz[] = {L"compact", L"standard", L"wide"};
                int cur = 1;
                for (int i = 0; i < 3; ++i) {
                    if (m_config.musicSizeMode == kSz[i]) cur = i;
                }
                DockConfig next = m_config;
                next.musicSizeMode = kSz[(cur + 1) % 3];
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                return;
            } else if (id == kMenuCmdMusicChooseApp) ChoosePreferredMusicApp();
            else if (id == kMenuCmdMoveLeft) MoveRightModule(DockSlotKind::Music, -1);
            else if (id == kMenuCmdMoveRight) MoveRightModule(DockSlotKind::Music, 1);
            else if (id == kMenuCmdHideRightMod) SetRightModuleVisible(DockSlotKind::Music, false);
            else if (id == kGlobalCmdSettings) m_settings.Show(m_config, m_theme, m_dpiScale, 0);
            m_mediaSession.RequestRefresh();
            RefreshMusicSlotIfChanged();
        });
        return;
    }

    if (item.kind == DockSlotKind::Tray) {
        const bool hasCustom = m_config.moduleCustomIcons.count(L"tray") > 0;
        menu.push_back({kMenuCmdOpen, L"打开后台应用与系统托盘", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdChooseModIcon, L"更改自定义图标…", true, false, false, false});
        if (hasCustom) menu.push_back({kMenuCmdResetModIcon, L"恢复默认图标", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏系统托盘", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, anchorScreenX, anchorScreenY](int id) {
                               if (id == kMenuCmdOpen) {
                                   const bool isTop =
                                       (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
                                   ToggleTrayPopupAt(anchorScreenX, anchorScreenY, isTop,
                                                     DockTrayPopupWindow::AnchorSource::Dock);
                               } else if (id == kMenuCmdMoveLeft) MoveRightModule(DockSlotKind::Tray, -1);
                               else if (id == kMenuCmdMoveRight) MoveRightModule(DockSlotKind::Tray, 1);
                               else if (id == kMenuCmdChooseModIcon) ChooseModuleCustomIcon(L"tray");
                               else if (id == kMenuCmdResetModIcon) ClearModuleCustomIcon(L"tray");
                               else if (id == kMenuCmdHideRightMod) SetRightModuleVisible(DockSlotKind::Tray, false);
                           });
        return;
    }

    if (item.kind == DockSlotKind::Power) {
        const bool hasCustom = m_config.moduleCustomIcons.count(L"power") > 0;
        menu.push_back({kMenuCmdOpen, L"打开电源操作菜单…", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdChooseModIcon, L"更改自定义图标…", true, false, false, false});
        if (hasCustom) menu.push_back({kMenuCmdResetModIcon, L"恢复默认图标", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏电源中心", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, anchorScreenX, anchorScreenY](int id) {
                               if (id == kMenuCmdOpen) ShowPowerMenu(anchorScreenX, anchorScreenY);
                               else if (id == kMenuCmdMoveLeft) MoveRightModule(DockSlotKind::Power, -1);
                               else if (id == kMenuCmdMoveRight) MoveRightModule(DockSlotKind::Power, 1);
                               else if (id == kMenuCmdChooseModIcon) ChooseModuleCustomIcon(L"power");
                               else if (id == kMenuCmdResetModIcon) ClearModuleCustomIcon(L"power");
                               else if (id == kMenuCmdHideRightMod) SetRightModuleVisible(DockSlotKind::Power, false);
                           });
        return;
    }

    if (item.kind == DockSlotKind::Clock) {
        menu.push_back({kMenuCmdOpen, L"打开含农历的日历", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏时间与日期", true, false, true, false});
        const DockOrientation dockOri = DockLayout::ParseOrientation(m_config.dockPosition);
        const bool isTopDock = (dockOri == DockOrientation::Top);
        const int sideMode = (dockOri == DockOrientation::Top) ? 1
                           : (dockOri == DockOrientation::Left) ? 2
                           : (dockOri == DockOrientation::Right) ? 3 : 0;
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, anchorScreenX, anchorScreenY, isTopDock, sideMode](int id) {
                               if (id == kMenuCmdOpen) {
                                   m_calendarPopup.Toggle(anchorScreenX, anchorScreenY, isTopDock, m_theme,
                                                          m_dpiScale, sideMode);
                               } else if (id == kMenuCmdMoveLeft) {
                                   MoveRightModule(DockSlotKind::Clock, -1);
                               } else if (id == kMenuCmdMoveRight) {
                                   MoveRightModule(DockSlotKind::Clock, 1);
                               } else if (id == kMenuCmdHideRightMod) {
                                   SetRightModuleVisible(DockSlotKind::Clock, false);
                               }
                           });
        return;
    }

    if (item.kind == DockSlotKind::Trash) {
        const bool hasCustom = m_config.moduleCustomIcons.count(L"trash") > 0;
        menu.push_back({kMenuCmdOpen, L"打开废纸篓", true, false, false, false});
        menu.push_back({kMenuCmdEmptyTrash, L"倾倒废纸篓", m_recycleBin.HasItems(), false, true, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdChooseModIcon, L"更改自定义图标…", true, false, false, false});
        if (hasCustom) menu.push_back({kMenuCmdResetModIcon, L"恢复默认图标", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏废纸篓", true, false, true, false});

        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this](int id) {
            if (id == kMenuCmdOpen) Launcher::Launch(L"shell:RecycleBinFolder");
            else if (id == kMenuCmdEmptyTrash) Launcher::EmptyRecycleBin(m_renderHwnd);
            else if (id == kMenuCmdMoveLeft) MoveRightModule(DockSlotKind::Trash, -1);
            else if (id == kMenuCmdMoveRight) MoveRightModule(DockSlotKind::Trash, 1);
            else if (id == kMenuCmdChooseModIcon) ChooseModuleCustomIcon(L"trash");
            else if (id == kMenuCmdResetModIcon) ClearModuleCustomIcon(L"trash");
            else if (id == kMenuCmdHideRightMod) SetRightModuleVisible(DockSlotKind::Trash, false);
        });
        return;
    }

    if (item.kind == DockSlotKind::Stack) {
        const std::wstring folder = item.config.target;
        const std::wstring title = item.config.name;
        const bool hasCustom = m_config.moduleCustomIcons.count(L"downloads") > 0;
        menu.push_back({kMenuCmdOpen, L"展开文件夹堆栈", true, false, false, false});
        menu.push_back({kMenuCmdOpenFolder, L"在资源管理器中打开", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdChooseStackFolder, L"更换堆栈目录文件夹…", true, false, false, false});
        if (!m_config.downloadsStackPath.empty()) {
            menu.push_back({kMenuCmdResetStackFolder, L"恢复默认“下载”目录", true, false, false, false});
        }
        menu.push_back({kMenuCmdMoveLeft, L"向左移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdMoveRight, L"向右移动位置（或直接拖拽）", true, false, false, false});
        menu.push_back({kMenuCmdChooseModIcon, L"更改自定义图标…", true, false, false, false});
        if (hasCustom) menu.push_back({kMenuCmdResetModIcon, L"恢复默认图标", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdHideRightMod, L"从程序坞隐藏此堆栈", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, folder, title, anchorScreenX, anchorScreenY](int id) {
                               if (id == kMenuCmdOpen) {
                                   const DockOrientation sOri = DockLayout::ParseOrientation(m_config.dockPosition);
                                   const int stackSide = (sOri == DockOrientation::Top) ? 1 :
                                                         (sOri == DockOrientation::Left) ? 2 :
                                                         (sOri == DockOrientation::Right) ? 3 : 0;
                                   m_stackPopup.Show(Str::ExpandEnv(folder), title, anchorScreenX, anchorScreenY,
                                                     m_theme, m_dpiScale, stackSide);
                               } else if (id == kMenuCmdOpenFolder) {
                                   Launcher::Launch(folder);
                               } else if (id == kMenuCmdChooseStackFolder) {
                                   ChooseDownloadsStackFolder();
                               } else if (id == kMenuCmdResetStackFolder) {
                                   m_config.downloadsStackPath.clear();
                                   m_config.downloadsStackName.clear();
                                   SaveConfigSync(m_config);
                                   ReloadConfig(m_config);
                               } else if (id == kMenuCmdMoveLeft) {
                                   MoveRightModule(DockSlotKind::Stack, -1);
                               } else if (id == kMenuCmdMoveRight) {
                                   MoveRightModule(DockSlotKind::Stack, 1);
                               } else if (id == kMenuCmdChooseModIcon) {
                                   ChooseModuleCustomIcon(L"downloads");
                               } else if (id == kMenuCmdResetModIcon) {
                                   ClearModuleCustomIcon(L"downloads");
                               } else if (id == kMenuCmdHideRightMod) {
                                   SetRightModuleVisible(DockSlotKind::Stack, false);
                               }
                           });
        return;
    }

    if (item.kind == DockSlotKind::Minimized) {
        HWND targetHwnd = item.minimizedHwnd;
        if (item.windows.empty() || item.windows.front().hwnd != targetHwnd ||
            !item.windows.front().IsCurrent()) return;
        const auto selected = item.windows.front();
        menu.push_back({kMenuCmdRestoreApp, L"恢复窗口", true, false, false, false});
        menu.push_back({kMenuCmdMaximizeApp, L"最大化窗口", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdCloseApp, L"关闭窗口", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, selected, targetHwnd, anchorScreenX, anchorScreenY](int id) {
                               if (!selected.IsCurrent()) {
                                   if (id == kMenuCmdCloseApp) Launcher::ReportExitUnverified();
                                   SetTimer(m_renderHwnd, kTimerWindowSync, 30, nullptr);
                                   return;
                               }
                               if (id == kMenuCmdRestoreApp || id == kMenuCmdOpen) {
                                   RestoreOrActivateWindow(targetHwnd, anchorScreenX, anchorScreenY, m_monitor);
                                   SetTimer(m_renderHwnd, kTimerWindowSync, 80, nullptr);
                               } else if (id == kMenuCmdMaximizeApp) {
                                   // UX-23：原子最大化恢复激活，避免异步 SW_MAXIMIZE 被后续同步 SW_RESTORE 覆盖
                                   Launcher::ActivateWindow(targetHwnd, nullptr, true);
                                   SetTimer(m_renderHwnd, kTimerWindowSync, 80, nullptr);
                               } else if (id == kMenuCmdCloseApp) {
                                   Launcher::CloseWindowGracefully(targetHwnd);
                                   SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
                               }
                           });
        return;
    }

    const DockItemConfig cfgCopy = item.config;
    const DockSlotKind kindCopy = item.kind;
    const std::vector<TrackedWindow> winCopy = DockActivationWindows(item.identity, item.kind, item.config.args, item.windows);
    const std::wstring recentKeyCopy = item.recentKey;
    const bool bgAliveCopy = item.backgroundAlive && !UsesOriginalDockEntry(item.identity, item.kind, item.config.args);

    bool anyMinimized = false;
    bool anyMaximized = false;
    bool anyNormalOrMax = false;
    // Bind each command to the window that gave the menu its label.
    // Window state can change while the menu is open; never switch siblings.
    struct MenuTargets {
        size_t restore = 0;
        size_t minimize = 0;
        size_t maximize = 0;
    } menuTargets;
    if (!winCopy.empty()) {
        const size_t maxWins = std::min<size_t>(winCopy.size(), 6);
        for (size_t i = 0; i < maxWins; ++i) {
            const HWND wh = winCopy[i].hwnd;
            const bool isMin = winCopy[i].minimized || (wh && IsIconic(wh));
            const bool isMax = !isMin && (wh && IsZoomed(wh));
            if (isMin) {
                if (!anyMinimized) menuTargets.restore = i;
                anyMinimized = true;
            } else {
                if (!anyNormalOrMax) menuTargets.minimize = i;
                anyNormalOrMax = true;
                if (isMax && !anyMaximized) {
                    menuTargets.maximize = i;
                    anyMaximized = true;
                }
            }
            menu.push_back({kMenuCmdWindowBase + static_cast<int>(i), winCopy[i].title, true,
                            winCopy[i].foreground, false, false});
        }
        menu.push_back(ContextMenuItem::Separator());
    }

    // 微信多开托盘实例直达唤醒入口：即便微信 #2 隐藏在系统托盘，也可在 Dock 微信右键菜单一键唤出！
    std::vector<BackgroundTrayApp> hiddenMultiBg;
    if (item.identity.canonicalKey == L"wechat" || item.identity.canonicalKey == L"aliworkbench") {
        const auto allBg = TrayBridge::GetCachedBackgroundApps();
        for (const auto& bg : allBg) {
            if (!bg.isMultiInstanceAccount) continue;
            const bool matchWx = (item.identity.canonicalKey == L"wechat" &&
                                  (bg.pinKey == L"weixin" || bg.pinKey.rfind(L"weixin#", 0) == 0));
            const bool matchQn = (item.identity.canonicalKey == L"aliworkbench" &&
                                  bg.pinKey.rfind(L"aliworkbench#", 0) == 0);
            if ((matchWx || matchQn) &&
                AppResolver::MatchesTrayApp(item.identity, bg.exePath, bg.name, bg.pinKey)) {
                hiddenMultiBg.push_back(bg);
            }
        }
        if (hiddenMultiBg.size() >= 2) {
            for (size_t i = 0; i < hiddenMultiBg.size() && i < 8; ++i) {
                menu.push_back({1200 + static_cast<int>(i), L"打开 / 切换：" + hiddenMultiBg[i].name, true, false,
                                false, false});
            }
            menu.push_back(ContextMenuItem::Separator());
        } else {
            hiddenMultiBg.clear();
        }
    }

    menu.push_back({kMenuCmdOpen, winCopy.empty() ? L"打开" : L"新建窗口 / 打开", true, false, false, false});
    if (!winCopy.empty() || bgAliveCopy) {
        if (anyMinimized || bgAliveCopy) {
            menu.push_back({kMenuCmdRestoreApp, L"恢复 / 显示窗口", true, false, false, false});
        }
        if (!winCopy.empty()) {
            menu.push_back({kMenuCmdMinimizeApp, L"最小化窗口", anyNormalOrMax, false, false, false});
            menu.push_back({kMenuCmdMaximizeApp, anyMaximized ? L"向下还原窗口" : L"最大化窗口", true, false,
                            false, false});
            menu.push_back({kMenuCmdCloseApp, L"关闭窗口", true, false, false, false});
        }
        menu.push_back(ContextMenuItem::Separator());
    }

    menu.push_back({kMenuCmdOpenLocation, L"打开文件所在位置", true, false, false, false});
    menu.push_back({kMenuCmdPinToggle,
                    kindCopy == DockSlotKind::Pinned ? L"从 Dock 中移除" : L"在 Dock 中保留", true, false,
                    kindCopy == DockSlotKind::Pinned, false});
    if (kindCopy == DockSlotKind::Recent) {
        menu.push_back({kMenuCmdHideRightMod, L"从 Dock 隐藏此运行图标（拖出亦可）", true, false, true, false});
    }

    if (kindCopy == DockSlotKind::Pinned) {
        menu.push_back({kMenuCmdChooseIcon, L"更改自定义图标…", true, false, false, false});
        if (!cfgCopy.customIcon.empty()) {
            menu.push_back({kMenuCmdResetIcon, L"恢复默认图标", true, false, false, false});
        }
    }

    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({kMenuCmdUninstall, L"卸载此软件…", true, false, true, false});

    const ResolvedAppIdentity identityCopy = item.identity;
    // A background-only item has no tracked document windows. A unique, exact
    // tray image and its ORIGINAL main/callback window must both be available.
    std::vector<activation_close::Target> backgroundExit;
    if (winCopy.empty() && bgAliveCopy) {
        for (const auto& bg : TrayBridge::GetCachedBackgroundApps()) {
            if (!activation_close::ExactImage(identityCopy.exePathLower, bg.exePath)) continue;
            const auto proof = bg.mainProof ? bg.mainProof : bg.callbackProof;
            if (bg.isMultiInstanceAccount || bg.pinKey.find(L'#') != std::wstring::npos ||
                !backgroundExit.empty() || !proof ||
                (proof.pid != bg.pid && std::find(bg.pids.begin(), bg.pids.end(), proof.pid) == bg.pids.end())) {
                backgroundExit.clear();
                break;
            }
            backgroundExit.push_back({proof, bg.exePath});
        }
    }
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({9099, L"MacDock 偏好设置…", true, false, false, false});
    // 需求 6：将「强制退出」置于右键菜单最下方，贴合操作习惯
    if (!winCopy.empty() || bgAliveCopy) {
        const bool canForceQuit = !winCopy.empty() || bgAliveCopy;
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdForceQuit, L"强制退出", canForceQuit, false, true, false});
    }

    m_contextMenu.Show(
        anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
        [this, cfgCopy, kindCopy, winCopy, backgroundExit, identityCopy, recentKeyCopy, anyMaximized,
         hiddenMultiBg, menuTargets](int id) {
            if (id >= 1200 && id < 1200 + static_cast<int>(hiddenMultiBg.size())) {
                TrayBridge::ActivateOrLaunchBackgroundApp(hiddenMultiBg[id - 1200]);
                return;
            }
            if (id >= kMenuCmdWindowBase &&
                id < kMenuCmdWindowBase + static_cast<int>(winCopy.size())) {
                const auto& selected = winCopy[id - kMenuCmdWindowBase];
                if (selected.IsCurrent())
                    RestoreOrActivateWindow(selected.hwnd, 0, 0, m_monitor, identityCopy.canonicalKey);
                return;
            }
            if ((id == kMenuCmdCloseApp || id == kMenuCmdForceQuit || id == kMenuCmdRestoreApp ||
                 id == kMenuCmdMinimizeApp || id == kMenuCmdMaximizeApp) &&
                std::any_of(winCopy.begin(), winCopy.end(), [](const auto& w) { return !w.IsCurrent(); })) {
                if (id == kMenuCmdCloseApp || id == kMenuCmdForceQuit) Launcher::ReportExitUnverified();
                SetTimer(m_renderHwnd, kTimerWindowSync, 30, nullptr);
                return;
            }
            // Explicit account commands above already carry a selected tray
            // identity. Generic commands must not guess an account by order.
            if (id == kMenuCmdOpen) {
                Launcher::Launch(cfgCopy.target, cfgCopy.args, m_monitor, cfgCopy.name);
            } else if (id == kMenuCmdRestoreApp) {
                if (const auto* selected = DockRestoreWindow(identityCopy, kindCopy, winCopy, menuTargets.restore)) {
                    if (selected->IsCurrent()) RestoreOrActivateWindow(selected->hwnd, 0, 0, m_monitor, identityCopy.canonicalKey);
                } else if (!cfgCopy.target.empty()) {
                    Launcher::Launch(cfgCopy.target, cfgCopy.args, m_monitor, cfgCopy.name);
                }
            } else if (id == kMenuCmdMinimizeApp && !winCopy.empty()) {
                const auto& w = winCopy[menuTargets.minimize];
                if (!IsIconic(w.hwnd) && w.IsCurrent()) {
                    if (m_config.enableMinimizeAnim) MinimizeHwndToDockWithGenie(w.hwnd);
                    else Launcher::MinimizeWindow(w.hwnd);
                }
            } else if (id == kMenuCmdMaximizeApp && !winCopy.empty()) {
                const auto& w = winCopy[menuTargets.maximize];
                if (anyMaximized) {
                    if (IsZoomed(w.hwnd) && !IsIconic(w.hwnd) && w.IsCurrent() &&
                        ShowWindowAsync(w.hwnd, SW_RESTORE) && w.IsCurrent()) {
                        Launcher::ActivateWindow(w.hwnd);
                    }
                } else if (w.IsCurrent()) {
                    Launcher::ActivateWindow(w.hwnd, nullptr, true);
                }
            } else if (id == kMenuCmdOpenLocation) {
                Launcher::OpenFileLocation(cfgCopy.target);
            } else if (id == kMenuCmdPinToggle) {
                if (kindCopy == DockSlotKind::Pinned) {
                    for (size_t i = 0; i < m_items.size(); ++i) {
                        if (m_items[i]->kind == DockSlotKind::Pinned &&
                            m_items[i]->config.target == cfgCopy.target) {
                            UnpinItem(i, true, true);
                            break;
                        }
                    }
                } else {
                    for (size_t i = 0; i < m_items.size(); ++i) {
                        if (m_items[i]->kind == DockSlotKind::Recent &&
                            m_items[i]->recentKey == recentKeyCopy) {
                            PinRecentItem(i);
                            break;
                        }
                    }
                }
            } else if (id == kMenuCmdHideRightMod && kindCopy == DockSlotKind::Recent) {
                for (size_t i = 0; i < m_items.size(); ++i) {
                    if (m_items[i]->kind == DockSlotKind::Recent &&
                        m_items[i]->recentKey == recentKeyCopy) {
                        HideRecentItem(i, true);
                        break;
                    }
                }
            } else if (id == kMenuCmdChooseIcon) {
                ChooseCustomIcon(cfgCopy.target);
            } else if (id == kMenuCmdResetIcon) {
                ClearCustomIcon(cfgCopy.target);
            } else if (id == kMenuCmdUninstall) {
                Launcher::UninstallApp(cfgCopy.name, cfgCopy.target);
            } else if (id == kMenuCmdCloseApp) {
                CloseSelectedWindows(winCopy);
                SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
            } else if (id == kMenuCmdForceQuit) {
                std::vector<activation_close::Target> targets = backgroundExit;
                for (const auto& w : winCopy)
                    targets.push_back({w.host, identityCopy.exePathLower});
                HWND notifyHwnd = m_renderHwnd;
                const auto notifyProof = Launcher::CurrentWindowKey(notifyHwnd);
                std::thread([targets = std::move(targets), notifyHwnd, notifyProof]() {
                    struct CoInitGuard {
                        HRESULT hr;
                        CoInitGuard() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
                        ~CoInitGuard() {
                            if (SUCCEEDED(hr)) CoUninitialize();
                        }
                    } coGuard;
                    try {
                        Launcher::ForceQuitFromMenu(targets);
                        // 立即刷新后台托盘缓存并通知主线程同步 Dock + 菜单栏托盘状态，彻底消除进程已死但红点/托盘残留
                        TrayBridge::EnumerateBackgroundApps(64, true);
                    } catch (...) {
                    }
                    if (activation_policy::Same(notifyProof, Launcher::CurrentWindowKey(notifyHwnd))) {
                        PostMessageW(notifyHwnd, kMsgForceQuitDone, 0, 0);
                    }
                }).detach();
                SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
            } else if (id == 9099) {
                m_settings.Show(m_config, m_theme, m_dpiScale);
            }
            if (id == kMenuCmdRestoreApp || id == kMenuCmdMinimizeApp || id == kMenuCmdMaximizeApp) {
                SetTimer(m_renderHwnd, kTimerWindowSync, 60, nullptr);
            }
        });
}

void DockWindow::ShowGlobalContextMenu(int anchorScreenX, int anchorScreenY) {
    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();

    const TaskbarMode mode = ParseTaskbarMode(m_config.taskbarMode);
    const bool anyRightHidden = !m_config.showDockMusic || !m_config.showDockIPhoneMirror ||
                                !m_config.showDownloadsStack || !m_config.showDockTray ||
                                !m_config.showDockPower || !m_config.showDockClock || !m_config.showRecycleBin;
    const std::wstring verStr = kMacDockVersionW;
    std::vector<ContextMenuItem> menu = {
        {kGlobalCmdSettings, L"偏好设置… (MacDock v" + verStr + L")", true, false, false, false},
        {kGlobalCmdAddDockItem, L"+ 添加应用或文件到 Dock…", true, false, false, false},
        {kGlobalCmdWallpapers, L"超清壁纸中心与自动轮换…", true, m_config.wallpaperMode != L"off", false, false},
        {kGlobalCmdIPhoneMirror, L"手机屏幕镜像 (iPhone AirPlay / 安卓 120Hz)…", true,
         m_iphoneMirror.IsEngineRunning(), false, false},
        {kGlobalCmdWidgets, L"桌面小组件库 (12款 · 支持堆叠)…", true, m_config.desktopWidgetsEnabled, false, false},
    };
    const uint64_t offeredRemoval=m_lastRemoval && m_lastRemoval->Available(GetTickCount64()) &&
        m_lastRemoval->Position(m_config.pinned) ? m_lastRemoval->at : 0;
    if (offeredRemoval) menu.insert(menu.begin()+1,ContextMenuItem{kGlobalCmdUndoPin,
        L"撤销取消固定 · " + m_lastRemoval->item.name.substr(0,24),true,false,false,false});
    if (anyRightHidden) {
        menu.push_back({kGlobalCmdRestoreRightMods, L"恢复右侧已隐藏的功能模块", true, false, false, false});
    }
    // 模块9 #5：将原 31 行超长右键菜单精简为 13 行主菜单 + 2 个清晰子菜单，首项「偏好设置…」永远置顶可见且不溢屏！
    ContextMenuItem suiteGroup;
    suiteGroup.id = -101;
    suiteGroup.label = L"桌面套件与快捷入口";
    suiteGroup.enabled = true;
    suiteGroup.children = {
        {kGlobalCmdLaunchpad, L"启动台 (支持添加应用 / 批量回收站)", true, false, false, false},
        {kGlobalCmdQuickSearch, L"极速全盘搜索与智能剪贴板（双击 Ctrl）", true, false, false, false},
        {kGlobalCmdSpotlight, L"Spotlight 聚焦搜索与计算器", true, false, false, false},
        {kGlobalCmdMissionControl, L"调度中心 (Mission Control)", true, false, false, false},
        ContextMenuItem::Separator(),
        {kGlobalCmdControlCenter, L"液态玻璃控制中心", true, false, false, false},
        {kGlobalCmdNotifCenter, L"MacDock 通知中心", true, false, false, false},
        {kGlobalCmdDesktopBoxes, L"macOS 桌面文件夹收纳框", true, m_config.desktopBoxesEnabled, false, false},
        {kGlobalCmdStageManager, L"120Hz 3D 台前调度 (Stage Manager)", true, m_config.stageManagerEnabled,
         false, false},
        {kGlobalCmdDesktopIcons, L"显示桌面图标", true, SystemControl::AreDesktopIconsVisible(), false, false},
        {kGlobalCmdMenuBar, L"顶部 macOS 菜单栏", true, m_config.menuBarEnabled, false, false},
        {kGlobalCmdDynamicIsland, L"灵动岛（独立小软件 · 零冲突）", true,
         m_config.dynamicIslandEnabled && m_islandProcess.IsRunning(), false, false},
    };

    ContextMenuItem behaviorGroup;
    behaviorGroup.id = -102;
    behaviorGroup.label = L"任务栏与隐藏行为";
    behaviorGroup.enabled = true;
    behaviorGroup.children = {
        {kGlobalCmdTaskbarKeep, L"任务栏：恢复并保留原生任务栏", true, mode == TaskbarMode::Keep, false, false},
        {kGlobalCmdTaskbarAppBar, L"任务栏：避让工作区 (AppBar)", true, mode == TaskbarMode::AppBar, false,
         false},
        {kGlobalCmdTaskbarHide, L"任务栏：彻底隐藏（默认保留工作区）", true, mode == TaskbarMode::Hide, false,
         false},
        ContextMenuItem::Separator(),
        {kGlobalCmdSmartHide, L"Dock 智能自动隐藏", true, m_config.smartHide, false, false},
        {kGlobalCmdDockHideOnMaximized, L"窗口最大化时仅隐藏 Dock（保留顶部栏）", true,
         m_config.dockHideOnMaximized, false, false},
        {kGlobalCmdHideOnMaximized, L"窗口最大化时同时隐藏 Dock 与顶部栏", true, m_config.hideOnMaximized,
         false, false},
        {kGlobalCmdShowUnpinned, L"在程序坞显示未固定的运行中应用", true, m_config.showRunningUnpinned, false,
         false},
    };

    menu.push_back(ContextMenuItem::Separator());
    menu.push_back(std::move(suiteGroup));
    menu.push_back(std::move(behaviorGroup));
    menu.insert(menu.end(), {
        ContextMenuItem::Separator(),
        {kGlobalCmdOnboarding, L"核心功能上手引导（含偏好设置入口指引）…", true, false, false, false},
        {kGlobalCmdCheckUpdates, L"检查官网更新与开发者日志 (v" + verStr + L")…", true, false, false, false},
        {kGlobalCmdReload, L"重新加载配置", true, false, false, false},
        {kGlobalCmdExit, L"退出 MacDock", true, false, true, false},
    });

    m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this,offeredRemoval](int id) {
        switch (id) {
            case kGlobalCmdUndoPin:
                if (offeredRemoval) RestoreRemoval(offeredRemoval);
                break;
            case kGlobalCmdSettings:
                m_settings.Show(m_config, m_theme, m_dpiScale);
                break;
            case kGlobalCmdAddDockItem:
                ChooseAndAddDockItem();
                break;
            case kGlobalCmdWallpapers:
                m_settings.Show(m_config, m_theme, m_dpiScale, 3);
                break;
            case kGlobalCmdIPhoneMirror:
                ToggleIPhoneMirror();
                break;
            case kGlobalCmdOnboarding:
                ShowOnboardingGuide(1);
                break;
            case kGlobalCmdCheckUpdates:
                m_settings.Show(m_config, m_theme, m_dpiScale, 7);
                break;
            case kGlobalCmdRestoreRightMods:
                m_config.showDockMusic = true;
                m_config.showDockIPhoneMirror = true;
                m_config.showDownloadsStack = true;
                m_config.showDockTray = true;
                m_config.showDockPower = true;
                m_config.showDockClock = true;
                m_config.showRecycleBin = true;
                SaveConfigSync(m_config);
                ReloadConfig(m_config);
                break;
            case kGlobalCmdWidgets:
                m_settings.Show(m_config, m_theme, m_dpiScale, 4);
                break;
            case kGlobalCmdQuickSearch:
                ToggleQuickSearch(file_search_logic::QuickSearchMode::Files);
                break;
            case kGlobalCmdSpotlight:
                ToggleSpotlight();
                break;
            case kGlobalCmdDesktopBoxes:
                ToggleDesktopBoxes();
                break;
            case kGlobalCmdDesktopIcons:
                ToggleDesktopIcons();
                break;
            case kGlobalCmdStageManager:
                ToggleStageManager();
                break;
            case kGlobalCmdMenuBar: {
                DockConfig next = m_config;
                next.menuBarEnabled = !m_config.menuBarEnabled;
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                break;
            }
            case kGlobalCmdDynamicIsland: {
                DockConfig next = m_config;
                next.dynamicIslandEnabled = !m_config.dynamicIslandEnabled;
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                break;
            }
            case kGlobalCmdNotifCenter:
                ToggleNotificationCenter();
                break;
            case kGlobalCmdControlCenter:
                ToggleControlCenter();
                break;
            case kGlobalCmdMissionControl:
                ToggleMissionControl();
                break;
            case kGlobalCmdLaunchpad:
                ToggleLaunchpad();
                break;
            case kGlobalCmdTaskbarKeep:
                m_config.taskbarMode = L"keep";
                SaveConfigSync(m_config);
                ApplyTaskbarMode();
                m_settings.SyncConfig(m_config);
                break;
            case kGlobalCmdTaskbarAppBar:
                m_config.taskbarMode = L"appbar";
                SaveConfigSync(m_config);
                ApplyTaskbarMode();
                m_settings.SyncConfig(m_config);
                break;
            case kGlobalCmdTaskbarHide:
                m_config.taskbarMode = L"hide";
                SaveConfigSync(m_config);
                ApplyTaskbarMode();
                m_settings.SyncConfig(m_config);
                break;
            case kGlobalCmdSmartHide:
                m_config.smartHide = !m_config.smartHide;
                SaveConfigSync(m_config);
                CheckOcclusion();
                m_settings.SyncConfig(m_config);
                Wake();
                break;
            case kGlobalCmdDockHideOnMaximized: {
                DockConfig next = m_config;
                next.dockHideOnMaximized = !m_config.dockHideOnMaximized;
                if (next.dockHideOnMaximized) next.hideOnMaximized = false;
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                break;
            }
            case kGlobalCmdHideOnMaximized: {
                DockConfig next = m_config;
                next.hideOnMaximized = !m_config.hideOnMaximized;
                if (next.hideOnMaximized) next.dockHideOnMaximized = false;
                ApplyLiveConfig(next, true);
                m_settings.SyncConfig(m_config);
                break;
            }
            case kGlobalCmdShowUnpinned:
                m_config.showRunningUnpinned = !m_config.showRunningUnpinned;
                SaveConfigSync(m_config);
                SyncRunningApps();
                m_settings.SyncConfig(m_config);
                Wake();
                break;
            case kGlobalCmdReload: {
                const auto cfg = DockConfig::LoadOrCreateDefault();
                if (cfg.runtimeConfigUnavailable) {
                    MessageBoxW(m_renderHwnd, L"暂时无法读取配置，已保留当前设置。请检查文件占用和访问权限后重试。",
                                L"重新加载配置", MB_OK | MB_ICONWARNING);
                } else {
                    ReloadConfig(cfg);
                }
                break;
            }
            case kGlobalCmdExit:
                m_updateChecker.BeginShutdown();
                m_shellCallbacksReady = false;
                m_closingDisplays = true;
                RetireSecondInstanceWake();
                m_islandProcess.Stop();
                m_iphoneMirror.StopEngine();
                m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0);
                m_hotkeys.DisableAll();
                m_stageManager.RestoreAllManagedWindows();
                m_taskbar.RestoreAll();
                PostQuitMessage(0);
                break;
        }
    });
}

void DockWindow::ToggleControlCenter() {
    ToggleControlPanel(ControlPanelMode::Main, -1, -1);
}

void DockWindow::ToggleControlPanel(ControlPanelMode mode, int anchorScreenX, int anchorScreenY) {
    m_notificationCenter.Hide();
    m_trayPopup.Hide();
    m_spotlight.Hide();
    m_quickSearch.Hide();
    ControlCenterWindow::State st;
    st.stageManagerEnabled = m_config.stageManagerEnabled;
    st.smartHideEnabled = m_config.smartHide;
    st.nativeTaskbarHidden = m_taskbar.IsSystemTaskbarHidden();
    st.darkMode = m_theme.dark;
    st.desktopBoxesEnabled = m_config.desktopBoxesEnabled;
    st.desktopWidgetsEnabled = m_config.desktopWidgetsEnabled;
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_controlCenter.ToggleMode(mode, actMon, actDpi, m_theme, st, anchorScreenX, anchorScreenY,
                               m_menuBar.Position());
}

void DockWindow::ToggleNotificationCenter() {
    m_controlCenter.Hide();
    m_trayPopup.Hide();
    m_spotlight.Hide();
    m_quickSearch.Hide();
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_notificationCenter.Toggle(m_config.quickNote, actMon, actDpi, m_theme);
}

void DockWindow::ToggleLaunchpad() {
    m_missionControl.Hide();
    m_trayPopup.Hide();
    m_spotlight.Hide();
    m_quickSearch.Hide();
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_launchpad.Toggle(m_config, actMon, actDpi, m_theme);
}

void DockWindow::ToggleIPhoneMirror() {
    m_trayPopup.Hide();
    m_spotlight.Hide();
    m_quickSearch.Hide();
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_iphoneMirror.Toggle(m_config, actMon, actDpi, m_theme);
}

void DockWindow::ToggleSpotlight() {
    m_launchpad.Hide();
    m_controlCenter.Hide();
    m_notificationCenter.Hide();
    m_trayPopup.Hide();
    m_quickSearch.Hide();
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_spotlight.Toggle(m_config.pinned, actMon, actDpi, m_theme, m_config.useMacSystemIcons,
                       m_config.launchpadCustomApps);
}

void DockWindow::ToggleQuickSearch(std::optional<file_search_logic::QuickSearchMode> forceMode) {
    if (m_quickSearch.IsVisible()) {
        m_quickSearch.Hide();
        return;
    }
    HWND fg = GetForegroundWindow();
    file_search_logic::QuickSearchMode mode = file_search_logic::QuickSearchMode::Files;
    std::wstring reasonLabel = L"全盘文件";
    if (forceMode.has_value()) {
        mode = *forceMode;
        reasonLabel = (mode == file_search_logic::QuickSearchMode::Clipboard) ? L"剪贴板历史" : L"全盘文件";
    } else {
        const DetectedContextResult detected = m_doubleCtrl.DetectForegroundContext(fg);
        mode = detected.mode;
        reasonLabel = detected.reasonLabel;
    }

    m_launchpad.Hide();
    m_spotlight.Hide();
    m_controlCenter.Hide();
    m_notificationCenter.Hide();
    m_trayPopup.Hide();

    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_quickSearch.ShowOrToggle(mode, fg, reasonLabel, actMon, actDpi, m_theme);
}

void DockWindow::ToggleMissionControl() {
    m_launchpad.Hide();
    m_spotlight.Hide();
    m_quickSearch.Hide();
    m_windowTracker.Refresh();
    float actDpi = m_dpiScale;
    HMONITOR actMon = ResolveActiveCursorMonitor(actDpi);
    m_missionControl.Toggle(m_windowTracker.Apps(), actMon, actDpi, m_theme);
}

void DockWindow::ToggleStageManager() {
    m_config.stageManagerEnabled = !m_config.stageManagerEnabled;
    SaveConfigSync(m_config);
    m_windowTracker.Refresh();
    ApplySuiteModules();
    SyncRunningApps();
    m_settings.SyncConfig(m_config);
    Wake();
}

void DockWindow::ToggleDesktopBoxes() {
    m_config.desktopBoxesEnabled = !m_config.desktopBoxesEnabled;
    SaveConfigSync(m_config);
    ApplySuiteModules(kSuiteBoxes);
    m_settings.SyncConfig(m_config);
}

void DockWindow::ToggleDesktopIcons() {
    const bool nextVisible = SystemControl::ToggleDesktopIcons();
    m_config.hideDesktopIcons = !nextVisible;
    m_desktopIconHideRetries = m_config.hideDesktopIcons ? 4 : 0;
    SaveConfigSync(m_config);
}

void DockWindow::ToggleTrayPopupAt(int anchorScreenX, int anchorScreenY, bool dropFromTop,
                                   DockTrayPopupWindow::AnchorSource anchorSource, int sideMode) {
    m_controlCenter.Hide();
    m_notificationCenter.Hide();
    m_spotlight.Hide();
    float actDpi = m_dpiScale;
    if (HMONITOR anchorMon = MonitorFromPoint(POINT{anchorScreenX, anchorScreenY}, MONITOR_DEFAULTTONEAREST)) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(GetDpiForMonitor(anchorMon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
            actDpi = static_cast<float>(dx) / 96.0f;
        }
    }
    m_trayPopup.Toggle(anchorScreenX, anchorScreenY, dropFromTop, m_theme, actDpi, anchorSource, sideMode);
}

void DockWindow::ShowItemContextMenuForEntry(ItemEntry& item, int primaryIndexOrNeg, int anchorScreenX,
                                             int anchorScreenY, HMONITOR clickMonitor) {
    if (primaryIndexOrNeg >= 0 && static_cast<size_t>(primaryIndexOrNeg) < m_items.size()) {
        ShowItemContextMenu(static_cast<size_t>(primaryIndexOrNeg), anchorScreenX, anchorScreenY);
        return;
    }
    const auto requested = item.activationId;
    DismissPreview(false);
    m_tooltip.HideImmediately();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_stackPopup.Hide();
    const auto* current = ResolveItemBySlotToken(primaryIndexOrNeg);
    if (!current || !activation_click::Matches(requested, current->activationId)) return;

    std::vector<ContextMenuItem> menu;
    if (item.kind == DockSlotKind::Minimized) {
        const HWND minH = item.minimizedHwnd;
        if (item.windows.empty() || item.windows.front().hwnd != minH ||
            !item.windows.front().IsCurrent()) return;
        const auto selected = item.windows.front();
        menu.push_back({1, L"还原窗口", true, false, false, false});
        menu.push_back({2, L"最大化窗口", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({3, L"关闭窗口", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, minH, selected, clickMonitor](int id) {
                               if (!selected.IsCurrent()) {
                                   if (id == 3) Launcher::ReportExitUnverified();
                                   return;
                               }
                               if (id == 1) RestoreOrActivateWindow(minH, 0, 0, clickMonitor);
                               else if (id == 2) Launcher::ActivateWindow(minH, clickMonitor, true);
                               else if (id == 3) Launcher::CloseWindowGracefully(minH);
                               if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
                           },
                           ContextMenuSource::Dock);
        return;
    }
    const std::wstring target = item.config.target;
    const std::wstring args = item.config.args;
    const std::wstring name = item.config.name;
    const std::vector<TrackedWindow> wins = DockActivationWindows(item.identity, item.kind, item.config.args, item.windows);
    const auto identity = item.identity;
    const auto kind = item.kind;
    menu.push_back({1, L"打开 / 切换到窗口", !wins.empty() || !target.empty(), false, false, false});
    menu.push_back({2, L"新开一个实例", !target.empty(), false, false, false});
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({3, L"退出此应用", !wins.empty(), false, true, false});
    m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                       [this, target, args, name, wins, clickMonitor, identity, kind](int id) {
                           if ((id == 1 || id == 3) &&
                               std::any_of(wins.begin(), wins.end(), [](const auto& w) { return !w.IsCurrent(); })) {
                               if (id == 3) Launcher::ReportExitUnverified();
                               return;
                           }
                           if (id == 1) {
                               if (const auto* selected = DockRestoreWindow(identity, kind, wins, 0)) {
                                   if (selected->IsCurrent()) RestoreOrActivateWindow(selected->hwnd, 0, 0, clickMonitor);
                               } else if (!target.empty()) {
                                   Launcher::Launch(target, args, clickMonitor, name);
                               }
                           } else if (id == 2 && !target.empty()) {
                               Launcher::Launch(target, args, clickMonitor, name);
                           } else if (id == 3) {
                               CloseSelectedWindows(wins);
                               if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 180, nullptr);
                           }
                       },
                       ContextMenuSource::Dock);
}

void DockWindow::HandleSlotLeftClick(size_t hit, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor) {
    if (hit >= m_items.size()) return;
    HandleItemEntryLeftClick(*m_items[hit], anchorCenterX, anchorEdgeY, clickMonitor);
}

void DockWindow::HandleItemEntryLeftClick(ItemEntry& item, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor) {
    const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool hadAttention = item.needsAttention;
    const HWND attnHwnd = item.lastAttentionHwnd;
    const std::wstring attnSession = item.lastAttentionSession;
    const uint64_t activationId = item.activationId;
    const auto epoch = m_inputEpoch;
    const auto stillSelected = [this, activationId, epoch, selected = &item]() {
        if (epoch != m_inputEpoch || !activationId) return false;
        for (const auto* list : {&m_items, &m_offPrimaryItems}) {
            for (const auto& current : *list)
                if (current && current.get() == selected && current->activationId == activationId) return true;
        }
        return false;
    };
    ClearAttentionForItem(item);
    if (!stillSelected()) return;

    float clickDpi = m_dpiScale;
    if (clickMonitor && clickMonitor != m_monitor) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(GetDpiForMonitor(clickMonitor, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
            clickDpi = static_cast<float>(dx) / 96.0f;
        }
    }
    const HMONITOR launchMon = (clickMonitor && clickMonitor != m_monitor) ? clickMonitor : nullptr;
    const DockOrientation dockOri = DockLayout::ParseOrientation(m_config.dockPosition);
    const bool isTopDock = (dockOri == DockOrientation::Top);
    const int sideMode = (dockOri == DockOrientation::Top) ? 1
                       : (dockOri == DockOrientation::Left) ? 2
                       : (dockOri == DockOrientation::Right) ? 3 : 0;
    const int genieCenterY =
        (dockOri == DockOrientation::Left || dockOri == DockOrientation::Right)
            ? anchorEdgeY
            : (anchorEdgeY + static_cast<int>(std::lround((isTopDock ? -0.5f : 0.5f) * m_config.iconSize * clickDpi)));

    if (item.kind == DockSlotKind::Launchpad) {
        ToggleLaunchpad();
    } else if (item.kind == DockSlotKind::IPhoneMirror) {
        ToggleIPhoneMirror();
        BounceIfStillCurrent(activationId, 1);
    } else if (item.kind == DockSlotKind::Music) {
        OpenAssociatedMusicPlayer();
        BounceIfStillCurrent(activationId, 2);
    } else if (item.kind == DockSlotKind::Tray) {
        m_trayPopup.Toggle(anchorCenterX, anchorEdgeY, isTopDock, m_theme, clickDpi,
                           DockTrayPopupWindow::AnchorSource::Dock, sideMode);
    } else if (item.kind == DockSlotKind::Power) {
        ShowPowerMenu(anchorCenterX, anchorEdgeY);
    } else if (item.kind == DockSlotKind::Clock) {
        m_calendarPopup.Toggle(anchorCenterX, anchorEdgeY, isTopDock, m_theme, clickDpi, sideMode);
    } else if (item.kind == DockSlotKind::Trash) {
        Launcher::Launch(L"shell:RecycleBinFolder", L"", launchMon);
    } else if (item.kind == DockSlotKind::Stack ||
               (item.kind == DockSlotKind::Pinned && item.windows.empty() &&
                IsExistingDirectoryPath(item.config.target))) {
        const auto config = item.config;
        if (shiftHeld) {
            Launcher::Launch(config.target, L"", launchMon);
        } else {
            m_stackPopup.Show(Str::ExpandEnv(config.target), config.name, anchorCenterX, anchorEdgeY,
                              m_theme, clickDpi, sideMode);
        }
    } else if (item.kind == DockSlotKind::Minimized) {
        const HWND minH = item.minimizedHwnd;
        if (item.windows.empty() || item.windows.front().hwnd != minH || !item.windows.front().IsCurrent()) {
            if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 45, nullptr);
            return;
        }
        const std::wstring minAppKey = item.identity.canonicalKey;
        RestoreOrActivateWindow(minH, anchorCenterX, genieCenterY, clickMonitor, minAppKey);
        if (m_renderHwnd) {
            SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
        }
    } else {
        // Item 19 修复：点击 Dock 中的「灵动岛」或「MacDock」图标时直接走进程内/轻量 IPC，
        // 绝不重新拉起子进程或回写旧 config.json 覆盖刘海形态与自动收缩设置！
        const MacSystemIconKind sysKind = MacAppIcons::Identify(item.config.target, item.config.name);
        if (sysKind == MacSystemIconKind::DynamicIslandApp) {
            if (HWND hIsl = island_ipc::FindManagedIslandWindow()) {
                PostMessageW(hIsl, WM_APP + 100, 0, 0);
            } else {
                m_config.dynamicIslandEnabled = true;
                EnqueueConfigSave(m_config);
                m_islandProcess.SyncState(true);
                ApplySuiteModules(kSuiteMenuBar);
                m_settings.SyncConfig(m_config);
            }
            BounceIfStillCurrent(activationId, 1);
            return;
        }
        if (item.identity.exeNameLower == L"macdock.exe") {
            m_settings.Show(m_config, m_theme, m_dpiScale);
            return;
        }

        // Item 5 核心修复：实时查询系统当前前台窗口（含 owned 对话框/子弹窗归属根窗），并过滤非最小化 DWMWA_CLOAKED 幽灵窗；
        // 若缓存 item.windows 尚未来得及刷新（例如刚点击打开还未移开鼠标就再次点击收起），执行零破坏的实时 WindowTracker 快检！
        HWND liveFgNow = GetForegroundWindow();
        HWND liveFgRootOwner = liveFgNow ? GetAncestor(liveFgNow, GA_ROOTOWNER) : nullptr;
        const auto liveForeground = Launcher::CurrentWindowKey(liveFgNow);
        const auto liveOwner = Launcher::CurrentWindowKey(liveFgRootOwner);

        auto isNonIconicCloaked = [](HWND h) -> bool {
            if (!h || IsIconic(h)) return false;
            DWORD clk = 0;
            return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &clk, sizeof(clk))) && clk != 0;
        };

        std::vector<dock_sync::AppWindowCandidate> candidates;
        std::vector<TrackedWindow> candidateWindows;
        const auto stillCurrent = [&](HWND hwnd) {
            return stillSelected() &&
                   std::any_of(candidateWindows.begin(), candidateWindows.end(), [hwnd](const TrackedWindow& w) {
                       return w.hwnd == hwnd && w.IsCurrent();
                   });
        };
        bool staleWindow = false;
        const bool filterByClickMon = m_config.dockPerMonitorApps && (clickMonitor != nullptr);
        auto collectCandidatesFrom = [&](const std::vector<TrackedWindow>& list) {
            for (const auto& w : list) {
                if (filterByClickMon && w.monitor && w.monitor != clickMonitor) continue;
                if (!MatchesDockActivationTarget(item.identity, item.kind, w)) continue;
                if (!IsDockPrimaryPanel(item.identity, item.kind, w)) continue;
                if (!w.IsCurrent()) {
                    staleWindow = true;
                    continue;
                }
                if (w.hwnd && IsWindow(w.hwnd) && IsWindowVisible(w.hwnd) && !isNonIconicCloaked(w.hwnd)) {
                    dock_sync::AppWindowCandidate cand;
                    cand.hwnd = reinterpret_cast<uintptr_t>(w.hwnd);
                    cand.title = w.title;
                    wchar_t cls[96]{};
                    GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
                    cand.className = cls;
                    cand.isMinimized = (IsIconic(w.hwnd) != FALSE);
                    cand.isForeground = !cand.isMinimized &&
                        activation_policy::OwnsFocus(w.host, liveForeground, liveOwner);
                    candidateWindows.push_back(w);
                    candidates.push_back(std::move(cand));
                }
            }
        };

        const auto& srcWins =
            (filterByClickMon && item.kind == DockSlotKind::Pinned && !item.allWindows.empty()) ? item.allWindows
                                                                                                : item.windows;
        const bool originalEntry = UsesOriginalDockEntry(item.identity, item.kind, item.config.args);
        if (!originalEntry) collectCandidatesFrom(srcWins);
        if (!originalEntry && candidates.empty()) {
            // Recheck a transient loss of proof once in this same click, but
            // never let a stale HWND turn into a sibling or a new process.
            std::vector<TrackedWindow> retryOriginal;
            if (staleWindow) retryOriginal = srcWins;
            m_windowTracker.Refresh();
            if (!stillSelected()) return;
            const auto currentFg = GetForegroundWindow();
            if ((liveFgNow || currentFg) &&
                !activation_policy::Same(liveForeground, Launcher::CurrentWindowKey(currentFg))) return;
            if (staleWindow) {
                collectCandidatesFrom(retryOriginal);
            } else {
                for (const auto& app : m_windowTracker.Apps()) {
                    if (AppResolver::MatchesActivationTarget(item.identity, app.exePath, app.aumid)) {
                        collectCandidatesFrom(app.windows);
                    }
                }
            }
            if (candidates.empty() && staleWindow) {
                if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 45, nullptr);
                return;
            }
        }

        // Keep shell and animation arguments independent of a vector that may
        // be rebuilt in a nested UI callback during launch or restoration.
        const auto launchConfig = item.config;
        const auto appKey = item.identity.canonicalKey;
        const bool isWeChatMainOnlyApp =
            (item.identity.canonicalKey == L"wechat" || item.identity.canonicalKey == L"qq" ||
             item.identity.canonicalKey == L"tim" || item.identity.canonicalKey == L"aliworkbench" ||
             item.identity.exeNameLower == L"weixin.exe" || item.identity.exeNameLower == L"wechat.exe" ||
             item.identity.exeNameLower == L"qq.exe" || item.identity.exeNameLower == L"tim.exe" ||
             item.identity.exeNameLower == L"aliworkbench.exe" || item.identity.exeNameLower == L"aliim.exe");
        const bool trayAlive = !originalEntry && (item.backgroundAlive || IsBackgroundTrayAliveForIdentity(item.identity));
        const uint64_t nowClickMs = GetTickCount64();
        // Debounce only this slot, not all installations sharing a family.
        const std::wstring wakeKey = std::to_wstring(activationId);
        if (m_itemLastWakeMs.size() > 64) {
            for (auto itPrune = m_itemLastWakeMs.begin(); itPrune != m_itemLastWakeMs.end();) {
                if (nowClickMs - itPrune->second > 60000) itPrune = m_itemLastWakeMs.erase(itPrune);
                else ++itPrune;
            }
        }
        const auto itWake = !wakeKey.empty() ? m_itemLastWakeMs.find(wakeKey) : m_itemLastWakeMs.end();
        // Item 5 核心修复：将防手抖保护期收敛至 280ms，且以稳定应用键索引替代裸指针杜绝 ABA 误吞点击！
        const bool allowFgMinimize =
            (itWake == m_itemLastWakeMs.end()) || (nowClickMs - itWake->second >= 280);

        uintptr_t effFgForDecision = reinterpret_cast<uintptr_t>(liveFgNow);
        for (const auto& c : candidates) {
            if (c.isForeground && !c.isMinimized) {
                effFgForDecision = c.hwnd;
                break;
            }
        }

        const dock_sync::AppClickDecision decision = dock_sync::SelectAppClickDecision(
            candidates, isWeChatMainOnlyApp, hadAttention, reinterpret_cast<uintptr_t>(attnHwnd), attnSession,
            effFgForDecision, trayAlive, allowFgMinimize);

        if (decision.action == dock_sync::AppClickAction::ActivateHwnd && decision.targetHwnd != 0) {
            HWND targetAct = reinterpret_cast<HWND>(decision.targetHwnd);
            if (!stillCurrent(targetAct)) return;
            const bool wasIconicBeforeWake = (IsIconic(targetAct) != FALSE);
            const bool wasAlreadyFg = (reinterpret_cast<uintptr_t>(targetAct) == effFgForDecision) && !wasIconicBeforeWake;
            if (!wasAlreadyFg) {
                if (wasIconicBeforeWake && !wakeKey.empty()) {
                    m_itemLastWakeMs[wakeKey] = nowClickMs;
                }
                RestoreOrActivateWindow(targetAct, anchorCenterX, genieCenterY, clickMonitor, appKey);
            }
            if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
        } else if (decision.action == dock_sync::AppClickAction::MinimizeHwnd && decision.targetHwnd != 0) {
            HWND targetMin = reinterpret_cast<HWND>(decision.targetHwnd);
            if (!stillCurrent(targetMin) || !Launcher::CanCollapseWindow(targetMin)) return;
            if (!wakeKey.empty()) m_itemLastWakeMs.erase(wakeKey);
            if (Launcher::IsElevatedWindow(targetMin)) {
                return;
            }
            if (Launcher::IsWindowFullscreenOnMonitor(targetMin)) {
                // Item 4：全屏应用点击自身 Dock 图标 -> 直接退出全屏并保留在桌面，不最小化！
                Launcher::ExitWindowFullscreen(targetMin);
                SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
                return;
            }
            const HMONITOR genieMon = clickMonitor ? clickMonitor : m_monitor;
            const bool bypassGenieMin = ShouldBypassGenieMinimize(targetMin, appKey);
            if (m_config.enableMinimizeAnim && !bypassGenieMin) {
                if (m_genie.MinimizeWindowWithGenie(targetMin, anchorCenterX, genieCenterY, genieMon)) {
                    Wake();
                } else if (stillSelected() && stillCurrent(targetMin) && Launcher::CanCollapseWindow(targetMin)) {
                    Launcher::MinimizeWindow(targetMin);
                }
            } else if (Launcher::MinimizeWindow(targetMin)) {
                if (!bypassGenieMin) {
                    for (size_t si = 0; si < m_items.size(); ++si) {
                        if (m_items[si] && m_items[si]->activationId == activationId) {
                            TriggerMinimizeTrailForSlot(si, targetMin);
                            break;
                        }
                    }
                } else if (m_config.enableBounce) {
                    BounceIfStillCurrent(activationId, 1);
                    Wake();
                }
            }
            if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 160, nullptr);
        } else if (stillSelected() &&
                   (decision.action == dock_sync::AppClickAction::WakeBackgroundTray || candidates.empty())) {
            // One intent, one resolver. It owns the original shortcut/args,
            // live-window checks, unique tray target and asynchronous receipt.
            // A false result must not dispatch again or activate a chat child.
            if (launchConfig.target.empty()) {
                Launcher::ReportTrayStatus(Launcher::kTrayChanged);
                return;
            }
            if (!Launcher::Launch(launchConfig.target, launchConfig.args, launchMon, launchConfig.name)) return;
            m_itemLastWakeMs[wakeKey] = nowClickMs;
            if (trayAlive) {
                BounceIfStillCurrent(activationId, 1);
                if (m_renderHwnd) SetTimer(m_renderHwnd, kTimerWindowSync, 180, nullptr);
            } else {
                const std::wstring targetLower = AppResolver::NormalizeLower(launchConfig.target);
                if (!targetLower.empty()) {
                    spotlight_catalog::RecordUse(m_config.launchpadUseCounts,
                                                 spotlight_catalog::PreferenceKey(targetLower,launchConfig.args));
                    EnqueueConfigSave(m_config);
                }
                BounceIfStillCurrent(activationId, 4);
            }
        }
    }
}

void DockWindow::ToggleTrayPopupAtSlot() {
    const int idx = FindTrayIndex();
    const bool isTop = (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
    int ax = m_monitorRightPx - static_cast<int>(180.0f * m_dpiScale);
    int ay = isTop ? (m_windowTopPx + static_cast<int>(68.0f * m_dpiScale))
                   : (m_monitorBottomPx - static_cast<int>(74.0f * m_dpiScale));
    if (idx >= 0 && static_cast<size_t>(idx) < m_layout.items.size()) {
        const auto& l = m_layout.items[idx];
        ax = m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale));
        ay = m_windowTopPx + static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale));
    }
    ToggleTrayPopupAt(ax, ay, isTop, DockTrayPopupWindow::AnchorSource::Dock);
}

bool DockWindow::IsTrayAppPinned(const std::wstring& pinKey) const {
    if (pinKey.empty()) return false;
    return std::find(m_config.pinnedTrayApps.begin(), m_config.pinnedTrayApps.end(), pinKey) !=
           m_config.pinnedTrayApps.end();
}

void DockWindow::TogglePinTrayApp(const std::wstring& pinKey) {
    if (pinKey.empty()) return;
    auto it = std::find(m_config.pinnedTrayApps.begin(), m_config.pinnedTrayApps.end(), pinKey);
    if (it != m_config.pinnedTrayApps.end()) {
        m_config.pinnedTrayApps.erase(it);
    } else {
        m_config.pinnedTrayApps.push_back(pinKey);
    }
    m_settings.SyncConfig(m_config);
    SaveConfigSync(m_config);
    m_menuBar.SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    }
}

void DockWindow::SetTrayCollapsed(bool collapsed) {
    if (m_config.menuBarTrayCollapsed == collapsed) return;
    m_config.menuBarTrayCollapsed = collapsed;
    m_settings.SyncConfig(m_config);
    SaveConfigSync(m_config);
    m_menuBar.SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    }
}

void DockWindow::ToggleNativeTaskbarTemporary() {
    const bool isHideMode = (ParseTaskbarMode(m_config.taskbarMode) == TaskbarMode::Hide);
    const auto action = workarea_logic::DecideTaskbarToggleAction(
        isHideMode, m_taskbar.IsSystemTaskbarHidden(), m_taskbar.IsSystemTaskbarTemporaryVisible());

    if (action == workarea_logic::TaskbarToggleAction::SwitchToHideMode) {
        // 用户当前处于保留/共存任务栏模式（keep/appbar）时点击「隐藏 Windows 原生任务栏」，
        // 直接将配置切换为 hide 并立即接管隐藏，彻底根治按钮显示「隐藏」但点击毫无反应的问题！
        m_config.taskbarMode = L"hide";
        SaveConfigSync(m_config);
        m_workAreaRepairRetries = 0;
        m_taskbar.SetSystemTaskbarTemporaryVisible(false);
        ApplyTaskbarMode();
        m_settings.SyncConfig(m_config);
    } else if (action == workarea_logic::TaskbarToggleAction::ShowTemporarily) {
        m_taskbar.SetSystemTaskbarTemporaryVisible(true);
    } else {
        m_workAreaRepairRetries = 0;
        m_taskbar.SetSystemTaskbarTemporaryVisible(false);
        ApplyTaskbarMode();
    }

    m_lastInputRectPx = {};
    SyncInputWindowBounds(m_layout);
    CheckOcclusion();
}

void DockWindow::RestoreSystemTaskbarPermanent() {
    m_config.taskbarMode = L"keep";
    SaveConfigSync(m_config);
    m_taskbar.RestoreSystemTaskbarPermanent();
    ApplyTaskbarMode();
    m_settings.SyncConfig(m_config);
}

void DockWindow::UpdateClipboardCaptureGate() {
    bool hasClipboardWidget = false;
    if (m_config.desktopWidgetsEnabled) {
        for (const auto& w : m_config.widgets) {
            if (w.enabled && w.type == L"clipboard") {
                hasClipboardWidget = true;
                break;
            }
        }
    }
    m_clipboardService.SetCaptureEnabled(m_config.enableDoubleCtrlSearch || hasClipboardWidget);
}

void DockWindow::RetireSecondInstanceWake() {
    m_secondInstanceWakePending=false;
#if !defined(MACDOCK_INTERNAL_VERIFY) && !defined(MACDOCK_TEST_SOURCE_ROOT)
    DWORD pid=0;
    if (m_inputHwnd && GetWindowThreadProcessId(m_inputHwnd,&pid)==GetCurrentThreadId() &&
        pid==GetCurrentProcessId()) instance_gate::Retire(m_inputHwnd);
#endif
}

void DockWindow::HandleSecondInstanceWake() {
    if (m_closingDisplays) return;
    if (!m_shellCallbacksReady) {
        // A shell call during initialization can pump this message before
        // Settings has an HWND. Coalesce repeated opens until it is ready.
        m_secondInstanceWakePending=true;
        return;
    }
    // 重复双击 MacDock.exe 时唤出 Dock 并直接打开偏好设置（零静默无反应）
    m_revealState.revealActive = true;
    m_revealState.revealPending = false;
    m_hideProgress.target = 0.0f;
    m_settings.Show(m_config, m_theme, m_dpiScale);
    Wake();
}

void DockWindow::ProcessPendingIslandPipeCommands() {
    std::vector<std::pair<std::wstring, bool>> boolCmds;
    std::vector<std::pair<std::wstring, std::wstring>> strCmds;
    {
        std::lock_guard<std::mutex> lk(m_islandPipeCmdMutex);
        boolCmds.swap(m_pendingIslandBoolCmds);
        strCmds.swap(m_pendingIslandStrCmds);
    }
    bool changed = false;
    for (const auto& [k, v] : boolCmds) {
        if (k == L"islandAutoLineMode" && m_config.islandAutoLineMode != v) {
            m_config.islandAutoLineMode = v;
            changed = true;
        } else if (k == L"islandAutoCollapse" && m_config.islandAutoCollapse != v) {
            m_config.islandAutoCollapse = v;
            changed = true;
        } else if (k == L"islandWeChatAlert" && m_config.islandWeChatAlert != v) {
            m_config.islandWeChatAlert = v;
            changed = true;
        } else if (k == L"dynamicIslandEnabled" && m_config.dynamicIslandEnabled != v) {
            m_config.dynamicIslandEnabled = v;
            changed = true;
        }
    }
    for (const auto& [k, v] : strCmds) {
        if (k == L"islandStyle" && (v == L"capsule" || v == L"notch") && m_config.islandStyle != v) {
            m_config.islandStyle = v;
            changed = true;
        } else if (k == L"wakeTrayApp" && !v.empty()) {
            namespace na = notification_activation;
            auto unavailable = [this]() { PostMessageW(m_renderHwnd, na::kFailed, 0, 0); };
            std::wstring appKey, hint;
            if (!IslandHubService::TakeIslandAction(v, appKey, hint)) {
                PostMessageW(m_renderHwnd, na::kFailed, 2, 0);
                continue;
            }
            if (appKey == L"macdock_bug") {
                m_settings.Show(m_config, m_theme, m_dpiScale, 9);
                continue;
            }
            auto source = na::Source(hint);
            // 旧岛进程也可能原样送回 AUMID。不得伪造托盘进程或把标识交给文件启动器。
            if (source.kind == na::Kind::Package || source.kind == na::Kind::Protocol) {
                na::OpenAsync(m_renderHwnd, std::move(source));
                continue;
            }
            const auto bgApps = TrayBridge::GetCachedBackgroundApps();
            const BackgroundTrayApp* match = nullptr;
            bool ambiguous = false;
            for (const auto& bg : bgApps) {
                const bool byPath = source.kind == na::Kind::Executable && na::Same(source.value, bg.exePath);
                const bool byKey = source.kind != na::Kind::Executable && na::IsMessenger(appKey) &&
                    na::Same(appKey, bg.pinKey.substr(0, bg.pinKey.find(L'#')));
                if (!byPath && !byKey) continue;
                if (match) { ambiguous = true; break; }
                match = &bg;
            }
            if (ambiguous) unavailable();
            else if (match) {
                if (!TrayBridge::ActivateOrLaunchBackgroundApp(*match)) unavailable();
            } else {
                na::OpenAsync(m_renderHwnd, std::move(source));
            }
        }
    }
    if (changed) {
        EnqueueConfigSave(m_config);
        ApplySuiteModules(kSuiteMenuBar);
        m_settings.SyncConfig(m_config);
    }
}

void DockWindow::HandleHotkeyAction(HotkeyAction action) {
    switch (action) {
        case HotkeyAction::Launchpad: ToggleLaunchpad(); break;
        case HotkeyAction::Spotlight: ToggleSpotlight(); break;
        case HotkeyAction::MissionControl: ToggleMissionControl(); break;
        case HotkeyAction::ToggleStageManager: ToggleStageManager(); break;
        case HotkeyAction::ControlCenter: ToggleControlCenter(); break;
        case HotkeyAction::NotificationCenter: ToggleNotificationCenter(); break;
        case HotkeyAction::ToggleTaskbar: ToggleNativeTaskbarTemporary(); break;
        case HotkeyAction::StageSwitchNext:
        case HotkeyAction::StageSwitchPrev: {
            if (HotkeyInputSuppressed()) break;
            const auto epoch = m_inputEpoch;
            m_windowTracker.Refresh();
            if (epoch == m_inputEpoch && !HotkeyInputSuppressed()) {
                m_stageSwitcher.Step(m_windowTracker.Apps(), action == HotkeyAction::StageSwitchPrev,
                                     m_monitor, m_dpiScale, m_theme);
            }
            break;
        }
        case HotkeyAction::StageSwitchCommit:
            m_stageSwitcher.Commit();
            break;
        case HotkeyAction::StageSwitchCancel:
            m_stageSwitcher.Cancel();
            break;
        case HotkeyAction::SnapLeft:
            SnapForegroundWindow(1);
            break;
        case HotkeyAction::SnapRight:
            SnapForegroundWindow(2);
            break;
        case HotkeyAction::SnapCenter:
            SnapForegroundWindow(0);
            break;
        case HotkeyAction::SnapMaximize:
            SnapForegroundWindow(3);
            break;
        case HotkeyAction::QuickSearch:
            ToggleQuickSearch();
            break;
    }
}

void DockWindow::SnapForegroundWindow(int tileMode) {
    if (InputSuppressed()) return;
    HWND fg = GetForegroundWindow();
    const auto initial = Launcher::CurrentWindowKey(fg);
    if (!initial) return;
    auto target = initial;
    const DWORD selfPid = GetCurrentProcessId();
    auto isValidSnapTarget = [selfPid](HWND h) -> bool {
        if (!h || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h)) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == selfPid || pid == 0) return false;
        wchar_t cls[96]{};
        GetClassNameW(h, cls, ARRAYSIZE(cls));
        if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            _wcsicmp(cls, L"MacDockStandaloneIslandWindow") == 0) {
            return false;
        }
        const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
        return (style & WS_CHILD) == 0;
    };

    if (!isValidSnapTarget(fg)) {
        // 若当前前台是灵动岛/MacDock自身或桌面，回退选取 Z 序最顶层的真实应用窗口
        m_windowTracker.Refresh();
        for (const auto& app : m_windowTracker.Apps()) {
            for (const auto& w : app.windows) {
                if (w.IsCurrent() && isValidSnapTarget(w.hwnd)) {
                    fg = w.hwnd;
                    target = w.host;
                    break;
                }
            }
            if (isValidSnapTarget(fg)) break;
        }
    }
    const auto current = [&] {
        return !InputSuppressed() &&
               activation_policy::Same(initial, Launcher::CurrentWindowKey(GetForegroundWindow())) &&
               activation_policy::Same(target, Launcher::CurrentWindowKey(fg));
    };
    if (!isValidSnapTarget(fg) || Launcher::IsElevatedWindow(fg) || !current()) return;
    m_stageManager.RegisterSnappedWindowExempt(fg);
    if (!current()) return;
    Launcher::TileWindow(fg, tileMode);
    SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
}

void DockWindow::HandleWinDigitShortcut(int digit1Based, bool shiftHeld) {
    if (digit1Based < 1 || digit1Based > 9) return;
    int appOrdinal = 0;
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (!m_items[i]) continue;
        const auto& entry = *m_items[i];
        if (entry.kind != DockSlotKind::Pinned && entry.kind != DockSlotKind::Recent) {
            continue;
        }
        ++appOrdinal;
        if (appOrdinal == digit1Based) {
            int anchorX = (m_monitorLeftPx + m_monitorRightPx) / 2;
            int anchorY = m_monitorBottomPx - static_cast<int>(70.0f * m_dpiScale);
            if (i < m_layout.items.size()) {
                const bool isTop = (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
                const auto& l = m_layout.items[i];
                anchorX = m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale));
                anchorY = m_windowTopPx + static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale));
            }
            if (shiftHeld) {
                const auto activationId = entry.activationId;
                const auto config = entry.config;
                Launcher::Launch(config.target, config.args, m_monitor);
                BounceIfStillCurrent(activationId, 2);
                Wake();
            } else {
                HandleSlotLeftClick(i, anchorX, anchorY, m_monitor);
            }
            return;
        }
    }
}

void DockWindow::SyncIslandConfigFromDisk() {
    // Item 3 & 19：从磁盘增量同步灵动岛子进程写入的形态与自动收缩字段，严禁回写磁盘！
    const DockConfig disk = DockConfig::LoadOrCreateDefault();
    if (disk.runtimeConfigUnavailable) {
        if (m_islandSyncBudget) --m_islandSyncBudget;
        return;
    }
    m_islandSyncBudget = 0;
    // Future user edits start from this observed island state. Already queued
    // host snapshots keep their old view and cannot roll this change back.
    m_config.runtimeIslandView = disk.runtimeIslandView;
    bool changed = false;
    if (m_config.islandStyle != disk.islandStyle) {
        m_config.islandStyle = disk.islandStyle;
        changed = true;
    }
    if (m_config.islandAutoLineMode != disk.islandAutoLineMode) {
        m_config.islandAutoLineMode = disk.islandAutoLineMode;
        changed = true;
    }
    if (m_config.islandAutoCollapse != disk.islandAutoCollapse) {
        m_config.islandAutoCollapse = disk.islandAutoCollapse;
        changed = true;
    }
    if (m_config.islandWeChatAlert != disk.islandWeChatAlert) {
        m_config.islandWeChatAlert = disk.islandWeChatAlert;
        changed = true;
    }
    if (m_config.dynamicIslandEnabled != disk.dynamicIslandEnabled) {
        m_config.dynamicIslandEnabled = disk.dynamicIslandEnabled;
        changed = true;
    }
    if (changed) {
        ApplySuiteModules(kSuiteMenuBar);
        m_settings.SyncConfig(m_config);
    }
}

bool DockWindow::Step(float dt) {
    if (m_closingDisplays || m_recoveringDevice) return false;
    if (m_shellMaintenancePending && m_shellCallbacksReady) {
        FlushExplorerChanges();
        if (!m_shellCallbacksReady) return false;
    }
    if (m_comp.DeviceLost()) {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_internalProbe) winrt::throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
#endif
        HandleDeviceLost();
        if (m_closingDisplays) return false;
    }

    bool externalAnimating = false;
    bool dockAnimating = false;

    // 0. 高帧率原生 VSync（120Hz~240Hz）统一驱动 Genie 神奇漏斗、3D 台前调度、通知横幅与液态玻璃启动台
    const bool genieNowAnimating = m_genie.Step();
    externalAnimating |= genieNowAnimating;
    const bool stageNowAnimating = m_stageManager.Step(dt);
    externalAnimating |= stageNowAnimating;
    const bool lpNowAnimating = m_launchpad.Step(dt);
    externalAnimating |= lpNowAnimating;
    // 统一延迟同步兜底：无论此前是 Genie、台前调度还是启动台延后了窗口同步，一旦三者全部结束立即补触发，绝不漏边沿！
    if (m_deferredWindowSyncWhileGenie && !m_genie.IsAnimating() && !m_stageManager.IsFlyAnimating() &&
        !m_launchpad.IsAnimating()) {
        m_deferredWindowSyncWhileGenie = false;
        SetTimer(m_renderHwnd, kTimerWindowSync, 15, nullptr);
    }
    externalAnimating |= m_notificationCenter.Step(dt);
    // 问题 3 核心修复：仅 Dock 自身归属的右键/托盘/预览/栈弹层才能锁定 Dock 展开，
    // 顶部菜单栏（用户/窗口/文件等）、启动台、桌面小组件等打开的 ContextMenu 与顶部托盘绝不误唤醒或锁定自动隐藏 Dock！
    const bool blockingDockPopupVisible =
        m_contextMenu.IsVisibleFor(ContextMenuSource::Dock) || m_trayPopup.IsDockAnchored() ||
        m_stackPopup.IsVisible() || m_calendarPopup.IsVisible();
    // A hover popup never cancels the hover that opened it, nor reveals unrelated displays.
    const dock_display::SharedPopups sharedPopups{
        m_preview.IsVisible() ? m_previewOwnerMon : nullptr,
        m_musicPopup.IsVisible() ? (m_musicOwnerMon ? m_musicOwnerMon : m_monitor) : nullptr};
    const bool anyDockPopupVisible = blockingDockPopupVisible || sharedPopups.OwnedBy(m_monitor);
    // Position/show can dispatch a nested display change or session exit.
    // Retain the called object and abandon this frame if its slot was retired.
    for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
        const auto sd = m_secondaryDocks[i];
        if (!sd) continue;
        sd->SetExternalPreviewVisible(sharedPopups.OwnedBy(sd->Monitor()));
        externalAnimating |= sd->Step(dt, blockingDockPopupVisible);
        if (i >= m_secondaryDocks.size() || m_secondaryDocks[i] != sd) return !m_closingDisplays;
    }

    // 问题 1 致命竞态修复：严禁在首帧用瞬时 GetAsyncKeyState 抢先清零 m_pressedIndex 吞掉队列中尚未派发的 WM_LBUTTONUP！
    // 仅在失去捕获且主键连续松开 >= 250ms（兜底异常跨窗丢捕获）或 Active 拖拽已失捕获时才自愈归位，并兼容左手鼠标 SM_SWAPBUTTON。
    const bool primaryDown = ReadPrimaryButton();
    const bool inputHasCapture = (m_inputHwnd && GetCapture() == m_inputHwnd);
    if ((m_dragPhase == DragPhase::Active || m_pressedIndex >= 0) && !primaryDown) {
        m_pressStaleSec += dt;
        const bool shouldRecover = (!inputHasCapture && m_pressStaleSec >= 0.25f) ||
                                   (m_dragPhase == DragPhase::Active && m_pressStaleSec >= 0.35f);
        if (shouldRecover) {
            if (m_dragPhase == DragPhase::Active || m_draggedItem) {
                CancelDrag();
            } else {
                m_dragPhase = DragPhase::None;
            }
            m_pressedIndex = -1;
            m_pressedId = 0;
            m_pressStaleSec = 0.0f;
            m_dockForceLayoutPass = true;
        }
    } else {
        m_pressStaleSec = 0.0f;
    }
    if (m_dragPhase != DragPhase::Active && m_dragLayer && m_dragLayer.Children().Count() > 0) {
        m_dragLayer.Children().RemoveAll();
    }

    if (m_extDropActive) {
        const bool anyMouseDown = ReadDockButton(VK_LBUTTON) ||
                                  ReadDockButton(VK_RBUTTON);
        if (!anyMouseDown) {
            m_extDropStaleSec += dt;
            if (m_extDropStaleSec >= 0.30f) {
                HandleExternalDragLeave();
            }
        } else {
            m_extDropStaleSec = 0.0f;
        }
    } else {
        m_extDropStaleSec = 0.0f;
    }

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const bool vertical = DockLayout::IsVertical(ori);

    // 1. 智能隐藏 / 触边唤出状态机（含 1.25s 初始滑出保底停留 + 28 DIP 实时光标舒适保护区 + 0.90s 离开缓冲）
    const dock_hide_logic::DockScreenMetrics dockSm{
        ori, m_dpiScale, m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
        m_windowLeftPx, m_windowTopPx};
    const bool blockHover = InputSuppressed() || m_taskbar.IsSystemTaskbarTemporaryVisible();
    const bool popupOrDragLock = !m_gameModeActive &&
        ((m_dragPhase == DragPhase::Active) || m_extDropActive || anyDockPopupVisible);
    if (blockHover) {
        m_pointerInside = false;
        m_revealState = {};
    }
    POINT liveCurPt{};
    const bool hasLiveCur = !blockHover && ReadDockCursor(liveCurPt);
    // A hidden future icon is not a continuation of an edge contact.
    // Cancel if the cursor moved inward before the configured dwell elapsed.
    if (m_revealState.revealPending && m_inputSurface.shape.collapsed &&
        (!hasLiveCur || !dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, dockSm))) {
        m_revealState.revealPending = false;
        m_revealState.revealHoldSec = 0.0f;
        m_pointerInside = false;
    }
    if (hasLiveCur && m_pointerInside && m_dragPhase != DragPhase::Active && !m_extDropActive) {
        const float liveDipX = static_cast<float>(liveCurPt.x - m_windowLeftPx) / m_dpiScale;
        const float liveDipY = static_cast<float>(liveCurPt.y - m_windowTopPx) / m_dpiScale;
        // Item 1 修复：收紧朝向桌面/应用工作区的内侧离场边距（底栏顶缘仅 4 DIP），
        // 且仅凭光标位于透明膨胀的 m_inputHwnd 内不再阻挡离场，确保鼠标移向 BS 底部「保存/取消」按钮时瞬间收紧热区！
        const bool inHoverZone =
            dock_hide_logic::OnDockMonitor(liveCurPt, dockSm) &&
            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
            liveDipX >= m_layout.interactiveLeft - ((ori == DockOrientation::Right) ? 4.0f : 10.0f) &&
            liveDipX <= m_layout.interactiveRight + ((ori == DockOrientation::Left) ? 4.0f : 10.0f) &&
            liveDipY >= m_layout.interactiveTop - ((ori == DockOrientation::Bottom) ? 4.0f : 10.0f) &&
            liveDipY <= m_layout.interactiveBottom + ((ori == DockOrientation::Top) ? 4.0f : 10.0f);
        const bool atWakeEdge =
            m_occludedHide && (m_revealState.revealPending || m_revealState.revealActive) &&
            dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, dockSm);
        if (!inHoverZone && !atWakeEdge) {
            m_pointerInside = false;
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (!inputHasCapture) {
                m_pressedIndex = -1;
                m_pressedId = 0;
            }
        } else {
            m_pointerDipX = liveDipX;
            m_pointerDipY = liveDipY;
        }
    }

    bool pointerInComfort = m_pointerInside;
    if (m_occludedHide && hasLiveCur &&
        (m_revealState.revealActive || (!m_inputSurface.shape.collapsed && m_hideProgress.value < 0.85f))) {
        if (dock_hide_logic::IsPointInDockComfortZone(liveCurPt, m_layout, dockSm) ||
            (m_revealState.revealActive && dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, dockSm))) {
            pointerInComfort = true;
            // 仅在光标真实落入 Dock 交互区（不再在 14..28 DIP 舒适外环里强置 m_pointerInside=true）时才同步坐标
            if (!m_pointerInside && m_dragPhase != DragPhase::Active) {
                const float cDipX = static_cast<float>(liveCurPt.x - m_windowLeftPx) / m_dpiScale;
                const float cDipY = static_cast<float>(liveCurPt.y - m_windowTopPx) / m_dpiScale;
                if (cDipX >= m_layout.interactiveLeft - 14.0f && cDipX <= m_layout.interactiveRight + 14.0f &&
                    cDipY >= m_layout.interactiveTop - 14.0f && cDipY <= m_layout.interactiveBottom + 14.0f) {
                    m_pointerDipX = cDipX;
                    m_pointerDipY = cDipY;
                    m_pointerInside = true;
                }
            }
        }
    }

    dockAnimating |= dock_hide_logic::StepDockRevealTimers(
        m_revealState, dt, m_occludedHide, std::max(0.0f, m_config.hideRevealDelayMs * 0.001f),
        pointerInComfort, popupOrDragLock, m_hideProgress.value);

    const bool keepVisible = !m_occludedHide || m_revealState.revealActive || popupOrDragLock;

    m_hideProgress.target = keepVisible ? 0.0f : 1.0f;
    const SpringParams hideParams = SpringParams::FromResponse(0.24f, 0.90f);
    dockAnimating |= m_hideProgress.Step(dt, hideParams, 0.002f);

    // 2. 鱼眼缩放与槽位物理（复用成员缓冲实现 0 堆分配）
    const size_t n = m_items.size();
    const float halfAxis = (vertical ? m_containerDipH : m_containerDipW) * 0.5f;

    m_stepKinds.resize(n);
    m_stepCustomWidths.assign(n, 0.0f);
    m_stepCenters.assign(n, 0.0f);
    for (size_t i = 0; i < n; ++i) {
        m_stepKinds[i] = m_items[i]->kind;
        if (!vertical && m_stepKinds[i] == DockSlotKind::Music) {
            m_stepCustomWidths[i] = CurrentMusicSlotWidthDip();
        } else if (!vertical && m_stepKinds[i] == DockSlotKind::Clock) {
            m_stepCustomWidths[i] = CurrentClockSlotWidthDip();
        }
        if (m_layout.items.size() == n) {
            m_stepCenters[i] = (vertical ? m_layout.items[i].centerY : m_layout.items[i].centerX) - halfAxis;
        }
    }
    if (m_layout.items.size() != n) {
        m_stepCenters = DockLayout::ComputeRestCenters(m_stepKinds, m_config, m_stepCustomWidths);
    }

    const bool dockVisibleForHover = m_hideProgress.value < 0.65f;
    const float topInnerPad = (ori == DockOrientation::Bottom) ? 4.0f : 10.0f;
    const float botInnerPad = (ori == DockOrientation::Top) ? 4.0f : 10.0f;
    const float leftInnerPad = (ori == DockOrientation::Right) ? 4.0f : 10.0f;
    const float rightInnerPad = (ori == DockOrientation::Left) ? 4.0f : 10.0f;
    const bool insideIcons =
        !m_sizeDrag && dockVisibleForHover && (m_dragPhase != DragPhase::Active) && !m_contextMenu.IsVisible() &&
        m_pointerInside && m_pointerDipY >= m_layout.interactiveTop - topInnerPad &&
        m_pointerDipY <= m_layout.interactiveBottom + botInnerPad &&
        m_pointerDipX >= m_layout.interactiveLeft - leftInnerPad &&
        m_pointerDipX <= m_layout.interactiveRight + rightInnerPad;

    const float pointerAxis = (vertical ? m_pointerDipY : m_pointerDipX) - halfAxis;
    auto targets =
        DockLayout::ComputeTargetScales(m_stepKinds, m_stepCenters, pointerAxis, insideIcons, m_config);

    if (m_extDropOverTrash) {
        const int trashIdx = FindTrashIndex();
        if (trashIdx >= 0 && static_cast<size_t>(trashIdx) < targets.size()) {
            targets[trashIdx] = std::max(targets[trashIdx], std::min(1.8f, m_config.magnification));
        }
    }
    // 拖入文件悬停在目标 App 图标上时放大高亮该图标，明确提示「松手即用该应用打开」
    if (m_extDropActive && m_extDropTargetAppIdx >= 0 &&
        static_cast<size_t>(m_extDropTargetAppIdx) < targets.size()) {
        targets[m_extDropTargetAppIdx] =
            std::max(targets[m_extDropTargetAppIdx], std::min(1.8f, std::max(1.35f, m_config.magnification)));
    }

    const SpringParams scaleParams =
        SpringParams::FromResponse(m_config.springResponse, m_config.springDamping);
    const SpringParams pressParams = SpringParams::FromResponse(0.10f, 1.0f);
    const SpringParams shiftParams = SpringParams::FromResponse(0.18f, 0.88f);
    const SpringParams fadeParams = SpringParams::FromResponse(0.16f, 0.95f);

    m_stepInputs.assign(n, DockSlotInput{});
    constexpr float kBouncePeriod = 0.62f;
    const bool pressMotion = !mac_hig::a11y::ReducedMotion();

    for (size_t i = 0; i < n; ++i) {
        auto& item = *m_items[i];
        if (item.kind == DockSlotKind::Separator) {
            m_stepInputs[i].kind = DockSlotKind::Separator;
            dockAnimating |= item.shiftX.Step(dt, shiftParams, 0.05f);
            m_stepInputs[i].shiftX = item.shiftX.value;
            continue;
        }

        item.scale.target = targets[i];
        dockAnimating |= item.scale.Step(dt, scaleParams, 0.0005f);

        item.pressDim.target =
            (m_dragPhase != DragPhase::Active && static_cast<int>(i) == m_pressedIndex) ? 0.68f : 1.0f;
        dockAnimating |= item.pressDim.Step(dt, pressParams, 0.002f);

        item.appearance.target = 1.0f;
        dockAnimating |= item.appearance.Step(dt, shiftParams, 0.001f);

        item.indicatorOpacity.target = item.running ? 1.0f : 0.0f;
        dockAnimating |= item.indicatorOpacity.Step(dt, fadeParams, 0.003f);

        item.badgeOpacity.target = item.needsAttention ? 1.0f : 0.0f;
        dockAnimating |= item.badgeOpacity.Step(dt, fadeParams, 0.003f);

        dockAnimating |= item.shiftX.Step(dt, shiftParams, 0.05f);

        BounceSample bounce{};
        if (item.bouncesRemaining > 0) {
            if (item.bounceElapsed < 0.0f) item.bounceElapsed = 0.0f;
            item.bounceElapsed += dt;
            if (item.bounceElapsed >= kBouncePeriod) {
                item.bounceElapsed -= kBouncePeriod;
                --item.bouncesRemaining;
            }
            if (item.bouncesRemaining > 0) {
                const float maxJump = std::max(18.0f, m_config.iconSize * 0.52f);
                bounce = DockLayout::SampleBounce(item.bounceElapsed, maxJump, kBouncePeriod);
                dockAnimating = true;
            } else {
                item.bounceElapsed = -1.0f;
                m_dockForceLayoutPass = true;
            }
        }

        m_stepInputs[i].kind = item.kind;
        m_stepInputs[i].scale = std::max(0.5f, item.scale.value);
        m_stepInputs[i].appearance = item.appearance.value;
        m_stepInputs[i].shiftX = item.shiftX.value;
        m_stepInputs[i].jumpOffset = bounce.jumpY;
        // Veyrell spring.js poses, using MacDock's existing press spring.
        const float press=pressMotion ? std::clamp((1.f-item.pressDim.value)/.32f,0.f,1.f) : 0.f;
        m_stepInputs[i].squashX = bounce.scaleX*(1.f-.044f*press);
        m_stepInputs[i].squashY = bounce.scaleY*(1.f-.072f*press);
        m_stepInputs[i].customWidth = m_stepCustomWidths[i];
    }

    const bool gapActive = (m_dragPhase == DragPhase::Active) ||
                           (m_extDropActive && !m_extDropOverTrash && m_extDropTargetAppIdx < 0);
    if (gapActive || m_insertGapWidth.value > 0.05f) {
        if (!gapActive) m_insertGapWidth.target = 0.0f;
        dockAnimating |= m_insertGapWidth.Step(dt, shiftParams, 0.05f);
    }
    if (m_dragPhase == DragPhase::Active) {
        dockAnimating |= m_dragOpacity.Step(dt, fadeParams, 0.004f);
        if (m_draggedItem) {
            dockAnimating |= m_draggedItem->scale.Step(dt, scaleParams, 0.0005f);
        }
    }

    const bool needDockLayout = dockAnimating || m_dockForceLayoutPass || insideIcons || m_wasInsideIcons ||
                                m_layoutStructureChanged || (m_dragPhase == DragPhase::Active) ||
                                m_extDropActive || (m_layout.items.size() != n);

    if (needDockLayout) {
        const int gapSlot = (m_insertGapWidth.value > 0.05f) ? m_insertGapSlot : -1;
        const float gapWidth = (gapSlot >= 0) ? m_insertGapWidth.value : 0.0f;

        m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config, gapSlot, gapWidth);
        bool shiftChanged = false;
        const bool allowJumpSpring = m_layoutStructureChanged;
        m_layoutStructureChanged = false;
        for (size_t i = 0; i < n && i < m_layout.items.size(); ++i) {
            auto& item = *m_items[i];
            const float newBase = m_layout.items[i].baseX;
            if (allowJumpSpring && item.hasPrevLayoutX) {
                const float jump = item.prevLayoutX - newBase;
                if (std::fabs(jump) > 14.0f) {
                    item.shiftX.value += jump;
                    m_stepInputs[i].shiftX = item.shiftX.value;
                    shiftChanged = true;
                    dockAnimating = true;
                }
            }
            item.prevLayoutX = newBase;
            item.hasPrevLayoutX = true;
        }

        if (shiftChanged) {
            m_layout = DockLayout::Compute(m_stepInputs, m_containerDipW, m_containerDipH, m_config, gapSlot, gapWidth);
        }

        ApplyLayout(m_layout);
        // Item 1 致命时序修复：必须先更新 m_dockForceLayoutPass 再同步输入窗边界，
        // 避免静态同步瞬间把 m_inputHwnd 永久卡死在膨胀态吞掉浏览器底部按钮点击！
        m_dockForceLayoutPass = dockAnimating;
        m_wasInsideIcons = insideIcons;
        SyncInputWindowBounds(m_layout);
    }

    bool animating = externalAnimating || dockAnimating;

    // 3. Tooltip、音乐悬停控制卡片与运行中应用实时缩略图预览
    int hoverIdx = -1;
    const bool dividerHover=insideIcons && !m_extDropActive && OnDivider(m_pointerDipX,m_pointerDipY);
    if (insideIcons && !m_extDropActive && !dividerHover) {
        hoverIdx = DockLayout::HitTest(m_layout, m_pointerDipX, m_pointerDipY);
    }
    UpdateWindowPreviewHover(hoverIdx, dt);
    UpdateMusicPopupHover(hoverIdx, dt);
    if (m_previewCandidateIdx != -1 || m_previewGraceSec > 0.0f ||
        m_musicHoverSec > 0.0f || m_musicGraceSec > 0.0f) animating = true;

    const bool isMusicHover = (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_items.size() &&
                               m_items[hoverIdx]->kind == DockSlotKind::Music);
    const bool isTopDock = (ori == DockOrientation::Top);
    if (m_extDropActive && m_extDropTargetAppIdx >= 0 &&
        static_cast<size_t>(m_extDropTargetAppIdx) < m_items.size() &&
        static_cast<size_t>(m_extDropTargetAppIdx) < m_layout.items.size()) {
        const auto& item = *m_items[static_cast<size_t>(m_extDropTargetAppIdx)];
        const auto& lay = m_layout.items[static_cast<size_t>(m_extDropTargetAppIdx)];
        const float anchorDipY = isTopDock ? (lay.y + lay.height) : lay.y;
        const std::wstring dropTip = L"用「" + item.config.name + L"」打开";
        m_tooltip.SetTarget(true, dropTip, lay.centerX, anchorDipY, m_containerDipW, 0.0f, isTopDock);
    } else if (dividerHover && m_config.enableTooltip && !vertical) {
        m_tooltip.SetTarget(true,L"拖动调整大小 · 双击还原",m_pointerDipX,
                            isTopDock ? m_layout.plateY+m_layout.plateHeight : m_layout.plateY,
                            m_containerDipW,m_config.tooltipDelayMs,isTopDock);
    } else if (m_config.enableTooltip && hoverIdx >= 0 && !m_preview.IsVisible() && !m_musicPopup.IsVisible() &&
               !isMusicHover && static_cast<size_t>(hoverIdx) < m_items.size() &&
               static_cast<size_t>(hoverIdx) < m_layout.items.size()) {
        const auto& item = *m_items[hoverIdx];
        const auto& lay = m_layout.items[hoverIdx];
        const float anchorDipY = isTopDock ? (lay.y + lay.height) : lay.y;
        m_tooltip.SetTarget(true, item.config.name, lay.centerX, anchorDipY, m_containerDipW,
                            m_config.tooltipDelayMs, isTopDock);
    } else {
        m_tooltip.SetTarget(false, L"", 0.0f, 0.0f, m_containerDipW, m_config.tooltipDelayMs, isTopDock);
    }

    animating |= m_tooltip.Step(dt);
    animating |= m_effects.Step(dt);
    // 悬停/缩放高刷动画刚收尾瞬间立刻补发延后的窗口同步，做到动画期 0 打断 + 静止后 25ms 即时同步！
    if (m_deferredWindowSyncWhileHover && !dockAnimating && !m_dockForceLayoutPass &&
        m_dragPhase != DragPhase::Active && !m_launchpad.IsAnimating()) {
        m_deferredWindowSyncWhileHover = false;
        m_windowSyncDeferStartMs = 0;
        SetTimer(m_renderHwnd, kTimerWindowSync, 25, nullptr);
    }
    if ((dockAnimating || genieNowAnimating) && dt >= 0.001f && dt <= 0.045f) {
        const float instFps = 1.0f / dt;
        m_measuredAnimFps = (m_measuredAnimFps <= 1.0f) ? instFps : (m_measuredAnimFps * 0.85f + instFps * 0.15f);
    }
    RefreshEdgePolling();
    return animating;
}

void DockWindow::ApplyLayout(const DockLayoutResult& layout) {
    const float hideDistPx =
        (m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 48.0f) * m_dpiScale;
    const auto stage = dock_display::StageMotion::For(
        layout.orientation, hideDistPx, m_hideProgress.value, m_gameModeActive);
    m_inputSurface.stage = stage;
    if (m_dockStage) {
        if (!m_stageVisCacheInit || stage.visible != m_lastStageVisible) {
            m_dockStage.IsVisible(stage.visible);
            m_lastStageVisible = stage.visible;
        }
        m_dockStage.Offset({stage.x, stage.y, 0.0f});
    }

    const bool minimalFloat = (m_config.dockTheme == L"minimal_float");
    const bool showReflLayer =
        m_config.enableIconReflections && (layout.orientation == DockOrientation::Bottom) && !minimalFloat;

    if (m_reflectionsLayer && (!m_stageVisCacheInit || showReflLayer != m_lastReflLayerVisible)) {
        m_reflectionsLayer.IsVisible(showReflLayer);
        m_lastReflLayerVisible = showReflLayer;
    }
    m_stageVisCacheInit = true;

    if (!minimalFloat || showReflLayer) {
        const float pxLeft = std::round(layout.plateX * m_dpiScale);
        const float pxTop = std::round(layout.plateY * m_dpiScale);
        const float pxRight = std::round((layout.plateX + layout.plateWidth) * m_dpiScale);
        const float pxBottom = std::round((layout.plateY + layout.plateHeight) * m_dpiScale);
        const float plateW = std::max(1.0f, pxRight - pxLeft);
        const float plateH = std::max(1.0f, pxBottom - pxTop);
        if (!minimalFloat) {
            m_plate.SetBounds(pxLeft, pxTop, plateW, plateH);
        }
        if (showReflLayer && m_reflectionClipGeo) {
            const float clipRad = std::min(std::round(m_config.cornerRadius * m_dpiScale), plateH * 0.48f);
            m_reflectionClipGeo.Offset({pxLeft, pxTop});
            m_reflectionClipGeo.Size({plateW, plateH});
            m_reflectionClipGeo.CornerRadius({clipRad, clipRad});
        }
    }

    const bool alignPixels =
        m_hideProgress.value == 0.0f && !m_extDropActive && m_dragPhase == DragPhase::None &&
        m_insertGapWidth.value <= 0.05f && std::all_of(m_items.begin(), m_items.end(), [](const auto& item) {
            return item && item->shiftX.IsSettled(0.0f) &&
                   (item->kind == DockSlotKind::Separator ||
                    (item->scale.value == 1.0f && item->scale.IsSettled(0.0f) &&
                     item->appearance.IsSettled(0.0f) && item->bouncesRemaining == 0));
        });
    m_inputSurface.aligned = alignPixels;
    const float indHalfWPx = 0.5f * m_effects.IndicatorWidthDip() * m_dpiScale;
    const float indHalfHPx = 0.5f * m_effects.IndicatorHeightDip() * m_dpiScale;
    const float badgeSzPx = m_effects.AttentionBadgeSizeDip() * m_dpiScale;
    const bool indHidden = m_effects.IsIndicatorHidden();
    const float baselineDip = layout.plateY + layout.plateHeight - m_config.paddingY;

    for (size_t i = 0; i < m_items.size() && i < layout.items.size(); ++i) {
        auto& item = *m_items[i];
        item.displayedIndex = static_cast<int>(i);
        const auto& l = layout.items[i];
        const auto icon = dock_display::PlaceSprite(item.visual, l.x * m_dpiScale, l.y * m_dpiScale,
                                                    l.width * m_dpiScale, l.height * m_dpiScale, alignPixels);

        if (item.kind == DockSlotKind::Separator) {
            const float opacity = std::min(1.0f, std::min(l.width, l.height) * m_dpiScale /
                                                      std::min(icon.w, icon.h));
            if (!item.visCacheInit || std::fabs(item.cachedVisualOpacity - opacity) > 0.001f) {
                item.visual.Opacity(opacity);
                item.cachedVisualOpacity = opacity;
                item.visCacheInit = true;
            }
        } else {
            const float targetOp = item.pressDim.value;
            if (!item.visCacheInit || std::fabs(item.cachedVisualOpacity - targetOp) > 0.001f) {
                item.visual.Opacity(targetOp);
                item.cachedVisualOpacity = targetOp;
            }

            const bool isWideMusicSlot =
                ((item.kind == DockSlotKind::Music && m_config.musicSkin != L"minimal_icon") ||
                 item.kind == DockSlotKind::Clock) &&
                !DockLayout::IsVertical(layout.orientation);

            // 1) 程序坞玻璃倒影（整层 m_reflectionsLayer 隐藏时直接 0 WinRT COM 调用跳过！）
            if (showReflLayer && item.reflectionVisual) {
                const bool showRefl = !isWideMusicSlot && (l.height > 4.0f);
                if (!item.visCacheInit || item.cachedReflVis != showRefl) {
                    item.reflectionVisual.IsVisible(showRefl);
                    item.cachedReflVis = showRefl;
                }
                if (showRefl) {
                    constexpr float kReflScaleY = 0.44f;
                    const float iconBottomPx = alignPixels ? icon.y + icon.h : (l.y + l.height) * m_dpiScale;
                    const float gapPx = 1.5f * m_dpiScale;
                    const float liftDip = std::max(0.0f, baselineDip - (l.y + l.height));
                    const float jumpFade = std::exp(-liftDip * 0.045f);
                    item.reflectionVisual.Size({icon.w, icon.h});
                    item.reflectionVisual.Scale({1.0f, -kReflScaleY, 1.0f});
                    item.reflectionVisual.Offset(
                        {icon.x, iconBottomPx + gapPx + icon.h * kReflScaleY, 0.0f});
                    item.reflectionVisual.Opacity(
                        mathx::Clamp(0.28f * item.pressDim.value * jumpFade, 0.0f, 0.45f));
                }
            }

            // 2) 底部运行状态小圆点（仅状态变化时写 IsVisible，省去每帧大量无谓 COM 同步）
            const bool showInd = !indHidden && !isWideMusicSlot && (item.indicatorOpacity.value > 0.01f);
            if (!item.visCacheInit || item.cachedIndVis != showInd) {
                item.indicatorVisual.IsVisible(showInd);
                item.cachedIndVis = showInd;
            }
            if (showInd) {
                item.indicatorVisual.Opacity(mathx::Clamp(item.indicatorOpacity.value, 0.0f, 1.0f));
                dock_display::PlaceSprite(item.indicatorVisual, l.indicatorX * m_dpiScale - indHalfWPx,
                                          l.indicatorY * m_dpiScale - indHalfHPx, indHalfWPx * 2.0f,
                                          indHalfHPx * 2.0f, alignPixels);
            }

            // 3) 右上角后台新消息 iOS 26 红点数字角标
            if (item.badgeVisual) {
                const bool showBadge = (item.badgeOpacity.value > 0.01f);
                if (!item.visCacheInit || item.cachedBadgeVis != showBadge) {
                    item.badgeVisual.IsVisible(showBadge);
                    item.cachedBadgeVis = showBadge;
                }
                if (showBadge) {
                    if (item.badgeSurfaceBrush && item.renderedBadgeCount > 0) {
                        const float magRatio =
                            mathx::Clamp(l.height / std::max(24.0f, m_config.iconSize), 0.78f, 1.42f);
                        const float bwPx = item.badgeWidthDip * magRatio * m_dpiScale;
                        const float bhPx = item.badgeHeightDip * magRatio * m_dpiScale;
                        item.badgeVisual.Opacity(mathx::Clamp(item.badgeOpacity.value, 0.0f, 1.0f));
                        const float rightEdgePx = (l.x + l.width) * m_dpiScale + bhPx * 0.16f;
                        const float topEdgePx = l.y * m_dpiScale - bhPx * 0.15f;
                        dock_display::PlaceSprite(item.badgeVisual, rightEdgePx - bwPx, topEdgePx,
                                                  bwPx, bhPx, alignPixels);
                    } else {
                        item.badgeVisual.Opacity(mathx::Clamp(item.badgeOpacity.value, 0.0f, 1.0f));
                        dock_display::PlaceSprite(item.badgeVisual,
                                                  (l.x + l.width) * m_dpiScale - badgeSzPx * 0.68f,
                                                  l.y * m_dpiScale - badgeSzPx * 0.22f,
                                                  badgeSzPx, badgeSzPx, alignPixels);
                    }
                }
            }
            item.visCacheInit = true;
        }
    }

    if (m_dragPhase == DragPhase::Active && m_draggedItem) {
        const bool vertical = DockLayout::IsVertical(layout.orientation);
        const bool isWideMusic = (m_draggedItem->kind == DockSlotKind::Music && !vertical);
        const bool isWideClock = (m_draggedItem->kind == DockSlotKind::Clock && !vertical);
        const float drawW = isWideMusic ? (CurrentMusicSlotWidthDip() * m_draggedItem->scale.value)
                                        : (isWideClock ? (CurrentClockSlotWidthDip() * m_draggedItem->scale.value)
                                                       : (m_config.iconSize * m_draggedItem->scale.value));
        const float drawH = m_config.iconSize * m_draggedItem->scale.value;
        m_dragDrawWidthDip = drawW;
        m_dragDrawHeightDip = drawH;
        m_dragDrawSizeDip = drawH;
        m_draggedItem->visual.Size({drawW * m_dpiScale, drawH * m_dpiScale});
        m_draggedItem->visual.Offset({(m_dragCurCenterDipX - drawW * 0.5f) * m_dpiScale,
                                      (m_dragCurCenterDipY - drawH * 0.5f) * m_dpiScale, 0.0f});
        m_draggedItem->visual.Opacity(mathx::Clamp(m_dragOpacity.value, 0.0f, 1.0f));
    }
    RefreshWinDigitTargets();
}

void DockWindow::SyncInputWindowBounds(const DockLayoutResult& layout) {
    if (!m_inputHwnd) return;
    const RECT render{m_windowLeftPx, m_windowTopPx, m_windowLeftPx + m_windowWidthPx, m_windowTopPx + m_windowHeightPx};
    const dock_hide_logic::DockScreenMetrics sm{layout.orientation, m_dpiScale, m_monitorLeftPx, m_monitorTopPx,
                                                m_monitorRightPx, m_monitorBottomPx, m_windowLeftPx, m_windowTopPx};
    auto next = dock_display::ShapeForStage(layout, sm, render, m_inputSurface.stage, m_inputSurface.aligned,
                                            m_pressedIndex >= 0 || m_pointerInside);
    const bool suppressed = !m_displayAvailable || m_gameModeActive || m_sessionLocked || m_systemSleeping ||
        (m_config.hideOnFullscreen && m_fullscreenActive && next.collapsed);
    const HWND overlay = !suppressed && m_screenshotPassThroughActive && m_screenshotOverlayHwnd &&
                         IsWindow(m_screenshotOverlayHwnd) ? m_screenshotOverlayHwnd : nullptr;
    const HWND tray = !suppressed && !overlay && m_taskbar.IsSystemTaskbarTemporaryVisible()
                          ? dock_display::TrayOnDockMonitor(m_monitor) : nullptr;
    const HWND after = overlay ? overlay : (tray ? tray : HWND_TOPMOST);
    RECT trayRect{};
    if (tray && GetWindowRect(tray, &trayRect) &&
        !workarea_logic::ClipDockInputRectAgainstNativeTaskbar(next.bounds, trayRect)) {
        next = {};
        next.bounds = dock_hide_logic::ComputeDockInputBoundsPx(layout, sm, true);
    }
    // Hide/through states reject button messages. Retire the press and
    // release capture first, or a late UP can stick or reach a future layout.
    if ((suppressed || next.collapsed || m_screenshotPassThroughActive) &&
        (m_pressedId || m_middlePressedId || m_rightPressedId || m_rightPressedBlank || GetCapture() == m_inputHwnd)) {
        const auto sequence = m_inputSurface.sequence;
        ResetInteractionAfterTransition(true);
        if (!m_inputHwnd || sequence != m_inputSurface.sequence) return;
    }
    if (suppressed) {
        ++m_inputSurface.sequence;
        m_inputSurface.shape = {};
        m_lastInputRectPx = {};
        if (IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
        return;
    }
    const bool through = m_screenshotPassThroughActive || next.collapsed;
    const bool wasUsable = !IsRectEmpty(&m_lastInputRectPx) || GetCapture() == m_inputHwnd;
    const auto epoch = m_inputEpoch;
    const auto current = [&] {
        return epoch == m_inputEpoch && m_displayAvailable && !m_gameModeActive && !m_sessionLocked && !m_systemSleeping;
    };
    if (!m_inputSurface.Seat(m_inputHwnd, m_renderHwnd, after, render, std::move(next), through,
                             m_lastInputRectPx, m_lastInputInsertAfter, current)) {
        if (wasUsable) ResetInteractionAfterTransition();
        // Do not leave a visible, unprotected icon or a stale transparent
        // blocker. The existing patrol retries only the affected pair.
        if (IsRectEmpty(&m_lastInputRectPx)) {
            if (IsWindowVisible(m_inputHwnd)) ShowWindow(m_inputHwnd, SW_HIDE);
            if (m_renderHwnd && IsWindowVisible(m_renderHwnd)) ShowWindow(m_renderHwnd, SW_HIDE);
        }
    }
}

void DockWindow::ApplyTheme(const Theme& theme) {
    m_theme = theme;
    const Theme effDockTheme =
        m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle, m_config.glassOpacity);
    m_plate.ApplyTheme(m_theme.WithGlassOpacity(m_config.glassOpacity));
    m_effects.ApplyTheme(effDockTheme);
    m_tooltip.ApplyTheme(m_theme);
    m_musicPopup.ApplyTheme(m_theme);
    m_settings.ApplyTheme(m_theme);
    m_menuBar.ApplyTheme(m_theme);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->ApplyTheme(m_theme);
    }
    RefreshSecondaryDockConfig();
    m_iphoneMirror.ApplyTheme(m_theme);
    m_stageManager.ApplyTheme(m_theme);
    {
        Theme widgetTheme = m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle,
                                                     std::max(m_config.glassOpacity, 0.22f));
        widgetTheme.transparency = m_config.dockGlassEnabled && m_theme.transparency;
        m_desktopWidgets.ApplyTheme(widgetTheme, m_config.widgetTransparent, m_config.widgetOpacity,
                                    m_config.dockTheme == L"lume_liquid");
    }
    if (m_config.desktopBoxesEnabled) {
        m_desktopBoxes.ApplyTheme(m_config, m_theme);
    }
    m_launchpad.SyncConfig(m_config, m_theme);
    m_dockForceLayoutPass = true;
    const int musicIdx = FindMusicIndex();
    if (musicIdx >= 0) {
        RenderMusicSlotSurface(*m_items[musicIdx], m_mediaSession.Snapshot());
        SyncSecondaryDockSlots();
    }
    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Separator && item->separatorBrush) {
            item->separatorBrush.Color(effDockTheme.separator.ToWinRT());
        }
    }
    Wake();
}

void DockWindow::RefreshAllTypography() {
    FontManager::SetUseAppleFont(m_gfx.DWriteFactory(), m_config.useAppleFont);
    m_musicTitleFmt = nullptr;
    m_musicLyricFmt = nullptr;
    m_lastMusicSig.clear();
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    ApplySuiteModules(kSuiteMenuBar | kSuiteStage | kSuiteWidgets | kSuiteBoxes);
    m_launchpad.SyncConfig(m_config, m_theme);
    m_settings.ApplyTheme(m_theme);
    const int musicIdx = FindMusicIndex();
    if (musicIdx >= 0) {
        RenderMusicSlotSurface(*m_items[musicIdx], m_mediaSession.Snapshot());
        SyncSecondaryDockSlots();
    }
    Wake();
}

void DockWindow::RefreshWinDigitTargets() {
    if (!m_config.enableWinDigitHotkeys) return;
    std::array<uint64_t, 9> ids{};
    size_t ordinal = 0;
    for (const auto& item : m_items) {
        if (!item || (item->kind != DockSlotKind::Pinned && item->kind != DockSlotKind::Recent)) continue;
        ids[ordinal++] = item->activationId;
        if (ordinal == ids.size()) break;
    }
    if (ids != m_winDigitTargetIds) {
        // Only the UI publishes its visible order. The hook carries the cancellation
        // generation, never a pointer into the changing item list.
        m_winDigitTargetIds = ids;
        m_hotkeys.CancelQueuedWinDigitRequests();
    }
}

void DockWindow::Wake() {
    if (m_onWake) m_onWake();
}

// A broadcast may arrive inside an Explorer, COM or display callback.
// Invalidate synchronously but never rebuild the window lists on that stack.
void DockWindow::QueueExplorerRebind() {
    ++m_explorerGeneration;
    m_shellRebindPending = true;
    m_shellMaintenancePending = true;
    if (!m_shellCallbacksReady) return;
    m_taskbar.InvalidateExplorerRegistration();
    m_menuBar.HandleTaskbarCreated();
    for (const auto& bar : m_secondaryMenuBars) if (bar) bar->HandleTaskbarCreated();
    Wake();
}

void DockWindow::FlushExplorerChanges() {
    if (!m_shellMaintenancePending || !m_shellCallbacksReady || m_flushingShell) return;
    m_shellMaintenancePending = false;
    const auto generation = m_explorerGeneration;
    const HWND owner = m_renderHwnd;
    const auto active = [&] {
        return owner && owner == m_renderHwnd && m_shellCallbacksReady &&
               generation == m_explorerGeneration && !m_sessionLocked && !m_systemSleeping &&
               m_displayAvailable && !m_changingDisplays && !m_updatingMonitor;
    };
    if (!active()) return;
    m_flushingShell = true;
    struct Guard { bool& flag; ~Guard() { flag = false; } } guard{m_flushingShell};
    if (m_shellRebindPending) {
        const auto shell = AppBarExplorer::Current();
        const auto current = [&] { return active() && shell.Ready(); };
        if (!current()) return;  // the existing low-rate poll will retry
        LOG(L"BootGuard: Explorer rebind at %llu ms", GetTickCount64());
        m_workAreaRepairRetries = 0;
        m_secondaryWorkAreaRepairRetries.clear();
        m_taskbar.ReapplyExplorerRegistration();
        if (!current()) return;
        RemoveTrayIcon();
        if (!current()) return;
        CreateTrayIcon();
        if (!current()) return;
        const bool hooked = RegisterShellHookWindow(owner) != FALSE;
        if (!current()) return;
        m_shellHookRegistered = hooked || m_shellHookRegistered;
        m_recycleBin.Unregister();
        m_recycleBin.Register(owner, kRecycleMessage, kRecycleReady);
        ApplySuiteModules(kSuiteMenuBar);
        if (!current()) return;
        ApplyTaskbarMode();
        if (!current()) return;
        if (m_config.hideDesktopIcons) {
            SystemControl::SetDesktopIconsVisible(false);
            if (!current()) return;
            m_desktopIconHideRetries = 12;
        }
        m_shellRebindPending = false;
    }

    if (m_gameModeActive || m_fullscreenActive) return;
    m_trayIcon.RetryUnavailable();
    m_taskbar.CheckAppBarHost();
    if (!active()) return;
    m_menuBar.RetryPendingAppBar();
    if (!active()) return;
    // A late APPBAR callback can reconfigure the monitor list. Hold this
    // snapshot only through the low-rate pass; Shutdown rejects stale work.
    const auto bars = m_secondaryMenuBars;
    for (const auto& bar : bars) {
        if (!active()) break;
        if (bar) bar->RetryPendingAppBar();
    }
}

void DockWindow::CreateTrayIcon() {
    wchar_t tip[128]{};
    swprintf_s(tip, L"MacDock v%s (爱运动的Cc) - 双击打开偏好设置", kMacDockVersionW);
    if (!m_trayIcon.Show(m_renderHwnd, kTrayId, kTrayMessage, m_hInst, IDI_APPICON, tip))
        LOG(L"Tray: notification request not submitted");
}

void DockWindow::RemoveTrayIcon() {
    if (!m_trayIcon.Hide()) LOG(L"Tray: cleanup request not submitted");
}

LRESULT CALLBACK DockWindow::RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleRenderMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK DockWindow::InputWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
#if !defined(MACDOCK_INTERNAL_VERIFY) && !defined(MACDOCK_TEST_SOURCE_ROOT)
    if (msg==WM_NCDESTROY) instance_gate::Retire(hwnd);
#endif
    DockWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleInputMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT DockWindow::HandleRenderMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == m_taskbar.TaskbarCreatedMessage() && msg != 0) {
        QueueExplorerRebind();
        return 0;
    }
    if (msg == HotkeyManager::StageSwitchMessage()) {
        if (CanDeliverQueuedHotkey(hwnd, static_cast<DWORD>(GetMessageTime())))
            m_hotkeys.HandleStageSwitchMessage(wParam, lParam);
        return 0;
    }
    if (msg == HotkeyManager::WinDigitSwitchMessage()) {
        if (hwnd != m_renderHwnd || !m_shellCallbacksReady || HotkeyInputSuppressed() ||
            !m_config.enableWinDigitHotkeys) return 0;
        // Revalidate even when delivery precedes the next layout pass.
        RefreshWinDigitTargets();
        int ordinal = 0;
        bool shift = false;
        if (m_hotkeys.DecodeWinDigitRequest(wParam, lParam, ordinal, shift) &&
            m_winDigitTargetIds[static_cast<size_t>(ordinal - 1)] != 0) {
            HandleWinDigitShortcut(ordinal, shift);
        }
        return 0;
    }
    if (msg == Launcher::kActivationReceipt) {
        if (!SetTimer(hwnd, kTimerActivationReceipt, 50, nullptr)) Launcher::PollActivationReceipt(true);
        return 0;
    }
    if (msg == Launcher::kLaunchFailed) {
        const DWORD code = static_cast<DWORD>(wParam);
        // 软性/瞬态回执（请求已送达应用、短暂焦点竞争或超时）仅记录日志，严禁在右上角频繁弹通知横幅打扰用户！
        if (code == Launcher::kTrayRequestUnconfirmed ||
            code == Launcher::kTrayMenuUnconfirmed ||
            code == Launcher::kActivationDenied ||
            code == Launcher::kTrayInputExpired) {
            return 0;
        }
        // 其余提示改用程序坞上方轻量浮层胶囊（自动淡出、不污染通知中心历史、不再在右上角反复弹大横幅）
        if (!m_fullscreenActive && !m_gameModeActive) {
            std::wstring tip;
            switch (code) {
                case ERROR_FILE_NOT_FOUND:
                case ERROR_PATH_NOT_FOUND:
                    tip = L"未找到原应用路径，请重新固定该图标";
                    break;
                case ERROR_FILE_INVALID:
                    tip = L"快捷方式已失效，请重新固定";
                    break;
                case ERROR_NO_ASSOCIATION:
                    tip = L"没有关联的打开方式";
                    break;
                case Launcher::kElevatedActivationDenied:
                case Launcher::kTrayAccessDenied:
                    tip = L"该应用权限较高，请直接点击其窗口或系统托盘操作";
                    break;
                case Launcher::kExitPrompt:
                    tip = L"请先在应用弹窗中选择保存或退出";
                    break;
                case Launcher::kExitResident:
                case Launcher::kExitPending:
                case Launcher::kExitNoWindow:
                case Launcher::kExitUnverified:
                    tip = L"该应用仍在运行，请在应用自身菜单中退出";
                    break;
                case Launcher::kFilesPartial:
                    tip = L"部分文件未能提交给应用，请核对";
                    break;
                case Launcher::kRecycleIncomplete:
                    tip = L"部分项目未移入回收站，请核对";
                    break;
                case Launcher::kTrayChanged:
                    tip = L"目标应用状态已变化，请重试";
                    break;
                case Launcher::kTrayActionDenied:
                    tip = L"暂无法直接唤醒该托盘应用，请从应用主程序打开";
                    break;
                default:
                    tip = L"未能打开目标应用或文件";
                    break;
            }
            m_floatingTip.ShowTip(tip, m_monitor, m_config.dockPosition,
                                  m_config.iconSize, m_config.bottomMargin, m_theme, m_config.useAppleFont);
        }
        return 0;
    }
    if (msg == notification_activation::kFailed) {
        if (!m_fullscreenActive && !m_gameModeActive) {
            m_floatingTip.ShowTip(notification_activation::FailureHint(wParam), m_monitor, m_config.dockPosition,
                                  m_config.iconSize, m_config.bottomMargin, m_theme, m_config.useAppleFont);
        }
        return 0;
    }
    if (msg == kMsgConfigSaveFailed) {
        const auto receipt = m_saveWarnings.Consume(static_cast<std::uintptr_t>(lParam));
        if (receipt.resolved) return 0;
        const ULONGLONG now = GetTickCount64();
        if (receipt.commit && !m_saveWarningThrottle.Accept(static_cast<DWORD>(wParam),now,*receipt.commit)) return 0;
        SystemNotificationItem notice;
        notice.appId = L"macdock";
        notice.appName = L"MacDock";
        notice.title = L"设置未能保存";
        notice.body = wParam == ERROR_REVISION_MISMATCH ?
            L"磁盘配置已变更或来自较新版本，未覆盖。请核对后重新加载再修改。" :
            wParam == ERROR_BUSY ? L"配置正在写入，本次更改未提交，请稍后重试。" :
            L"请检查配置文件是否被占用、目录写入权限和磁盘空间，然后重试。";
        const bool notMuted = m_notificationFeed.RecordConfigSaveReceipt(notice);
        if (notMuted && m_config.showNotificationBanners) {
            m_notificationCenter.ShowBanner(notice, m_monitor, m_dpiScale, m_theme);
        }
        return 0;
    }
    if (msg == kMsgSyncIslandConfigFromDisk) {
        m_islandSyncBudget = 4;
        SyncIslandConfigFromDisk();
        return 0;
    }
    if (msg == kMsgIslandPipeCommand) {
        ProcessPendingIslandPipeCommands();
        return 0;
    }
    if (m_secondInstanceWakeMsg != 0 && msg == m_secondInstanceWakeMsg) {
        HandleSecondInstanceWake();
        return 0;
    }
    if (msg == kMsgTriggerSplitScreen) {
        SnapForegroundWindow(static_cast<int>(wParam));
        return 0;
    }
    if (msg == kMsgForceQuitDone) {
        m_windowTracker.Refresh();
        SyncRunningApps();
        CheckOcclusion();
        m_menuBar.RefreshStatus();
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->RefreshStatus();
        }
        SetTimer(hwnd, kTimerWindowSync, 260, nullptr);
        Wake();
        return 0;
    }
    if (m_shellHookMsg != 0 && msg == m_shellHookMsg) {
        // 响应显式 HSHELL_FLASH (0x8006) 任务栏开始闪烁；
        // 注意：微信 4.x / NTQQ 主窗口标题平时不含 (N)，收到普通 HSHELL_REDRAW (6) 时绝不能盲目清空未读角标！
        // 仅当该窗口已处于前台，或此前确实观测到其窗口标题含 (N) 未读数且现已归零时，才清除提醒。
        if (wParam == 0x8006) {
            TriggerAttentionForHwndOrPid(reinterpret_cast<HWND>(lParam), 0, false, true);
        } else if (wParam == 6 && lParam != 0) {
            HWND targetHwnd = reinterpret_cast<HWND>(lParam);
            if (IsWindow(targetHwnd)) {
                if (targetHwnd == GetForegroundWindow()) {
                    ClearAttentionForHwndOrPid(targetHwnd, 0);
                } else {
                    DWORD tPid = 0;
                    GetWindowThreadProcessId(targetHwnd, &tPid);
                    const std::wstring tExeLow =
                        (tPid != 0) ? AppResolver::NormalizeLower(workarea_logic::QueryProcessExeNameSafe(tPid))
                                    : std::wstring{};
                    const bool isQqTarget = (tExeLow == L"qq.exe" || tExeLow == L"tim.exe");
                    wchar_t wTitle[256]{};
                    InternalGetWindowText(targetHwnd, wTitle, ARRAYSIZE(wTitle));
                    if (notif_layout::ExtractUnreadCountFromText(wTitle, !isQqTarget) == 0) {
                        bool hadTitleUnread = false;
                        for (const auto& ptr : m_items) {
                            if (!ptr || !ptr->needsAttention) continue;
                            if (tPid != 0 && std::find(ptr->pids.begin(), ptr->pids.end(), tPid) != ptr->pids.end()) {
                                const std::wstring itemKey =
                                    L"dock:" + (ptr->identity.canonicalKey.empty()
                                                    ? ptr->identity.exeNameLower
                                                    : ptr->identity.canonicalKey);
                                auto wIt = m_remoteReadWatches.find(itemKey);
                                if (wIt != m_remoteReadWatches.end() && wIt->second.sawWindowTitleUnread) {
                                    hadTitleUnread = true;
                                    break;
                                }
                            }
                        }
                        if (hadTitleUnread) {
                            ClearAttentionForHwndOrPid(targetHwnd, 0);
                        }
                    }
                }
            }
        }
        return 0;
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_HOTKEY: {
            const auto queuedAt = static_cast<DWORD>(GetMessageTime());
            if (!CanDeliverQueuedHotkey(hwnd, queuedAt)) return 0;
            if (m_hotkeys.IsCurrentRegistration(wParam, lParam) && m_settings.NotifyHotkeyCollision()) return 0;
            if (!CanDeliverQueuedHotkey(hwnd, queuedAt)) return 0;
            if (m_hotkeys.HandleHotkeyMessage(wParam, lParam)) return 0;
            break;
        }
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            RefreshDisplayTopology();
            return 0;
        case WM_SETTINGCHANGE:
            mac_hig::a11y::Refresh();
            m_genie.SetDurationSec(m_config.genieDurationSec);
            if (workarea_logic::IsThemeSettingChange(wParam, lParam)) {
                ApplyTheme(Theme::Detect());
            }
            return 0;
        case 0x02B1 /* WM_WTSSESSION_CHANGE */: {
            std::optional<HotkeyTransitionScope> shortcuts;
            if (wParam == 0x7 || wParam == 0x8 || wParam == 0x5) shortcuts.emplace(*this);
            // 锁屏 (0x7) / 解锁 (0x8) / 登录 (0x5) 时立即重置低级键盘钩子 Win 修饰键缓存，并同步三级节流锁屏冻结态！
            if (wParam == 0x7) {
                m_sessionLocked = true;
                PauseAudioPulseIfNeeded();
                perf_state::SetSessionLocked(true);
            } else if (wParam == 0x8 || wParam == 0x5) {
                m_sessionLocked = false;
                PauseAudioPulseIfNeeded();
                perf_state::SetSessionLocked(false);
            }
            if (wParam == 0x7 || wParam == 0x8 || wParam == 0x5) {
                ResetInteractionAfterTransition();
                m_hotkeys.ResetModifierStates();
                m_doubleCtrl.ResetState();
                if (wParam == 0x8 || wParam == 0x5) {
                    m_menuBar.RefreshStatus();
                    for (auto& sb : m_secondaryMenuBars) {
                        if (sb) sb->RefreshStatus();
                    }
                    m_windowTracker.Refresh();
                    SyncRunningApps();
                    m_effects.EnsureSurfacesHealthy(true);
                    for (auto& sd : m_secondaryDocks) {
                        if (sd) sd->EnsureIndicatorHealthy();
                    }
                    m_dockForceLayoutPass = true;
                    CheckOcclusion();
                    Wake();
                }
            }
            return 0;
        }
        case WM_POWERBROADCAST:
            if (wParam == PBT_POWERSETTINGCHANGE || wParam == PBT_APMPOWERSTATUSCHANGE) {
                perf_state::SetPowerSaverActive(SystemAudio::QueryPowerSaverEnabled());
                // 电源 / Windows 11 节能模式变更：热切换真高斯毛玻璃与清透半透明降级态，并同步刷新菜单栏、控制中心与桌面电池小组件！
                ApplyTheme(Theme::Detect());
                m_menuBar.RefreshStatus();
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->RefreshStatus();
                }
                if (m_controlCenter.IsVisible()) m_controlCenter.RefreshBatteryState();
                m_desktopWidgets.RefreshBatteryWidgets();
            } else if (wParam == PBT_APMSUSPEND) {
                const HotkeyTransitionScope shortcuts{*this};
                m_systemSleeping = true;
                PauseAudioPulseIfNeeded();
                ResetInteractionAfterTransition();
            } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND ||
                       wParam == PBT_APMRESUMECRITICAL) {
                const HotkeyTransitionScope shortcuts{*this};
                m_systemSleeping = false;
                PauseAudioPulseIfNeeded();
                ResetInteractionAfterTransition();
                // 系统休眠/睡眠唤醒后刷新多屏拓扑、任务栏工作区、网络与电池状态，并清空修饰键缓存
                m_hotkeys.ResetModifierStates();
                m_doubleCtrl.ResetState();
                UpdateMonitorMetrics(m_monitor);
                ApplySuiteModules(kSuiteMenuBar);
                ApplyTaskbarMode();
                m_menuBar.RefreshStatus(true);
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->RefreshStatus(true);
                }
                if (m_controlCenter.IsVisible()) m_controlCenter.RefreshBatteryState();
                m_desktopWidgets.RefreshBatteryWidgets();
                m_windowTracker.Refresh();
                SyncRunningApps();
                m_effects.EnsureSurfacesHealthy(true);
                for (auto& sd : m_secondaryDocks) {
                    if (sd) sd->EnsureIndicatorHealthy();
                }
                m_dockForceLayoutPass = true;
                CheckOcclusion();
                Wake();
            }
            return TRUE;
        case kRecycleMessage:
            m_recycleBin.HandleNotify(wParam, lParam);
            return 0;
        case kRecycleReady: {
            bool hasItems = false;
            if (m_recycleBin.ConsumeResult(wParam, hasItems)) {
                RefreshTrashIcon(hasItems);
            }
            return 0;
        }
        case kWindowEventMessage:
            if (wParam == 0) {
                m_windowTracker.ScheduleRefresh(lParam, kTimerWindowSync, 45);
                return 0;
            }
            if (wParam == 1 && lParam != 0) {
                HWND minHwnd = m_windowTracker.TakeWindowEvent(1, lParam);
                if (!minHwnd) return 0;
                if (m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive) {
                    TriggerMinimizeTrailForHwnd(minHwnd);
                }
            } else if (wParam == 3 && lParam != 0) {
                HWND fgNow = m_windowTracker.TakeWindowEvent(3, lParam);
                if (!fgNow) return 0;
                m_genie.UpdatePreSuppressedForegroundWindow(
                    fgNow, m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive);
                // 前台切换 350ms 后异步缓存该窗口实景快照，确保后续点击标题栏最小化按钮 100% 带有真实画面吸入沙漏！
                if (m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive) {
                    SetTimer(hwnd, kTimerSnapCache, 350, nullptr);
                }
            } else {
                return 0;
            }
            SetTimer(hwnd, kTimerWindowSync, 45, nullptr);
            return 0;
        case kToastInterceptedMessage:
            if (wParam == 2) { DispatchPendingNotifications(); return 0; }
            // 已拦截并隐藏右下角原生 Toast，立即安排拉取最新通知并交由灵动岛或右上角菜单栏弹出
            SetTimer(hwnd, kTimerToastFetch, 90, nullptr);
            return 0;
        case kAudioPulseReady:
            if (!m_audioPulseWatch || !m_audioPulseWatch->Take(wParam) || m_closingDisplays ||
                m_sessionLocked || m_systemSleeping || m_gameModeActive || m_fullscreenActive) return 0;
            // A sound is only a refresh hint. Never synthesize an unread badge
            // or infer a conversation from a PID or peak value.
            if (!SetTimer(hwnd, kTimerToastFetch, 90, nullptr)) m_notificationFeed.RequestRefresh();
            return 0;
        case kAttentionPopupMessage: {
            const HWND popup = reinterpret_cast<HWND>(lParam);
            const DWORD pid = static_cast<DWORD>(wParam);
            DWORD actual = 0;
            if (!GetWindowThreadProcessId(popup, &actual) || actual != pid) return 0;
            if (!m_notificationFeed.QueueWeChatPopup(popup, pid))
                TriggerAttentionForHwndOrPid(popup, pid, false);
            return 0;
        }
        case kWindowShakeAlertMessage:
            // 捕获到多开微信/QQ聊天窗口高频往返抖动，提取具体聊天窗口会话标题并同步推送至灵动岛与通知中心！
            TriggerAttentionForHwndOrPid(reinterpret_cast<HWND>(lParam), static_cast<DWORD>(wParam), true);
            return 0;
        case kIslandHubMessage: {
            const auto snap = m_islandHub.Snapshot();
            m_desktopWidgets.UpdateAiSnapshot(snap);
            m_settings.RefreshDynamicPanels();
            Wake();
            return 0;
        }
        case kBugServiceMessage: {
            m_settings.RefreshDynamicPanels();
            Wake();
            return 0;
        }
        case kBugNewPushMessage: {
            std::vector<BugReportEntry> pushes;
            {
                std::lock_guard<std::mutex> lk(m_bugPushMutex);
                pushes.swap(m_pendingBugPushes);
            }
            m_settings.RefreshDynamicPanels();
            if (!m_fullscreenActive && !m_gameModeActive) {
                for (const auto& bug : pushes) {
                    SystemNotificationItem pushNotif;
                    pushNotif.appId = L"macdock";
                    pushNotif.appName = L"MacDock 管理员反馈推送";
                    pushNotif.launchUri = L"macdock://bugs";
                    pushNotif.title =
                        L"🐛 收到新反馈 #" + std::to_wstring(bug.seq) + L" [" + bug.category + L"]";
                    pushNotif.body = bug.title +
                                     ((!bug.description.empty() && bug.description != bug.title)
                                          ? (L" — " + bug.description)
                                          : L"");
                    m_notificationFeed.RecordHistoryItem(pushNotif);
                    if (m_config.showNotificationBanners) {
                        m_notificationCenter.ShowBanner(pushNotif, m_monitor, m_dpiScale, m_theme);
                    }
                    IslandHubService::WriteIslandLiveEventJson(
                        L"bug", L"macdock_bug", L"问题反馈", L"", pushNotif.title, bug.title, 0);
                }
            }
            Wake();
            return 0;
        }
        case kBugMyReplyPushMessage: {
            std::vector<BugReportEntry> replies;
            {
                std::lock_guard<std::mutex> lk(m_bugPushMutex);
                replies.swap(m_pendingMyBugReplies);
            }
            m_settings.RefreshDynamicPanels();
            if (!m_fullscreenActive && !m_gameModeActive) {
                for (const auto& bug : replies) {
                    const std::wstring replyText =
                        bug.adminReply.empty() ? L"BUG已修复" : bug.adminReply;
                    SystemNotificationItem repNotif;
                    repNotif.appId = L"macdock";
                    repNotif.appName = L"MacDock 开发者回复";
                    repNotif.launchUri = L"macdock://bugs";
                    repNotif.title =
                        L"✅ 您反馈的 #" + std::to_wstring(bug.seq) + L"：" + replyText;
                    repNotif.body = bug.title;
                    if (!bug.fixedVersion.empty()) {
                        repNotif.body += L"（修复版本 v" + bug.fixedVersion + L"）";
                    }
                    m_notificationFeed.RecordHistoryItem(repNotif);
                    if (m_config.showNotificationBanners) {
                        m_notificationCenter.ShowBanner(repNotif, m_monitor, m_dpiScale, m_theme);
                    }
                    IslandHubService::WriteIslandLiveEventJson(
                        L"bug", L"macdock_bug_reply", L"开发者回复", L"", repNotif.title, repNotif.body, 0);
                }
            }
            Wake();
            return 0;
        }
        case kUpdateCheckMessage: {
            m_settings.RefreshDynamicPanels();
            if (wParam == 1) {
                const auto st = m_updateChecker.Status();
                if (st.hasUpdate && st.latestVersion != m_config.ignoredUpdateVersion) {
                    SystemNotificationItem updNotif;
                    updNotif.appId = L"macdock";
                    updNotif.appName = L"MacDock 官网更新推送";
                    updNotif.launchUri = L"macdock://updates";
                    updNotif.title = L"官方网站已发布新版本 MacDock v" + st.latestVersion;
                    updNotif.body = L"点击此通知即可直达「版本更新与日志」一键无缝下载升级。";
                    m_notificationFeed.RecordHistoryItem(updNotif);
                    if (m_config.showNotificationBanners) {
                        m_notificationCenter.ShowBanner(updNotif, m_monitor, m_dpiScale, m_theme);
                    }
                }
            } else if (wParam == 4) {
                // Shell receipt only. The installer may already have sent
                // WM_CLOSE, or its preflight may still fail. This notification
                // refreshes status above and is not a save/close trigger.
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == kTimerActivationReceipt) {
                if (!Launcher::PollActivationReceipt()) KillTimer(hwnd, kTimerActivationReceipt);
                return 0;
            }
            if (wParam == kTimerBootShellReady) {
                ++m_bootShellWaitTicks;
                const bool desktopReady = IsExplorerDesktopShellReady();
                const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
                const bool hasTray = tray && !IsHungAppWindow(tray);
                // LTSC can omit the desktop view. Never mark a *missing or hung*
                // taskbar ready merely because an interval expired.
                if (!hasTray && m_bootShellWaitTicks == 35) {
                    SetTimer(hwnd, kTimerBootShellReady, 1500, nullptr);
                    LOG(L"BootGuard: Explorer still unavailable; continue at low frequency.");
                }
                if (desktopReady || (hasTray && m_bootShellWaitTicks >= 35)) {
                    KillTimer(hwnd, kTimerBootShellReady);
                    m_bootShellReady = true;
                    LOG(L"BootGuard: shell accepted at %llu ms, ticks=%d, desktop=%d",
                        GetTickCount64(), m_bootShellWaitTicks, desktopReady ? 1 : 0);
                    HealExplorerDesktopSurface();
                    ApplySuiteModules(kSuiteStage | kSuiteWidgets | kSuiteBoxes | kSuiteWallpaper);
                    ApplyTaskbarMode();
                    if (m_config.hideDesktopIcons) {
                        if (!SystemControl::SetDesktopIconsVisible(false)) {
                            m_desktopIconHideRetries = 24;
                        } else {
                            m_desktopIconHideRetries = 6;
                        }
                    } else if (!SystemControl::AreDesktopIconsVisible()) {
                        // 自愈修复：若上次关机/异常超时曾遗留未配置隐藏但被误隐的 SysListView32，自动恢复可见与桌面右键
                        SystemControl::SetDesktopIconsVisible(true);
                    }
                    HealExplorerDesktopSurface();
                    m_windowTracker.Refresh();
                    SyncRunningApps();
                    CheckOcclusion();
                    Wake();
                }
            } else if (wParam == kTimerLpPrewarm) {
                KillTimer(hwnd, kTimerLpPrewarm);
                m_launchpad.PrewarmAsync(m_config, m_dpiScale);
            } else if (wParam == kTimerOnboarding) {
                KillTimer(hwnd, kTimerOnboarding);
                if (m_config.runtimeStartupOnboardingMode != 0 &&
                    m_config.onboardingSeenVersion != kMacDockVersionStr && !m_onboarding.IsVisible()) {
                    if ((m_fullscreenActive || m_gameModeActive) && m_onboardingDeferCount < 3) {
                        ++m_onboardingDeferCount;
                        SetTimer(hwnd, kTimerOnboarding, 5000, nullptr);
                    } else if (!m_fullscreenActive && !m_gameModeActive) {
                        m_onboarding.Show(m_config.runtimeStartupOnboardingMode, m_theme, m_monitor, m_dpiScale,
                                          m_config.useAppleFont);
                    }
                }
            } else if (wParam == kTimerSnapCache) {
                KillTimer(hwnd, kTimerSnapCache);
                if (perf_state::IsUiAnimating()) {
                    // 动画进行中严禁同步执行 50ms 级窗口快照抓取，顺延至动画静止后再拍，守护 144~240Hz 零掉帧！
                    SetTimer(hwnd, kTimerSnapCache, 380, nullptr);
                    return 0;
                }
                if (perf_state::ShouldSkipBackgroundTick()) {
                    return 0;
                }
                if (m_config.enableMinimizeAnim && !m_genie.IsAnimating() && !m_stageManager.IsFlyAnimating() &&
                    !m_launchpad.IsVisible() && !m_gameModeActive && !m_fullscreenActive) {
                    if (m_pointerInside) {
                        // Item 2 修复：鼠标正悬停 Dock 时不直接丢弃，延后 450ms 重试补拍，避免外部点最小化缺少缓存！
                        SetTimer(hwnd, kTimerSnapCache, 450, nullptr);
                    } else if (HWND fg = GetForegroundWindow()) {
                        DWORD fgPid = 0;
                        GetWindowThreadProcessId(fg, &fgPid);
                        if (fgPid != 0 && fgPid != GetCurrentProcessId() &&
                            !(ShouldBypassGenieMinimize(fg) && ShouldBypassGenieRestore(fg))) {
                            m_genie.CacheWindowSnapshot(fg);
                        }
                    }
                }
            } else if (wParam == kTimerRefitWorkArea) {
                KillTimer(hwnd, kTimerRefitWorkArea);
                if (!m_fullscreenActive && !m_gameModeActive) {
                    m_menuBar.EnsureWorkAreaReserved();
                    for (auto& sb : m_secondaryMenuBars) {
                        if (sb) sb->EnsureWorkAreaReserved();
                    }
                    if (m_monitor) {
                        MONITORINFO miRefit{sizeof(miRefit)};
                        if (GetMonitorInfoW(m_monitor, &miRefit) && m_menuBar.IsOccupyingWorkArea()) {
                            const UINT mbEdge = m_menuBar.Edge();
                            const int mbThick = m_menuBar.ThicknessPx();
                            const bool stillLost =
                                (mbEdge == ABE_TOP && miRefit.rcWork.top < miRefit.rcMonitor.top + mbThick - 1) ||
                                (mbEdge == ABE_LEFT && miRefit.rcWork.left < miRefit.rcMonitor.left + mbThick - 1) ||
                                (mbEdge == ABE_RIGHT && miRefit.rcWork.right > miRefit.rcMonitor.right - mbThick + 1);
                            if (stillLost) {
                                ApplyTaskbarMode();
                            }
                        }
                        TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
                    }
                }
                CheckOcclusion();
            } else if (wParam == kTimerWindowSync) {
                KillTimer(hwnd, kTimerWindowSync);
                if (m_genie.IsAnimating() || m_stageManager.IsFlyAnimating() || m_launchpad.IsAnimating()) {
                    // 清空动画期间自身触发最小化残留的事件队列，彻底防止延后同步完成后二次重播动画或打断台前调度/启动台开启动画！
                    m_windowTracker.TakeLastMinimizedHwnd();
                    m_deferredWindowSyncWhileGenie = true;
                    m_windowSyncDeferStartMs = 0;
                } else {
                    const ULONGLONG nowSyncMs = GetTickCount64();
                    const bool dockDragging = (m_dragPhase == DragPhase::Active);
                    const bool dockHovering = m_pointerInside || m_dockForceLayoutPass || dockDragging;
                    if (dockDragging) {
                        if (m_windowSyncDeferStartMs == 0) {
                            m_windowSyncDeferStartMs = nowSyncMs;
                        }
                        if ((nowSyncMs - m_windowSyncDeferStartMs) < 600ULL) {
                            // 仅在主动拖拽图标重排期间短暂延后窗口同步，不再因普通鼠标悬停鱼眼阻塞长达 3000ms（根治二次点击无法收起）！
                            m_deferredWindowSyncWhileHover = true;
                            SetTimer(hwnd, kTimerWindowSync, 160, nullptr);
                            return 0;
                        }
                    }
                    m_deferredWindowSyncWhileHover = false;
                    m_windowSyncDeferStartMs = 0;
                    m_windowTracker.Refresh();
                    SyncRunningApps();
                    CheckOcclusion();
                    if (!dockHovering) {
                        if (m_config.desktopWidgetsEnabled) m_desktopWidgets.EnsureAboveDesktopLayer();
                        if (m_config.desktopBoxesEnabled) m_desktopBoxes.EnsureAboveDesktopLayer();
                        if (m_config.menuBarEnabled) {
                            m_menuBar.RefreshAdaptiveColor();
                        }
                    }
                }
            } else if (wParam == kTimerToastFetch) {
                KillTimer(hwnd, kTimerToastFetch);
                m_notificationFeed.RequestRefresh();
                SetTimer(hwnd, kTimerToastDispatch, 180, nullptr);
            } else if (wParam == kTimerToastDispatch) {
                KillTimer(hwnd, kTimerToastDispatch);
                DispatchPendingNotifications();
            } else if (wParam == kTimerSnapHover) {
                if (InputSuppressed()) {
                    m_snapPopup.Hide();
                    return 0;
                }
                if (m_pointerInside || m_dockForceLayoutPass) {
                    return 0;
                }
                const bool snapSuspended = m_gameModeActive || m_fullscreenActive ||
                                           m_launchpad.IsVisible() || m_missionControl.IsVisible() ||
                                           m_contextMenu.IsVisible() || m_dragPhase == DragPhase::Active;
                // Item 17：严格尊重 m_config.enableSnapHotkeys 开关（默认 false，零后台误弹窗），不再硬编码传入 true！
                m_snapPopup.PollHover(m_config.enableSnapHotkeys, snapSuspended, m_dpiScale, m_theme);
            } else if (wParam == kTimerEdgeReveal) {
                RefreshEdgePolling();  // KillTimer does not drain a previously queued WM_TIMER.
                if (!m_edgePollArmed) return 0;
                for (auto& sd : m_secondaryDocks) {
                    if (sd && sd->NeedsEdgePoll()) sd->PollEdgeReveal();
                }
                WakeDockAtEdge(nullptr);
            } else if (wParam == kTimerOcclusion) {
                CollectTrashIcon();
                // Only after an IPC signal that raced another writer.
                if (m_islandSyncBudget) SyncIslandConfigFromDisk();
                // Coalesce nested DPI changes and retry transient detach failures.
                if (m_displayRefreshPending || !m_displayAvailable) {
                    RefreshDisplayTopology();
                    return 0;
                }
                if (m_sessionLocked || m_systemSleeping) return 0;
                if (m_wallpaperMgr.DrainCatalog()) m_settings.RefreshDynamicPanels();
                // 高刷流畅防线：启动台进场/翻页、神奇沙漏或台前调度飞入动画进行中跳过重型 EnumWindows/后台轮询，
                // 彻底消除 0.52s 漏斗中途被 220ms 巡检打断导致的掉帧卡顿！
                if ((m_launchpad.IsVisible() && m_launchpad.IsAnimating()) ||
                    m_genie.IsAnimating() || m_stageManager.IsFlyAnimating()) {
                    return 0;
                }
                // A nested display/settings update may have interrupted a box callback.
                // Rebuild once with the latest state, not a stale config snapshot.
                if (m_shellCallbacksReady && !m_changingDisplays && !m_updatingMonitor &&
                    m_desktopBoxes.NeedsConfiguration()) {
                    m_desktopBoxes.Configure(m_config.desktopBoxesEnabled, m_config, m_monitor, m_dpiScale, m_theme);
                    return 0;
                }
                if (m_deferredWindowSyncWhileGenie) {
                    m_deferredWindowSyncWhileGenie = false;
                    m_windowTracker.Refresh();
                    SyncRunningApps();
                }
                const ULONGLONG nowOccMs = GetTickCount64();
                const bool hoverHighRefresh =
                    m_pointerInside || m_dockForceLayoutPass || (m_dragPhase == DragPhase::Active);
                const bool runHeavyBackground = !hoverHighRefresh || (nowOccMs - m_lastHoverBgPollMs >= 900);
                if (!runHeavyBackground) FullscreenDetector::RefreshRecentHint();
                if (runHeavyBackground) {
                    m_lastHoverBgPollMs = nowOccMs;
                    if (HWND progman = FindWindowW(L"Progman", nullptr); progman && IsIconic(progman)) {
                        ShowWindowAsync(progman, SW_RESTORE);
                    }
                }
                if (m_bootShellReady && m_desktopIconHideRetries > 0 && m_config.hideDesktopIcons) {
                    --m_desktopIconHideRetries;
                    if (SystemControl::AreDesktopIconsVisible()) {
                        SystemControl::SetDesktopIconsVisible(false);
                    }
                }
                if (m_extDropActive) {
                    const bool anyMouseDown = ReadDockButton(VK_LBUTTON) ||
                                              ReadDockButton(VK_RBUTTON);
                    if (!anyMouseDown) {
                        m_extDropStaleSec += 0.22f;
                        if (m_extDropStaleSec >= 0.30f) {
                            HandleExternalDragLeave();
                        }
                    } else {
                        m_extDropStaleSec = 0.0f;
                    }
                }
                // UX-02：抗 Win+D 显示桌面护航（悬停高刷鱼眼动画期间节流至 900ms，平时 0 开销）
                if (runHeavyBackground) {
                    if (m_config.desktopWidgetsEnabled) m_desktopWidgets.EnsureAboveDesktopLayer();
                    if (m_config.desktopBoxesEnabled) m_desktopBoxes.EnsureAboveDesktopLayer();
                    RefreshDockClockSurfaceIfNeeded();
                }
                // O(1) 陈旧窗口快检（悬停高刷动画期间随 runHeavyBackground 节流，绝不打断鱼眼 144Hz 渲染）：
                if (runHeavyBackground) {
                    auto isStaleCloaked = [](HWND h) -> bool {
                        DWORD cloaked = 0;
                        if (FAILED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) || cloaked == 0) {
                            return false;
                        }
                        if (IsIconic(h) != FALSE) {
                            // Item 5 修复：与 WindowTracker 保持一致，最小化窗口被系统临时 DWMWA_CLOAKED 时不误判为陈旧消失
                            return false;
                        }
                        return true;
                    };
                    bool hasStaleTrackedWindow = false;
                    for (const auto& it : m_items) {
                        if (!it) continue;
                        if (it->kind == DockSlotKind::Minimized) {
                            const HWND mh = it->minimizedHwnd;
                            if (!mh || !IsWindow(mh) || !IsWindowVisible(mh) || !IsIconic(mh) || isStaleCloaked(mh)) {
                                hasStaleTrackedWindow = true;
                                break;
                            }
                        } else if (it->running &&
                                   (it->kind == DockSlotKind::Pinned || it->kind == DockSlotKind::Recent)) {
                            if (it->windows.empty()) {
                                hasStaleTrackedWindow = true;
                                break;
                            }
                            for (const auto& w : it->windows) {
                                const bool curIconic = (IsIconic(w.hwnd) != FALSE);
                                const bool monMoved =
                                    m_config.dockPerMonitorApps && !curIconic && w.monitor &&
                                    (MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST) != w.monitor);
                                if (!w.hwnd || !IsWindow(w.hwnd) || !IsWindowVisible(w.hwnd) ||
                                    isStaleCloaked(w.hwnd) || (curIconic != w.minimized) || monMoved) {
                                    hasStaleTrackedWindow = true;
                                    break;
                                }
                            }
                            if (hasStaleTrackedWindow) break;
                        }
                    }
                    if (!hasStaleTrackedWindow && m_config.dockPerMonitorApps) {
                        for (const auto& off : m_offPrimaryItems) {
                            if (!off) continue;
                            for (const auto& w : off->windows) {
                                const bool curIconic = (IsIconic(w.hwnd) != FALSE);
                                const bool monMoved =
                                    !curIconic && w.monitor &&
                                    (MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST) != w.monitor);
                                if (!w.hwnd || !IsWindow(w.hwnd) || !IsWindowVisible(w.hwnd) ||
                                    isStaleCloaked(w.hwnd) || (curIconic != w.minimized) || monMoved) {
                                    hasStaleTrackedWindow = true;
                                    break;
                                }
                            }
                            if (hasStaleTrackedWindow) break;
                        }
                    }
                    if (hasStaleTrackedWindow) {
                        m_windowTracker.Refresh();
                        SyncRunningApps();
                    }
                }

                // 静止态离场自愈巡检（必须先于隐藏自愈执行）：防止丢失 WM_MOUSELEAVE 导致陈旧 m_pointerInside 阻挡 Dock 自动收回
                if (m_dragPhase != DragPhase::Active && !m_extDropActive &&
                    (m_pointerInside || m_preview.IsVisible() || m_musicPopup.IsVisible())) {
                    POINT curPt{};
                    if (ReadDockCursor(curPt)) {
                        const float cDipX = static_cast<float>(curPt.x - m_windowLeftPx) / m_dpiScale;
                        const float cDipY = static_cast<float>(curPt.y - m_windowTopPx) / m_dpiScale;
                        const DockOrientation curOri = DockLayout::ParseOrientation(m_config.dockPosition);
                        const bool inZone =
                            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
                            cDipX >= m_layout.interactiveLeft - ((curOri == DockOrientation::Right) ? 4.0f : 10.0f) &&
                            cDipX <= m_layout.interactiveRight + ((curOri == DockOrientation::Left) ? 4.0f : 10.0f) &&
                            cDipY >= m_layout.interactiveTop - ((curOri == DockOrientation::Bottom) ? 4.0f : 10.0f) &&
                            cDipY <= m_layout.interactiveBottom + ((curOri == DockOrientation::Top) ? 4.0f : 10.0f);
                        const dock_hide_logic::DockScreenMetrics dockSm{
                            curOri, m_dpiScale,
                            m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
                            m_windowLeftPx, m_windowTopPx};
                        const bool atWakeEdge =
                            m_occludedHide && (m_revealState.revealPending || m_revealState.revealActive) &&
                            dock_hide_logic::IsPointAtDockWakeEdge(curPt, dockSm);
                        bool needWake = false;
                        if (m_pointerInside && !inZone && !atWakeEdge) {
                            m_pointerInside = false;
                            m_trackingLeave = false;
                            m_pressedIndex = -1;
                            needWake = true;
                        }
                        bool inSecDockZone = false;
                        for (const auto& sd : m_secondaryDocks) {
                            if (sd && sd->IsPointInInteractiveZone(curPt)) {
                                inSecDockZone = true;
                                break;
                            }
                        }
                        // Wake the normal grace timers; a watchdog tick must not bypass the crossing gap.
                        if (m_preview.IsVisible() && !inZone && !inSecDockZone && !m_preview.IsPointerOver()) {
                            needWake = true;
                        }
                        if (m_musicPopup.IsVisible() && !inZone && !inSecDockZone && !m_musicPopup.IsPointerOver()) {
                            needWake = true;
                        }
                        if (needWake) Wake();
                    }
                }
                if (runHeavyBackground) {
                    CheckOcclusion();
                    if (!m_gameModeActive && !m_fullscreenActive) {
                        m_taskbar.EnforceHidden();
                    }
                }
                // 反向自愈：当已退出隐藏态 (m_occludedHide == false) 但程序坞仍未完全弹出时，立即唤醒动画确保即刻弹回！
                if (!m_occludedHide && m_hideProgress.value > 0.01f) {
                    m_dockForceLayoutPass = true;
                    Wake();
                }
                // Item 11 自愈：若高权限窗口（Karing / Clash / 远程桌面 / 无边框最大化应用等）抢占焦点导致动画休眠且 Dock 停留在展开态，
                // 主动唤醒步进器让 StepDockRevealTimers 收回 Dock，彻底根治自动隐藏失效！
                if (m_occludedHide && (m_revealState.revealActive || m_hideProgress.value < 0.92f) &&
                    !m_pointerInside && m_dragPhase != DragPhase::Active && !m_extDropActive &&
                    !m_contextMenu.IsVisibleFor(ContextMenuSource::Dock) && !m_preview.IsVisible() &&
                    !m_musicPopup.IsVisible() && !m_trayPopup.IsDockAnchored() && !m_stackPopup.IsVisible()) {
                    Wake();
                }
                if (runHeavyBackground) {
                    PollBackgroundFeeds();
                    if (!m_gameModeActive && !m_fullscreenActive) {
                        m_stageManager.CheckAutoHide();
                        m_hotkeys.PollHotCorners(m_monitor, 0.26f);
                    }
                }
            }
            return 0;
        case kTrayMessage:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
                POINT pt{};
                ReadDockCursor(pt);
                ShowGlobalContextMenu(pt.x, pt.y);
            } else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
                m_settings.Show(m_config, m_theme, m_dpiScale);
            }
            return 0;
        case WM_CLOSE:
            // Save the latest snapshot here, not when the Shell request was
            // posted. Refuse an upgrade close on failed persistence; the
            // installer observes the original process and never force-kills.
            if (m_updateChecker.BeginClose() && !SaveConfigSync(m_config)) {
                m_updateChecker.ResumeAfterBlockedClose();
                return 0;
            }
            break;
        case WM_ENDSESSION:
            // 取消注销时进程继续运行，不能通知守护进程退出或拆除后台服务。
            if (!wParam) return 0;
            m_updateChecker.BeginShutdown();
            m_shellCallbacksReady = false;
            m_closingDisplays = true;
            RetireSecondInstanceWake();
            // 优先立即执行轻量关键系统状态还原，防止被 WaitToKillAppTimeout 强杀遗留色温/DWM/任务栏脏状态！
            SystemControl::RestoreGammaRamp();
            GenieMinimizeOverlay::EmergencyRestoreDwmTransitions();
            m_hotkeys.DisableAll();
            m_stageManager.RestoreAllManagedWindows();
            m_taskbar.RestoreAll();
            m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0);
            SetEdgePolling(false);
            if (!m_trayIcon.Shutdown()) LOG(L"Tray: cleanup deferred at shutdown");
            ShutdownConfigSaveThread();
            m_islandProcess.Stop();
            m_iphoneMirror.StopEngine();
            island_ipc::HostPipeServer::Instance().Stop();
            SystemAudio::ShutdownTelemetryWorker();
            StopAudioPulseWatch();
            m_doubleCtrl.Shutdown();
            m_fileIndex.Shutdown();
            m_bugService.Shutdown();
            m_clipboardService.Shutdown();
            m_desktopBoxes.ShutdownDissolve();
            ShutdownSecondaryDisplays();
            m_menuBar.Shutdown();
            WatchdogGuard::NotifyGracefulExit();
            return 0;
        case WM_DESTROY:
            m_updateChecker.BeginShutdown();
            m_shellCallbacksReady = false;
            m_closingDisplays = true;
            RetireSecondInstanceWake();
            if (!m_trayIcon.Shutdown()) LOG(L"Tray: cleanup deferred at shutdown");
            SetEdgePolling(false);
            island_ipc::HostPipeServer::Instance().Stop();
            SystemAudio::ShutdownTelemetryWorker();
            m_doubleCtrl.Shutdown();
            m_fileIndex.Shutdown();
            m_bugService.Shutdown();
            m_clipboardService.Shutdown();
            m_desktopBoxes.ShutdownDissolve();
            ShutdownConfigSaveThread();
            StopAudioPulseWatch();
            if (m_powerNotify) {
                UnregisterPowerSettingNotification(m_powerNotify);
                m_powerNotify = nullptr;
            }
            if (m_powerSchemeNotify) {
                UnregisterPowerSettingNotification(m_powerSchemeNotify);
                m_powerSchemeNotify = nullptr;
            }
            if (m_wtsRegistered) {
                UnregisterSessionChangeNotification(hwnd);
                m_wtsRegistered = false;
            }
            KillTimer(hwnd, kTimerActivationReceipt);
            KillTimer(hwnd, kTimerWindowSync);
            KillTimer(hwnd, kTimerOcclusion);
            KillTimer(hwnd, kTimerToastFetch);
            KillTimer(hwnd, kTimerToastDispatch);
            KillTimer(hwnd, kTimerLpPrewarm);
            KillTimer(hwnd, kTimerSnapHover);
            KillTimer(hwnd, kTimerSnapCache);
            KillTimer(hwnd, kTimerRefitWorkArea);
            KillTimer(hwnd, kTimerOnboarding);
            KillTimer(hwnd, kTimerBootShellReady);
            m_onboarding.Hide(false, false);
            m_snapPopup.Hide();
            m_floatingTip.Shutdown();
            if (m_shellHookRegistered) {
                DeregisterShellHookWindow(hwnd);
                m_shellHookRegistered = false;
            }
            m_islandProcess.Stop();
            m_iphoneMirror.StopEngine();
            m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0);
            m_hotkeys.DisableAll();
            m_windowTracker.Stop();
            m_recycleBin.Unregister();
            m_stageManager.RestoreAllManagedWindows();
            ShutdownSecondaryDisplays();
            m_menuBar.Shutdown();
            m_taskbar.RestoreAll();
            RemoveTrayIcon();
            PostQuitMessage(0);
            return 0;
        default:
            if (msg == TaskbarController::AppBarCallbackMessage()) {
                m_taskbar.HandleAppBarCallback(wParam, lParam);
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Legacy verification messages are not a settings API. Only the dedicated
// offline receiver on its own non-input desktop may mutate its in-memory
// fixture. No save, real monitor adjustment, file drop or module startup.
bool DockWindow::AllowsDiagnosticMutation(HWND hwnd) const {
#ifdef MACDOCK_INTERNAL_VERIFY
    if (!m_internalProbe || m_shellCallbacksReady || m_sessionLocked || m_systemSleeping || m_closingDisplays ||
        !m_mediaSession.IsOffline() || !m_notificationFeed.IsOffline() || !hwnd || hwnd != m_inputHwnd ||
        !m_renderHwnd || m_renderHwnd == hwnd) return false;
    const auto own = [](HWND window) {
        DWORD pid = 0;
        return GetWindowThreadProcessId(window, &pid) == GetCurrentThreadId() && pid == GetCurrentProcessId();
    };
    if (!own(hwnd) || !own(m_renderHwnd)) return false;
    const HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    BOOL input = TRUE;
    DWORD bytes = 0;
    return desktop && GetUserObjectInformationW(desktop, UOI_IO, &input, sizeof(input), &bytes) && !input;
#else
    (void)hwnd;
    return false;
#endif
}

bool DockWindow::OnDivider(float x,float y) const {
    if (m_dpiScale<=0 || !m_inputSurface.stage.visible || m_inputSurface.shape.collapsed ||
        m_inputSurface.PaintedIconAtPixel(m_layout,m_dpiScale,x,y)>=0) return false;
    return divider::Hit(m_layout,x-m_inputSurface.stage.x/m_dpiScale,y-m_inputSurface.stage.y/m_dpiScale);
}

LRESULT DockWindow::HandleInputMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg==WM_CANCELMODE || msg==WM_CAPTURECHANGED || msg==WM_DESTROY) m_sizeDrag.reset();
    // Hiding or click-through alone does not cancel already queued button messages.
    if (InputSuppressed() || IsRectEmpty(&m_lastInputRectPx) || m_inputSurface.shape.collapsed) {
        if (m_sizeDrag) {
            m_sizeDrag.reset();
            if (GetCapture()==hwnd) ReleaseCapture();
        }
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATEANDEAT;
        if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) return 0;
        if (msg == WM_DROPFILES) {
            DragFinish(reinterpret_cast<HDROP>(wParam));
            return 0;
        }
    }
    switch (msg) {
        case WM_NCHITTEST: {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            return m_inputSurface.shape.ContainsPoint(pt) ? HTCLIENT : HTTRANSPARENT;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        default:
            if (m_secondInstanceWakeMsg != 0 && msg == m_secondInstanceWakeMsg) {
                HandleSecondInstanceWake();
                return 0;
            }
            if (msg == TaskbarController::EdgeGuardHoverMessage()) {
                const POINT origin{static_cast<LONG>(static_cast<intptr_t>(wParam)),
                                   static_cast<LONG>(static_cast<intptr_t>(lParam))};
                WakeDockAtEdge(&origin);
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            if (!m_trackingLeave && m_dragPhase != DragPhase::Active && wParam != 0x7E57) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                m_trackingLeave = true;
            }
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            if (m_inputSurface.passive.id && (!mapped || !m_inputSurface.passive.Near(pt, m_dpiScale))) {
                m_inputSurface.passive = {};
                m_pressedId = 0;
                m_pressedIndex = -1;
            }
            if (!mapped) return 0;
            m_pointerDipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            m_pointerDipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            m_pointerInside = true;

            if (m_sizeDrag || (m_dragPhase==DragPhase::None && OnDivider(m_pointerDipX,m_pointerDipY))) {
                SetCursor(LoadCursorW(nullptr,divider::Vertical(m_layout.orientation)?IDC_SIZEWE:IDC_SIZENS));
            }
            if (m_sizeDrag) {
                const float size=m_sizeDrag->Size(pt.x,pt.y);
                if (size!=m_sizeDrag->preview && GetCapture()==hwnd) {
                    m_sizeDrag->preview=size;
                    m_floatingTip.ShowTip(L"图标大小  " + std::to_wstring(static_cast<int>(size)) + L"  ·  松开应用",
                        m_monitor,m_config.dockPosition,m_config.iconSize,m_config.bottomMargin,m_theme,m_config.useAppleFont);
                }
                return 0;
            }
            if (CanWakeDockAtEdge()) {
                m_revealState.revealPending = true;
            }

            if (m_dragPhase == DragPhase::Pending && m_pressedIndex >= 0 &&
                static_cast<size_t>(m_pressedIndex) < m_items.size() &&
                activation_click::Matches(m_pressedId, DisplayedActivationId(m_pressedIndex)) &&
                IsDraggableSlot(m_items[m_pressedIndex]->kind)) {
                const float dx = m_pointerDipX - m_dragStartDipX;
                const float dy = m_pointerDipY - m_dragStartDipY;
                const float distSq = dx * dx + dy * dy;
                const uint64_t heldMs = GetTickCount64() - m_pressDownMs;
                // 问题 1 修复：将拖拽门槛从 6 DIP 提升至 11 DIP + 65ms 防抖（大幅拖移 >=16 DIP 立即生效），
                // 彻底消除高回报率鼠标快速单击时的轻微手抖被误判为拖拽吞掉点击！
                if ((distSq >= 121.0f && heldMs >= 65ULL) || distSq >= 256.0f) {
                    BeginDragFrom(static_cast<size_t>(m_pressedIndex), m_pointerDipX, m_pointerDipY);
                }
            } else if (m_dragPhase == DragPhase::Active) {
                UpdateDrag(m_pointerDipX, m_pointerDipY);
            }

            Wake();
            return 0;
        }

        case WM_MOUSELEAVE:
            m_inputSurface.passive = {};
            m_middlePressedId = 0;
            if (GetCapture() != hwnd) {
                m_rightPressedId = 0;
                m_rightPressedBlank = false;
            }
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (m_dragPhase != DragPhase::Active && GetCapture() != hwnd) {
                m_pointerInside = false;
                m_pressedIndex = -1;
                m_pressedId = 0;
            }
            Wake();
            return 0;

        case WM_LBUTTONDOWN: {
            m_inputSurface.passive = {};
            m_middlePressedId = 0;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            const auto epoch = m_inputEpoch;
            // Snapshot this message and the painted identity before popups or
            // SetCapture can dispatch nested messages and change the layout.
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            const int hit = mapped ? m_inputSurface.Hit(m_layout, m_dpiScale, dipX, dipY) : -1;
            const uint64_t id = DisplayedActivationId(hit);
            const auto proof = dock_display::PassivePress::Observe(id, epoch, hit, pt);
            const bool onDivider=mapped && !m_extDropActive && OnDivider(dipX,dipY);
            if (!onDivider) m_dividerTap=0;
            // 修复残影关键防线：若上一次拖拽尚未清理，先执行归位清理再开启新按压！
            if (m_dragPhase == DragPhase::Active || m_draggedItem) {
                CancelDrag();
            }
            m_contextMenu.Hide();
            DismissPreview(true);
            m_trayPopup.Hide();
            m_stackPopup.Hide();
            if (epoch != m_inputEpoch || InputSuppressed() || (GetCapture() && GetCapture() != hwnd)) return 0;
            SetCapture(hwnd);
            const HWND owner = GetCapture();
            if (epoch != m_inputEpoch || InputSuppressed() || (owner && owner != hwnd)) {
                if (owner == hwnd) ReleaseCapture();
                return 0;
            }
            if (onDivider) {
                m_pressedId=0;
                m_pressedIndex=-1;
                m_dragPhase=DragPhase::None;
                if (owner==hwnd) m_sizeDrag=divider::Drag{m_layout.orientation,m_config.iconSize,m_dpiScale,
                                                         pt.x,pt.y,epoch,m_config.iconSize};
                Wake();
                return 0;
            }
            if (!owner && (!mapped || !activation_click::Matches(id, DisplayedActivationId(hit)) ||
                           !m_inputSurface.ArmPassive(hwnd, m_renderHwnd, m_layout, m_dpiScale,
                                                     proof, dipX, dipY, m_trackingLeave))) return 0;
            m_pointerDipX = dipX;
            m_pointerDipY = dipY;
            m_pointerInside = true;
            m_pressedId = id;
            m_pressedIndex = activation_click::Matches(id, DisplayedActivationId(hit)) ? hit : -1;
            m_dragPhase = DragPhase::None;
            m_pressDownMs = GetTickCount64();
            m_pressStaleSec = 0.0f;
            if (m_pressedIndex >= 0 && owner == hwnd) {
                m_dragPhase = DragPhase::Pending;
                m_dragStartDipX = dipX;
                m_dragStartDipY = dipY;
            }
            Wake();
            return 0;
        }

        case WM_LBUTTONUP: {
            if (m_sizeDrag) {
                const auto drag=*m_sizeDrag;
                m_sizeDrag.reset();
                if (GetCapture()!=hwnd) return 0;
                POINT pos{GET_X_LPARAM(lParam),GET_Y_LPARAM(lParam)};
                const bool mapped=ClientToScreen(hwnd,&pos)!=FALSE;
                m_releasingCapture=true;
                ReleaseCapture();
                m_releasingCapture=false;
                if (!mapped || InputSuppressed() || !drag.Current(m_inputEpoch,m_layout.orientation,
                                                                  m_dpiScale,m_config.iconSize)) return 0;
                float size=drag.Size(pos.x,pos.y);
                const auto now=GetTickCount64();
                if (size==drag.original && std::abs(pos.x-drag.x)<4*m_dpiScale &&
                    std::abs(pos.y-drag.y)<4*m_dpiScale) {
                    if (m_dividerTap && now-m_dividerTap<=GetDoubleClickTime() &&
                        std::abs(pos.x-m_dividerTapPoint.x)<=GetSystemMetrics(SM_CXDOUBLECLK) &&
                        std::abs(pos.y-m_dividerTapPoint.y)<=GetSystemMetrics(SM_CYDOUBLECLK)) {
                        size=48.f;
                        m_dividerTap=0;
                    } else {
                        m_dividerTap=now;
                        m_dividerTapPoint=pos;
                    }
                } else m_dividerTap=0;
                if (size!=drag.original) {
                    DockConfig next=m_config;
                    next.iconSize=size;
                    ApplyLiveConfig(next,true);
                    m_settings.SyncConfig(m_config);
                    m_floatingTip.ShowTip(L"图标大小  "+std::to_wstring(static_cast<int>(size)),
                        m_monitor,m_config.dockPosition,size,m_config.bottomMargin,m_theme,m_config.useAppleFont);
                }
                Wake();
                return 0;
            }
            const auto epoch = m_inputEpoch;
            const DragPhase phase = m_dragPhase;
            const uint64_t dragId = phase == DragPhase::Active && m_draggedItem
                                        ? m_draggedItem->activationId : 0;
            const HMONITOR dragMonitor = m_monitor;
            const int dragLeft = m_windowLeftPx;
            const int dragTop = m_windowTopPx;
            const float dragDpi = m_dpiScale;
            const auto ownsDrag = [&] {
                return dragId && m_dragPhase == DragPhase::Active && !m_pressedId && m_draggedItem &&
                       m_draggedItem->activationId == dragId;
            };
            if (phase != DragPhase::None && GetCapture() != hwnd) {
                if (phase == DragPhase::Active || m_draggedItem) CancelDrag();
                m_dragPhase = DragPhase::None;
                m_pressedIndex = -1;
                m_pressedId = 0;
                return 0;
            }
            const auto passive = m_inputSurface.passive;
            m_inputSurface.passive = {};
            uint64_t pressed = (phase == DragPhase::Pending || (phase == DragPhase::None && passive.id)) &&
                               m_pressedIndex >= 0 ? m_pressedId : 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool mapped = ClientToScreen(hwnd, &pt) != FALSE;
            const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            if (passive.id && (!mapped || !passive.Fresh(pressed, epoch, m_pressedIndex, pt, m_dpiScale) ||
                !m_inputSurface.ExactPoint(hwnd, m_renderHwnd, m_layout, m_dpiScale, pt, dipX, dipY, m_pressedIndex))) {
                pressed = 0;
            }
            m_pressedId = 0;
            m_releasingCapture = true;
            if (GetCapture() == hwnd) ReleaseCapture();
            m_releasingCapture = false;
            if (epoch != m_inputEpoch || InputSuppressed()) {
                if (ownsDrag()) CancelDrag();
                return 0;
            }

            if (phase == DragPhase::Active) {
                if (!ownsDrag()) return 0;
                if (!mapped || hwnd != m_inputHwnd || m_monitor != dragMonitor ||
                    m_windowLeftPx != dragLeft || m_windowTopPx != dragTop || m_dpiScale != dragDpi) {
                    CancelDrag();
                    return 0;
                }
                // Commit the release position, never a stale/coalesced MOVE.
                UpdateDrag(dipX, dipY, false);
                if (!ownsDrag()) return 0;
                FinishDrag(true);
                if (epoch != m_inputEpoch || InputSuppressed() || m_pressedId ||
                    m_dragPhase != DragPhase::None) return 0;
                m_pointerDipX = dipX;
                m_pointerDipY = dipY;
                m_pointerInside = (dipX >= m_layout.interactiveLeft && dipX <= m_layout.interactiveRight &&
                                   dipY >= m_layout.interactiveTop && dipY <= m_layout.interactiveBottom);
                m_trackingLeave = false;
            } else {
                const int clickIdx = m_inputSurface.Release(
                    m_layout, m_dpiScale, mapped ? pressed : 0, dipX, dipY,
                    [this](int i) { return DisplayedActivationId(i); });
                if (clickIdx >= 0 && static_cast<size_t>(clickIdx) < m_items.size() &&
                    static_cast<size_t>(clickIdx) < m_layout.items.size()) {
                    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
                    const auto& l = m_layout.items[clickIdx];
                    const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                                      : (ori == DockOrientation::Right) ? l.x : l.centerX;
                    const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                                      : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
                    const int ax = m_windowLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
                    const int ay = m_windowTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
    #ifdef MACDOCK_INTERNAL_VERIFY
                if (m_internalProbe) {
                    m_probeLastHit = DisplayedActivationId(clickIdx);
                    ++m_probeClickCount;
                }
                else
#endif
                    HandleSlotLeftClick(static_cast<size_t>(clickIdx), ax, ay, m_monitor);
                }
                POINT curPt{};
                if (ReadDockCursor(curPt)) {
                    const float cDipX = static_cast<float>(curPt.x - m_windowLeftPx) / m_dpiScale;
                    const float cDipY = static_cast<float>(curPt.y - m_windowTopPx) / m_dpiScale;
                    m_pointerDipX = cDipX;
                    m_pointerDipY = cDipY;
                    m_pointerInside =
                        (cDipX >= m_layout.interactiveLeft - 14.0f && cDipX <= m_layout.interactiveRight + 14.0f &&
                         cDipY >= m_layout.interactiveTop - 14.0f && cDipY <= m_layout.interactiveBottom + 14.0f);
                } else {
                    m_pointerInside = false;
                }
                m_trackingLeave = false;
            }
            m_dragPhase = DragPhase::None;
            m_pressedIndex = -1;
            m_pressedId = 0;
            m_pressStaleSec = 0.0f;
            Wake();
            return 0;
        }

        case WM_DROPFILES: {
            const auto epoch = m_inputEpoch;
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            POINT pt{};
            // Use the drop message, never the cursor position at dispatch time.
            const bool hasDropPoint = DragQueryPoint(hDrop, &pt) && ClientToScreen(hwnd, &pt);
            auto dropSlot = [&] {
                return ExternalDropHit(static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale,
                                       static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale, true);
            };
            const int before = hasDropPoint ? dropSlot() : -1;
            const uint64_t id = DisplayedActivationId(before);
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            paths.reserve(std::min<UINT>(count, 256));
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (!len || len > 32767) break;
                std::wstring buf(len + 1, L'\0');
                if (DragQueryFileW(hDrop, i, buf.data(), len + 1) != len) break;
                buf.resize(len);
                paths.push_back(std::move(buf));
            }
            DragFinish(hDrop);
            if (!hasDropPoint || paths.empty() || paths.size() != count || epoch != m_inputEpoch ||
                InputSuppressed() || hwnd != m_inputHwnd) return 0;
            const int after = dropSlot();
            if (before == after && (before < 0 || activation_click::Matches(id, DisplayedActivationId(after))))
                HandleExternalDrop(pt, paths);
            return 0;
        }

        case WM_CANCELMODE:
            m_inputSurface.passive = {};
            ++m_inputEpoch;
            m_middlePressedId = 0;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            m_pressedId = 0;
            if (m_dropTarget) m_dropTarget->CancelDragSession();
            if (m_extDropActive) HandleExternalDragLeave();
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case WM_CAPTURECHANGED: {
            m_inputSurface.passive = {};
            m_middlePressedId = 0;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            if (m_releasingCapture) return 0;
            ++m_inputEpoch;
            m_pressedId = 0;
            if (m_dropTarget) m_dropTarget->CancelDragSession();
            if (m_extDropActive) HandleExternalDragLeave();
            if (m_dragPhase == DragPhase::Active || m_draggedItem) {
                CancelDrag();
            } else {
                m_dragPhase = DragPhase::None;
                m_pressedIndex = -1;
            }
            POINT curPt{};
            if (!InputSuppressed() && !IsRectEmpty(&m_lastInputRectPx) && ReadDockCursor(curPt)) {
                const float cDipX = static_cast<float>(curPt.x - m_windowLeftPx) / m_dpiScale;
                const float cDipY = static_cast<float>(curPt.y - m_windowTopPx) / m_dpiScale;
                m_pointerInside =
                    (cDipX >= m_layout.interactiveLeft - 14.0f && cDipX <= m_layout.interactiveRight + 14.0f &&
                     cDipY >= m_layout.interactiveTop - 14.0f && cDipY <= m_layout.interactiveBottom + 14.0f);
            } else {
                m_pointerInside = false;
            }
            m_trackingLeave = false;
            Wake();
            return 0;
        }

        case WM_MBUTTONDOWN: {
            m_middlePressedId = 0;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (m_dragPhase == DragPhase::None && ClientToScreen(hwnd, &pt)) {
                const float x = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
                const float y = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
                m_middlePressedId = DisplayedActivationId(m_inputSurface.Hit(m_layout, m_dpiScale, x, y));
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            const uint64_t pressed = m_middlePressedId;
            m_middlePressedId = 0;
            if (pressed && m_dragPhase == DragPhase::None) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!ClientToScreen(hwnd, &pt)) return 0;
                const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
                const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
                const int hit = m_inputSurface.Release(m_layout, m_dpiScale, pressed, dipX, dipY,
                                                          [this](int i) { return DisplayedActivationId(i); });
                if (hit >= 0 && static_cast<size_t>(hit) < m_items.size()) {
                    auto& it = *m_items[static_cast<size_t>(hit)];
                    if ((it.kind == DockSlotKind::Pinned || it.kind == DockSlotKind::Recent) &&
                        !it.config.target.empty()) {
                        const auto config = it.config;
                        Launcher::Launch(config.target, config.args, m_monitor, config.name);
                        BounceIfStillCurrent(pressed, 1);
                        Wake();
                    }
                }
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            m_middlePressedId = 0;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            if (m_dragPhase == DragPhase::Active) return 0;
            m_dragPhase = DragPhase::None;
            m_pressedIndex = -1;
            m_pressedId = 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!ClientToScreen(hwnd, &pt)) return 0;
            const float x = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float y = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            const int hit = OnDivider(x,y) ? -1 : m_inputSurface.Hit(m_layout, m_dpiScale, x, y);
            m_rightPressedId = DisplayedActivationId(hit);
            m_rightPressedBlank = hit < 0;
            DismissPreview(true);
            m_trayPopup.Hide();
            m_stackPopup.Hide();
            return 0;
        }

        case WM_RBUTTONUP: {
            const auto epoch = m_inputEpoch;
            const uint64_t pressed = m_rightPressedId;
            const bool blank = m_rightPressedBlank;
            m_rightPressedId = 0;
            m_rightPressedBlank = false;
            if (m_dragPhase != DragPhase::None || (!pressed && !blank)) return 0;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (!ClientToScreen(hwnd, &pt)) return 0;
            if (GetCapture() == hwnd) {
                m_releasingCapture = true;
                ReleaseCapture();
                m_releasingCapture = false;
            }
            if (epoch != m_inputEpoch || InputSuppressed()) return 0;
            const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            const int hit = OnDivider(dipX,dipY) ? -1 : m_inputSurface.Hit(m_layout, m_dpiScale, dipX, dipY);
            if (hit >= 0 && activation_click::Matches(pressed, DisplayedActivationId(hit))) {
                const bool isTop = DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top;
                const auto& l = m_layout.items[static_cast<size_t>(hit)];
                const POINT anchor = m_inputSurface.MenuPoint(l, isTop, m_dpiScale, m_windowLeftPx,
                    m_windowTopPx, {m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx});
#ifdef MACDOCK_INTERNAL_VERIFY
                if (m_internalProbe) {
                    m_probeMenuHit = pressed;
                    ++m_probeMenuCount;
                    return 0;
                }
#endif
                ShowItemContextMenu(static_cast<size_t>(hit), anchor.x, anchor.y);
            } else if (blank && hit < 0) {
#ifdef MACDOCK_INTERNAL_VERIFY
                if (m_internalProbe) {
                    m_probeMenuHit = 0;
                    ++m_probeMenuCount;
                    return 0;
                }
#endif
                ShowGlobalContextMenu(pt.x, pt.y);
            }
            return 0;
        }

        case WM_APP + 10: {
            const bool probeWrites = AllowsDiagnosticMutation(hwnd);
            if (lParam == 3) {
                if (m_settings.IsWindowMinimized() && m_settings.Hwnd()) {
                    RestoreOrActivateWindow(m_settings.Hwnd(), 0, 0, m_monitor, L"macdock_settings");
                } else {
                    m_settings.Show(m_config, m_theme, m_dpiScale, static_cast<int>(wParam));
                }
                return 0;
            }
            if (lParam == 4) { ToggleControlCenter(); return 0; }
            if (lParam == 5) { ToggleNotificationCenter(); return 0; }
            if (lParam == 6) { ToggleMissionControl(); return 0; }
            if (lParam == 7) { ToggleLaunchpad(); return 0; }
            if (lParam == 8) { ToggleStageManager(); return 0; }
            if (lParam == 9) {
                const int idx = FindMusicIndex();
                if (idx >= 0 && static_cast<size_t>(idx) < m_layout.items.size()) {
                    const bool isTop =
                        (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
                    const auto& l = m_layout.items[idx];
                    m_musicOwnerMon = m_monitor;
                    m_musicOwnerDpi = m_dpiScale;
                    m_musicPopup.Show(m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale)),
                                      m_windowTopPx +
                                          static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale)),
                                      m_theme, m_dpiScale, isTop ? 1 : 0, m_monitor);
                }
                return 0;
            }
            if (lParam == 10) { ToggleTrayPopupAtSlot(); return 0; }
            if (lParam == 11) {
                m_windowTracker.Refresh();
                m_stageSwitcher.Step(m_windowTracker.Apps(), false, m_monitor, m_dpiScale, m_theme);
                return 0;
            }
            if (lParam == 12) {
                if (probeWrites) {
                    m_config.desktopWidgetsEnabled = true;
                    for (auto& w : m_config.widgets) w.enabled = true;
                }
                return static_cast<LRESULT>(m_desktopWidgets.ActiveWidgetCount());
            }
            if (lParam == 13) { return m_menuBar.HasRealUserAvatar() ? 1 : 0; }
            if (lParam == 14) { return static_cast<LRESULT>(m_launchpad.AppCount()); }
            if (lParam == 15) { return static_cast<LRESULT>(m_desktopWidgets.ActiveWidgetCount()); }
            if (lParam == 16) { ToggleControlPanel(ControlPanelMode::Wifi, -1); return 0; }
            if (lParam == 17) { ToggleControlPanel(ControlPanelMode::Bluetooth, -1); return 0; }
            if (lParam == 18) { ToggleControlPanel(ControlPanelMode::Display, -1); return 0; }
            if (lParam == 19) { ToggleControlPanel(ControlPanelMode::Sound, -1); return 0; }
            if (lParam == 20) { ToggleControlPanel(ControlPanelMode::Battery, -1); return 0; }
            if (lParam == 21) { ToggleSpotlight(); return m_spotlight.IsVisible() ? 1 : 0; }
            if (lParam == 22) {
                // 灵动岛模块已独立，统一通过右上角液态玻璃横幅通知
                if (wParam == 2) {
                    SystemNotificationItem item;
                    item.appName = std::wstring(L"MacDock ") + kMacDockVersionW;
                    item.title = L"右上角液态玻璃通知";
                    item.body = L"所有系统通知已统一由右上角液态玻璃横幅丝滑弹出！";
                    m_notificationCenter.ShowBanner(item, m_monitor, m_dpiScale, m_theme);
                }
                return 0;
            }
            if (lParam == 23) {
                m_menuBar.RefreshStatus();
                return static_cast<LRESULT>(m_menuBar.BackgroundAppCount());
            }
            if (lParam == 24) {
                // 测试偏好设置窗口非置顶 + 最小化
                if (wParam == 1) {
                    m_settings.Minimize();
                    return m_settings.IsWindowMinimized() ? 1 : 0;
                }
                const LONG_PTR ex = GetWindowLongPtrW(m_settings.Hwnd(), GWL_EXSTYLE);
                return ((ex & WS_EX_TOPMOST) == 0) ? 1 : 0;
            }
            if (lParam == 25) {
                // 返回最近一次 Genie 神奇漏斗平均单帧渲染微秒数（用于性能回归验证）
                return static_cast<LRESULT>(std::lround(m_genie.LastAvgFrameMs() * 1000.0f));
            }
            if (lParam == 26) {
                // 触发右上角液态玻璃通知横幅测试
                SystemNotificationItem testItem;
                testItem.appName = L"Antigravity";
                testItem.title = std::wstring(L"MacDock v") + kMacDockVersionW + L" 右上角通知已生效";
                testItem.body = L"所有系统通知现已从右上角液态玻璃区域弹出，并屏蔽右下角原生弹窗。";
                m_notificationCenter.ShowBanner(testItem, m_monitor, m_dpiScale, m_theme);
                return 1;
            }
            if (lParam == 27) {
                // 测试从顶部菜单栏指定 X 锚点正下方弹出托盘抽屉
                const int ax = (wParam > 0) ? static_cast<int>(wParam) : (m_monitorRightPx - 280);
                const int ay = m_monitorTopPx + m_menuBar.HeightPx() + 4;
                ToggleTrayPopupAt(ax, ay, true, DockTrayPopupWindow::AnchorSource::MenuBar);
                if (m_trayPopup.Hwnd()) {
                    RECT tr{};
                    GetWindowRect(m_trayPopup.Hwnd(), &tr);
                    return static_cast<LRESULT>(tr.top);
                }
                return -1;
            }
            if (lParam == 28) {
                // The ordinary receiver can observe, not change the live top bar.
                if (probeWrites) {
                    m_config.menuBarEnabled = wParam != 0;
                    return m_config.menuBarEnabled ? 1 : 0;
                }
                return m_menuBar.IsEnabled() ? 1 : 0;
            }
            if (lParam == 29) {
                // 实时验证启动台全屏/窗口化无闪切换与最小化安全收起
                if (wParam == 2) {
                    m_launchpad.Hide();
                    return m_launchpad.IsVisible() ? 0 : 1;
                }
                if (!m_launchpad.IsVisible()) ToggleLaunchpad();
                m_launchpad.SetWindowedMode(wParam != 0);
                return m_launchpad.IsVisible() ? 1 : 0;
            }
            if (lParam == 30) {
                // 验证启动台无弹窗程序化添加应用 / 绿色软件与移除往返
                if (probeWrites && (wParam == 1 || wParam == 2)) {
                    auto& fixtures = m_config.launchpadCustomApps;
                    const auto marker = [](const DockItemConfig& c) {
                        return c.target == L"offline-fixture:synthetic-app";
                    };
                    if (wParam == 1) {
                        if (std::any_of(fixtures.begin(), fixtures.end(), marker)) return 0;
                        DockItemConfig fixture;
                        fixture.target = L"offline-fixture:synthetic-app";
                        fixtures.push_back(std::move(fixture));
                        return 1;
                    }
                    std::erase_if(fixtures, marker);
                }
                return static_cast<LRESULT>(m_config.launchpadCustomApps.size());
            }
            if (lParam == 31) {
                // 验证顶部菜单栏后台图标来消息闪烁与手机已读同步止闪闭环
                if (wParam == 1) {
                    m_menuBar.TriggerTrayAppAttention(L"微信", L"wechat");
                    return m_menuBar.HasFlashingTrayApps() ? 1 : 0;
                }
                if (wParam == 2) {
                    m_menuBar.ClearTrayAppAttention(L"微信", L"wechat");
                    for (auto& sb : m_secondaryMenuBars) {
                        if (sb) sb->ClearTrayAppAttention(L"微信", L"wechat");
                    }
                    return m_menuBar.HasFlashingTrayApps() ? 1 : 0;
                }
                return m_menuBar.HasFlashingTrayApps() ? 1 : 0;
            }
            if (lParam == 32) {
                // 实时验证「任意窗口最大化自动隐藏 Dock 栏与顶部栏」动态开关与无阻塞生效
                if (probeWrites && (wParam == 0 || wParam == 1)) {
                    m_config.hideOnMaximized = wParam == 1;
                    if (m_config.hideOnMaximized) m_config.dockHideOnMaximized = false;
                }
                return m_config.hideOnMaximized ? 1 : 0;
            }
            if (lParam == 33) {
                // 实时验证「窗口最大化时仅隐藏 Dock 栏（保留顶部菜单栏）」开关、Dock 隐藏状态与菜单栏常驻状态
                if (probeWrites && (wParam == 0 || wParam == 1)) {
                    m_config.dockHideOnMaximized = wParam == 1;
                    if (m_config.dockHideOnMaximized) m_config.hideOnMaximized = false;
                }
                const int flagBit = m_config.dockHideOnMaximized ? 1 : 0;
                const int dockHiddenBit = m_occludedHide ? 2 : 0;
                const int menuVisibleBit =
                    (m_menuBar.IsEnabled() && !m_menuBar.EffectiveAutoHide()) ? 4 : 0;
                return static_cast<LRESULT>(flagBit | dockHiddenBit | menuVisibleBit);
            }
            if (lParam == 34) {
                // 返回实测 Dock/Genie 动画帧率 * 100（如 14400 = 144.00 FPS，用于高刷验证）
                if (probeWrites && wParam == 1) {
                    m_measuredAnimFps = 0.0f;
                    return 0;
                }
                return static_cast<LRESULT>(std::lround(m_measuredAnimFps * 100.0f));
            }
            if (lParam == 35) {
                // 实时刷新并返回当前 Dock 槽位计数打包值：pinned | (recent << 8) | (minimized << 16)
                if (wParam == 1) {
                    m_windowTracker.Refresh();
                    SyncRunningApps();
                }
                int pinCnt = 0, recCnt = 0, minCnt = 0;
                for (const auto& it : m_items) {
                    if (!it) continue;
                    if (it->kind == DockSlotKind::Pinned) ++pinCnt;
                    else if (it->kind == DockSlotKind::Recent) ++recCnt;
                    else if (it->kind == DockSlotKind::Minimized) ++minCnt;
                }
                return static_cast<LRESULT>((pinCnt & 0xFF) | ((recCnt & 0xFF) << 8) | ((minCnt & 0xFF) << 16));
            }
            if (lParam == 36) {
                // 返回当前快捷键与钩子占用状态：registeredHotkeys | (hasHooks ? 0x100 : 0) | (globalEnabled ? 0x200 : 0)
                const int hkCnt = m_hotkeys.RegisteredHotkeyCount() & 0xFF;
                const int hookBit = m_hotkeys.HasActiveLowLevelHooks() ? 0x100 : 0;
                const int enBit = m_config.enableGlobalHotkeys ? 0x200 : 0;
                return static_cast<LRESULT>(hkCnt | hookBit | enBit);
            }
            if (lParam == 37) {
                // 返回当前副屏程序坞实例数 | (副屏菜单栏数 << 8)
                return static_cast<LRESULT>((m_secondaryDocks.size() & 0xFF) |
                                            ((m_secondaryMenuBars.size() & 0xFF) << 8));
            }
            if (lParam == 38) {
                // 实测模拟向程序坞拖入桌面快捷图标，验证非模态悬浮胶囊提示及不生成脆弱桌面 .lnk 槽位
                // Observe the existing tip only. Never drop a sample path into a user's Dock.
                return static_cast<LRESULT>((m_floatingTip.IsVisible() ? 1 : 0) |
                                            ((m_floatingTip.ShowCount() & 0xFF) << 8));
            }
            if (lParam == 39) {
                // A diagnostic must neither flush the user's live configuration
                // nor fabricate a secondary monitor on their desktop.
                if (wParam == 1 && probeWrites) {
                    m_config.dockTheme = L"lume_liquid";
                    m_config.widgetTransparent = true;
                    return 1;
                }
                if (wParam == 2 && !m_secondaryDocks.empty()) {
                    auto checkSecVisibleOnThread = []() -> bool {
                        struct VisFlags {
                            bool rVis = false;
                            bool iVis = false;
                        } flags;
                        EnumThreadWindows(
                            GetCurrentThreadId(),
                            [](HWND h, LPARAM lp) -> BOOL {
                                auto* f = reinterpret_cast<VisFlags*>(lp);
                                wchar_t cls[64]{};
                                if (GetClassNameW(h, cls, ARRAYSIZE(cls)) > 0 && IsWindowVisible(h)) {
                                    if (wcscmp(cls, L"MacDockSecondaryRenderWnd") == 0) f->rVis = true;
                                    if (wcscmp(cls, L"MacDockSecondaryInputWnd") == 0) f->iVis = true;
                                }
                                return TRUE;
                            },
                            reinterpret_cast<LPARAM>(&flags));
                        return flags.rVis && flags.iVis;
                    };
                    return checkSecVisibleOnThread() ? 1 : 0;
                }
                return 0;
            }

            const size_t idx = static_cast<size_t>(wParam);
            if (idx < m_items.size() && m_items[idx]->kind != DockSlotKind::Separator) {
                if (lParam == 2 && idx < m_layout.items.size()) {
                    const auto& l = m_layout.items[idx];
                    const bool isTop = (m_layout.orientation == DockOrientation::Top);
                    ShowItemContextMenu(idx,
                                        m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale)),
                                        m_windowTopPx + static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale)));
                } else if (probeWrites) {
                    m_items[idx]->running = true;
                    if (lParam == 1) {
                        m_items[idx]->bouncesRemaining = 3;
                        m_items[idx]->bounceElapsed = 0.0f;
                    }
                    Wake();
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
