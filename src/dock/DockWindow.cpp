#include "pch.h"

#include "app/BackupSnapshot.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "dock/DockAppRetention.h"
#include "dock/DockWindow.h"
#include "render/FontManager.h"
#include "render/LiquidGlass.h"
#include "resource.h"
#include "shell/CompatRules.h"
#include "shell/GameWindowLogic.h"
#include "shell/Launcher.h"
#include "shell/SystemAudio.h"
#include "shell/SystemControl.h"
#include "shell/TrayWakeLogic.h"
#include "shell/WatchdogGuard.h"
#include "shell/WorkAreaLogic.h"
#include "ui/MacAppIcons.h"
#include "ui/NotificationLayout.h"
#include "ui/WidgetLayoutLogic.h"
#include "widgets/WidgetLayoutDiff.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kRenderClass[] = L"MacDockRenderWindow";
constexpr wchar_t kInputClass[] = L"MacDockInputWindow";

constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kRecycleMessage = WM_APP + 2;
constexpr UINT kWindowEventMessage = WM_APP + 3;
constexpr UINT kToastInterceptedMessage = WM_APP + 4;
constexpr UINT kAttentionPopupMessage = WM_APP + 5;
constexpr UINT kIslandHubMessage = WM_APP + 6;
constexpr UINT kUpdateCheckMessage = WM_APP + 7;
constexpr UINT kWindowShakeAlertMessage = WM_APP + 8;
constexpr UINT kBugServiceMessage = WM_APP + 11;
constexpr UINT kBugNewPushMessage = WM_APP + 12;
constexpr UINT kBugMyReplyPushMessage = WM_APP + 22;
constexpr UINT kMsgSyncIslandConfigFromDisk = WM_APP + 108;
constexpr UINT kMsgTriggerSplitScreen = WM_APP + 109;
constexpr UINT kMsgForceQuitDone = WM_APP + 110;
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

constexpr float kMusicCapsuleWidthDip = 216.0f;

notif_layout::NotificationSilenceDecision EvaluateCurrentNotifSilence(
    const DockConfig& cfg, const std::wstring& appName, const std::wstring& appId = {},
    const std::wstring& exePath = {}) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const int curMin = static_cast<int>(st.wHour) * 60 + static_cast<int>(st.wMinute);
    return notif_layout::EvaluateNotificationSilence(
        appName, appId, exePath, cfg.notificationMutedApps, cfg.notificationDndEnabled,
        cfg.notificationQuietHoursEnabled, cfg.notificationQuietStartMin, cfg.notificationQuietEndMin, curMin);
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
    // 含尺寸与提供方：仅改尺寸也要立即重建桌面窗口边界与命中区
    return widget_gallery::WidgetLayoutChanged(a, b);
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
        HMODULE mod = LoadLibraryW(L"wtsapi32.dll");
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
    m_doubleCtrl.Shutdown();
    m_fileIndex.Shutdown();
    m_bugService.Shutdown();
    m_clipboardService.Shutdown();
    ShutdownConfigSaveThread();
    m_stopAudioPulseThread.store(true, std::memory_order_release);
    if (m_audioPulseThread.joinable()) {
        m_audioPulseThread.join();
    }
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
    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->Shutdown();
    }
    m_secondaryDocks.clear();
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->Shutdown();
    }
    m_secondaryMenuBars.clear();
    m_menuBar.Shutdown();
    m_taskbar.RestoreAll();
    RevokeExternalDropTarget();
    RemoveTrayIcon();
    if (m_inputHwnd) DestroyWindow(m_inputHwnd);
    if (m_renderHwnd) DestroyWindow(m_renderHwnd);
}

void DockWindow::EnqueueConfigSave(const DockConfig& cfg) {
    std::unique_lock<std::mutex> lk(m_saveMutex);
    if (m_saveStop) {
        m_pendingSaveConfig.reset();
        m_saveDoneCv.wait(lk, [this]() { return !m_saveInFlight; });
        lk.unlock();
        try {
            cfg.Save();
        } catch (...) {
        }
        return;
    }
    m_pendingSaveConfig = cfg;
    if (!m_saveThread.joinable()) {
        m_saveThread = std::thread([this]() {
            struct ApartmentGuard {
                bool inited = false;
                ApartmentGuard() {
                    try {
                        winrt::init_apartment(winrt::apartment_type::multi_threaded);
                        inited = true;
                    } catch (...) {
                    }
                }
                ~ApartmentGuard() {
                    if (inited) {
                        try {
                            winrt::uninit_apartment();
                        } catch (...) {
                        }
                    }
                }
            } apt;
            for (;;) {
                std::optional<DockConfig> nextCfg;
                {
                    std::unique_lock<std::mutex> ul(m_saveMutex);
                    m_saveCv.wait(ul, [this]() { return m_saveStop || m_pendingSaveConfig.has_value(); });
                    if (m_pendingSaveConfig.has_value()) {
                        nextCfg = std::move(m_pendingSaveConfig);
                        m_pendingSaveConfig.reset();
                        m_saveInFlight = true;
                    } else if (m_saveStop) {
                        break;
                    }
                }
                if (nextCfg.has_value()) {
                    try {
                        nextCfg->Save();
                    } catch (...) {
                    }
                    {
                        std::lock_guard<std::mutex> lk(m_saveMutex);
                        m_saveInFlight = false;
                    }
                    m_saveDoneCv.notify_all();
                }
            }
        });
    }
    m_saveCv.notify_one();
}

void DockWindow::SaveConfigSync(const DockConfig& cfg) {
    {
        std::unique_lock<std::mutex> lk(m_saveMutex);
        m_pendingSaveConfig.reset();
        m_saveDoneCv.wait(lk, [this]() { return !m_saveInFlight; });
    }
    try {
        cfg.Save();
    } catch (...) {
    }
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

    // 启动自愈：自动隐藏旧版本可能误唤醒的 ListaryPreviewPopup 空白预览层
    if (HWND stuckPopup = FindWindowW(nullptr, L"ListaryPreviewPopup")) {
        if (IsWindowVisible(stuckPopup)) {
            ShowWindowAsync(stuckPopup, SW_HIDE);
        }
    }

    // 注册 Win32 ShellHook 接收后台软件 FlashWindowEx (HSHELL_FLASH) 消息，触发 macOS 弹跳与红点提醒
    m_shellHookMsg = RegisterWindowMessageW(L"SHELLHOOK");
    m_shellHookRegistered = (RegisterShellHookWindow(m_renderHwnd) != FALSE);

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
    m_effects.Initialize(m_comp, m_dpiScale, m_theme);
    m_effects.SetIndicatorStyle(m_config.indicatorStyle);
    m_tooltip.Initialize(m_comp, m_gfx, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_contextMenu.Initialize(hInst, m_comp, m_gfx);
    m_contextMenu.SetVisibilityCallback([this](bool vis, HWND menuHwnd, ContextMenuSource) {
        m_stageManager.SetMenuOverlayActive(vis, menuHwnd);
        Wake();
    });
    m_genie.Initialize(hInst, m_comp, m_gfx, [this]() { Wake(); });
    m_genie.SetDurationSec(m_config.genieDurationSec);

    m_wallpaperMgr.SetNotifyTarget(m_renderHwnd, kUpdateCheckMessage);
    m_wallpaperMgr.RefreshCatalog(m_config.customWallpaperDir);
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
            // UX-13：离开预览卡片时不立即暴力销毁，改交由 UpdatePreviewHover 220ms 缓冲平滑判定，
            // 彻底消除鼠标往返 Dock 图标与缩略图卡片之间的缝隙时预览瞬间消失！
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

    m_oneDriveBackup.Start(m_renderHwnd);
    m_settings.Initialize(hInst, m_comp, m_gfx, &m_wallpaperMgr, &m_updateChecker, &m_bugService, {
        [this](const DockConfig& updated, bool persist) { ApplyLiveConfig(updated, persist); },
        []() { Launcher::Launch(DockConfig::ConfigPath()); },
        [this]() {
            ReloadConfig(DockConfig::ResetToDefault());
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
                const int dstX = m_windowLeftPx + static_cast<int>(std::lround((m_layout.plateX + m_layout.plateWidth * 0.5f) * m_dpiScale));
                const int dstY = m_windowTopPx + static_cast<int>(std::lround((m_layout.plateY + m_layout.plateHeight * 0.5f) * m_dpiScale));
                if (m_genie.MinimizeWindowWithGenie(settingsHwnd, dstX, dstY, m_monitor)) {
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
                const auto entries = m_wallpaperMgr.Entries();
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
            if (!m_desktopBoxes.ActiveBoxCount()) ApplySuiteModules(kSuiteBoxes);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            if (!m_config.desktopBoxesEnabled) {
                m_config.desktopBoxesEnabled = true;
                SaveConfigSync(m_config);
                ApplySuiteModules(kSuiteBoxes);
            }
            const size_t moved = m_desktopBoxes.AutoOrganizeDesktopFiles(m_config);
            m_settings.SyncConfig(m_config);
            const std::wstring msg =
                moved > 0 ? (L"已将桌面上 " + std::to_wstring(moved) +
                             L" 个散落文件安全归类移入对应的桌面收纳框！\n（桌面快捷方式已保留在原位）")
                          : L"当前桌面没有需要归类的散落文件，或文件已在收纳框中。";
            MessageBoxW(m_settings.IsVisible() ? m_settings.Hwnd() : m_renderHwnd, msg.c_str(),
                        L"桌面收纳框智能归类", MB_OK | MB_ICONINFORMATION);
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
            m_desktopBoxes.DissolveAllBoxesToDesktop();
            m_config.desktopBoxesEnabled = false;
            m_config.desktopBoxes.clear();
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            m_wallpaperMgr.ReloadDynamicWallpaper();
        },
        [this]() {
            return m_notificationFeed.KnownAppNames();
        },
        [this]() {
            float dpi = m_dpiScale;
            HMONITOR mon = ResolveActiveCursorMonitor(dpi);
            m_widgetGallery.Show(true, mon, dpi, m_theme);
        },
        [this]() { return m_oneDriveBackup.State().enabled; },
        [this](bool changeFolder) { m_oneDriveBackup.Configure(m_settings.Hwnd(), changeFolder); },
        [this]() { m_oneDriveBackup.Browse(m_settings.Hwnd()); },
        [this]() {
            const auto state = m_oneDriveBackup.State();
            wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
            DWORD n = static_cast<DWORD>(std::size(name));
            const std::wstring computer = GetComputerNameW(name, &n) ? name : L"Windows";
            std::vector<std::wstring> lines;
            lines.push_back(state.root.empty() ? std::wstring(L"文件夹：未选择")
                                               : L"文件夹：" + state.root + L"\\MacDock\\Backups");
            lines.push_back(L"本机：" + computer);
            if (!state.status.empty()) lines.push_back(state.status);
            else if (state.enabled) lines.push_back(L"尚未写入备份");
            lines.push_back(L"云端上传状态请在 OneDrive 客户端查看。");
            return lines;
        },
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
        if (!target || !IsWindow(target)) return;
        m_stageManager.RegisterSnappedWindowExempt(target);
        Launcher::TileWindow(target, tileMode);
        SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
    });
    m_stageSwitcher.Initialize(hInst, m_comp, m_gfx, [this](const TrackedApp& chosen) {
        if (m_config.stageManagerEnabled) {
            m_stageManager.UpdateApps(m_windowTracker.Apps());
            m_stageManager.ActivateAppGroup(chosen.key, false, /*skipFlyAnim=*/true);
        } else {
            // Item 6 修复：先以非激活方式恢复副窗口（逆序），最后激活主窗口 chosen.windows[0]，避免主窗被副窗或置顶微信抢回！
            for (size_t idx = chosen.windows.size(); idx > 1; --idx) {
                HWND sub = chosen.windows[idx - 1].hwnd;
                if (sub && IsWindow(sub) && IsIconic(sub)) {
                    WINDOWPLACEMENT wp{sizeof(wp)};
                    const bool wasMax = GetWindowPlacement(sub, &wp) &&
                                        ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0);
                    ShowWindowAsync(sub, wasMax ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE);
                }
            }
            for (const auto& w : chosen.windows) {
                if (w.hwnd && IsWindow(w.hwnd)) {
                    RestoreOrActivateWindow(w.hwnd, 0, 0, nullptr, chosen.key);
                    break;
                }
            }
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
        [this](const std::wstring& target) { return IsTargetPinned(target); },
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
                m_config.launchpadUseCounts[targetLower] += 1;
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
            SaveConfigSync(m_config);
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
            m_config.notificationDndEnabled = !m_config.notificationDndEnabled;
            SaveConfigSync(m_config);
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

    m_notificationCenter.SetPanelWidgetHost({
        [this](const std::vector<WidgetConfig>& widgets, const std::vector<std::pair<float, float>>& sizes, float dpi,
               std::function<void(size_t)> onDirty) {
            m_desktopWidgets.ConfigurePanel(widgets, sizes, dpi, std::move(onDirty));
        },
        [this]() { m_desktopWidgets.ReleasePanel(); },
        [this](size_t index, ID2D1DeviceContext* ctx, float wPx, float hPx) {
            m_desktopWidgets.DrawPanelWidget(index, ctx, wPx, hPx);
        },
        [this]() { m_desktopWidgets.TickPanelWidgets(); },
        [this](size_t index, float localX, float localY) {
            m_desktopWidgets.PanelWidgetClick(index, localX, localY);
        },
        [this](const WidgetConfig& cfg) { return m_desktopWidgets.PanelWidgetSizes(cfg); },
    });
    m_notificationCenter.SetPanelCallbacks(
        [this]() { return m_config.panelWidgets; },
        [this](const std::vector<WidgetConfig>& widgets) {
            m_config.panelWidgets = widgets;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this]() {
            float dpi = m_dpiScale;
            HMONITOR mon = ResolveActiveCursorMonitor(dpi);
            m_widgetGallery.Show(false, mon, dpi, m_theme);
        });

    m_widgetGallery.Initialize(hInst, m_comp, m_gfx, {
        [this](const widget_gallery::WidgetDescriptor& descriptor, widget_gallery::WidgetSize size, bool toDesktop) {
            AddWidgetFromGallery(descriptor, size, toDesktop);
        },
        [this]() { return m_config.desktopWidgetsEnabled; },
    });

    m_clipboardService.Initialize(hInst, [this]() {
        m_desktopWidgets.RefreshClipboardWidgets();
        m_quickSearch.NotifyClipboardChanged();
    });

    m_quickSearch.Initialize(hInst, m_comp, m_gfx, &m_fileIndex, &m_clipboardService, {
        [this]() { m_doubleCtrl.ResetState(); },
    });
    m_fileIndex.Start(1800, [this]() { m_quickSearch.NotifyIndexStatusChanged(); });
    m_doubleCtrl.Initialize(hInst, [this]() { ToggleQuickSearch(); });

    m_desktopWidgets.SetProviderStore(&m_providerStore);
    m_widgetGallery.SetProviderStore(&m_providerStore);
    m_desktopWidgets.Initialize(hInst, m_comp, m_gfx, m_weatherService, m_mediaSession, m_contextMenu, {
        [this](const std::wstring& id, float xDip, float yDip) {
            std::wstring movedStackId;
            for (auto& w : m_config.widgets) {
                if (w.id == id) {
                    w.x = xDip;
                    w.y = yDip;
                    movedStackId = w.stackId;
                    break;
                }
            }
            if (!movedStackId.empty()) {
                for (auto& w : m_config.widgets) {
                    if (w.stackId == movedStackId) {
                        w.x = xDip;
                        w.y = yDip;
                    }
                }
            }
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this](const std::wstring& srcId, const std::wstring& dstId) {
            // 将拖拽源小组件合并进目标小组件的堆叠组 (Widget Stack)
            std::wstring targetStack;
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
        [this]() {
            float dpi = m_dpiScale;
            HMONITOR mon = ResolveActiveCursorMonitor(dpi);
            m_widgetGallery.Show(true, mon, dpi, m_theme);
        },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 2); },
        [this](const std::wstring& note) {
            m_config.quickNote = note;
            SaveConfigSync(m_config);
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
            widget_layout::AutoArrangeWidgets(m_config.widgets, wkL, wkT, wkR, wkB, true, 16.0f, 20.0f);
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
    }, &m_clipboardService);

    m_desktopBoxes.Initialize(hInst, m_comp, m_gfx, m_contextMenu, {
        [this](const std::vector<DesktopBoxConfig>& boxes) {
            m_config.desktopBoxes = boxes;
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
        },
        [this]() { m_settings.Show(m_config, m_theme, m_dpiScale, 4); },
        [this]() {
            m_config.desktopBoxesEnabled = false;
            m_config.desktopBoxes.clear();
            SaveConfigSync(m_config);
            m_settings.SyncConfig(m_config);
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

    m_recycleBin.Register(m_renderHwnd, kRecycleMessage);
    RegisterExternalDropTarget();

    ShowWindow(m_renderHwnd, SW_SHOWNOACTIVATE);
    ShowWindow(m_inputHwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
    RebuildVisuals();
    ApplySuiteModules();
    ApplyTaskbarMode();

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
    // 监听 Windows 节能模式与电源计划切换，插拔电源或开关节能模式时瞬间热切换毛玻璃、清透降级态与三端电池状态（杜绝变黑！）
    m_powerNotify = RegisterPowerSettingNotification(m_renderHwnd, &GUID_POWER_SAVING_STATUS,
                                                     DEVICE_NOTIFY_WINDOW_HANDLE);
    m_powerSchemeNotify = RegisterPowerSettingNotification(m_renderHwnd, &GUID_POWERSCHEME_PERSONALITY,
                                                           DEVICE_NOTIFY_WINDOW_HANDLE);
    // 监听锁屏 / 解锁会话切换，锁屏或解锁瞬间立即清空低级键盘钩子 Win 修饰键缓存，杜绝解锁后按 1-9 / 输入法选词误触 Dock！
    m_wtsRegistered = RegisterSessionChangeNotification(m_renderHwnd);
    // 开机自启动时严格恢复用户持久化的「隐藏桌面图标」偏好（含延迟重试防御 Explorer 桌面壳尚未就绪的竞态）
    if (m_config.hideDesktopIcons) {
        if (!SystemControl::SetDesktopIconsVisible(false)) {
            m_desktopIconHideRetries = 30;
        } else {
            m_desktopIconHideRetries = 8;
        }
    }
    CreateTrayIcon();
    m_stopAudioPulseThread.store(false, std::memory_order_release);
    HWND audioTargetHwnd = m_renderHwnd;
    m_audioPulseThread = std::thread([this, audioTargetHwnd]() {
        const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!m_stopAudioPulseThread.load(std::memory_order_acquire)) {
            // 配合主输出静音快路径，100ms 采样几乎零 CPU 占用且绝不漏检微信/QQ 最短 140ms 提示音！
            for (int sl = 0; sl < 5 && !m_stopAudioPulseThread.load(std::memory_order_acquire); ++sl) {
                Sleep(20);
            }
            if (m_stopAudioPulseThread.load(std::memory_order_acquire)) break;
            if (m_gameModeActive.load(std::memory_order_acquire) ||
                m_fullscreenActive.load(std::memory_order_acquire)) {
                continue;
            }
            try {
                const auto pulsedPids = SystemAudio::PollBackgroundMessagingAudioPulses();
                for (DWORD pulsedPid : pulsedPids) {
                    if (pulsedPid != 0 && audioTargetHwnd && IsWindow(audioTargetHwnd)) {
                        PostMessageW(audioTargetHwnd, kAttentionPopupMessage, static_cast<WPARAM>(pulsedPid), 0);
                    }
                }
            } catch (...) {
            }
        }
        SystemAudio::ReleaseThreadAudioCache();
        if (SUCCEEDED(hrCo)) CoUninitialize();
    });
    Wake();
}

void DockWindow::AddWidgetFromGallery(const widget_gallery::WidgetDescriptor& descriptor,
                                      widget_gallery::WidgetSize size, bool toDesktop) {
    const std::wstring type(descriptor.typeId);
    const std::wstring sizeToken(widget_gallery::SizeToken(size));
    const std::wstring provider = (descriptor.providerId == L"macdock") ? L"" : std::wstring(descriptor.providerId);

    WidgetConfig wc;
    wc.type = type;
    wc.size = sizeToken;
    wc.provider = provider;
    wc.enabled = true;
    wc.id = type + L"_gallery_" + std::to_wstring(GetTickCount64());
    for (int suffix = 1; suffix < 1000; ++suffix) {
        bool clash = false;
        for (const auto& existing : (toDesktop ? m_config.widgets : m_config.panelWidgets)) {
            if (existing.id == wc.id) {
                clash = true;
                break;
            }
        }
        if (!clash) break;
        wc.id = type + L"_gallery_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(suffix);
    }

    if (toDesktop) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        float workR = 1920.0f, workT = 40.0f, workB = 980.0f;
        if (m_monitor && GetMonitorInfoW(m_monitor, &mi)) {
            workR = static_cast<float>(mi.rcWork.right - mi.rcMonitor.left) / m_dpiScale;
            workT = static_cast<float>(mi.rcWork.top - mi.rcMonitor.top) / m_dpiScale;
            workB = static_cast<float>(mi.rcWork.bottom - mi.rcMonitor.top) / m_dpiScale;
        }
        const auto dim = widget_layout::DimensionsFor(type, sizeToken);
        const float cascade = static_cast<float>(m_config.widgets.size() % 4) * 22.0f;
        wc.x = std::max(24.0f, workR - dim.width - 36.0f - cascade);
        wc.y = workT + 52.0f + cascade;
        wc.y = std::min(wc.y, std::max(workT + 40.0f, workB - dim.height - 60.0f));
        m_config.widgets.push_back(std::move(wc));
        SaveConfigSync(m_config);
        ApplySuiteModules();
        m_settings.SyncConfig(m_config);
        return;
    }

    m_config.panelWidgets.push_back(std::move(wc));
    SaveConfigSync(m_config);
    m_notificationCenter.SyncPanelWidgets();
    m_settings.SyncConfig(m_config);
}

void DockWindow::ReloadConfig(const DockConfig& config) {
    CancelDrag();
    m_contextMenu.Hide();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_stackPopup.Hide();
    m_spotlight.Hide();
    m_tooltip.HideImmediately();
    m_config = config;
    m_notificationCenter.SyncPanelWidgets();
    FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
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
    LOG(L"Handling D3D11/D2D device lost...");
    const bool settingsWasVisible = m_settings.IsVisible();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_stackPopup.Hide();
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
    m_secondaryDocks.clear();
    m_stageManager.ReleaseSurfaces();
    m_snapPopup.ReleaseSurfaces();
    m_genie.OnDeviceLost();
    m_settings.ReleaseSurfaces();
    m_iphoneMirror.ReleaseSurfaces();

    m_comp.ClearDeviceLost();
    m_gfx.Create();
    m_comp.SetRenderingDevice(m_gfx);
    m_plate.Redraw();
    m_effects.RebuildResources(m_dpiScale, m_theme);
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());
    m_launchpad.InvalidateGpuIcons();
    m_notificationCenter.InvalidateGpuResources();
    m_musicTitleFmt = nullptr;
    m_musicLyricFmt = nullptr;
    m_lastMusicSig.clear();
    for (auto& item : m_items) {
        if (item->kind != DockSlotKind::Separator) {
            UploadItemSurface(*item);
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
    if (m_draggedItem) UploadItemSurface(*m_draggedItem);
    ApplySuiteModules();
    if (settingsWasVisible) {
        if (m_settings.IsWindowMinimized()) {
            m_settings.Hide();
        } else {
            m_settings.Show(m_config, m_theme, m_dpiScale);
        }
    }
    m_wallpaperMgr.OnDisplayOrDeviceChanged();
    Wake();
}

void DockWindow::UpdateMonitorMetrics(HMONITOR preferredMonitor) {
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
    if (assign.mainDockMonitor) {
        m_monitor = assign.mainDockMonitor;
    } else {
        POINT anchor{0, 0};
        m_monitor = preferredMonitor ? preferredMonitor : MonitorFromPoint(anchor, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(m_monitor, &mi);

    UINT dpiX = 96;
    UINT dpiY = 96;
    if (FAILED(GetDpiForMonitor(m_monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
        dpiX = GetDpiForWindow(m_renderHwnd);
        if (dpiX == 0) dpiX = 96;
    }
    m_dpiScale = static_cast<float>(dpiX) / 96.0f;

    m_monitorLeftPx = mi.rcMonitor.left;
    m_monitorTopPx = mi.rcMonitor.top;
    m_monitorRightPx = mi.rcMonitor.right;
    m_monitorBottomPx = mi.rcMonitor.bottom;
    const int monW = std::max(320, m_monitorRightPx - m_monitorLeftPx);
    const int monH = std::max(240, m_monitorBottomPx - m_monitorTopPx);

    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    const float thickDip = ComputeContainerThicknessDip(m_config);
    const int thickPx = std::max(120, static_cast<int>(std::ceil(thickDip * m_dpiScale)));

    if (ori == DockOrientation::Bottom) {
        m_windowLeftPx = m_monitorLeftPx;
        m_windowWidthPx = monW;
        m_windowHeightPx = std::min(monH, thickPx);
        m_windowTopPx = m_monitorBottomPx - m_windowHeightPx;
    } else if (ori == DockOrientation::Top) {
        const int topMenuOffset =
            (m_config.menuBarEnabled && !m_config.menuBarAutoHide)
                ? (m_menuBar.HeightPx() > 0 ? m_menuBar.HeightPx()
                                            : static_cast<int>(std::ceil(28.0f * m_dpiScale)))
                : 0;
        m_windowLeftPx = m_monitorLeftPx;
        m_windowWidthPx = monW;
        m_windowHeightPx = std::min(monH, thickPx);
        m_windowTopPx = m_monitorTopPx + topMenuOffset;
    } else if (ori == DockOrientation::Left) {
        m_windowLeftPx = m_monitorLeftPx;
        m_windowTopPx = m_monitorTopPx;
        m_windowWidthPx = std::min(monW, thickPx);
        m_windowHeightPx = monH;
    } else {
        m_windowWidthPx = std::min(monW, thickPx);
        m_windowLeftPx = m_monitorRightPx - m_windowWidthPx;
        m_windowTopPx = m_monitorTopPx;
        m_windowHeightPx = monH;
    }

    m_containerDipW = static_cast<float>(m_windowWidthPx) / m_dpiScale;
    m_containerDipH = static_cast<float>(m_windowHeightPx) / m_dpiScale;

    SetWindowPos(m_renderHwnd, HWND_TOPMOST, m_windowLeftPx, m_windowTopPx, m_windowWidthPx,
                 m_windowHeightPx, SWP_NOACTIVATE);
    m_lastInputRectPx = {};
    m_dockForceLayoutPass = true;
}

void DockWindow::ApplyTaskbarMode() {
    const int reservePx = static_cast<int>(
        std::ceil((m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 4.0f) * m_dpiScale));
    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
    UINT edge = ABE_BOTTOM;
    if (ori == DockOrientation::Top) edge = ABE_TOP;
    else if (ori == DockOrientation::Left) edge = ABE_LEFT;
    else if (ori == DockOrientation::Right) edge = ABE_RIGHT;

    // 当开启「总是自动隐藏程序坞」或「窗口最大化时隐藏程序坞（含仅隐藏Dock / 双栏同隐）」时不强占边缘工作区，让软件最大化纵向铺满到底边！
    const bool effDockHideMax = dock_hide_logic::EffectiveDockHideOnMaximized(
        m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool effReserve = m_config.dockReserveWorkArea && !m_config.alwaysAutoHide && !effDockHideMax;
    const int menuReservePx = m_menuBar.IsOccupyingWorkArea() ? m_menuBar.ThicknessPx() : 0;
    const UINT menuEdge = m_menuBar.Edge();
    m_taskbar.Apply(ParseTaskbarMode(m_config.taskbarMode), effReserve, m_renderHwnd, m_monitor, reservePx,
                    edge, menuReservePx, menuEdge);
    if (effDockHideMax && m_renderHwnd) {
        // 释放底部工作区后延时 220ms 自动将已最大化窗口贴合新底边并复查隐藏态
        SetTimer(m_renderHwnd, kTimerRefitWorkArea, 220, nullptr);
    }
}

void DockWindow::ApplySuiteModules(uint32_t mask) {
    const bool effMenuReserveTop = dock_hide_logic::EffectiveMenuBarReserveOnMaximized(
        m_config.menuBarReserveTop, m_config.hideOnMaximized, m_config.dockHideOnMaximized);
    const bool menuOccupyingTop = m_config.menuBarEnabled && !m_config.menuBarAutoHide &&
                                  !m_config.hideOnMaximized && (m_config.menuBarPosition == L"top");
    if ((mask & kSuiteIsland) != 0) {
        m_islandProcess.SyncState(m_config.dynamicIslandEnabled);
    }

    if ((mask & kSuiteMenuBar) != 0) {
        m_menuBar.Configure(m_config.menuBarEnabled, effMenuReserveTop,
                            m_monitor, m_dpiScale, m_theme, m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps,
                            m_config.menuBarOpacity, m_config.menuBarAutoHide, m_config.menuBarStyle,
                            m_config.menuBarHiddenItems, m_config.menuBarScale, m_config.menuBarPosition);
        // 若独立灵动岛位于屏幕顶部居中，向主屏 Finder 栏同步避让半宽，防止窄屏/大缩放下「前往」按钮右侧被灵动岛遮裁！
        // UX-20：不再依赖刚 PostMessage 后的异步窗口位置竞态；若灵动岛已启用且非明确停靠于底栏上方，直接计算避让半宽
        float islandExclDip = 0.0f;
        if (m_config.dynamicIslandEnabled && m_config.menuBarPosition == L"top") {
            bool dockedAtBottom = false;
            if (HWND hIsl = FindWindowW(L"MacDockStandaloneIslandWindow", nullptr); hIsl && IsWindowVisible(hIsl)) {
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
    SyncMultiMonitorTopology();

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
        const auto sil = EvaluateCurrentNotifSilence(m_config, L"");
        m_notificationCenter.SetSilenceState(m_config.notificationDndEnabled, sil.quietHoursActive);
        m_notificationFeed.ConfigureNativeToastSuppression(
            m_config.suppressNativeToast, m_renderHwnd, kToastInterceptedMessage,
            m_gameModeActive ? false : m_config.relocateThirdPartyPopups, menuOccupyingTop,
            kAttentionPopupMessage, kWindowShakeAlertMessage);
    }
    if ((mask & kSuiteWallpaper) != 0) {
        m_wallpaperMgr.SetRotationSelection(m_config.wallpaperRotateSelectionCustom,
                                            m_config.wallpaperRotateSelectedIds);
        m_wallpaperMgr.Configure(m_config.wallpaperMode, m_config.wallpaperIndex, m_config.fixedWallpaperPath,
                                 m_config.wallpaperRotateMinutes, m_config.customWallpaperDir);
    }
    if ((mask & kSuiteHotkeys) != 0) {
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::Launchpad, m_config.launchpadHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::Spotlight, m_config.spotlightHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::MissionControl, m_config.missionControlHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::ToggleStageManager, m_config.stageManagerHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::ControlCenter, m_config.controlCenterHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::NotificationCenter, m_config.notificationCenterHotkey);
        m_hotkeys.ConfigureActionHotkey(HotkeyAction::ToggleTaskbar, m_config.toggleTaskbarHotkey);
        m_hotkeys.SetSnapHotkeysEnabled(m_gameModeActive ? false : m_config.enableSnapHotkeys);
        m_hotkeys.SetWinDigitSwitchEnabled(m_gameModeActive ? false : m_config.enableWinDigitHotkeys);
        m_hotkeys.SetMouseSideButtonSnapEnabled(m_gameModeActive ? false : m_config.enableMouseSideSnap);
        m_hotkeys.SetHotkeysEnabled(m_gameModeActive ? false : m_config.enableGlobalHotkeys);
        m_hotkeys.SetHotCornersEnabled(m_gameModeActive ? false : m_config.enableHotCorners);
        m_hotkeys.ConfigureStageSwitcher(m_gameModeActive ? false : m_config.replaceAltTabWithStage,
                                         m_config.stageSwitcherHotkey);
        m_doubleCtrl.SetGameModeSuspended(m_gameModeActive);
        const bool useDoubleCtrlMode =
            m_config.enableDoubleCtrlSearch &&
            (m_config.quickSearchHotkey.empty() || m_config.quickSearchHotkey == L"double_ctrl");
        m_doubleCtrl.SetEnabled(m_gameModeActive ? false : useDoubleCtrlMode);
        m_hotkeys.ConfigureQuickSearchHotkey(
            m_gameModeActive ? false : (m_config.enableDoubleCtrlSearch && !useDoubleCtrlMode),
            m_config.quickSearchHotkey);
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

void DockWindow::ApplyLiveConfig(const DockConfig& updated, bool persist) {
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
                                 (updated.minimizeToAppIcon != m_config.minimizeToAppIcon);
    const bool taskbarChanged = (updated.taskbarMode != m_config.taskbarMode) ||
                                (updated.dockReserveWorkArea != m_config.dockReserveWorkArea) ||
                                (updated.alwaysAutoHide != m_config.alwaysAutoHide) ||
                                (updated.hideOnMaximized != m_config.hideOnMaximized) ||
                                (updated.dockHideOnMaximized != m_config.dockHideOnMaximized) ||
                                (updated.menuBarEnabled != m_config.menuBarEnabled) ||
                                (updated.menuBarAutoHide != m_config.menuBarAutoHide) ||
                                (updated.menuBarReserveTop != m_config.menuBarReserveTop) ||
                                (updated.menuBarPosition != m_config.menuBarPosition) ||
                                (std::fabs(updated.menuBarScale - m_config.menuBarScale) > 0.005f) ||
                                (std::fabs(updated.bottomMargin - m_config.bottomMargin) > 0.05f);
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
    const bool plateChanged = (std::fabs(updated.iconSize - m_config.iconSize) > 0.01f) ||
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
    uint32_t suiteMask = 0;
    const bool menuBarChanged = (updated.menuBarEnabled != m_config.menuBarEnabled) ||
                                (updated.menuBarAutoHide != m_config.menuBarAutoHide) ||
                                (updated.hideOnMaximized != m_config.hideOnMaximized) ||
                                (updated.dockHideOnMaximized != m_config.dockHideOnMaximized) ||
                                (updated.menuBarReserveTop != m_config.menuBarReserveTop) ||
                                (updated.menuBarPosition != m_config.menuBarPosition) ||
                                (std::fabs(updated.menuBarScale - m_config.menuBarScale) > 0.005f);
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

    if (structuralChanged) {
        m_config = updated;
        if (persist) SaveConfigSync(m_config);
        ReloadConfig(m_config);
        m_launchpad.SyncConfig(m_config, m_theme);
        return;
    }

    m_config = updated;
    if (gameAppsChanged) {
        FullscreenDetector::SetCustomGameExecutables(m_config.gameModeApps);
    }
    m_genie.SetDurationSec(m_config.genieDurationSec);
    m_iphoneMirror.SyncConfig(m_config);
    if (menuStyleOnly && m_config.menuBarEnabled) {
        m_menuBar.SetBarStyle(m_config.menuBarStyle);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SetBarStyle(m_config.menuBarStyle);
        }
    }
    if (menuOpacityOnly && m_config.menuBarEnabled) {
        m_menuBar.SetOpacity(m_config.menuBarOpacity);
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->SetOpacity(m_config.menuBarOpacity);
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
            for (auto& sd : m_secondaryDocks) {
                if (sd) sd->UpdateConfigAndTheme(m_config, m_theme, QuerySecondaryTopMenuReservePx(sd->Monitor()));
            }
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
    if (persist && (suiteMask & kSuiteIsland) != 0) {
        SaveConfigSync(m_config);
    }
    // 关键顺序修复：必须先更新菜单栏/灵动岛等模块状态（使 m_menuBar.IsOccupyingTopWorkArea() 反映最新开关值），
    // 再更新底部 AppBar 与工作区，彻底根除顶部 28px 旧值残存引发的 ABN_POSCHANGED 死循环卡死！
    if (widgetStyleOnlyChanged && (suiteMask & kSuiteWidgets) == 0 && m_config.desktopWidgetsEnabled) {
        Theme widgetTheme = m_theme.ResolveDockStyle(m_config.dockTheme, m_config.dockTintStyle,
                                                     std::max(m_config.glassOpacity, 0.22f));
        widgetTheme.transparency = m_config.dockGlassEnabled && m_theme.transparency;
        m_desktopWidgets.ApplyTheme(widgetTheme, m_config.widgetTransparent, m_config.widgetOpacity,
                                    m_config.dockTheme == L"lume_liquid");
    }
    if (suiteMask != 0) ApplySuiteModules(suiteMask);
    // 性能优化：拖动滑块实时预览 (persist == false) 时不触发重型 ApplyTaskbarMode (AppBar + 全系统窗口遍历)，
    // 待松手 persist == true 时再一次性校准工作区，彻底消除滑块拖动卡顿！
    if (taskbarChanged || (persist && plateChanged && (m_config.dockReserveWorkArea || m_config.taskbarMode == L"appbar"))) {
        ApplyTaskbarMode();
    }
    if (unpinnedChanged) SyncRunningApps();
    if (hideChanged) CheckOcclusion();
    if (persist && (suiteMask & kSuiteIsland) == 0) {
        EnqueueConfigSave(m_config);
    }
    Wake();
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

    const int sz = 160;
    const float fSz = static_cast<float>(sz);
    if (!item.surface) {
        item.surface = m_comp.CreateDrawingSurface(sz, sz);
    } else {
        item.surface.Resize({sz, sz});
    }

    m_comp.Draw(item.surface, sz, sz, [&](ID2D1DeviceContext* ctx) {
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
    const float s = std::max(2.0f, m_dpiScale * 2.0f);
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
    const float s = m_dpiScale;

    if (minimalIcon) {
        const int sz = 160;
        if (!item.surface) item.surface = m_comp.CreateDrawingSurface(sz, sz);
        else item.surface.Resize({sz, sz});
        m_comp.Draw(item.surface, sz, sz, [&](ID2D1DeviceContext* ctx) {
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
            (snap.hasSession && !snap.title.empty()) ? snap.title : L"点击打开音乐软件";
        std::wstring line2;
        if (m_config.musicShowLyrics && !snap.currentLyric.empty()) {
            line2 = L"♪ " + snap.currentLyric;
        } else if (snap.hasSession && !snap.artist.empty()) {
            line2 = snap.artist;
        } else if (snap.hasSession && !snap.sourceApp.empty()) {
            line2 = snap.sourceApp;
        } else {
            line2 = L"右键可自由搭配胶囊材质与强调色";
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
    m_reflectionsLayer.Children().RemoveAll();
    m_itemsLayer.Children().RemoveAll();
    m_dragLayer.Children().RemoveAll();
    m_items.clear();
    m_musicTitleFmt = nullptr;
    m_musicLyricFmt = nullptr;
    m_lastMusicSig.clear();

    RebuildPlate();

    m_effects.RebuildResources(m_dpiScale, m_theme);
    m_tooltip.RebuildResources(m_dpiScale, m_theme, m_plate.HostBackdrop(), m_plate.BackdropSupported());

    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);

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
            return IconExtractor::ExtractFileImage(it->second, extractPx);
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
            IconBitmap trashBmp = loadModCustomIcon(L"trash");
            if (trashBmp.Empty()) {
                trashBmp = m_config.useMacSystemIcons
                               ? MacAppIcons::Render(
                                     hasTrash ? MacSystemIconKind::TrashFull : MacSystemIconKind::TrashEmpty,
                                     extractPx)
                               : IconExtractor::ExtractStock(hasTrash ? SIID_RECYCLERFULL : SIID_RECYCLER,
                                                             extractPx);
            }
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
        const int drawPx = mathx::Clamp(
            static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 96, 256);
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

void DockWindow::RefreshTrashIcon(bool hasItems) {
    const int extractPx = mathx::Clamp(
        static_cast<int>(std::ceil(m_config.iconSize * m_config.magnification * m_dpiScale)), 128, 256);

    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Trash) {
            item->bitmap =
                m_config.useMacSystemIcons
                    ? MacAppIcons::Render(hasItems ? MacSystemIconKind::TrashFull : MacSystemIconKind::TrashEmpty,
                                          extractPx)
                    : IconExtractor::ExtractStock(hasItems ? SIID_RECYCLERFULL : SIID_RECYCLER, extractPx);
            UploadItemSurface(*item);
            SyncSecondaryDockSlots();
            Wake();
            break;
        }
    }
}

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

    auto matchPinned = [&](ItemEntry& item) {
        const bool wasRunning = item.running;
        item.windows.clear();
        item.pids.clear();
        bool hasFg = false;

        for (size_t t = 0; t < tracked.size(); ++t) {
            const auto& app = tracked[t];
            if (AppResolver::Matches(item.identity, app.exePathLower, app.aumidLower, app.displayName)) {
                claimed[t] = true;
                if (app.HasForeground()) hasFg = true;
                item.windows.insert(item.windows.end(), app.windows.begin(), app.windows.end());
                for (DWORD pid : app.pids) {
                    if (std::find(item.pids.begin(), item.pids.end(), pid) == item.pids.end()) {
                        item.pids.push_back(pid);
                    }
                }
            }
        }

        const bool isWeChat =
            (item.identity.canonicalKey == L"wechat" || item.identity.exeNameLower == L"weixin.exe" ||
             item.identity.exeNameLower == L"wechat.exe");
        const HWND fgNow = GetForegroundWindow();
        if (hasFg && item.needsAttention) {
            bool shouldClear = false;
            if (item.lastAttentionHwnd != nullptr) {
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
            } else if (!isWeChat) {
                shouldClear = true;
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
            const bool allowParen = IsMessagingOrMailIdentity(item.identity);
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
        item.backgroundAlive = !item.running && IsBackgroundTrayAliveForIdentity(item.identity);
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
        std::unordered_map<std::wstring, std::wstring> dedupAliasToPrimaryKey;
        for (size_t t = 0; t < tracked.size(); ++t) {
            const auto& app = tracked[t];
            if (!m_config.showRunningUnpinned && !isAlwaysVisibleGameApp(app)) continue;
            if (claimed[t] || m_suppressedRecentKeys.count(app.key) > 0) continue;
            if (minDecisions[t].suppressRecentDuplicate) continue;
            std::wstring dedupAlias;
            if (!app.isBrowserPwa) {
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
                auto aliasIt = dedupAliasToPrimaryKey.find(dedupAlias);
                if (aliasIt != dedupAliasToPrimaryKey.end()) {
                    // 合并同一未固定应用被拆分的多个 TrackedApp 窗口，彻底消灭双 Recent 重复图标
                    auto& primary = mergedUnpinnedStorage[aliasIt->second];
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
                dedupAliasToPrimaryKey.emplace(dedupAlias, app.key);
            }
            activeUnpinned.emplace(app.key, &insIt->second);
            orderedUnpinned.push_back(&insIt->second);
        }
    }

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

        auto it = activeUnpinned.find(item->recentKey);
        const bool hasWin = (it != activeUnpinned.end());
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
        auto it = activeUnpinned.find(item->recentKey);
        const bool wasRunning = item->running;
        if (it != activeUnpinned.end()) {
            item->windows = it->second->windows;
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

    for (const TrackedApp* app : orderedUnpinned) {
        if (existingKeys.count(app->key) > 0) continue;

        DockItemConfig cfg;
        cfg.name = app->displayName;
        cfg.target = !app->aumid.empty() ? (L"shell:AppsFolder\\" + app->aumid) : app->exePath;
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
    if (!m_config.stageManagerEnabled && !m_config.minimizeToAppIcon) {
        for (size_t t = 0; t < tracked.size(); ++t) {
            if (!minDecisions[t].createMinimizedTiles) continue;
            const auto& app = tracked[t];
            if (m_suppressedRecentKeys.count(app.key) > 0) continue;
            for (const auto& w : app.windows) {
                if (w.minimized && w.hwnd && IsWindow(w.hwnd) && IsIconic(w.hwnd)) {
                    activeMinimized.emplace(w.hwnd, std::make_pair(&app, &w));
                    orderedMinimized.push_back(w.hwnd);
                    if (orderedMinimized.size() >= 6) break;
                }
            }
            if (orderedMinimized.size() >= 6) break;
        }
    }

    std::unordered_set<HWND> existingMin;
    for (size_t i = m_items.size(); i > 0; --i) {
        auto& item = m_items[i - 1];
        if (item->kind != DockSlotKind::Minimized) continue;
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
        cfg.target = !app->aumid.empty() ? (L"shell:AppsFolder\\" + app->aumid) : app->exePath;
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
                                        HWND targetHwnd, const std::wstring& sessionHint) {
    if (appName.empty() && appId.empty()) return;
    if (EvaluateCurrentNotifSilence(m_config, appName, appId).suppressDockAttention) {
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
        if (m_config.islandWeChatAlert) {
            const std::wstring dispName = appName.empty() ? appId : appName;
            std::wstring normKey = AppResolver::CanonicalAppKey(appId);
            if (normKey.empty()) normKey = AppResolver::CanonicalAppKey(matchedExePath);
            if (normKey.empty()) normKey = AppResolver::CanonicalAppKey(dispName);
            IslandHubService::WriteIslandLiveEventJson(
                L"im", !normKey.empty() ? normKey : (appId.empty() ? dispName : appId), dispName,
                matchedExePath.empty() ? appId : matchedExePath,
                dispName + L"新消息",
                sessionHint.empty() ? L"点击灵动岛查看最新消息" : sessionHint,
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

    // 1. 优先响应 MacDock 自有协议跳转或 Toast 携带的协议 URI / HTTPS 链接
    if (!item.launchUri.empty()) {
        clearMatchingAttention(nullptr);
        if (item.launchUri == L"macdock://updates") {
            m_settings.Show(m_config, m_theme, m_dpiScale, 7);
            return;
        }
        if (item.launchUri == L"macdock://bugs") {
            m_settings.Show(m_config, m_theme, m_dpiScale, 9);
            return;
        }
        if (item.launchUri.rfind(L"macdock://settings", 0) == 0) {
            m_settings.Show(m_config, m_theme, m_dpiScale, 0);
            return;
        }
        if (Launcher::Launch(item.launchUri)) {
            return;
        }
    }

    // 2. 已绑定的真实消息窗口（过滤掉早已销毁的 Toast 气泡或内部托盘窗）
    if (item.targetHwnd != 0) {
        HWND target = reinterpret_cast<HWND>(item.targetHwnd);
        if (IsWindow(target) && IsWindowVisible(target)) {
            wchar_t cls[96]{};
            wchar_t ttl[160]{};
            GetClassNameW(target, cls, ARRAYSIZE(cls));
            InternalGetWindowText(target, ttl, ARRAYSIZE(ttl));
            if (!notif_layout::IsInternalTrayOrAuxiliaryWindow(cls, ttl, true)) {
                clearMatchingAttention(target);
                Launcher::ActivateWindow(target);
                return;
            }
        }
    }

    const std::wstring sessionHint = notif_layout::ExtractWeChatSessionHint(item.title);

    auto pickBestTrackedWindow = [&](const std::vector<TrackedWindow>& wins, bool isWeChat) -> HWND {
        HWND bestHwnd = nullptr;
        HWND mainHwnd = nullptr;
        for (const auto& w : wins) {
            if (!w.hwnd || !IsWindow(w.hwnd) || !IsWindowVisible(w.hwnd)) continue;
            if (!bestHwnd) bestHwnd = w.hwnd;
            if (!sessionHint.empty() && w.title.find(sessionHint) != std::wstring::npos) {
                return w.hwnd;
            }
            if (isWeChat && !mainHwnd) {
                wchar_t cls[96]{};
                GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
                if (dock_sync::IsWeChatMainWindowCandidate(cls, w.title)) {
                    mainHwnd = w.hwnd;
                }
            }
        }
        return mainHwnd ? mainHwnd : bestHwnd;
    };

    // 3. 在底部 Dock 已固定/近期应用槽位中查找并聚焦现有窗口或唤醒托盘主窗
    for (auto& entryPtr : m_items) {
        if (!entryPtr || (entryPtr->kind != DockSlotKind::Pinned && entryPtr->kind != DockSlotKind::Recent)) {
            continue;
        }
        if (!AppResolver::MatchesNotificationApp(entryPtr->identity, item.appName, item.appId)) continue;
        ClearAttentionForItem(*entryPtr);
        const bool isWeChat =
            (entryPtr->identity.canonicalKey == L"wechat" ||
             entryPtr->identity.exeNameLower == L"weixin.exe" ||
             entryPtr->identity.exeNameLower == L"wechat.exe");
        if (!entryPtr->windows.empty()) {
            if (HWND bestHwnd = pickBestTrackedWindow(entryPtr->windows, isWeChat)) {
                // 若微信主窗口被收起在托盘且没有匹配具体子会话，优先唤醒主窗口而非只切到一个独立聊天窗
                if (isWeChat && sessionHint.empty()) {
                    wchar_t cls[96]{};
                    wchar_t ttl[160]{};
                    GetClassNameW(bestHwnd, cls, ARRAYSIZE(cls));
                    InternalGetWindowText(bestHwnd, ttl, ARRAYSIZE(ttl));
                    if (!dock_sync::IsWeChatMainWindowCandidate(cls, ttl) &&
                        TryWakeBackgroundTrayApp(*entryPtr)) {
                        return;
                    }
                }
                if (Launcher::ActivateWindow(bestHwnd)) return;
            }
        }
        if (TryWakeBackgroundTrayApp(*entryPtr)) {
            return;
        }
    }

    // 4. 在全局运行窗口列表 WindowTracker 中查找未固定在 Dock 的现有应用窗口
    for (const auto& app : m_windowTracker.Apps()) {
        const auto ident = AppResolver::ResolveConfigTarget(app.exePath, app.displayName);
        const bool aumidMatch =
            (!item.appId.empty() && !app.aumidLower.empty() &&
             AppResolver::NormalizeLower(item.appId) == app.aumidLower);
        if (!aumidMatch && !AppResolver::MatchesNotificationApp(ident, item.appName, item.appId)) continue;
        const bool isWeChat =
            (ident.canonicalKey == L"wechat" || ident.exeNameLower == L"weixin.exe" ||
             ident.exeNameLower == L"wechat.exe");
        if (HWND bestHwnd = pickBestTrackedWindow(app.windows, isWeChat)) {
            clearMatchingAttention(bestHwnd);
            if (Launcher::ActivateWindow(bestHwnd)) return;
        }
    }

    // 5. 查找收起在系统托盘后台运行的对应程序并安全唤醒
    auto tryWakeTrayList = [&](const std::vector<BackgroundTrayApp>& list) {
        for (const auto& bg : list) {
            const auto ident = AppResolver::ResolveConfigTarget(bg.exePath, bg.name);
            if (AppResolver::MatchesNotificationApp(ident, item.appName, item.appId)) {
                clearMatchingAttention(nullptr);
                if (TrayBridge::ActivateOrLaunchBackgroundApp(bg)) return true;
            }
        }
        return false;
    };
    if (tryWakeTrayList(m_menuBar.BackgroundApps()) || tryWakeTrayList(TrayBridge::GetCachedBackgroundApps())) {
        return;
    }

    // 6. 直接按 appId / 系统协议 / 通知正文 URL 启动目标应用或打开链接，行为与 Windows 原生通知点击一致
    clearMatchingAttention(nullptr);
    if (!item.appId.empty()) {
        const std::wstring idLow = AppResolver::NormalizeLower(item.appId);
        if (idLow.find(L"windowsupdate") != std::wstring::npos) {
            Launcher::Launch(L"ms-settings:windowsupdate");
            return;
        }
        if (idLow.find(L"securityandmaintenance") != std::wstring::npos ||
            idLow.find(L"windowsdefender") != std::wstring::npos) {
            Launcher::Launch(L"windowsdefender:");
            return;
        }
        if (idLow.find(L"screensketch") != std::wstring::npos) {
            Launcher::Launch(L"ms-screenclip:");
            return;
        }
        if (idLow.find(L"systemsettings") != std::wstring::npos) {
            Launcher::Launch(L"ms-settings:");
            return;
        }
        if (idLow == L"windows.explorer" || idLow == L"explorer") {
            Launcher::Launch(L"shell:MyComputerFolder");
            return;
        }
        if (item.appId.find(L'\\') != std::wstring::npos ||
            idLow.find(L".exe") != std::wstring::npos) {
            if (Launcher::Launch(item.appId)) return;
        }
        if (item.appId.find(L'!') != std::wstring::npos ||
            item.appId.find(L'.') != std::wstring::npos) {
            if (Launcher::Launch(L"shell:AppsFolder\\" + item.appId)) return;
        }
    }

    std::wstring fallbackUrl = notif_layout::ExtractHttpUrlFromText(item.body);
    if (fallbackUrl.empty()) fallbackUrl = notif_layout::ExtractHttpUrlFromText(item.title);
    if (!fallbackUrl.empty()) {
        Launcher::Launch(fallbackUrl);
    }
}

void DockWindow::ClearAttentionForHwndOrPid(HWND hwnd, DWORD pid) {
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
                const int cnt = notif_layout::ExtractUnreadCountFromText(wTitle, true);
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

void DockWindow::TriggerAttentionForHwndOrPid(HWND hwnd, DWORD pid, bool isShake) {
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
        // 彻底拦截不可见的后台托盘消息回调窗（如微信 WxTrayIconMessageWindow、Clash tray_icon_app）及右键菜单弹窗；
        // 但若为最小化到托盘的具名主窗/聊天窗（非托盘/辅助类且标题非空）触发 HSHELL_FLASH，仍放行以防漏报微信消息！
        const bool visibleNow = (IsWindowVisible(hwnd) != FALSE);
        const bool isAuxEvenIfVisible = notif_layout::IsInternalTrayOrAuxiliaryWindow(cls, wTitle, true);
        if (isAuxEvenIfVisible || (!visibleNow && wTitle[0] == L'\0')) {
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
                cleanSession != L"Weixin") {
                ptr->lastAttentionSession = cleanSession;
            }
        }
        const uint64_t nowTick = GetTickCount64();
        if (nowTick - ptr->nextAttentionBounceTickMs < 2000) continue;
        ptr->nextAttentionBounceTickMs = nowTick;

        ptr->unreadCount = std::clamp(ptr->unreadCount + 1, 1, 99999);
        ptr->needsAttention = true;
        ptr->badgeOpacity.target = 1.0f;
        UpdateItemUnreadBadgeSurface(*ptr);
        SyncSecondaryDockSlots();
        // 每次来新消息（冷却窗口外）均触发轻巧 2 次弹跳提醒并持久保留右上角数字角标！
        if (m_config.attentionBounce && m_config.enableBounce) {
            ptr->bouncesRemaining = std::max(ptr->bouncesRemaining, 2);
            if (ptr->bounceElapsed < 0.0f) ptr->bounceElapsed = 0.0f;
        }
        if (m_config.islandWeChatAlert && !sentIslandEvent) {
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
    if (m_config.islandWeChatAlert && !sentIslandEvent && !exeLower.empty() &&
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
                    winAlert.id = (nowMs << 12) ^ (key & 0xFFFull);
                    winAlert.targetHwnd = validWindowTarget ? reinterpret_cast<uintptr_t>(hwnd) : 0;
                    winAlert.exePath = exeLower;
                    FILETIME ft{};
                    GetSystemTimeAsFileTime(&ft);
                    winAlert.arrivalFileTime =
                        static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
                    if (isWeChatWin) {
                        winAlert.appId = L"wechat";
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
    if (!mbApps.empty()) return matchesList(mbApps);
    return matchesList(TrayBridge::GetCachedBackgroundApps());
}

bool DockWindow::TryWakeBackgroundTrayApp(const ItemEntry& item) {
    auto tryWakeFrom = [&](const std::vector<BackgroundTrayApp>& list) {
        for (const auto& bg : list) {
            if (AppResolver::MatchesTrayApp(item.identity, bg.exePath, bg.name, bg.pinKey)) {
                if (TrayBridge::ActivateOrLaunchBackgroundApp(bg)) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto& mbApps = m_menuBar.BackgroundApps();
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
        const auto sil = EvaluateCurrentNotifSilence(m_config, banner.appName, banner.appId, banner.exePath);
        if (sil.suppressBanner) {
            m_menuBar.RefreshStatus();
            continue;
        }
        const int hint = std::max(notif_layout::ExtractUnreadCountFromText(banner.title, false),
                                  notif_layout::ExtractUnreadCountFromText(banner.body, false));
        const std::wstring sessionHint = notif_layout::ExtractWeChatSessionHint(banner.title);
        TriggerAttentionForApp(banner.appName, banner.appId, hint,
                               reinterpret_cast<HWND>(banner.targetHwnd), sessionHint);
        if (m_config.showNotificationBanners) {
            m_notificationCenter.ShowBanner(banner, m_monitor, m_dpiScale, m_theme);
        }
        m_menuBar.RefreshStatus();
    }
}

void DockWindow::PollBackgroundFeeds() {
    ++m_bgPollTick;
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
            upg.title = L"已无缝升级至最新 MacDock";
            upg.body = L"点击此通知即可打开 MacDock 偏好设置查看新特性。";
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
        const auto sil = EvaluateCurrentNotifSilence(m_config, L"");
        m_notificationCenter.SetSilenceState(m_config.notificationDndEnabled, sil.quietHoursActive);
    }

    // 2. 媒体与低延迟同步歌词（每 260ms 刷新）；通讯软件新消息音频脉冲已下沉至独立 120ms MTA 线程（UI 主线程 0ms 开销，且不漏检短促提示音！）
    if (m_config.showDockMusic && !pauseDistractions && !genieActive) {
        m_mediaSession.RequestRefresh();
        if (!dockAnimBusy) {
            RefreshMusicSlotIfChanged();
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
                TriggerAttentionForApp(L"微信", L"wechat", hubSnap.wechatUnreadHint);
            } else if (alert.kind == IslandHubAlert::Kind::NewEmail) {
                TriggerAttentionForApp(L"邮件", L"mail", hubSnap.unreadEmails);
            }
            SystemNotificationItem hubNotif;
            hubNotif.appName = (alert.kind == IslandHubAlert::Kind::WeChatMessage)
                                   ? L"微信"
                                   : ((alert.kind == IslandHubAlert::Kind::NewEmail) ? L"新邮件提醒" : L"MacDock 提醒");
            hubNotif.title = alert.title;
            hubNotif.body = alert.body;
            const auto hubSil = EvaluateCurrentNotifSilence(m_config, hubNotif.appName);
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
            m_lastMonitorTopologySig = topoSig;
            UpdateMonitorMetrics(m_monitor);
            SyncMultiMonitorTopology();
            CheckOcclusion();
            Wake();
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
                SaveConfigSync(m_config);
                if (m_settings.IsVisible()) m_settings.SyncConfig(m_config);
            }
        }
    }

    // 5. 低频空闲态前台快照缓存（前台切换已由 kTimerSnapCache 350ms 即时补拍，此处仅每 ~4.8s 兜底，内部 15s 静态去重）
    if (m_config.enableMinimizeAnim && !genieActive && !stageFlying && !pauseDistractions &&
        !dockHoverOrAnimBusy && !m_launchpad.IsVisible() && (m_bgPollTick % 12 == 0)) {
        if (HWND fg = m_windowTracker.ForegroundWindow()) {
            m_genie.CacheWindowSnapshot(fg);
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
        m_notificationFeed.RequestRefresh();
    }
    DispatchPendingNotifications();
}

void DockWindow::CheckOcclusion() {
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
        m_gameModeActive = wantGameMode;
        perf_state::SetFullscreenOrGameActive(m_gameModeActive || m_fullscreenActive);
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
            m_notificationCenter.HideBannerImmediate();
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

    // Item 4：仅在全屏游戏模式下禁用底边触边唤出；普通全屏应用（浏览器 F11 / 全屏办公 / 播放器）允许触边滑出 Dock 切换应用或退出全屏！
    const bool suppressDockEdgeInput = m_gameModeActive;
    const bool hideInputWhileFullRetracted =
        m_config.hideOnFullscreen && effectiveFullscreen && !m_revealState.revealActive &&
        !m_revealState.revealPending && (m_hideProgress.value > 0.72f);
    if (suppressDockEdgeInput || hideInputWhileFullRetracted) {
        if (suppressDockEdgeInput) {
            m_revealState = {};
            m_pointerInside = false;
        }
        if (m_inputHwnd && IsWindowVisible(m_inputHwnd)) {
            ShowWindow(m_inputHwnd, SW_HIDE);
        }
    } else if (m_inputHwnd) {
        if (!IsWindowVisible(m_inputHwnd)) {
            if (m_renderHwnd) {
                SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
            SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            m_lastInputRectPx = {};
            m_dockForceLayoutPass = true;
            m_taskbar.RefreshEdgeGuardOrder();
            Wake();
        } else if (effectiveFullscreen && m_revealState.revealActive) {
            // 普通全屏应用内滑出 Dock 时，主动确保渲染窗与输入窗压在 WS_EX_TOPMOST 全屏窗之上
            if (m_renderHwnd) {
                SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            }
            SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
        } else if (m_occludedHide && !m_revealState.revealActive) {
            // 确保隐藏态底边输入条永远压在 Edge 最大化窗口与 m_guardHwnd 之上！
            SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            m_taskbar.RefreshEdgeGuardOrder();
        } else if (!m_occludedHide && !effectiveFullscreen && !m_contextMenu.IsVisible() &&
                   !m_preview.IsVisible() && !m_musicPopup.IsVisible() && !m_trayPopup.IsVisible() &&
                   !m_stackPopup.IsVisible()) {
            // 问题 1 修复：关闭自动隐藏且放大倍率=1.00 时，若外层其他置顶窗或 m_guardHwnd 压到 m_inputHwnd 上方，
            // 仅在检测到 Z 序被抢占时轻量化抬回 HWND_TOPMOST（零无谓闪烁），保证 Dock 任何时刻点击 100% 即刻命中！
            HWND prevWnd = GetWindow(m_inputHwnd, GW_HWNDPREV);
            if (prevWnd) {
                DWORD prevPid = 0;
                GetWindowThreadProcessId(prevWnd, &prevPid);
                wchar_t prevCls[64]{};
                GetClassNameW(prevWnd, prevCls, ARRAYSIZE(prevCls));
                const bool prevIsGuard = (wcscmp(prevCls, L"MacDockTaskbarEdgeGuard") == 0);
                if (prevIsGuard || prevPid != GetCurrentProcessId()) {
                    SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
                    m_taskbar.RefreshEdgeGuardOrder();
                }
            }
        }
    }

    // 退出全屏顺序修复：先恢复顶部菜单栏 AppBar 再恢复底部 TaskbarController，避免二者互抢工作区导致顶部预留丢失！
    if (effectiveFullscreen) {
        m_taskbar.SetFullscreenPaused(true);
        m_menuBar.SetFullscreenHidden(true);
    } else {
        m_menuBar.SetFullscreenHidden(false);
        m_taskbar.SetFullscreenPaused(false);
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
        if (keepMenuOnMax && (m_bgPollTick % 6 == 0) && m_monitor) {
            MONITORINFO miChk{sizeof(miChk)};
            if (GetMonitorInfoW(m_monitor, &miChk)) {
                if (miChk.rcWork.top < miChk.rcMonitor.top + m_menuBar.HeightPx() - 1) {
                    ApplyTaskbarMode();
                } else if (st.topBarOverlapped) {
                    TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
                }
            }
        }
    }

    // 副屏菜单栏各自独立检测该屏幕全屏与最大化状态，副屏全屏/最大化时仅隐藏该副屏顶栏，绝不影响主屏办公！
    for (auto& sb : m_secondaryMenuBars) {
        if (!sb || !sb->IsEnabled()) continue;
        HMONITOR smon = sb->Monitor();
        if (!smon && sb->Hwnd()) smon = MonitorFromWindow(sb->Hwnd(), MONITOR_DEFAULTTONULL);
        const int secTopBarPx = (sb->Position() == L"top") ? sb->HeightPx() : 0;
        const OcclusionState secSt =
            smon ? FullscreenDetector::Detect(smon, RECT{0, 0, 1, 1}, false, effDockHideMax,
                                              secTopBarPx)
                 : OcclusionState{};
        const bool secFull = secSt.fullscreen || (m_config.gameModeAutoDetect && secSt.gameMode);
        sb->SetFullscreenHidden(secFull);
        const bool secKeepMenuOnMax = effMenuReserveTop && (sb->Position() == L"top");
        sb->SetMaximizedAutoHide(dock_hide_logic::ShouldAutoHideMenuBarForState(
            false, m_config.hideOnMaximized, secSt.hasMaximized,
            (sb->Position() == L"top" && secSt.topBarOverlapped), secKeepMenuOnMax));
        if (!secFull && !sb->EffectiveAutoHide()) {
            sb->EnsureTopmostAboveNormalWindows();
            if (secKeepMenuOnMax && secSt.topBarOverlapped && (m_bgPollTick % 6 == 0) && smon) {
                TaskbarController::RefitMaximizedWindowsToWorkArea(smon);
            }
        }
    }

    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->CheckOcclusion(m_config.gameModeAutoDetect);
    }

    const bool wantHide = dock_hide_logic::ShouldHideDockForState(
        m_config.alwaysAutoHide, m_config.hideOnFullscreen, effDockHideMax, m_config.smartHide,
        wantGameMode, effectiveFullscreen, st.hasMaximized, st.occluded);

    // 仅在主屏 Dock 处于隐藏可唤出态时开启 60ms 极轻量 GetCursorPos 边缘唤醒轮询（100% 免疫主屏 Edge 最大化 + Windows ZBID_SYSTEM_TOOLS 边带吞噬）
    const bool needEdgePoll = wantHide && !suppressDockEdgeInput && !m_revealState.revealActive;
    if (m_renderHwnd) {
        if (needEdgePoll) {
            SetTimer(m_renderHwnd, kTimerEdgeReveal, 60, nullptr);
        } else {
            KillTimer(m_renderHwnd, kTimerEdgeReveal);
        }
    }

    if (wantHide != m_occludedHide || effectiveFullscreen != m_fullscreenActive) {
        m_occludedHide = wantHide;
        m_fullscreenActive = effectiveFullscreen;
        perf_state::SetFullscreenOrGameActive(m_gameModeActive || m_fullscreenActive);
        if (!wantHide) {
            m_revealState = {};
            m_dockForceLayoutPass = true;
            if (!effectiveFullscreen && m_renderHwnd) {
                SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                if (m_inputHwnd) {
                    SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    m_lastInputRectPx = {};
                }
            }
        } else if (m_dragPhase != DragPhase::Active && !m_extDropActive && m_pressedIndex < 0) {
            // 刚进入最大化/遮挡自动隐藏态时立即清理残留 reveal 态并核验真实光标位置，防止遗留 m_pointerInside 卡住不收起
            m_revealState = {};
            POINT curPt{};
            if (GetCursorPos(&curPt) && !PtInRect(&dockVisualRect, curPt)) {
                m_pointerInside = false;
                m_trackingLeave = false;
            }
            m_dockForceLayoutPass = true;
        }
        LOG(L"DockWindow: occludedHide=%d (max=%d[%s] occ=%d[%s] full=%d smart=%d dockHideMax=%d hideBothMax=%d always=%d dockRc=[%ld,%ld,%ld,%ld])",
            m_occludedHide ? 1 : 0, st.hasMaximized ? 1 : 0, st.maximizedReason.c_str(),
            st.occluded ? 1 : 0, st.occludedReason.c_str(), effectiveFullscreen ? 1 : 0,
            m_config.smartHide ? 1 : 0, m_config.dockHideOnMaximized ? 1 : 0,
            m_config.hideOnMaximized ? 1 : 0, m_config.alwaysAutoHide ? 1 : 0,
            dockRect.left, dockRect.top, dockRect.right, dockRect.bottom);
        Wake();
    } else if (wantHide && m_occludedHide && m_dragPhase != DragPhase::Active && !m_extDropActive &&
               m_pressedIndex < 0 && !m_contextMenu.IsVisibleFor(ContextMenuSource::Dock) &&
               !m_preview.IsVisible() && !m_musicPopup.IsVisible() && !m_trayPopup.IsDockAnchored() &&
               !m_stackPopup.IsVisible()) {
        // 持续处于隐藏态时若因外部窗口抢焦丢失 WM_MOUSELEAVE 导致 m_pointerInside 残留，立刻清理并唤醒收回动画
        if (m_pointerInside) {
            POINT curPt{};
            if (GetCursorPos(&curPt) && !PtInRect(&dockVisualRect, curPt)) {
                m_pointerInside = false;
                m_trackingLeave = false;
                Wake();
            }
        }
    }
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
        [this](ControlPanelMode mode, int anchorX) { ToggleControlPanel(mode, anchorX); },
        [this]() { ToggleNotificationCenter(); },
        [this]() { ToggleSpotlight(); },
        [this]() { ToggleLaunchpad(); },
        [this]() { ToggleMissionControl(); },
        [this]() { ToggleStageManager(); },
        [this]() { ToggleDesktopBoxes(); },
        [this]() { ToggleDesktopIcons(); },
        [this]() { ToggleNativeTaskbarTemporary(); },
        [this](int ax, int ay) { ToggleTrayPopupAt(ax, ay, true, DockTrayPopupWindow::AnchorSource::MenuBar); },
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
            // 工单 #134：英雄联盟游戏对局窗等虚拟托盘项直接一键前置/恢复（无论当前是最小化还是被大厅/浏览器遮挡）
            if (bg.isVirtualGameWindow && bg.mainHwnd && IsWindow(bg.mainHwnd)) {
                RestoreOrActivateWindow(bg.mainHwnd, 0, 0, nullptr, bg.pinKey);
                return true;
            }
            // 若该后台托盘对应的应用窗口当前正最小化在程序坞中，直接走单次神奇沙漏恢复（零二次弹窗）
            const std::wstring bgExeLow = AppResolver::NormalizeLower(bg.exePath);
            const std::wstring bgFnLow =
                bgExeLow.empty() ? std::wstring{}
                                 : AppResolver::NormalizeLower(std::filesystem::path(bgExeLow).filename().wstring());
            const bool isGameTrayItem =
                (bg.pinKey == L"leagueoflegends_game" || game_logic::IsLolGameExecutable(bgExeLow));
            auto matchWin = [&](HWND h) -> bool {
                if (!h || !IsWindow(h) || !IsWindowVisible(h)) return false;
                if (!isGameTrayItem && !IsIconic(h)) return false;
                if (bg.pid != 0) {
                    DWORD wpid = 0;
                    GetWindowThreadProcessId(h, &wpid);
                    if (wpid == bg.pid) return true;
                }
                return false;
            };
            for (const auto& app : m_windowTracker.Apps()) {
                bool appMatches = false;
                if (isGameTrayItem && app.key == L"canon:leagueoflegends_game") {
                    appMatches = true;
                } else if (bg.pid != 0 && std::find(app.pids.begin(), app.pids.end(), bg.pid) != app.pids.end()) {
                    appMatches = true;
                } else if (!bgExeLow.empty() && !app.exePathLower.empty() &&
                           (app.exePathLower == bgExeLow ||
                            (!bgFnLow.empty() &&
                             AppResolver::NormalizeLower(std::filesystem::path(app.exePathLower).filename().wstring()) ==
                                 bgFnLow))) {
                    appMatches = true;
                }
                for (const auto& w : app.windows) {
                    if (matchWin(w.hwnd) ||
                        (appMatches && w.hwnd && IsWindow(w.hwnd) && (isGameTrayItem || IsIconic(w.hwnd)))) {
                        RestoreOrActivateWindow(w.hwnd, 0, 0, nullptr, app.key);
                        return true;
                    }
                }
            }
            return false;
        },
        [this](HWND hwnd) {
            if (hwnd && IsWindow(hwnd)) RestoreOrActivateWindow(hwnd);
        },
        [this]() {
            m_islandProcess.Stop();
            m_iphoneMirror.StopEngine();
            m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0, 0);
            m_hotkeys.DisableAll();
            m_stageManager.RestoreAllManagedWindows();
            for (auto& sd : m_secondaryDocks) {
                if (sd) sd->Shutdown();
            }
            m_secondaryDocks.clear();
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->Shutdown();
            }
            m_secondaryMenuBars.clear();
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

void DockWindow::SyncMultiMonitorTopology() {
    if (!m_hInst || !m_renderHwnd) return;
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

    // 1. 多显示器 Finder 菜单栏：除主菜单栏所在屏幕外，其余所有扩展屏幕均独立常驻一条 Finder 菜单栏！
    if (!m_config.menuBarEnabled || assign.extraMenuBarMonitors.empty()) {
        for (auto& sb : m_secondaryMenuBars) {
            if (sb) sb->Shutdown();
        }
        m_secondaryMenuBars.clear();
    } else {
        while (m_secondaryMenuBars.size() > assign.extraMenuBarMonitors.size()) {
            if (m_secondaryMenuBars.back()) m_secondaryMenuBars.back()->Shutdown();
            m_secondaryMenuBars.pop_back();
        }
        while (m_secondaryMenuBars.size() < assign.extraMenuBarMonitors.size()) {
            auto bar = std::make_unique<MenuBarWindow>();
            bar->Initialize(m_hInst, m_comp, m_gfx, m_contextMenu, MakeMenuBarCallbacks());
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
            m_secondaryMenuBars[i]->Configure(
                true,
                dock_hide_logic::EffectiveMenuBarReserveOnMaximized(
                    m_config.menuBarReserveTop, m_config.hideOnMaximized, m_config.dockHideOnMaximized),
                extMon, extDpi, m_theme,
                m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps, m_config.menuBarOpacity,
                m_config.menuBarAutoHide, m_config.menuBarStyle, m_config.menuBarHiddenItems,
                m_config.menuBarScale, m_config.menuBarPosition);
            m_secondaryMenuBars[i]->SetCenterExclusion(0.0f);
            m_secondaryMenuBars[i]->SetActiveAppName(fgApp);
        }
    }

    // 2. 多显示器程序坞（"all" 主副屏同时显示模式下为每个副屏建立独立毛玻璃程序坞，0 跳屏、0 重排！）
    if (assign.secondaryDockMonitors.empty()) {
        for (auto& sd : m_secondaryDocks) {
            if (sd) sd->Shutdown();
        }
        m_secondaryDocks.clear();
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
            for (auto& sd : m_secondaryDocks) {
                if (sd) sd->Shutdown();
            }
            m_secondaryDocks.clear();
            for (HMONITOR secMon : assign.secondaryDockMonitors) {
                auto sd = std::make_unique<SecondaryDockWindow>();
                sd->Initialize(m_hInst, m_comp, m_gfx, secMon, m_config, m_theme,
                               {
                                   [this](size_t slotIdx, int cx, int ay, HMONITOR mon) {
                                       HandleSlotLeftClick(slotIdx, cx, ay, mon);
                                   },
                                   [this](size_t slotIdx, HMONITOR mon) {
                                       if (slotIdx < m_items.size()) {
                                           auto& it = *m_items[slotIdx];
                                           if ((it.kind == DockSlotKind::Pinned || it.kind == DockSlotKind::Recent) &&
                                               !it.config.target.empty()) {
                                               Launcher::Launch(it.config.target, it.config.args, mon, it.config.name);
                                               if (m_config.enableBounce) {
                                                   it.bouncesRemaining = 1;
                                                   it.bounceElapsed = 0.0f;
                                                   Wake();
                                               }
                                           }
                                       }
                                   },
                                   [this](size_t slotIdx, int sx, int sy) {
                                       ShowItemContextMenu(slotIdx, sx, sy);
                                   },
                                   [this](int sx, int sy) { ShowGlobalContextMenu(sx, sy); },
                                   [this](POINT pt, const std::vector<std::wstring>& paths, int hitSlotIdx,
                                          HMONITOR secMon) {
                                       if (paths.empty()) return;
                                       const int trashIdx = FindTrashIndex();
                                       if (trashIdx >= 0 && hitSlotIdx == trashIdx) {
                                           Launcher::MoveFilesToRecycleBin(paths, m_renderHwnd);
                                           return;
                                       }
                                       auto isLaunchableShortcut = [](const std::wstring& p) {
                                           const std::wstring low = AppResolver::NormalizeLower(p);
                                           auto endsWith = [&](const wchar_t* ext) {
                                               const size_t n = wcslen(ext);
                                               return low.size() >= n && low.compare(low.size() - n, n, ext) == 0;
                                           };
                                           return endsWith(L".exe") || endsWith(L".lnk") || endsWith(L".url") ||
                                                  endsWith(L".bat") || endsWith(L".cmd") || endsWith(L".appref-ms");
                                       };
                                       bool allApps = true;
                                       for (const auto& p : paths) {
                                           if (!isLaunchableShortcut(p)) { allApps = false; break; }
                                       }
                                       if (!allApps && hitSlotIdx >= 0 &&
                                           static_cast<size_t>(hitSlotIdx) < m_items.size()) {
                                           auto& targetItem = *m_items[static_cast<size_t>(hitSlotIdx)];
                                           if ((targetItem.kind == DockSlotKind::Pinned ||
                                                targetItem.kind == DockSlotKind::Recent) &&
                                               !targetItem.config.target.empty() &&
                                               !IsExistingDirectoryPath(targetItem.config.target)) {
                                               if (Launcher::OpenFilesWithApp(targetItem.config.target, paths, secMon)) {
                                                   if (m_config.enableBounce) {
                                                       targetItem.bouncesRemaining = 1;
                                                       targetItem.bounceElapsed = 0.0f;
                                                   }
                                                   Wake();
                                                   return;
                                               }
                                           }
                                       }
                                       HandleExternalDrop(pt, paths);
                                   },
                                   [this]() { Wake(); },
                               },
                               QuerySecondaryTopMenuReservePx(secMon));
                m_secondaryDocks.push_back(std::move(sd));
            }
        } else {
            for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
                const int secTopPx = QuerySecondaryTopMenuReservePx(assign.secondaryDockMonitors[i]);
                m_secondaryDocks[i]->UpdateConfigAndTheme(m_config, m_theme, secTopPx);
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
    std::vector<SecondaryDockSlotView> views;
    views.reserve(m_items.size());
    for (const auto& ptr : m_items) {
        if (!ptr) continue;
        SecondaryDockSlotView v;
        v.kind = ptr->kind;
        v.name = ptr->config.name;
        v.running = ptr->running;
        v.needsAttention = ptr->needsAttention;
        v.unreadCount = ptr->unreadCount;
        v.badgeWidthDip = ptr->badgeWidthDip;
        v.badgeHeightDip = ptr->badgeHeightDip;
        if (!vertical && ptr->kind == DockSlotKind::Music) {
            v.customWidthDip = CurrentMusicSlotWidthDip();
        } else if (!vertical && ptr->kind == DockSlotKind::Clock) {
            v.customWidthDip = CurrentClockSlotWidthDip();
        }
        v.iconSurface = ptr->surface;
        v.badgeSurface = ptr->badgeSurface;
        views.push_back(std::move(v));
    }
    for (auto& sd : m_secondaryDocks) {
        if (sd) sd->SyncSlots(views);
    }
}

void DockWindow::GetDockTargetScreenPointForHwnd(HWND hwnd, int& outScreenX, int& outScreenY) const {
    outScreenX = m_windowLeftPx +
                 static_cast<int>(std::lround((m_layout.plateX + m_layout.plateWidth * 0.5f) * m_dpiScale));
    outScreenY = m_windowTopPx +
                 static_cast<int>(std::lround((m_layout.plateY + m_layout.plateHeight * 0.5f) * m_dpiScale));

    if (!hwnd) return;
    for (size_t i = 0; i < m_items.size() && i < m_layout.items.size(); ++i) {
        if (m_items[i]->kind == DockSlotKind::Minimized && m_items[i]->minimizedHwnd == hwnd) {
            outScreenX = m_windowLeftPx + static_cast<int>(std::lround(m_layout.items[i].centerX * m_dpiScale));
            outScreenY = m_windowTopPx + static_cast<int>(std::lround(m_layout.items[i].centerY * m_dpiScale));
            return;
        }
        for (const auto& w : m_items[i]->windows) {
            if (w.hwnd == hwnd) {
                outScreenX = m_windowLeftPx + static_cast<int>(std::lround(m_layout.items[i].centerX * m_dpiScale));
                outScreenY = m_windowTopPx + static_cast<int>(std::lround(m_layout.items[i].centerY * m_dpiScale));
                return;
            }
        }
    }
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
bool ShouldBypassGenieMinimize(HWND hwnd, const std::wstring& appKey = L"") {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (game_logic::IsKnownGameWindowClass(cls)) return true;
    const auto rule = CompatRules::EvaluateHwnd(hwnd, appKey);
    if (rule.matched && rule.bypassGenieMinimize) return true;
    return IsQqProcessHwnd(hwnd, appKey);
}

// 反向吐出恢复守卫：优先查询外置热更新 compat_rules.json，精准保护易冲突的 QQ/TIM、拼多多、微信 Qt6、WPS、飞书、ChatGPT 与全屏游戏，
// 放行 Chrome / Edge / 资源管理器 / 系统设置 / 记事本 / 终端 / 编辑器等全部日常应用播放丝滑反向吐出动画！
bool ShouldBypassGenieRestore(HWND hwnd, const std::wstring& appKey = L"") {
    if (!hwnd || !IsWindow(hwnd)) return false;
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
    if (!hwnd || !IsWindow(hwnd)) return;
    if (ShouldBypassGenieMinimize(hwnd)) {
        Launcher::MinimizeWindow(hwnd);
        return;
    }
    int dstX = 0;
    int dstY = 0;
    GetDockTargetScreenPointForHwnd(hwnd, dstX, dstY);
    if (m_genie.MinimizeWindowWithGenie(hwnd, dstX, dstY, m_monitor)) {
        Wake();
    } else {
        Launcher::MinimizeWindow(hwnd);
    }
}

void DockWindow::RestoreOrActivateWindow(HWND hwnd, int anchorCenterX, int anchorEdgeY,
                                         HMONITOR clickMonitor, const std::wstring& appKey) {
    if (!hwnd || !IsWindow(hwnd)) return;

    // 开启台前调度时点击 Dock 图标 / 预览缩略图 / 最小化卡片，优先交由 StageManager::ActivateAppGroup
    // （支持按 TrackedApp::key / canonicalKey / HWND 全链路精准匹配）；若该窗口不在台前调度屏幕内则自动回退常规激活！
    if (m_config.stageManagerEnabled) {
        if (m_stageManager.ActivateAppGroup(appKey, false, false, hwnd)) {
            return;
        }
    }

    // BUG 5 + 工单 #134 + 需求 4 + v4.0.0 QQ 防线：
    // QQ NT/老版 QQ、微信 Qt6、游戏窗口、Electron/Chromium、UWP/MSIX、WPS 等硬件加速窗口
    // 跳过 DWMWA_TRANSITIONS_FORCEDISABLED + 顶层 D3D11 全窗遮罩恢复，直接走干净的 Launcher::ActivateWindow！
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
                realWinMon = MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST);
            }
        }
        const HMONITOR genieMon = clickMonitor ? clickMonitor : (realWinMon ? realWinMon : m_monitor);
        const bool crossMonitor = (clickMonitor != nullptr && realWinMon != nullptr && realWinMon != clickMonitor);
        if (!crossMonitor) {
            int srcX = anchorCenterX;
            int srcY = anchorEdgeY;
            if (srcX == 0 && srcY == 0) {
                GetDockTargetScreenPointForHwnd(hwnd, srcX, srcY);
            }
            if (m_genie.RestoreWindowWithGenie(hwnd, srcX, srcY, genieMon)) {
                Wake();
                return;
            }
        }
    }
    const HMONITOR targetMon = (clickMonitor && clickMonitor != m_monitor) ? clickMonitor : nullptr;
    Launcher::ActivateWindow(hwnd, targetMon);
}

void DockWindow::TriggerMinimizeTrailForSlot(size_t slotIndex, HWND hwnd) {
    if (!m_config.enableMinimizeAnim || slotIndex >= m_items.size() || slotIndex >= m_layout.items.size())
        return;
    const auto& l = m_layout.items[slotIndex];
    const int dstX = m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale));
    const int dstY = m_windowTopPx + static_cast<int>(std::lround(l.centerY * m_dpiScale));

    // 无论当前是否正在播其他动画，都进入 PlayGenieForMinimizedHwnd 以便抢救转存快照到 m_minimizedSnaps
    if (m_genie.PlayGenieForMinimizedHwnd(hwnd, dstX, dstY, m_monitor)) {
        Wake();
        return;
    }

    // 修复图2半透明巨大图标重叠 Bug：不再在相邻图标上方绘制 1.55x 半透明残影，改为目标槽位轻巧轻弹一次反馈！
    if (m_config.enableBounce) {
        auto& item = *m_items[slotIndex];
        item.bouncesRemaining = 1;
        item.bounceElapsed = 0.0f;
        Wake();
    }
}

void DockWindow::TriggerMinimizeTrailForHwnd(HWND hwnd) {
    if (!hwnd) return;
    // 台前调度自动收起非活跃窗口，或游戏/QQ 窗口，不触发 Genie 跨进程动画
    if (m_stageManager.WasRecentlyMinimizedByStage(hwnd)) return;
    if (ShouldBypassGenieMinimize(hwnd)) return;

    for (size_t i = 0; i < m_items.size(); ++i) {
        for (const auto& w : m_items[i]->windows) {
            if (w.hwnd == hwnd) {
                TriggerMinimizeTrailForSlot(i, hwnd);
                return;
            }
        }
    }
    int dstX = 0;
    int dstY = 0;
    GetDockTargetScreenPointForHwnd(hwnd, dstX, dstY);
    if (m_genie.PlayGenieForMinimizedHwnd(hwnd, dstX, dstY, m_monitor)) {
        Wake();
    }
}

void DockWindow::DismissPreview(bool suppressUntilLeave) {
    if (suppressUntilLeave) {
        if (m_previewShownIdx >= 0) m_previewSuppressedSlot = m_previewShownIdx;
        else if (m_previewCandidateIdx >= 0) m_previewSuppressedSlot = m_previewCandidateIdx;
        else if (m_pressedIndex >= 0) m_previewSuppressedSlot = m_pressedIndex;
    } else {
        m_previewSuppressedSlot = -1;
    }
    m_preview.Hide();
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

    if (m_previewSuppressedSlot >= 0 && hoverIdx != m_previewSuppressedSlot) {
        m_previewSuppressedSlot = -1;
    }

    const bool validRunning = (hoverIdx >= 0 && hoverIdx != m_previewSuppressedSlot &&
                               static_cast<size_t>(hoverIdx) < m_items.size() &&
                               static_cast<size_t>(hoverIdx) < m_layout.items.size() &&
                               !m_items[hoverIdx]->windows.empty());

    if (validRunning) {
        m_previewGraceSec = 0.0f;
        if (hoverIdx == m_previewShownIdx && m_preview.IsVisible()) return;
        if (hoverIdx != m_previewCandidateIdx) {
            m_previewCandidateIdx = hoverIdx;
            m_previewHoverSec = 0.0f;
        } else {
            m_previewHoverSec += dt;
            if (m_previewHoverSec >= 0.26f) {
                const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
                const int sideMode = (ori == DockOrientation::Top) ? 1
                                   : (ori == DockOrientation::Left) ? 2
                                   : (ori == DockOrientation::Right) ? 3 : 0;
                const auto& item = *m_items[hoverIdx];
                const auto& l = m_layout.items[hoverIdx];
                const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                                  : (ori == DockOrientation::Right) ? l.x : l.centerX;
                const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                                  : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
                const int anchorX = m_windowLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
                const int anchorY = m_windowTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
                m_tooltip.HideImmediately();
                m_musicPopup.Hide();
                m_preview.Show(item.config.name, item.windows, anchorX, anchorY, m_theme, m_dpiScale, sideMode);
                m_previewShownIdx = hoverIdx;
            }
        }
    } else {
        m_previewCandidateIdx = -1;
        m_previewHoverSec = 0.0f;
        if (m_preview.IsVisible() && !m_preview.IsPointerOver()) {
            m_previewGraceSec += dt;
            if (m_previewGraceSec >= 0.22f) {
                m_preview.Hide();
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
        m_musicHoverSec = 0.0f;
        m_musicGraceSec = 0.0f;
        return;
    }

    const bool overMusic = (hoverIdx >= 0 && static_cast<size_t>(hoverIdx) < m_items.size() &&
                            static_cast<size_t>(hoverIdx) < m_layout.items.size() &&
                            m_items[hoverIdx]->kind == DockSlotKind::Music);

    if (overMusic) {
        m_musicGraceSec = 0.0f;
        if (m_musicPopup.IsVisible()) return;
        m_musicHoverSec += dt;
        if (m_musicHoverSec >= 0.16f) {
            const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
            const int sideMode = (ori == DockOrientation::Top) ? 1
                               : (ori == DockOrientation::Left) ? 2
                               : (ori == DockOrientation::Right) ? 3 : 0;
            const auto& l = m_layout.items[hoverIdx];
            const float axDip = (ori == DockOrientation::Left) ? (l.x + l.width)
                              : (ori == DockOrientation::Right) ? l.x : l.centerX;
            const float ayDip = (ori == DockOrientation::Top) ? (l.y + l.height)
                              : (ori == DockOrientation::Bottom) ? l.y : l.centerY;
            const int anchorX = m_windowLeftPx + static_cast<int>(std::lround(axDip * m_dpiScale));
            const int anchorY = m_windowTopPx + static_cast<int>(std::lround(ayDip * m_dpiScale));
            m_tooltip.HideImmediately();
            m_preview.Hide();
            m_musicPopup.Show(anchorX, anchorY, m_theme, m_dpiScale, sideMode);
        }
    } else {
        m_musicHoverSec = 0.0f;
        if (m_musicPopup.IsVisible() && !m_musicPopup.IsPointerOver()) {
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
    while (idx < m_items.size() && m_items[idx]->kind == DockSlotKind::Launchpad) ++idx;
    return idx;
}

size_t DockWindow::PinnedCount() const {
    size_t cnt = 0;
    for (size_t i = FirstPinnedIndex(); i < m_items.size(); ++i) {
        if (m_items[i]->kind == DockSlotKind::Pinned) ++cnt;
        else break;
    }
    return cnt;
}

int DockWindow::FindRightAnchorIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (IsRightAnchorSlot(m_items[i]->kind)) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindTrashIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i]->kind == DockSlotKind::Trash) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindMusicIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i]->kind == DockSlotKind::Music) return static_cast<int>(i);
    }
    return -1;
}

int DockWindow::FindTrayIndex() const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i]->kind == DockSlotKind::Tray) return static_cast<int>(i);
    }
    return -1;
}

void DockWindow::BeginDragFrom(size_t index, float dipX, float dipY) {
    if (m_dragPhase == DragPhase::Active || m_draggedItem) {
        CancelDrag();
    }
    if (index >= m_items.size() || !IsDraggableSlot(m_items[index]->kind)) return;
    if (index >= m_layout.items.size()) return;

    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();
    m_trayPopup.Hide();
    m_stackPopup.Hide();
    m_contextMenu.Hide();
    const auto& l = m_layout.items[index];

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

void DockWindow::UpdateDrag(float dipX, float dipY) {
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
    Wake();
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
        if (m_items[i]->kind == kind) {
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
    if (WallpaperManager::ImportArchiveOrImage(fileBuf, imported) && imported > 0) {
        m_wallpaperMgr.SetNotifyTarget(m_renderHwnd, kUpdateCheckMessage);
    m_wallpaperMgr.RefreshCatalog(m_config.customWallpaperDir);
        const int total = static_cast<int>(m_wallpaperMgr.Count());
        if (total > 0) {
            const int applyIdx = std::max(0, total - imported);
            m_wallpaperMgr.ApplyByIndex(applyIdx);
            m_config.wallpaperIndex = applyIdx;
            m_config.fixedWallpaperPath = m_wallpaperMgr.CurrentWallpaperPath();
            if (m_config.wallpaperMode == L"off") m_config.wallpaperMode = L"fixed";
            SaveConfigSync(m_config);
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

    m_config.moduleCustomIcons[moduleId] = fileBuf;
    SaveConfigSync(m_config);
    ReloadConfig(m_config);
}

void DockWindow::ClearModuleCustomIcon(const std::wstring& moduleId) {
    if (m_config.moduleCustomIcons.erase(moduleId) > 0) {
        SaveConfigSync(m_config);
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
    cbs.onDrop = [this](POINT pt, const std::vector<std::wstring>& paths) {
        HandleExternalDrop(pt, paths);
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
        if (m_inputHwnd) RevokeDragDrop(m_inputHwnd);
        m_dropTarget->Release();
        m_dropTarget = nullptr;
    }
}

DWORD DockWindow::HandleExternalDragOver(POINT screenPt, const std::vector<std::wstring>& paths) {
    if (paths.empty()) return DROPEFFECT_NONE;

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

    auto isLaunchableShortcut = [](const std::wstring& p) {
        const std::wstring low = AppResolver::NormalizeLower(p);
        auto endsWith = [&](const wchar_t* ext) {
            const size_t n = wcslen(ext);
            return low.size() >= n && low.compare(low.size() - n, n, ext) == 0;
        };
        return endsWith(L".exe") || endsWith(L".lnk") || endsWith(L".url") ||
               endsWith(L".bat") || endsWith(L".cmd") || endsWith(L".appref-ms");
    };
    bool allApps = true;
    for (const auto& p : paths) {
        if (!isLaunchableShortcut(p)) {
            allApps = false;
            break;
        }
    }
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
    int hit = DockLayout::HitTest(m_layout, dipX, dipY);
    // 拖拽普通文件时放宽边缘吸附热区，避免在图标边缘稍微偏移就落空误把文件固定到 Dock 上
    if (hit < 0 && !allApps && !m_layout.items.empty()) {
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

    const int trashIdx = FindTrashIndex();
    if (trashIdx >= 0 && hit == trashIdx) {
        m_extDropOverTrash = true;
        m_extDropTargetAppIdx = -1;
        m_extDropTargetAppPtr = nullptr;
        m_extDropHoverAppIdx = -1;
        m_extDropHoverStartMs = 0;
        m_insertGapSlot = -1;
        m_insertGapWidth.target = 0.0f;
        Wake();
        return DROPEFFECT_MOVE;
    }

    m_extDropOverTrash = false;
    if (!allApps && isDroppableOpenTarget(hit)) {
        m_extDropTargetAppIdx = hit;
        m_extDropTargetAppPtr = m_items[static_cast<size_t>(hit)].get();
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
                if (w.hwnd && IsWindow(w.hwnd) && IsWindowVisible(w.hwnd)) {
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
    m_extDropTargetAppPtr = nullptr;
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
    m_extDropTargetAppPtr = nullptr;
    m_extDropHoverAppIdx = -1;
    m_extDropHoverActivatedIdx = -1;
    m_extDropHoverStartMs = 0;
    m_pointerInside = false;
    m_insertGapWidth.target = 0.0f;
    m_insertGapSlot = -1;
    Wake();
}

void DockWindow::HandleExternalDrop(POINT screenPt, const std::vector<std::wstring>& paths) {
    bool dropToTrash = m_extDropOverTrash;
    int dropTargetAppIdx = m_extDropTargetAppIdx;
    const ItemEntry* dropTargetAppPtr = m_extDropTargetAppPtr;
    const int firstPin = static_cast<int>(FirstPinnedIndex());
    const int maxPin = firstPin + static_cast<int>(PinnedCount());
    int insertAt = maxPin;

    auto isLaunchableShortcut = [](const std::wstring& p) {
        const std::wstring low = AppResolver::NormalizeLower(p);
        auto endsWith = [&](const wchar_t* ext) {
            const size_t n = wcslen(ext);
            return low.size() >= n && low.compare(low.size() - n, n, ext) == 0;
        };
        return endsWith(L".exe") || endsWith(L".lnk") || endsWith(L".url") ||
               endsWith(L".bat") || endsWith(L".cmd") || endsWith(L".appref-ms");
    };
    bool allApps = !paths.empty();
    for (const auto& p : paths) {
        if (!isLaunchableShortcut(p)) {
            allApps = false;
            break;
        }
    }

    bool resolvedOleTarget = false;
    if (m_extDropActive && dropTargetAppIdx >= 0) {
        int matchedIdx = -1;
        if (dropTargetAppPtr != nullptr) {
            for (size_t i = 0; i < m_items.size(); ++i) {
                if (m_items[i].get() == dropTargetAppPtr) {
                    matchedIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        if (matchedIdx >= 0 &&
            (m_items[static_cast<size_t>(matchedIdx)]->kind == DockSlotKind::Pinned ||
             m_items[static_cast<size_t>(matchedIdx)]->kind == DockSlotKind::Recent) &&
            !m_items[static_cast<size_t>(matchedIdx)]->config.target.empty() &&
            !IsExistingDirectoryPath(m_items[static_cast<size_t>(matchedIdx)]->config.target)) {
            dropTargetAppIdx = matchedIdx;
            resolvedOleTarget = true;
        } else {
            dropTargetAppIdx = -1;
        }
    }
    if (resolvedOleTarget) {
        // OLE 悬停已校验并锁定目标应用图标
    } else if (m_extDropActive && m_insertGapSlot >= 0 && dropTargetAppPtr == nullptr) {
        insertAt = std::clamp(m_insertGapSlot, firstPin, maxPin);
    } else {
        // WM_DROPFILES（含跨级提权拖入）根据松手坐标精准判断回收站、目标 App 打开或固定插入位置
        const float dipX = static_cast<float>(screenPt.x - m_windowLeftPx) / m_dpiScale;
        const float dipY = static_cast<float>(screenPt.y - m_windowTopPx) / m_dpiScale;
        const bool onMainDock = (dipX >= -24.0f && dipX <= m_containerDipW + 24.0f &&
                                 dipY >= -24.0f && dipY <= m_containerDipH + 24.0f);
        if (onMainDock) {
            const bool vertical = DockLayout::IsVertical(DockLayout::ParseOrientation(m_config.dockPosition));
            int hit = DockLayout::HitTest(m_layout, dipX, dipY);
            if (hit < 0 && !allApps && !m_layout.items.empty()) {
                const float maxDist = std::max(34.0f, m_config.iconSize * 0.72f);
                float bestDist = maxDist;
                for (size_t i = 0; i < m_layout.items.size() && i < m_items.size(); ++i) {
                    if (!m_items[i] || m_items[i]->kind == DockSlotKind::Separator) continue;
                    const auto& lay = m_layout.items[i];
                    const float dAxis = vertical ? std::fabs(dipY - lay.centerY) : std::fabs(dipX - lay.centerX);
                    const float dCross = vertical ? std::fabs(dipX - lay.centerX) : std::fabs(dipY - lay.centerY);
                    if (dAxis < bestDist && dCross <= std::max(lay.width, lay.height) * 0.95f + 24.0f) {
                        bestDist = dAxis;
                        hit = static_cast<int>(i);
                    }
                }
            }
            const int trashIdx = FindTrashIndex();
            if (trashIdx >= 0 && hit == trashIdx) {
                dropToTrash = true;
            } else if (!allApps && hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                       m_items[static_cast<size_t>(hit)] &&
                       (m_items[static_cast<size_t>(hit)]->kind == DockSlotKind::Pinned ||
                        m_items[static_cast<size_t>(hit)]->kind == DockSlotKind::Recent) &&
                       !m_items[static_cast<size_t>(hit)]->config.target.empty() &&
                       !IsExistingDirectoryPath(m_items[static_cast<size_t>(hit)]->config.target)) {
                dropTargetAppIdx = hit;
            } else {
                const int rawSlot = DockLayout::ComputeDragInsertSlot(m_layout, vertical ? dipY : dipX, PinnedCount());
                insertAt = std::clamp(rawSlot, firstPin, maxPin);
            }
        }
    }
    HandleExternalDragLeave();

    if (paths.empty()) return;

    if (dropToTrash) {
        Launcher::MoveFilesToRecycleBin(paths, m_renderHwnd);
        return;
    }

    const bool hasSoftwareOrShortcut = dock_drop_logic::AnySoftwareOrShortcutDrop(paths);
    if (!hasSoftwareOrShortcut && dropTargetAppIdx >= 0 &&
        static_cast<size_t>(dropTargetAppIdx) < m_items.size() &&
        m_items[static_cast<size_t>(dropTargetAppIdx)]) {
        auto& targetItem = *m_items[static_cast<size_t>(dropTargetAppIdx)];
        if (Launcher::OpenFilesWithApp(targetItem.config.target, paths, m_monitor)) {
            if (m_config.enableBounce) {
                targetItem.bouncesRemaining = 1;
                targetItem.bounceElapsed = 0.0f;
            }
            Wake();
            return;
        }
    }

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
        m_items.insert(m_items.begin() + insertAt + offset, std::move(entry));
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
}

bool DockWindow::IsTargetPinned(const std::wstring& target) const {
    if (target.empty()) return false;
    const std::wstring lower = AppResolver::NormalizeLower(target);
    const std::wstring targetCanon = AppResolver::CanonicalAppKey(lower);
    std::wstring targetAumidLower;
    if (lower.rfind(L"shell:appsfolder\\", 0) == 0) {
        targetAumidLower = lower.substr(17);
    }
    const std::wstring targetStem = AppResolver::NormalizeLower(std::filesystem::path(lower).stem().wstring());

    // 极速 O(N) 纯内存匹配：零 COM / 零 Shell API / 零 .lnk 磁盘解析，彻底根治启动台翻页/开启动画卡顿！
    for (const auto& item : m_items) {
        if (item->kind != DockSlotKind::Pinned) continue;
        if (AppResolver::NormalizeLower(item->config.target) == lower) return true;
        const auto& id = item->identity;
        if (!id.targetPath.empty() && AppResolver::NormalizeLower(id.targetPath) == lower) return true;
        if (!id.exePathLower.empty() && id.exePathLower == lower) return true;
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
        if (m_items[i]->kind != DockSlotKind::Pinned) continue;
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

void DockWindow::UnpinItem(size_t index, bool withPuff, bool suppressRecent) {
    if (index >= m_items.size() || m_items[index]->kind != DockSlotKind::Pinned) return;
    (void)suppressRecent;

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
    for (auto& item : m_items) {
        if (item->kind == DockSlotKind::Pinned && item->config.target == pinnedTarget) {
            item->config.customIcon = fileBuf;
            item->bitmap = ExtractItemIcon(item->config, extractPx);
            UploadItemSurface(*item);
            SyncPinnedToConfig();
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
        {4, L"重新启动…", true, false, true, false},
        {5, L"关机…", true, false, true, false},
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
                if (MessageBoxW(nullptr, L"确定要立即重新启动电脑吗？请先保存未保存的工作。",
                                L"MacDock 电源中心",
                                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST) ==
                    IDYES) {
                    if (!SystemAudio::RestartSystem(&err)) reportPowerFailure(L"重新启动", err);
                }
                break;
            case 5:
                if (MessageBoxW(nullptr, L"确定要立即关闭电脑吗？请先保存未保存的工作。",
                                L"MacDock 电源中心",
                                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST) ==
                    IDYES) {
                    if (!SystemAudio::ShutdownSystem(&err)) reportPowerFailure(L"关机", err);
                }
                break;
        }
    });
}

void DockWindow::ShowItemContextMenu(size_t index, int anchorScreenX, int anchorScreenY) {
    if (index >= m_items.size()) return;
    const auto& item = *m_items[index];
    if (item.kind == DockSlotKind::Separator) return;

    m_tooltip.HideImmediately();
    m_preview.Hide();
    m_musicPopup.Hide();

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
        menu.push_back({kGlobalCmdSettings, L"音乐外观自由搭配设置…", true, false, false, false});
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
                                   m_stackPopup.Show(folder, title, anchorScreenX, anchorScreenY, m_theme,
                                                     m_dpiScale);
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
        menu.push_back({kMenuCmdRestoreApp, L"恢复窗口", true, false, false, false});
        menu.push_back({kMenuCmdMaximizeApp, L"最大化窗口", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdCloseApp, L"关闭窗口", true, false, true, false});
        m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
                           [this, targetHwnd, anchorScreenX, anchorScreenY](int id) {
                               if (!targetHwnd || !IsWindow(targetHwnd)) {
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
    const std::vector<TrackedWindow> winCopy = item.windows;
    const std::vector<DWORD> pidCopy = item.pids;
    const std::wstring recentKeyCopy = item.recentKey;
    const bool bgAliveCopy = item.backgroundAlive;

    bool anyMinimized = false;
    bool anyMaximized = false;
    bool anyNormalOrMax = false;
    if (!winCopy.empty()) {
        const size_t maxWins = std::min<size_t>(winCopy.size(), 6);
        for (size_t i = 0; i < maxWins; ++i) {
            const HWND wh = winCopy[i].hwnd;
            const bool isMin = winCopy[i].minimized || (wh && IsIconic(wh));
            const bool isMax = !isMin && (wh && IsZoomed(wh));
            if (isMin) anyMinimized = true;
            else {
                anyNormalOrMax = true;
                if (isMax) anyMaximized = true;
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
            if (matchWx || matchQn) {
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
    std::vector<DWORD> forceQuitPids = pidCopy;
    if (bgAliveCopy || forceQuitPids.empty()) {
        const auto allBg = TrayBridge::GetCachedBackgroundApps();
        for (const auto& bg : allBg) {
            if (bg.pid != 0 && AppResolver::MatchesTrayApp(identityCopy, bg.exePath, bg.name, bg.pinKey)) {
                if (std::find(forceQuitPids.begin(), forceQuitPids.end(), bg.pid) == forceQuitPids.end()) {
                    forceQuitPids.push_back(bg.pid);
                }
            }
        }
    }
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({9099, L"MacDock 偏好设置…", true, false, false, false});
    // 需求 6：将「强制退出」置于右键菜单最下方，贴合操作习惯
    if (!winCopy.empty() || bgAliveCopy) {
        const bool canForceQuit = !forceQuitPids.empty() || !winCopy.empty() || !identityCopy.exeNameLower.empty();
        menu.push_back(ContextMenuItem::Separator());
        menu.push_back({kMenuCmdForceQuit, L"强制退出", canForceQuit, false, true, false});
    }

    m_contextMenu.Show(
        anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale,
        [this, cfgCopy, kindCopy, winCopy, pidCopy, forceQuitPids, identityCopy, recentKeyCopy, anyMaximized,
         bgAliveCopy, hiddenMultiBg](int id) {
            if (id >= 1200 && id < 1200 + static_cast<int>(hiddenMultiBg.size())) {
                TrayBridge::ActivateOrLaunchBackgroundApp(hiddenMultiBg[id - 1200]);
                return;
            }
            if (id >= kMenuCmdWindowBase &&
                id < kMenuCmdWindowBase + static_cast<int>(winCopy.size())) {
                RestoreOrActivateWindow(winCopy[id - kMenuCmdWindowBase].hwnd, 0, 0, m_monitor,
                                        identityCopy.canonicalKey);
                return;
            }
            auto wakeTrayByIdentity = [&]() -> bool {
                auto tryFrom = [&](const std::vector<BackgroundTrayApp>& list) {
                    for (const auto& bg : list) {
                        if (AppResolver::MatchesTrayApp(identityCopy, bg.exePath, bg.name, bg.pinKey)) {
                            if (TrayBridge::ActivateOrLaunchBackgroundApp(bg)) return true;
                        }
                    }
                    return false;
                };
                const auto& mbApps = m_menuBar.BackgroundApps();
                if (!mbApps.empty() && tryFrom(mbApps)) return true;
                return tryFrom(TrayBridge::GetCachedBackgroundApps());
            };
            if (id == kMenuCmdOpen) {
                if (winCopy.empty() && bgAliveCopy && wakeTrayByIdentity()) {
                    return;
                }
                Launcher::Launch(cfgCopy.target, cfgCopy.args, m_monitor, cfgCopy.name);
            } else if (id == kMenuCmdRestoreApp) {
                bool restoredAny = false;
                for (const auto& w : winCopy) {
                    if (w.hwnd && IsWindow(w.hwnd)) {
                        RestoreOrActivateWindow(w.hwnd, 0, 0, m_monitor, identityCopy.canonicalKey);
                        restoredAny = true;
                        break;
                    }
                }
                if (!restoredAny) {
                    if (!wakeTrayByIdentity()) {
                        Launcher::Launch(cfgCopy.target, cfgCopy.args, m_monitor, cfgCopy.name);
                    }
                }
            } else if (id == kMenuCmdMinimizeApp) {
                for (const auto& w : winCopy) {
                    if (w.hwnd && IsWindow(w.hwnd) && !IsIconic(w.hwnd)) {
                        if (m_config.enableMinimizeAnim) {
                            MinimizeHwndToDockWithGenie(w.hwnd);
                        } else {
                            Launcher::MinimizeWindow(w.hwnd);
                        }
                        break;
                    }
                }
            } else if (id == kMenuCmdMaximizeApp) {
                for (const auto& w : winCopy) {
                    if (w.hwnd && IsWindow(w.hwnd)) {
                        ShowWindowAsync(w.hwnd, anyMaximized ? SW_RESTORE : SW_MAXIMIZE);
                        Launcher::ActivateWindow(w.hwnd);
                        break;
                    }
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
                std::vector<HWND> hs;
                for (const auto& w : winCopy) hs.push_back(w.hwnd);
                Launcher::CloseWindowsGracefully(hs);
                SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
            } else if (id == kMenuCmdForceQuit) {
                std::vector<HWND> hs;
                hs.reserve(winCopy.size());
                for (const auto& w : winCopy) {
                    if (w.hwnd && IsWindow(w.hwnd)) hs.push_back(w.hwnd);
                }
                std::wstring exeHint = identityCopy.exePathLower.empty() ? identityCopy.exeNameLower
                                                                         : identityCopy.exePathLower;
                HWND notifyHwnd = m_renderHwnd;
                std::thread([pids = forceQuitPids, hs = std::move(hs), exeHint = std::move(exeHint),
                             notifyHwnd]() {
                    struct CoInitGuard {
                        HRESULT hr;
                        CoInitGuard() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
                        ~CoInitGuard() {
                            if (SUCCEEDED(hr)) CoUninitialize();
                        }
                    } coGuard;
                    try {
                        Launcher::ForceQuitProcesses(pids, hs, exeHint);
                        // 立即刷新后台托盘缓存并通知主线程同步 Dock + 菜单栏托盘状态，彻底消除进程已死但红点/托盘残留
                        TrayBridge::EnumerateBackgroundApps(64, true);
                    } catch (...) {
                    }
                    if (notifyHwnd && IsWindow(notifyHwnd)) {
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
    if (anyRightHidden) {
        menu.push_back({kGlobalCmdRestoreRightMods, L"恢复右侧已隐藏的功能模块", true, false, false, false});
    }
    menu.insert(menu.end(), {
        ContextMenuItem::Separator(),
        {kGlobalCmdLaunchpad, L"启动台 (支持添加应用 / 批量回收站)", true, false, false, false},
        {kGlobalCmdQuickSearch, L"极速全盘搜索与智能剪贴板（双击 Ctrl）", true, false, false, false},
        {kGlobalCmdSpotlight, L"Spotlight 聚焦搜索与计算器", true, false, false, false},
        {kGlobalCmdDesktopBoxes, L"macOS 桌面文件夹收纳框", true, m_config.desktopBoxesEnabled, false, false},
        {kGlobalCmdStageManager, L"120Hz 3D 台前调度 (Stage Manager)", true, m_config.stageManagerEnabled,
         false, false},
        {kGlobalCmdMissionControl, L"调度中心 (Mission Control)", true, false, false, false},
        {kGlobalCmdControlCenter, L"液态玻璃控制中心", true, false, false, false},
        {kGlobalCmdNotifCenter, L"MacDock 通知中心", true, false, false, false},
        {kGlobalCmdDesktopIcons, L"显示桌面图标", true, SystemControl::AreDesktopIconsVisible(), false, false},
        {kGlobalCmdMenuBar, L"顶部 macOS 菜单栏（点击可关闭/开启）", true, m_config.menuBarEnabled, false, false},
        {kGlobalCmdDynamicIsland, L"灵动岛（内置独立小软件 · 与 Dock/Finder 零冲突）", true,
         m_config.dynamicIslandEnabled && m_islandProcess.IsRunning(), false, false},
        ContextMenuItem::Separator(),
        {kGlobalCmdTaskbarKeep, L"任务栏：恢复并保留原生任务栏", true, mode == TaskbarMode::Keep, false, false},
        {kGlobalCmdTaskbarAppBar, L"任务栏：避让工作区 (AppBar)", true, mode == TaskbarMode::AppBar, false,
         false},
        {kGlobalCmdTaskbarHide, L"任务栏：彻底隐藏（默认保留工作区）", true, mode == TaskbarMode::Hide, false,
         false},
        {kGlobalCmdSmartHide, L"Dock 智能自动隐藏", true, m_config.smartHide, false, false},
        {kGlobalCmdDockHideOnMaximized, L"窗口最大化时仅隐藏 Dock（保留顶部菜单栏）", true,
         m_config.dockHideOnMaximized, false, false},
        {kGlobalCmdHideOnMaximized, L"窗口最大化时同时隐藏 Dock 与顶部栏", true, m_config.hideOnMaximized,
         false, false},
        {kGlobalCmdShowUnpinned, L"在程序坞显示未固定的运行中应用", true, m_config.showRunningUnpinned, false,
         false},
        ContextMenuItem::Separator(),
        {kGlobalCmdCheckUpdates, L"检查官网更新与开发者日志 (v" + verStr + L")…", true, false, false, false},
        {kGlobalCmdReload, L"重新加载配置", true, false, false, false},
        {kGlobalCmdExit, L"退出 MacDock", true, false, true, false},
    });

    m_contextMenu.Show(anchorScreenX, anchorScreenY, menu, m_theme, m_dpiScale, [this](int id) {
        switch (id) {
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
            case kGlobalCmdReload:
                ReloadConfig(DockConfig::LoadOrCreateDefault());
                break;
            case kGlobalCmdExit:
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
    ToggleControlPanel(ControlPanelMode::Main, -1);
}

void DockWindow::ToggleControlPanel(ControlPanelMode mode, int anchorScreenX) {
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
    m_controlCenter.ToggleMode(mode, actMon, actDpi, m_theme, st, anchorScreenX);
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
                                   DockTrayPopupWindow::AnchorSource anchorSource) {
    m_controlCenter.Hide();
    m_notificationCenter.Hide();
    m_spotlight.Hide();
    m_trayPopup.Toggle(anchorScreenX, anchorScreenY, dropFromTop, m_theme, m_dpiScale, anchorSource);
}

void DockWindow::HandleSlotLeftClick(size_t hit, int anchorCenterX, int anchorEdgeY, HMONITOR clickMonitor) {
    if (hit >= m_items.size()) return;
    auto& item = *m_items[hit];
    const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool hadAttention = item.needsAttention;
    const HWND attnHwnd = item.lastAttentionHwnd;
    const std::wstring attnSession = item.lastAttentionSession;
    ClearAttentionForItem(item);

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
        if (m_config.enableBounce) {
            item.bouncesRemaining = 1;
            item.bounceElapsed = 0.0f;
        }
    } else if (item.kind == DockSlotKind::Music) {
        OpenAssociatedMusicPlayer();
        if (m_config.enableBounce) {
            item.bouncesRemaining = 2;
            item.bounceElapsed = 0.0f;
        }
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
        if (shiftHeld) {
            Launcher::Launch(item.config.target, L"", launchMon);
        } else {
            m_stackPopup.Show(Str::ExpandEnv(item.config.target), item.config.name, anchorCenterX, anchorEdgeY,
                              m_theme, clickDpi, sideMode);
        }
    } else if (item.kind == DockSlotKind::Minimized) {
        RestoreOrActivateWindow(item.minimizedHwnd, anchorCenterX, genieCenterY, clickMonitor);
    } else {
        // Item 19 修复：点击 Dock 中的「灵动岛」或「MacDock」图标时直接走进程内/轻量 IPC，
        // 绝不重新拉起子进程或回写旧 config.json 覆盖刘海形态与自动收缩设置！
        const MacSystemIconKind sysKind = MacAppIcons::Identify(item.config.target, item.config.name);
        if (sysKind == MacSystemIconKind::DynamicIslandApp) {
            if (HWND hIsl = FindWindowW(L"MacDockStandaloneIslandWindow", nullptr)) {
                PostMessageW(hIsl, WM_APP + 100, 0, 0);
            } else {
                m_config.dynamicIslandEnabled = true;
                m_islandProcess.SyncState(true);
                ApplySuiteModules(kSuiteMenuBar);
                m_settings.SyncConfig(m_config);
            }
            if (m_config.enableBounce) {
                item.bouncesRemaining = 1;
                item.bounceElapsed = 0.0f;
            }
            return;
        }
        if (item.identity.exeNameLower == L"macdock.exe") {
            m_settings.Show(m_config, m_theme, m_dpiScale);
            return;
        }

        std::vector<dock_sync::AppWindowCandidate> candidates;
        for (const auto& w : item.windows) {
            if (w.hwnd && IsWindow(w.hwnd) && IsWindowVisible(w.hwnd)) {
                dock_sync::AppWindowCandidate cand;
                cand.hwnd = reinterpret_cast<uintptr_t>(w.hwnd);
                cand.title = w.title;
                wchar_t cls[96]{};
                GetClassNameW(w.hwnd, cls, ARRAYSIZE(cls));
                cand.className = cls;
                cand.isMinimized = (IsIconic(w.hwnd) != FALSE);
                cand.isForeground = w.foreground;
                candidates.push_back(std::move(cand));
            }
        }
        const bool isWeChatMainOnlyApp =
            (item.identity.canonicalKey == L"wechat" || item.identity.canonicalKey == L"qq" ||
             item.identity.canonicalKey == L"tim" || item.identity.canonicalKey == L"aliworkbench" ||
             item.identity.exeNameLower == L"weixin.exe" || item.identity.exeNameLower == L"wechat.exe" ||
             item.identity.exeNameLower == L"qq.exe" || item.identity.exeNameLower == L"tim.exe" ||
             item.identity.exeNameLower == L"aliworkbench.exe" || item.identity.exeNameLower == L"aliim.exe");
        const bool isTrayCapableApp =
            isWeChatMainOnlyApp || item.identity.canonicalKey == L"cloudmusic" ||
            item.identity.canonicalKey == L"qqmusic" || item.identity.canonicalKey == L"douyin" ||
            item.identity.canonicalKey == L"workbuddy" || item.identity.canonicalKey == L"telegram" ||
            item.identity.canonicalKey == L"feishu" || item.identity.canonicalKey == L"dingtalk" ||
            item.identity.canonicalKey == L"pddworkbench" || item.identity.canonicalKey == L"steam" ||
            item.identity.canonicalKey == L"leagueoflegends_client" ||
            item.identity.exeNameLower == L"cloudmusic.exe" || item.identity.exeNameLower == L"qqmusic.exe" ||
            item.identity.exeNameLower == L"douyin.exe" || item.identity.exeNameLower == L"workbuddy.exe" ||
            tray_wake::IsPddMerchantExeName(item.identity.exeNameLower) ||
            item.identity.exeNameLower == L"leagueclientux.exe" || item.identity.exeNameLower == L"leagueclient.exe";
        const bool trayAlive = item.backgroundAlive || IsBackgroundTrayAliveForIdentity(item.identity);
        const uint64_t nowClickMs = GetTickCount64();
        const auto itWake = m_itemLastWakeMs.find(&item);
        // BUG 2 & BUG 5 防线：刚唤醒/恢复窗口的 1200ms 保护期内禁止反向折叠最小化（覆盖 Genie 动画及 Qt6 恢复期）
        const bool allowFgMinimize =
            (itWake == m_itemLastWakeMs.end()) || (nowClickMs - itWake->second >= 1200);

        const dock_sync::AppClickDecision decision = dock_sync::SelectAppClickDecision(
            candidates, isWeChatMainOnlyApp, hadAttention, reinterpret_cast<uintptr_t>(attnHwnd), attnSession,
            reinterpret_cast<uintptr_t>(GetForegroundWindow()), trayAlive, allowFgMinimize);

        // Item 4：若当前前台是全屏应用（且非游戏模式），点击当前全屏应用图标应退出全屏；
        // 点击其他应用图标时，先将挡在最前的全屏置顶窗让位，再平滑激活目标应用！
        HWND curFgBeforeClick = GetForegroundWindow();
        const bool curFgIsFullscreen =
            curFgBeforeClick && IsWindow(curFgBeforeClick) &&
            Launcher::IsWindowFullscreenOnMonitor(curFgBeforeClick);

        if (decision.action == dock_sync::AppClickAction::ActivateHwnd && decision.targetHwnd != 0) {
            HWND targetAct = reinterpret_cast<HWND>(decision.targetHwnd);
            m_itemLastWakeMs[&item] = nowClickMs;
            if (curFgIsFullscreen && curFgBeforeClick != targetAct &&
                (GetWindowLongPtrW(curFgBeforeClick, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                ShowWindowAsync(curFgBeforeClick, SW_MINIMIZE);
            }
            RestoreOrActivateWindow(targetAct, anchorCenterX, genieCenterY, clickMonitor, item.identity.canonicalKey);
        } else if (decision.action == dock_sync::AppClickAction::MinimizeHwnd && decision.targetHwnd != 0) {
            HWND targetMin = reinterpret_cast<HWND>(decision.targetHwnd);
            if (Launcher::IsWindowFullscreenOnMonitor(targetMin)) {
                // Item 4：全屏应用点击自身 Dock 图标 -> 直接退出全屏并保留在桌面，不最小化！
                Launcher::ExitWindowFullscreen(targetMin);
                SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
                return;
            }
            const HMONITOR genieMon = clickMonitor ? clickMonitor : m_monitor;
            const bool bypassGenieMin = ShouldBypassGenieMinimize(targetMin, item.identity.canonicalKey);
            if (m_config.enableMinimizeAnim && !bypassGenieMin) {
                if (m_genie.MinimizeWindowWithGenie(targetMin, anchorCenterX, genieCenterY, genieMon)) {
                    Wake();
                } else {
                    Launcher::MinimizeWindow(targetMin);
                }
            } else if (Launcher::MinimizeWindow(targetMin)) {
                if (!bypassGenieMin) {
                    TriggerMinimizeTrailForSlot(hit, targetMin);
                } else if (m_config.enableBounce) {
                    item.bouncesRemaining = 1;
                    item.bounceElapsed = 0.0f;
                    Wake();
                }
            }
        } else if (decision.action == dock_sync::AppClickAction::WakeBackgroundTray &&
                   TryWakeBackgroundTrayApp(item)) {
            m_itemLastWakeMs[&item] = nowClickMs;
            if (m_config.enableBounce) {
                item.bouncesRemaining = 1;
                item.bounceElapsed = 0.0f;
            }
        } else if (!candidates.empty()) {
            HWND targetAct = reinterpret_cast<HWND>(candidates[0].hwnd);
            if (curFgIsFullscreen && curFgBeforeClick == targetAct) {
                Launcher::ExitWindowFullscreen(targetAct);
                SetTimer(m_renderHwnd, kTimerWindowSync, 140, nullptr);
                return;
            }
            if (curFgIsFullscreen && curFgBeforeClick != targetAct &&
                (GetWindowLongPtrW(curFgBeforeClick, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                ShowWindowAsync(curFgBeforeClick, SW_MINIMIZE);
            }
            m_itemLastWakeMs[&item] = nowClickMs;
            RestoreOrActivateWindow(targetAct, anchorCenterX, genieCenterY, clickMonitor, item.identity.canonicalKey);
        } else if (isTrayCapableApp && TryWakeBackgroundTrayApp(item)) {
            // 针对微信 / 网易云 / QQ / 千牛等已收起在后台托盘的程序，强制优先唤醒后台主窗口，绝不漏响应或开启新登录窗！
            m_itemLastWakeMs[&item] = nowClickMs;
            if (m_config.enableBounce) {
                item.bouncesRemaining = 1;
                item.bounceElapsed = 0.0f;
            }
        } else if (Launcher::Launch(item.config.target, item.config.args, launchMon, item.config.name)) {
            if (curFgIsFullscreen &&
                (GetWindowLongPtrW(curFgBeforeClick, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
                ShowWindowAsync(curFgBeforeClick, SW_MINIMIZE);
            }
            m_itemLastWakeMs[&item] = nowClickMs;
            const std::wstring targetLower = AppResolver::NormalizeLower(item.config.target);
            if (!targetLower.empty()) {
                m_config.launchpadUseCounts[targetLower] += 1;
                // 延迟异步落盘（受管队列合并写盘），避免每次点击启动应用都在 UI 主线程触发同步 MOVEFILE_WRITE_THROUGH 卡顿！
                EnqueueConfigSave(m_config);
            }
            if (m_config.enableBounce) {
                item.bouncesRemaining = 4;
                item.bounceElapsed = 0.0f;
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
    SaveConfigSync(m_config);
    m_menuBar.SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    }
}

void DockWindow::SetTrayCollapsed(bool collapsed) {
    if (m_config.menuBarTrayCollapsed == collapsed) return;
    m_config.menuBarTrayCollapsed = collapsed;
    SaveConfigSync(m_config);
    m_menuBar.SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    for (auto& sb : m_secondaryMenuBars) {
        if (sb) sb->SyncTrayPreferences(m_config.menuBarTrayCollapsed, m_config.pinnedTrayApps);
    }
}

void DockWindow::ToggleNativeTaskbarTemporary() {
    const bool currentlyHidden = m_taskbar.IsSystemTaskbarHidden();
    m_taskbar.SetSystemTaskbarTemporaryVisible(currentlyHidden);
}

void DockWindow::RestoreSystemTaskbarPermanent() {
    m_config.taskbarMode = L"keep";
    SaveConfigSync(m_config);
    ApplyTaskbarMode();
    m_settings.SyncConfig(m_config);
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
            m_windowTracker.Refresh();
            m_stageSwitcher.Step(m_windowTracker.Apps(), false, m_monitor, m_dpiScale, m_theme);
            break;
        case HotkeyAction::StageSwitchPrev:
            m_windowTracker.Refresh();
            m_stageSwitcher.Step(m_windowTracker.Apps(), true, m_monitor, m_dpiScale, m_theme);
            break;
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
            SnapForegroundWindow(3);
            break;
        case HotkeyAction::SnapMaximize:
            SnapForegroundWindow(4);
            break;
        case HotkeyAction::QuickSearch:
            ToggleQuickSearch();
            break;
    }
}

void DockWindow::SnapForegroundWindow(int tileMode) {
    HWND fg = GetForegroundWindow();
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
                if (isValidSnapTarget(w.hwnd)) {
                    fg = w.hwnd;
                    break;
                }
            }
            if (isValidSnapTarget(fg)) break;
        }
    }
    if (!isValidSnapTarget(fg)) return;

    m_stageManager.RegisterSnappedWindowExempt(fg);
    Launcher::TileWindow(fg, tileMode);
    SetTimer(m_renderHwnd, kTimerWindowSync, 90, nullptr);
}

void DockWindow::HandleWinDigitShortcut(int digit1Based, bool shiftHeld) {
    if (digit1Based < 1 || digit1Based > 9) return;
    int appOrdinal = 0;
    for (size_t i = 0; i < m_items.size(); ++i) {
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
                Launcher::Launch(entry.config.target, entry.config.args, m_monitor);
                if (m_config.enableBounce) {
                    m_items[i]->bouncesRemaining = 2;
                    m_items[i]->bounceElapsed = 0.0f;
                    Wake();
                }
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
    if (m_comp.DeviceLost()) HandleDeviceLost();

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
    const bool anyDockPopupVisible =
        m_contextMenu.IsVisibleFor(ContextMenuSource::Dock) || m_preview.IsVisible() ||
        m_musicPopup.IsVisible() || m_trayPopup.IsDockAnchored() || m_stackPopup.IsVisible() ||
        m_calendarPopup.IsVisible();
    for (auto& sd : m_secondaryDocks) {
        if (sd) externalAnimating |= sd->Step(dt, anyDockPopupVisible);
    }

    // 问题 1 致命竞态修复：严禁在首帧用瞬时 GetAsyncKeyState 抢先清零 m_pressedIndex 吞掉队列中尚未派发的 WM_LBUTTONUP！
    // 仅在失去捕获且主键连续松开 >= 250ms（兜底异常跨窗丢捕获）或 Active 拖拽已失捕获时才自愈归位，并兼容左手鼠标 SM_SWAPBUTTON。
    const int primaryVk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    const bool primaryDown = (GetAsyncKeyState(primaryVk) & 0x8000) != 0;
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
            m_pressedItemPtr = nullptr;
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
        const bool anyMouseDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                  ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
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
    const bool popupOrDragLock =
        (m_dragPhase == DragPhase::Active) || m_extDropActive || anyDockPopupVisible;

    // 实时光标离场兜底：彻底根治 Win32 WM_MOUSELEAVE 丢失或跨屏/点击/弹层切换后 Dock 保持放大及预览卡片卡死问题
    POINT liveCurPt{};
    const bool hasLiveCur = (GetCursorPos(&liveCurPt) != FALSE);
    if (hasLiveCur && m_pointerInside && m_dragPhase != DragPhase::Active && !m_extDropActive) {
        const float liveDipX = static_cast<float>(liveCurPt.x - m_windowLeftPx) / m_dpiScale;
        const float liveDipY = static_cast<float>(liveCurPt.y - m_windowTopPx) / m_dpiScale;
        RECT inputRc{};
        const bool inInputHwnd =
            m_inputHwnd && IsWindowVisible(m_inputHwnd) && GetWindowRect(m_inputHwnd, &inputRc) &&
            PtInRect(&inputRc, liveCurPt);
        const bool inHoverZone =
            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
            liveDipX >= m_layout.interactiveLeft - 20.0f && liveDipX <= m_layout.interactiveRight + 20.0f &&
            liveDipY >= m_layout.interactiveTop - 20.0f && liveDipY <= m_layout.interactiveBottom + 20.0f;
        const bool atWakeEdge =
            m_occludedHide && m_revealState.revealPending &&
            dock_hide_logic::IsPointAtDockWakeEdge(liveCurPt, dockSm);
        if (!inInputHwnd && !inHoverZone && !atWakeEdge) {
            m_pointerInside = false;
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (!inputHasCapture) {
                m_pressedIndex = -1;
                m_pressedItemPtr = nullptr;
            }
        } else {
            m_pointerDipX = liveDipX;
            m_pointerDipY = liveDipY;
        }
    }

    bool pointerInComfort = m_pointerInside;
    if (m_occludedHide && (m_revealState.revealActive || m_hideProgress.value < 0.85f) && hasLiveCur) {
        if (dock_hide_logic::IsPointInDockComfortZone(liveCurPt, m_layout, dockSm)) {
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
    const bool insideIcons =
        dockVisibleForHover && (m_dragPhase != DragPhase::Active) && !m_contextMenu.IsVisible() &&
        m_pointerInside && m_pointerDipY >= m_layout.interactiveTop - 16.0f &&
        m_pointerDipY <= m_layout.interactiveBottom + 16.0f &&
        m_pointerDipX >= m_layout.interactiveLeft - 16.0f &&
        m_pointerDipX <= m_layout.interactiveRight + 16.0f;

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
        m_stepInputs[i].squashX = bounce.scaleX;
        m_stepInputs[i].squashY = bounce.scaleY;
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
        SyncInputWindowBounds(m_layout);
        m_dockForceLayoutPass = dockAnimating;
        m_wasInsideIcons = insideIcons;
    }

    bool animating = externalAnimating || dockAnimating;

    // 3. Tooltip、音乐悬停控制卡片与运行中应用实时缩略图预览
    int hoverIdx = -1;
    if (insideIcons && !m_extDropActive) {
        hoverIdx = DockLayout::HitTest(m_layout, m_pointerDipX, m_pointerDipY);
    }
    UpdateWindowPreviewHover(hoverIdx, dt);
    UpdateMusicPopupHover(hoverIdx, dt);
    if (m_previewCandidateIdx >= 0 && !m_preview.IsVisible()) animating = true;
    if (m_preview.IsVisible() && !m_preview.IsPointerOver() && hoverIdx < 0) animating = true;
    if (m_musicHoverSec > 0.0f && !m_musicPopup.IsVisible()) animating = true;
    if (m_musicPopup.IsVisible() && !m_musicPopup.IsPointerOver() && hoverIdx < 0) animating = true;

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
    return animating;
}

void DockWindow::ApplyLayout(const DockLayoutResult& layout) {
    const float hideDistPx =
        (m_config.iconSize + m_config.paddingY * 2.0f + m_config.bottomMargin + 48.0f) * m_dpiScale;
    const float hideVal = m_hideProgress.value * hideDistPx;
    const bool stageVis = (m_hideProgress.value < 0.995f);
    if (m_dockStage) {
        if (!m_stageVisCacheInit || stageVis != m_lastStageVisible) {
            m_dockStage.IsVisible(stageVis);
            m_lastStageVisible = stageVis;
        }
        if (layout.orientation == DockOrientation::Bottom) {
            m_dockStage.Offset({0.0f, hideVal, 0.0f});
        } else if (layout.orientation == DockOrientation::Top) {
            m_dockStage.Offset({0.0f, -hideVal, 0.0f});
        } else if (layout.orientation == DockOrientation::Left) {
            m_dockStage.Offset({-hideVal, 0.0f, 0.0f});
        } else {
            m_dockStage.Offset({hideVal, 0.0f, 0.0f});
        }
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

    const float indHalfWPx = 0.5f * m_effects.IndicatorWidthDip() * m_dpiScale;
    const float indHalfHPx = 0.5f * m_effects.IndicatorHeightDip() * m_dpiScale;
    const float badgeSzPx = m_effects.AttentionBadgeSizeDip() * m_dpiScale;
    const bool indHidden = m_effects.IsIndicatorHidden();
    const float baselineDip = layout.plateY + layout.plateHeight - m_config.paddingY;

    for (size_t i = 0; i < m_items.size() && i < layout.items.size(); ++i) {
        auto& item = *m_items[i];
        const auto& l = layout.items[i];
        const float iconWPx = std::max(1.0f, l.width * m_dpiScale);
        const float iconHPx = std::max(1.0f, l.height * m_dpiScale);
        item.visual.Offset({l.x * m_dpiScale, l.y * m_dpiScale, 0.0f});
        item.visual.Size({iconWPx, iconHPx});

        if (item.kind == DockSlotKind::Separator) {
            if (!item.visCacheInit || std::fabs(item.cachedVisualOpacity - 1.0f) > 0.001f) {
                item.visual.Opacity(1.0f);
                item.cachedVisualOpacity = 1.0f;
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
                    const float iconBottomPx = (l.y + l.height) * m_dpiScale;
                    const float gapPx = 1.5f * m_dpiScale;
                    const float liftDip = std::max(0.0f, baselineDip - (l.y + l.height));
                    const float jumpFade = std::exp(-liftDip * 0.045f);
                    item.reflectionVisual.Size({iconWPx, iconHPx});
                    item.reflectionVisual.Scale({1.0f, -kReflScaleY, 1.0f});
                    item.reflectionVisual.Offset(
                        {l.x * m_dpiScale, iconBottomPx + gapPx + iconHPx * kReflScaleY, 0.0f});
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
                item.indicatorVisual.Offset(
                    {l.indicatorX * m_dpiScale - indHalfWPx, l.indicatorY * m_dpiScale - indHalfHPx, 0.0f});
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
                        item.badgeVisual.Size({bwPx, bhPx});
                        item.badgeVisual.Opacity(mathx::Clamp(item.badgeOpacity.value, 0.0f, 1.0f));
                        const float rightEdgePx = (l.x + l.width) * m_dpiScale + bhPx * 0.16f;
                        const float topEdgePx = l.y * m_dpiScale - bhPx * 0.15f;
                        item.badgeVisual.Offset({rightEdgePx - bwPx, topEdgePx, 0.0f});
                    } else {
                        item.badgeVisual.Size({badgeSzPx, badgeSzPx});
                        item.badgeVisual.Opacity(mathx::Clamp(item.badgeOpacity.value, 0.0f, 1.0f));
                        item.badgeVisual.Offset({(l.x + l.width) * m_dpiScale - badgeSzPx * 0.68f,
                                                 l.y * m_dpiScale - badgeSzPx * 0.22f, 0.0f});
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
}

void DockWindow::SyncInputWindowBounds(const DockLayoutResult& layout) {
    const bool hideInputInFull = m_gameModeActive ||
                                 (m_config.hideOnFullscreen && m_fullscreenActive &&
                                  !m_revealState.revealActive && !m_revealState.revealPending &&
                                  m_hideProgress.value > 0.72f);
    if (hideInputInFull) {
        if (m_inputHwnd && IsWindowVisible(m_inputHwnd)) {
            ShowWindow(m_inputHwnd, SW_HIDE);
        }
        return;
    }
    if (m_inputHwnd && !IsWindowVisible(m_inputHwnd)) {
        if (m_renderHwnd) {
            SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_lastInputRectPx = {};
    }
    if (m_inputHwnd && IsIconic(m_inputHwnd)) {
        ShowWindow(m_inputHwnd, SW_RESTORE);
        m_lastInputRectPx = {};
    }
    if (m_renderHwnd && IsIconic(m_renderHwnd)) {
        ShowWindow(m_renderHwnd, SW_RESTORE);
    }

    const dock_hide_logic::DockScreenMetrics sm{layout.orientation, m_dpiScale,     m_monitorLeftPx,
                                                m_monitorTopPx,     m_monitorRightPx, m_monitorBottomPx,
                                                m_windowLeftPx,     m_windowTopPx};
    const bool collapsed = (m_hideProgress.value > 0.80f && !m_revealState.revealActive);
    RECT nextRc = dock_hide_logic::ComputeDockInputBoundsPx(layout, sm, collapsed);
    const bool activeHoverOrPress = (m_pressedIndex >= 0) || m_pointerInside || m_dockForceLayoutPass;
    if (!collapsed && activeHoverOrPress) {
        const LONG hystPx = std::max<LONG>(36, static_cast<LONG>(std::lround(48.0f * m_dpiScale)));
        const LONG perpPadPx = std::max<LONG>(10, static_cast<LONG>(std::lround(16.0f * m_dpiScale)));
        const bool wasCollapsedStrip =
            (m_lastInputRectPx.right <= m_lastInputRectPx.left) ||
            ((m_lastInputRectPx.bottom - m_lastInputRectPx.top) <= std::max<LONG>(16, hystPx / 2)) ||
            ((m_lastInputRectPx.right - m_lastInputRectPx.left) <= std::max<LONG>(16, hystPx / 2));
        if (!wasCollapsedStrip &&
            nextRc.left >= m_lastInputRectPx.left && nextRc.top >= m_lastInputRectPx.top &&
            nextRc.right <= m_lastInputRectPx.right && nextRc.bottom <= m_lastInputRectPx.bottom) {
            return;
        }
        // 仅在鼠标悬停/按压 Dock 期间预留鱼眼放大缓冲边距（点击过程零 SetWindowPos 抖动）；
        // 鼠标离开 Dock 回到空闲态后立即收紧回 ComputeDockInputBoundsPx，绝不遮挡上方窗口底边点击！
        if (layout.orientation == DockOrientation::Bottom) {
            nextRc.left = std::max(sm.monLeftPx, nextRc.left - hystPx);
            nextRc.right = std::min(sm.monRightPx, nextRc.right + hystPx);
            nextRc.top = std::max(sm.monTopPx, nextRc.top - perpPadPx);
        } else if (layout.orientation == DockOrientation::Top) {
            nextRc.left = std::max(sm.monLeftPx, nextRc.left - hystPx);
            nextRc.right = std::min(sm.monRightPx, nextRc.right + hystPx);
            nextRc.bottom = std::min(sm.monBottomPx, nextRc.bottom + perpPadPx);
        } else if (layout.orientation == DockOrientation::Left) {
            nextRc.top = std::max(sm.monTopPx, nextRc.top - hystPx);
            nextRc.bottom = std::min(sm.monBottomPx, nextRc.bottom + hystPx);
            nextRc.right = std::min(sm.monRightPx, nextRc.right + perpPadPx);
        } else {
            nextRc.top = std::max(sm.monTopPx, nextRc.top - hystPx);
            nextRc.bottom = std::min(sm.monBottomPx, nextRc.bottom + hystPx);
            nextRc.left = std::max(sm.monLeftPx, nextRc.left - perpPadPx);
        }
    }
    if (EqualRect(&nextRc, &m_lastInputRectPx)) {
        return;
    }
    m_lastInputRectPx = nextRc;
    SetWindowPos(m_inputHwnd, HWND_TOPMOST, nextRc.left, nextRc.top,
                 std::max<LONG>(1, nextRc.right - nextRc.left),
                 std::max<LONG>(1, nextRc.bottom - nextRc.top), SWP_NOACTIVATE | SWP_NOSENDCHANGING);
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
    for (size_t i = 0; i < m_secondaryDocks.size(); ++i) {
        if (!m_secondaryDocks[i]) continue;
        const int secTopPx = QuerySecondaryTopMenuReservePx(m_secondaryDocks[i]->Monitor());
        m_secondaryDocks[i]->UpdateConfigAndTheme(m_config, m_theme, secTopPx);
    }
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

void DockWindow::Wake() {
    if (m_onWake) m_onWake();
}

void DockWindow::CreateTrayIcon() {
    if (m_trayIconOwned && m_trayIcon.hIcon) {
        DestroyIcon(m_trayIcon.hIcon);
        m_trayIcon.hIcon = nullptr;
        m_trayIconOwned = false;
    }
    m_trayIcon = {};
    m_trayIcon.cbSize = sizeof(m_trayIcon);
    m_trayIcon.hWnd = m_renderHwnd;
    m_trayIcon.uID = kTrayId;
    m_trayIcon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    m_trayIcon.uCallbackMessage = kTrayMessage;
    HICON loadedIcon = static_cast<HICON>(LoadImageW(
        m_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (loadedIcon) {
        m_trayIcon.hIcon = loadedIcon;
        m_trayIconOwned = true;
    } else {
        m_trayIcon.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        m_trayIconOwned = false;
    }
    swprintf_s(m_trayIcon.szTip, L"MacDock v%s (爱运动的Cc) - 双击打开偏好设置", kMacDockVersionW);
    m_trayAdded = Shell_NotifyIconW(NIM_ADD, &m_trayIcon) != FALSE;
    if (!m_trayAdded && m_trayIconOwned && m_trayIcon.hIcon) {
        DestroyIcon(m_trayIcon.hIcon);
        m_trayIcon.hIcon = nullptr;
        m_trayIconOwned = false;
    }
}

void DockWindow::RemoveTrayIcon() {
    if (m_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &m_trayIcon);
        m_trayAdded = false;
    }
    if (m_trayIconOwned && m_trayIcon.hIcon) {
        DestroyIcon(m_trayIcon.hIcon);
    }
    m_trayIcon.hIcon = nullptr;
    m_trayIconOwned = false;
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
        m_taskbar.HandleTaskbarCreated();
        RemoveTrayIcon();
        CreateTrayIcon();
        if (m_renderHwnd) {
            m_shellHookRegistered = (RegisterShellHookWindow(m_renderHwnd) != FALSE);
            m_recycleBin.Unregister();
            m_recycleBin.Register(m_renderHwnd, kRecycleMessage);
        }
        ApplySuiteModules(kSuiteMenuBar);
        ApplyTaskbarMode();
        // Explorer 重启后若用户已配置隐藏桌面图标，触发幂等自动重隐
        if (m_config.hideDesktopIcons) {
            SystemControl::SetDesktopIconsVisible(false);
            m_desktopIconHideRetries = 12;
        }
        return 0;
    }
    if (msg == HotkeyManager::StageSwitchMessage()) {
        m_hotkeys.HandleStageSwitchMessage(wParam, lParam);
        return 0;
    }
    if (msg == HotkeyManager::WinDigitSwitchMessage()) {
        HandleWinDigitShortcut(static_cast<int>(wParam), lParam != 0);
        return 0;
    }
    if (msg == OneDriveBackupActions::ReadyMessage) {
        m_oneDriveBackup.OnReady(m_settings.Hwnd(), [this](const std::string& bytes) {
            // Finish older queued saves before installing the confirmed snapshot.
            {
                std::unique_lock lk(m_saveMutex);
                m_saveDoneCv.wait(lk, [this] { return !m_pendingSaveConfig && !m_saveInFlight; });
            }
            DockConfig restored;
            std::wstring error;
            if (!BackupSnapshot::RestoreBytes(bytes, restored, error)) {
                MessageBoxW(m_settings.Hwnd(), error.c_str(), L"未恢复配置", MB_OK | MB_ICONWARNING);
                return;
            }
            ReloadConfig(restored);
            m_islandProcess.NotifyConfigChanged();
            MessageBoxW(m_settings.Hwnd(), L"备份已恢复，配置已重新加载。", L"OneDrive 配置备份", MB_OK);
        });
        return 0;
    }
    if (msg == kMsgSyncIslandConfigFromDisk) {
        SyncIslandConfigFromDisk();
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
            TriggerAttentionForHwndOrPid(reinterpret_cast<HWND>(lParam), 0);
        } else if (wParam == 6 && lParam != 0) {
            HWND targetHwnd = reinterpret_cast<HWND>(lParam);
            if (IsWindow(targetHwnd)) {
                if (targetHwnd == GetForegroundWindow()) {
                    ClearAttentionForHwndOrPid(targetHwnd, 0);
                } else {
                    wchar_t wTitle[256]{};
                    InternalGetWindowText(targetHwnd, wTitle, ARRAYSIZE(wTitle));
                    if (notif_layout::ExtractUnreadCountFromText(wTitle, true) == 0) {
                        DWORD tPid = 0;
                        GetWindowThreadProcessId(targetHwnd, &tPid);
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
        case WM_HOTKEY:
            if (m_hotkeys.HandleHotkeyMessage(wParam)) return 0;
            break;
        case WM_DPICHANGED:
        case WM_DISPLAYCHANGE:
            CancelDrag();
            m_contextMenu.Hide();
            m_preview.Hide();
            m_musicPopup.Hide();
            m_trayPopup.Hide();
            m_stackPopup.Hide();
            m_tooltip.HideImmediately();
            UpdateMonitorMetrics(m_monitor);
            RebuildVisuals();
            ApplySuiteModules();
            ApplyTaskbarMode();
            m_wallpaperMgr.OnDisplayOrDeviceChanged();
            SyncRunningApps();
            Wake();
            return 0;
        case WM_SETTINGCHANGE:
            if (workarea_logic::IsThemeSettingChange(wParam, lParam)) {
                ApplyTheme(Theme::Detect());
            }
            return 0;
        case 0x02B1 /* WM_WTSSESSION_CHANGE */:
            // 锁屏 (0x7) / 解锁 (0x8) / 登录 (0x5) 时立即重置低级键盘钩子 Win 修饰键缓存，并同步三级节流锁屏冻结态！
            if (wParam == 0x7) {
                perf_state::SetSessionLocked(true);
            } else if (wParam == 0x8 || wParam == 0x5) {
                perf_state::SetSessionLocked(false);
            }
            if (wParam == 0x7 || wParam == 0x8 || wParam == 0x5) {
                m_hotkeys.ResetModifierStates();
                m_doubleCtrl.ResetState();
                if (wParam == 0x8 || wParam == 0x5) {
                    m_menuBar.RefreshStatus();
                    for (auto& sb : m_secondaryMenuBars) {
                        if (sb) sb->RefreshStatus();
                    }
                    CheckOcclusion();
                    Wake();
                }
            }
            return 0;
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
            } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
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
                SyncRunningApps();
                CheckOcclusion();
                Wake();
            }
            return TRUE;
        case kRecycleMessage: {
            bool hasItems = false;
            if (m_recycleBin.HandleNotify(wParam, lParam, hasItems)) {
                RefreshTrashIcon(hasItems);
            }
            return 0;
        }
        case kWindowEventMessage:
            if (wParam == 1 && lParam != 0) {
                HWND minHwnd = reinterpret_cast<HWND>(lParam);
                m_windowTracker.TakeLastMinimizedHwnd();
                if (m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive) {
                    TriggerMinimizeTrailForHwnd(minHwnd);
                }
            } else if (wParam == 3 && lParam != 0) {
                // 前台切换 350ms 后异步缓存该窗口实景快照，确保后续点击标题栏最小化按钮 100% 带有真实画面吸入沙漏！
                if (m_config.enableMinimizeAnim && !m_gameModeActive && !m_fullscreenActive) {
                    SetTimer(hwnd, kTimerSnapCache, 350, nullptr);
                }
            }
            SetTimer(hwnd, kTimerWindowSync, 45, nullptr);
            return 0;
        case kToastInterceptedMessage:
            // 已拦截并隐藏右下角原生 Toast，立即安排拉取最新通知并交由灵动岛或右上角菜单栏弹出
            SetTimer(hwnd, kTimerToastFetch, 90, nullptr);
            return 0;
        case kAttentionPopupMessage:
            // 捕获到微信/QQ/抖音/Telegram 右下角消息卡片或 120ms 后台消息提示音脉冲，立即触发 Dock 与顶栏闪烁弹跳！
            // 注意：此处传入 hwnd=nullptr，防止被 IsInternalTrayOrAuxiliaryWindow 的 ToastWnd/Popup 过滤规则误吞！
            TriggerAttentionForHwndOrPid(nullptr, static_cast<DWORD>(wParam), false);
            return 0;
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
                // 在线升级包已校验通过并成功拉起安装程序：主动落盘配置并优雅退出当前旧实例，
                // 彻底根治旧版进程占用锁死 MacDock.exe / 单实例互斥锁导致的卡顿或覆写失败！
                SaveConfigSync(m_config);
                PostMessageW(m_renderHwnd, WM_CLOSE, 0, 0);
            }
            return 0;
        }
        case WM_TIMER:
            if (wParam == kTimerLpPrewarm) {
                KillTimer(hwnd, kTimerLpPrewarm);
                m_launchpad.PrewarmAsync(m_config, m_dpiScale);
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
                    !m_launchpad.IsVisible() && !m_pointerInside && !m_gameModeActive && !m_fullscreenActive) {
                    if (HWND fg = GetForegroundWindow()) {
                        DWORD fgPid = 0;
                        GetWindowThreadProcessId(fg, &fgPid);
                        if (fgPid != 0 && fgPid != GetCurrentProcessId()) {
                            m_genie.CacheWindowSnapshot(fg);
                        }
                    }
                }
            } else if (wParam == kTimerRefitWorkArea) {
                KillTimer(hwnd, kTimerRefitWorkArea);
                if (m_monitor) {
                    TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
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
                    const bool dockActivelyMoving =
                        m_dockForceLayoutPass || (m_dragPhase == DragPhase::Active);
                    const bool dockHovering = m_pointerInside || dockActivelyMoving;
                    if (dockActivelyMoving) {
                        if (m_windowSyncDeferStartMs == 0) {
                            m_windowSyncDeferStartMs = nowSyncMs;
                        }
                        if ((nowSyncMs - m_windowSyncDeferStartMs) < 3000ULL) {
                            // 正在进行 144Hz 鱼眼放大/拖拽动画期间延后窗口全量同步（静止后 25ms 立即自动补发），彻底消除扫动中途微掉帧！
                            m_deferredWindowSyncWhileHover = true;
                            SetTimer(hwnd, kTimerWindowSync, 220, nullptr);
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
                if (m_pointerInside || m_dockForceLayoutPass) {
                    return 0;
                }
                const bool snapSuspended = m_gameModeActive || m_fullscreenActive ||
                                           m_launchpad.IsVisible() || m_missionControl.IsVisible() ||
                                           m_contextMenu.IsVisible() || m_dragPhase == DragPhase::Active;
                m_snapPopup.PollHover(true, snapSuspended, m_dpiScale, m_theme);
            } else if (wParam == kTimerEdgeReveal) {
                const bool suppressEdge = m_gameModeActive;
                if (!m_occludedHide || suppressEdge || m_revealState.revealActive) {
                    KillTimer(hwnd, kTimerEdgeReveal);
                } else {
                    POINT curPt{};
                    if (GetCursorPos(&curPt)) {
                        const dock_hide_logic::DockScreenMetrics sm{
                            DockLayout::ParseOrientation(m_config.dockPosition), m_dpiScale,
                            m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
                            m_windowLeftPx, m_windowTopPx};
                        if (dock_hide_logic::IsPointAtDockWakeEdge(curPt, sm)) {
                            m_pointerDipX = static_cast<float>(curPt.x - m_windowLeftPx) / m_dpiScale;
                            m_pointerDipY = static_cast<float>(curPt.y - m_windowTopPx) / m_dpiScale;
                            m_pointerInside = true;
                            m_revealState.revealPending = true;
                            if (m_fullscreenActive && m_renderHwnd) {
                                SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                                if (m_inputHwnd) {
                                    SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                                    m_lastInputRectPx = {};
                                }
                            }
                            Wake();
                        }
                    }
                }
            } else if (wParam == kTimerOcclusion) {
                // 高刷流畅防线：启动台进场/翻页、神奇沙漏或台前调度飞入动画进行中跳过重型 EnumWindows/后台轮询，
                // 彻底消除 0.52s 漏斗中途被 220ms 巡检打断导致的掉帧卡顿！
                if ((m_launchpad.IsVisible() && m_launchpad.IsAnimating()) ||
                    m_genie.IsAnimating() || m_stageManager.IsFlyAnimating()) {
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
                if (runHeavyBackground) {
                    m_lastHoverBgPollMs = nowOccMs;
                    if (HWND progman = FindWindowW(L"Progman", nullptr); progman && IsIconic(progman)) {
                        ShowWindowAsync(progman, SW_RESTORE);
                    }
                }
                if (m_desktopIconHideRetries > 0 && m_config.hideDesktopIcons) {
                    --m_desktopIconHideRetries;
                    if (SystemControl::AreDesktopIconsVisible()) {
                        SystemControl::SetDesktopIconsVisible(false);
                    }
                }
                if (m_extDropActive) {
                    const bool anyMouseDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                              ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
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
                            wchar_t cls[64]{};
                            if (GetClassNameW(h, cls, ARRAYSIZE(cls)) > 0 && wcscmp(cls, L"ApplicationFrameWindow") == 0) {
                                return false;
                            }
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
                                if (!w.hwnd || !IsWindow(w.hwnd) || !IsWindowVisible(w.hwnd) ||
                                    isStaleCloaked(w.hwnd) || ((IsIconic(w.hwnd) != FALSE) != w.minimized)) {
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
                    if (GetCursorPos(&curPt)) {
                        RECT inputRc{};
                        const bool inInput =
                            m_inputHwnd && GetWindowRect(m_inputHwnd, &inputRc) && PtInRect(&inputRc, curPt);
                        const float cDipX = static_cast<float>(curPt.x - m_windowLeftPx) / m_dpiScale;
                        const float cDipY = static_cast<float>(curPt.y - m_windowTopPx) / m_dpiScale;
                        const bool inZone =
                            (m_layout.interactiveRight > m_layout.interactiveLeft) &&
                            cDipX >= m_layout.interactiveLeft - 20.0f && cDipX <= m_layout.interactiveRight + 20.0f &&
                            cDipY >= m_layout.interactiveTop - 20.0f && cDipY <= m_layout.interactiveBottom + 20.0f;
                        const dock_hide_logic::DockScreenMetrics dockSm{
                            DockLayout::ParseOrientation(m_config.dockPosition), m_dpiScale,
                            m_monitorLeftPx, m_monitorTopPx, m_monitorRightPx, m_monitorBottomPx,
                            m_windowLeftPx, m_windowTopPx};
                        const bool atWakeEdge =
                            m_occludedHide && m_revealState.revealPending &&
                            dock_hide_logic::IsPointAtDockWakeEdge(curPt, dockSm);
                        bool needWake = false;
                        if (m_pointerInside && !inInput && !inZone && !atWakeEdge) {
                            m_pointerInside = false;
                            m_trackingLeave = false;
                            m_pressedIndex = -1;
                            needWake = true;
                        }
                        if (m_preview.IsVisible() && !inInput && !inZone && !m_preview.IsPointerOver()) {
                            m_preview.Hide();
                            m_previewShownIdx = -1;
                            m_previewGraceSec = 0.0f;
                            needWake = true;
                        }
                        if (m_musicPopup.IsVisible() && !inInput && !inZone && !m_musicPopup.IsPointerOver()) {
                            m_musicPopup.Hide();
                            m_musicGraceSec = 0.0f;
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
                GetCursorPos(&pt);
                ShowGlobalContextMenu(pt.x, pt.y);
            } else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
                m_settings.Show(m_config, m_theme, m_dpiScale);
            }
            return 0;
        case WM_ENDSESSION:
            WatchdogGuard::NotifyGracefulExit();
            m_stopAudioPulseThread.store(true, std::memory_order_release);
            if (wParam) {
                m_doubleCtrl.Shutdown();
                m_fileIndex.Shutdown();
                m_bugService.Shutdown();
                m_clipboardService.Shutdown();
                ShutdownConfigSaveThread();
                m_islandProcess.Stop();
                m_iphoneMirror.StopEngine();
                m_notificationFeed.ConfigureNativeToastSuppression(false, nullptr, 0, false, false, 0);
                m_hotkeys.DisableAll();
                m_stageManager.RestoreAllManagedWindows();
                for (auto& sd : m_secondaryDocks) {
                    if (sd) sd->Shutdown();
                }
                m_secondaryDocks.clear();
                for (auto& sb : m_secondaryMenuBars) {
                    if (sb) sb->Shutdown();
                }
                m_secondaryMenuBars.clear();
                m_menuBar.Shutdown();
                m_taskbar.RestoreAll();
            }
            return 0;
        case WM_DESTROY:
            WatchdogGuard::NotifyGracefulExit();
            m_doubleCtrl.Shutdown();
            m_fileIndex.Shutdown();
            m_bugService.Shutdown();
            m_clipboardService.Shutdown();
            ShutdownConfigSaveThread();
            m_stopAudioPulseThread.store(true, std::memory_order_release);
            if (m_audioPulseThread.joinable()) {
                m_audioPulseThread.join();
            }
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
            KillTimer(hwnd, kTimerWindowSync);
            KillTimer(hwnd, kTimerOcclusion);
            KillTimer(hwnd, kTimerEdgeReveal);
            KillTimer(hwnd, kTimerToastFetch);
            KillTimer(hwnd, kTimerToastDispatch);
            KillTimer(hwnd, kTimerLpPrewarm);
            KillTimer(hwnd, kTimerSnapHover);
            KillTimer(hwnd, kTimerSnapCache);
            KillTimer(hwnd, kTimerRefitWorkArea);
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
            for (auto& sd : m_secondaryDocks) {
                if (sd) sd->Shutdown();
            }
            m_secondaryDocks.clear();
            for (auto& sb : m_secondaryMenuBars) {
                if (sb) sb->Shutdown();
            }
            m_secondaryMenuBars.clear();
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

LRESULT DockWindow::HandleInputMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            // BUG-01 核心修复：程序坞处于隐藏收起态，或鼠标落在真实程序坞视觉包围盒外围（> 8 DIP）时，
            // 必须返回 HTTRANSPARENT 彻底透传给底层窗口（最大化浏览器底栏/视频进度条/滚动条），严禁形成点击黑洞！
            if (m_dragPhase != DragPhase::Active && !m_extDropActive && m_pressedIndex < 0) {
                if (m_hideProgress.value > 0.72f && !m_revealState.revealActive) {
                    return HTTRANSPARENT;
                }
                const int sx = GET_X_LPARAM(lParam);
                const int sy = GET_Y_LPARAM(lParam);
                const float dipX = static_cast<float>(sx - m_windowLeftPx) / m_dpiScale;
                const float dipY = static_cast<float>(sy - m_windowTopPx) / m_dpiScale;
                if (m_layout.interactiveRight > m_layout.interactiveLeft &&
                    m_layout.interactiveBottom > m_layout.interactiveTop) {
                    const float pad = 8.0f;
                    const DockOrientation ori = DockLayout::ParseOrientation(m_config.dockPosition);
                    const float minX = (ori == DockOrientation::Left) ? 0.0f : (m_layout.interactiveLeft - pad);
                    const float maxX = (ori == DockOrientation::Right) ? m_containerDipW : (m_layout.interactiveRight + pad);
                    const float minY = (ori == DockOrientation::Top) ? 0.0f : (m_layout.interactiveTop - pad);
                    const float maxY = (ori == DockOrientation::Bottom) ? m_containerDipH : (m_layout.interactiveBottom + pad);
                    if (dipX < minX || dipX > maxX || dipY < minY || dipY > maxY) {
                        return HTTRANSPARENT;
                    }
                }
            }
            return HTCLIENT;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        default:
            if (msg == TaskbarController::EdgeGuardHoverMessage()) {
                const bool suppressEdge = m_gameModeActive;
                if (m_occludedHide && !suppressEdge && !m_revealState.revealActive) {
                    const int sx = static_cast<int>(static_cast<intptr_t>(wParam));
                    const int sy = static_cast<int>(static_cast<intptr_t>(lParam));
                    m_pointerDipX = static_cast<float>(sx - m_windowLeftPx) / m_dpiScale;
                    m_pointerDipY = static_cast<float>(sy - m_windowTopPx) / m_dpiScale;
                    m_pointerInside = true;
                    m_revealState.revealPending = true;
                    if (m_fullscreenActive && m_renderHwnd) {
                        SetWindowPos(m_renderHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        if (m_inputHwnd) {
                            SetWindowPos(m_inputHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                            m_lastInputRectPx = {};
                        }
                    }
                    Wake();
                }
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
            ClientToScreen(hwnd, &pt);
            m_pointerDipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            m_pointerDipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            m_pointerInside = true;

            if (m_occludedHide && !m_revealState.revealActive && !m_gameModeActive) {
                m_revealState.revealPending = true;
            }

            if (m_dragPhase == DragPhase::Pending && m_pressedIndex >= 0 &&
                static_cast<size_t>(m_pressedIndex) < m_items.size() &&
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
            m_trackingLeave = false;
            m_revealState.revealPending = false;
            m_revealState.revealHoldSec = 0.0f;
            if (m_dragPhase != DragPhase::Active && GetCapture() != hwnd) {
                m_pointerInside = false;
                m_pressedIndex = -1;
                m_pressedItemPtr = nullptr;
            }
            Wake();
            return 0;

        case WM_LBUTTONDOWN: {
            // 修复残影关键防线：若上一次拖拽尚未清理，先执行归位清理再开启新按压！
            if (m_dragPhase == DragPhase::Active || m_draggedItem) {
                CancelDrag();
            }
            m_contextMenu.Hide();
            DismissPreview(true);
            m_trayPopup.Hide();
            m_stackPopup.Hide();
            SetCapture(hwnd);
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &pt);
            const DWORD msgPos = GetMessagePos();
            const POINT hwPt{GET_X_LPARAM(msgPos), GET_Y_LPARAM(msgPos)};
            if (std::abs(hwPt.x - pt.x) <= 64 && std::abs(hwPt.y - pt.y) <= 64) {
                pt = hwPt;
            }
            const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
            m_pointerDipX = dipX;
            m_pointerDipY = dipY;
            m_pointerInside = true;
            m_pressedIndex = DockLayout::HitTest(m_layout, dipX, dipY);
            m_pressedItemPtr = (m_pressedIndex >= 0 && static_cast<size_t>(m_pressedIndex) < m_items.size())
                                   ? m_items[m_pressedIndex].get()
                                   : nullptr;
            m_pressDownMs = GetTickCount64();
            m_pressStaleSec = 0.0f;
            if (m_pressedIndex >= 0) {
                m_dragPhase = DragPhase::Pending;
                m_dragStartDipX = dipX;
                m_dragStartDipY = dipY;
            }
            Wake();
            return 0;
        }

        case WM_LBUTTONUP: {
            const DragPhase phase = m_dragPhase;
            int pressedIdx = m_pressedIndex;
            const ItemEntry* pressedPtr = m_pressedItemPtr;
            m_releasingCapture = true;
            if (GetCapture() == hwnd) ReleaseCapture();
            m_releasingCapture = false;

            // 若按压期间 SyncRunningApps 增删了临时槽位导致下标漂移，通过稳定的 ItemEntry* 指针实时重定位！
            if (pressedPtr) {
                int resolved = -1;
                for (size_t i = 0; i < m_items.size(); ++i) {
                    if (m_items[i].get() == pressedPtr) {
                        resolved = static_cast<int>(i);
                        break;
                    }
                }
                pressedIdx = resolved;
            }

            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &pt);
            const DWORD msgPos = GetMessagePos();
            const POINT hwPt{GET_X_LPARAM(msgPos), GET_Y_LPARAM(msgPos)};
            if (std::abs(hwPt.x - pt.x) <= 64 && std::abs(hwPt.y - pt.y) <= 64) {
                pt = hwPt;
            }
            const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
            const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;

            if (phase == DragPhase::Active) {
                FinishDrag(true);
                m_pointerDipX = dipX;
                m_pointerDipY = dipY;
                m_pointerInside = (dipX >= m_layout.interactiveLeft && dipX <= m_layout.interactiveRight &&
                                   dipY >= m_layout.interactiveTop && dipY <= m_layout.interactiveBottom);
                m_trackingLeave = false;
            } else {
                const int hit = DockLayout::HitTest(m_layout, dipX, dipY);
                int clickIdx = -1;
                if (pressedIdx >= 0 && pressedIdx == hit) {
                    clickIdx = hit;
                } else if (pressedIdx >= 0 && static_cast<size_t>(pressedIdx) < m_layout.items.size()) {
                    // 放大倍率或布局微动时，只要松手仍在原按压图标扩展热区（±10 DIP）内，依然精准响应点击！
                    const auto& pl = m_layout.items[pressedIdx];
                    if (dipX >= pl.x - 10.0f && dipX <= pl.x + pl.width + 10.0f &&
                        dipY >= pl.y - 12.0f && dipY <= pl.y + pl.height + 24.0f) {
                        clickIdx = pressedIdx;
                    }
                } else if (hit >= 0 && pressedIdx < 0) {
                    // 终极防吞单击兜底：快速移入 Dock 立即单击、或按下瞬间布局/捕获微动导致 pressedIdx==-1 时，
                    // 只要非拖拽态且松手稳稳落在有效图标上，直接立即响应，彻底消除“单击无反应需要双击打开”！
                    clickIdx = hit;
                }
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
                    HandleSlotLeftClick(static_cast<size_t>(clickIdx), ax, ay, m_monitor);
                }
                POINT curPt{};
                if (GetCursorPos(&curPt)) {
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
            m_pressedItemPtr = nullptr;
            m_pressStaleSec = 0.0f;
            Wake();
            return 0;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            POINT pt{};
            if (DragQueryPoint(hDrop, &pt)) {
                ClientToScreen(hwnd, &pt);
            } else {
                GetCursorPos(&pt);
            }
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring buf(len + 1, L'\0');
                if (DragQueryFileW(hDrop, i, buf.data(), len + 1) > 0) {
                    buf.resize(wcslen(buf.c_str()));
                    if (!buf.empty()) paths.push_back(std::move(buf));
                }
            }
            DragFinish(hDrop);
            if (!paths.empty()) {
                HandleExternalDrop(pt, paths);
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (m_releasingCapture) return 0;
            if (m_dragPhase == DragPhase::Active || m_draggedItem) {
                CancelDrag();
            } else {
                m_dragPhase = DragPhase::None;
                m_pressedIndex = -1;
            }
            POINT curPt{};
            if (GetCursorPos(&curPt)) {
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

        case WM_MBUTTONUP: {
            // UX-21：中键点击 Dock 应用图标直接新开一个窗口/实例（对齐 Windows 任务栏肌肉记忆）
            if (m_dragPhase != DragPhase::Active) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ClientToScreen(hwnd, &pt);
                const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
                const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
                const int hit = DockLayout::HitTest(m_layout, dipX, dipY);
                if (hit >= 0 && static_cast<size_t>(hit) < m_items.size()) {
                    auto& it = *m_items[static_cast<size_t>(hit)];
                    if ((it.kind == DockSlotKind::Pinned || it.kind == DockSlotKind::Recent) &&
                        !it.config.target.empty()) {
                        Launcher::Launch(it.config.target, it.config.args, m_monitor, it.config.name);
                        if (m_config.enableBounce) {
                            it.bouncesRemaining = 1;
                            it.bounceElapsed = 0.0f;
                            Wake();
                        }
                    }
                }
            }
            return 0;
        }

        case WM_RBUTTONDOWN:
            if (m_dragPhase != DragPhase::Active) {
                m_dragPhase = DragPhase::None;
                m_pressedIndex = -1;
            }
            DismissPreview(true);
            m_trayPopup.Hide();
            m_stackPopup.Hide();
            return 0;

        case WM_RBUTTONUP:
            if (m_dragPhase != DragPhase::Active) {
                m_dragPhase = DragPhase::None;
                m_pressedIndex = -1;
                if (GetCapture() == hwnd) ReleaseCapture();
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ClientToScreen(hwnd, &pt);
                const float dipX = static_cast<float>(pt.x - m_windowLeftPx) / m_dpiScale;
                const float dipY = static_cast<float>(pt.y - m_windowTopPx) / m_dpiScale;
                const int hit = DockLayout::HitTest(m_layout, dipX, dipY);
                if (hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                    static_cast<size_t>(hit) < m_layout.items.size()) {
                    const bool isTop =
                        (DockLayout::ParseOrientation(m_config.dockPosition) == DockOrientation::Top);
                    const auto& l = m_layout.items[hit];
                    const int anchorX = m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale));
                    const int anchorY =
                        m_windowTopPx + static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale));
                    ShowItemContextMenu(static_cast<size_t>(hit), anchorX, anchorY);
                } else {
                    ShowGlobalContextMenu(pt.x, pt.y);
                }
            }
            return 0;

        case WM_APP + 10: {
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
                    m_musicPopup.Show(m_windowLeftPx + static_cast<int>(std::lround(l.centerX * m_dpiScale)),
                                      m_windowTopPx +
                                          static_cast<int>(std::lround((isTop ? (l.y + l.height) : l.y) * m_dpiScale)),
                                      m_theme, m_dpiScale);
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
                m_config.desktopWidgetsEnabled = true;
                for (auto& w : m_config.widgets) w.enabled = true;
                ApplySuiteModules();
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
                // 实时压测「启用顶部 macOS 毛玻璃菜单栏（Finder）」切换无卡死，并返回最新工作区 top (px)
                DockConfig next = m_config;
                next.menuBarEnabled = (wParam != 0);
                ApplyLiveConfig(next, false);
                m_settings.SyncConfig(m_config);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (m_monitor && GetMonitorInfoW(m_monitor, &mi)) {
                    return static_cast<LRESULT>(mi.rcWork.top);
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
                if (wParam == 1) {
                    if (!m_launchpad.IsVisible()) ToggleLaunchpad();
                    const size_t added = m_launchpad.AddCustomAppPaths({L"C:\\Windows\\System32\\notepad.exe"});
                    return static_cast<LRESULT>(added);
                }
                if (wParam == 2) {
                    // 清理测试项，不污染用户真实配置
                    m_config.launchpadCustomApps.erase(
                        std::remove_if(m_config.launchpadCustomApps.begin(), m_config.launchpadCustomApps.end(),
                                       [](const DockItemConfig& c) {
                                           return AppResolver::NormalizeLower(c.target) ==
                                                  L"c:\\windows\\system32\\notepad.exe";
                                       }),
                        m_config.launchpadCustomApps.end());
                    SaveConfigSync(m_config);
                    m_launchpad.SyncConfig(m_config, m_theme);
                    m_settings.SyncConfig(m_config);
                    return static_cast<LRESULT>(m_config.launchpadCustomApps.size());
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
                if (wParam == 0 || wParam == 1) {
                    DockConfig next = m_config;
                    next.hideOnMaximized = (wParam == 1);
                    if (next.hideOnMaximized) next.dockHideOnMaximized = false;
                    ApplyLiveConfig(next, false);
                    CheckOcclusion();
                    m_settings.SyncConfig(m_config);
                }
                return m_config.hideOnMaximized ? 1 : 0;
            }
            if (lParam == 33) {
                // 实时验证「窗口最大化时仅隐藏 Dock 栏（保留顶部菜单栏）」开关、Dock 隐藏状态与菜单栏常驻状态
                if (wParam == 0 || wParam == 1) {
                    DockConfig next = m_config;
                    next.dockHideOnMaximized = (wParam == 1);
                    if (next.dockHideOnMaximized) next.hideOnMaximized = false;
                    ApplyLiveConfig(next, false);
                    CheckOcclusion();
                    m_settings.SyncConfig(m_config);
                }
                const int flagBit = m_config.dockHideOnMaximized ? 1 : 0;
                const int dockHiddenBit = m_occludedHide ? 2 : 0;
                const int menuVisibleBit =
                    (m_menuBar.IsEnabled() && !m_menuBar.EffectiveAutoHide()) ? 4 : 0;
                return static_cast<LRESULT>(flagBit | dockHiddenBit | menuVisibleBit);
            }
            if (lParam == 34) {
                // 返回实测 Dock/Genie 动画帧率 * 100（如 14400 = 144.00 FPS，用于高刷验证）
                if (wParam == 1) {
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
                if (wParam == 1) {
                    POINT dropPt{(m_monitorLeftPx + m_monitorRightPx) / 2, m_monitorBottomPx - 36};
                    HandleExternalDrop(dropPt, {L"C:\\Users\\Public\\Desktop\\Google Chrome.lnk"});
                }
                return static_cast<LRESULT>((m_floatingTip.IsVisible() ? 1 : 0) |
                                            ((m_floatingTip.ShowCount() & 0xFF) << 8));
            }
            if (lParam == 39) {
                if (wParam == 0) {
                    SaveConfigSync(m_config);
                    return 1;
                }
                if (wParam == 1) {
                    DockConfig next = m_config;
                    next.dockTheme = L"lume_liquid";
                    next.widgetTransparent = true;
                    ApplyLiveConfig(next, true);
                    SaveConfigSync(m_config);
                    return (m_config.dockTheme == L"lume_liquid" && m_config.widgetTransparent) ? 1 : 0;
                }
                if (wParam == 2) {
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
                    if (!m_secondaryDocks.empty()) {
                        return checkSecVisibleOnThread() ? 1 : 0;
                    }
                    auto sec = std::make_unique<SecondaryDockWindow>();
                    SecondaryDockWindow::Callbacks cbs{};
                    cbs.onWake = [this]() { Wake(); };
                    sec->Initialize(m_hInst, m_comp, m_gfx, m_monitor, m_config, m_theme, std::move(cbs),
                                    QuerySecondaryTopMenuReservePx(m_monitor));
                    std::vector<SecondaryDockSlotView> views;
                    for (const auto& item : m_items) {
                        if (!item) continue;
                        SecondaryDockSlotView v{};
                        v.kind = item->kind;
                        v.name = item->config.name;
                        v.running = item->running;
                        v.iconSurface = item->surface;
                        views.push_back(std::move(v));
                    }
                    sec->SyncSlots(views);
                    sec->CheckOcclusion(m_gameModeActive);
                    sec->Step(0.016f, false);
                    const bool ok = checkSecVisibleOnThread();
                    sec->Shutdown();
                    return ok ? 1 : 0;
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
                } else {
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
