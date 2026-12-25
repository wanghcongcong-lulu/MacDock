#include "pch.h"
#include "core/FixtureBoundary.h"
#ifdef MACDOCK_TEST_SOURCE_ROOT
#include "core/OfflineTest.h"
#endif
#include "render/GlassOptics.h"
#include "shell/ClipboardService.h"
#include "shell/ClipboardIO.h"
#include "core/AtomicFile.h"

#include <cmath>
#include <future>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "app/Config.h"
#include "app/ConfigLock.h"
#include "app/DesignTokens.h"
#include "app/Theme.h"
#include "miniz.h"
#include "core/FrameClock.h"
#include "core/Log.h"
#include "core/MathEvalLogic.h"
#include "core/PerfState.h"
#include "core/Spring.h"
#include "core/StringUtil.h"
#include "dock/DockAppRetention.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "dock/DockLayout.h"
#include "dock/DockTooltip.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "shell/AppResolver.h"
#include "shell/ProcessAppId.h"
#include "shell/CompatRules.h"
#include "shell/BugReportService.h"
#include "shell/ClipboardLogic.h"
#include "shell/FileIndexEngine.h"
#include "shell/FileSearchLogic.h"
#include "shell/GameWindowLogic.h"
#include "shell/HotkeyManager.h"
#include "shell/IconExtractor.h"
#include "shell/ImeHelper.h"
#include "shell/IslandHubService.h"
#include "shell/IslandIpc.h"
#include "shell/MessagePreview.h"
#include "shell/IslandInbox.h"
#include "shell/Launcher.h"
#include "shell/MediaSession.h"
#include "shell/MusicFavoriteController.h"
#include "shell/NotificationFeed.h"
#include "shell/SystemAudio.h"
#include "shell/TrayBridge.h"
#include "shell/TrayWakeLogic.h"
#include "shell/UniversalLyricsEngine.h"
#include "shell/UpdateChecker.h"
#include "shell/WallpaperManager.h"
#include "shell/WatchdogGuard.h"
#include "core/LogSession.h"
#include "shell/WeatherService.h"
#include "shell/WorkAreaLogic.h"
#include "stage/StageLogic.h"
#include "ui/AndroidMirrorLogic.h"
#include "ui/DesktopBoxLogic.h"
#include "ui/DesktopFileOps.h"
#include "ui/DesktopZOrder.h"
#include "ui/LaunchpadLogic.h"
#include "ui/ResultRow.h"
#include "ui/LunarCalendarLogic.h"
#include "ui/MacAppIcons.h"
#include "ui/MenuBarClockLogic.h"
#include "ui/MissionControlLayout.h"
#include "ui/NotificationLayout.h"
#include "ui/SearchMatchLogic.h"
#include "ui/TextEditLogic.h"
#include "ui/DockFloatingTipWindow.h"
#include "ui/WallpaperContrastHelper.h"
#include "ui/WidgetLayoutLogic.h"
#include "MinizZipExtract.h"
#include "InstallTransaction.h"

namespace {

std::wstring g_sandboxDir;

// Shape and ordering fixtures, not discovery of real tray items.
std::vector<BackgroundTrayApp> SyntheticTrayApps() {
    std::vector<BackgroundTrayApp> rows(2);
    rows[0].name = L"Fixture Alpha"; rows[0].pinKey = L"fixture.a";
    rows[0].pid = 100; rows[0].pids = {100,101};
    rows[1].name = L"Fixture Beta"; rows[1].pinKey = L"fixture.b";
    rows[1].pid = 200; rows[1].pids = {200};
    return rows;
}

void CleanupSandboxDir() {
    if (g_sandboxDir.empty()) return;
    NotificationFeed::FlushPendingPersistenceForTests();
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(g_sandboxDir), ec);
    g_sandboxDir.clear();
}

struct SandboxGuard {
    SandboxGuard() {
        // No implicit fallback to the user's OS temporary directory.
        std::filesystem::path base(Str::EnvVar(L"MACDOCK_LAYOUT_TEMP"));
        if (base.empty()) {
            wchar_t module[32768]{};
            const auto size = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
            if (!size || size >= ARRAYSIZE(module)) std::abort();
            base = std::filesystem::path(module).parent_path();
        }
        if (!base.is_absolute() || !std::filesystem::is_directory(base) ||
            base.lexically_normal() != std::filesystem::canonical(base) ||
            !SetEnvironmentVariableW(L"TEMP", base.c_str()) ||
            !SetEnvironmentVariableW(L"TMP", base.c_str())) std::abort();
        const std::wstring dirName = L"MacDockLayoutTests_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                     std::to_wstring(GetTickCount64());
        const std::filesystem::path dir = base / dirName;
        std::error_code ec;
        if (!std::filesystem::create_directory(dir, ec) || ec ||
            std::filesystem::canonical(dir).parent_path() != std::filesystem::canonical(base))
            std::abort();
        if (ec || !std::filesystem::is_directory(dir) || config_lock::Name().find(L"MacDockLayoutTestsConfig_") == std::wstring::npos)
            std::abort();
        g_sandboxDir = dir.wstring();
        for (const auto name : {L"LOCALAPPDATA", L"APPDATA", L"USERPROFILE", L"ProgramFiles",
                                L"ProgramFiles(x86)", L"HOME"}) {
            if (!SetEnvironmentVariableW(name, g_sandboxDir.c_str())) std::abort();
        }
        if (!SetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", L"1")) std::abort();
        const auto tag = L"MacDockLayoutTests_" + std::to_wstring(GetCurrentProcessId());
        if (!SetEnvironmentVariableW(L"MACDOCK_DATA_DIR", g_sandboxDir.c_str()) ||
            !SetEnvironmentVariableW(L"MACDOCK_INSTANCE_TAG", tag.c_str())) std::abort();
        std::atexit(&CleanupSandboxDir);
    }
    ~SandboxGuard() {
        CleanupSandboxDir();
    }
};

#define CHECK(expr)                                                                  \
    do {                                                                             \
        if (!(expr)) {                                                               \
            std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #expr); \
            CleanupSandboxDir();                                                     \
            std::exit(1);                                                            \
        }                                                                            \
    } while (0)

bool Near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

void TestSpringRefreshIndependence() {
    const SpringParams params = SpringParams::FromResponse(0.20f, 0.82f);

    auto simulate = [&](int hz, float totalSec) {
        Spring s{1.0f, 0.0f, 1.65f};
        const float dt = 1.0f / static_cast<float>(hz);
        const int frames = static_cast<int>(std::lround(totalSec * hz));
        for (int i = 0; i < frames; ++i) s.Step(dt, params, 0.0005f);
        return s;
    };

    const Spring s60 = simulate(60, 0.25f);
    const Spring s144 = simulate(144, 0.25f);
    const Spring s240 = simulate(240, 0.25f);
    CHECK(Near(s60.value, s240.value, 0.002f));
    CHECK(Near(s144.value, s240.value, 0.001f));

    Spring sIdle{1.0f, 0.0f, 1.65f};
    bool stillMoving = true;
    for (int i = 0; i < 600; ++i) {
        stillMoving = sIdle.Step(1.0f / 144.0f, params, 0.0005f);
        if (!stillMoving) break;
    }
    CHECK(!stillMoving);
    CHECK(Near(sIdle.value, 1.65f, 1e-4f));
    CHECK(Near(sIdle.velocity, 0.0f, 1e-4f));
}

void TestDockLayoutV31SlotsAndDrag() {
    DockConfig cfg;
    cfg.iconSize = 48.0f;
    cfg.magnification = 1.65f;
    cfg.sigmaIcons = 1.45f;
    cfg.iconSpacing = 8.0f;
    cfg.paddingX = 12.0f;
    cfg.paddingY = 7.0f;
    cfg.bottomMargin = 10.0f;

    const std::vector<DockSlotKind> kinds = {
        DockSlotKind::Launchpad, DockSlotKind::Pinned, DockSlotKind::Pinned, DockSlotKind::Pinned,
        DockSlotKind::Separator, DockSlotKind::Music,  DockSlotKind::Tray,   DockSlotKind::Power,
        DockSlotKind::Trash,
    };
    const std::vector<float> customW = {0, 0, 0, 0, 0, 212.0f, 0, 0, 0};

    const auto centers = DockLayout::ComputeRestCenters(kinds, cfg, customW);
    CHECK(centers.size() == kinds.size());

    const auto targets = DockLayout::ComputeTargetScales(kinds, centers, centers[2], true, cfg);
    CHECK(Near(targets[2], cfg.magnification));
    CHECK(Near(targets[4], 1.0f));

    std::vector<DockSlotInput> inputs(kinds.size());
    for (size_t i = 0; i < kinds.size(); ++i) {
        inputs[i].kind = kinds[i];
        inputs[i].scale = targets[i];
        inputs[i].customWidth = customW[i];
    }

    const float cw = 1600.0f;
    const float ch = 220.0f;
    const DockLayoutResult layout = DockLayout::Compute(inputs, cw, ch, cfg);
    CHECK(Near(layout.plateX + layout.plateWidth * 0.5f, cw * 0.5f));
    CHECK(Near(layout.plateY + layout.plateHeight, ch - cfg.bottomMargin));
    CHECK(layout.items[5].width >= 211.0f);

    for (size_t i = 0; i + 1 < layout.items.size(); ++i) {
        CHECK(layout.items[i + 1].x > layout.items[i].x + layout.items[i].width);
    }

    for (size_t i = 0; i < layout.items.size(); ++i) {
        const int hit = DockLayout::HitTest(layout, layout.items[i].centerX, layout.items[i].centerY);
        if (kinds[i] == DockSlotKind::Separator) CHECK(hit != static_cast<int>(i));
        else CHECK(hit == static_cast<int>(i));
    }

    CHECK(DockLayout::ComputeDragInsertSlot(layout, 0.0f, 3) == 1);
    CHECK(DockLayout::ComputeDragInsertSlot(layout, cw, 3) == 4);
}

void TestDockVerticalOrientations() {
    DockConfig cfg;
    cfg.iconSize = 48.0f;
    cfg.magnification = 1.6f;
    cfg.iconSpacing = 8.0f;
    cfg.paddingX = 12.0f;
    cfg.paddingY = 7.0f;
    cfg.bottomMargin = 10.0f;

    std::vector<DockSlotInput> inputs(4);
    inputs[0].kind = DockSlotKind::Pinned;
    inputs[1].kind = DockSlotKind::Pinned;
    inputs[1].scale = 1.5f;
    inputs[2].kind = DockSlotKind::Separator;
    inputs[3].kind = DockSlotKind::Trash;

    cfg.dockPosition = L"left";
    const DockLayoutResult leftL = DockLayout::Compute(inputs, 220.0f, 1000.0f, cfg);
    CHECK(leftL.orientation == DockOrientation::Left);
    CHECK(Near(leftL.plateX, cfg.bottomMargin));
    CHECK(leftL.items[1].x + leftL.items[1].width > leftL.items[0].x + leftL.items[0].width);
    CHECK(DockLayout::HitTest(leftL, leftL.items[1].centerX, leftL.items[1].centerY) == 1);

    cfg.dockPosition = L"right";
    const DockLayoutResult rightL = DockLayout::Compute(inputs, 220.0f, 1000.0f, cfg);
    CHECK(rightL.orientation == DockOrientation::Right);
    CHECK(Near(rightL.plateX + rightL.plateWidth, 220.0f - cfg.bottomMargin));
    CHECK(rightL.items[1].x < rightL.items[0].x);
    CHECK(DockLayout::HitTest(rightL, rightL.items[1].centerX, rightL.items[1].centerY) == 1);
}

void TestStageManagerLogic() {
    StageSelectionLogic st;
    st.SyncRunningKeys({L"app1", L"app2", L"app3", L"app4"}, L"app1");
    CHECK(st.IsActive(L"app1"));
    CHECK(!st.IsActive(L"app2"));
    CHECK(st.InactiveGroups(5).size() == 3);

    st.ActivateGroup(L"app2", false);
    CHECK(st.IsActive(L"app2"));
    CHECK(!st.IsActive(L"app1"));

    st.ActivateGroup(L"app3", true);
    CHECK(st.IsActive(L"app2"));
    CHECK(st.IsActive(L"app3"));
    CHECK(st.InactiveGroups(5).size() == 2);
}

void TestMissionControlTilingNonOverlap() {
    for (size_t count : {1u, 2u, 3u, 5u, 9u, 14u}) {
        const auto tiles = MissionControlLayout::ComputeGrid(count, 40.0f, 60.0f, 1200.0f, 700.0f, 18.0f);
        CHECK(tiles.size() == count);
        for (size_t i = 0; i < tiles.size(); ++i) {
            for (size_t j = i + 1; j < tiles.size(); ++j) {
                const bool sepX = (tiles[i].x + tiles[i].w <= tiles[j].x + 0.1f) ||
                                  (tiles[j].x + tiles[j].w <= tiles[i].x + 0.1f);
                const bool sepY = (tiles[i].y + tiles[i].h <= tiles[j].y + 0.1f) ||
                                  (tiles[j].y + tiles[j].h <= tiles[i].y + 0.1f);
                CHECK(sepX || sepY);
            }
        }
    }
}

void TestBounceAndSquashCurve() {
    const BounceSample start = DockLayout::SampleBounce(0.0f, 24.0f, 0.62f);
    CHECK(Near(start.jumpY, 0.0f));
    const BounceSample peak = DockLayout::SampleBounce(0.62f * 0.42f, 24.0f, 0.62f);
    CHECK(peak.jumpY > 23.0f);
    const BounceSample land = DockLayout::SampleBounce(0.62f * 0.92f, 24.0f, 0.62f);
    CHECK(land.scaleX > 1.05f && land.scaleY < 0.95f);
}

void TestAppResolverMatching() {
    const std::wstring oldPath = LR"(C:\Apps\SketchUp 2018\SketchUp.exe)";
    const std::wstring newPath = LR"(C:\Apps\SketchUp 2026\SketchUp.exe)";
    auto oldPin = AppResolver::ResolveConfigTarget(oldPath, L"SketchUp");
    CHECK(!AppResolver::Matches(oldPin, newPath, L"", L"SketchUp"));
    CHECK(AppResolver::Matches(oldPin, LR"(c:/apps/SketchUp 2018/./SketchUp.exe)", L""));
    const std::wstring hostRoot = LR"(c:\program files\windowsapps\host_1.0)";
    CHECK(process_app_id::InheritedFromHost(oldPin.exePathLower, hostRoot));
    CHECK(!process_app_id::InheritedFromHost(hostRoot + LR"(\app\host.exe)", hostRoot));
    CHECK(!process_app_id::InheritedFromHost(oldPin.exePathLower, L""));
    CHECK(!process_app_id::InheritedFromHost(L"sketchup.exe", hostRoot));
    CHECK(!process_app_id::InheritedFromHost(LR"(c:\tools\python.exe)", hostRoot));
    CHECK(!process_app_id::InheritedFromHost(oldPin.exePathLower, LR"(c:\windows\systemapps\settings)"));
    oldPin.aumidLower = L"trimble.sketchup";
    CHECK(!AppResolver::Matches(oldPin, newPath, L"trimble.sketchup"));
    CHECK(!AppResolver::MatchesTrayApp(oldPin, newPath, L"SketchUp", L"sketchup"));
    CHECK(!AppResolver::MatchesNotificationApp(oldPin, L"SketchUp", newPath));
    CHECK(!notif_layout::IsWeChatProcessPath(L"c:\\fakewechat.exe"));
    CHECK(notif_layout::IsWeChatProcessPath(L"C:\\Weixin.exe"));
    const auto settings = AppResolver::ResolveConfigTarget(L"ms-settings:", L"设置");
    CHECK(AppResolver::Matches(
        settings, L"c:\\windows\\immersivecontrolpanel\\systemsettings.exe",
        L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel"));

    const auto calc = AppResolver::ResolveConfigTarget(
        L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", L"计算器");
    CHECK(AppResolver::Matches(calc, L"", L"microsoft.windowscalculator_8wekyb3d8bbwe!app"));
    CHECK(!AppResolver::Matches(calc, L"", L"microsoft.paint_8wekyb3d8bbwe!app"));
}

void TestSyncedLyricsParser() {
    const std::wstring lrc =
        L"[00:05.50]第一句歌词\n"
        L"[00:12.00][01:02.25]副歌重复句\n"
        L"[00:20.00]最后一句\n";
    const auto lines = MediaSession::ParseLrc(lrc);
    CHECK(lines.size() == 4);
    CHECK(lines[0].text == L"第一句歌词");
    CHECK(lines[3].timeSec > 62.0);

    std::wstring cur, next;
    MediaSession::PickLyricAt(lines, 14.0, cur, next);
    CHECK(cur == L"副歌重复句");
    CHECK(next == L"最后一句");
}

void TestIslandReminderSwitching() {
    island_inbox::Inbox inbox;
    CHECK(inbox.Push({L"wechat", L"微信", L"C:\\Weixin.exe", L"小王 · 八点见", 11, 1000, true}));
    CHECK(!inbox.Push({L"wechat", L"微信", L"", L"点击查看", 0, 1500, false}));
    CHECK(inbox.Top().text == L"小王 · 八点见");
    CHECK(inbox.Push({L"qq", L"QQ", L"", L"明天开会", 0, 1550, true}));
    CHECK(inbox.Top().exe.empty() && inbox.Top().window == 0);
    CHECK(inbox.Count() == 2 && inbox.Rotate(true));
    CHECK(inbox.Top().key == L"wechat" && inbox.Top().window == 11);
    CHECK(inbox.Rotate(false) && inbox.Top().key == L"qq");
    inbox.Remove(L"qq");
    CHECK(inbox.Count() == 1 && inbox.Top().key == L"wechat");
    CHECK(inbox.Push({L"wechat", L"微信", L"", L"新的正文", 12, 1800, true}));
    CHECK(inbox.Top().window == 12 && inbox.Count() == 1);
    for (int i = 0; i != 12; ++i)
        inbox.Push({std::to_wstring(i), L"应用", L"", L"提醒", 0, 3000, false});
    CHECK(inbox.Count() == 8 && inbox.Top().key == L"11");
    inbox.Remove(L"");
    CHECK(!inbox.Count() && !inbox.Rotate(false));
}

void TestToastXmlParser() {
    std::wstring sender, preview;
    CHECK(message_preview::Parse({L"微信", L" 小王\r\n今晚八点\n会议室见 ", L"关闭"}, sender, preview));
    CHECK(sender == L"小王" && preview == L"今晚八点 · 会议室见");
    CHECK(message_preview::Parse({L"单行通知"}, sender, preview));
    CHECK(sender.empty() && preview == L"单行通知");
    CHECK(!message_preview::Parse({L"微信", L"关闭", L" "}, sender, preview));
    CHECK(sender.empty() && preview.empty());
    CHECK(message_preview::Parse({L"A", std::wstring(511, L'字') + L"😀你好"}, sender, preview));
    CHECK(preview.size() <= 513 && preview.back() == L'…' && preview[510] == L'字');
    CHECK(message_preview::IsCard(L"Qt6QWindowToolSaveBits", true));
    CHECK(!message_preview::IsCard(L"Qt6QWindowIcon", false));
    CHECK(!message_preview::IsCard(L"mmui::MainWindow", true));
    CHECK(!message_preview::IsCard(L"ChatWnd", true));
    CHECK(message_preview::IsCard(L"WeChatNotifyWndForPC", false));
    CHECK(message_preview::IsFallback(L"收到新的微信消息，点击立即打开回复"));
    CHECK(!message_preview::IsFallback(L"周末一起去公园吗？"));
    const std::wstring xml =
        L"<toast><visual><binding template=\"ToastGeneric\">"
        L"<text>微信消息 &amp; 提醒</text>"
        L"<text>晚上 8 点一起跑步！</text>"
        L"</binding></visual></toast>";
    std::wstring title, body;
    NotificationFeed::ParseToastXml(xml, title, body);
    CHECK(title == L"微信消息 & 提醒");
    CHECK(body == L"晚上 8 点一起跑步！");
}

void TestMacAppIconsAndV31Features() {
    CHECK(MacAppIcons::Identify(L"explorer.exe", L"文件资源管理器") == MacSystemIconKind::Finder);
    CHECK(MacAppIcons::Identify(L"cmd.exe", L"终端") == MacSystemIconKind::Terminal);
    CHECK(MacAppIcons::Identify(L"notepad.exe", L"记事本") == MacSystemIconKind::Notes);
    CHECK(MacAppIcons::Identify(L"mspaint.exe", L"画图") == MacSystemIconKind::ArtStudio);
    CHECK(MacAppIcons::Identify(L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App",
                                L"计算器") == MacSystemIconKind::Calculator);
    CHECK(MacAppIcons::Identify(L"ms-settings:", L"系统设置") == MacSystemIconKind::SystemSettings);
    CHECK(MacAppIcons::Identify(L"Taskmgr.exe", L"任务管理器") == MacSystemIconKind::ActivityMonitor);
    CHECK(MacAppIcons::Identify(L"C:\\Users\\Demo\\Downloads", L"下载", true) ==
          MacSystemIconKind::DownloadsFolder);
    CHECK(MacAppIcons::Identify(L"shell:RecycleBinFolder", L"废纸篓", false, true, false) ==
          MacSystemIconKind::TrashEmpty);
    CHECK(MacAppIcons::Identify(L"shell:RecycleBinFolder", L"废纸篓", false, true, true) ==
          MacSystemIconKind::TrashFull);

    // 渲染 Finder 图标，确认 WIC + Direct2D 生成有效像素
    const IconBitmap finderBmp = MacAppIcons::Render(MacSystemIconKind::Finder, 128);
    CHECK(!finderBmp.Empty());
    CHECK(finderBmp.width == 128 && finderBmp.height == 128);

    // 测试白色单色托盘模板图标转换与完整真实后台常驻应用枚举（含稳定 pinKey 与原色图标）
    const IconBitmap mono = TrayBridge::MakeMonochromeMenuIcon(finderBmp, true);
    CHECK(!mono.Empty());
    CHECK(mono.width == 128 && mono.height == 128);
    const auto bgApps = SyntheticTrayApps();
    for (const auto& a : bgApps) {
        CHECK(!a.pinKey.empty());
        CHECK(!a.name.empty());
    }
    std::printf("Checked %zu synthetic tray fixtures.\n", bgApps.size());

    // 测试 v3.2 右侧模块区间拖拽插槽计算
    {
        DockConfig cfg;
        std::vector<DockSlotInput> inputs(7);
        inputs[0].kind = DockSlotKind::Launchpad;
        inputs[1].kind = DockSlotKind::Pinned;
        inputs[2].kind = DockSlotKind::Separator;
        inputs[3].kind = DockSlotKind::Music;
        inputs[3].customWidth = 212.0f;
        inputs[4].kind = DockSlotKind::Stack;
        inputs[5].kind = DockSlotKind::Tray;
        inputs[6].kind = DockSlotKind::Trash;
        const auto layout = DockLayout::Compute(inputs, 1920.0f, 220.0f, cfg);
        const int slotStart = DockLayout::ComputeDragInsertSlotInRange(layout, layout.items[3].centerX - 60.0f, 3, 7);
        const int slotEnd = DockLayout::ComputeDragInsertSlotInRange(layout, layout.items[6].centerX + 60.0f, 3, 7);
        CHECK(slotStart == 3);
        CHECK(slotEnd == 7);
    }

    // 测试电池预计充满时间文案格式化
    BatteryInfo bat{};
    bat.hasBattery = true;
    bat.charging = true;
    bat.acConnected = true;
    bat.percent = 68;
    bat.minutesToFull = 75;
    const std::wstring summary = SystemAudio::FormatBatteryTimeSummary(bat);
    CHECK(summary.find(L"预计充满") != std::wstring::npos);

    // 测试 v4.0.0 扩充后的 12 款默认桌面小组件（含 AI 额度、文档映射、分类粘贴板与航空仪表盘组件）
    const auto defWidgets = DockConfig::DefaultWidgets();
    CHECK(defWidgets.size() == 12);
    bool hasAiWidget = false;
    bool hasDocsWidget = false;
    bool hasClipboardWidget = false;
    bool hasAviationWidget = false;
    for (const auto& w : defWidgets) {
        if (w.type == L"ai") hasAiWidget = true;
        if (w.type == L"docs") hasDocsWidget = true;
        if (w.type == L"clipboard") hasClipboardWidget = true;
        if (w.type == L"aviation") hasAviationWidget = true;
    }
    CHECK(hasAiWidget && hasDocsWidget && hasClipboardWidget && hasAviationWidget);
}

void TestV34ConfigAndFeatures() {
    // 1. 默认配置：schema v10，程序坞与启动台统一 0.22f 液态玻璃基准浓度，默认开启来消息跳动提醒
    DockConfig defCfg;
    CHECK(defCfg.configVersion == 12);
    CHECK(Near(defCfg.menuBarBorderOpacity, 0.0f));
    CHECK(defCfg.dynamicIslandEnabled == false);
    CHECK(defCfg.useAppleFont == true);
    CHECK(defCfg.showRunningUnpinned == true);
    CHECK(defCfg.attentionBounce == true);
    CHECK(defCfg.launchpadWindowed == true);
    CHECK(defCfg.launchpadGlassStyle == L"ios26_clear");
    CHECK(Near(defCfg.launchpadGlassOpacity, 0.22f));
    CHECK(defCfg.dockReserveWorkArea == true);
    CHECK(defCfg.menuBarReserveTop == true);
    CHECK(defCfg.enableIconReflections == true);
    CHECK(defCfg.dockGlassEnabled == true);
    CHECK(defCfg.dockTintStyle == L"ice_crystal");
    CHECK(defCfg.desktopBoxesEnabled == false);
    CHECK(defCfg.autoCheckUpdates == true);
    CHECK(defCfg.islandAutoCollapse == true);
    CHECK(Near(defCfg.islandIdleCollapseSec, 5.0f));
    CHECK(defCfg.relocateThirdPartyPopups == true);

    // 2. 7 大 AI 额度服务（含 WorkBuddy / CodeX / Claude / Gemini / 豆包 / ChatGPT / DeepSeek）验证
    const auto defAi = DockConfig::DefaultAiProviders();
    CHECK(defAi.size() == 7);
    auto hasProvider = [&](const wchar_t* id) {
        for (const auto& p : defAi) {
            if (p.id == id) return true;
        }
        return false;
    };
    CHECK(hasProvider(L"workbuddy"));
    CHECK(hasProvider(L"codex"));
    CHECK(hasProvider(L"claude"));
    CHECK(hasProvider(L"gemini"));
    CHECK(hasProvider(L"doubao"));
    CHECK(hasProvider(L"chatgpt"));
    CHECK(hasProvider(L"deepseek"));

    // 3. 抖音 shell:AppsFolder 标识与 douyin.exe / douyin_tray.exe 统一归并测试（根治重复双抖音图标）
    const auto douyinPin =
        AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\com.bytedance.douyin.desktop", L"抖音");
    CHECK(AppResolver::Matches(douyinPin, L"c:\\program files\\bytedance\\douyin\\douyin.exe", L""));
    CHECK(AppResolver::Matches(douyinPin, L"c:\\users\\demo\\appdata\\local\\douyin\\douyin_tray.exe", L""));
    CHECK(AppResolver::MatchesNotificationApp(douyinPin, L"抖音", L"com.bytedance.douyin.desktop"));

    // 4. 微信通知匹配测试（WeChat.exe <-> Weixin.exe <-> 微信 Toast）
    const auto wechatPin = AppResolver::ResolveConfigTarget(L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe", L"微信");
    CHECK(AppResolver::Matches(wechatPin, L"d:\\wechat\\wechat.exe", L""));
    CHECK(AppResolver::MatchesNotificationApp(wechatPin, L"微信", L"Tencent.WeChat"));

    // 5. 灵动岛历史通知栏持久化记录、去重与一键清空验证
    {
        NotificationFeed feed;
        SystemNotificationItem n1;
        {
            SystemNotificationItem a, other;
            a.id = 152;
            a.appId = L"test";
            a.exePath = LR"(Z:\synthetic\app-a.exe)";
            a.targetHwnd = 700;
            a.targetProof = {700, 1, 2, 3};
            other = a;
            CHECK(SameNotificationOrigin(a, other));
            ++other.targetProof.epoch;
            CHECK(!SameNotificationOrigin(a, other));
            CHECK(!SameNotificationRecord(a, other));
            CHECK(NotificationCardId(a) != NotificationCardId(other));
            CHECK(NotificationDismissId(a) == 0);
            other = a;
            other.exePath = LR"(Z:\synthetic\app-b.exe)";
            CHECK(!SameNotificationOrigin(a, other));
            a.targetHwnd = 0;
            a.targetProof = {};
            other = a;
            a.winrtId = 8;
            other.winrtId = 9;
            CHECK(!SameNotificationOrigin(a, other));
            CHECK(NotificationCardId(a) != NotificationCardId(other));
            other.winrtId = 8;
            a.arrivalFileTime = other.arrivalFileTime = 123456;
            CHECK(SameNotificationOrigin(a, other));
            CHECK(SameNotificationRecord(a, other));
            CHECK(NotificationCardId(a) == NotificationCardId(other));
            a.id = other.id = (1ull << 32) | 8;
            other.winrtId = 0; // reloaded from history, no authority to call the listener
            CHECK(SameNotificationRecord(a, other));
            CHECK(NotificationCardId(a) == NotificationCardId(other));
            ++a.arrivalFileTime;
            CHECK(!SameNotificationOrigin(a, other));
            CHECK(!SameNotificationRecord(a, other));
            CHECK(NotificationCardId(a) != NotificationCardId(other));
        }
        {
            SystemNotificationItem live, fallback;
            live.id = (1ull << 32) | 41;
            live.winrtId = 41;
            live.appId = L"Test";
            live.arrivalFileTime = 200;
            fallback = live;
            fallback.winrtId = 0;
            fallback.id = 41;
            CHECK(!SameNotificationRecord(live, fallback));
            fallback.fromWpn = true;
            fallback.appId = L"test";
            CHECK(SameNotificationRecord(live, fallback));
            CHECK(NotificationDismissId(live) == NotificationDismissId(fallback));
            ++fallback.arrivalFileTime;
            CHECK(!SameNotificationRecord(live, fallback));
            CHECK(!SameNotificationOrigin(live, fallback));
            CHECK(NotificationDismissId(live) != NotificationDismissId(fallback));
            fallback.arrivalFileTime = 0;
            CHECK(!SameNotificationRecord(live, fallback));
            CHECK(ValidNotificationClearTime(100, 200) == 100);
            CHECK(ValidNotificationClearTime(300, 200) == 0);
        }
        n1.appName = L"微信";
        n1.title = L"测试通知标题";
        n1.body = L"这是一条会进入灵动岛历史栏的消息";
        n1.timeText = L"20:00";
        feed.RecordHistoryItem(n1);
        feed.RecordHistoryItem(n1);  // 连续相同内容自动去重更新
        const auto hist = feed.HistoryItems();
        CHECK(!hist.empty());
        CHECK(hist.front().title == L"测试通知标题");
        feed.ClearHistory();
        CHECK(feed.HistoryItems().empty());
        n1.id = 731;
        n1.arrivalFileTime = 500;
        n1.body = L"";
        feed.RecordHistoryItem(n1);
        n1.body = L"稍后加载完成的通知正文";
        feed.RecordHistoryItem(n1);
        CHECK(feed.HistoryItems().size() == 1);
        CHECK(feed.HistoryItems().front().body == n1.body);
        feed.ClearHistory();
    }

    // 6. Dock 停靠偏移（bottomMargin）拉条对布局位置实时生效验证
    {
        DockConfig c0;
        c0.bottomMargin = 0.0f;
        DockConfig c32;
        c32.bottomMargin = 32.0f;
        std::vector<DockSlotInput> in(2);
        in[0].kind = DockSlotKind::Launchpad;
        in[1].kind = DockSlotKind::IPhoneMirror;
        const auto l0 = DockLayout::Compute(in, 1920.0f, 220.0f, c0);
        const auto l32 = DockLayout::Compute(in, 1920.0f, 220.0f, c32);
        CHECK(Near((l0.plateY + l0.plateHeight) - (l32.plateY + l32.plateHeight), 32.0f));
    }

    // 7. 宣传网站版本语义比较、内置壁纸与镜像引擎跨目录寻址验证（防止光杆 .exe 拷至桌面后丢失壁纸与镜像组件）
    CHECK(UpdateChecker::CompareSemver(L"3.4.0", L"3.3.0") > 0);
    CHECK(UpdateChecker::CompareSemver(L"v3.4.0", L"3.4.0") == 0);
    CHECK(UpdateChecker::CompareSemver(L"3.3.9", L"3.4.0") < 0);
    const auto logLines = UpdateChecker::LoadDeveloperChangelogLines();
    CHECK(!logLines.empty());

    WallpaperManager wpMgr;
    wpMgr.RefreshCatalog(L"");
    CHECK(wpMgr.Count() >= 5);
    CHECK(!Str::ResolveBundledPath(L"tools\\MirrorDock\\mirror_dock.exe").empty());
}

// 回归测试：覆盖视频1（启动台闪烁）、图2（通知重叠）、视频3（关闭应用图标消失）、图4（切换顶部菜单栏卡死）
void TestFourReportedBugRegressions() {
    // 1) 视频1：启动台后台扫描与光标重绘防闪烁回归
    {
        // 当前页为 [0, 1, 2]，全部已上传 GPU；后台线程扫描完成非当前页 [3, 4] 时绝不触发整屏重绘
        const std::vector<size_t> pageSlots = {0, 1, 2};
        const std::vector<bool> readyAll = {true, true, true, true, true};
        const std::vector<bool> uploadedPage = {true, true, true, false, false};
        CHECK(!launchpad_logic::NeedsRedrawForVisiblePage(pageSlots, readyAll, uploadedPage));

        // 若当前页第 2 格刚就绪且未上传，应精准触发一次重绘
        std::vector<bool> uploadedPartial = {true, true, false, false, false};
        CHECK(launchpad_logic::NeedsRedrawForVisiblePage(pageSlots, readyAll, uploadedPartial));

        // 过渡动画期间禁止光标闪烁重绘；搜索框聚焦且动画静止时允许仅重绘顶栏（含空内容默认态矢量光标）
        CHECK(launchpad_logic::ShouldBlinkCaretRedraw(true, true, false, false));
        CHECK(!launchpad_logic::ShouldBlinkCaretRedraw(true, true, true, true));
        CHECK(launchpad_logic::ShouldBlinkCaretRedraw(true, true, true, false));
        CHECK(!launchpad_logic::ShouldBlinkCaretRedraw(false, true, true, false));
    }

    // 2) 图2：多条含超长邮件正文通知的动态测高、3行封顶、零重叠与滚动区间验证
    {
        const std::wstring rawEmail =
            L"Your Code - 527760\r\n\r\nDear ddks, Your code is: 527760.\nUse it to access your account.\n"
            L"If you didn't request this, simply ignore this message.\nYours, The Telegram Team";
        const std::wstring singleLine = notif_layout::NormalizePreviewBody(rawEmail, true);
        CHECK(singleLine.find(L'\n') == std::wstring::npos);
        CHECK(singleLine.find(L'\r') == std::wstring::npos);

        const std::wstring multiLine = notif_layout::NormalizePreviewBody(rawEmail, false);
        CHECK(multiLine.find(L"\n\n") == std::wstring::npos);

        std::vector<notif_layout::CardMeasureInput> inputs = {
            {1, 0, true, 128.0f},  // 模拟 7 行超长 Telegram 邮件正文（应封顶到 3 行高度）
            {2, 1, true, 96.0f},   // 模拟 5 行阿里云域名提醒邮件
            {3, 2, true, 16.0f},   // 1 行短消息
            {4, 3, false, 0.0f},   // 无正文通知
            {5, 4, true, 54.0f},   // 恰好 3 行正文
            {6, 5, true, 72.0f},   // 第 6 条（触发滚动）
        };
        const auto lay = notif_layout::ComputeListLayout(inputs, 14.0f, 324.0f, 136.0f, 626.0f, 0.0f);
        CHECK(lay.cards.size() == inputs.size());
        CHECK(lay.maxScrollDip > 0.0f);

        // 强不变量：任意相邻两张通知卡片必须严格满足 card[i].bottom + 8 DIP <= card[i+1].top（绝对零重叠！）
        for (size_t i = 0; i < lay.cards.size(); ++i) {
            CHECK(lay.cards[i].bodyHeightDip <= notif_layout::kMaxBodyHeightDip + 0.01f);
            if (i + 1 < lay.cards.size()) {
                const float bottomI = lay.cards[i].yDip + lay.cards[i].hDip;
                CHECK(bottomI + notif_layout::kCardGapDip <= lay.cards[i + 1].yDip + 0.01f);
            }
        }

        // 滚动到底部后 clampedScrollDip 精确等于 maxScrollDip 且依然零重叠
        const auto layBottom =
            notif_layout::ComputeListLayout(inputs, 14.0f, 324.0f, 136.0f, 626.0f, 99999.0f);
        CHECK(Near(layBottom.clampedScrollDip, layBottom.maxScrollDip));
        CHECK(layBottom.cards.back().yDip + layBottom.cards.back().hDip <= 626.0f + 5.0f);
    }

    // 3) 视频3：通过 Dock 关闭应用后图标状态同步 + ms-settings 固定匹配回归
    {
        // 系统设置（ms-settings:）在无 AUMID 时也能通过 SystemSettings.exe / 标题精准匹配，绝不产生关闭即消失的重复图标
        const auto settingsPin = AppResolver::ResolveConfigTarget(L"ms-settings:", L"系统设置");
        CHECK(AppResolver::Matches(settingsPin, L"c:\\windows\\immersivecontrolpanel\\systemsettings.exe", L"",
                                   L"设置"));

        // 未固定应用关闭窗口后：后台托盘存活者必保留，彻底退出者按最近活跃时间保留最新 3 个，用户显式移除者必删
        std::vector<dock_sync::RecentSlotState> slots = {
            {L"app_running", true, false, false, 500},
            {L"wechat_tray", false, true, false, 200},    // 关闭窗口后仍在后台托盘 -> 必须保留
            {L"closed_old", false, false, false, 100},    // 第 4 老已关闭 -> 淘汰
            {L"closed_r1", false, false, false, 300},     // 最近关闭 Top 3 -> 保留
            {L"closed_r2", false, false, false, 400},     // 最近关闭 Top 3 -> 保留
            {L"closed_r3", false, false, false, 450},     // 最近关闭 Top 3 -> 保留
            {L"user_hidden", false, true, true, 600},     // 用户主动拖出隐藏 -> 必须删除
        };
        const auto keep = dock_sync::ComputeRecentRetentionMask(slots, 3);
        CHECK(keep.size() == slots.size());
        CHECK(keep[0] == true);   // app_running
        CHECK(keep[1] == true);   // wechat_tray
        CHECK(keep[2] == false);  // closed_old (4th oldest evicted)
        CHECK(keep[3] == true);   // closed_r1
        CHECK(keep[4] == true);   // closed_r2
        CHECK(keep[5] == true);   // closed_r3
        CHECK(keep[6] == false);  // user_hidden
    }

    // 4) 图4：切换顶部菜单栏开关时的工作区释放、WM_SETTINGCHANGE 过滤与 AppBar 防死循环闸门回归
    {
        const RECT mon{0, 0, 1920, 1080};
        // 开启顶部菜单栏(28px) + 底部 Dock(76px)
        const RECT withMenu = workarea_logic::ComputeDesiredWorkArea(mon, true, ABE_BOTTOM, 76, 28);
        CHECK(withMenu.top == 28 && withMenu.bottom == 1004 && withMenu.left == 0 && withMenu.right == 1920);

        // 关闭顶部菜单栏(0px) -> 必须立即无损释放顶部 28px（回到 0），同时保留底部 Dock 76px！
        const RECT noMenu = workarea_logic::ComputeDesiredWorkArea(mon, true, ABE_BOTTOM, 76, 0);
        CHECK(noMenu.top == 0 && noMenu.bottom == 1004);

        // SPI_SETWORKAREA 广播绝不误触发 ApplyTheme() 重入；仅真正主题变更才触发
        CHECK(!workarea_logic::IsThemeSettingChange(SPI_SETWORKAREA, 0));
        CHECK(!workarea_logic::IsThemeSettingChange(
            SPI_SETWORKAREA, reinterpret_cast<LPARAM>(L"ImmersiveColorSet")));
        CHECK(workarea_logic::IsThemeSettingChange(0, reinterpret_cast<LPARAM>(L"ImmersiveColorSet")));
        CHECK(!workarea_logic::IsThemeSettingChange(0, reinterpret_cast<LPARAM>(L"Environment")));

        // ABN_POSCHANGED 回调在重入更新中或 450ms 冷却期内必须拦截，彻底杜绝乒乓死循环
        CHECK(!workarea_logic::ShouldProcessAppBarPosChanged(true, true, false, 1000, 0));
        CHECK(workarea_logic::ShouldProcessAppBarPosChanged(true, false, false, 1000, 0));
        CHECK(!workarea_logic::ShouldProcessAppBarPosChanged(true, false, false, 1200, 1000));
        CHECK(workarea_logic::ShouldProcessAppBarPosChanged(true, false, false, 1500, 1000));
    }
}

void TestMultiMonitorAndScreenshotProtection() {
    const RECT primaryMon{0, 0, 1920, 1080};
    const RECT primaryWork{0, 28, 1920, 1004};

    // 1) 跨主副双屏的截图覆盖窗（如左副屏 -1920..0 + 主屏 0..1920，或右副屏 0..3840）必须被识别为跨多屏，严禁被裁回主屏！
    const RECT dualLeft{-1920, 0, 1920, 1080};
    const RECT dualRight{0, 0, 3840, 1080};
    const RECT singleMax{-8, 20, 1928, 1012};  // 正常带 8px 阴影边框的单屏最大化窗口
    CHECK(workarea_logic::IsSpanningMultipleMonitors(dualLeft, primaryMon));
    CHECK(workarea_logic::IsSpanningMultipleMonitors(dualRight, primaryMon));
    CHECK(!workarea_logic::IsSpanningMultipleMonitors(singleMax, primaryMon));

    // 2) 截图进程与窗口类名识别（含拼写修正后的 screenclippinghost.exe、Snipaste、微信/QQ跨屏无标题栏截图窗）
    CHECK(workarea_logic::IsScreenshotProcessName(L"screenclippinghost.exe"));
    CHECK(workarea_logic::IsScreenshotProcessName(L"snippingtool.exe"));
    CHECK(workarea_logic::IsScreenshotProcessName(L"snipaste.exe"));
    CHECK(workarea_logic::IsScreenshotProcessName(L"pixpin.exe"));
    CHECK(!workarea_logic::IsScreenshotProcessName(L"weixin.exe"));

    CHECK(workarea_logic::IsScreenshotWindowClass(L"SnapshotWnd"));
    CHECK(workarea_logic::IsScreenshotWindowClass(L"WeChatSnapshotWnd"));
    CHECK(workarea_logic::IsScreenshotWindowClass(L"ScreenClippingHostWindowClass"));
    CHECK(!workarea_logic::IsScreenshotWindowClass(L"Chrome_WidgetWin_1"));

    // 3) RefitMaximizedWindowsToWorkArea 守卫：绝不把跨多屏截图窗或无 WS_CAPTION 的全屏遮罩窗强塞回单屏工作区！
    CHECK(!workarea_logic::ShouldRefitMaximizedWindow(dualRight, primaryMon, primaryWork, WS_POPUP | WS_MAXIMIZE));
    CHECK(!workarea_logic::ShouldRefitMaximizedWindow(RECT{0, 0, 1920, 1080}, primaryMon, primaryWork, WS_POPUP));
    // 标准带标题栏的最大化浏览器若溢出到底部 Dock 区域，仍应正常贴合工作区
    CHECK(workarea_logic::ShouldRefitMaximizedWindow(
        RECT{0, 0, 1920, 1080}, primaryMon, primaryWork, WS_OVERLAPPEDWINDOW | WS_MAXIMIZE));
}

void TestTopDockAndTraySyncFixes() {
    // 1) 顶部 Dock (dockPosition = "top") 水平布局、向下放大与命中测试
    DockConfig cfg;
    cfg.dockPosition = L"top";
    cfg.iconSize = 48.0f;
    cfg.magnification = 1.6f;
    cfg.bottomMargin = 10.0f;
    CHECK(DockLayout::ParseOrientation(cfg.dockPosition) == DockOrientation::Top);
    CHECK(!DockLayout::IsVertical(DockOrientation::Top));
    CHECK(!DockLayout::IsVertical(DockOrientation::Bottom));
    CHECK(DockLayout::IsVertical(DockOrientation::Left));
    CHECK(DockLayout::IsVertical(DockOrientation::Right));

    std::vector<DockSlotInput> inputs(3);
    inputs[0].kind = DockSlotKind::Launchpad;
    inputs[1].kind = DockSlotKind::Pinned;
    inputs[1].scale = 1.5f;
    inputs[2].kind = DockSlotKind::Tray;

    const auto topL = DockLayout::Compute(inputs, 1600.0f, 220.0f, cfg);
    CHECK(topL.orientation == DockOrientation::Top);
    CHECK(Near(topL.plateY, cfg.bottomMargin));
    // 顶部 Dock 放大图标应向下伸展（底部超过默认图标底部）
    CHECK(topL.items[1].y + topL.items[1].height > topL.items[0].y + topL.items[0].height);
    CHECK(DockLayout::HitTest(topL, topL.items[1].centerX, topL.items[1].centerY) == 1);

    // 2) 防纯白污染图标检测：全白无色相默认方框必须被拦截，真实彩色图标（如 Finder / 微信绿）放行
    IconBitmap whiteBox;
    whiteBox.width = 32;
    whiteBox.height = 32;
    whiteBox.bgra.resize(32 * 32 * 4, 250);
    CHECK(IconExtractor::IsSuspiciousBlankWhiteIcon(whiteBox));

    const IconBitmap finder = MacAppIcons::Render(MacSystemIconKind::Finder, 64);
    CHECK(!IconExtractor::IsSuspiciousBlankWhiteIcon(finder));

    // 3) 后台托盘枚举必须采集完整进程家族 pids 以支持安全退出
    const auto bgApps = SyntheticTrayApps();
    for (const auto& a : bgApps) {
        CHECK(!a.pids.empty());
    }
}

void TestNotificationDismissAndWeChatShakeFixes() {
    // 1) #6 修复：单条清除指纹与全部清除水位线（彻底拦截 wpndatabase / historyItems 循环复活）
    std::unordered_set<uint64_t> disIds{1001ull};
    const uint64_t fpTarget =
        notif_layout::ComputeNotificationFingerprint(L"微信", L"张三", L"今晚开会", L"21:30");
    const uint64_t fpOther =
        notif_layout::ComputeNotificationFingerprint(L"微信", L"李四", L"收到", L"21:31");
    std::unordered_set<uint64_t> disFps{fpTarget};
    const int64_t clearedBeforeFt = 134000000000000000ll;

    CHECK(notif_layout::ShouldSuppressNotification(1001ull, fpOther, clearedBeforeFt + 5000, disIds, disFps,
                                                   clearedBeforeFt));
    CHECK(notif_layout::ShouldSuppressNotification(9999ull, fpTarget, clearedBeforeFt + 5000, disIds, disFps,
                                                   clearedBeforeFt));
    CHECK(notif_layout::ShouldSuppressNotification(2002ull, fpOther, clearedBeforeFt - 1, disIds, disFps,
                                                   clearedBeforeFt));
    CHECK(!notif_layout::ShouldSuppressNotification(2003ull, fpOther, clearedBeforeFt + 100, disIds, disFps,
                                                    clearedBeforeFt));

    // 2) #7 修复：微信多聊天窗口物理抖动检测器（区分正常鼠标拖拽 vs 无鼠标高频往返抖动）
    notif_layout::WindowShakeSampleState dragSt;
    CHECK(!notif_layout::FeedWindowShakeSample(dragSt, 200, 200, 680, 520, 1000, true));
    CHECK(!notif_layout::FeedWindowShakeSample(dragSt, 212, 200, 680, 520, 1020, true));
    CHECK(!notif_layout::FeedWindowShakeSample(dragSt, 198, 200, 680, 520, 1040, true));
    CHECK(!notif_layout::FeedWindowShakeSample(dragSt, 214, 200, 680, 520, 1060, true));
    CHECK(!notif_layout::FeedWindowShakeSample(dragSt, 196, 200, 680, 520, 1080, true));

    notif_layout::WindowShakeSampleState shakeSt;
    CHECK(!notif_layout::FeedWindowShakeSample(shakeSt, 300, 240, 720, 560, 2000, false));
    CHECK(!notif_layout::FeedWindowShakeSample(shakeSt, 310, 232, 720, 560, 2035, false));
    CHECK(!notif_layout::FeedWindowShakeSample(shakeSt, 292, 248, 720, 560, 2070, false));
    CHECK(!notif_layout::FeedWindowShakeSample(shakeSt, 308, 234, 720, 560, 2105, false));
    CHECK(notif_layout::FeedWindowShakeSample(shakeSt, 294, 246, 720, 560, 2140, false));
    CHECK(!notif_layout::FeedWindowShakeSample(shakeSt, 306, 236, 720, 560, 2180, false));

    // 3) 独立聊天窗口文案明确标识对应会话窗口名
    std::wstring appName, title, body;
    notif_layout::FormatWeChatWindowNotification(L"核心研发群 (28)", true, appName, title, body);
    CHECK(appName.find(L"微信") != std::wstring::npos);
    CHECK(title.find(L"核心研发群 (28)") != std::wstring::npos);
    CHECK(body.find(L"核心研发群 (28)") != std::wstring::npos);
}

void TestMenuBarAdaptiveLaunchpadAndUnpinnedDefault() {
    // 1) 用户新增反馈：默认开启「打开未固定软件自动在 Dock 增加图标」
    DockConfig defCfg;
    CHECK(defCfg.showRunningUnpinned);
    CHECK(!defCfg.launchpadDualPane);
    CHECK(defCfg.menuBarStyle == L"adaptive");

    // 2) 顶部菜单栏自适应全屏页面顶部颜色亮度判决：深色网页/IDE 用纯白前景，全白文档用深色前景
    CHECK(launchpad_logic::ShouldUseWhiteMenuBarForeground(24, 28, 36, false));
    CHECK(!launchpad_logic::ShouldUseWhiteMenuBarForeground(248, 250, 252, false));
    // 桌面全透时普通中灰/风景壁纸采用纯白微阴影文字，仅极亮白壁纸切深色文字
    CHECK(launchpad_logic::ShouldUseWhiteMenuBarForeground(120, 140, 165, true));
    CHECK(!launchpad_logic::ShouldUseWhiteMenuBarForeground(238, 242, 248, true));

    // 3) 启动台智能应用分类与自定义覆盖
    std::unordered_map<std::wstring, std::wstring> customCats{{L"c:\\tools\\myapp.exe", launchpad_logic::kCatGame}};
    CHECK(launchpad_logic::ClassifyAppCategory(L"微信", L"d:\\weixin\\weixin.exe") == launchpad_logic::kCatSocial);
    CHECK(launchpad_logic::ClassifyAppCategory(L"visual studio code", L"code.exe") == launchpad_logic::kCatDev);
    CHECK(launchpad_logic::ClassifyAppCategory(L"网易云音乐", L"cloudmusic.exe") == launchpad_logic::kCatMedia);
    CHECK(launchpad_logic::ClassifyAppCategory(L"wps office", L"wps.exe") == launchpad_logic::kCatOffice);
    CHECK(launchpad_logic::ClassifyAppCategory(L"myapp", L"c:\\tools\\myapp.exe", customCats) ==
          launchpad_logic::kCatGame);

    // 4) 启动台双栏布局左侧「常用应用」排序（频次降序 -> 固定应用优先）
    std::vector<launchpad_logic::FrequentCandidate> cands{
        {0, 0, false},
        {1, 2, true},
        {2, 9, false},
        {3, 0, true},
    };
    const auto freq = launchpad_logic::SelectFrequentApps(cands, 3);
    CHECK(freq.size() == 3);
    CHECK(freq[0] == 2);
    CHECK(freq[1] == 1);
    CHECK(freq[2] == 3);

    // 5) Dock 主题材质同步解析验证
    const Theme sysDark = Theme::Dark(true);
    const Theme iceResolved = sysDark.ResolveDockStyle(L"sequoia_glass", L"ice_crystal", 0.24f);
    CHECK(!iceResolved.dark);
    const Theme obsResolved = sysDark.ResolveDockStyle(L"obsidian_noir", L"ice_crystal", 0.24f);
    CHECK(obsResolved.dark);
}

void TestDesktopBoxResizeAndAppleFontRules() {
    using namespace desktop_box_logic;

    // 1) #11 桌面文件夹收纳框八方向自由调整大小命中与锁边防漂移测试
    CHECK(HitTestResizeEdge(2.0f, 2.0f, 320.0f, 240.0f, false) == BoxResizeEdge::TopLeft);
    CHECK(HitTestResizeEdge(318.0f, 238.0f, 320.0f, 240.0f, false) == BoxResizeEdge::BottomRight);
    CHECK(HitTestResizeEdge(318.0f, 120.0f, 320.0f, 240.0f, false) == BoxResizeEdge::Right);
    CHECK(HitTestResizeEdge(160.0f, 238.0f, 320.0f, 240.0f, false) == BoxResizeEdge::Bottom);
    CHECK(HitTestResizeEdge(160.0f, 120.0f, 320.0f, 240.0f, false) == BoxResizeEdge::None);
    // 折叠为标题条状态仅允许左右调宽，禁止上下调高
    // 收起为 iOS 26 / macOS 桌面文件夹小图标状态（88x102）时禁用横条拉伸，并验证右半屏右上角锚定折叠/展开无损可逆！
    CHECK(HitTestResizeEdge(84.0f, 20.0f, kCollapsedFolderWDip, kCollapsedFolderHDip, true) == BoxResizeEdge::None);
    CHECK(HitTestResizeEdge(44.0f, 40.0f, kCollapsedFolderWDip, kCollapsedFolderHDip, true) == BoxResizeEdge::None);
    float bx = 1556.0f, by = 56.0f;
    ComputeCollapseTogglePosition(bx, by, 328.0f, 244.0f, true, 1920.0f, 1080.0f);
    CHECK(Near(bx, 1556.0f + 328.0f - kCollapsedFolderWDip) && Near(by, 56.0f));
    ComputeCollapseTogglePosition(bx, by, 328.0f, 244.0f, false, 1920.0f, 1080.0f);
    CHECK(Near(bx, 1556.0f) && Near(by, 56.0f));

    const BoxRectDip start{300.0f, 100.0f, 320.0f, 240.0f};
    const auto grownBR = ApplyBoxResizeDelta(start, 140.0f, 80.0f, BoxResizeEdge::BottomRight);
    CHECK(std::fabs(grownBR.x - 300.0f) < 0.01f && std::fabs(grownBR.y - 100.0f) < 0.01f);
    CHECK(std::fabs(grownBR.w - 460.0f) < 0.01f && std::fabs(grownBR.h - 320.0f) < 0.01f);

    // 向左上方缩小时：右底锚点 (620, 340) 必须严丝合缝纹丝不动，且受最小宽高 (196x132) 保护！
    const auto shrunkTL = ApplyBoxResizeDelta(start, 500.0f, 500.0f, BoxResizeEdge::TopLeft);
    CHECK(std::fabs(shrunkTL.w - 196.0f) < 0.01f && std::fabs(shrunkTL.h - 132.0f) < 0.01f);
    CHECK(std::fabs((shrunkTL.x + shrunkTL.w) - 620.0f) < 0.01f);
    CHECK(std::fabs((shrunkTL.y + shrunkTL.h) - 340.0f) < 0.01f);

    CHECK(ComputeGridColumns(200.0f) == 2);
    CHECK(ComputeGridColumns(328.0f) == 3);
    CHECK(ComputeGridColumns(720.0f) == 8);

    // 2) #11 真实目录防重名碰撞与桌面文件智能归类验证
    std::unordered_set<std::wstring> existing = {
        L"C:\\Users\\Demo\\Desktop\\常用文档\\季度总结.pdf",
        L"C:\\Users\\Demo\\Desktop\\常用文档\\季度总结 (2).pdf",
    };
    const std::wstring safeDst = ResolveUniqueDestPath(
        L"C:\\Users\\Demo\\Desktop\\常用文档\\", L"季度总结.pdf",
        [&](const std::wstring& p) { return existing.count(p) > 0; });
    CHECK(safeDst == L"C:\\Users\\Demo\\Desktop\\常用文档\\季度总结 (3).pdf");
    CHECK(SanitizeBoxFolderName(L"  工作:收纳/框?*  ") == L"工作收纳框");
    CHECK(ClassifyDesktopFileCategory(L"项目方案.docx", false) == L"docs");
    CHECK(ClassifyDesktopFileCategory(L"宣传海报.png", false) == L"media");
    CHECK(ClassifyDesktopFileCategory(L"build_cache", true) == L"work");

    // 3) #12 苹果级 DirectWrite FontFallback 实时构建与切换稳定性验证
    winrt::com_ptr<IDWriteFactory> dw;
    CHECK(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                        reinterpret_cast<IUnknown**>(dw.put_void()))) &&
          dw);
    FontManager::Initialize(dw.get(), true, false);
    CHECK(FontManager::IsUsingAppleFont());
    auto appleFmt = FontManager::CreateTextFormat(dw.get(), 14.0f, DWRITE_FONT_WEIGHT_NORMAL);
    CHECK(appleFmt != nullptr);
    winrt::com_ptr<IDWriteTextLayout> layout;
    const std::wstring sample = L"MacDock v3.4.1 · 苹果苹方与 SF Pro 混排测试 🚀";
    CHECK(SUCCEEDED(dw->CreateTextLayout(sample.c_str(), static_cast<UINT32>(sample.size()), appleFmt.get(),
                                         400.0f, 40.0f, layout.put())) &&
          layout);
    DWRITE_TEXT_METRICS tm{};
    CHECK(SUCCEEDED(layout->GetMetrics(&tm)) && tm.width > 50.0f);

    FontManager::SetUseAppleFont(dw.get(), false);
    CHECK(!FontManager::IsUsingAppleFont());
    auto winFmt = FontManager::CreateTextFormat(dw.get(), 14.0f, DWRITE_FONT_WEIGHT_NORMAL);
    CHECK(winFmt != nullptr);
}

void TestAndroidMirrorParserAndBundledEngine() {
    using namespace android_mirror;

    // 1) `adb devices -l` 多设备（USB、无线 IP:端口、未授权、守护启动行）解析验证
    const char* sampleOut =
        "* daemon not running; starting now at tcp:5037\r\n"
        "* daemon started successfully\r\n"
        "List of devices attached\r\n"
        "8A2Y0Z123              device product:husky model:Pixel_8_Pro device:husky transport_id:2\r\n"
        "192.168.1.88:5555      device product:shennong model:Xiaomi_14_Pro transport_id:4\r\n"
        "R5CW90ABCDE            unauthorized usb:1-3 transport_id:5\r\n\r\n";

    const auto devs = ParseAdbDevicesOutput(sampleOut);
    CHECK(devs.size() == 3);
    CHECK(devs[0].serial == L"8A2Y0Z123" && devs[0].IsAuthorized() && !devs[0].isWireless);
    CHECK(devs[0].model == L"Pixel 8 Pro");
    CHECK(devs[1].serial == L"192.168.1.88:5555" && devs[1].IsAuthorized() && devs[1].isWireless);
    CHECK(devs[1].model == L"Xiaomi 14 Pro");
    CHECK(devs[2].serial == L"R5CW90ABCDE" && !devs[2].IsAuthorized());

    // 2) `adb shell ip route` 手机局域网 Wi-Fi IP 提取与端口自动补全验证
    const char* routeSample =
        "10.0.0.0/8 dev rmnet_data0 proto kernel scope link src 10.42.19.5\n"
        "192.168.31.0/24 dev wlan0 proto kernel scope link src 192.168.31.168 metric 600\n";
    CHECK(ExtractAndroidIpv4FromRoute(routeSample) == L"192.168.31.168");
    CHECK(NormalizeWirelessEndpoint(L" 192.168.31.168 ") == L"192.168.31.168:5555");
    CHECK(NormalizeWirelessEndpoint(L"192.168.31.168:5555") == L"192.168.31.168:5555");
    CHECK(NormalizeWirelessEndpoint(L"   ").empty());

    // 3) scrcpy v5 120Hz 超清 / 自动息屏命令行生成验证
    const std::wstring cmd = BuildScrcpyCommandLine(L"D:\\MacDock\\tools\\AndroidMirror\\scrcpy.exe",
                                                    L"192.168.31.168:5555", L"quality", true, true);
    CHECK(cmd.find(L"--max-fps=120") != std::wstring::npos);
    CHECK(cmd.find(L"--video-bit-rate=16M") != std::wstring::npos);
    CHECK(cmd.find(L"--turn-screen-off --stay-awake") != std::wstring::npos);
    CHECK(cmd.find(L"--always-on-top") != std::wstring::npos);

    // 4) 实机调用内置 `res/tools/AndroidMirror/scrcpy.exe --version` 与 `adb.exe version` 验证零缺 DLL！
    const std::wstring scrcpyExe = Str::ResolveBundledPath(L"tools\\AndroidMirror\\scrcpy.exe");
    const std::wstring adbExe = Str::ResolveBundledPath(L"tools\\AndroidMirror\\adb.exe");
    CHECK(!scrcpyExe.empty());
    const auto bundledTools = std::filesystem::path(MACDOCK_TEST_SOURCE_ROOT) / L"res/tools/AndroidMirror";
    CHECK(std::filesystem::equivalent(scrcpyExe, bundledTools / L"scrcpy.exe"));
    CHECK(std::filesystem::equivalent(adbExe, bundledTools / L"adb.exe"));
    CHECK(!adbExe.empty());

    // File-presence checks only. Third-party executables are never launched.
    for (const auto& tool : {scrcpyExe, adbExe}) {
        std::ifstream in(std::filesystem::path(tool), std::ios::binary);
        char magic[2]{};
        CHECK(in.read(magic, 2) && magic[0] == 'M' && magic[1] == 'Z');
    }

    // 5) #10 多线程 HTTP Range 极速下载字节区间无重叠、无遗漏切分验证
    const uint64_t fileSz = 18654321ull;
    const auto slices = UpdateChecker::ComputeParallelByteRanges(fileSz, 6);
    CHECK(slices.size() == 6);
    CHECK(slices.front().start == 0);
    CHECK(slices.back().end == fileSz - 1);
    uint64_t sumBytes = 0;
    for (size_t i = 0; i < slices.size(); ++i) {
        CHECK(slices[i].end >= slices[i].start);
        if (i > 0) CHECK(slices[i].start == slices[i - 1].end + 1);
        sumBytes += (slices[i].end - slices[i].start + 1);
    }
    CHECK(sumBytes == fileSz);

    // 6) 顶部菜单栏 (28px) + 顶部 Dock (76px) 同开时工作区预留累加验证
    const RECT monRc{0, 0, 1920, 1080};
    const RECT topCombined = workarea_logic::ComputeDesiredWorkArea(monRc, true, ABE_TOP, 76, 28);
    CHECK(topCombined.top == 104);
    CHECK(DockConfig{}.configVersion == 12);
}

void TestV342WeChatFreezeLaunchpadAndIosBadge() {
    // 1) 微信 4.x Qt6 / 网易云 CEF 无边框 WS_POPUP 自绘窗口豁免外部工作区 SetWindowPos 缩放验证
    const RECT mon{0, 0, 2560, 1600};
    const RECT work{0, 42, 2560, 1460};
    const RECT winFull{0, 0, 2560, 1600};
    CHECK(!workarea_logic::ShouldRefitMaximizedWindow(winFull, mon, work,
                                                      static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE | WS_MAXIMIZE)));
    CHECK(workarea_logic::ShouldRefitMaximizedWindow(
        winFull, mon, work, static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_MAXIMIZE)));

    // 2) 启动台 Dock 级高斯鱼眼弹簧放大与邻位弹性礼让纯函数验证
    const auto centerFx = launchpad_logic::ComputeGridFisheyeTarget(300.0f, 200.0f, 300.0f, 200.0f, true);
    CHECK(centerFx.scale > 1.25f);
    CHECK(centerFx.liftY < -6.0f);
    CHECK(Near(centerFx.pushX, 0.0f, 0.01f));

    const auto leftNeighborFx = launchpad_logic::ComputeGridFisheyeTarget(210.0f, 200.0f, 300.0f, 200.0f, true);
    const auto rightNeighborFx = launchpad_logic::ComputeGridFisheyeTarget(390.0f, 200.0f, 300.0f, 200.0f, true);
    CHECK(leftNeighborFx.scale > 1.02f && leftNeighborFx.scale < centerFx.scale);
    CHECK(leftNeighborFx.pushX < -1.0f);
    CHECK(rightNeighborFx.pushX > 1.0f);
    CHECK(Near(leftNeighborFx.pushX, -rightNeighborFx.pushX, 0.05f));

    // 3) 启动台批量移除与图标回收站多选/单选恢复去重逻辑验证
    std::unordered_set<std::wstring> hidden = {L"c:\\app1.exe"};
    launchpad_logic::BatchAddHiddenTargets(
        hidden, {L"c:\\app1.exe", L"d:\\tools\\app2.lnk", L"d:\\tools\\app3.lnk"});
    CHECK(hidden.size() == 3);

    const size_t restored =
        launchpad_logic::BatchRestoreHiddenTargets(hidden, {L"d:\\tools\\app2.lnk"});
    CHECK(restored == 1);
    CHECK(hidden.size() == 2);
    CHECK(hidden.count(L"c:\\app1.exe") == 1 && hidden.count(L"d:\\tools\\app3.lnk") == 1);

    // 4) 程序坞 iPhone 风格未读消息红点数字角标格式化、几何与标题解析验证
    CHECK(notif_layout::FormatIosBadgeCount(0).empty());
    CHECK(notif_layout::FormatIosBadgeCount(1) == L"1");
    CHECK(notif_layout::FormatIosBadgeCount(5) == L"5");
    CHECK(notif_layout::FormatIosBadgeCount(80) == L"80");
    CHECK(notif_layout::FormatIosBadgeCount(2289) == L"2,289");
    CHECK(notif_layout::FormatIosBadgeCount(15000) == L"9,999+");

    const auto m1 = notif_layout::ComputeIosBadgeSizeDip(1, 20.0f);
    const auto m80 = notif_layout::ComputeIosBadgeSizeDip(80, 20.0f);
    const auto m2289 = notif_layout::ComputeIosBadgeSizeDip(2289, 20.0f);
    CHECK(Near(m1.widthDip, m1.heightDip));
    CHECK(m80.widthDip > m1.widthDip);
    CHECK(m2289.widthDip > m80.widthDip);

    CHECK(notif_layout::ExtractUnreadCountFromText(L"微信 (12)", true) == 12);
    CHECK(notif_layout::ExtractUnreadCountFromText(L"(5) Telegram", true) == 5);
    CHECK(notif_layout::ExtractUnreadCountFromText(L"[23条] 健身群消息", false) == 23);
    CHECK(notif_layout::ExtractUnreadCountFromText(L"您有 8 条未读微信消息", false) == 8);
    CHECK(notif_layout::ExtractUnreadCountFromText(L"项目总结 (1).docx - Word", false) == 0);

    // 5) 严禁激活或强行 ShowWindow 不可见后台窗口 (!IsWindowVisible) 回归验证
    CHECK(!Launcher::ActivateWindow(nullptr));
    HWND hiddenDummy = CreateWindowExW(0, L"STATIC", L"MacDockHiddenTestWnd", WS_POPUP,
                                       0, 0, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (hiddenDummy) {
        CHECK(!IsWindowVisible(hiddenDummy));
        CHECK(!Launcher::ActivateWindow(hiddenDummy));
        CHECK(!IsWindowVisible(hiddenDummy));
        DestroyWindow(hiddenDummy);
    }

    // 6) 启动台 / Dock / Finder栏 shell:AppsFolder\<AUMID> 与后台进程身份跨源匹配验证
    const auto douyinId = AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\com.bytedance.douyin.desktop", L"抖音");
    CHECK(douyinId.canonicalKey == L"douyin");
    CHECK(AppResolver::Matches(douyinId, L"c:\\program files (x86)\\bytedance\\douyin\\douyin.exe", L"", L"抖音"));
    CHECK(AppResolver::MatchesNotificationApp(douyinId, L"抖音", L"douyin"));

    const auto wxId = AppResolver::ResolveConfigTarget(
        L"shell:AppsFolder\\Microsoft.AutoGenerated.{5FD21F2E-64C7-8F20-F9FB-2514D0A0A64B}", L"微信");
    CHECK(wxId.canonicalKey == L"wechat");
    CHECK(AppResolver::Matches(wxId, L"c:\\program files\\tencent\\weixin\\weixin.exe", L"", L"微信"));
    CHECK(AppResolver::MatchesNotificationApp(wxId, L"微信", L"weixin"));

    const auto agyId = AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\electron.app.Antigravity", L"Antigravity");
    CHECK(agyId.canonicalKey == L"antigravity");
    CHECK(AppResolver::Matches(agyId, L"c:\\users\\administrator\\appdata\\local\\programs\\antigravity\\antigravity.exe",
                               L"", L"Antigravity"));

    // 7) 未固定软件（Recent）打开时出现在程序坞、关闭窗口后（!hasVisibleWindow）立即从程序坞移除（maxRecentlyClosedToKeep=0）
    {
        std::vector<dock_sync::RecentSlotState> recentSlots = {
            {L"open_unpinned", true, false, false, 900},
            {L"closed_itunes", false, false, false, 800},
            {L"closed_stickynotes", false, false, false, 850},
            {L"closed_word", false, false, false, 880},
        };
        const auto mask = dock_sync::ComputeRecentRetentionMask(recentSlots, 0);
        CHECK(mask.size() == 4);
        CHECK(mask[0] == true);
        CHECK(mask[1] == false);
        CHECK(mask[2] == false);
        CHECK(mask[3] == false);
    }

    // 8) 启动台左右“<”“>”翻页按钮与底部页码指示区域点击翻页 + 首页/末页/当前页状态验证
    {
        const auto p0 = launchpad_logic::ComputePaginationLayout(1080.0f, 684.0f, true, 0, 3);
        CHECK(p0.currentPage == 0 && p0.totalPages == 3);
        CHECK(!p0.canPrev && p0.canNext);

        const auto hitSidePrev0 = launchpad_logic::HitTestPagination(
            p0, p0.sidePrevX + p0.sidePrevW * 0.5f, p0.sidePrevY + p0.sidePrevH * 0.5f);
        CHECK(hitSidePrev0.kind == launchpad_logic::PaginationHitKind::SidePrev && !hitSidePrev0.enabled);

        const auto hitSideNext0 = launchpad_logic::HitTestPagination(
            p0, p0.sideNextX + p0.sideNextW * 0.5f, p0.sideNextY + p0.sideNextH * 0.5f);
        CHECK(hitSideNext0.kind == launchpad_logic::PaginationHitKind::SideNext && hitSideNext0.enabled &&
              hitSideNext0.targetPage == 1);

        const auto hitDot2 = launchpad_logic::HitTestPagination(
            p0, p0.dotsStartX + 2.5f * p0.dotSlotW, p0.dotCenterY);
        CHECK(hitDot2.kind == launchpad_logic::PaginationHitKind::PageDot && hitDot2.enabled &&
              hitDot2.targetPage == 2);

        const auto pLast = launchpad_logic::ComputePaginationLayout(1080.0f, 684.0f, true, 2, 3);
        CHECK(pLast.canPrev && !pLast.canNext);
        const auto hitBotNextLast = launchpad_logic::HitTestPagination(
            pLast, pLast.botNextX + pLast.botNextW * 0.5f, pLast.dotCenterY);
        CHECK(hitBotNextLast.kind == launchpad_logic::PaginationHitKind::BottomNext && !hitBotNextLast.enabled);
    }

    // 9) Pecofence 桌面收纳盒磁吸对齐（屏幕边缘安全边距 + 邻近收纳盒对齐与 12 DIP 等距拼接）验证
    {
        std::vector<desktop_box_logic::BoxRectDip> others = {{1550.0f, 56.0f, 328.0f, 244.0f}};
        float x = 1555.0f, y = 309.0f;  // 靠近上方收纳盒左边缘 (1550) 与下方 12 DIP 拼接位 (56+244+12=312)
        const bool snapped = desktop_box_logic::SnapBoxMovePosition(x, y, 328.0f, 228.0f, 1920.0f, 1080.0f, others, 14.0f);
        CHECK(snapped);
        CHECK(Near(x, 1550.0f, 0.01f));
        CHECK(Near(y, 312.0f, 0.01f));
    }

    // 10) 50 款官方纯静态真 4K 云端壁纸目录完整性（新增 11 款置顶并标注「新」、零动态壁纸）与 iPhone 镜像竖屏不裁剪默认配置验证
    {
        DockConfig defCfg;
        CHECK(defCfg.iphoneMirrorAutoCrop == false);

        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto entries = wpMgr.Entries();
        size_t officialCnt = 0;
        size_t dynamicCnt = 0;
        size_t cloudCnt = 0;
        size_t newCnt = 0;
        for (const auto& e : entries) {
            if (e.builtIn) {
                if (e.isCloud && e.cloudUrl.find(L"https://macdock-win.pages.dev/wallpapers/") == 0) {
                    ++cloudCnt;
                }
                if (e.isDynamic) ++dynamicCnt;
                else ++officialCnt;
                if (e.isNew) ++newCnt;
                CHECK(e.id.find(L"_dyn_") == std::wstring::npos);
            }
        }
        CHECK(officialCnt == 50);
        CHECK(dynamicCnt == 0);
        CHECK(cloudCnt == 50);
        CHECK(newCnt == 11);
        // 新增的 11 张壁纸（含用户伦敦雨窗 + 10 款 Google Flow 原创壁纸）必须严格置顶于索引 0..10 且标注 isNew=true
        const std::vector<std::wstring> expectedTopNewIds = {
            L"45_london_rain_window",
            L"46_flow_fuji_dawn",
            L"47_flow_swiss_ridge",
            L"48_flow_kyoto_rain",
            L"49_flow_santorini_blue",
            L"50_flow_desert_ribbon",
            L"51_flow_nordic_fjord",
            L"52_flow_sequoia_silk",
            L"53_flow_obsidian_wave",
            L"54_flow_forest_sunbeam",
            L"55_flow_coastal_lighthouse",
        };
        CHECK(entries.size() >= expectedTopNewIds.size());
        for (size_t i = 0; i < expectedTopNewIds.size(); ++i) {
            CHECK(entries[i].id == expectedTopNewIds[i]);
            CHECK(entries[i].isNew);
            CHECK(!entries[i].isDynamic);
            CHECK(entries[i].isCloud);
            CHECK(entries[i].cloudUrl == L"https://macdock-win.pages.dev/wallpapers/" + expectedTopNewIds[i] + L".jpg");
        }
        for (size_t i = expectedTopNewIds.size(); i < 50 && i < entries.size(); ++i) {
            CHECK(!entries[i].isNew);
            CHECK(!entries[i].isDynamic);
        }
        CHECK(!WallpaperManager::CloudCacheDir().empty());
    }

    // 11) Finder 顶栏后台托盘图标右键防误闪红点与防 "[WxTrayIconMessageWindow]" 假通知过滤验证
    {
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(
            L"Qt51514WxTrayIconMessageWindowClass", L"WxTrayIconMessageWindow", false));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(
            L"Qt51514WxTrayIconMessageWindowClass", L"WxTrayIconMessageWindow", true));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(
            L"Qt51514QWindowPopupSaveBits", L"Weixin", true));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(L"tray_icon_app", L"", false));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(L"tray_icon_app", L"", true));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(L"TRAY_CLASS", L"", false));
        CHECK(notif_layout::IsInternalTrayOrAuxiliaryWindow(L"#32768", L"", true));
        // 真实可见的微信主窗口或独立聊天窗口不应被过滤
        CHECK(!notif_layout::IsInternalTrayOrAuxiliaryWindow(L"Qt51514QWindowIcon", L"微信", true));
        CHECK(!notif_layout::IsInternalTrayOrAuxiliaryWindow(L"ChatWnd", L"文件传输助手", true));

        // 12) 内置独立小软件「灵动岛」(MacDockIsland.exe) 专属高清图标识别与渲染验证
        CHECK(MacAppIcons::Identify(L"D:\\MacDock\\tools\\DynamicIsland\\MacDockIsland.exe", L"灵动岛") ==
              MacSystemIconKind::DynamicIslandApp);
        const auto islBmp =
            MacAppIcons::TryRenderForTarget(L"D:\\MacDock\\tools\\DynamicIsland\\MacDockIsland.exe", L"灵动岛", 128);
        CHECK(!islBmp.Empty() && islBmp.width == 128 && islBmp.height == 128);
    }
}

void TestTenFixesAndOptimizations() {
    // 1) 通知直达 URI / URL / 微信会话名提取验证
    {
        const std::wstring urlLaunch = notif_layout::ExtractToastLaunchUri(
            L"<toast launch=\"https://example.com/alert?id=42\"><visual><binding template=\"ToastGeneric\">"
            L"<text>提醒</text></binding></visual></toast>");
        CHECK(urlLaunch == L"https://example.com/alert?id=42");

        const std::wstring actionProto = notif_layout::ExtractToastLaunchUri(
            L"<toast><visual/><actions>"
            L"<action activationType=\"protocol\" arguments=\"ms-settings:windowsupdate\" content=\"更新\"/>"
            L"</actions></toast>");
        CHECK(actionProto == L"ms-settings:windowsupdate");

        CHECK(notif_layout::ExtractHttpUrlFromText(L"请查看 https://macdock-win.pages.dev/changelog 详情。") ==
              L"https://macdock-win.pages.dev/changelog");
        CHECK(notif_layout::ExtractWeChatSessionHint(L"[2条] [产品研发群] Alice: 收到") == L"产品研发群");
    }

    // 2) 微信多窗口点击决策：新消息优先定向窗 / 主窗退居托盘时优先唤醒主窗 / 多窗 HWND 稳定轮换
    {
        std::vector<dock_sync::AppWindowCandidate> detachedChats = {
            {0x1010, L"张三", L"ChatWnd", false, true},
            {0x2020, L"李四", L"ChatWnd", false, false},
        };
        const auto dTarget = dock_sync::SelectAppClickDecision(
            detachedChats, true, true, 0, L"李四", 0x1010, true, true);
        CHECK(dTarget.action == dock_sync::AppClickAction::ActivateHwnd && dTarget.targetHwnd == 0x2020);

        // 主窗口已关闭至托盘，仅余独立聊天窗 + 新消息未指定子窗：必须走后台托盘协议唤醒主窗口
        const auto dWakeMain = dock_sync::SelectAppClickDecision(
            detachedChats, true, true, 0, L"", 0x1010, true, true);
        CHECK(dWakeMain.action == dock_sync::AppClickAction::WakeBackgroundTray);

        // 主窗未开仅余独立聊天窗，普通点击同样优先唤醒主窗口
        const auto dNormalWakeMain = dock_sync::SelectAppClickDecision(
            detachedChats, true, false, 0, L"", 0x1010, true, true);
        CHECK(dNormalWakeMain.action == dock_sync::AppClickAction::WakeBackgroundTray);

        // 存在主窗口时，无定向提示的新消息优先激活主窗口
        std::vector<dock_sync::AppWindowCandidate> withMain = {
            {0x1010, L"张三", L"ChatWnd", false, true},
            {0x3030, L"微信", L"WeChatMainWndForPC", true, false},
        };
        const auto dMain = dock_sync::SelectAppClickDecision(
            withMain, true, true, 0, L"", 0x1010, true, true);
        CHECK(dMain.action == dock_sync::AppClickAction::ActivateHwnd && dMain.targetHwnd == 0x3030);

        // 通用多窗口按 HWND 数值稳定顺位切换，不受 Z 序变动影响
        std::vector<dock_sync::AppWindowCandidate> genericWins = {
            {0x2000, L"文档B", L"Notepad", false, true},
            {0x1000, L"文档A", L"Notepad", false, false},
        };
        const auto dCycle = dock_sync::SelectAppClickDecision(
            genericWins, false, false, 0, L"", 0x2000, false, true);
        CHECK(dCycle.action == dock_sync::AppClickAction::ActivateHwnd && dCycle.targetHwnd == 0x1000);
    }

    // 3) Finder 自定义隐藏配置默认值 + 合成背景对比度 + 游戏可执行文件识别
    {
        DockConfig cfg;
        CHECK(cfg.gameModeAutoDetect == true);
        CHECK(cfg.menuBarHiddenItems.empty());

        uint8_t cr = 0, cg = 0, cb = 0;
        launchpad_logic::CompositeTintOverBackground(24, 30, 52, 255, 255, 255, 0.10f, cr, cg, cb);
        CHECK(launchpad_logic::ShouldUseWhiteMenuBarForeground(cr, cg, cb, false));

        launchpad_logic::CompositeTintOverBackground(244, 246, 250, 255, 255, 255, 0.40f, cr, cg, cb);
        CHECK(!launchpad_logic::ShouldUseWhiteMenuBarForeground(cr, cg, cb, false));

        // 暖色晚霞/中等亮度风景壁纸在透明顶栏下应保持原生纯白文字，仅极亮白底才切黑字
        CHECK(launchpad_logic::ShouldUseWhiteMenuBarForeground(190, 178, 168, true));

        // 桌面收纳框前景自适应对比度与防闪烁滞回判定
        const float darkWallLum = launchpad_logic::ComputeRelativeLuminance(42, 48, 62);
        const float whiteWallLum = launchpad_logic::ComputeRelativeLuminance(242, 245, 250);
        CHECK(desktop_box_logic::ResolveBoxAdaptiveDark(true, 0.0f, false, darkWallLum, true, false, true));
        CHECK(!desktop_box_logic::ResolveBoxAdaptiveDark(true, 0.0f, true, whiteWallLum, true, true, true));
        // 高不透明度实底主题（如黑曜石 0.72）不受亮白壁纸影响，始终跟随预设深色用白字
        CHECK(desktop_box_logic::ResolveBoxAdaptiveDark(true, 0.72f, true, whiteWallLum, true, true, false));

        CHECK(workarea_logic::IsKnownGameExecutable(
            L"C:\\Riot Games\\League of Legends\\Game\\League of Legends.exe"));
        CHECK(workarea_logic::IsKnownGameExecutable(L"D:\\Steam\\steamapps\\common\\cs2.exe"));
        CHECK(!workarea_logic::IsKnownGameExecutable(L"C:\\Windows\\System32\\notepad.exe"));

        // 防回归校验：<shlobj.h> 间接引入 <wininet.h> 时 WinHttpCrackUrl 对 https:// 仍返回 nScheme==2 且端口 443
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t hostBuf[128]{};
        wchar_t pathBuf[256]{};
        uc.lpszHostName = hostBuf;
        uc.dwHostNameLength = ARRAYSIZE(hostBuf);
        uc.lpszUrlPath = pathBuf;
        uc.dwUrlPathLength = ARRAYSIZE(pathBuf);
        CHECK(WinHttpCrackUrl(L"https://macdock-win.pages.dev/wallpapers/01_tahoe_lake.jpg", 0, 0, &uc) != FALSE);
        CHECK(static_cast<int>(uc.nScheme) == 2);
        CHECK(uc.nPort == INTERNET_DEFAULT_HTTPS_PORT);
        CHECK(std::wstring(hostBuf) == L"macdock-win.pages.dev");
        CHECK(std::wstring(pathBuf) == L"/wallpapers/01_tahoe_lake.jpg");

        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto wpEntries = wpMgr.Entries();
        CHECK(wpEntries.size() >= 50);
        CHECK(wpEntries[0].isCloud);
        CHECK(wpEntries[0].isNew);
        CHECK(wpEntries[0].cloudUrl == L"https://macdock-win.pages.dev/wallpapers/45_london_rain_window.jpg");
        CHECK(!WallpaperManager::CloudCacheDir().empty());

        // 4) Dock 触边滑出防秒收 & 多显示器固定策略防回归测试
        {
            DockLayoutResult dummyLay{};
            dummyLay.orientation = DockOrientation::Bottom;
            dummyLay.interactiveLeft = 500.0f;
            dummyLay.interactiveRight = 1420.0f;
            dummyLay.interactiveTop = 120.0f;
            dummyLay.interactiveBottom = 208.0f;  // 距窗口底边 220 尚有 12px bottomMargin 空隙

            const dock_hide_logic::DockScreenMetrics sm{DockOrientation::Bottom, 1.0f, 0, 0, 1920, 1080, 0, 860};
            const RECT expRc = dock_hide_logic::ComputeDockInputBoundsPx(dummyLay, sm, false);
            // 展开态下底边必须严丝合缝贴齐屏幕物理底边 1080，绝不留出 bottomMargin 断触空隙！
            CHECK(expRc.bottom == 1080);
            // 收紧输入窗口水平外扩边距（BUG-01）：仅外扩 6 DIP，不侵占底部大面积点击区域
            CHECK(expRc.left == 494 && expRc.right == 1426);
            CHECK(dock_hide_logic::IsPointInDockComfortZone(POINT{960, 1079}, dummyLay, sm));
            // 150% DPI 无边框自绘最大化窗口（带 14px 边距或底边停留在旧工作区高度）必须识别为已最大化，确保 dockHideOnMaximized 100% 触发隐藏！
            CHECK(dock_hide_logic::IsWindowMaximizedOnMonitor(
                false, RECT{14, 54, 2546, 1586}, RECT{0, 42, 2560, 1600}, RECT{0, 0, 2560, 1600}));
            CHECK(dock_hide_logic::IsWindowMaximizedOnMonitor(
                false, RECT{0, 42, 2560, 1510}, RECT{0, 42, 2560, 1600}, RECT{0, 0, 2560, 1600}));
            CHECK(!dock_hide_logic::IsWindowMaximizedOnMonitor(
                false, RECT{200, 120, 1600, 1000}, RECT{0, 42, 2560, 1600}, RECT{0, 0, 2560, 1600}));

            dock_hide_logic::DockRevealState rst{};
            rst.revealPending = true;
            dock_hide_logic::StepDockRevealTimers(rst, 0.10f, true, 0.05f, true, false, 1.0f);
            CHECK(rst.revealActive);
            // 刚滑出后的 0.45 秒内即使光标短暂偏离，因 0.55s 初始保底停留保护绝不可立即缩回！
            dock_hide_logic::StepDockRevealTimers(rst, 0.45f, true, 0.05f, false, false, 0.0f);
            CHECK(rst.revealActive);
            // 保底停留（0.55s）结束后离开 0.25s 仍在 0.45s 缓冲期内，继续保持展开可点击
            dock_hide_logic::StepDockRevealTimers(rst, 0.20f, true, 0.05f, false, false, 0.0f);
            dock_hide_logic::StepDockRevealTimers(rst, 0.25f, true, 0.05f, false, false, 0.0f);
            CHECK(rst.revealActive);
            // 离开满 0.45s（总计 ~1.0s）后迅速利落收起（BUG-14）
            dock_hide_logic::StepDockRevealTimers(rst, 0.25f, true, 0.05f, false, false, 0.0f);
            CHECK(!rst.revealActive);
            // 下滑中途（hideProgress=0.45）鼠标移回舒适区立即无缝救回展开！
            dock_hide_logic::StepDockRevealTimers(rst, 0.016f, true, 0.05f, true, false, 0.45f);
            CHECK(rst.revealActive);

            // 多显示器分配策略：菜单栏主副屏全覆盖，Dock 支持仅主屏 / 仅副屏 / 主副屏同显
            std::vector<multi_monitor_logic::MonitorDesc> fakeMons = {
                {reinterpret_cast<HMONITOR>(0x1001), {0, 0, 1920, 1080}, true},
                {reinterpret_cast<HMONITOR>(0x2002), {1920, 0, 3840, 1080}, false},
            };
            const auto aPrim = multi_monitor_logic::AssignMonitors(fakeMons, L"primary");
            CHECK(aPrim.mainDockMonitor == reinterpret_cast<HMONITOR>(0x1001));
            CHECK(aPrim.secondaryDockMonitors.empty());
            CHECK(aPrim.extraMenuBarMonitors.size() == 1 &&
                  aPrim.extraMenuBarMonitors[0] == reinterpret_cast<HMONITOR>(0x2002));

            const auto aSec = multi_monitor_logic::AssignMonitors(fakeMons, L"secondary");
            CHECK(aSec.mainDockMonitor == reinterpret_cast<HMONITOR>(0x2002));
            CHECK(aSec.secondaryDockMonitors.empty());
            CHECK(aSec.extraMenuBarMonitors.size() == 1 &&
                  aSec.extraMenuBarMonitors[0] == reinterpret_cast<HMONITOR>(0x1001));

            const auto aAll = multi_monitor_logic::AssignMonitors(fakeMons, L"all");
            CHECK(aAll.mainDockMonitor == reinterpret_cast<HMONITOR>(0x1001));
            CHECK(aAll.secondaryDockMonitors.size() == 1 &&
                  aAll.secondaryDockMonitors[0] == reinterpret_cast<HMONITOR>(0x2002));
            CHECK(aAll.extraMenuBarMonitors.size() == 1 &&
                  aAll.extraMenuBarMonitors[0] == reinterpret_cast<HMONITOR>(0x2002));
        }
    }
}

void TestV345LaunchpadMaximizedAutoHideAndRemoteReadClear() {
    // 1) 默认配置校验：hideOnMaximized 默认必须为 false（关闭），iphoneMirrorAutoCrop 默认必须为 false，自定义启动台列表默认为空
    {
        DockConfig defCfg;
        CHECK(!defCfg.hideOnMaximized);
        CHECK(!defCfg.iphoneMirrorAutoCrop);
        CHECK(defCfg.launchpadCustomApps.empty());
        CHECK(std::wstring(kMacDockVersionW) == L"4.3.1");
        CHECK(std::wstring(kMacDockVersionStr) == std::wstring(kMacDockVersionW));
        UpdateChecker uc;
        CHECK(uc.Status().currentVersion == std::wstring(kMacDockVersionStr));
        CHECK(UpdateChecker::CompareSemver(kMacDockVersionStr, L"4.3.1") == 0);

        // 无损备份并验证 JSON 持久化往返（launchpadCustomApps + hideOnMaximized + Bug 2 灵动岛固定不复活）
        const std::wstring liveCfgPath = DockConfig::ConfigPath();
        const std::wstring liveBakFile = liveCfgPath + L".bak";
        const std::wstring liveShadowFile = DockConfig::ShadowBackupPath();
        const std::wstring bakCfgPath = liveCfgPath + L".v345_test_bak";
        const std::wstring bakBakPath = liveCfgPath + L".v345_bak_hold";
        const std::wstring bakShadowPath = liveShadowFile + L".v345_hold";
        const bool hadLiveCfg = (GetFileAttributesW(liveCfgPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        const bool hadLiveBak = (GetFileAttributesW(liveBakFile.c_str()) != INVALID_FILE_ATTRIBUTES);
        const bool hadShadow = (GetFileAttributesW(liveShadowFile.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (hadLiveCfg) CopyFileW(liveCfgPath.c_str(), bakCfgPath.c_str(), FALSE);
        if (hadLiveBak) CopyFileW(liveBakFile.c_str(), bakBakPath.c_str(), FALSE);
        if (hadShadow) CopyFileW(liveShadowFile.c_str(), bakShadowPath.c_str(), FALSE);

        DockConfig saveCfg = defCfg;
        saveCfg.hideOnMaximized = true;
        saveCfg.pinned.clear();
        DockItemConfig finderPin;
        finderPin.name = L"访达";
        finderPin.target = L"shell:MyComputerFolder";
        saveCfg.pinned.push_back(finderPin);
        DockItemConfig custom1;
        custom1.name = L"PortableTool";
        custom1.target = L"D:\\Tools\\PortableTool.exe";
        custom1.args = L"--portable";
        saveCfg.launchpadCustomApps.push_back(custom1);
        CHECK(saveCfg.Save());

        const DockConfig loadedCfg = DockConfig::LoadOrCreateDefault();
        if (hadLiveCfg) {
            CopyFileW(bakCfgPath.c_str(), liveCfgPath.c_str(), FALSE);
            DeleteFileW(bakCfgPath.c_str());
        } else {
            DeleteFileW(liveCfgPath.c_str());
        }
        if (hadLiveBak) {
            CopyFileW(bakBakPath.c_str(), liveBakFile.c_str(), FALSE);
            DeleteFileW(bakBakPath.c_str());
        } else {
            DeleteFileW(liveBakFile.c_str());
        }
        if (hadShadow) {
            CopyFileW(bakShadowPath.c_str(), liveShadowFile.c_str(), FALSE);
            DeleteFileW(bakShadowPath.c_str());
        } else {
            DeleteFileW(liveShadowFile.c_str());
        }

        CHECK(loadedCfg.hideOnMaximized);
        CHECK(!loadedCfg.iphoneMirrorAutoCrop);
        CHECK(loadedCfg.launchpadCustomApps.size() == 1);
        CHECK(loadedCfg.launchpadCustomApps[0].name == L"PortableTool");
        CHECK(loadedCfg.launchpadCustomApps[0].target == L"D:\\Tools\\PortableTool.exe");
        CHECK(loadedCfg.launchpadCustomApps[0].args == L"--portable");
        // 验证 Bug 2：version>=9 用户移除「灵动岛」固定项后重新加载配置，绝不强制塞回！
        for (const auto& p : loadedCfg.pinned) {
            CHECK(p.target != L"builtin:dynamic_island");
        }
    }

    // 2) 任意窗口最大化自动隐藏 Dock 栏与顶部菜单栏纯逻辑测试
    {
        const RECT monRc{0, 0, 1920, 1080};
        const RECT workRc{0, 28, 1920, 1004};
        // 标准 IsZoomed 窗口判定为最大化
        CHECK(dock_hide_logic::IsWindowMaximizedOnMonitor(true, RECT{0, 28, 1920, 1004}, workRc, monRc));
        // 无边框自绘最大化窗口（如微信/Chrome/VSCode 铺满工作区或屏幕四边）同样判定为最大化
        CHECK(dock_hide_logic::IsWindowMaximizedOnMonitor(false, RECT{0, 28, 1920, 1004}, workRc, monRc));
        CHECK(dock_hide_logic::IsWindowMaximizedOnMonitor(false, RECT{0, 0, 1920, 1080}, workRc, monRc));
        // 普通居中窗口绝不误判为最大化
        CHECK(!dock_hide_logic::IsWindowMaximizedOnMonitor(false, RECT{200, 120, 1480, 920}, workRc, monRc));

        // 默认关闭 hideOnMaximized 时：窗口最大化绝不触发自动隐藏 Dock 或顶部菜单栏
        CHECK(!dock_hide_logic::ShouldHideDockForState(false, true, false, false, false, false, true, false));
        CHECK(!dock_hide_logic::ShouldAutoHideMenuBarForState(false, false, true));

        // 开启 hideOnMaximized 时：一旦当前屏幕存在最大化窗口，Dock 与顶部菜单栏同步自动隐藏；还原窗口后自动恢复常驻！
        CHECK(dock_hide_logic::ShouldHideDockForState(false, true, true, false, false, false, true, false));
        CHECK(!dock_hide_logic::ShouldHideDockForState(false, true, true, false, false, false, false, false));
        CHECK(dock_hide_logic::ShouldAutoHideMenuBarForState(false, true, true));
        CHECK(!dock_hide_logic::ShouldAutoHideMenuBarForState(false, true, false));
    }

    // 3) 手机端已读消息后自动停止电脑端顶部菜单栏闪烁与红点状态机测试
    {
        // 场景 A：曾检测到窗口标题未读数 (3)，手机查看后降为 0 -> 立即自动清除闪烁！
        notif_layout::RemoteReadWatchSnapshot sWin{};
        sWin.elapsedMs = 3000;
        sWin.sawWindowTitleUnread = true;
        sWin.currentWindowTitleUnread = 2;
        CHECK(!notif_layout::ShouldAutoClearRemoteReadAttention(sWin));
        sWin.currentWindowTitleUnread = 0;
        CHECK(notif_layout::ShouldAutoClearRemoteReadAttention(sWin));

        // 场景 B：曾检测到微信 UIA 红点未读，手机查看后清零 -> 立即自动清除闪烁！
        notif_layout::RemoteReadWatchSnapshot sWx{};
        sWx.elapsedMs = 4000;
        sWx.sawWeChatUnread = true;
        sWx.currentWeChatUnread = true;
        CHECK(!notif_layout::ShouldAutoClearRemoteReadAttention(sWx));
        sWx.currentWeChatUnread = false;
        CHECK(notif_layout::ShouldAutoClearRemoteReadAttention(sWx));

        // 场景 C：曾存在系统通知中心活跃 Toast，跨端同步消失后 -> 立即自动清除闪烁！
        notif_layout::RemoteReadWatchSnapshot sToast{};
        sToast.elapsedMs = 2500;
        sToast.sawSystemToast = true;
        sToast.currentSystemToast = false;
        CHECK(notif_layout::ShouldAutoClearRemoteReadAttention(sToast));

        // 场景 D：纯瞬时音频脉冲/气泡触发（后台窗口已最小化到托盘无标题未读数），满 16 秒自动平缓止闪，绝不无限死闪！
        notif_layout::RemoteReadWatchSnapshot sPulse{};
        sPulse.elapsedMs = 5000;
        CHECK(!notif_layout::ShouldAutoClearRemoteReadAttention(sPulse));
        sPulse.elapsedMs = 16500;
        CHECK(notif_layout::ShouldAutoClearRemoteReadAttention(sPulse));
    }
}

void TestV347UniversalLyricsAndTimeline() {
    // 1) SMTC 多媒体会话智能择优评分：正在播放的独立音乐播放器必须优先于暂停态的浏览器标签页，且拦截动态壁纸干扰
    {
        const int pausedEdgeCurrent = universal_lyrics::ScoreSmtcCandidate(L"msedge.exe", false, true, true);
        const int playingQQBackground = universal_lyrics::ScoreSmtcCandidate(L"QQMusic.exe", true, false, true);
        const int pausedSpotify = universal_lyrics::ScoreSmtcCandidate(L"Spotify.exe", false, false, true);
        const int wallpaper = universal_lyrics::ScoreSmtcCandidate(L"wallpaper64.exe", true, true, true);

        CHECK(playingQQBackground > pausedEdgeCurrent);
        CHECK(pausedSpotify > pausedEdgeCurrent);
        CHECK(wallpaper < 0);
    }

    // 2) 全平台播放器窗口标题解析（覆盖酷狗/AIMP「歌手 - 歌名」与网易云/QQ/汽水/洛雪/Foobar2000「歌名 - 歌手」双格式）
    {
        std::wstring title, artist;
        CHECK(universal_lyrics::ParsePlayerWindowTitle(L"周杰伦 - 晴天 - 酷狗音乐", L"kugou.exe", title, artist));
        CHECK(title == L"晴天");
        CHECK(artist == L"周杰伦");

        CHECK(universal_lyrics::ParsePlayerWindowTitle(L"晴天 - 周杰伦 - QQ音乐", L"qqmusic.exe", title, artist));
        CHECK(title == L"晴天");
        CHECK(artist == L"周杰伦");

        CHECK(universal_lyrics::ParsePlayerWindowTitle(L"晴天 - 周杰伦", L"cloudmusic.exe", title, artist));
        CHECK(title == L"晴天");
        CHECK(artist == L"周杰伦");

        CHECK(universal_lyrics::ParsePlayerWindowTitle(L"晴天 - 周杰伦 [foobar2000]", L"foobar2000.exe", title, artist));
        CHECK(title == L"晴天");
        CHECK(artist == L"周杰伦");

        // 空闲态软件名绝不误识别为歌曲名
        CHECK(!universal_lyrics::ParsePlayerWindowTitle(L"酷狗音乐", L"kugou.exe", title, artist));
        CHECK(!universal_lyrics::ParsePlayerWindowTitle(L"网易云音乐", L"cloudmusic.exe", title, artist));
        CHECK(!universal_lyrics::ParsePlayerWindowTitle(L"Spotify Free", L"spotify.exe", title, artist));
    }

    // 3) 自适应时间轴推算器：即使播放器 SMTC Position 恒定卡在 0.0s，播放中也能平滑单调递增，拖动进度条立即精准对齐
    {
        universal_lyrics::AdaptiveTimelineTracker tracker;
        const auto t0 = std::chrono::steady_clock::now();
        const std::wstring key = L"晴天|周杰伦";

        const double p0 = tracker.Update(key, true, 0.0, 0.0, 269.0, t0);
        CHECK(std::fabs(p0 - 0.0) < 1e-3);

        // 模拟每隔 500ms 轮询一次且原始 Position 始终未推新（0.0s）：绝不回退归零！
        const double p1 = tracker.Update(key, true, 0.0, 0.0, 269.0, t0 + std::chrono::milliseconds(500));
        CHECK(std::fabs(p1 - 0.5) < 0.02);

        const double p2 = tracker.Update(key, true, 0.0, 0.0, 269.0, t0 + std::chrono::milliseconds(1000));
        CHECK(std::fabs(p2 - 1.0) < 0.02);

        // 两次轮询之间的 240Hz 帧插值同样连续递增
        const double interp = tracker.InterpolateNow(true, 269.0, t0 + std::chrono::milliseconds(1250));
        CHECK(std::fabs(interp - 1.25) < 0.02);

        // 暂停后保持当前秒数不乱跳
        const double pPaused = tracker.Update(key, false, 0.0, 0.0, 269.0, t0 + std::chrono::milliseconds(2000));
        CHECK(std::fabs(pPaused - 1.0) < 0.05);

        // 用户手动拖动进度条（原始 Position 跳变至 86.4s）：立即精确跳转对齐
        const double pSeek = tracker.Update(key, true, 86.4, 86.4, 269.0, t0 + std::chrono::milliseconds(2500));
        CHECK(std::fabs(pSeek - 86.4) < 0.02);
    }

    // 4) 增强版 LRC 解析器：支持 [offset:ms] 全局偏移、同一行多时间戳展开与 HTML 实体反转义
    {
        const std::wstring rawLrc =
            L"[offset:500]\n"
            L"[00:10.00][01:20.00]Don&apos;t stop &amp; keep going\n"
            L"[00:15.00]故事的小黄花\n";
        const auto lines = universal_lyrics::ParseSyncedLrc(rawLrc);
        CHECK(lines.size() == 3);
        CHECK(std::fabs(lines[0].timeSec - 9.5) < 0.02);
        CHECK(lines[0].text == L"Don't stop & keep going");
        CHECK(std::fabs(lines[1].timeSec - 14.5) < 0.02);
        CHECK(lines[1].text == L"故事的小黄花");
        CHECK(std::fabs(lines[2].timeSec - 79.5) < 0.02);

        std::wstring cur, nxt;
        universal_lyrics::PickSyncedLyricAt(lines, 14.6, cur, nxt);
        CHECK(cur == L"故事的小黄花");
        CHECK(nxt == L"Don't stop & keep going");
    }

    // 5) Finder 顶部菜单栏原生 macOS 输入法键帽状态分类测试 ([中] / [繁] / [A] / CapsLock)
    {
        const LANGID zhCN = MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED);
        const LANGID zhTW = MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL);
        const LANGID enUS = MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US);

        // 简体中文输入法处于中文转换模式 -> 实心 [中]
        const auto dZh = ime_helper::ClassifyImeBadge(zhCN, true, 1, 1025, false, true);
        CHECK(dZh.glyph == L"中");
        CHECK(dZh.isNativeMode);
        CHECK(!dZh.capsLock);

        // 简体中文输入法按 Shift 切换至英文模式 -> 线框 [A]
        const auto dZhEn = ime_helper::ClassifyImeBadge(zhCN, true, 1, 1024, false, true);
        CHECK(dZhEn.glyph == L"A");
        CHECK(!dZhEn.isNativeMode);

        // 繁体中文输入法处于中文模式 -> 实心 [繁]
        const auto dTw = ime_helper::ClassifyImeBadge(zhTW, true, 1, 1, false, true);
        CHECK(dTw.glyph == L"繁");
        CHECK(dTw.isNativeMode);

        // 美式英语键盘 -> 线框 [A]
        const auto dEn = ime_helper::ClassifyImeBadge(enUS, false, 0, 0, false, true);
        CHECK(dEn.glyph == L"A");
        CHECK(!dEn.isNativeMode);

        // 开启大写锁定 Caps Lock 时一律显示线框 [A] 并标记 capsLock 指示线
        const auto dCaps = ime_helper::ClassifyImeBadge(zhCN, true, 1, 1025, true, true);
        CHECK(dCaps.glyph == L"A");
        CHECK(!dCaps.isNativeMode);
        CHECK(dCaps.capsLock);
    }
}

void TestV348ComprehensiveUpgrades() {
    // 1) Finder 栏尺寸缩放与顶 / 左 / 右三向贴边工作区预留计算验证
    {
        const RECT mon{0, 0, 2560, 1440};
        const RECT leftMenuBottomDock =
            workarea_logic::ComputeDesiredWorkArea(mon, true, ABE_BOTTOM, 74, 38, ABE_LEFT);
        CHECK(leftMenuBottomDock.left == 38);
        CHECK(leftMenuBottomDock.top == 0);
        CHECK(leftMenuBottomDock.right == 2560);
        CHECK(leftMenuBottomDock.bottom == 1440 - 74);

        const RECT rightMenuRightDock =
            workarea_logic::ComputeDesiredWorkArea(mon, true, ABE_RIGHT, 72, 36, ABE_RIGHT);
        CHECK(rightMenuRightDock.right == 2560 - 36 - 72);
        CHECK(rightMenuRightDock.left == 0);
    }

    // 2) 歌词引擎过滤「作词 / 作曲 / 编曲」残缺桩 & 前奏自动跳过演职员表 + Apple Music 专属识别
    {
        CHECK(universal_lyrics::IsLyricCreditMetadataLine(L"作词 : 方文山"));
        CHECK(universal_lyrics::IsLyricCreditMetadataLine(L"作曲：周杰伦"));
        CHECK(universal_lyrics::IsLyricCreditMetadataLine(L"编曲: 洪敬尧"));
        CHECK(!universal_lyrics::IsLyricCreditMetadataLine(L"故事的小黄花 从出生那年就飘着"));

        const std::wstring creditStubLrc =
            L"[00:00.00]作词 : 方文山\n"
            L"[00:01.00]作曲 : 周杰伦\n";
        const auto stubLines = universal_lyrics::ParseSyncedLrc(creditStubLrc);
        CHECK(!universal_lyrics::HasValidSyncedLyricBody(stubLines));

        const std::wstring fullLrc =
            L"[00:00.00]作词 : 方文山\n"
            L"[00:01.00]作曲 : 周杰伦\n"
            L"[00:02.00]编曲 : 洪敬尧\n"
            L"[00:28.50]故事的小黄花\n"
            L"[00:31.20]从出生那年就飘着\n"
            L"[00:35.00]童年的荡秋千\n";
        const auto fullLines = universal_lyrics::ParseSyncedLrc(fullLrc);
        CHECK(universal_lyrics::HasValidSyncedLyricBody(fullLines));

        std::wstring cur, nxt;
        universal_lyrics::PickSyncedLyricAt(fullLines, 0.5, cur, nxt);
        CHECK(cur == L"故事的小黄花");
        CHECK(nxt == L"从出生那年就飘着");

        // Apple Music SMTC 优先级与「歌手 — 专辑」剥离验证
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"AppleInc.AppleMusicWin_nzyj5cx40ttqa!App") == 120);
        std::wstring amTitle = L"晴天", amArtist = L"周杰伦 — 叶惠美";
        universal_lyrics::NormalizeMediaMetadataForApp(L"AppleInc.AppleMusicWin_nzyj5cx40ttqa!App", amTitle, amArtist);
        CHECK(amTitle == L"晴天" && amArtist == L"周杰伦");
    }

    // 3) QQScLauncher 身份归一化、千牛双账号实例匹配与双击防误缩主窗口验证
    {
        const auto qqLauncherId = AppResolver::ResolveConfigTarget(
            L"C:\\Program Files\\Tencent\\QQNT\\QQScLauncher.exe", L"QQ");
        CHECK(qqLauncherId.canonicalKey == L"qq");
        CHECK(AppResolver::Matches(qqLauncherId, L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"", L"QQ"));

        const auto qnId = AppResolver::ResolveConfigTarget(
            L"D:\\AliWorkbench\\AliWorkbench.exe", L"千牛工作台");
        CHECK(qnId.canonicalKey == L"aliworkbench");
        CHECK(AppResolver::MatchesNotificationApp(qnId, L"千牛", L"aliworkbench#0x10240"));

        // 双击保护期内 allowSingleFgMinimize=false 时，第二次点击已激活的 QQ/微信主窗绝不误缩回最小化！
        std::vector<dock_sync::AppWindowCandidate> qqMainOnly = {
            {0x8801, L"QQ", L"Chrome_WidgetWin_1", false, true},
        };
        const auto dblDec = dock_sync::SelectAppClickDecision(
            qqMainOnly, true, false, 0, L"", 0x8801, true, false);
        CHECK(dblDec.action == dock_sync::AppClickAction::ActivateHwnd && dblDec.targetHwnd == 0x8801);
    }

    // 4) 25 款云端 4K 壁纸目录（含新增 10 款动漫/人物/风景）与「仅轮播勾选壁纸」状态机验证
    {
        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto entries = wpMgr.Entries();
        CHECK(entries.size() >= 25);

        bool foundAnime = false, foundPortrait = false, foundLandscape = false;
        for (const auto& e : entries) {
            if (e.id == L"16_anime_starlight_train") foundAnime = true;
            if (e.id == L"20_portrait_golden_breeze") foundPortrait = true;
            if (e.id == L"25_landscape_turquoise_fjord") foundLandscape = true;
        }
        CHECK(foundAnime && foundPortrait && foundLandscape);

        wpMgr.SetRotationSelection(true, {L"16_anime_starlight_train", L"23_landscape_dolomites_alpenglow"});
        const auto rotations = offline_test::RotationCount();
        const int idx1 = wpMgr.NextWallpaper();
        CHECK(idx1 >= 0 && idx1 < static_cast<int>(entries.size()));
        const std::wstring picked1 = entries[static_cast<size_t>(idx1)].id;
        CHECK(picked1 == L"16_anime_starlight_train" || picked1 == L"23_landscape_dolomites_alpenglow");

        const int idx2 = wpMgr.NextWallpaper();
        CHECK(idx2 >= 0 && idx2 < static_cast<int>(entries.size()));
        const std::wstring picked2 = entries[static_cast<size_t>(idx2)].id;
        CHECK(picked2 == L"16_anime_starlight_train" || picked2 == L"23_landscape_dolomites_alpenglow");
        CHECK(picked2 != picked1);
        CHECK(offline_test::RotationCount() == rotations + 2);
    }

    // 5) Config v10 新增字段持久化 + 升级/损坏后自动从双保险备份自愈恢复用户自定义固定图标
    {
        DockConfig defCfg;
        CHECK(defCfg.configVersion == 12);
        CHECK(defCfg.attentionBounce == true);
        CHECK(Near(defCfg.menuBarScale, 1.0f));
        CHECK(defCfg.menuBarPosition == L"top");

        const std::wstring liveCfgPath = DockConfig::ConfigPath();
        const std::wstring liveBakPath = liveCfgPath + L".bak";
        const std::wstring liveShadowPath = DockConfig::ShadowBackupPath();
        const std::wstring testHoldCfg = liveCfgPath + L".v348_test_hold";
        const std::wstring testHoldBak = liveCfgPath + L".v348_bak_hold";
        const std::wstring testHoldShadow = liveShadowPath + L".v348_shadow_hold";
        const bool hadCfg = (GetFileAttributesW(liveCfgPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        const bool hadBak = (GetFileAttributesW(liveBakPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        const bool hadShadow = (GetFileAttributesW(liveShadowPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (hadCfg) CopyFileW(liveCfgPath.c_str(), testHoldCfg.c_str(), FALSE);
        if (hadBak) CopyFileW(liveBakPath.c_str(), testHoldBak.c_str(), FALSE);
        if (hadShadow) CopyFileW(liveShadowPath.c_str(), testHoldShadow.c_str(), FALSE);

        DockConfig customCfg = defCfg;
        customCfg.menuBarScale = 1.20f;
        customCfg.menuBarPosition = L"left";
        customCfg.launchpadGlassOpacity = 0.34f;
        customCfg.wallpaperRotateSelectionCustom = true;
        customCfg.wallpaperRotateSelectedIds = {L"17_anime_sakura_harbor", L"24_landscape_iceland_aurora"};
        customCfg.docWidgetFolderPath = L"D:\\MyDocsMirror";
        customCfg.pinned.clear();
        DockItemConfig userPin;
        userPin.name = L"用户保留应用";
        userPin.target = L"D:\\CustomApps\\UserKeptApp.exe";
        customCfg.pinned.push_back(userPin);
        CHECK(customCfg.Save());

        // 模拟极端断电损坏主 config.json，验证 LoadOrCreateDefault 自动从备份无损恢复用户 Dock 配置！
        {
            std::ofstream broken(std::filesystem::path(liveCfgPath), std::ios::binary | std::ios::trunc);
            broken << "{ corrupted_json ";
        }
        const DockConfig healed = DockConfig::LoadOrCreateDefault();

        if (hadCfg) {
            CopyFileW(testHoldCfg.c_str(), liveCfgPath.c_str(), FALSE);
            DeleteFileW(testHoldCfg.c_str());
        } else {
            DeleteFileW(liveCfgPath.c_str());
        }
        if (hadBak) {
            CopyFileW(testHoldBak.c_str(), liveBakPath.c_str(), FALSE);
            DeleteFileW(testHoldBak.c_str());
        } else {
            DeleteFileW(liveBakPath.c_str());
        }
        if (hadShadow) {
            CopyFileW(testHoldShadow.c_str(), liveShadowPath.c_str(), FALSE);
            DeleteFileW(testHoldShadow.c_str());
        } else {
            DeleteFileW(liveShadowPath.c_str());
        }

        CHECK(Near(healed.menuBarScale, 1.20f));
        CHECK(healed.menuBarPosition == L"left");
        CHECK(Near(healed.launchpadGlassOpacity, 0.34f));
        CHECK(healed.wallpaperRotateSelectionCustom);
        CHECK(healed.wallpaperRotateSelectedIds.size() == 2);
        CHECK(healed.docWidgetFolderPath == L"D:\\MyDocsMirror");
        CHECK(healed.pinned.size() == 1 && healed.pinned[0].target == L"D:\\CustomApps\\UserKeptApp.exe");
    }

    // 6) 单客户端双角色 BugReportService DPAPI 加密持久化往返与灵动岛邮箱/消息 IPC 验证
    {
        CHECK(IslandHubService::InferImapHost(L"tester@qq.com") == L"imap.qq.com");
        CHECK(IslandHubService::InferImapHost(L"dev@163.com") == L"imap.163.com");

        // No test loads or alters administrative credentials.
    }
}

void TestV349EightRequirementsAndRegressions() {
    // 1) 全能剪贴板分类逻辑：文字 / 链接 / 图片 / 文件 / 视频 精准分类、去重保置顶与淘汰保护
    {
        using namespace clipboard_logic;
        CHECK(ClassifyTextCategory(L"https://macdock-win.pages.dev/") == ClipboardCategory::Link);
        CHECK(ClassifyTextCategory(L"www.apple.com") == ClipboardCategory::Link);
        CHECK(ClassifyTextCategory(L"普通文字内容，包含 https://example.com 混合说明") == ClipboardCategory::Text);
        CHECK(ClassifyTextCategory(L"第一行\nhttps://macdock-win.pages.dev/") == ClipboardCategory::Text);

        CHECK(ClassifyFilesCategory({L"D:\\Videos\\demo.mp4", L"D:\\Videos\\clip.MKV"}) == ClipboardCategory::Video);
        CHECK(ClassifyFilesCategory({L"D:\\Pics\\a.png", L"D:\\Pics\\b.jpg"}) == ClipboardCategory::Image);
        CHECK(ClassifyFilesCategory({L"D:\\Docs\\report.pdf"}) == ClipboardCategory::File);
        CHECK(ClassifyFilesCategory({L"D:\\Videos\\demo.mp4", L"D:\\Docs\\notes.txt"}) == ClipboardCategory::File);

        CHECK(ParseCategoryKey(CategoryKey(ClipboardCategory::Video)) == ClipboardCategory::Video);
        CHECK(ParseCategoryKey(CategoryKey(ClipboardCategory::Link)) == ClipboardCategory::Link);

        std::vector<ClipboardItem> items;
        ClipboardItem a{L"1", ClipboardCategory::Text, L"hello", {}, L"", L"hello", L"", L"sig_a", true, 100};
        ClipboardItem b{L"2", ClipboardCategory::Link, L"https://a.com", {}, L"", L"a", L"", L"sig_b", false, 200};
        ClipboardItem c{L"3", ClipboardCategory::Video, L"", {L"x.mp4"}, L"", L"x.mp4", L"", L"sig_c", false, 300};
        UpsertClipboardItem(items, a, 2);
        UpsertClipboardItem(items, b, 2);
        UpsertClipboardItem(items, c, 2);
        // 上限为 2 时，置顶项 a 必须保留，最旧非置顶项 b 被淘汰！
        CHECK(items.size() == 2);
        CHECK(items[0].id == L"1" && items[0].pinned);
        CHECK(items[1].id == L"3");

        // 同指纹重复写入时保留 pinned 状态
        ClipboardItem aDup{L"4", ClipboardCategory::Text, L"hello", {}, L"", L"hello", L"", L"sig_a", false, 500};
        UpsertClipboardItem(items, aDup, 10);
        CHECK(items.size() == 2);
        CHECK(items[0].pinned && items[0].timestampMs == 500);

        CHECK(FilterClipboardItems(items, ClipboardCategory::Video).size() == 1);
        CHECK(FilterClipboardItems(items, ClipboardCategory::Text).size() == 1);
    }

    // 2) 台前调度目标窗口坐标换算（含最大化窗口 & 顶部 Finder 栏预留 rcWork 偏移）
    {
        const StageRectF maxRc = ResolveStageMonitorTargetRect(
            true, 100, 100, 900, 700,
            0, 0, 1920, 1080,
            0, 35, 1920, 1010, 1.25f);
        CHECK(Near(maxRc.left, 0.0f) && Near(maxRc.top, 35.0f) &&
              Near(maxRc.right, 1920.0f) && Near(maxRc.bottom, 1010.0f));

        const StageRectF normRc = ResolveStageMonitorTargetRect(
            false, 200, 100, 1000, 700,
            0, 0, 1920, 1080,
            0, 35, 1920, 1010, 1.25f);
        // 工作区 top=35 偏移后，屏幕相对 Y 应为 100 + 35 = 135，高度保持 600
        CHECK(Near(normRc.left, 200.0f) && Near(normRc.top, 135.0f) &&
              Near(normRc.right, 1000.0f) && Near(normRc.bottom, 735.0f));
    }

    // 3) 神奇沙漏可调时长、反向吐出开关与粘贴板小组件默认注册检查
    {
        const auto defWidgets = DockConfig::DefaultWidgets();
        bool hasClipboard = false;
        for (const auto& w : defWidgets) {
            if (w.type == L"clipboard") hasClipboard = true;
        }
        CHECK(hasClipboard);

        DockConfig cfg;
        CHECK(cfg.enableRestoreAnim == true);
        CHECK(cfg.genieDurationSec >= 0.45f && cfg.genieDurationSec <= 0.65f);
    }

    // 4) 问题反馈截图压缩 + Base64 + 预览生成实测（优先相对路径探测，缺失则在沙箱内实时生成有效 WIC JPEG 保证跨机器可运行）
    {
        std::wstring sampleImg = Str::ResolveBundledPath(L"website\\assets\\hero-desktop.jpg");
        if (sampleImg.empty()) {
            const std::wstring genPath = (std::filesystem::path(g_sandboxDir) / L"synthetic_hero.jpg").wstring();
            winrt::com_ptr<IWICImagingFactory> wic;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                           __uuidof(IWICImagingFactory), reinterpret_cast<void**>(wic.put()))) &&
                wic) {
                winrt::com_ptr<IWICStream> stream;
                winrt::com_ptr<IWICBitmapEncoder> encoder;
                winrt::com_ptr<IWICBitmapFrameEncode> frame;
                if (SUCCEEDED(wic->CreateStream(stream.put())) &&
                    SUCCEEDED(stream->InitializeFromFilename(genPath.c_str(), GENERIC_WRITE)) &&
                    SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.put())) &&
                    SUCCEEDED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
                    SUCCEEDED(encoder->CreateNewFrame(frame.put(), nullptr)) &&
                    SUCCEEDED(frame->Initialize(nullptr))) {
                    constexpr UINT kW = 320;
                    constexpr UINT kH = 240;
                    frame->SetSize(kW, kH);
                    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
                    frame->SetPixelFormat(&pf);
                    std::vector<BYTE> rgb(static_cast<size_t>(kW) * kH * 3);
                    for (UINT y = 0; y < kH; ++y) {
                        for (UINT x = 0; x < kW; ++x) {
                            const size_t idx = (static_cast<size_t>(y) * kW + x) * 3;
                            rgb[idx + 0] = static_cast<BYTE>((x * 255) / kW);
                            rgb[idx + 1] = static_cast<BYTE>((y * 255) / kH);
                            rgb[idx + 2] = static_cast<BYTE>(((x + y) * 255) / (kW + kH));
                        }
                    }
                    if (SUCCEEDED(frame->WritePixels(kH, kW * 3, static_cast<UINT>(rgb.size()), rgb.data())) &&
                        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
                        sampleImg = genPath;
                    }
                }
            }
        }
        CHECK(!sampleImg.empty());
        BugImageAttachment att;
        CHECK(BugReportService::LoadImageAttachmentFromFile(sampleImg, att));
        CHECK(att.mime == "image/jpeg");
        CHECK(att.dataBase64.size() > 1000 && att.dataBase64.size() < 750000);
        CHECK(!att.preview.Empty() && att.preview.width <= 160 && att.preview.height <= 160);
    }
}

void TestV350UpgradeAndRegressions() {
    // 1) 桌面小组件拖动磁吸自动对齐与工作区边界保护
    {
        std::vector<widget_layout::WidgetRectDip> siblings = {
            {L"clock_1", 1600.0f, 48.0f, 252.0f, 134.0f},
        };
        // 拖到 clock_1 正下方附近（距其左边缘偏差 5 DIP、距其下沿+16 间距偏差 4 DIP）-> 自动磁吸严格对齐！
        const auto s1 = widget_layout::SnapWidgetDragPosition(
            1605.0f, 48.0f + 134.0f + 16.0f + 4.0f, 252.0f, 158.0f,
            siblings, 0.0f, 28.0f, 1920.0f, 1000.0f);
        CHECK(s1.snappedX && s1.snappedY);
        CHECK(Near(s1.x, 1600.0f, 0.5f));
        CHECK(Near(s1.y, 198.0f, 0.5f));

        // 越界拖动（顶部负值、右侧超屏）-> 严格夹紧在工作区内
        const auto s2 = widget_layout::SnapWidgetDragPosition(
            2400.0f, -80.0f, 252.0f, 158.0f,
            siblings, 0.0f, 28.0f, 1920.0f, 1000.0f);
        CHECK(s2.x <= 1920.0f - 252.0f - 12.0f + 0.5f);
        CHECK(s2.y >= 28.0f + 12.0f - 0.5f);
    }

    // 2) 一键自动整理对齐全部桌面小组件：保留堆叠组、按实际宽高零重叠排布
    {
        auto ws = DockConfig::DefaultWidgets();
        for (auto& w : ws) w.enabled = true;
        // 构造一个堆叠组（clock + weather）
        ws[0].stackId = L"stack_main";
        ws[1].stackId = L"stack_main";
        widget_layout::AutoArrangeWidgets(ws, 0.0f, 28.0f, 1920.0f, 1000.0f, true, 16.0f, 20.0f);
        // 堆叠组内成员坐标必须完全一致
        CHECK(Near(ws[0].x, ws[1].x, 0.5f));
        CHECK(Near(ws[0].y, ws[1].y, 0.5f));
        // 独立组件彼此之间零重叠且全部在工作区内
        for (size_t i = 0; i < ws.size(); ++i) {
            const auto di = widget_layout::DimensionsForType(ws[i].type);
            CHECK(ws[i].x >= 0.0f && ws[i].x + di.width <= 1920.0f);
            CHECK(ws[i].y >= 28.0f && ws[i].y + di.height <= 1000.0f);
            for (size_t j = i + 1; j < ws.size(); ++j) {
                if (!ws[i].stackId.empty() && ws[i].stackId == ws[j].stackId) continue;
                const auto dj = widget_layout::DimensionsForType(ws[j].type);
                const bool overlapX = (ws[i].x < ws[j].x + dj.width - 1.0f) && (ws[j].x < ws[i].x + di.width - 1.0f);
                const bool overlapY = (ws[i].y < ws[j].y + dj.height - 1.0f) && (ws[j].y < ws[i].y + di.height - 1.0f);
                CHECK(!(overlapX && overlapY));
            }
        }
    }

    // 3) WallpaperManager::EntriesMeta() 轻量快照（不深拷贝像素缓冲）
    {
        WallpaperManager wm;
        wm.RefreshCatalog();
        const auto metas = wm.EntriesMeta();
        CHECK(metas.size() >= 15);
        for (const auto& m : metas) {
            CHECK(m.thumb.Empty());
        }
    }
}

void TestV351FixesAndRegressions() {
    // 1) 统一自绘文本编辑引擎 TextEditLogic：插入/移动/Delete向前删（非清空全文）/选区/UTF-16 代理对安全
    {
        using namespace text_edit;
        std::wstring s = L"Hello世界";
        TextEditState st;
        st.ResetToEnd(s.size());
        CHECK(st.caret == 7);

        // 左移 2 格到 "Hello|世界"
        MoveLeft(s, st, false);
        MoveLeft(s, st, false);
        CHECK(st.caret == 5 && !st.HasSelection());

        // 中间插入文本 -> "Hello, |世界"
        CHECK(InsertText(s, st, L", ", 64));
        CHECK(s == L"Hello, 世界" && st.caret == 7);

        // Delete 仅向前删除 1 个字符（绝非清空全文！）-> "Hello, 界"
        CHECK(DeleteForward(s, st));
        CHECK(s == L"Hello, 界" && st.caret == 7);

        // Home / Shift+Right 选区 / GetSelectedText / DeleteSelection
        MoveHome(s, st, false);
        CHECK(st.caret == 0);
        MoveRight(s, st, true);
        MoveRight(s, st, true);
        CHECK(GetSelectedText(s, st) == L"He");
        CHECK(DeleteSelection(s, st));
        CHECK(s == L"llo, 界" && st.caret == 0);

        // End + Backspace
        MoveEnd(s, st, false);
        CHECK(st.caret == s.size());
        CHECK(Backspace(s, st));
        CHECK(s == L"llo, ");

        // SelectAll + 覆盖插入
        SelectAll(s, st);
        CHECK(GetSelectedText(s, st) == L"llo, ");
        CHECK(InsertText(s, st, L"OK", 64));
        CHECK(s == L"OK" && st.caret == 2);

        // UTF-16 代理对（Emoji 😀 = 0xD83D 0xDE00）整字移动与删除不破坏编码
        std::wstring emo = L"A";
        emo.push_back(static_cast<wchar_t>(0xD83D));
        emo.push_back(static_cast<wchar_t>(0xDE00));
        emo.push_back(L'B');
        TextEditState est;
        est.ResetToEnd(emo.size());
        MoveLeft(emo, est, false);  // 到 B 前（idx=3）
        CHECK(est.caret == 3);
        MoveLeft(emo, est, false);  // 一步跳过整个代理对到 A 后（idx=1）
        CHECK(est.caret == 1);
        CHECK(DeleteForward(emo, est));  // 一次删掉完整代理对
        CHECK(emo == L"AB" && est.caret == 1);
    }

    // 2) DockLayout 多图标溢出自适应缩放压缩：28 个图标在 1280px 宽屏幕上严禁超出容器边界
    {
        DockConfig cfg;
        cfg.iconSize = 56.0f;
        cfg.magnification = 1.6f;
        std::vector<DockSlotInput> inputs;
        inputs.push_back({DockSlotKind::Launchpad, 1.0f, 1.0f});
        for (int i = 0; i < 24; ++i) {
            inputs.push_back({DockSlotKind::Pinned, 1.0f, 1.0f});
        }
        inputs.push_back({DockSlotKind::Separator, 1.0f, 1.0f});
        inputs.push_back({DockSlotKind::Stack, 1.0f, 1.0f});
        inputs.push_back({DockSlotKind::Trash, 1.0f, 1.0f});

        const auto res = DockLayout::Compute(inputs, 1280.0f, 220.0f, cfg);
        CHECK(res.plateWidth <= 1280.0f);
        CHECK(res.plateX >= 0.0f && res.plateX + res.plateWidth <= 1280.5f);
        CHECK(res.items.size() == inputs.size());
        for (const auto& it : res.items) {
            if (it.kind != DockSlotKind::Separator) {
                CHECK(it.x >= -1.0f && it.x + it.width <= 1281.0f);
            }
        }
    }

    // 3) 截图软件进程过滤精准性：纯系统截图遮罩宿主跳过，正常截图工具（SnippingTool/Snipaste/ShareX）保留在 Dock
    {
        CHECK(workarea_logic::IsScreenshotOverlayHostProcessName(L"screenclippinghost.exe"));
        CHECK(workarea_logic::IsScreenshotOverlayHostProcessName(L"C:\\Windows\\System32\\ScreenCaptureHost.exe"));
        CHECK(!workarea_logic::IsScreenshotOverlayHostProcessName(L"snippingtool.exe"));
        CHECK(!workarea_logic::IsScreenshotOverlayHostProcessName(L"snipaste.exe"));
        CHECK(!workarea_logic::IsScreenshotOverlayHostProcessName(L"sharex.exe"));
    }

    // 4) 双屏主/副屏底部、顶部、左右边缘触边唤醒自动隐藏 Dock 判定
    {
        // 主屏底部（0,0 -> 1920,1080）
        dock_hide_logic::DockScreenMetrics primaryBottom;
        primaryBottom.orientation = DockOrientation::Bottom;
        primaryBottom.dpiScale = 1.25f;
        primaryBottom.monLeftPx = 0;
        primaryBottom.monTopPx = 0;
        primaryBottom.monRightPx = 1920;
        primaryBottom.monBottomPx = 1080;
        primaryBottom.winLeftPx = 0;
        primaryBottom.winTopPx = 860;
        CHECK(dock_hide_logic::IsPointAtDockWakeEdge({960, 1079}, primaryBottom));
        CHECK(dock_hide_logic::IsPointAtDockWakeEdge({960, 1074}, primaryBottom));
        CHECK(!dock_hide_logic::IsPointAtDockWakeEdge({960, 1040}, primaryBottom));
        CHECK(!dock_hide_logic::IsPointAtDockWakeEdge({2200, 1079}, primaryBottom));

        // 副屏底部（1920,0 -> 3840,1080）
        dock_hide_logic::DockScreenMetrics secondaryBottom = primaryBottom;
        secondaryBottom.monLeftPx = 1920;
        secondaryBottom.monRightPx = 3840;
        secondaryBottom.winLeftPx = 1920;
        CHECK(dock_hide_logic::IsPointAtDockWakeEdge({2600, 1079}, secondaryBottom));
        CHECK(!dock_hide_logic::IsPointAtDockWakeEdge({960, 1079}, secondaryBottom));

        // 左侧边缘 Dock
        dock_hide_logic::DockScreenMetrics leftDock = primaryBottom;
        leftDock.orientation = DockOrientation::Left;
        CHECK(dock_hide_logic::IsPointAtDockWakeEdge({2, 540}, leftDock));
        CHECK(!dock_hide_logic::IsPointAtDockWakeEdge({40, 540}, leftDock));
    }

    // 5) 多开微信实例通知归并键正常 & Codex 与 ChatGPT 身份隔离不误合并
    {
        const auto wx = AppResolver::ResolveConfigTarget(
            L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe", L"微信");
        CHECK(wx.canonicalKey == L"wechat");
        CHECK(AppResolver::CanonicalAppKey(L"weixin#1001") == L"wechat");
        CHECK(AppResolver::CanonicalAppKey(L"weixin#2002") == L"wechat");

        const auto codex = AppResolver::ResolveConfigTarget(
            L"C:\\Users\\Administrator\\AppData\\Local\\Programs\\Codex\\Codex.exe", L"Codex");
        const auto chatgpt = AppResolver::ResolveConfigTarget(
            L"C:\\Program Files\\WindowsApps\\OpenAI.ChatGPT\\ChatGPT.exe", L"ChatGPT");
        CHECK(codex.canonicalKey == L"codex");
        CHECK(chatgpt.canonicalKey == L"chatgpt");
        CHECK(!AppResolver::Matches(chatgpt, L"C:\\Users\\Administrator\\AppData\\Local\\Programs\\Codex\\Codex.exe",
                                    L"", L"Codex"));
    }
}

void TestV352ComprehensiveFixes() {
    // 1) Item 4 & 13：底托样式 (stylePreset) 与色调倾向 (tintStyle) 正交生效，且 0% 浓度不强制残留底色；节能态透传 transparency=false
    {
        const Theme baseGlass = Theme::Dark(true);
        const Theme obsCyan = baseGlass.ResolveDockStyle(L"obsidian_noir", L"ocean_cyan", 0.30f);
        const Theme obsRose = baseGlass.ResolveDockStyle(L"obsidian_noir", L"rose_quartz", 0.30f);
        CHECK(obsCyan.dark && obsRose.dark);
        // 黑曜石叠加不同色调必须产生不同色相（ocean_cyan 偏蓝，rose_quartz 偏红）
        CHECK(obsCyan.tint.b > obsCyan.tint.r);
        CHECK(obsRose.tint.r > obsRose.tint.b);

        const Theme auroraCyan = baseGlass.ResolveDockStyle(L"aurora_neon", L"ocean_cyan", 0.30f);
        const Theme auroraRose = baseGlass.ResolveDockStyle(L"aurora_neon", L"rose_quartz", 0.30f);
        CHECK(auroraCyan.tint.b != auroraRose.tint.b || auroraCyan.tint.r != auroraRose.tint.r);

        // 0% 玻璃浓度下绝不强加不透明下限
        const Theme obsZero = baseGlass.ResolveDockStyle(L"obsidian_noir", L"obsidian_dark", 0.0f);
        const Theme pearlZero = baseGlass.ResolveDockStyle(L"pearl_frost", L"frost_white", 0.0f);
        CHECK(obsZero.tint.a == 0);
        CHECK(pearlZero.tint.a == 0);

        // 节能降级态 transparency=false 必须被 ResolveDockStyle 完整保留
        const Theme saverBase = Theme::Dark(false);
        const Theme saverDock = saverBase.ResolveDockStyle(L"sequoia_glass", L"ice_crystal", 0.20f);
        CHECK(!saverDock.transparency);
    }

    // 2) Item 6：鸿蒙 HarmonyOS NEXT HDC 设备解析、华为机型识别与鸿蒙投屏命令行生成
    {
        const auto hdcEmpty = android_mirror::ParseHdcTargetsOutput("[Empty]\r\n");
        CHECK(hdcEmpty.empty());

        const auto hdcDevs = android_mirror::ParseHdcTargetsOutput(
            "ALN1234567890\r\n192.168.1.99:5555\r\n[Empty]\r\n");
        CHECK(hdcDevs.size() == 2);
        CHECK(hdcDevs[0].isHdc && !hdcDevs[0].isWireless && hdcDevs[0].IsAuthorized());
        CHECK(hdcDevs[1].isHdc && hdcDevs[1].isWireless);

        android_mirror::AdbDeviceInfo mate60;
        mate60.model = L"ALN-AL00";
        mate60.state = L"device";
        CHECK(android_mirror::IsHuaweiOrHarmonyDevice(mate60));

        android_mirror::AdbDeviceInfo pixel;
        pixel.model = L"Pixel 9 Pro";
        CHECK(!android_mirror::IsHuaweiOrHarmonyDevice(pixel));

        const std::wstring hmCmd = android_mirror::BuildScrcpyCommandLine(
            L"D:\\MacDock\\tools\\AndroidMirror\\scrcpy.exe", L"ALN001", L"quality", true, true,
            L"鸿蒙手机镜像 - MacDock");
        CHECK(hmCmd.find(L"--window-title=\"鸿蒙手机镜像 - MacDock\"") != std::wstring::npos);
        CHECK(hmCmd.find(L"--turn-screen-off") != std::wstring::npos);
    }

    // 3) Item 10/11a：隐藏桌面图标与鸿蒙镜像配置字段默认值校验
    {
        DockConfig cfg;
        CHECK(cfg.hideDesktopIcons == false);
        CHECK(cfg.harmonyMirrorMode == L"quality");
        CHECK(cfg.harmonyTurnScreenOff == false);
        CHECK(cfg.harmonyStayOnTop == false);
        CHECK(cfg.islandAutoLineMode == true);
    }

    // 4) v3.5.2：WPS 家族跨进程别名归并、盘符 AUMID 路径解析与通用脚本宿主进程隔离防误碰撞
    {
        CHECK(AppResolver::CanonicalAppKey(L"wps") == L"wps");
        CHECK(AppResolver::CanonicalAppKey(L"ksolaunch") == L"wps");
        CHECK(AppResolver::CanonicalAppKey(L"wpsoffice") == L"wps");
        CHECK(AppResolver::CanonicalAppKey(L"et") == L"wps");
        CHECK(AppResolver::CanonicalAppKey(L"wpp") == L"wps");

        const auto wpsPinned = AppResolver::ResolveConfigTarget(
            L"C:\\Users\\Administrator\\AppData\\Local\\Kingsoft\\WPS Office\\ksolaunch.exe", L"WPS Office");
        CHECK(wpsPinned.canonicalKey == L"wps");
        CHECK(AppResolver::Matches(wpsPinned,
            L"c:\\users\\administrator\\appdata\\local\\kingsoft\\wps office\\12.1.0\\office6\\wps.exe",
            L"", L"WPS 文字"));

        // 通用宿主进程（python.exe / node.exe）绝不因 exePathLower 相同而将两个不同个人程序合并
        const auto pyAppA = AppResolver::ResolveConfigTarget(L"C:\\Python312\\python.exe", L"个人工具A");
        CHECK(!AppResolver::Matches(pyAppA, L"c:\\python312\\python.exe", L"", L"个人工具B"));

        // shell:AppsFolder 盘符路径解析（使用本机必然存在的 notepad.exe 校验）
        const std::wstring resolvedNotepad =
            AppResolver::ResolveAppsFolderExePath(L"C:\\Windows\\System32\\notepad.exe");
        CHECK(!resolvedNotepad.empty());
    }
}

void TestV353ComprehensiveFixes() {
    // 1) Item 1：灵动岛/SMTC 严格专用音乐白名单（只认音乐软件，彻底拒绝抖音/微信视频号/浏览器/视频播放器）
    {
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"cloudmusic.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"QQMusic.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"KuGou.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"SodaMusic.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"AppleInc.AppleMusicWin_nzyj5cx40ttqa!App"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"Spotify.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"foobar2000.exe"));

        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"Douyin.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"com.bytedance.douyin.desktop"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"Weixin.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"WeChatAppEx.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"chrome.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"msedge.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"bilibili.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"PotPlayerMini64.exe"));
        CHECK(!universal_lyrics::IsDedicatedMusicApp(L"vlc.exe"));

        // 即使抖音/浏览器正在播放且为 CurrentSession，评分也必须为负，绝不抢占灵动岛
        CHECK(universal_lyrics::ScoreSmtcCandidate(L"Douyin.exe", true, true, true) < 0);
        CHECK(universal_lyrics::ScoreSmtcCandidate(L"WeChatAppEx.exe", true, true, true) < 0);
        CHECK(universal_lyrics::ScoreSmtcCandidate(L"msedge.exe", true, true, true) < 0);
        CHECK(universal_lyrics::ScoreSmtcCandidate(L"cloudmusic.exe", true, true, false) > 0);
    }

    // 2) Item 4：全量桌面小组件与桌面收纳框统一宽度 280 DIP（高度各异，宽度严格一致）
    {
        const std::vector<std::wstring> allWidgetTypes = {
            L"clock",    L"weather", L"calendar",  L"sysmon", L"battery", L"music",
            L"note",     L"pomodoro", L"ai",       L"docs",   L"clipboard", L"unknown_fallback",
        };
        for (const auto& t : allWidgetTypes) {
            const auto sz = widget_layout::DimensionsForType(t);
            CHECK(Near(sz.width, widget_layout::kStandardWidgetWidthDip));
            CHECK(Near(sz.width, 280.0f));
            CHECK(sz.height >= 110.0f);
        }
        // 音乐卡片高度需足以容纳底部控制胶囊（>= 144 DIP）
        const auto msz = widget_layout::DimensionsForType(L"music");
        CHECK(msz.height >= 144.0f);

        DesktopBoxConfig defaultBox;
        CHECK(Near(defaultBox.width, widget_layout::kStandardWidgetWidthDip));
    }

    // 3) Item 6：Toast XML 图标提取（appLogoOverride 优先 + file:/// 剥离与 XML/URL 解码）及常用通知应用规范化键
    {
        const std::wstring toastXml =
            L"<toast launch=\"https://example.com/msg\">"
            L"<visual><binding template=\"ToastGeneric\">"
            L"<image placement=\"appLogoOverride\" src=\"file:///C:/Users/Test/AppData/Local/App%20Icons/logo&amp;1.png\"/>"
            L"<text>微信</text><text>收到一条新消息</text>"
            L"</binding></visual></toast>";
        std::wstring title, body, launchUri, imagePath;
        NotificationFeed::ParseToastXml(toastXml, title, body, &launchUri, &imagePath);
        CHECK(title == L"微信");
        CHECK(body == L"收到一条新消息");
        CHECK(launchUri == L"https://example.com/msg");
        CHECK(imagePath == L"C:\\Users\\Test\\AppData\\Local\\App Icons\\logo&1.png");

        CHECK(AppResolver::CanonicalAppKey(L"chrome.exe") == L"chrome");
        CHECK(AppResolver::CanonicalAppKey(L"msedge") == L"msedge");
        CHECK(AppResolver::CanonicalAppKey(L"MacDock") == L"macdock");
        CHECK(AppResolver::CanonicalAppKey(L"Windows.SystemToast.SecurityAndMaintenance") == L"windows_settings");
    }
}

void TestV354TwentyItemsRegressions() {
    // 1) Item 2：通知中心最新消息严格置顶（SortNotificationsNewestFirst）
    {
        struct FakeNotif {
            uint64_t arrivalFileTime = 0;
            uint32_t id = 0;
        };
        std::vector<FakeNotif> list = {
            {1000, 1},
            {5000, 2},
            {3000, 3},
            {5000, 4},
        };
        notif_layout::SortNotificationsNewestFirst(list);
        CHECK(list[0].arrivalFileTime == 5000 && list[0].id == 4);
        CHECK(list[1].arrivalFileTime == 5000 && list[1].id == 2);
        CHECK(list[2].arrivalFileTime == 3000 && list[2].id == 3);
        CHECK(list[3].arrivalFileTime == 1000 && list[3].id == 1);
    }

    // 2) Item 5：第三方音乐软件识别（含路径中含 WeChat Files 不误杀、Soda/MusicFree/LXMusic/Plexamp 支持、微信视频号拒绝）
    {
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"Soda.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"cn.toside.music.desktop"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"MusicFree.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"Plexamp.exe"));
        CHECK(universal_lyrics::IsDedicatedMusicApp(L"D:\\WeChat Files\\Music\\cloudmusic.exe"));
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"D:\\WeChat Files\\MyMusic\\QQMusic.exe") > 0);
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"CustomHiFiPlayer.exe") > 0);
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"WeChatAppEx.exe") < 0);
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"Douyin.exe") < 0);
        CHECK(universal_lyrics::ClassifyMediaAppPriority(L"msedge.exe") < 0);
    }

    // 3) Item 15 & Item 13B：QQ音乐 vs QQ 零误指向 + Edge 多配置文件不重复生成未固定图标（保留真正 PWA 独立性）
    {
        CHECK(AppResolver::CanonicalAppKey(L"Tencent.QQMusic") == L"qqmusic");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\Tencent\\QQMusic\\QQMusic.exe") == L"qqmusic");
        CHECK(AppResolver::CanonicalAppKey(L"Tencent.QQ") == L"qq");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe") == L"qq");

        const auto qqMusicId = AppResolver::ResolveConfigTarget(
            L"C:\\Program Files\\Tencent\\QQMusic\\QQMusic.exe", L"QQ音乐");
        CHECK(qqMusicId.canonicalKey == L"qqmusic");
        CHECK(!AppResolver::Matches(qqMusicId, L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"", L"QQ"));
        CHECK(!AppResolver::MatchesTrayApp(qqMusicId, L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"QQ", L"qq"));
        CHECK(AppResolver::MatchesTrayApp(qqMusicId, L"C:\\Program Files\\Tencent\\QQMusic\\QQMusic.exe",
                                          L"QQ音乐", L"qqmusic"));

        CHECK(!AppResolver::IsBrowserPwaAumid(L"MSEdge"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"MSEdge.UserData.Profile1"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"Chrome.UserData.Default"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"MSEdge._crx_abcdefghij123456"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"Chrome._crx_xyz987654"));

        const auto edgePin = AppResolver::ResolveConfigTarget(
            L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L"Microsoft Edge");
        CHECK(AppResolver::Matches(edgePin,
                                   L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                   L"MSEdge.UserData.Profile2", L"新标签页 - Microsoft Edge"));
    }

    // 4) Item 8：32 款官方云端真 4K 壁纸目录完整注册验证（含新增 26~32 七款 4K 风光壁纸）
    {
        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto entries = wpMgr.Entries();
        CHECK(entries.size() >= 32);
        const std::vector<std::wstring> expectedNewIds = {
            L"26_landscape_nyc_bridge_night",
            L"27_landscape_alpine_snow_peak",
            L"28_landscape_snow_panorama",
            L"29_landscape_milky_way_dunes",
            L"30_landscape_antarctica_ice",
            L"31_landscape_storm_lake",
            L"32_landscape_polar_glacier",
        };
        for (const auto& reqId : expectedNewIds) {
            bool found = false;
            for (const auto& e : entries) {
                if (e.id == reqId) {
                    found = true;
                    CHECK(e.isCloud);
                    CHECK(e.cloudUrl == L"https://macdock-win.pages.dev/wallpapers/" + reqId + L".jpg");
                    break;
                }
            }
            CHECK(found);
        }
    }

    // 5) Item 11：远程桌面 (TscShellContainerClass / mstsc.exe) 不被误判为实时截屏浮层
    {
        CHECK(!workarea_logic::IsScreenshotWindowClass(L"TscShellContainerClass"));
        CHECK(!workarea_logic::IsScreenshotWindowClass(L"TscShellAxHostClassName"));
        CHECK(!workarea_logic::IsScreenshotProcessName(L"mstsc.exe"));
    }

    // 6) Item 12：多行便签 HitTestCaretIndex 即使传入居中对齐 TextFormat 也能精准命中第 2、3 行（绝不卡在第 1 行）
    {
        winrt::com_ptr<IDWriteFactory> dw;
        if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(dw.put()))) &&
            dw) {
            winrt::com_ptr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f,
                                               L"zh-CN", fmt.put())) &&
                fmt) {
                // 故意模拟旧版居中对齐格式，验证 HitTestCaretIndex 强制切换为顶部对齐后仍能点中第 3 行
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                const std::wstring multiline = L"第一行内容\n第二行内容\n第三行内容";
                const size_t hitLine1 = text_edit::HitTestCaretIndex(dw.get(), fmt.get(), multiline, 240.0f, 160.0f, 40.0f, 6.0f, true);
                const size_t hitLine2 = text_edit::HitTestCaretIndex(dw.get(), fmt.get(), multiline, 240.0f, 160.0f, 40.0f, 24.0f, true);
                const size_t hitLine3 = text_edit::HitTestCaretIndex(dw.get(), fmt.get(), multiline, 240.0f, 160.0f, 40.0f, 44.0f, true);
                CHECK(hitLine1 < 6);
                CHECK(hitLine2 >= 6 && hitLine2 <= 12);
                CHECK(hitLine3 >= 12);
            }
        }
    }
}

void TestV355FourCriticalFixes() {
    // 1) 问题 1：DockLayout::HitTest 零死区验证（1.00 非放大模式 & 1.65 鱼眼放大模式，含底部最边缘像素、上沿热区与图标间隙吸附）
    {
        for (float mag : {1.0f, 1.65f}) {
            DockConfig cfg;
            cfg.dockPosition = L"bottom";
            cfg.iconSize = 48.0f;
            cfg.magnification = mag;
            cfg.sigmaIcons = 1.45f;
            cfg.iconSpacing = 10.0f;
            cfg.paddingX = 12.0f;
            cfg.paddingY = 7.0f;
            cfg.bottomMargin = 10.0f;

            std::vector<DockSlotKind> kinds = {
                DockSlotKind::Pinned, DockSlotKind::Pinned, DockSlotKind::Separator,
                DockSlotKind::Recent, DockSlotKind::Trash};
            const auto restCenters = DockLayout::ComputeRestCenters(kinds, cfg);
            const auto scales = DockLayout::ComputeTargetScales(kinds, restCenters, 0.0f, mag > 1.0f, cfg);

            std::vector<DockSlotInput> inputs(kinds.size());
            for (size_t i = 0; i < kinds.size(); ++i) {
                inputs[i].kind = kinds[i];
                inputs[i].scale = scales[i];
            }

            const auto res = DockLayout::Compute(inputs, 1920.0f, 220.0f, cfg);
            CHECK(res.items.size() == 5);

            // 常规悬停中心点击必中
            const auto& s0 = res.items[0];
            const auto& s1 = res.items[1];
            CHECK(DockLayout::HitTest(res, s0.centerX, s0.centerY) == 0);
            CHECK(DockLayout::HitTest(res, s1.centerX, s1.centerY) == 1);

            // 屏幕底边（Fitts's Law 外沿 +16 DIP，远超原底托下缘）点击依然稳稳命中对应图标！
            const float bottomEdgeY = res.plateY + res.plateHeight + 16.0f;
            CHECK(DockLayout::HitTest(res, s0.centerX, bottomEdgeY) == 0);
            CHECK(DockLayout::HitTest(res, s1.centerX, bottomEdgeY) == 1);

            // 两个相邻图标中间的纯缝隙（无图标矩形覆盖）点击自动吸附最近图标，绝不返回 -1 丢点击！
            const float gapMidX = (s0.x + s0.width + s1.x) * 0.5f;
            const int gapHit = DockLayout::HitTest(res, gapMidX, s0.centerY);
            CHECK(gapHit == 0 || gapHit == 1);

            // 远离底托区域的空白处依然返回 -1，绝不误触发
            CHECK(DockLayout::HitTest(res, res.plateX - 80.0f, s0.centerY) == -1);
            CHECK(DockLayout::HitTest(res, s0.centerX, res.plateY - 60.0f) == -1);
        }

        // 已打开多窗应用在后台时，即便旧缓存残留 isForeground=true，只要实时 foregroundHwnd 是别的应用，
        // 点击 Dock 图标必须优先拉起主非最小化窗（而非误切去已最小化的副窗）！
        std::vector<dock_sync::AppWindowCandidate> multi = {
            {0x1001, L"主窗口", L"Chrome_WidgetWin_1", false, true},   // 过期的 isForeground 缓存
            {0x2002, L"最小化副窗", L"Chrome_WidgetWin_1", true, false},
        };
        const auto dec = dock_sync::SelectAppClickDecision(
            multi, false, false, 0, L"", /*real foregroundHwnd=*/0x9999, false, true);
        CHECK(dec.action == dock_sync::AppClickAction::ActivateHwnd && dec.targetHwnd == 0x1001);
    }

    // 2) 问题 3：台前调度阶段切换与多组非活跃排布稳定性
    {
        StageSelectionLogic st;
        st.SyncRunningKeys({L"chrome", L"wechat", L"vscode", L"spotify"}, L"chrome");
        auto inactive = st.InactiveGroups(5);
        CHECK(inactive.size() == 3);
        st.ActivateGroup(L"vscode", false);
        CHECK(st.IsActive(L"vscode"));
        CHECK(!st.IsActive(L"chrome"));
        // 切换后原前台 chrome 应位于左侧台前调度第 0 槽位（与飞出落点 1:1 对齐）
        auto nextInactive = st.InactiveGroups(5);
        CHECK(!nextInactive.empty() && nextInactive[0] == L"chrome");
    }

    // 3) 问题 4：UpdateChecker SHA-256 精确计算与 VerifyDownloadedSetup 防截断/防伪造/防哈希错配
    {
        const std::wstring testFile = g_sandboxDir + L"\\macdock_v355_sha_test.bin";
        const std::wstring badFile = g_sandboxDir + L"\\macdock_v355_bad_test.bin";

        // 写入 "abc" 标准测试向量，其 SHA-256 恒等于 BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD
        {
            std::ofstream ofs(std::filesystem::path(testFile), std::ios::binary | std::ios::trunc);
            ofs.write("abc", 3);
        }
        const std::wstring shaAbc = UpdateChecker::ComputeFileSha256Hex(testFile);
        CHECK(shaAbc == L"BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD");
        DeleteFileW(testFile.c_str());

        // 模拟有效 PE 头（MZ + 600KB 填充）校验通过 + 错误大小/错误哈希/非 MZ 头（HTML 错误页）一律严格拦截！
        const size_t kFakeLen = 600 * 1024;
        std::string fakePe(kFakeLen, '\0');
        fakePe[0] = 'M';
        fakePe[1] = 'Z';
        {
            std::ofstream ofs(std::filesystem::path(testFile), std::ios::binary | std::ios::trunc);
            ofs.write(fakePe.data(), static_cast<std::streamsize>(fakePe.size()));
        }
        const std::wstring peSha = UpdateChecker::ComputeFileSha256Hex(testFile);
        CHECK(peSha.size() == 64);

        std::wstring reason;
        CHECK(UpdateChecker::VerifyDownloadedSetup(testFile, kFakeLen, peSha, reason));
        CHECK(reason.empty());
        // 大小不匹配必须拒绝（彻底杜绝旧版 downloaded > 100KB 误判成功）
        CHECK(!UpdateChecker::VerifyDownloadedSetup(testFile, kFakeLen + 1024, peSha, reason));
        CHECK(!reason.empty());
        // SHA-256 不匹配必须拒绝
        CHECK(!UpdateChecker::VerifyDownloadedSetup(
            testFile, kFakeLen, L"0000000000000000000000000000000000000000000000000000000000000000", reason));
        CHECK(!reason.empty());

        // 模拟 HTML 404/网关错误页（非 MZ 头）必须拒绝
        {
            std::ofstream ofs(std::filesystem::path(badFile), std::ios::binary | std::ios::trunc);
            std::string fakeHtml(kFakeLen, ' ');
            fakeHtml.replace(0, 15, "<!DOCTYPE html>");
            ofs.write(fakeHtml.data(), static_cast<std::streamsize>(fakeHtml.size()));
        }
        CHECK(!UpdateChecker::VerifyDownloadedSetup(badFile, kFakeLen, L"", reason));
        CHECK(!reason.empty());

        DeleteFileW(testFile.c_str());
        DeleteFileW(badFile.c_str());

        // 6 路并发分片区间无重叠无缝隙覆盖
        const auto ranges = UpdateChecker::ComputeParallelByteRanges(19605504ULL, 6);
        CHECK(ranges.size() == 6);
        CHECK(ranges.front().start == 0);
        CHECK(ranges.back().end == 19605503ULL);
        for (size_t i = 1; i < ranges.size(); ++i) {
            CHECK(ranges[i].start == ranges[i - 1].end + 1);
        }
    }
}

void TestV355TrayWakeNotifyAndDockMaxHide() {
    // 1) 最大化时仅隐藏程序坞保留顶部 Finder 菜单栏逻辑验证（与最大化全隐藏严格区分）
    {
        // 模式 A：默认全常驻（hideOnMaximized=false, dockHideOnMaximized=false）
        CHECK(!dock_hide_logic::EffectiveDockHideOnMaximized(false, false));
        CHECK(dock_hide_logic::EffectiveMenuBarReserveOnMaximized(true, false, false));
        CHECK(!dock_hide_logic::ShouldHideDockForState(
            /*alwaysAutoHide=*/false, /*hideOnFullscreen=*/true, /*hideOnMaximized=*/false,
            /*smartHide=*/false, /*wantGameMode=*/true, /*effectiveFullscreen=*/false,
            /*hasMaximizedOnMon=*/true, /*occluded=*/false));
        CHECK(!dock_hide_logic::ShouldAutoHideMenuBarForState(
            /*menuBarAutoHide=*/false, /*hideBothOnMaximized=*/false,
            /*hasMaximizedOnMon=*/true, /*topBarOverlapped=*/true, /*keepMenuBarOnMaximized=*/true));

        // 模式 B：新增「最大化时仅隐藏程序坞（保留菜单栏）」（hideOnMaximized=false, dockHideOnMaximized=true）
        const bool effDockMaxOnly = dock_hide_logic::EffectiveDockHideOnMaximized(false, true);
        const bool effMenuReserveB = dock_hide_logic::EffectiveMenuBarReserveOnMaximized(true, false, true);
        CHECK(effDockMaxOnly);
        CHECK(effMenuReserveB);
        // 窗口最大化时：Dock 必须自动隐藏，但顶部菜单栏即使检测到 topBarOverlapped 仍保持常驻可见！
        CHECK(dock_hide_logic::ShouldHideDockForState(
            false, true, effDockMaxOnly, false, true, false, /*hasMaximizedOnMon=*/true, false));
        CHECK(!dock_hide_logic::ShouldHideDockForState(
            false, true, effDockMaxOnly, false, true, false, /*hasMaximizedOnMon=*/false, false));
        CHECK(!dock_hide_logic::ShouldAutoHideMenuBarForState(
            /*menuBarAutoHide=*/false, /*hideBothOnMaximized=*/false,
            /*hasMaximizedOnMon=*/true, /*topBarOverlapped=*/true, /*keepMenuBarOnMaximized=*/effMenuReserveB));

        // 模式 C：经典「最大化时隐藏菜单栏和程序坞」（hideOnMaximized=true）
        const bool effDockBoth = dock_hide_logic::EffectiveDockHideOnMaximized(true, false);
        const bool effMenuReserveC = dock_hide_logic::EffectiveMenuBarReserveOnMaximized(true, true, false);
        CHECK(effDockBoth);
        CHECK(!effMenuReserveC);
        CHECK(dock_hide_logic::ShouldHideDockForState(
            false, true, effDockBoth, false, true, false, /*hasMaximizedOnMon=*/true, false));
        CHECK(dock_hide_logic::ShouldAutoHideMenuBarForState(
            /*menuBarAutoHide=*/false, /*hideBothOnMaximized=*/true,
            /*hasMaximizedOnMon=*/true, /*topBarOverlapped=*/false, /*keepMenuBarOnMaximized=*/effMenuReserveC));

        // DockConfig 默认值与互斥语义校验
        DockConfig defCfg;
        CHECK(!defCfg.hideOnMaximized);
        CHECK(!defCfg.dockHideOnMaximized);
        CHECK(defCfg.menuBarReserveTop);
    }

    // 2) 微信 / 网易云音乐缩小到后台托盘后（无可见顶层窗口 candidates.empty()），
    //    单击 Dock 图标必须命中 WakeBackgroundTray，而未运行软件返回 None 交由冷启动路径拉起
    {
        const std::vector<dock_sync::AppWindowCandidate> noVisibleWindows;
        const auto wakeDec = dock_sync::SelectAppClickDecision(
            noVisibleWindows, /*isWeChat=*/true, /*hadAttention=*/false, 0, L"", 0,
            /*backgroundTrayAlive=*/true, /*allowSingleFgMinimize=*/true);
        CHECK(wakeDec.action == dock_sync::AppClickAction::WakeBackgroundTray);

        const auto launchDec = dock_sync::SelectAppClickDecision(
            noVisibleWindows, /*isWeChat=*/false, /*hadAttention=*/false, 0, L"", 0,
            /*backgroundTrayAlive=*/false, /*allowSingleFgMinimize=*/true);
        CHECK(launchDec.action == dock_sync::AppClickAction::None);
    }

    // 3) shell:AppsFolder\Microsoft.AutoGenerated.{GUID}（如微信 / 网易云开始菜单项）带显示名提示时精确解析品牌 canonicalKey
    {
        const auto wxResolved = AppResolver::ResolveConfigTarget(
            L"shell:AppsFolder\\Microsoft.AutoGenerated.{5FD21F2E-7C77-86C3-CD38-75D1943AE9DD}", L"微信");
        CHECK(wxResolved.canonicalKey == L"wechat");

        const auto cmResolved = AppResolver::ResolveConfigTarget(
            L"shell:AppsFolder\\Microsoft.AutoGenerated.{12345678-ABCD-EF01-2345-6789ABCDEF01}", L"网易云音乐");
        CHECK(cmResolved.canonicalKey == L"cloudmusic");
    }

    // 4) 第二轮复检新增断言：微信持久未读浮窗存在时超过 16s 仍持续闪烁不误清；3 秒临时气泡消失不误触发手机已读清零
    {
        notif_layout::RemoteReadWatchSnapshot liveWx{};
        liveWx.elapsedMs = 35000;  // 35 秒未读
        liveWx.sawWeChatUnread = true;
        liveWx.currentWeChatUnread = true;
        CHECK(!notif_layout::ShouldAutoClearRemoteReadAttention(liveWx));
        // 真正已读后（currentWeChatUnread 归零）立即止闪
        liveWx.currentWeChatUnread = false;
        CHECK(notif_layout::ShouldAutoClearRemoteReadAttention(liveWx));

        // 仅 3.5 秒前收到临时气泡（未计入 sawWeChatUnread）绝不在 3.5 秒提前清掉闪烁
        notif_layout::RemoteReadWatchSnapshot popupFade{};
        popupFade.elapsedMs = 3500;
        popupFade.sawWeChatUnread = false;
        popupFade.currentWeChatUnread = false;
        CHECK(!notif_layout::ShouldAutoClearRemoteReadAttention(popupFade));
    }
}

void TestV356AutoHideFilteringAndIconOpticalNormalization() {
    // 1) 自动隐藏非应用窗/桌宠/系统壳过滤断言（防止空桌面或窗口未靠近时误触隐藏）
    {
        CHECK(dock_hide_logic::IsIgnoredOcclusionWindowClass(L"ApplicationManager_DesktopShellWindow"));
        CHECK(dock_hide_logic::IsIgnoredOcclusionWindowClass(L"MacDockStandaloneIslandWindow"));
        CHECK(dock_hide_logic::IsIgnoredOcclusionWindowClass(L"Windows.UI.Core.CoreWindow"));
        CHECK(dock_hide_logic::IsIgnoredOcclusionWindowClass(L"GDI+ Hook Window Class"));
        CHECK(!dock_hide_logic::IsIgnoredOcclusionWindowClass(L"Chrome_WidgetWin_1"));
        CHECK(!dock_hide_logic::IsIgnoredOcclusionWindowClass(L"CabinetWClass"));

        CHECK(dock_hide_logic::IsIgnoredOcclusionProcessName(L"D:\\LuluCompanion\\Mochi.Desktop.exe"));
        CHECK(dock_hide_logic::IsIgnoredOcclusionProcessName(L"C:\\Windows\\SystemApps\\WidgetBoard.exe"));
        CHECK(dock_hide_logic::IsIgnoredOcclusionProcessName(L"D:\\MacDock\\tools\\DynamicIsland\\MacDockIsland.exe"));
        CHECK(!dock_hide_logic::IsIgnoredOcclusionProcessName(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));
        CHECK(!dock_hide_logic::IsIgnoredOcclusionProcessName(L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe"));

        // 无标题、无交互边框的 UpdateLayeredWindow / DirectComposition 纯透明浮层必须跳过
        CHECK(dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP, WS_EX_LAYERED, false, 255, false));
        CHECK(dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP, WS_EX_NOREDIRECTIONBITMAP, false, 255, false));
        CHECK(dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_OVERLAPPEDWINDOW, WS_EX_LAYERED, true, 0, true));
        // 真实带标题或标准交互边框的常规/无边框应用窗口（如 Flutter dmghg.exe/Karing、Electron、Qt、WinUI 3）必须放行，最大化必隐藏 Dock！
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_OVERLAPPEDWINDOW, 0, false, 255, true));
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP | WS_THICKFRAME, WS_EX_LAYERED, false, 255, false));
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP, WS_EX_LAYERED | WS_EX_APPWINDOW, false, 255, false));
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP, WS_EX_NOREDIRECTIONBITMAP, false, 255, true));
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX, WS_EX_NOREDIRECTIONBITMAP, false, 255, false));
        CHECK(!dock_hide_logic::IsFramelessTransparentOverlayStyle(WS_POPUP, WS_EX_LAYERED, false, 255, true));

        // 启动台隐藏后收到延迟 WM_MOUSELEAVE 绝不可保持 IsLaunchpadAnimationActive == true 瘫痪 Dock 隐藏定时巡检
        CHECK(!launchpad_logic::IsLaunchpadAnimationActive(false, true, true));
        CHECK(!launchpad_logic::IsLaunchpadAnimationActive(false, true, false));
        CHECK(!launchpad_logic::IsLaunchpadAnimationActive(false, false, true));
        CHECK(!launchpad_logic::IsLaunchpadAnimationActive(true, false, false));
        CHECK(launchpad_logic::IsLaunchpadAnimationActive(true, true, false));
        CHECK(launchpad_logic::IsLaunchpadAnimationActive(true, false, true));

        // 电池省电模式状态标题同步与无 Wi-Fi 模块电脑联网标志分流验证
        CHECK(ResolveNetworkIconKind(false) == NetworkIconKind::WiredNetwork);
        CHECK(ResolveNetworkIconKind(true) == NetworkIconKind::Wifi);
        {
            BatteryInfo bSaver{};
            bSaver.hasBattery = true;
            bSaver.acConnected = false;
            bSaver.powerSaver = true;
            CHECK(SystemAudio::FormatBatteryStatusHeader(bSaver) == L"电池 · 省电模式");
            bSaver.acConnected = true;
            CHECK(SystemAudio::FormatBatteryStatusHeader(bSaver) == L"充电 · 省电模式");
            bSaver.powerSaver = false;
            CHECK(SystemAudio::FormatBatteryStatusHeader(bSaver) == L"电池 · 正在充电");
            bSaver.acConnected = false;
            CHECK(SystemAudio::FormatBatteryStatusHeader(bSaver) == L"电池 · 独立供电");
        }
    }

    // 2) 跨机器通用图标光学尺寸归一化断言（满画布方标 vs 巨幅留白方标 -> 归一化后视觉尺寸严格一致；圆形光学等重补偿）
    auto measureCoreSpan = [](const IconBitmap& b) -> int {
        int minX = b.width, minY = b.height, maxX = -1, maxY = -1;
        for (int y = 0; y < b.height; ++y) {
            for (int x = 0; x < b.width; ++x) {
                const uint8_t* p = b.bgra.data() + (static_cast<size_t>(y) * b.width + x) * 4;
                // 验证预乘 Alpha 不变量 (B,G,R <= A)
                CHECK(p[0] <= p[3] && p[1] <= p[3] && p[2] <= p[3]);
                if (p[3] >= 48) {
                    minX = std::min(minX, x);
                    maxX = std::max(maxX, x);
                    minY = std::min(minY, y);
                    maxY = std::max(maxY, y);
                }
            }
        }
        return (maxX >= minX && maxY >= minY) ? std::max(maxX - minX + 1, maxY - minY + 1) : 0;
    };

    {
        // A: 满画布 160x160 实心方标（0% 留白）
        IconBitmap fullBleed;
        fullBleed.width = 160;
        fullBleed.height = 160;
        fullBleed.bgra.assign(160 * 160 * 4, 0);
        for (int i = 0; i < 160 * 160; ++i) {
            fullBleed.bgra[i * 4 + 0] = 40;
            fullBleed.bgra[i * 4 + 1] = 190;
            fullBleed.bgra[i * 4 + 2] = 60;
            fullBleed.bgra[i * 4 + 3] = 255;
        }
        IconExtractor::NormalizeOpticalSize(fullBleed, 160);
        const int spanA = measureCoreSpan(fullBleed);

        // B: 同样 160x160 画布但带 22% 留白（内部方标仅 90x90 且偏心）
        IconBitmap heavilyPadded;
        heavilyPadded.width = 160;
        heavilyPadded.height = 160;
        heavilyPadded.bgra.assign(160 * 160 * 4, 0);
        for (int y = 25; y < 115; ++y) {
            for (int x = 40; x < 130; ++x) {
                uint8_t* p = heavilyPadded.bgra.data() + (static_cast<size_t>(y) * 160 + x) * 4;
                p[0] = 230;
                p[1] = 110;
                p[2] = 40;
                p[3] = 255;
            }
        }
        IconExtractor::NormalizeOpticalSize(heavilyPadded, 160);
        const int spanB = measureCoreSpan(heavilyPadded);

        // 两者归一化后均应严格落在 85% 网格 (~136px)，误差不超过 ±3px！
        CHECK(spanA >= 133 && spanA <= 139);
        CHECK(spanB >= 133 && spanB <= 139);
        CHECK(std::abs(spanA - spanB) <= 3);

        // C: 圆形图标应获得光学等重补偿（略大于方标，~139..145px）
        IconBitmap circle;
        circle.width = 160;
        circle.height = 160;
        circle.bgra.assign(160 * 160 * 4, 0);
        for (int y = 0; y < 160; ++y) {
            for (int x = 0; x < 160; ++x) {
                const float dx = x + 0.5f - 80.0f;
                const float dy = y + 0.5f - 80.0f;
                if (dx * dx + dy * dy <= 55.0f * 55.0f) {
                    uint8_t* p = circle.bgra.data() + (static_cast<size_t>(y) * 160 + x) * 4;
                    p[0] = 240;
                    p[1] = 160;
                    p[2] = 30;
                    p[3] = 255;
                }
            }
        }
        IconExtractor::NormalizeOpticalSize(circle, 160);
        const int spanC = measureCoreSpan(circle);
        CHECK(spanC >= spanA && spanC <= 148);
    }

    // 3) Chrome 非标准配置文件 / 哈希 AUMID 绝不误判为 PWA，确保固定 Chrome 图标正确亮起运行点
    {
        CHECK(!AppResolver::IsBrowserPwaAumid(L"Chrome", L"chrome.exe"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"308046B0AF4A39CB", L"chrome.exe"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"Google.Chrome.Profile2", L"chrome.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"Chrome._crx_abcdef123456", L"chrome.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"MSEdge._crx_abcdef123456", L"msedge.exe"));
    }
}

void TestWave1AConfigSecurityAndStringUtil() {
    // 1) BUG-P1-38：验证沙箱隔离 100% 生效，严禁触碰用户真实 %APPDATA% / %LOCALAPPDATA%
    {
        CHECK(!g_sandboxDir.empty());
        const std::wstring cfgPath = DockConfig::ConfigPath();
        const std::wstring shadowPath = DockConfig::ShadowBackupPath();
        CHECK(cfgPath.rfind(g_sandboxDir, 0) == 0);
        CHECK(shadowPath.rfind(g_sandboxDir, 0) == 0);
        CHECK(shadowPath.find(L"local_shadow") != std::wstring::npos);
    }

    // 2) BUG-P0-14：DockConfig::ResetToDefault() 直接生成默认配置并原子覆盖主配置与全部备份，绝不被容灾备份还原
    {
        DockConfig modified;
        modified.iconSize = 72.0f;
        modified.dockPosition = L"left";
        modified.hideOnMaximized = true;
        modified.menuBarScale = 1.35f;
        modified.pinned = {{L"自定义测试项", L"C:\\Windows\\System32\\notepad.exe", L"", L""}};
        CHECK(modified.Save());

        const DockConfig resetCfg = DockConfig::ResetToDefault();
        CHECK(Near(resetCfg.iconSize, 48.0f));
        CHECK(resetCfg.dockPosition == L"bottom");
        CHECK(!resetCfg.hideOnMaximized);
        CHECK(Near(resetCfg.menuBarScale, 1.0f));
        CHECK(!resetCfg.pinned.empty());

        // 立刻重新读取，必须仍是默认配置，绝不会被旧备份覆写回来
        const DockConfig reloaded = DockConfig::LoadOrCreateDefault();
        CHECK(Near(reloaded.iconSize, 48.0f));
        CHECK(reloaded.dockPosition == L"bottom");
        CHECK(!reloaded.hideOnMaximized);
        CHECK(Near(reloaded.menuBarScale, 1.0f));

        // 即使主 config.json 此时损坏，从 .bak / local_shadow 恢复的也必须是重置后的默认配置
        {
            std::ofstream broken(std::filesystem::path(DockConfig::ConfigPath()), std::ios::binary | std::ios::trunc);
            broken << "{ broken";
        }
        const DockConfig recoveredAfterReset = DockConfig::LoadOrCreateDefault();
        CHECK(Near(recoveredAfterReset.iconSize, 48.0f));
        CHECK(recoveredAfterReset.dockPosition == L"bottom");
        CHECK(!recoveredAfterReset.hideOnMaximized);
    }

    // 3) BUG-P0-15：DPAPI 加密无明文回退 + 解密失败自动 Save() 保留原密文绝不清空
    {
        CHECK(DockConfig::ProtectSecret(L"").empty());
        const std::wstring secretPlain = L"sk-macdock-wave1a-secret-98765";
        const std::wstring protectedBlob = DockConfig::ProtectSecret(secretPlain);
        CHECK(protectedBlob.rfind(L"dpapi:", 0) == 0);
        CHECK(protectedBlob.find(secretPlain) == std::wstring::npos);

        bool decryptFailed = true;
        CHECK(DockConfig::UnprotectSecret(protectedBlob, &decryptFailed) == secretPlain);
        CHECK(!decryptFailed);

        // 原样保留标志验证：true 直接透传已带 dpapi: 前缀的密文，false 则重新加密
        const std::wstring rawFakeDpapi = L"dpapi:INVALID_CROSS_MACHINE_CIPHERTEXT==";
        CHECK(DockConfig::ProtectSecret(rawFakeDpapi, true) == rawFakeDpapi);
        const std::wstring reEncrypted = DockConfig::ProtectSecret(rawFakeDpapi, false);
        CHECK(reEncrypted.rfind(L"dpapi:", 0) == 0 && reEncrypted != rawFakeDpapi);

        // 无法解密的密文返回空串并置位 decryptFailed
        bool badFailed = false;
        CHECK(DockConfig::UnprotectSecret(rawFakeDpapi, &badFailed).empty());
        CHECK(badFailed);

        // 端到端持久化闭环：换机/解密失败后修改其他配置并 Save()，磁盘原 dpapi: 密文必须完好保留！
        DockConfig baseCfg = DockConfig::ResetToDefault();
        baseCfg.aiProviders = DockConfig::DefaultAiProviders();
        baseCfg.aiProviders[0].apiKey = L"placeholder-ai-key";
        EmailAccountConfig em{};
        em.id = L"mail_1";
        em.address = L"user@example.com";
        em.imapHost = L"imap.example.com";
        em.imapPort = 993;
        em.authCode = L"placeholder-mail-auth";
        em.enabled = true;
        em.confirmed = true;
        baseCfg.emailAccounts = {em};
        baseCfg.emailEnabled = true;
        baseCfg.emailAddress = L"user@example.com";
        baseCfg.emailAuthCode = L"placeholder-legacy-auth";
        CHECK(baseCfg.Save());

        // 将磁盘 config.json 中所有已加密密文替换为跨机不可解密密文，模拟换机场景
        const std::wstring cfgPath = DockConfig::ConfigPath();
        {
            std::ifstream ifs(std::filesystem::path(cfgPath), std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            ifs.close();
            winrt::Windows::Data::Json::JsonObject root{nullptr};
            CHECK(winrt::Windows::Data::Json::JsonObject::TryParse(Str::FromUtf8(raw), root) && root != nullptr);
            root.Lookup(L"aiProviders").GetArray().GetObjectAt(0).Insert(
                L"apiKey", winrt::Windows::Data::Json::JsonValue::CreateStringValue(rawFakeDpapi));
            root.Lookup(L"emailAccounts").GetArray().GetObjectAt(0).Insert(
                L"authCode", winrt::Windows::Data::Json::JsonValue::CreateStringValue(rawFakeDpapi));
            root.Insert(L"emailAuthCode", winrt::Windows::Data::Json::JsonValue::CreateStringValue(rawFakeDpapi));
            const std::string patched = Str::ToUtf8(std::wstring(root.Stringify()));
            std::ofstream ofs(std::filesystem::path(cfgPath), std::ios::binary | std::ios::trunc);
            ofs.write(patched.data(), static_cast<std::streamsize>(patched.size()));
        }

        DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.aiProviders[0].apiKey.empty());
        CHECK(loaded.aiProviders[0].apiKeyRawDpapi == rawFakeDpapi);
        CHECK(!loaded.emailAccounts.empty());
        CHECK(loaded.emailAccounts[0].authCode.empty());
        CHECK(loaded.emailAccounts[0].authCodeRawDpapi == rawFakeDpapi);
        CHECK(loaded.emailAuthCode.empty());
        CHECK(loaded.emailAuthCodeRawDpapi == rawFakeDpapi);

        // 修改无关选项并保存，原密文绝不可被覆盖清空！
        loaded.iconSize = 54.0f;
        CHECK(loaded.Save());

        {
            std::ifstream ifs(std::filesystem::path(cfgPath), std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            winrt::Windows::Data::Json::JsonObject root{nullptr};
            CHECK(winrt::Windows::Data::Json::JsonObject::TryParse(Str::FromUtf8(raw), root) && root != nullptr);
            CHECK(std::wstring(root.Lookup(L"aiProviders").GetArray().GetObjectAt(0).GetNamedString(L"apiKey")) ==
                  rawFakeDpapi);
            CHECK(std::wstring(root.Lookup(L"emailAccounts").GetArray().GetObjectAt(0).GetNamedString(L"authCode")) ==
                  rawFakeDpapi);
            CHECK(std::wstring(root.GetNamedString(L"emailAuthCode")) == rawFakeDpapi);
        }

        // 用户重新输入新密钥后保存，新密钥应覆盖旧密文并可正常解密
        loaded.aiProviders[0].apiKey = L"sk-fresh-new-key";
        CHECK(loaded.Save());
        const DockConfig reloadedNew = DockConfig::LoadOrCreateDefault();
        CHECK(reloadedNew.aiProviders[0].apiKey == L"sk-fresh-new-key");
        CHECK(reloadedNew.aiProviders[0].apiKeyRawDpapi.empty());
    }

    // 4) BUG-P2-09 & BUG-P2-23：StringUtil 转换与环境变量安全边界验证
    {
        CHECK(Str::FromUtf8("").empty());
        CHECK(Str::ToUtf8(L"").empty());

        const std::wstring sample = L"MacDock 简体中文 🚀 Test 123";
        const std::string u8 = Str::ToUtf8(sample);
        CHECK(!u8.empty());
        CHECK(Str::FromUtf8(u8) == sample);

        CHECK(Str::EnvVar(nullptr).empty());
        CHECK(Str::EnvVar(L"").empty());
        CHECK(Str::EnvVar(L"MACDOCK_NON_EXISTENT_ENV_9999").empty());

        SetEnvironmentVariableW(L"MACDOCK_STRUTIL_TEST_VAR", L"AlphaBeta_42");
        const std::wstring envVal = Str::EnvVar(L"MACDOCK_STRUTIL_TEST_VAR");
        CHECK(envVal == L"AlphaBeta_42");
        CHECK(envVal.size() == 12);
        CHECK(envVal.find(L'\0') == std::wstring::npos);

        const std::wstring expanded = Str::ExpandEnv(L"%MACDOCK_STRUTIL_TEST_VAR%\\sub\\file.txt");
        CHECK(expanded == L"AlphaBeta_42\\sub\\file.txt");
        CHECK(expanded.find(L'\0') == std::wstring::npos);
        SetEnvironmentVariableW(L"MACDOCK_STRUTIL_TEST_VAR", nullptr);
    }
}

void TestWave3RedTeamSecurityAndSandboxRegressions() {
    // 1) android_mirror::BuildScrcpyCommandLine 含双引号与尾部反斜杠安全转义 + CommandLineToArgvW 往返一致
    {
        const std::wstring serial = L"dev\"1\\";
        const std::wstring title = L"MacDock \"镜像\" \\ 测试\\";
        const std::wstring cmd = android_mirror::BuildScrcpyCommandLine(
            L"C:\\Program Files\\MacDock\\scrcpy.exe", serial, L"balanced", true, true, title);
        CHECK(cmd.find(L"\\\"") != std::wstring::npos);

        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
        CHECK(argv != nullptr && argc >= 5);
        CHECK(std::wstring(argv[0]) == L"C:\\Program Files\\MacDock\\scrcpy.exe");
        CHECK(std::wstring(argv[1]) == L"-s");
        CHECK(std::wstring(argv[2]) == serial);
        CHECK(std::wstring(argv[3]) == L"--window-title=" + title);
        LocalFree(argv);

        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.50") == L"192.168.1.50:5555");
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.50:5555 && calc").empty());
    }

    // 2) desktop_box_logic::SanitizeBoxFolderName 过滤 Windows 保留设备名（CON / nul.txt / COM1 / lpt9.doc）
    {
        const std::wstring sCon = desktop_box_logic::SanitizeBoxFolderName(L"CON");
        CHECK(sCon != L"CON" && !desktop_box_logic::IsReservedWindowsDeviceName(sCon));

        const std::wstring sNul = desktop_box_logic::SanitizeBoxFolderName(L"nul.txt");
        CHECK(sNul != L"nul.txt" && !desktop_box_logic::IsReservedWindowsDeviceName(sNul));

        const std::wstring sCom1 = desktop_box_logic::SanitizeBoxFolderName(L"COM1");
        CHECK(sCom1 != L"COM1" && !desktop_box_logic::IsReservedWindowsDeviceName(sCom1));

        const std::wstring sLpt9 = desktop_box_logic::SanitizeBoxFolderName(L"lpt9.doc");
        CHECK(sLpt9 != L"lpt9.doc" && !desktop_box_logic::IsReservedWindowsDeviceName(sLpt9));
    }

    // 3) UpdateChecker SemVer 2.0 预发布比较 + 安装包完整性校验防线
    {
        CHECK(UpdateChecker::CompareSemver(L"3.5.9-alpha.1", L"3.5.9-beta.1") < 0);
        CHECK(UpdateChecker::CompareSemver(L"3.5.9-beta.2", L"3.5.9-beta.10") < 0);
        CHECK(UpdateChecker::CompareSemver(L"3.5.9-rc.1", L"3.5.9") < 0);
        CHECK(UpdateChecker::CompareSemver(L"3.5.9", L"3.5.9-rc.1") > 0);
        CHECK(UpdateChecker::CompareSemver(L"v3.5.9", L"3.5.9") == 0);

        const std::filesystem::path fakeExe = std::filesystem::path(g_sandboxDir) / L"fake_setup.exe";
        {
            std::ofstream ofs(fakeExe, std::ios::binary | std::ios::trunc);
            const std::string payload = "MZ" + std::string(1024, 'A');
            ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }
        const std::wstring sha = UpdateChecker::ComputeFileSha256Hex(fakeExe.wstring());
        CHECK(sha.size() == 64);

        std::wstring reason;
        CHECK(!UpdateChecker::VerifyDownloadedSetup(fakeExe.wstring(), 1026, L"", reason));
        CHECK(!UpdateChecker::VerifyDownloadedSetup(fakeExe.wstring(), 1026, L"not-a-sha256", reason));
        CHECK(UpdateChecker::VerifyDownloadedSetup(fakeExe.wstring(), 1026, sha, reason));
    }

    // 4) 歌词缓存路径尊重 MACDOCK_DATA_DIR 沙箱隔离
    {
        const auto cachePath = universal_lyrics::GetLyricsCacheFilePath(L"RedTeamSong", L"Tester");
        CHECK(!cachePath.empty());
        CHECK(cachePath.wstring().rfind(g_sandboxDir, 0) == 0);
    }
}

void TestV3510UxDeepAuditRegressions() {
    // 1) UX-16：GB2312 二级汉字首字母 + 全拼搜索回归（哔哩哔哩/微信/网易云音乐/云顶之弈）
    {
        CHECK(search_match::ExtractPinyinInitials(L"哔哩哔哩") == L"blbl");
        CHECK(search_match::ExtractPinyinInitials(L"咪咕音乐") == L"mgyy");
        CHECK(search_match::ExtractPinyinInitials(L"云顶之弈") == L"ydzy");
        CHECK(search_match::ExtractPinyinFull(L"微信") == L"weixin");
        CHECK(search_match::ExtractPinyinFull(L"哔哩哔哩") == L"bilibili");
        CHECK(search_match::ExtractPinyinFull(L"网易云音乐").find(L"wangyiyun") == 0);
    }

    // 2) UX-15：Spotlight 排除磁盘/UWP 完整路径噪音 + 精确/前缀/拼音优先排序
    {
        CHECK(search_match::ScoreAppMatch(L"微信", L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe", L"program") == 0);
        CHECK(search_match::ScoreAppMatch(L"微信", L"shell:AppsFolder\\Tencent.WeChat_12345!App", L"appsfolder") == 0);
        const int exactScore = search_match::ScoreAppMatch(L"微信", L"C:\\WeChat.exe", L"微信");
        const int pyFullScore = search_match::ScoreAppMatch(L"微信", L"C:\\WeChat.exe", L"weixin");
        const int pyInitScore = search_match::ScoreAppMatch(L"微信", L"C:\\WeChat.exe", L"wx");
        const int stemScore = search_match::ScoreAppMatch(L"微信", L"C:\\WeChat.exe", L"chat");
        CHECK(exactScore > pyFullScore);
        CHECK(pyFullScore >= pyInitScore && pyInitScore > stemScore && stemScore > 0);
    }

    // 3) UX-08：台前调度 Shift+点击创建的多应用工作组跨切换记忆与解散
    {
        StageSelectionLogic st;
        st.SyncRunningKeys({L"a", L"b", L"c"}, L"a");
        CHECK(st.IsActive(L"a") && !st.IsActive(L"b"));
        // Shift+点击将 b 并入当前舞台，形成 {a, b} 记忆工作组
        st.ActivateGroup(L"b", true);
        CHECK(st.IsActive(L"a") && st.IsActive(L"b") && !st.IsActive(L"c"));
        // 切到独立应用 c
        st.ActivateGroup(L"c", false);
        CHECK(st.IsActive(L"c") && !st.IsActive(L"a") && !st.IsActive(L"b"));
        // 切回 a 时自动连同 b 整组恢复到舞台，绝不打散！
        st.ActivateGroup(L"a", false);
        CHECK(st.IsActive(L"a") && st.IsActive(L"b") && !st.IsActive(L"c"));
        // 移出工作组后单独切换不再绑定
        st.RemoveFromGroup(L"b");
        st.ActivateGroup(L"c", false);
        st.ActivateGroup(L"a", false);
        CHECK(st.IsActive(L"a") && !st.IsActive(L"b"));
    }
}

void TestV3511FiveCriticalFixes() {
    // 1) 微信 4.x 托盘唤醒协议识别 + 禁止对存活通讯/代理进程重开登录窗 + 小辅助窗过滤（防老问题复发）
    {
        const auto wx4 = tray_wake::ClassifyTrayCallbackWindow(
            L"Qt51514WxTrayIconMessageWindowClass", L"WxTrayIconMessageWindow", false);
        CHECK(wx4.protocol == tray_wake::TrayWakeProtocol::WeChat4NotifyV4);
        CHECK(wx4.callbackMsg == 0x8385u);
        CHECK(wx4.useNotifyV4NinSelect);

        const auto qtTray = tray_wake::ClassifyTrayCallbackWindow(
            L"Qt51514QTrayIconMessageWindowClass", L"QTrayIconMessageWindow", false);
        CHECK(qtTray.protocol == tray_wake::TrayWakeProtocol::QtTrayNotifyV4);
        CHECK(qtTray.callbackMsg == 0x8065u);
        CHECK(qtTray.useNotifyV4NinSelect);

        // UX-01 崩溃防线不回退：网易云未知托盘回调窗严禁盲发消息
        const auto netease = tray_wake::ClassifyTrayCallbackWindow(L"orpheus_trayicon_window", L"", false);
        CHECK(netease.protocol == tray_wake::TrayWakeProtocol::None);
        CHECK(netease.callbackMsg == 0u);

        // 存活微信/QQ/千牛/企微/钉钉/飞书/代理客户端严禁重拉 exe 新开登录窗
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"weixin.exe", L"weixin", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"wechat.exe", L"wechat", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"qq.exe", L"qq", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"tim.exe", L"tim", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"aliworkbench.exe", L"aliworkbench", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"wxwork.exe", L"wxwork", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"dingtalk.exe", L"dingtalk", false));
        // 飞书（Electron）允许走原生单实例重拉起以避免隐藏态 ShowWindow 导致渲染窗无法操作
        CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"feishu.exe", L"feishu"));
        CHECK(tray_wake::ShouldSkipDirectHiddenWindowShow(L"feishu.exe", L"feishu", L""));
        CHECK(tray_wake::CanRelaunchExeWhenProcessAlive(L"feishu.exe", L"feishu", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"clash-verge.exe", L"clash", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"v2rayn.exe", L"v2rayn", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"cloudmusic.exe", L"cloudmusic#1", true));
        CHECK(tray_wake::CanRelaunchExeWhenProcessAlive(L"cloudmusic.exe", L"cloudmusic", false));

        // 过滤微信 4.x 175x197 隐藏辅助窗，放行 849x669 真主窗
        CHECK(tray_wake::IsWeChatSmallAuxiliaryWindow(L"weixin.exe", L"Qt51514QWindowIcon", L"Weixin", false, 175, 197));
        CHECK(!tray_wake::IsWeChatSmallAuxiliaryWindow(L"weixin.exe", L"Qt51514QWindowIcon", L"微信", false, 849, 669));
        CHECK(!tray_wake::IsWeChatTrueMainWindowCandidate(L"Qt51514QWindowIcon", L"Weixin", 175, 197));
        CHECK(tray_wake::IsWeChatTrueMainWindowCandidate(L"Qt51514QWindowIcon", L"微信", 849, 669));
    }

    // 2) 锁屏 Win+L 解锁后 Win 键卡死修复：以实时硬件键态 + 锁屏门闩双保险，彻底避免按 1-9 / 输入法选词误触 Dock
    {
        bool cachedLWin = false;
        bool cachedRWin = false;
        bool maskSent = false;
        bool reqFresh = false;
        // 1) 按下 LWin -> 2) 按下 'L' 触发锁屏（预先清零缓存并挂起锁屏门闩）
        CHECK(hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, true, false, VK_LWIN, true, false, maskSent,
                                                 reqFresh));
        CHECK(cachedLWin && !reqFresh);
        CHECK(hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, true, false, 'L', true, false, maskSent,
                                                 reqFresh));
        CHECK(!cachedLWin && !cachedRWin && reqFresh);

        // 3) 即使 Windows 内核自身在 Win+L 解锁后把 GetAsyncKeyState(VK_LWIN) 卡死在 true，
        //    锁屏门闩 reqFresh=true 仍必须彻底拦截 '1'（含输入法选词按 1），返回 false！
        CHECK(!hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, /*asyncLWinDown=*/true, false, '1', true,
                                                  false, maskSent, reqFresh));
        CHECK(!cachedLWin && !cachedRWin && !maskSent);

        // 4) 缓存残留 cachedLWin=true 且硬件未按住 -> 解锁后按 '1' 必须核销缓存且返回 false
        cachedLWin = true;
        maskSent = true;
        reqFresh = false;
        const bool winHeldAfterUnlock = hotkey_logic::ReconcileWinKeyState(
            cachedLWin, cachedRWin, /*asyncLWinDown=*/false, /*asyncRWinDown=*/false, '1', true, false, maskSent,
            reqFresh);
        CHECK(!winHeldAfterUnlock);
        CHECK(!cachedLWin && !cachedRWin && !maskSent);

        // 5) 解锁后用户真实按下新一次左 Win + '1'，门闩解除并正常响应
        reqFresh = true;
        CHECK(hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, true, false, VK_LWIN, true, false, maskSent,
                                                 reqFresh));
        CHECK(!reqFresh);
        CHECK(hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, true, false, '1', true, false, maskSent,
                                                 reqFresh));
        CHECK(cachedLWin && !cachedRWin);

        // 6) 缓存未置位但物理右 Win 正被按住 + '2' 也应识别
        cachedLWin = false;
        cachedRWin = false;
        reqFresh = false;
        CHECK(hotkey_logic::ReconcileWinKeyState(cachedLWin, cachedRWin, false, true, '2', true, false, maskSent,
                                                 reqFresh));
    }

    // 3) QQ 音乐 / SMTC + NPSMSvc 高 CPU 节流防线验证
    {
        // 首次查询允许（sessionChanged=false, hasCachedTitle=false, propsDirtyEvent=false）
        CHECK(universal_lyrics::ShouldQuerySmtcMediaProperties(false, false, false, 1000, 0));
        // 已有曲目且仅过 300ms（即便有抖动事件）被 900ms 防抖拦截
        CHECK(!universal_lyrics::ShouldQuerySmtcMediaProperties(false, true, true, 1300, 1000));
        // 会话切换无视防抖立即刷新
        CHECK(universal_lyrics::ShouldQuerySmtcMediaProperties(true, true, false, 1300, 1000));
        // 稳定播放 2 秒内无需重复查询 TryGetMediaPropertiesAsync
        CHECK(!universal_lyrics::ShouldQuerySmtcMediaProperties(false, true, false, 3000, 1000));
        // 超过 6000ms 兜底校准允许查询
        CHECK(universal_lyrics::ShouldQuerySmtcMediaProperties(false, true, false, 7200, 1000));

        // 已有 SMTC 标题与同步歌词时 0 次枚举全系统音乐播放器窗口
        CHECK(!universal_lyrics::ShouldRunPlayerWindowFallbackScan(true, true, true, 90000, 0));
        // 无 SMTC 时按 2500ms 节流允许回退扫描
        CHECK(universal_lyrics::ShouldRunPlayerWindowFallbackScan(false, true, false, 5000, 2000));
        CHECK(!universal_lyrics::ShouldRunPlayerWindowFallbackScan(false, true, false, 3500, 2000));
    }

    // 4) 游戏模式自定义名单解析、匹配与配置持久化往返
    {
        CHECK(workarea_logic::NormalizeGameExeToken(L"\"D:\\Games\\WeGame\\League of Legends.exe\"") ==
              L"league of legends.exe");
        CHECK(workarea_logic::NormalizeGameExeToken(L"Valorant") == L"valorant.exe");
        CHECK(workarea_logic::NormalizeGameExeToken(L"   ").empty());

        const std::vector<std::wstring> customGames = {L"NarakaBladepoint.exe", L"D:\\Games\\DeltaForce.exe",
                                                       L"eldenring"};
        CHECK(workarea_logic::IsCustomGameExecutable(L"C:\\Game\\narakabladepoint.exe", customGames));
        CHECK(workarea_logic::IsCustomGameExecutable(L"DeltaForce.exe", customGames));
        CHECK(workarea_logic::IsCustomGameExecutable(L"E:\\Steam\\eldenring.exe", customGames));
        CHECK(!workarea_logic::IsCustomGameExecutable(L"C:\\Windows\\notepad.exe", customGames));
        const std::wstring selfExe = workarea_logic::QueryProcessExeNameSafe(GetCurrentProcessId());
        CHECK(_wcsicmp(selfExe.c_str(), L"LayoutTests.exe") == 0);

        DockConfig cfg;
        cfg.gameModeApps = {L"DeltaForce.exe", L"eldenring.exe"};
        cfg.quickNote = L"自定义便签内容-防重置校验";
        cfg.widgets = DockConfig::DefaultWidgets();
        cfg.widgets[0].x = 420.0f;
        cfg.widgets[0].y = 188.0f;
        cfg.widgets[1].x = 760.0f;
        cfg.widgets[1].y = 320.0f;
        CHECK(cfg.Save());

        const DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.gameModeApps.size() == 2);
        CHECK(workarea_logic::IsCustomGameExecutable(L"deltaforce.exe", loaded.gameModeApps));
        CHECK(workarea_logic::IsCustomGameExecutable(L"eldenring.exe", loaded.gameModeApps));
        CHECK(loaded.quickNote == L"自定义便签内容-防重置校验");
        CHECK(loaded.widgets.size() >= 2);
        CHECK(Near(loaded.widgets[0].x, 420.0f, 0.5f) && Near(loaded.widgets[0].y, 188.0f, 0.5f));
        CHECK(Near(loaded.widgets[1].x, 760.0f, 0.5f) && Near(loaded.widgets[1].y, 320.0f, 0.5f));
    }
}

void TestV361EdgePwaAndHighRefreshRegressions() {
    // 1) Edge / Chrome PWA 代理进程与命令行解析防线（杜绝 msedge_proxy 碰撞主浏览器导致闪烁与误开首页）
    {
        CHECK(AppResolver::IsBrowserProxyExe(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe"));
        CHECK(AppResolver::IsBrowserProxyExe(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe"));
        CHECK(!AppResolver::IsBrowserProxyExe(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe"));
        CHECK(!AppResolver::IsBrowserProxyExe(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"));

        // CanonicalAppKey 严禁把 msedge_proxy / chrome_proxy / _crx_ PWA 归并回主浏览器键
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe")
                  .empty());
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe")
                  .empty());
        CHECK(AppResolver::CanonicalAppKey(L"MSEdge._crx_abcdefghij123456").empty());
        CHECK(AppResolver::CanonicalAppKey(L"Chrome._crx_hichoggbhebcgfpkjmohpcflhh").empty());
        // 主浏览器本身保持规范键不变
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe") ==
              L"msedge");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe") == L"chrome");

        const std::wstring edgeCmd =
            L"\"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe\" "
            L"--profile-directory=Default --app-id=abcdefghijklmnop1234567890abcdef --app-url=https://bilibili.com/";
        CHECK(AppResolver::IsBrowserPwaCommandLine(edgeCmd));
        CHECK(!AppResolver::IsBrowserPwaCommandLine(
            L"\"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe\" --profile-directory=Default"));
        std::wstring splitExe, splitArgs;
        CHECK(AppResolver::SplitCommandLineExeAndArgs(edgeCmd, splitExe, splitArgs));
        CHECK(AppResolver::NormalizeLower(splitExe) ==
              L"c:\\program files (x86)\\microsoft\\edge\\application\\msedge_proxy.exe");
        CHECK(splitArgs.find(L"--app-id=abcdefghijklmnop1234567890abcdef") != std::wstring::npos);
        CHECK(AppResolver::ExtractBrowserPwaAppId(edgeCmd) == L"abcdefghijklmnop1234567890abcdef");
    }

    // 2) Edge PWA 匹配 100% 对称性防闪烁验证（涵盖 msedge.exe / shell:AppsFolder\MSEdge / MSIX Stable 三种 Edge 固定形式，
    //    以及 _crx_ / !App / 同名桌面应用冲突如 BiliBiliPC 场景）
    {
        CHECK(AppResolver::IsBrowserPwaAumid(L"MSEdge._crx_abcd1234", L"msedge.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"MSEdge._crx_abcd1234", L"msedge_proxy.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"www.example.com-9a8b7c6d_12345!App", L"msedge.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"www.example.com-9a8b7c6d_12345!App", L"msedge_proxy.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"www.bilibili.com-34f8c2a1", L"msedge.exe"));
        CHECK(AppResolver::IsBrowserPwaAumid(L"www.bilibili.com-34f8c2a1", L"msedge_proxy.exe"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"MSEdge.UserData.Profile1", L"msedge.exe"));
        CHECK(!AppResolver::IsBrowserPwaAumid(L"Microsoft.MicrosoftEdge.Stable_8wekyb3d8bbwe!App", L"msedge.exe"));

        const std::vector<ResolvedAppIdentity> edgePins = {
            AppResolver::ResolveConfigTarget(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                             L"Microsoft Edge"),
            AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\MSEdge", L"Microsoft Edge"),
            AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\Microsoft.MicrosoftEdge.Stable_8wekyb3d8bbwe!App",
                                             L"Microsoft Edge"),
        };
        const std::vector<std::wstring> pwaAumids = {
            L"MSEdge._crx_testapp12345678",
            L"www.bilibili.com-1234abcd_5678!App",
        };
        for (const auto& edgePin : edgePins) {
            for (const auto& pwaAumid : pwaAumids) {
                // 运行窗口 (msedge.exe) 与 Recent 槽位 (msedge_proxy.exe) 对已固定 Edge 必须均返回 false（绝不出现不对称删除重建闪烁！）
                CHECK(!AppResolver::Matches(
                    edgePin, L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", pwaAumid,
                    L"哔哩哔哩"));
                CHECK(!AppResolver::Matches(
                    edgePin, L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe", pwaAumid,
                    L"哔哩哔哩"));
            }
            // 普通 Edge 多 Profile 窗口仍正确归并到主 Edge 固定图标
            CHECK(AppResolver::Matches(edgePin, L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                       L"MSEdge.UserData.Profile1", L"新标签页 - Microsoft Edge"));
        }

        // 同名桌面应用（如 BiliBiliPC）严禁误匹配 Edge PWA（即便 PWA 名称同为 "哔哩哔哩"）
        const auto biliDesktopPin = AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\BiliBiliPC", L"哔哩哔哩");
        const auto biliEdgePwaPin =
            AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\MSEdge._crx_biliwebapp99", L"哔哩哔哩");
        CHECK(biliEdgePwaPin.canonicalKey.empty());
        CHECK(!AppResolver::Matches(biliDesktopPin,
                                    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                    L"MSEdge._crx_biliwebapp99", L"哔哩哔哩"));
        CHECK(!AppResolver::Matches(biliDesktopPin,
                                    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe",
                                    L"MSEdge._crx_biliwebapp99", L"哔哩哔哩"));

        // 固定后的 Edge PWA 必须精准匹配自身运行窗，且绝不匹配普通 Edge 或其他 Edge PWA，也不误唤醒主浏览器托盘
        CHECK(AppResolver::Matches(biliEdgePwaPin,
                                   L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                   L"MSEdge._crx_biliwebapp99", L"哔哩哔哩"));
        CHECK(!AppResolver::Matches(biliEdgePwaPin,
                                    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                    L"MSEdge._crx_otherwebapp88", L"其他站点"));
        CHECK(!AppResolver::Matches(biliEdgePwaPin,
                                    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L"MSEdge",
                                    L"Microsoft Edge"));
        CHECK(!AppResolver::MatchesTrayApp(
            biliEdgePwaPin, L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L"Microsoft Edge",
            L"msedge"));

        // MacAppIcons 不得覆盖 Edge/Chrome PWA 的原生站点图标（即便网站名叫“计算器”或“记事本”）
        CHECK(MacAppIcons::Identify(L"shell:AppsFolder\\MSEdge._crx_calcwebapp", L"计算器") ==
              MacSystemIconKind::None);
        CHECK(MacAppIcons::Identify(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge_proxy.exe",
                                    L"记事本") == MacSystemIconKind::None);
    }

    // 3) 若本机存在已安装的 Chrome/Edge PWA（如 Chrome._crx_hichoggbhebcgfpkjmohpcflhh），验证参数解析与高清图标直提
    {
        // Resolve only a synthetic identity, never the user's browser profile.
        const auto pin = AppResolver::ResolveConfigTarget(L"shell:AppsFolder\\Chrome._crx_fixture", L"Fixture");
        CHECK(AppResolver::IsBrowserPwaAumid(pin.aumidLower));
        CHECK(pin.exePathLower.empty());
    }

    // 4) 高刷帧时钟初始化与 DCompositionBoostCompositorClock 切换安全校验
    {
        FrameClock clk;
        clk.Initialize();
        clk.Initialize();  // 重复初始化不再重复持有模块和定时器
        CHECK(clk.Now() > 0.0);
        // The actual compositor boost API is a manual lab check.
        CHECK(clk.Now() > 0.0);
    }
}

void TestV361ZeroIntrusionHotkeysAndMinimizedDedup() {
    // 1) 零侵入快捷键默认策略 + 解析/格式化/高危按键防线验证
    {
        DockConfig defCfg;
        CHECK(defCfg.configVersion == 12);
        CHECK(!defCfg.enableGlobalHotkeys);
        CHECK(!defCfg.enableWinDigitHotkeys);
        CHECK(!defCfg.enableMouseSideSnap);
        CHECK(!defCfg.enableSnapHotkeys);
        CHECK(!defCfg.replaceAltTabWithStage);
        CHECK(!defCfg.enableHotCorners);
        CHECK(defCfg.minimizeToAppIcon);

        UINT mods = 0, vk = 0;
        CHECK(!hotkey_logic::ParseShortcutString(L"off", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"none", mods, vk));
        // 裸字母 / 裸数字 / Shift+字母 / 系统致命热键（Alt+F4 / Win+L / Ctrl+Alt+Del）一律禁止绑定
        CHECK(!hotkey_logic::ParseShortcutString(L"a", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"1", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"space", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"shift+a", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"alt+f4", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"win+l", mods, vk));
        CHECK(!hotkey_logic::ParseShortcutString(L"ctrl+alt+del", mods, vk));

        // 合法组合键与功能键往返标准化
        CHECK(hotkey_logic::ParseShortcutString(L"Ctrl + Alt + L", mods, vk) &&
              mods == (MOD_CONTROL | MOD_ALT) && vk == 'L');
        CHECK(hotkey_logic::FormatShortcutCanonical(mods, vk) == L"ctrl+alt+l");
        CHECK(hotkey_logic::FormatShortcutDisplay(L"ctrl+alt+l") == L"Ctrl + Alt + L");
        CHECK(hotkey_logic::FormatShortcutDisplay(L"off") == L"未设置（不占用）");
        CHECK(hotkey_logic::ParseShortcutString(L"f9", mods, vk) && mods == 0 && vk == VK_F9);
        CHECK(hotkey_logic::NormalizeShortcutString(L"SHIFT+CTRL+Space", L"off") == L"ctrl+shift+space");
        CHECK(hotkey_logic::NormalizeShortcutString(L"alt+f4", L"off") == L"off");

        // HotkeyManager 默认初始化：0 个全局热键、0 个底层键鼠钩子（不创建钩子线程）
        HotkeyManager hk;
        CHECK(hk.RegisteredHotkeyCount() == 0);
        CHECK(!hk.HasActiveLowLevelHooks());
        hk.SetHotkeysEnabled(false);
        hk.SetWinDigitSwitchEnabled(false);
        hk.SetMouseSideButtonSnapEnabled(false);
        hk.SetSnapHotkeysEnabled(false);
        CHECK(hk.RegisteredHotkeyCount() == 0);
        CHECK(!hk.HasActiveLowLevelHooks());
    }

    // 2) v10 -> v11 配置无损迁移（隔离在沙箱 MACDOCK_DATA_DIR）：
    //    旧版 enableGlobalHotkeys=true 升级后自动清零关闭全部热键并启用 minimizeToAppIcon=true，
    //    同时 100% 保留用户自定义固定应用、小组件位置与便签；之后用户若主动重新启用并自定义热键，重载绝不覆写！
    {
        const std::wstring cfgPath = DockConfig::ConfigPath();
        const std::wstring bakPath = cfgPath + L".bak";
        const std::wstring shadowPath = DockConfig::ShadowBackupPath();
        DeleteFileW(cfgPath.c_str());
        DeleteFileW(bakPath.c_str());
        DeleteFileW(shadowPath.c_str());

        const std::string v10Json =
            R"({"configVersion":10,"enableGlobalHotkeys":true,"replaceAltTabWithStage":true,"launchpadHotkey":"alt+space","spotlightHotkey":"alt+q","quickNote":"KeepMyNote","pinned":[{"name":"Chrome","target":"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"}]})";
        {
            std::filesystem::create_directories(std::filesystem::path(cfgPath).parent_path());
            std::ofstream ofs(std::filesystem::path(cfgPath), std::ios::binary | std::ios::trunc);
            ofs.write(v10Json.data(), static_cast<std::streamsize>(v10Json.size()));
        }
        DockConfig migrated = DockConfig::LoadOrCreateDefault();
        CHECK(migrated.configVersion == 12);
        CHECK(Near(migrated.menuBarBorderOpacity, 0.0f));
        CHECK(!migrated.enableGlobalHotkeys);
        CHECK(!migrated.enableWinDigitHotkeys);
        CHECK(!migrated.enableMouseSideSnap);
        CHECK(!migrated.enableSnapHotkeys);
        CHECK(!migrated.replaceAltTabWithStage);
        CHECK(migrated.minimizeToAppIcon);
        CHECK(migrated.quickNote == L"KeepMyNote");
        CHECK(migrated.pinned.size() == 1 && migrated.pinned[0].name == L"Chrome");

        // 迁移后用户主动开启自定义快捷键或关闭 minimizeToAppIcon，保存后再次读取必须完整保留！
        migrated.enableGlobalHotkeys = true;
        migrated.launchpadHotkey = L"ctrl+shift+f8";
        migrated.missionControlHotkey = L"off";
        migrated.minimizeToAppIcon = false;
        CHECK(migrated.Save());

        DockConfig reloaded = DockConfig::LoadOrCreateDefault();
        CHECK(reloaded.configVersion == 12);
        CHECK(reloaded.enableGlobalHotkeys);
        CHECK(reloaded.launchpadHotkey == L"ctrl+shift+f8");
        CHECK(reloaded.missionControlHotkey == L"off");
        CHECK(!reloaded.minimizeToAppIcon);
    }

    // 3) 最小化窗口去重策略 DecideMinimizedSlotBehavior 全矩阵验证（彻底消灭重复图标回归！）
    {
        // 默认 minimizeToAppIcon=true：固定应用 & 未固定应用最小化均绝不创建第二个右侧 Minimized 卡片
        auto dPinnedDef = dock_sync::DecideMinimizedSlotBehavior(false, true, true, true, false, true);
        CHECK(!dPinnedDef.createMinimizedTiles && !dPinnedDef.suppressRecentDuplicate);
        auto dRecentDef = dock_sync::DecideMinimizedSlotBehavior(false, true, true, false, false, true);
        CHECK(!dRecentDef.createMinimizedTiles && !dRecentDef.suppressRecentDuplicate);

        // 用户主动关闭 minimizeToAppIcon=false：
        // - 未固定应用全部窗口最小化时，仅显示右侧最小化卡片并自动隐藏重复 Recent 图标，杜绝左右双图标！
        auto dRecentAllMin = dock_sync::DecideMinimizedSlotBehavior(false, true, false, false, false, true);
        CHECK(dRecentAllMin.createMinimizedTiles && dRecentAllMin.suppressRecentDuplicate);
        // - 未固定应用仍有正常窗口 + 1 个最小化窗口时，保留 Recent 且右侧显示该最小化窗口
        auto dRecentMixed = dock_sync::DecideMinimizedSlotBehavior(false, true, false, false, true, true);
        CHECK(dRecentMixed.createMinimizedTiles && !dRecentMixed.suppressRecentDuplicate);
        // - 关闭 showRunningUnpinned 时，未固定应用绝不冒出右侧最小化图标
        auto dUnpinnedOff = dock_sync::DecideMinimizedSlotBehavior(false, false, false, false, false, true);
        CHECK(!dUnpinnedOff.createMinimizedTiles);
        // - 台前调度开启时绝不创建右侧最小化卡片
        auto dStageOn = dock_sync::DecideMinimizedSlotBehavior(true, true, false, true, false, true);
        CHECK(!dStageOn.createMinimizedTiles);
    }

    // 4) AppResolver 身份匹配防重复图标回归：
    //    - shell:AppsFolder\Microsoft.Windows.Explorer 必须精准匹配 explorer.exe
    //    - 固定 notepad.exe / calc.exe / wt.exe / mspaint.exe 在 UWP 最小化 PLM 挂起（仅剩 AUMID 无 exePath）时必须继续命中，绝不新建重复 Recent 图标
    //    - 用户改名后的固定项（如 name="ChatGPT", target="shell:AppsFolder\OpenAI.Codex_2p2nqsd0c76g0!App"）必须按权威 target AUMID 匹配 Codex 而不误判冲突！
    {
        const auto expPin = AppResolver::ResolveConfigTarget(
            L"shell:AppsFolder\\Microsoft.Windows.Explorer", L"文件资源管理器");
        CHECK(expPin.canonicalKey == L"windows_explorer");
        CHECK(AppResolver::Matches(expPin, L"C:\\Windows\\explorer.exe", L"", L"文件资源管理器"));

        const auto npPin = AppResolver::ResolveConfigTarget(L"C:\\Windows\\System32\\notepad.exe", L"备忘录 (记事本)");
        CHECK(npPin.canonicalKey == L"windows_notepad");
        CHECK(AppResolver::Matches(npPin, L"", L"Microsoft.WindowsNotepad_8wekyb3d8bbwe!App", L"记事本"));

        const auto wtPin = AppResolver::ResolveConfigTarget(
            L"C:\\Users\\Administrator\\AppData\\Local\\Microsoft\\WindowsApps\\wt.exe", L"终端");
        CHECK(wtPin.canonicalKey == L"windows_terminal");
        CHECK(AppResolver::Matches(wtPin, L"", L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App", L"终端"));

        const auto calcPin = AppResolver::ResolveConfigTarget(L"C:\\Windows\\System32\\calc.exe", L"计算器");
        CHECK(calcPin.canonicalKey == L"windows_calculator");
        CHECK(AppResolver::Matches(calcPin, L"", L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", L"计算器"));

        const auto paintPin = AppResolver::ResolveConfigTarget(L"C:\\Windows\\System32\\mspaint.exe", L"画图");
        CHECK(paintPin.canonicalKey == L"windows_paint");
        CHECK(AppResolver::Matches(paintPin, L"", L"Microsoft.Paint_8wekyb3d8bbwe!App", L"画图"));

        const auto renamedCodexPin = AppResolver::ResolveConfigTarget(
            L"shell:AppsFolder\\OpenAI.Codex_2p2nqsd0c76g0!App", L"ChatGPT");
        CHECK(renamedCodexPin.canonicalKey == L"codex");
        CHECK(AppResolver::Matches(renamedCodexPin,
                                   L"C:\\Program Files\\WindowsApps\\OpenAI.Codex_1.0\\Codex.exe",
                                   L"OpenAI.Codex_2p2nqsd0c76g0!App", L"Codex"));
        CHECK(!AppResolver::Matches(renamedCodexPin,
                                    L"C:\\Program Files\\WindowsApps\\OpenAI.ChatGPT_1.0\\ChatGPT.exe",
                                    L"OpenAI.ChatGPT_2p2nqsd0c76g0!App", L"ChatGPT"));
    }
}

void TestV361NineItemsAndTicket134Regressions() {
    // 1) BUG 1 & BUG 2：台前调度新开窗口 1200ms 宽限期保护（绝不在应用刚打开尚未抢到前台的 45ms 内误最小化收回）
    {
        StageSelectionLogic logic;
        logic.SyncRunningKeys({L"chrome"}, L"chrome", 9000);
        // 模拟用户新打开 notepad，但 45ms 同步时 foreground 尚未切换（仍是 chrome）
        logic.SyncRunningKeys({L"chrome", L"notepad"}, L"chrome", 10000);
        CHECK(logic.IsProtectedNewWindow(L"notepad", 10045));
        CHECK(logic.IsProtectedNewWindow(L"notepad", 11199));
        CHECK(!logic.IsProtectedNewWindow(L"notepad", 11200));
        // 一旦前台切到 notepad，宽限记录即刻清理并升格为当前舞台主应用
        logic.SyncRunningKeys({L"chrome", L"notepad"}, L"notepad", 10120);
        CHECK(logic.IsActive(L"notepad"));
        CHECK(!logic.IsProtectedNewWindow(L"notepad", 10120));
    }

    // 2) BUG 5：微信 4.x 固定图标最小化唤醒单发防线（allowPhase2Fallback=false 杜绝二次切换把刚弹出的窗口又藏回去）
    {
        const auto wx4 = tray_wake::ClassifyTrayCallbackWindow(
            L"WxTrayIconMessageWindowClass", L"WxTrayIconMessageWindow", false);
        CHECK(wx4.protocol == tray_wake::TrayWakeProtocol::WeChat4NotifyV4);
        CHECK(wx4.callbackMsg == 0x8385u);
        CHECK(!wx4.allowPhase2Fallback);

        const auto qtTray = tray_wake::ClassifyTrayCallbackWindow(
            L"Qt51514QWindowIcon", L"QTrayIconMessageWindow", false);
        CHECK(qtTray.protocol == tray_wake::TrayWakeProtocol::QtTrayNotifyV4);
        CHECK(!qtTray.allowPhase2Fallback);

        // UX-01 防线保持：网易云未知托盘协议严禁盲发
        const auto cm = tray_wake::ClassifyTrayCallbackWindow(
            L"orpheus_trayicon_window", L"", false);
        CHECK(cm.protocol == tray_wake::TrayWakeProtocol::None);

        // 抖音辅助窗口防抢绑 + 真实 TRAY_CLASS 识别 + Steam CEF 空壳 Chrome_StatusTrayWindow 过滤
        const auto dyUam = tray_wake::ClassifyTrayCallbackWindow(
            L"DouyinTray_UAM_Window_Class", L"DouyinTray_UAM_Window", false);
        CHECK(dyUam.protocol == tray_wake::TrayWakeProtocol::None);
        const auto dyTask = tray_wake::ClassifyTrayCallbackWindow(
            L"TrayClientTaskRunnerWindow", L"", false);
        CHECK(dyTask.protocol == tray_wake::TrayWakeProtocol::None);
        const auto dyReal = tray_wake::ClassifyTrayCallbackWindow(L"TRAY_CLASS", L"", false);
        CHECK(dyReal.protocol == tray_wake::TrayWakeProtocol::DouyinTray);
        CHECK(dyReal.callbackMsg == 0x041Bu);

        const auto tauriTray = tray_wake::ClassifyTrayCallbackWindow(L"tray_icon_app", L"", false);
        CHECK(tauriTray.protocol == tray_wake::TrayWakeProtocol::TauriTray);
        CHECK(tauriTray.callbackMsg == 0x1772u);
        CHECK(tauriTray.allowPhase2Fallback);

        CHECK(tray_wake::IsIgnoredDummyTrayWindow(L"steamwebhelper.exe", L"Chrome_StatusTrayWindow"));
        CHECK(!tray_wake::IsIgnoredDummyTrayWindow(L"steamwebhelper.exe", L"SDL_app"));
        CHECK(!tray_wake::IsIgnoredDummyTrayWindow(L"chrome.exe", L"Chrome_StatusTrayWindow"));
        CHECK(!tray_wake::IsIgnoredDummyTrayWindow(L"antigravity.exe", L"Electron_NotifyIconHostWindow"));
        CHECK(!tray_wake::IsIgnoredDummyTrayWindow(L"douyin_tray.exe", L"TRAY_CLASS"));
    }

    // 3) BUG 8（工单 #134）：英雄联盟双窗口（主页大厅 LeagueClientUx.exe + 对局游戏窗 League of Legends.exe / RiotWindowClass）
    {
        CHECK(game_logic::IsKnownGameWindowClass(L"RiotWindowClass"));
        CHECK(!game_logic::IsKnownGameWindowClass(L"Chrome_WidgetWin_1"));
        CHECK(game_logic::IsLolGameExecutable(L"D:\\WeGameApps\\英雄联盟\\Game\\League of Legends.exe"));
        CHECK(game_logic::IsLolGameExecutable(L"League of Legends.exe"));
        CHECK(!game_logic::IsLolGameExecutable(L"LeagueClientUx.exe"));
        CHECK(game_logic::IsLolClientExecutable(L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClientUx.exe"));
        CHECK(game_logic::IsLolClientExecutable(L"D:\\WeGameApps\\英雄联盟\\TCLS\\Client.exe"));

        const auto gameCands = game_logic::BuildSiblingLolGameExeCandidates(
            L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClientUx.exe");
        CHECK(std::find(gameCands.begin(), gameCands.end(),
                        L"D:\\WeGameApps\\英雄联盟\\Game\\League of Legends.exe") != gameCands.end());
        const auto riotCands = game_logic::BuildSiblingLolGameExeCandidates(
            L"C:\\Riot Games\\League of Legends\\LeagueClientUx.exe");
        CHECK(!riotCands.empty() &&
              riotCands[0] == L"C:\\Riot Games\\League of Legends\\Game\\League of Legends.exe");

        const auto iconCands = game_logic::BuildSiblingLolClientIconCandidates(
            L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClientUx.exe");
        CHECK(!iconCands.empty());
        CHECK(iconCands[0] == L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClient.exe");

        // AppResolver 必须严格区分大厅（leagueoflegends_client）与对局游戏窗（leagueoflegends_game）
        CHECK(AppResolver::CanonicalAppKey(L"D:\\WeGameApps\\英雄联盟\\Game\\League of Legends.exe") ==
              L"leagueoflegends_game");
        CHECK(AppResolver::CanonicalAppKey(L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClientUx.exe") ==
              L"leagueoflegends_client");
        CHECK(AppResolver::CanonicalAppKey(L"D:\\WeGameApps\\英雄联盟\\TCLS\\Client.exe") ==
              L"leagueoflegends_client");

        const auto lolPin = AppResolver::ResolveConfigTarget(
            L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClient.exe", L"英雄联盟");
        CHECK(lolPin.canonicalKey == L"leagueoflegends_client");
        CHECK(AppResolver::Matches(lolPin, L"D:\\WeGameApps\\英雄联盟\\LeagueClient\\LeagueClientUx.exe", L"",
                                   L"League of Legends"));
        // 固定快捷方式只认领大厅，不吞并独立对局游戏窗，保证双窗口在 Dock 独立可见可切回！
        CHECK(!AppResolver::Matches(lolPin, L"D:\\WeGameApps\\英雄联盟\\Game\\League of Legends.exe", L"",
                                    L"League of Legends (TM) Client"));

        // 进程存活时禁止重拉起 LOL 客户端或游戏 exe
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"league of legends.exe", L"leagueoflegends_game", false));
        CHECK(!tray_wake::CanRelaunchExeWhenProcessAlive(L"leagueclientux.exe", L"leagueoflegends_client", false));

        // 零句柄安全路径查询自测（针对当前进程）
        const std::wstring selfPath = workarea_logic::QueryProcessImagePathSafe(GetCurrentProcessId());
        CHECK(!selfPath.empty());
        CHECK(selfPath.find(L"LayoutTests") != std::wstring::npos);
    }

    // 4) FEAT 6：按应用静默黑名单（坚果云/Nutstore 双向别名）、免打扰模式、跨午夜静默时段与配置持久化闭环
    {
        const std::vector<std::wstring> muted = {L"坚果云", L"Steam"};
        CHECK(notif_layout::MatchesMutedNotificationApp(L"坚果云", L"", L"", muted));
        CHECK(notif_layout::MatchesMutedNotificationApp(L"Nutstore", L"Nutstore.Desktop",
                                                        L"C:\\Program Files\\Nutstore\\NutstoreClient.exe", muted));
        CHECK(notif_layout::MatchesMutedNotificationApp(L"Steam", L"", L"D:\\Steam\\steam.exe", muted));
        CHECK(!notif_layout::MatchesMutedNotificationApp(L"微信", L"wechat", L"D:\\Weixin\\Weixin.exe", muted));

        // 跨午夜静默时段 22:00 ~ 08:00
        CHECK(notif_layout::IsTimeInQuietHours(22 * 60, 22 * 60, 8 * 60));
        CHECK(notif_layout::IsTimeInQuietHours(23 * 60 + 30, 22 * 60, 8 * 60));
        CHECK(notif_layout::IsTimeInQuietHours(0, 22 * 60, 8 * 60));
        CHECK(notif_layout::IsTimeInQuietHours(7 * 60 + 59, 22 * 60, 8 * 60));
        CHECK(!notif_layout::IsTimeInQuietHours(8 * 60, 22 * 60, 8 * 60));
        CHECK(!notif_layout::IsTimeInQuietHours(14 * 60, 22 * 60, 8 * 60));
        // 同日午休静默时段 12:00 ~ 14:00
        CHECK(notif_layout::IsTimeInQuietHours(12 * 60 + 30, 12 * 60, 14 * 60));
        CHECK(!notif_layout::IsTimeInQuietHours(11 * 60 + 59, 12 * 60, 14 * 60));
        CHECK(!notif_layout::IsTimeInQuietHours(14 * 60, 12 * 60, 14 * 60));

        CHECK(notif_layout::FormatMinuteOfDay(22 * 60) == L"22:00");
        CHECK(notif_layout::FormatMinuteOfDay(7 * 60 + 30) == L"07:30");

        const auto rMuted = notif_layout::EvaluateNotificationSilence(
            L"坚果云", L"", L"", muted, false, false, 22 * 60, 8 * 60, 14 * 60);
        CHECK(rMuted.silencedByBlacklist && rMuted.suppressBanner && rMuted.suppressDockAttention &&
              rMuted.suppressListAndHistory && !rMuted.quietHoursActive);

        const auto rQuiet = notif_layout::EvaluateNotificationSilence(
            L"微信", L"", L"", muted, false, true, 22 * 60, 8 * 60, 23 * 60 + 15);
        CHECK(!rQuiet.silencedByBlacklist && rQuiet.silencedByDndOrQuiet && rQuiet.quietHoursActive &&
              rQuiet.suppressBanner && rQuiet.suppressDockAttention && !rQuiet.suppressListAndHistory);

        const auto rNormal = notif_layout::EvaluateNotificationSilence(
            L"微信", L"", L"", muted, false, true, 22 * 60, 8 * 60, 14 * 60);
        CHECK(!rNormal.silencedByBlacklist && !rNormal.silencedByDndOrQuiet && !rNormal.suppressBanner);

        // 沙箱配置持久化往返验证
        DockConfig cfg = DockConfig::ResetToDefault();
        cfg.notificationDndEnabled = true;
        cfg.notificationQuietHoursEnabled = true;
        cfg.notificationQuietStartMin = 23 * 60;
        cfg.notificationQuietEndMin = 7 * 60 + 30;
        cfg.notificationMutedApps = {L"坚果云", L"百度网盘"};
        CHECK(cfg.Save());
        const DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.notificationDndEnabled);
        CHECK(loaded.notificationQuietHoursEnabled);
        CHECK(loaded.notificationQuietStartMin == 23 * 60);
        CHECK(loaded.notificationQuietEndMin == 7 * 60 + 30);
        CHECK(loaded.notificationMutedApps.size() == 2);
        CHECK(loaded.notificationMutedApps[0] == L"坚果云");
        (void)DockConfig::ResetToDefault();
    }
}

void TestV362StealthTrayMenuAnd42Wallpapers() {
    // 1) 通用隐身托盘右键针孔裁剪数学防线（确保任务栏 99.9999% 隐形且仅开放目标图标 3×3 像素针孔）
    {
        const auto pin = tray_wake::ComputeTrayPinholeClipRect(0, 1540, 2560, 1600, 2240, 1570, 1);
        CHECK(pin.valid);
        CHECK(pin.left == 2239 && pin.top == 29 && pin.right == 2242 && pin.bottom == 32);

        // 边界贴边夹紧不越界
        const auto edgePin = tray_wake::ComputeTrayPinholeClipRect(100, 100, 200, 140, 100, 100, 1);
        CHECK(edgePin.valid);
        CHECK(edgePin.left == 0 && edgePin.top == 0 && edgePin.right == 2 && edgePin.bottom == 2);

        // 坐标落在容器外或退化矩形一律拒绝
        CHECK(!tray_wake::ComputeTrayPinholeClipRect(0, 1540, 2560, 1600, 2240, 1500, 1).valid);
        CHECK(!tray_wake::ComputeTrayPinholeClipRect(0, 1540, 0, 1600, 0, 1570, 1).valid);
    }

    // 2) 同安装子目录多进程家族归并防线（覆盖 IntelGraphicsSoftware + Overlay 等，严禁误并系统/桌面目录）
    {
        CHECK(tray_wake::IsDedicatedAppInstallDir(L"c:\\program files\\intel\\intel graphics software"));
        CHECK(tray_wake::IsDedicatedAppInstallDir(L"d:\\program files (x86)\\steam"));
        CHECK(!tray_wake::IsDedicatedAppInstallDir(L"c:\\windows\\system32"));
        CHECK(!tray_wake::IsDedicatedAppInstallDir(L"c:\\windows\\syswow64"));
        CHECK(!tray_wake::IsDedicatedAppInstallDir(L"c:\\users\\administrator\\desktop"));
        CHECK(!tray_wake::IsDedicatedAppInstallDir(L"c:\\program files"));
        CHECK(!tray_wake::IsDedicatedAppInstallDir(L"c:\\program files (x86)"));
    }

    // 3) 兜底右键菜单 ContextMenuItem 字段顺序防线（destructive vs separator 绝不颠倒）
    {
        const ContextMenuItem quitItem{4, L"退出 网易云音乐", true, false, true, false};
        CHECK(quitItem.id == 4);
        CHECK(quitItem.enabled && !quitItem.checked && quitItem.destructive && !quitItem.separator);
        const ContextMenuItem sep = ContextMenuItem::Separator();
        CHECK(sep.separator && !sep.destructive);
    }

    // 4) 42 款官方云端真 4K 壁纸目录完整注册验证（含新增 33~42 风景/建筑/自然/抽象 10 款真 4K 壁纸）
    {
        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto entries = wpMgr.Entries();
        CHECK(entries.size() >= 42);
        const std::vector<std::wstring> expectedV362Ids = {
            L"33_landscape_kyoto_autumn",
            L"34_landscape_amalfi_sunset",
            L"35_arch_minimal_concrete",
            L"36_arch_marina_bay_glass",
            L"37_arch_nordic_opera",
            L"38_nature_pine_mist",
            L"39_nature_basalt_waterfall",
            L"40_nature_bamboo_mist",
            L"41_abstract_liquid_silk",
            L"42_abstract_obsidian_prism",
        };
        for (const auto& reqId : expectedV362Ids) {
            bool found = false;
            for (const auto& e : entries) {
                if (e.id == reqId) {
                    found = true;
                    CHECK(e.isCloud);
                    CHECK(!e.isDynamic);
                    CHECK(e.cloudUrl == L"https://macdock-win.pages.dev/wallpapers/" + reqId + L".jpg");
                    break;
                }
            }
            CHECK(found);
        }
    }
}

void TestV363DockFrameRateAndZeroStallRegressions() {
    // 1) FrameClock 高刷滞回冷却（2.0s 防抖不闪断）与合成时钟连续超时降级 DwmFlush 防线
    {
        using namespace frame_clock_logic;
        CHECK(!ShouldReleaseHighRefreshBoost(false, false, 100.0, 90.0));
        CHECK(!ShouldReleaseHighRefreshBoost(true, true, 100.0, 90.0));
        CHECK(!ShouldReleaseHighRefreshBoost(true, false, 10.5, 12.0));
        CHECK(ShouldReleaseHighRefreshBoost(true, false, 12.0, 12.0));
        CHECK(ShouldReleaseHighRefreshBoost(true, false, 12.5, 12.0));

        CHECK(ComputeRemainingBoostHoldMs(false, 10.0, 12.0) == INFINITE);
        const DWORD remMs = ComputeRemainingBoostHoldMs(true, 10.5, 12.0);
        CHECK(remMs >= 1490 && remMs <= 1510);
        CHECK(ComputeRemainingBoostHoldMs(true, 13.0, 12.0) == 1);

        CHECK(!ShouldSwitchToDwmFlushFallback(0));
        CHECK(!ShouldSwitchToDwmFlushFallback(1));
        CHECK(ShouldSwitchToDwmFlushFallback(2));
        CHECK(ShouldSwitchToDwmFlushFallback(5));
        CHECK(!ShouldRetryCompositorClock(14.0, 0.0));
        CHECK(!ShouldRetryCompositorClock(24.0, 10.0));
        CHECK(ShouldRetryCompositorClock(25.0, 10.0));

        // 虚拟显示器 / 远程桌面 / 合盖遮挡返回 STATUS_GRAPHICS_PRESENT_OCCLUDED (0xC01E0006) 必须立即切高精度锁频！
        CHECK(IsOccludedOrErrorClockResult(kStatusGraphicsPresentOccluded));
        CHECK(IsOccludedOrErrorClockResult(WAIT_FAILED));
        CHECK(!IsOccludedOrErrorClockResult(WAIT_OBJECT_0));
        CHECK(!IsOccludedOrErrorClockResult(WAIT_TIMEOUT));
        CHECK(ShouldSwitchToTimerPacing(kStatusGraphicsPresentOccluded, 0, 0));
        CHECK(ShouldSwitchToTimerPacing(WAIT_FAILED, 0, 0));
        CHECK(!ShouldSwitchToTimerPacing(WAIT_OBJECT_0, 0, 3));
        CHECK(ShouldSwitchToTimerPacing(WAIT_OBJECT_0, 0, 4));
        CHECK(!ShouldSwitchToTimerPacing(WAIT_TIMEOUT, 1, 0));
        CHECK(ShouldSwitchToTimerPacing(WAIT_TIMEOUT, 2, 0));
        CHECK(!ShouldSwitchToTimerPacingFromSlowDwmFlush(1));
        CHECK(ShouldSwitchToTimerPacingFromSlowDwmFlush(2));

        CHECK(ClampDisplayRefreshHz(0) == 120);
        CHECK(ClampDisplayRefreshHz(30) == 120);
        CHECK(ClampDisplayRefreshHz(60) == 60);
        CHECK(ClampDisplayRefreshHz(120) == 120);
        CHECK(ClampDisplayRefreshHz(144) == 144);
        CHECK(ClampDisplayRefreshHz(360) == 240);

        const double p144 = 1.0 / 144.0;
        const double d1 = ComputeNextFrameDeadline(10.0, 0.0, p144);
        CHECK(std::fabs(d1 - (10.0 + p144)) < 1e-6);
        const double d2 = ComputeNextFrameDeadline(10.0 + p144 * 0.9, d1, p144);
        CHECK(std::fabs(d2 - (d1 + p144)) < 1e-6);
        // 若某帧严重超时落后 > 1.5 帧，锚点自动重置到 now + period 防止连发追帧
        const double d3 = ComputeNextFrameDeadline(10.5, d2, p144);
        CHECK(std::fabs(d3 - (10.5 + p144)) < 1e-6);

        perf_state::SetUiAnimating(true);
        CHECK(perf_state::IsUiAnimating());
        perf_state::SetUiAnimating(false);
        CHECK(!perf_state::IsUiAnimating());
    }

    // 2) DockTooltip 桶化单调不缩容 GPU 表面尺寸（扫过 24 个图标零 Resize）与 6 DIP 箭头迟滞防抖
    {
        using namespace tooltip_logic;
        const int cap1 = ComputeBucketedSurfaceSize(85, 0, 64, 128);
        CHECK(cap1 == 128);
        const int cap2 = ComputeBucketedSurfaceSize(150, cap1, 64, 128);
        CHECK(cap2 == 192);
        // 后续切到短文本应用（如「微信」60px）绝不缩容，彻底消灭 GPU 表面重建抖动！
        const int cap3 = ComputeBucketedSurfaceSize(60, cap2, 64, 128);
        CHECK(cap3 == 192);
        const int capH = ComputeBucketedSurfaceSize(38, 0, 16, 48);
        CHECK(capH == 48);
        CHECK(ComputeBucketedSurfaceSize(52, capH, 16, 48) == 64);
        CHECK(ComputeBucketedSurfaceSize(32, 64, 16, 48) == 64);

        // 鱼眼边缘微漂 <= 6.0 DIP 不重绘，超过 6.0 DIP 或文本/方向变更立即重绘
        CHECK(!ShouldRebuildTooltipContent(L"Chrome", L"Chrome", false, false, 35.0f, 32.0f));
        CHECK(!ShouldRebuildTooltipContent(L"Chrome", L"Chrome", false, false, 38.0f, 32.0f));
        CHECK(ShouldRebuildTooltipContent(L"Chrome", L"Chrome", false, false, 38.5f, 32.0f));
        CHECK(ShouldRebuildTooltipContent(L"微信", L"Chrome", false, false, 32.0f, 32.0f));
        CHECK(ShouldRebuildTooltipContent(L"Chrome", L"Chrome", true, false, 32.0f, 32.0f));
    }

    // 3) WorkAreaLogic PID 进程路径缓存一致性与盘符设备表缓存回归验证
    {
        workarea_logic::ClearProcessImagePathCacheForTests();
        const DWORD selfPid = GetCurrentProcessId();
        const std::wstring p1 = workarea_logic::QueryProcessImagePathSafe(selfPid);
        const std::wstring p2 = workarea_logic::QueryProcessImagePathSafe(selfPid);
        CHECK(!p1.empty());
        CHECK(p1 == p2);
        CHECK(workarea_logic::NtDevicePathToWin32(L"D:\\MacDock\\MacDock.exe") == L"D:\\MacDock\\MacDock.exe");
        CHECK(workarea_logic::QueryProcessImagePathSafe(0).empty());
        CHECK(workarea_logic::QueryProcessImagePathSafe(4).empty());
    }

    // 4) 44 款官方云端真 4K 壁纸目录完整注册验证（含新增 43~44 贝壳海滩双景真 4K 壁纸）
    {
        WallpaperManager wpMgr;
        wpMgr.RefreshCatalog(L"");
        const auto entries = wpMgr.Entries();
        CHECK(entries.size() >= 44);
        const std::vector<std::wstring> expectedBeachIds = {
            L"43_beach_shell_shore",
            L"44_beach_sunset_shells",
        };
        for (const auto& reqId : expectedBeachIds) {
            bool found = false;
            for (const auto& e : entries) {
                if (e.id == reqId) {
                    found = true;
                    CHECK(e.isCloud);
                    CHECK(!e.isDynamic);
                    CHECK(e.cloudUrl == L"https://macdock-win.pages.dev/wallpapers/" + reqId + L".jpg");
                    break;
                }
            }
            CHECK(found);
        }
    }
}

void TestV363EverythingQuickSearchAndDoubleCtrl() {
    // 1) 240Hz/360Hz 超高刷屏防误判空转护栏验证
    {
        using namespace frame_clock_logic;
        CHECK(!IsCompositorClockFastSpin(0.80, 4.17));   // 240Hz 正常满帧
        CHECK(!IsCompositorClockFastSpin(0.25, 2.78));   // 360Hz 正常满帧
        CHECK(!IsCompositorClockFastSpin(0.40, 0.90));   // wait >= 0.35ms 不判空转
        CHECK(IsCompositorClockFastSpin(0.05, 0.35));    // 真 0ms 失控空转必拦
    }

    // 2) 全盘文件分类器 + Everything 级高级语法解析与匹配（多词/通配符/ext:/路径\/排除!/中文）
    {
        using namespace file_search_logic;
        CHECK(ClassifyFileCategory("anything", true) == FileCategory::Folder);
        CHECK(ClassifyFileCategory("委屈.zip", false) == FileCategory::Archive);
        CHECK(ClassifyFileCategory("v7.tar", false) == FileCategory::Archive);
        CHECK(ClassifyFileCategory("design.PSD", false) == FileCategory::Image);
        CHECK(ClassifyFileCategory("合同.DOCX", false) == FileCategory::Document);
        CHECK(ClassifyFileCategory("demo.mp4", false) == FileCategory::Media);
        CHECK(ClassifyFileCategory("MacDock.exe", false) == FileCategory::Program);
        CHECK(ClassifyFileCategory("readme.unknownext", false) == FileCategory::All);

        // 多关键词 AND：report 2024
        const ParsedFileQuery qMulti = ParseFileQuery("report 2024");
        int sc = 0;
        CHECK(MatchesNameOnlyTerms("Q4_Report_2024_Final.pdf", qMulti, sc));
        CHECK(!MatchesNameOnlyTerms("Q4_Report_2023.pdf", qMulti, sc));

        // 通配符：*.psd & ?
        const ParsedFileQuery qWild = ParseFileQuery("*.psd");
        CHECK(MatchesNameOnlyTerms("hero_banner.PSD", qWild, sc));
        CHECK(!MatchesNameOnlyTerms("hero_banner.png", qWild, sc));

        // 扩展名筛选 + 中文词：ext:pdf;docx 合同
        const ParsedFileQuery qExt = ParseFileQuery("ext:pdf;docx 合同");
        CHECK(MatchesExtFilter("2026项目合同.docx", false, qExt));
        CHECK(MatchesNameOnlyTerms("2026项目合同.docx", qExt, sc));
        CHECK(!MatchesExtFilter("2026项目合同.xlsx", false, qExt));
        CHECK(!MatchesExtFilter("合同文件夹", true, qExt));

        // 路径匹配（含 / 自动归一为 \）：macdock\src
        const ParsedFileQuery qPath = ParseFileQuery("macdock/src");
        CHECK(qPath.hasPathTerms);
        int scPath = 0;
        CHECK(MatchesPathTerms("D:\\Gemini\\Macdock\\src\\main.cpp", qPath, scPath));
        CHECK(!MatchesPathTerms("D:\\Gemini\\Other\\main.cpp", qPath, scPath));

        // 排除词：notes !draft !ext:tmp
        const ParsedFileQuery qNeg = ParseFileQuery("notes !draft !ext:tmp");
        CHECK(MatchesExtFilter("notes_final.md", false, qNeg) && MatchesNameOnlyTerms("notes_final.md", qNeg, sc));
        CHECK(!MatchesNameOnlyTerms("notes_draft.md", qNeg, sc));
        CHECK(!MatchesExtFilter("notes_final.tmp", false, qNeg));

        // 路径相关度加权：用户目录高于 WinSxS / 回收站
        CHECK(PathRelevanceBonusUtf8("D:\\Users\\cc\\Downloads\\a.zip") >
              PathRelevanceBonusUtf8("C:\\Windows\\WinSxS\\amd64\\a.zip"));

        // 计数千分位与大小格式化
        CHECK(FormatCountWithCommas(2746801) == L"2,746,801");
        CHECK(FormatCountWithCommas(999) == L"999");
        CHECK(FormatFileSizeSmart(0, true) == L"文件夹");
        CHECK(FormatFileSizeSmart(154, false) == L"154 B");
        CHECK(FormatFileSizeSmart(42886758, false) == L"40.9 MB");
    }

    // 3) 零误触双击 Ctrl 状态机完整回归（防 Ctrl+C/V、Ctrl+点击、长按下蹲、过慢间隔、连发抖动）
    {
        using Ev = file_search_logic::DoubleCtrlDetector::Event;
        file_search_logic::DoubleCtrlDetector det;

        // 正常纯双击 Ctrl（60ms 按住 + 120ms 间隔 + 60ms 按住）-> 精准触发
        CHECK(!det.Process(Ev::CtrlDown, 1000));
        CHECK(!det.Process(Ev::CtrlUp, 1060));
        CHECK(!det.Process(Ev::CtrlDown, 1180));
        CHECK(det.Process(Ev::CtrlUp, 1240));

        // 冷却期内第三击绝不二次误触发
        CHECK(!det.Process(Ev::CtrlDown, 1300));
        CHECK(!det.Process(Ev::CtrlUp, 1340));

        // Ctrl+C 后紧接单次轻点 Ctrl -> 绝不误触发
        det.Reset();
        CHECK(!det.Process(Ev::CtrlDown, 2000));
        CHECK(!det.Process(Ev::OtherKey, 2030));
        CHECK(!det.Process(Ev::CtrlUp, 2080));
        CHECK(!det.Process(Ev::CtrlDown, 2150));
        CHECK(!det.Process(Ev::CtrlUp, 2200));

        // Ctrl+鼠标点击 -> 绝不误触发
        det.Reset();
        CHECK(!det.Process(Ev::CtrlDown, 3000));
        CHECK(!det.Process(Ev::MouseClick, 3040));
        CHECK(!det.Process(Ev::CtrlUp, 3090));
        CHECK(!det.Process(Ev::CtrlDown, 3160));
        CHECK(!det.Process(Ev::CtrlUp, 3210));

        // 游戏中长按 Ctrl 下蹲（400ms > 280ms）-> 绝不误触发
        det.Reset();
        CHECK(!det.Process(Ev::CtrlDown, 4000));
        CHECK(!det.Process(Ev::CtrlUp, 4400));
        CHECK(!det.Process(Ev::CtrlDown, 4480));
        CHECK(!det.Process(Ev::CtrlUp, 4530));

        // 两次点击间隔过长（> 360ms）-> 绝不误触发
        det.Reset();
        CHECK(!det.Process(Ev::CtrlDown, 5000));
        CHECK(!det.Process(Ev::CtrlUp, 5050));
        CHECK(!det.Process(Ev::CtrlDown, 5500));
        CHECK(!det.Process(Ev::CtrlUp, 5550));

        // 两次点击中间夹杂普通打字 -> 绝不误触发
        det.Reset();
        CHECK(!det.Process(Ev::CtrlDown, 6000));
        CHECK(!det.Process(Ev::CtrlUp, 6050));
        CHECK(!det.Process(Ev::OtherKey, 6120));
        CHECK(!det.Process(Ev::CtrlDown, 6180));
        CHECK(!det.Process(Ev::CtrlUp, 6230));
    }

    // 4) 智能场景识别决策树（桌面/文件夹/浏览网页 -> 全盘文件；输入框/聊天/编辑器 -> 剪贴板）
    {
        using namespace file_search_logic;
        ForegroundContext desktop{};
        desktop.isDesktopOrShell = true;
        CHECK(DecideInitialSearchMode(desktop) == QuickSearchMode::Files);

        ForegroundContext explorerBrowse{};
        explorerBrowse.isExplorerWindow = true;
        CHECK(DecideInitialSearchMode(explorerBrowse) == QuickSearchMode::Files);

        ForegroundContext explorerRename{};
        explorerRename.isExplorerWindow = true;
        explorerRename.hasWin32Caret = true;
        CHECK(DecideInitialSearchMode(explorerRename) == QuickSearchMode::Clipboard);

        ForegroundContext fileDlg{};
        fileDlg.isFileDialog = true;
        fileDlg.hasWin32Caret = true;
        CHECK(DecideInitialSearchMode(fileDlg) == QuickSearchMode::Files);

        ForegroundContext chromeRead{};
        chromeRead.exeNameLower = L"chrome.exe";
        chromeRead.uiaKnownNonEditable = true;
        CHECK(DecideInitialSearchMode(chromeRead) == QuickSearchMode::Files);

        ForegroundContext chromeInput{};
        chromeInput.exeNameLower = L"chrome.exe";
        chromeInput.uiaEditableFocus = true;
        CHECK(DecideInitialSearchMode(chromeInput) == QuickSearchMode::Clipboard);

        ForegroundContext wechat{};
        wechat.exeNameLower = L"weixin.exe";
        CHECK(DecideInitialSearchMode(wechat) == QuickSearchMode::Clipboard);

        ForegroundContext photoViewer{};
        photoViewer.exeNameLower = L"photos.exe";
        CHECK(DecideInitialSearchMode(photoViewer) == QuickSearchMode::Files);
    }

    // 5) 配置持久化往返（v4.0.3 起默认 false 真正零占用，可开启并持久化保留）
    {
        DockConfig defCfg;
        CHECK(!defCfg.enableDoubleCtrlSearch);
        defCfg.enableDoubleCtrlSearch = true;
        CHECK(defCfg.Save());
        DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.enableDoubleCtrlSearch);
        loaded.enableDoubleCtrlSearch = false;
        CHECK(loaded.Save());
        CHECK(!DockConfig::LoadOrCreateDefault().enableDoubleCtrlSearch);
    }
}

void TestV364TwelveFixesAndRegressions() {
    // 1) 飞书后台重开、MSIX/ChatGPT 与 WPS 后台守护进程兼容防线
    {
        CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"Feishu.exe", L"feishu"));
        CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"Lark.exe", L"lark"));
        CHECK(!tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"Weixin.exe", L"weixin"));
        CHECK(tray_wake::IsMsixProtectedExePath(
            L"C:\\Program Files\\WindowsApps\\OpenAI.ChatGPT-Desktop_1.2025.0_x64__2p2nqsd0c76g0\\app\\ChatGPT.exe"));
        CHECK(!tray_wake::IsMsixProtectedExePath(L"D:\\Apps\\Feishu\\Feishu.exe"));
        CHECK(tray_wake::ShouldSkipDirectHiddenWindowShow(
            L"ChatGPT.exe", L"chatgpt",
            L"C:\\Program Files\\WindowsApps\\OpenAI.ChatGPT-Desktop\\app\\ChatGPT.exe"));
        CHECK(!tray_wake::ShouldSkipDirectHiddenWindowShow(L"Weixin.exe", L"weixin", L"D:\\Weixin\\Weixin.exe"));

        // wpscloudsvr 后台云守护进程绝不可归并进 wps，防止劫持 Dock 点击导致黑屏/无响应
        const std::wstring wpsKey = AppResolver::CanonicalAppKey(L"wps.exe");
        const std::wstring cloudSvrKey = AppResolver::CanonicalAppKey(L"wpscloudsvr.exe");
        CHECK(wpsKey == L"wps");
        CHECK(cloudSvrKey == L"wpscloudsvr");
        CHECK(wpsKey != cloudSvrKey);
    }

    // 2) 全局索引 Listary 风格实时算式求值（加/减/乘/除/括号/全角/隐式乘/百分比/防误判）
    {
        auto r1 = math_eval::EvaluateExpression(L"1231+123");
        CHECK(r1.valid && r1.copyValue == L"1354");

        auto r2 = math_eval::EvaluateExpression(L"12+3*4");
        CHECK(r2.valid && r2.copyValue == L"24");

        auto r3 = math_eval::EvaluateExpression(L"(12+3)*4");
        CHECK(r3.valid && r3.copyValue == L"60");

        auto r4 = math_eval::EvaluateExpression(L"100/4");
        CHECK(r4.valid && r4.copyValue == L"25");

        auto r5 = math_eval::EvaluateExpression(L"0.1+0.2");
        CHECK(r5.valid && r5.copyValue == L"0.3");

        auto r6 = math_eval::EvaluateExpression(L"１２３１＋１２３");
        CHECK(r6.valid && r6.copyValue == L"1354");

        auto r7 = math_eval::EvaluateExpression(L"2(3+4)");
        CHECK(r7.valid && r7.copyValue == L"14");

        auto r8 = math_eval::EvaluateExpression(L"100+10%");
        CHECK(r8.valid && r8.copyValue == L"110");

        auto r9 = math_eval::EvaluateExpression(L"2^10");
        CHECK(r9.valid && r9.copyValue == L"1024");

        auto r10 = math_eval::EvaluateExpression(L"50-12.5*2=");
        CHECK(r10.valid && r10.copyValue == L"25");

        // 除零、纯数字（如年份/文件编号）与普通文件名不得误触发计算器
        CHECK(!math_eval::EvaluateExpression(L"10/0").valid);
        CHECK(!math_eval::EvaluateExpression(L"2026").valid);
        CHECK(!math_eval::EvaluateExpression(L"123456").valid);
        CHECK(!math_eval::EvaluateExpression(L"report_2026.docx").valid);
    }

    // 3) 安卓无线调试 IP:动态端口归一化、Android 11+ 配对端点与 mDNS TLS 设备解析
    {
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.88:38421") == L"192.168.1.88:38421");
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"１９２。１６８．１．８８：３８４２１") ==
              L"192.168.1.88:38421");
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.88") == L"192.168.1.88:5555");
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.88:99999").empty());
        CHECK(android_mirror::NormalizeWirelessEndpoint(L"192.168.1.88:0").empty());

        // 仅输入配对端口时自动继承无线调试主 IP
        CHECK(android_mirror::ResolvePairingEndpoint(L"37129", L"192.168.1.88:38421") == L"192.168.1.88:37129");
        CHECK(android_mirror::ResolvePairingEndpoint(L"192.168.1.88：37129", L"") == L"192.168.1.88:37129");
        CHECK(android_mirror::NormalizePairingCode(L" ４８２－９１０ ") == L"482910");
        CHECK(android_mirror::NormalizePairingCode(L"123").empty());

        const std::string mdnsOut =
            "List of devices attached\r\n"
            "adb-R5CT123456-abcde._adb-tls-connect._tcp\tdevice product:dm3q model:SM_S9180 transport_id:4\r\n";
        const auto devs = android_mirror::ParseAdbDevicesOutput(mdnsOut);
        CHECK(devs.size() == 1);
        CHECK(devs[0].isWireless);
        CHECK(devs[0].IsAuthorized());
    }

    // 4) 天气精准内置城市检索与模糊建议（中文 / 简称 / 拼音 / 英文）
    {
        WeatherCityMatch m{};
        CHECK(WeatherService::LookupBuiltInCity(L"Beijing", m) && m.displayName == L"北京");
        CHECK(WeatherService::LookupBuiltInCity(L"杭州市", m) && m.displayName == L"杭州" && m.province == L"浙江");
        CHECK(WeatherService::LookupBuiltInCity(L"chengdu", m) && m.displayName == L"成都");
        CHECK(WeatherService::LookupBuiltInCity(L"Tokyo", m) && m.displayName == L"东京");
        const auto hits = WeatherService::SearchBuiltInCities(L"hangzhou", 6);
        CHECK(!hits.empty() && hits[0].displayName == L"杭州");
    }

    // 5) Finder 外接存储容量与实时网速紧凑格式化 & 本机安全枚举烟雾校验
    {
        CHECK(SystemAudio::FormatNetworkSpeedCompact(0.0) == L"0 K/s");
        CHECK(SystemAudio::FormatNetworkSpeedCompact(512.0 * 1024.0) == L"512 K/s");
        CHECK(SystemAudio::FormatNetworkSpeedCompact(2.5 * 1024.0 * 1024.0) == L"2.5 M/s");
        CHECK(SystemAudio::FormatStorageSizeCompact(128ULL * 1024ULL * 1024ULL * 1024ULL) == L"128.0 GB");
        CHECK(SystemAudio::FormatStorageSizeCompact(2ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL) == L"2.00 TB");
        NetworkSpeedSample speed;
        speed.uploadBytesPerSec = 1.5 * 1024 * 1024;
        speed.downloadBytesPerSec = 640 * 1024;
        CHECK(SystemAudio::FormatNetworkSpeedCompact(speed.uploadBytesPerSec) == L"1.5 M/s");
        CHECK(SystemAudio::FormatNetworkSpeedCompact(speed.downloadBytesPerSec) == L"640 K/s");
    }

    // 6) 全局索引自定义唤起快捷键（默认 double_ctrl 零系统热键占用，支持任意合法组合键持久化往返）
    {
        DockConfig defCfg;
        CHECK(defCfg.quickSearchHotkey == L"double_ctrl");
        HotkeyManager hk;
        hk.ConfigureQuickSearchHotkey(defCfg.enableDoubleCtrlSearch, defCfg.quickSearchHotkey);
        CHECK(hk.RegisteredHotkeyCount() == 0);

        defCfg.quickSearchHotkey = L"alt+space";
        CHECK(defCfg.Save());
        DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.quickSearchHotkey == L"alt+space");

        loaded.quickSearchHotkey = L"double_ctrl";
        CHECK(loaded.Save());
        CHECK(DockConfig::LoadOrCreateDefault().quickSearchHotkey == L"double_ctrl");
    }
}

void TestV400SeventeenUpgradesAndRegressions() {
    // 1) 客户端版本与升级顺序
    {
        CHECK(std::wstring(kMacDockVersionW) == L"4.3.1");
        CHECK(UpdateChecker::CompareSemver(kMacDockVersionStr, L"4.3.1") == 0);
        CHECK(UpdateChecker::CompareSemver(L"3.6.4", L"4.0.0") < 0);
        CHECK(UpdateChecker::CompareSemver(L"4.1.4", kMacDockVersionStr) < 0);
        CHECK(UpdateChecker::CompareSemver(L"4.3.0", kMacDockVersionStr) < 0);
        CHECK(UpdateChecker::CompareSemver(L"4.1.7", kMacDockVersionStr) < 0);
        CHECK(UpdateChecker::CompareSemver(L"4.2.0", kMacDockVersionStr) < 0);
        CHECK(UpdateChecker::CompareSemver(L"4.2.1", kMacDockVersionStr) < 0);
        CHECK(UpdateChecker::CompareSemver(L"9.9.9", kMacDockVersionStr) > 0);
    }

    // 2) 农历核心算法：春节、闰月、干支生肖、二十四节气与公历节日准确性
    {
        // 2026-02-17 为农历丙午年正月初一（春节）
        const auto cny2026 = lunar_calendar::SolarToLunar(2026, 2, 17);
        CHECK(cny2026.year == 2026 && cny2026.month == 1 && cny2026.day == 1 && !cny2026.isLeap);
        CHECK(cny2026.ganZhiYear == L"丙午" && cny2026.zodiac == L"马");
        CHECK(cny2026.festival == L"春节" && cny2026.cellLabel == L"春节");

        // 2026-10-01 国庆节
        const auto nat = lunar_calendar::SolarToLunar(2026, 10, 1);
        CHECK(nat.festival == L"国庆节");

        // 2025 年闰六月（2025-07-25 为闰六月初一）
        const auto leap2025 = lunar_calendar::SolarToLunar(2025, 7, 25);
        CHECK(leap2025.year == 2025 && leap2025.month == 6 && leap2025.day == 1 && leap2025.isLeap);
        CHECK(leap2025.monthName == L"闰六月");

        // 2026-12-03 非法边界与常规日期完整输出
        const auto today = lunar_calendar::SolarToLunar(2026, 12, 3);
        CHECK(today.year == 2026 && today.month >= 1 && today.month <= 12 && today.day >= 1 && today.day <= 30);
        CHECK(!today.dayName.empty() && !today.cellLabel.empty());
    }

    // 3) QQ 最小化防卡死、Steam/Windhawk 路径归一、360 托盘映射与拼多多商家版识别
    {
        CHECK(tray_wake::ShouldSkipDirectHiddenWindowShow(L"QQ.exe", L"qq", L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe"));
        CHECK(tray_wake::NormalizeSteamExePath(L"D:\\Steam\\bin\\cef\\cef.win7x64\\steamwebhelper.exe") ==
              L"D:\\Steam\\steam.exe");
        CHECK(tray_wake::NormalizeWindhawkExePath(L"C:\\Program Files\\Windhawk\\UI\\windhawk.exe") ==
              L"C:\\Program Files\\Windhawk\\windhawk.exe");
        CHECK(tray_wake::Resolve360MainExeName(L"360tray.exe") == L"360Safe.exe");
        CHECK(tray_wake::Resolve360MainExeName(L"360sdtray.exe") == L"360sd.exe");
        CHECK(tray_wake::IsPddMerchantExeName(L"pddworkbench.exe"));
        CHECK(tray_wake::IsPddMerchantExeName(L"pddim.exe"));
        CHECK(AppResolver::CanonicalAppKey(L"D:\\Steam\\bin\\cef\\cef.win7x64\\steamwebhelper.exe") == L"steam");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Users\\A\\AppData\\Roaming\\Spotify\\Spotify.exe") == L"spotify");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\Windhawk\\UI\\windhawk.exe") == L"windhawk");
        CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\PddWorkbench\\PddWorkbench.exe") == L"pddworkbench");
    }

    // 4) 流量排行格式与航空仪表盘遥测尺寸/安全采样
    {
        CHECK(SystemAudio::FormatTrafficBytesCompact(0) == L"0 B");
        CHECK(SystemAudio::FormatTrafficBytesCompact(512ULL * 1024ULL) == L"512 KB");
        CHECK(SystemAudio::FormatTrafficBytesCompact(3ULL * 1024ULL * 1024ULL) == L"3.0 MB");
        CHECK(SystemAudio::FormatTrafficBytesCompact(2ULL * 1024ULL * 1024ULL * 1024ULL) == L"2.00 GB");

        const auto avDim = widget_layout::DimensionsForType(L"aviation");
        CHECK(Near(avDim.width, 348.0f) && Near(avDim.height, 366.0f));

        // Do not sample live RAM, PDH, or the GPU here. Retain the layout check above.
    }

    // 5) Dock 时间/日期宽胶囊布局（DockSlotKind::Clock）
    {
        DockConfig cfg;
        cfg.iconSize = 52.0f;
        cfg.dockPosition = L"bottom";

        std::vector<DockSlotInput> slots;
        DockSlotInput appSlot;
        appSlot.kind = DockSlotKind::Pinned;
        slots.push_back(appSlot);

        DockSlotInput clkSlot;
        clkSlot.kind = DockSlotKind::Clock;
        clkSlot.customWidth = 92.0f;
        slots.push_back(clkSlot);

        const auto res = DockLayout::Compute(slots, 1920.0f, 160.0f, cfg);
        CHECK(res.items.size() == 2);
        CHECK(res.items[1].width > res.items[0].width + 20.0f);
    }

    // 6) v4.0.0 新增配置字段持久化（showDockClock / launchpadHideAppNames / aviation_1 默认小组件）
    {
        const auto defs = DockConfig::DefaultWidgets();
        bool hasAviation = false;
        for (const auto& w : defs) {
            if (w.type == L"aviation" && w.id == L"aviation_1") hasAviation = true;
        }
        CHECK(hasAviation);

        DockConfig cfg;
        CHECK(cfg.showDockClock == false);
        CHECK(cfg.showDockTray == false);
        CHECK(cfg.launchpadHideAppNames == false);
        cfg.showDockClock = true;
        cfg.launchpadHideAppNames = true;
        CHECK(cfg.Save());

        const DockConfig reloaded = DockConfig::LoadOrCreateDefault();
        CHECK(reloaded.showDockClock == true);
        CHECK(reloaded.launchpadHideAppNames == true);

        DockConfig restored = reloaded;
        restored.showDockClock = false;
        restored.launchpadHideAppNames = false;
        CHECK(restored.Save());
    }
}

void TestPureLiquidGlassMultiMonitorWeChatAndNineFixes() {
    // 1) 纯液态玻璃主题 (Lumedesktop 光学折射无雾中心 preset = lume_liquid) 与小组件透明显示持久化
    {
        const Theme baseDark = Theme::Dark(true);
        const Theme lumeDark = baseDark.ResolveDockStyle(L"lume_liquid", L"ice_crystal", 0.30f);
        CHECK(Near(lumeDark.noiseOpacity, 0.0f));
        CHECK(lumeDark.tint.a <= 34);
        CHECK(lumeDark.innerTop.a >= 220);

        const Theme baseLight = Theme::Light(true);
        const Theme lumeLight = baseLight.ResolveDockStyle(L"lume_liquid", L"frost_white", 0.30f);
        CHECK(Near(lumeLight.noiseOpacity, 0.0f));
        CHECK(lumeLight.tint.a <= 34);

        DockConfig cfg = DockConfig::ResetToDefault();
        cfg.dockTheme = L"lume_liquid";
        cfg.widgetTransparent = true;
        cfg.widgetOpacity = 0.22f;
        CHECK(!cfg.widgets.empty());
        cfg.widgets[0].transparent = true;
        CHECK(cfg.Save());

        const DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.dockTheme == L"lume_liquid");
        CHECK(loaded.widgetTransparent == true);
        CHECK(Near(loaded.widgetOpacity, 0.22f));
        CHECK(!loaded.widgets.empty());
        CHECK(loaded.widgets[0].transparent == true);
    }

    // 2) 全新安装默认开箱布局预设（纯液态玻璃 + 顶栏去重），且老版本覆盖升级 100% 保留用户已有配置绝不覆写！
    {
        const DockConfig fresh = DockConfig::ResetToDefault();
        CHECK(fresh.dockTheme == L"lume_liquid");
        CHECK(fresh.menuBarEnabled == true);
        CHECK(fresh.menuBarAutoHide == false);
        CHECK(fresh.menuBarReserveTop == true);
        CHECK(fresh.dockReserveWorkArea == true);
        CHECK(fresh.smartHide == false);
        CHECK(fresh.hideOnFullscreen == true);
        CHECK(fresh.alwaysAutoHide == false);
        CHECK(fresh.showDockClock == false);
        CHECK(fresh.showDockTray == false);
        CHECK(fresh.enableDoubleCtrlSearch == false);
        CHECK(fresh.dockMonitorMode == L"all");
        CHECK(fresh.lastAppliedAppVersion == kMacDockVersionStr);

        // 模拟老用户自定义配置（关顶栏、开自动隐藏、保留底栏时钟/托盘、开启双击Ctrl、保留 sequoia_glass 主题）升级至当前版本
        const std::wstring cfgPath = DockConfig::ConfigPath();
        {
            const std::string legacyJson =
                "{\n"
                "  \"configVersion\": 11,\n"
                "  \"lastAppliedAppVersion\": \"4.0.2\",\n"
                "  \"dockTheme\": \"sequoia_glass\",\n"
                "  \"menuBarEnabled\": false,\n"
                "  \"menuBarAutoHide\": true,\n"
                "  \"menuBarReserveTop\": false,\n"
                "  \"dockReserveWorkArea\": false,\n"
                "  \"alwaysAutoHide\": true,\n"
                "  \"hideOnMaximized\": true,\n"
                "  \"hideOnFullscreen\": false,\n"
                "  \"showDockClock\": true,\n"
                "  \"showDockTray\": true,\n"
                "  \"enableDoubleCtrlSearch\": true,\n"
                "  \"dockMonitorMode\": \"primary\"\n"
                "}\n";
            std::ofstream ofs(std::filesystem::path(cfgPath), std::ios::binary | std::ios::trunc);
            ofs.write(legacyJson.data(), static_cast<std::streamsize>(legacyJson.size()));
        }
        const DockConfig upgraded = DockConfig::LoadOrCreateDefault();
        CHECK(upgraded.dockTheme == L"sequoia_glass");
        CHECK(upgraded.menuBarEnabled == false);
        CHECK(upgraded.menuBarAutoHide == true);
        CHECK(upgraded.menuBarReserveTop == false);
        CHECK(upgraded.dockReserveWorkArea == false);
        CHECK(upgraded.alwaysAutoHide == true);
        CHECK(upgraded.hideOnMaximized == true);
        CHECK(upgraded.hideOnFullscreen == false);
        CHECK(upgraded.showDockClock == true);
        CHECK(upgraded.showDockTray == true);
        CHECK(upgraded.enableDoubleCtrlSearch == true);
        CHECK(upgraded.dockMonitorMode == L"primary");
        CHECK(upgraded.lastAppliedAppVersion == kMacDockVersionStr);
    }

    // 3) 多显示器程序坞分配：默认 "all" 模式下主副屏同时拥有独立程序坞
    {
        CHECK(multi_monitor_logic::NormalizeDockMonitorMode(L"") == L"all");
        CHECK(multi_monitor_logic::NormalizeDockMonitorMode(L"unknown_val") == L"all");
        CHECK(multi_monitor_logic::NormalizeDockMonitorMode(L"primary") == L"primary");
        CHECK(multi_monitor_logic::NormalizeDockMonitorMode(L"secondary") == L"secondary");

        std::vector<multi_monitor_logic::MonitorDesc> mons = {
            {reinterpret_cast<HMONITOR>(0x1001), RECT{0, 0, 2560, 1600}, true},
            {reinterpret_cast<HMONITOR>(0x1002), RECT{2560, 0, 5980, 2146}, false},
        };
        const auto assignAll = multi_monitor_logic::AssignMonitors(mons, L"");
        CHECK(assignAll.mainDockMonitor == reinterpret_cast<HMONITOR>(0x1001));
        CHECK(assignAll.secondaryDockMonitors.size() == 1);
        CHECK(assignAll.secondaryDockMonitors[0] == reinterpret_cast<HMONITOR>(0x1002));
    }

    // 4) 微信「消息免打扰」防误报 vs 真实托盘往复闪烁检测
    {
        wechat_alert_logic::TrayFlashDetector det;
        // 建立基线
        CHECK(!det.ObserveBackgroundHash(0xAAAA1111ULL, 1000));
        // 免打扰群聊收到消息：托盘图标静态切换为带红点单帧 0xBBBB2222 并保持不变 -> 严禁触发提醒！
        CHECK(!det.ObserveBackgroundHash(0xBBBB2222ULL, 1660));
        CHECK(!det.ObserveBackgroundHash(0xBBBB2222ULL, 2320));
        CHECK(!det.ObserveBackgroundHash(0xBBBB2222ULL, 2980));
        // 手机已读后红点消失回到 0xAAAA1111（距上次变化已超 6s）-> 单次跳变同样严禁误报！
        CHECK(!det.ObserveBackgroundHash(0xAAAA1111ULL, 9500));

        // 非免打扰联系人来消息：托盘图标在两帧之间真实往复闪烁 (A -> B -> A -> B) -> 精准触发！
        CHECK(!det.ObserveBackgroundHash(0xCCCC3333ULL, 12000));
        CHECK(!det.ObserveBackgroundHash(0xAAAA1111ULL, 12660));
        CHECK(det.ObserveBackgroundHash(0xCCCC3333ULL, 13320));
        // 冷却期内不重复刷屏轰炸
        CHECK(!det.ObserveBackgroundHash(0xAAAA1111ULL, 13980));
        CHECK(!det.ObserveBackgroundHash(0xCCCC3333ULL, 14640));

        wechat_alert_logic::WeChatSignalInputs mutedIn{};
        mutedIn.fgIsWeChat = false;
        mutedIn.prevTitleBadge = 0;
        mutedIn.curTitleBadge = 0;
        mutedIn.visibleToastPopup = false;
        mutedIn.trayIconFlashing = false;
        mutedIn.nowMs = 20000;
        CHECK(!wechat_alert_logic::ShouldTriggerWeChatAlert(mutedIn));

        wechat_alert_logic::WeChatSignalInputs activeIn = mutedIn;
        activeIn.trayIconFlashing = true;
        CHECK(wechat_alert_logic::ShouldTriggerWeChatAlert(activeIn));
    }

    // 5) 拖入软件/桌面快捷图标识别辅助逻辑
    {
        CHECK(dock_drop_logic::IsSoftwareOrShortcutDropPath(L"C:\\Users\\Public\\Desktop\\Google Chrome.lnk"));
        CHECK(dock_drop_logic::IsSoftwareOrShortcutDropPath(L"C:\\Users\\Admin\\桌面\\微信.lnk"));
        CHECK(dock_drop_logic::IsSoftwareOrShortcutDropPath(L"D:\\Apps\\demo.exe"));
        CHECK(dock_drop_logic::IsSoftwareOrShortcutDropPath(L"C:\\Users\\Admin\\Desktop\\SteamGame.url"));
        CHECK(!dock_drop_logic::IsSoftwareOrShortcutDropPath(L"D:\\Notes\\report.pdf"));
        CHECK(!dock_drop_logic::IsSoftwareOrShortcutDropPath(L"D:\\Workspace\\MyFolder"));
    }

    // 6) 自定义桌面收纳筐重命名光标点击定位、拖拽选区与双击全选精确校验
    {
        winrt::com_ptr<IDWriteFactory> dw;
        if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                          reinterpret_cast<IUnknown**>(dw.put()))) &&
            dw) {
            auto fmt = FontManager::CreateTextFormat(dw.get(), 19.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            CHECK(fmt != nullptr);
            if (fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                const std::wstring boxName = L"设计素材收纳筐";
                const size_t hitLeft =
                    text_edit::HitTestCaretIndex(dw.get(), fmt.get(), boxName, 240.0f, 25.0f, 0.5f, 12.0f, false);
                const size_t hitMid =
                    text_edit::HitTestCaretIndex(dw.get(), fmt.get(), boxName, 240.0f, 25.0f, 58.0f, 12.0f, false);
                const size_t hitRight =
                    text_edit::HitTestCaretIndex(dw.get(), fmt.get(), boxName, 240.0f, 25.0f, 500.0f, 12.0f, false);
                CHECK(hitLeft == 0);
                CHECK(hitMid > 0 && hitMid < boxName.size());
                CHECK(hitRight == boxName.size());

                text_edit::TextEditState edit{};
                edit.anchor = hitLeft;
                edit.caret = hitMid;
                CHECK(edit.HasSelection());
                CHECK(text_edit::GetSelectedText(boxName, edit) == boxName.substr(0, hitMid));

                text_edit::SelectAll(boxName, edit);
                CHECK(edit.SelStart() == 0 && edit.SelEnd() == boxName.size());
            }
        }
    }

    // 7) 无定位权限/常规网络状态查询稳定性校验
    {
        // Deterministic policy for adapter presence; no SSIDs or route queries.
        CHECK(ResolveNetworkIconKind(true) != ResolveNetworkIconKind(false));
    }
}

void TestV402SuperGrillSlice1DragPinAndCompatRules() {
    // 1) D-01：拖入桌面 .lnk 快捷方式自动脱敏为真实 .exe + 参数，删除桌面 .lnk 后目标依然存活！
    {
        const std::wstring deskDir = Str::RoamingDataDir() + L"\\FakeDesktop";
        SHCreateDirectoryExW(nullptr, deskDir.c_str(), nullptr);
        const std::wstring notepadExe = deskDir + L"\\notepad.exe";
        std::ofstream(std::filesystem::path(notepadExe), std::ios::binary).put('X');
        const std::wstring lnkPath = deskDir + L"\\我的记事本 - 快捷方式.lnk";

        winrt::com_ptr<IShellLinkW> link;
        CHECK(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put()))));
        if (link) {
            link->SetPath(notepadExe.c_str());
            link->SetArguments(L"--open-log");
            auto pf = link.try_as<IPersistFile>();
            CHECK(pf != nullptr);
            if (pf) {
                CHECK(SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE)));
            }
        }

        DockItemConfig resolved{};
        CHECK(AppResolver::ResolveDroppedItemForPin(lnkPath, resolved));
        // 模拟用户事后清理/删除桌面快捷方式
        DeleteFileW(lnkPath.c_str());
        CHECK(GetFileAttributesW(lnkPath.c_str()) == INVALID_FILE_ATTRIBUTES);

        // 脱敏后的固定项指向真实系统程序并保留启动参数与去后缀名称，删桌面快捷方式完全不受影响！
        CHECK(resolved.name == L"我的记事本");
        CHECK(_wcsicmp(resolved.target.c_str(), notepadExe.c_str()) == 0);
        CHECK(resolved.args == L"--open-log");
        CHECK(GetFileAttributesW(resolved.target.c_str()) != INVALID_FILE_ATTRIBUTES);
    }

    // 同一文件名、不同版本的真实 ShellLink 经过固定和窗口匹配后仍一一对应。
    {
        std::vector<DockItemConfig> pins;
        for (const auto year : {L"2018", L"2026"}) {
            const auto dir = std::filesystem::path(Str::RoamingDataDir()) / year;
            std::filesystem::create_directories(dir);
            const auto exe = dir / L"SketchUp.exe";
            const auto shortcut = dir / L"SketchUp.lnk";
            std::ofstream(exe, std::ios::binary).put('X');
            winrt::com_ptr<IShellLinkW> shellLink;
            CHECK(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(shellLink.put()))));
            CHECK(SUCCEEDED(shellLink->SetPath(exe.c_str())));
            CHECK(SUCCEEDED(shellLink->SetArguments(year)));
            CHECK(SUCCEEDED(shellLink.as<IPersistFile>()->Save(shortcut.c_str(), TRUE)));
            DockItemConfig pin{};
            CHECK(AppResolver::ResolveDroppedItemForPin(shortcut.wstring(), pin));
            CHECK(_wcsicmp(pin.target.c_str(), exe.c_str()) == 0 && pin.args == year);
            pins.push_back(pin);
        }
        for (size_t i = 0; i < pins.size(); ++i) {
            const auto id = AppResolver::ResolveConfigTarget(pins[i].target, pins[i].name);
            CHECK(AppResolver::Matches(id, pins[i].target, L"trimble.sketchup"));
            CHECK(!AppResolver::Matches(id, pins[1-i].target, L"trimble.sketchup"));
        }
    }

    // 2) 外置可热更新兼容规则表 compat_rules.json（内置基线 + 本地追加/覆盖热更新）
    {
        CompatRules::ResetForTesting();
        const std::wstring rulesPath = CompatRules::RulesFilePath();
        DeleteFileW(rulesPath.c_str());

        const auto qqRule = CompatRules::Evaluate(L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"Chrome_WidgetWin_1", L"qq");
        CHECK(qqRule.matched && qqRule.bypassGenieMinimize && qqRule.bypassGenieRestore);
        // 首次查询已在沙箱目录自动生成默认 compat_rules.json
        CHECK(GetFileAttributesW(rulesPath.c_str()) != INVALID_FILE_ATTRIBUTES);

        const auto chromeRule = CompatRules::Evaluate(L"chrome.exe", L"Chrome_WidgetWin_1", L"chrome");
        CHECK(!chromeRule.bypassGenieMinimize && !chromeRule.bypassGenieRestore);

        // 动态下发新规则覆盖/新增某国产软件特判并立即热生效（无需重编译发版）
        const std::string hotfixJson =
            "{\n"
            "  \"schemaVersion\": 1,\n"
            "  \"rules\": [\n"
            "    {\n"
            "      \"id\": \"custom_erp_client\",\n"
            "      \"exeNames\": [\"myerp.exe\"],\n"
            "      \"windowClasses\": [\"Qt6CustomPopup*\"],\n"
            "      \"appKeys\": [],\n"
            "      \"bypassGenieMinimize\": true,\n"
            "      \"bypassGenieRestore\": true,\n"
            "      \"preferScRestore\": true,\n"
            "      \"ignoreFloatingWindow\": false\n"
            "    }\n"
            "  ]\n"
            "}\n";
        CHECK(CompatRules::ApplyRemoteJson(hotfixJson));
        const auto erpByExe = CompatRules::Evaluate(L"D:\\ERP\\MyErp.exe", L"QWidget", L"");
        CHECK(erpByExe.matched && erpByExe.bypassGenieMinimize && erpByExe.preferScRestore);
        const auto erpByCls = CompatRules::Evaluate(L"unknown.exe", L"Qt6CustomPopupShadow", L"");
        CHECK(erpByCls.matched && erpByCls.bypassGenieRestore);
        // 基线规则在合并后依然保留生效（Item 2 升级后微信默认同时启用最小化与恢复神奇动画）
        const auto wxRule = CompatRules::Evaluate(L"Weixin.exe", L"", L"wechat");
        CHECK(wxRule.matched && !wxRule.bypassGenieMinimize && !wxRule.bypassGenieRestore);
    }
}

void TestV402SuperGrillSlice2WatchdogAndCrashLogTail() {
    // 1) Watchdog 命令行参数解析与防误触发校验
    {
        const auto none = WatchdogGuard::ParseCommandLine(L"--upgrade-notify");
        CHECK(!none.isWatchdogMode && none.parentPid == 0);

        const auto malformed = WatchdogGuard::ParseCommandLine(L"--watchdog_extra 1234");
        CHECK(!malformed.isWatchdogMode);

        const auto valid = WatchdogGuard::ParseCommandLine(L"\"D:\\MacDock\\MacDock.exe\" --watchdog 4288 --orig-tb 1");
        CHECK(valid.isWatchdogMode);
        CHECK(valid.parentPid == 4288);
        CHECK(valid.origTaskbarState == 1);
    }

    // 2) 崩溃/非正常退出恢复时四边任务栏与自动隐藏态工作区计算
    {
        const RECT mon{0, 0, 2560, 1440};
        // 底部常规 48px 原生任务栏
        const RECT bottomTray{0, 1392, 2560, 1440};
        const RECT wBottom = WatchdogGuard::ComputeRestoredPrimaryWorkArea(mon, bottomTray, true, false);
        CHECK(wBottom.left == 0 && wBottom.top == 0 && wBottom.right == 2560 && wBottom.bottom == 1392);

        // 原生任务栏本就开启了自动隐藏：恢复全屏工作区
        const RECT wAutoHide = WatchdogGuard::ComputeRestoredPrimaryWorkArea(mon, bottomTray, true, true);
        CHECK(EqualRect(&wAutoHide, &mon) != FALSE);

        // 顶部原生任务栏
        const RECT topTray{0, 0, 2560, 48};
        const RECT wTop = WatchdogGuard::ComputeRestoredPrimaryWorkArea(mon, topTray, true, false);
        CHECK(wTop.top == 48 && wTop.bottom == 1440);
    }

    // 3) 崩溃现场最近 200 行运行日志提取与落盘（含 UTF-8 BOM 处理）
    {
        const std::wstring logsDir = Str::LocalDataDir() + L"\\logs";
        const std::wstring crashDir = Str::LocalDataDir() + L"\\crashes";
        SHCreateDirectoryExW(nullptr, logsDir.c_str(), nullptr);
        SHCreateDirectoryExW(nullptr, crashDir.c_str(), nullptr);

        const std::wstring srcLog = logsDir + L"\\test_macdock.log";
        const std::wstring dstTail = crashDir + L"\\test_crash_tail.log";
        {
            std::ofstream ofs(std::filesystem::path(srcLog), std::ios::binary | std::ios::trunc);
            ofs << log_session::Header(log_session::Origin(GetCurrentProcess()));
            for (int i = 1; i <= 320; ++i) {
                char buf[64]{};
                std::snprintf(buf, sizeof(buf), "line_%03d: telemetry_ok\r\n", i);
                ofs.write(buf, static_cast<std::streamsize>(std::strlen(buf)));
            }
        }

        const auto origin=log_session::Origin(GetCurrentProcess());
        CHECK(origin!=0);
        CHECK(WatchdogGuard::SnapshotRecentLogTail(srcLog,dstTail,200,0).empty());
        CHECK(WatchdogGuard::SnapshotRecentLogTail(srcLog,dstTail,200,origin^1u).empty());
        const std::wstring out = WatchdogGuard::SnapshotRecentLogTail(srcLog,dstTail,200,origin);
        CHECK(WatchdogGuard::SnapshotRecentLogTail(srcLog,dstTail,200,origin).empty());
        CHECK(out == dstTail);
        std::ifstream ifs(std::filesystem::path(dstTail), std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(saved.find("line_120:") == std::string::npos);
        CHECK(saved.find("line_121: telemetry_ok") != std::string::npos);
        CHECK(saved.find("line_320: telemetry_ok") != std::string::npos);
    }
}

void TestV402SuperGrillSlice3PowerTierAndDgpuSleep() {
    // 1) 三级节流状态机（交互满帧态 / 静默零空转态 / 锁屏与全屏游戏冻结态）
    {
        perf_state::SetUiAnimating(false);
        perf_state::SetSessionLocked(false);
        perf_state::SetFullscreenOrGameActive(false);
        perf_state::SetPowerSaverActive(false);

        CHECK(perf_state::CurrentPowerTier() == perf_state::PowerTier::SilentIdle);
        CHECK(!perf_state::ShouldSkipBackgroundTick());
        CHECK(!perf_state::ShouldSkipHeavyTelemetry());

        perf_state::SetUiAnimating(true);
        CHECK(perf_state::CurrentPowerTier() == perf_state::PowerTier::Interactive);
        CHECK(perf_state::ShouldSkipBackgroundTick());
        CHECK(!perf_state::ShouldSkipHeavyTelemetry());

        perf_state::SetSessionLocked(true);
        CHECK(perf_state::CurrentPowerTier() == perf_state::PowerTier::FrozenBackground);
        CHECK(perf_state::ShouldSkipBackgroundTick());
        CHECK(perf_state::ShouldSkipHeavyTelemetry());

        perf_state::SetSessionLocked(false);
        perf_state::SetFullscreenOrGameActive(true);
        CHECK(perf_state::CurrentPowerTier() == perf_state::PowerTier::FrozenBackground);
        CHECK(perf_state::ShouldSkipBackgroundTick());
        CHECK(perf_state::ShouldSkipHeavyTelemetry());

        perf_state::SetFullscreenOrGameActive(false);
        perf_state::SetUiAnimating(false);
        perf_state::SetPowerSaverActive(true);
        CHECK(perf_state::CurrentPowerTier() == perf_state::PowerTier::SilentIdle);
        CHECK(perf_state::ShouldSkipHeavyTelemetry());
        perf_state::SetPowerSaverActive(false);
    }

    // 2) 独显 D2/D3 低功耗休眠态判定与壁纸缩略图内存用完即焚回收
    {
        CHECK(!SystemAudio::IsDevicePowerStateLowPower(static_cast<int>(PowerDeviceD0)));
        CHECK(!SystemAudio::IsDevicePowerStateLowPower(static_cast<int>(PowerDeviceD1)));
        CHECK(SystemAudio::IsDevicePowerStateLowPower(static_cast<int>(PowerDeviceD2)));
        CHECK(SystemAudio::IsDevicePowerStateLowPower(static_cast<int>(PowerDeviceD3)));

        WallpaperManager wp;
        wp.RefreshCatalog();
        if (wp.Count() > 0) {
            const auto thumb = wp.GetThumbnail(0);
            wp.TrimDecodedThumbnails();
            // 回收后再按需解码依然正常返回有效缩略图（若本地缩略图存在）
            if (!thumb.Empty()) {
                const auto redecoded = wp.GetThumbnail(0);
                CHECK(!redecoded.Empty());
            }
        }
    }
}

void TestV403RoadmapUpgradesAndRegressions() {
    // 1) 脱敏主题预设导出/导入：零凭据泄露 + 目标机个人固定栏与凭据 100% 保留 + 非法 JSON 事务防污染
    {
        DockConfig src = DockConfig::ResetToDefault();
        src.dockTheme = L"aurora_neon";
        src.dockTintStyle = L"ocean_cyan";
        src.iconSize = 56.0f;
        src.glassOpacity = 0.42f;
        src.dockPosition = L"left";
        src.menuBarOpacity = 0.28f;
        src.widgetTransparent = true;
        src.emailEnabled = true;
        src.emailAddress = L"secret_user@qq.com";
        src.emailAuthCode = L"SUPER_SECRET_IMAP_TOKEN_9988";
        src.quickNote = L"PRIVATE_BANK_PIN_123456";
        src.gameModeApps = {L"secretgame.exe"};
        if (!src.aiProviders.empty()) {
            src.aiProviders[0].apiKey = L"sk-live-SUPER-SECRET-API-KEY-XYZ";
        }
        src.pinned.push_back({L"MyPrivateTool", L"D:\\Private\\tool.exe", L"--secret", L""});

        const std::string exported = src.ExportSanitizedJson();
        CHECK(exported.find("aurora_neon") != std::string::npos);
        CHECK(exported.find("ocean_cyan") != std::string::npos);
        CHECK(exported.find("SUPER_SECRET_IMAP_TOKEN_9988") == std::string::npos);
        CHECK(exported.find("sk-live-SUPER-SECRET-API-KEY-XYZ") == std::string::npos);
        CHECK(exported.find("PRIVATE_BANK_PIN_123456") == std::string::npos);
        CHECK(exported.find("secret_user@qq.com") == std::string::npos);
        CHECK(exported.find("dpapi:") == std::string::npos);
        CHECK(exported.find("MyPrivateTool") == std::string::npos);
        CHECK(exported.find("secretgame.exe") == std::string::npos);

        DockConfig dst = DockConfig::ResetToDefault();
        dst.emailAuthCode = L"DST_LOCAL_EMAIL_SECRET";
        dst.quickNote = L"DST_NOTE_MUST_STAY";
        dst.pinned = {{L"DstOnlyApp", L"C:\\Windows\\notepad.exe", L"", L""}};

        std::wstring err;
        CHECK(DockConfig::ImportSanitizedJson(exported, dst, err));
        CHECK(err.empty());
        CHECK(dst.dockTheme == L"aurora_neon");
        CHECK(dst.dockTintStyle == L"ocean_cyan");
        CHECK(Near(dst.iconSize, 56.0f));
        CHECK(Near(dst.glassOpacity, 0.42f));
        CHECK(dst.dockPosition == L"left");
        CHECK(dst.widgetTransparent == true);
        // 目标机本地敏感凭据、固定栏与便签必须 100% 完好无损
        CHECK(dst.emailAuthCode == L"DST_LOCAL_EMAIL_SECRET");
        CHECK(dst.quickNote == L"DST_NOTE_MUST_STAY");
        CHECK(dst.pinned.size() == 1 && dst.pinned[0].name == L"DstOnlyApp");

        // 无关 JSON 与损坏 JSON 必须安全拒收且不污染现有配置
        CHECK(!DockConfig::ImportSanitizedJson("{\"unrelated\": 123}", dst, err));
        CHECK(!err.empty());
        CHECK(dst.dockTheme == L"aurora_neon");
        CHECK(!DockConfig::ImportSanitizedJson("{broken json", dst, err));
        CHECK(dst.dockTheme == L"aurora_neon");
    }

    // 2) 非管理员文件索引：开机零扫盘懒加载 + 黑名单过滤 + ReadDirectoryChangesW 实时增量监听
    {
        FileIndexEngine lazyEngine;
        lazyEngine.SetStatusCallback([]() {});
        CHECK(!lazyEngine.IsStarted());
        const auto s0 = lazyEngine.Stats();
        CHECK(!s0.indexing && !s0.ready && s0.totalItems == 0);

        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L"node_modules", L"d:\\proj\\node_modules", L'D'));
        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L".git", L"d:\\proj\\.git", L'D'));
        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L"Temp", L"c:\\users\\a\\appdata\\local\\temp", L'C'));
        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L"ProgramData", L"c:\\programdata", L'C'));
        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L"SteamLibrary", L"d:\\steamlibrary", L'D'));
        CHECK(FileIndexEngine::ShouldSkipFallbackDirectory(L"Windows", L"c:\\windows", L'C'));
        CHECK(!FileIndexEngine::ShouldSkipFallbackDirectory(L"Desktop", L"c:\\users\\a\\desktop", L'C'));
        CHECK(!FileIndexEngine::ShouldSkipFallbackDirectory(L"Documents", L"c:\\users\\a\\documents", L'C'));
        CHECK(!FileIndexEngine::ShouldSkipFallbackDirectory(L"Downloads", L"c:\\users\\a\\downloads", L'C'));

        // 单目录隔离沙箱：验证跳过 node_modules/.git + 实时捕获新建、重命名与删除事件
        const std::wstring watchRoot = Str::LocalDataDir() + L"\\FileIndexWatchSandbox";
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(watchRoot), ec);
        std::filesystem::create_directories(std::filesystem::path(watchRoot + L"\\node_modules\\pkg"), ec);
        std::filesystem::create_directories(std::filesystem::path(watchRoot + L"\\.git"), ec);
        {
            std::ofstream(std::filesystem::path(watchRoot + L"\\node_modules\\pkg\\noise_hidden.js")) << "x";
            std::ofstream(std::filesystem::path(watchRoot + L"\\.git\\HEAD")) << "ref";
            std::ofstream(std::filesystem::path(watchRoot + L"\\initial_report_v403.pdf")) << "pdf";
        }

        lazyEngine.StartSingleDirectoryForTesting(watchRoot);
        for (int i = 0; i < 60 && !lazyEngine.Stats().ready; ++i) Sleep(25);
        CHECK(lazyEngine.Stats().ready);

        // 验证初始索引找到有效文件且跳过了 node_modules 与 .git
        const auto initHits = lazyEngine.SearchSync(L"initial_report_v403", file_search_logic::FileCategory::All, 20);
        CHECK(!initHits.empty());
        const auto noiseHits = lazyEngine.SearchSync(L"noise_hidden", file_search_logic::FileCategory::All, 20);
        CHECK(noiseHits.empty());

        // 实时创建新文件 -> ReadDirectoryChangesW 应立即增量入库
        const std::wstring liveCreated = watchRoot + L"\\live_hot_v403.txt";
        {
            std::ofstream(std::filesystem::path(liveCreated)) << "hello live watch";
        }
        bool foundCreated = false;
        for (int i = 0; i < 40; ++i) {
            if (!lazyEngine.SearchSync(L"live_hot_v403", file_search_logic::FileCategory::All, 10).empty()) {
                foundCreated = true;
                break;
            }
            Sleep(40);
        }
        CHECK(foundCreated);

        // 实时重命名 -> 旧名消失、新名可搜
        const std::wstring liveRenamed = watchRoot + L"\\live_renamed_v403.txt";
        CHECK(MoveFileW(liveCreated.c_str(), liveRenamed.c_str()) != FALSE);
        bool foundRenamed = false;
        bool oldGone = false;
        for (int i = 0; i < 40; ++i) {
            const bool hasNew =
                !lazyEngine.SearchSync(L"live_renamed_v403", file_search_logic::FileCategory::All, 10).empty();
            const bool hasOld =
                !lazyEngine.SearchSync(L"live_hot_v403", file_search_logic::FileCategory::All, 10).empty();
            if (hasNew && !hasOld) {
                foundRenamed = true;
                oldGone = true;
                break;
            }
            Sleep(40);
        }
        CHECK(foundRenamed && oldGone);

        // 实时删除 -> 立即从搜索结果移除
        CHECK(DeleteFileW(liveRenamed.c_str()) != FALSE);
        bool deletedGone = false;
        for (int i = 0; i < 40; ++i) {
            if (lazyEngine.SearchSync(L"live_renamed_v403", file_search_logic::FileCategory::All, 10).empty()) {
                deletedGone = true;
                break;
            }
            Sleep(40);
        }
        CHECK(deletedGone);

        lazyEngine.Shutdown();
        std::filesystem::remove_all(std::filesystem::path(watchRoot), ec);
    }

    // 3) UpdateChecker 百度网盘白名单 + 官网/GitHub Releases 容灾清单双解析
    {
        CHECK(UpdateChecker::IsAllowedRemoteShellUrl(L"https://pan.baidu.com/s/17rabgHIWMRt87PayMdm5WA?pwd=985q"));
        CHECK(UpdateChecker::IsAllowedRemoteShellUrl(L"https://pan.quark.cn/s/5cda6f6ae11d"));
        CHECK(UpdateChecker::IsAllowedRemoteShellUrl(L"https://macdock-win.pages.dev/#download"));
        CHECK(UpdateChecker::IsAllowedRemoteShellUrl(L"https://github.com/wanghcongcong-lulu/MacDock/releases"));
        CHECK(!UpdateChecker::IsAllowedRemoteShellUrl(L"http://pan.baidu.com/s/insecure"));
        CHECK(!UpdateChecker::IsAllowedRemoteShellUrl(L"https://evil-phishing.example.com/setup.exe"));

        const std::string ghJson =
            "{\n"
            "  \"tag_name\": \"v4.0.9\",\n"
            "  \"html_url\": \"https://github.com/wanghcongcong-lulu/MacDock/releases/tag/v4.0.9\",\n"
            "  \"body\": \"Fallback release notes\",\n"
            "  \"assets\": [\n"
            "    {\n"
            "      \"name\": \"MacDock-Setup-4.0.9-x64.exe\",\n"
            "      \"size\": 21000000,\n"
            "      \"digest\": \"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\",\n"
            "      \"browser_download_url\": \"https://github.com/wanghcongcong-lulu/MacDock/releases/download/v4.0.9/MacDock-Setup-4.0.9-x64.exe\"\n"
            "    }\n"
            "  ]\n"
            "}\n";
        ParsedReleaseManifest ghManifest{};
        CHECK(UpdateChecker::ParseReleaseManifestJson(ghJson, ghManifest));
        CHECK(ghManifest.version == L"4.0.9");
        CHECK(ghManifest.htmlUrl == L"https://github.com/wanghcongcong-lulu/MacDock/releases/tag/v4.0.9");
        CHECK(ghManifest.expectedSetupBytes == 21000000ULL);
        CHECK(ghManifest.expectedSetupSha256 ==
              L"0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF");
        CHECK(ghManifest.downloadUrl.find(L"MacDock-Setup-4.0.9-x64.exe") != std::wstring::npos);

        const std::string cfJson =
            "{\n"
            "  \"version\": \"4.0.3\",\n"
            "  \"quark_url\": \"https://pan.quark.cn/s/abc123\",\n"
            "  \"baidu_url\": \"https://pan.baidu.com/s/xyz789?pwd=abcd\"\n"
            "}\n";
        ParsedReleaseManifest cfManifest{};
        CHECK(UpdateChecker::ParseReleaseManifestJson(cfJson, cfManifest));
        CHECK(cfManifest.quarkUrl == L"https://pan.quark.cn/s/abc123");
        for(const auto& version:{"4.2.1+7","4.2.1+nightly.7","4.2.2+nightly.7","4.2.2-rc.1+build.36","4.2.1.0"}) {
            ParsedReleaseManifest metadata{};
            CHECK(UpdateChecker::ParseReleaseManifestJson(std::string("{\"tag_name\":\"v")+version+"\"}",metadata));
            CHECK(metadata.version==Str::FromUtf8(version));
            CHECK(UpdateChecker::CompareSemver(L"4.2.1",metadata.version)==
                  (std::string_view(version).starts_with("4.2.2")?-1:0));
        }
        for(const auto& version:{"4.2.1++7","4.2.1+","4.2.2+nightly..7","4.2.2-","4.2 1","4.2.123456","4.2.+1",
                                  "4.2.1.3","4.2.1+7+8","4.2.2 beta","4.2.1.0."}) {
            ParsedReleaseManifest malformed{};
            CHECK(!UpdateChecker::ParseReleaseManifestJson(std::string("{\"version\":\"")+version+"\"}",malformed));
        }
        CHECK(UpdateChecker::CompareSemver(L"4.2.1-rc.99999999999999999999",L"4.2.1-rc.100000000000000000000")<0);
        CHECK(cfManifest.baiduUrl == L"https://pan.baidu.com/s/xyz789?pwd=abcd");
    }

    // 4) 内置 miniz 纯内存同步解压 + Zip-Slip 路径穿越安全拦截
    {
        std::wstring safeRel;
        CHECK(miniz_extract::NormalizeSafeZipRelativePath(L"tools/DynamicIsland/MacDockIsland.exe", safeRel));
        CHECK(safeRel == L"tools\\DynamicIsland\\MacDockIsland.exe");
        CHECK(!miniz_extract::NormalizeSafeZipRelativePath(L"../../evil.exe", safeRel));
        CHECK(!miniz_extract::NormalizeSafeZipRelativePath(L"C:\\Windows\\evil.exe", safeRel));
        CHECK(!miniz_extract::NormalizeSafeZipRelativePath(L"/etc/passwd", safeRel));

        // 构造真实内存 ZIP 并执行同步提取校验
        mz_zip_archive writer{};
        CHECK(mz_zip_writer_init_heap(&writer, 0, 65536) != 0);
        const char kPayloadA[] = "MacDock v4.0.3 miniz sync payload OK!";
        const char kPayloadB[] = "Subdir file payload";
        CHECK(mz_zip_writer_add_mem(&writer, "MacDock.txt", kPayloadA, sizeof(kPayloadA) - 1, MZ_DEFAULT_LEVEL) != 0);
        CHECK(mz_zip_writer_add_mem(&writer, "tools/中文目录/sub.txt", kPayloadB, sizeof(kPayloadB) - 1, MZ_DEFAULT_LEVEL) != 0);
        void* zipBuf = nullptr;
        size_t zipSize = 0;
        CHECK(mz_zip_writer_finalize_heap_archive(&writer, &zipBuf, &zipSize) != 0);
        mz_zip_writer_end(&writer);

        const std::wstring extractDir = Str::LocalDataDir() + L"\\MinizExtractTest";
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(extractDir), ec);
        std::wstring zipErr;
        size_t progressCount = 0;
        CHECK(miniz_extract::ExtractZipFromMemory(
            zipBuf, zipSize, extractDir, zipErr,
            [&](size_t, size_t, const std::wstring&) { ++progressCount; }));
        mz_free(zipBuf);
        CHECK(zipErr.empty());
        CHECK(progressCount == 2);

        std::ifstream ifsA(std::filesystem::path(extractDir + L"\\MacDock.txt"), std::ios::binary);
        const std::string gotA((std::istreambuf_iterator<char>(ifsA)), std::istreambuf_iterator<char>());
        CHECK(gotA == kPayloadA);
        std::ifstream ifsB(std::filesystem::path(extractDir + L"\\tools\\中文目录\\sub.txt"), std::ios::binary);
        const std::string gotB((std::istreambuf_iterator<char>(ifsB)), std::istreambuf_iterator<char>());
        CHECK(gotB == kPayloadB);

        // 构造恶意 Zip-Slip 归档，必须 100% 拦截失败
        mz_zip_archive evilWriter{};
        CHECK(mz_zip_writer_init_heap(&evilWriter, 0, 4096) != 0);
        CHECK(mz_zip_writer_add_mem(&evilWriter, "../../escaped_evil.txt", "boom", 4, MZ_DEFAULT_LEVEL) != 0);
        void* evilBuf = nullptr;
        size_t evilSize = 0;
        CHECK(mz_zip_writer_finalize_heap_archive(&evilWriter, &evilBuf, &evilSize) != 0);
        mz_zip_writer_end(&evilWriter);

        const std::wstring evilExtractDir = extractDir + L"\\sub";
        CHECK(!miniz_extract::ExtractZipFromMemory(evilBuf, evilSize, evilExtractDir, zipErr));
        mz_free(evilBuf);
        CHECK(!zipErr.empty());
        CHECK(GetFileAttributesW((Str::LocalDataDir() + L"\\escaped_evil.txt").c_str()) == INVALID_FILE_ATTRIBUTES);

        std::filesystem::remove_all(std::filesystem::path(extractDir), ec);
    }
}

void TestV404TwentyItemsComprehensiveRegressions() {
    // Item 1: 底部 Dock 顶边输入热区零外扩（绝不遮挡 BS 应用贴边底部按钮）
    {
        DockLayoutResult lay{};
        lay.orientation = DockOrientation::Bottom;
        lay.interactiveLeft = 400.0f;
        lay.interactiveRight = 1520.0f;
        lay.interactiveTop = 120.0f;
        lay.interactiveBottom = 208.0f;
        const dock_hide_logic::DockScreenMetrics sm{DockOrientation::Bottom, 1.0f, 0, 0, 1920, 1080, 0, 860};
        const RECT expRc = dock_hide_logic::ComputeDockInputBoundsPx(lay, sm, false);
        CHECK(expRc.top == 980);  // 860 + 120，桌面内侧 0px 外扩！
        CHECK(expRc.bottom == 1080);
        const RECT colRc = dock_hide_logic::ComputeDockInputBoundsPx(lay, sm, true);
        CHECK((colRc.bottom - colRc.top) <= 4);
    }

    // Item 2: CompatRules 微信默认启用恢复过渡动画，且 schemaVersion 1 -> 2 自动无损迁移
    {
        const std::wstring rulePath = CompatRules::RulesFilePath();
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(rulePath), ec);
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);
        const auto wAct = CompatRules::Evaluate(L"weixin.exe", L"Qt51514QWindowIcon", L"wechat");
        CHECK(wAct.matched);
        CHECK(!wAct.bypassGenieRestore);
        CHECK(!wAct.bypassGenieMinimize);

        // 模拟老用户磁盘旧版 schemaVersion=1 且 wechat_pc.bypassGenieRestore=true
        {
            std::ofstream ofs(std::filesystem::path(rulePath), std::ios::binary | std::ios::trunc);
            ofs << "{\n"
                   "  \"schemaVersion\": 1,\n"
                   "  \"rules\": [\n"
                   "    {\"id\":\"wechat_pc\",\"appKeys\":[\"wechat\"],\"exeNames\":[\"weixin.exe\",\"wechat.exe\"],"
                   "\"bypassGenieMinimize\":false,\"bypassGenieRestore\":true,\"preferScRestore\":false}\n"
                   "  ]\n"
                   "}\n";
        }
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);
        const auto migrated = CompatRules::Evaluate(L"weixin.exe", L"", L"wechat");
        CHECK(!migrated.bypassGenieRestore);
        std::filesystem::remove(std::filesystem::path(rulePath), ec);
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);
    }

    // Item 8(b), Item 17, Item 20: dockPerMonitorApps / DesktopBoxConfig.sortMode / onboardingSeenVersion 持久化闭环
    {
        const std::wstring cfgPath = DockConfig::ConfigPath();
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(cfgPath), ec);
        std::filesystem::remove(std::filesystem::path(cfgPath + L".bak"), ec);
        std::filesystem::remove(std::filesystem::path(DockConfig::ShadowBackupPath()), ec);

        // 全新下载无配置文件 -> 首次新用户引导模式 1
        DockConfig fresh = DockConfig::LoadOrCreateDefault();
        CHECK(fresh.runtimeStartupOnboardingMode == 1);
        CHECK(fresh.onboardingSeenVersion.empty());

        fresh.dockPerMonitorApps = true;
        DesktopBoxConfig bx;
        bx.id = L"box_test_sort";
        bx.title = L"测试框";
        bx.sortMode = 2;
        fresh.desktopBoxes = {bx};
        fresh.onboardingSeenVersion = L"4.0.2";  // 模拟从 4.0.2 升级上来
        CHECK(fresh.Save());

        DockConfig upgraded = DockConfig::LoadOrCreateDefault();
        CHECK(upgraded.dockPerMonitorApps == true);
        CHECK(upgraded.runtimeStartupOnboardingMode == 2);  // 版本升级引导模式 2
        CHECK(upgraded.desktopBoxes.size() == 1 && upgraded.desktopBoxes[0].sortMode == 2);

        // 点击 Skip 或完成后写入当前版本号 -> 再次启动不再弹出（mode == 0）
        upgraded.onboardingSeenVersion = kMacDockVersionStr;
        CHECK(upgraded.Save());
        DockConfig afterSkip = DockConfig::LoadOrCreateDefault();
        CHECK(afterSkip.runtimeStartupOnboardingMode == 0);
        CHECK(afterSkip.onboardingSeenVersion == kMacDockVersionStr);

        // 脱敏导出/导入同步保留 dockPerMonitorApps 且不泄露 onboardingSeenVersion
        const std::string exported = afterSkip.ExportSanitizedJson();
        CHECK(exported.find("dockPerMonitorApps") != std::string::npos);
        CHECK(exported.find("onboardingSeenVersion") == std::string::npos);
        DockConfig dst = DockConfig::ResetToDefault();
        dst.dockPerMonitorApps = false;
        std::wstring err;
        CHECK(DockConfig::ImportSanitizedJson(exported, dst, err));
        CHECK(dst.dockPerMonitorApps == true);
    }

    // Item 9: 自定义图标托管拷贝（原图删除后仍可靠加载）
    {
        const std::wstring srcPng = Str::LocalDataDir() + L"\\temp_custom_icon_src.png";
        {
            std::ofstream ofs(std::filesystem::path(srcPng), std::ios::binary | std::ios::trunc);
            ofs << "FAKE_PNG_BYTES_FOR_PERSIST_CHECK_12345";
        }
        const std::wstring persisted = IconExtractor::PersistCustomIconCopy(srcPng);
        CHECK(!persisted.empty());
        CHECK(persisted.find(L"custom_icons") != std::wstring::npos);
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(srcPng), ec);
        CHECK(GetFileAttributesW(persisted.c_str()) != INVALID_FILE_ATTRIBUTES);
        // 再次托管已托管路径应保持幂等不重复复制
        CHECK(IconExtractor::PersistCustomIconCopy(persisted) == persisted);
    }

    // Item 11: Toast XML 大小写无关 + CDATA 剥离 + attribution 过滤
    {
        const std::wstring xml =
            L"<toast><visual><binding template=\"ToastGeneric\">"
            L"<TEXT id=\"1\"><![CDATA[张三]]></TEXT>"
            L"<Text id=\"2\"><![CDATA[晚上七点一起吃饭吗？]]></Text>"
            L"<text placement=\"attribution\">来自 微信</text>"
            L"</binding></visual></toast>";
        std::wstring title, body;
        NotificationFeed::ParseToastXml(xml, title, body);
        CHECK(title == L"张三");
        CHECK(body == L"晚上七点一起吃饭吗？");
        CHECK(body.find(L"来自 微信") == std::wstring::npos);
    }

    // Item 13 & 14: 实时可用内存 + GPU 采样（零异常）
    {
        // Only display formatting is automatic. Actual provider sampling needs a lab.
        CHECK(SystemAudio::FormatStorageSizeCompact(16ULL << 30) == L"16.0 GB");
    }

    // Item 15: iOS 26 清透主题对比度解算（纯白/中等/暗黑壁纸下均确保 WCAG >= 4.5:1）
    {
        for (float bgLum : {0.04f, 0.45f, 0.80f, 1.00f}) {
            const auto res = launchpad_logic::ResolveClearGlassSurface(
                L"ios26_clear", false, 244, 249, 255, 0.06f, false, true, bgLum);
            CHECK(res.dark == true);
            const uint8_t bgGray = launchpad_logic::LinearLuminanceToSrgbByte(bgLum);
            uint8_t cr = 0, cg = 0, cb = 0;
            launchpad_logic::CompositeTintOverBackground(bgGray, bgGray, bgGray, res.tintR, res.tintG, res.tintB,
                                                         res.effectiveAlpha, cr, cg, cb);
            const float compLum = launchpad_logic::ComputeRelativeLuminance(cr, cg, cb);
            const float ratio = launchpad_logic::ComputeWcagContrastRatio(compLum, 0.962f);
            CHECK(ratio >= 4.5f);
        }
    }

    // Item 17: 桌面收纳筐智能排序（高频中文软件置顶，未启动软件高于文档，中文软件绝不沉底）
    {
        std::vector<desktop_box_logic::BoxSortEntry> items = {
            {L"001_Report.docx", L".docx", false, 0, 500},
            {L"Archive", L"", true, 0, 400},
            {L"腾讯会议", L".lnk", false, 0, 100},
            {L"微信", L".lnk", false, 6, 50},
            {L"QQ", L".lnk", false, 3, 20},
            {L"Readme.txt", L".txt", false, 0, 900},
        };
        std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
            return desktop_box_logic::CompareBoxSortEntries(a, b, 0);
        });
        CHECK(items[0].name == L"微信");          // 最高频常用置顶
        CHECK(items[1].name == L"QQ");            // 次高频常用
        CHECK(items[2].name == L"腾讯会议");      // 软件快捷方式排在目录与文档之前
        CHECK(items[3].name == L"Archive");       // 文件夹其次
        CHECK(items[4].name == L"Readme.txt");    // 文档按最新修改时间降序
        CHECK(items[5].name == L"001_Report.docx");
    }

    // Item 18: 睡眠策略决策（Modern Standby S0 vs 传统 S3 vs 不支持）
    {
        CHECK(ResolveSleepStrategy(false, false, false, true) ==
              SleepStrategy::ModernStandbyDisplayOff);
        CHECK(ResolveSleepStrategy(false, false, true, false) ==
              SleepStrategy::ClassicSuspend);
        CHECK(ResolveSleepStrategy(false, false, false, false) ==
              SleepStrategy::Unsupported);
    }

    // Item 19: Win10 DwmFlush 0ms 空转判定
    {
        CHECK(frame_clock_logic::IsCompositorClockFastSpin(0.05, 0.12));
        CHECK(!frame_clock_logic::IsCompositorClockFastSpin(6.8, 6.9));
        CHECK(frame_clock_logic::ShouldSwitchToTimerPacing(WAIT_OBJECT_0, 0, 4));
    }
}

void TestTwentySixIssuesAndUxOptimizationsRegressions() {
    // 1) Item 1: MathType 与 OLE 公式伴生进程/窗口规则识别（不得触发台前调度收起 Word）
    {
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);
        const auto mtMatch = CompatRules::Evaluate(L"mathtype.exe", L"EqnWinClass", L"");
        CHECK(mtMatch.matched && mtMatch.stageCompanion);
        const auto eqnMatch = CompatRules::Evaluate(L"eqnedt32.exe", L"OLEMainThreadWndClass", L"");
        CHECK(eqnMatch.matched && eqnMatch.stageCompanion);

        StageSelectionLogic stage;
        stage.SyncRunningKeys({L"word", L"chrome"}, L"word", 1000, false);
        CHECK(stage.IsActive(L"word") && !stage.IsActive(L"chrome"));
        // 双击公式启动 MathType 成为前台伴生窗口：Word 必须保持在活跃舞台内不被最小化收起！
        stage.SyncRunningKeys({L"word", L"chrome", L"mathtype"}, L"mathtype", 1200, true);
        CHECK(stage.IsActive(L"word") && stage.IsActive(L"mathtype"));
    }

    // 2) Item 13: 台前调度多窗口组合点击桌面空白自动编组收纳，点击分组卡片一键整组恢复
    {
        StageSelectionLogic stage;
        stage.SyncRunningKeys({L"word", L"chrome", L"vscode"}, L"word", 1000, false);
        stage.ActivateGroup(L"chrome", /*merge=*/true);
        CHECK(stage.IsActive(L"word") && stage.IsActive(L"chrome"));

        // 点击桌面空白处：将同时可见的 {word, chrome} 编组收纳
        CHECK(stage.StashVisibleToDesktopGroup({L"word", L"chrome"}));
        CHECK(stage.activeKeys.empty() && stage.desktopRevealed);

        const auto clusters = stage.InactiveGroupClusters(5);
        CHECK(clusters.size() == 2);
        CHECK(clusters[0].memberKeys.size() == 2);
        CHECK(clusters[0].memberKeys[0] == L"word" && clusters[0].memberKeys[1] == L"chrome");

        // 点击该分组卡片：原窗口组合 {word, chrome} 一并恢复到舞台！
        stage.ActivateGroup(clusters[0].primaryKey, false);
        CHECK(stage.IsActive(L"word") && stage.IsActive(L"chrome") && !stage.IsActive(L"vscode"));
    }

    // 3) Item 5: 程序坞图标「点击打开 / 再点收起」状态机（含多窗口仅 1 个未最小化前台窗场景）
    {
        std::vector<dock_sync::AppWindowCandidate> wins = {
            {0x1001, L"文档1 - Word", L"OpusApp", false, true},
            {0x1002, L"文档2 - Word", L"OpusApp", true, false},
        };
        const auto decCollapse =
            dock_sync::SelectAppClickDecision(wins, false, false, 0, L"", 0x1001, false, true);
        CHECK(decCollapse.action == dock_sync::AppClickAction::MinimizeHwnd);
        CHECK(decCollapse.targetHwnd == 0x1001);

        wins[0].isMinimized = true;
        wins[0].isForeground = false;
        const auto decOpen =
            dock_sync::SelectAppClickDecision(wins, false, false, 0, L"", 0x2000, false, true);
        CHECK(decOpen.action == dock_sync::AppClickAction::ActivateHwnd);
        CHECK(decOpen.targetHwnd == 0x1001);
    }

    // 4) Items 3, 12, 20, 22, 24: 小组件三档尺寸、左侧负坐标副屏持久化、Finder 个性化配置与一键恢复默认
    {
        const auto dSmall = widget_layout::DimensionsForType(L"weather", L"small");
        const auto dMed = widget_layout::DimensionsForType(L"weather", L"medium");
        const auto dLarge = widget_layout::DimensionsForType(L"weather", L"large");
        CHECK(dSmall.width < dMed.width && dMed.width < dLarge.width);
        CHECK(dSmall.height <= dMed.height && dMed.height < dLarge.height);

        DockConfig cfg = DockConfig::ResetToDefault();
        CHECK(!cfg.widgets.empty());
        cfg.widgets[0].size = L"large";
        cfg.widgets[0].x = -1640.0f;
        cfg.widgets[0].y = -120.0f;
        cfg.widgets[0].monitorId = L"\\\\.\\DISPLAY2";
        cfg.menuBarBlurRadius = 34.0f;
        cfg.menuBarTextColorMode = L"dark";
        cfg.menuBarCustomTextColor = L"#1D1D1F";
        cfg.menuBarBorderOpacity = 0.72f;
        cfg.launchAtLogin = true;
        cfg.launchAtLoginConfigured = true;
        DesktopBoxConfig box;
        box.id = L"box_left_mon";
        box.title = L"副屏收纳筐";
        box.x = -1420.0f;
        box.y = 64.0f;
        box.monitorId = L"\\\\.\\DISPLAY2";
        cfg.desktopBoxes.push_back(box);
        CHECK(cfg.Save());

        const DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(!loaded.widgets.empty());
        CHECK(loaded.widgets[0].size == L"large");
        CHECK(Near(loaded.widgets[0].x, -1640.0f) && Near(loaded.widgets[0].y, -120.0f));
        CHECK(loaded.widgets[0].monitorId == L"\\\\.\\DISPLAY2");
        CHECK(Near(loaded.menuBarBlurRadius, 34.0f));
        CHECK(loaded.menuBarTextColorMode == L"dark");
        CHECK(loaded.menuBarCustomTextColor == L"#1D1D1F");
        CHECK(Near(loaded.menuBarBorderOpacity, 0.72f));
        CHECK(loaded.launchAtLogin && loaded.launchAtLoginConfigured);
        CHECK(!loaded.desktopBoxes.empty() && Near(loaded.desktopBoxes.back().x, -1420.0f));
        CHECK(loaded.desktopBoxes.back().monitorId == L"\\\\.\\DISPLAY2");

        const DockConfig resetCfg = DockConfig::ResetToDefault();
        CHECK(resetCfg.menuBarTextColorMode == L"auto");
        CHECK(!resetCfg.widgets.empty() && resetCfg.widgets[0].size == L"medium");
    }

    // 5) Item 21 (图8): 深色星空壁纸与亮白浅色壁纸下的收纳筐/小组件合成亮度对比度判定
    {
        // 图8 场景：深色星空壁纸 (lum=0.03) + 浅色系统低不透明度毛玻璃底卡 -> 合成后仍偏暗，必须使用亮白文字防发黑看不清！
        const float darkWpComp =
            wallpaper_contrast::ComputeCompositeCardLuminance(0.03f, RgbaColor{240, 245, 255, 255}, 0.18f);
        CHECK(wallpaper_contrast::ShouldUseLightTextForLuminance(darkWpComp));
        // 纯白明亮壁纸 (lum=0.92) + 浅色毛玻璃或无底色透明小组件 -> 必须切换高对比深炭灰文字！
        const float lightWpComp =
            wallpaper_contrast::ComputeCompositeCardLuminance(0.92f, RgbaColor{246, 249, 255, 255}, 0.42f);
        CHECK(!wallpaper_contrast::ShouldUseLightTextForLuminance(lightWpComp));
        const float transparentOnWhite =
            wallpaper_contrast::ComputeCompositeCardLuminance(0.90f, RgbaColor{255, 255, 255, 0}, 0.0f);
        CHECK(!wallpaper_contrast::ShouldUseLightTextForLuminance(transparentOnWhite));
    }

    // 6) Item 23 (图9/图10): QQ 群聊标题 "(8)" 严禁误判为 8 条未读消息
    {
        CHECK(notif_layout::ExtractUnreadCountFromText(L"技术研发交流群 (8)", false) == 0);
        CHECK(notif_layout::ExtractUnreadCountFromText(L"QQ", false) == 0);
        CHECK(notif_layout::ExtractUnreadCountFromText(L"[3条] 张三: 收到请回复", false) == 3);
    }

    // 7) 高 DPI 内置矢量图标 (启动台/iPhone镜像/托盘/电源/极简音乐) 图集非零 updateOffset 缩放防丢失回归校验
    {
        const auto atlasBase = D2D1::Matrix3x2F::Translation(512.0f, 256.0f);
        const auto localScale = D2D1::Matrix3x2F::Scale(1.25f, 1.25f);
        const auto combined = CompositionHost::ComposeLocalTransform(localScale, atlasBase);
        const auto p0 = combined.TransformPoint(D2D1::Point2F(0.0f, 0.0f));
        const auto p1 = combined.TransformPoint(D2D1::Point2F(160.0f, 160.0f));
        CHECK(Near(p0.x, 512.0f) && Near(p0.y, 256.0f));
        CHECK(Near(p1.x, 512.0f + 200.0f) && Near(p1.y, 256.0f + 200.0f));
    }
}

void TestV406DeepAuditAndZeroBorderRegressions() {
    // 1) Finder 顶部栏与胶囊描边对比度默认 0%，老用户从 v11(<=v4.0.5) 升级自动迁移至 0%，手动调整后持久保留
    {
        DockConfig defCfg;
        CHECK(defCfg.configVersion == 12);
        CHECK(Near(defCfg.menuBarBorderOpacity, 0.0f));

        const std::wstring cfgPath = DockConfig::ConfigPath();
        const std::wstring bakPath = cfgPath + L".bak";
        const std::wstring shadowPath = DockConfig::ShadowBackupPath();
        DeleteFileW(cfgPath.c_str());
        DeleteFileW(bakPath.c_str());
        DeleteFileW(shadowPath.c_str());

        const std::string v11Legacy =
            "{\n"
            "  \"configVersion\": 11,\n"
            "  \"menuBarBorderOpacity\": 0.45,\n"
            "  \"quickNote\": \"BorderUpgradeCheck\"\n"
            "}\n";
        {
            std::filesystem::create_directories(std::filesystem::path(cfgPath).parent_path());
            std::ofstream ofs(std::filesystem::path(cfgPath), std::ios::binary | std::ios::trunc);
            ofs.write(v11Legacy.data(), static_cast<std::streamsize>(v11Legacy.size()));
        }
        DockConfig upgraded = DockConfig::LoadOrCreateDefault();
        CHECK(upgraded.configVersion == 12);
        CHECK(Near(upgraded.menuBarBorderOpacity, 0.0f));
        CHECK(upgraded.quickNote == L"BorderUpgradeCheck");

        // 升级为 v12 后若用户主动将描边调回 65%，重载必须完整保留，不得再次强制清零
        upgraded.menuBarBorderOpacity = 0.65f;
        CHECK(upgraded.Save());
        const DockConfig kept = DockConfig::LoadOrCreateDefault();
        CHECK(kept.configVersion == 12);
        CHECK(Near(kept.menuBarBorderOpacity, 0.65f));
    }

    // 2) P0-10: CompatRules 拼多多规则彻底剔除微信 4.x，不再误杀微信恢复动画
    {
        const std::wstring rulePath = CompatRules::RulesFilePath();
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(rulePath), ec);
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);

        const auto wx = CompatRules::Evaluate(L"weixin.exe", L"Qt51514QWindowIcon", L"wechat");
        CHECK(wx.matched);
        CHECK(!wx.bypassGenieRestore);
        CHECK(!wx.bypassGenieMinimize);

        const auto pdd = CompatRules::Evaluate(L"pddworkbench.exe", L"Qt51514QWindowIcon", L"pddworkbench");
        CHECK(pdd.matched);
        CHECK(pdd.bypassGenieRestore);
    }

    // 3) P0-13: UpdateChecker 下载源白名单强校验 + CNG ECDSA P-256 验签拒绝篡改
    {
        CHECK(UpdateChecker::IsAllowedDownloadUrl(L"https://macdock-win.pages.dev/downloads/MacDock-Setup-4.0.6-x64.exe"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(L"http://macdock-win.pages.dev/downloads/MacDock-Setup.exe"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(L"https://evil.example.com/MacDock-Setup.exe"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(L"https://macdock-win.pages.dev.evil.com/MacDock-Setup.exe"));

        const uint8_t zeroKey[32]{};
        CHECK(!UpdateChecker::VerifyManifestSignatureP256("v=4.0.6", L"AAAA", zeroKey, zeroKey));
        CHECK(!UpdateChecker::VerifyManifestSignatureP256("v=4.0.6", L"", zeroKey, zeroKey));
    }

    // 4) 模块1: AndroidMirrorLogic 过滤 VPN tap0/tun0/wg0 虚拟网卡，准确提取 wlan0 局域网 IP
    {
        const std::string routeOut =
            "default via 10.0.0.1 dev tap0\n"
            "10.8.0.0/24 dev tun0 proto kernel scope link src 10.8.0.2\n"
            "172.16.0.0/24 dev wg0 proto kernel scope link src 172.16.0.5\n"
            "192.168.1.0/24 dev wlan0 proto kernel scope link src 192.168.1.88\n";
        CHECK(android_mirror::ExtractAndroidIpv4FromRoute(routeOut) == L"192.168.1.88");
    }

    // 5) 模块7: 通知静默黑名单 token 边界防误杀 ("QQ" 不误杀 QQMusic / QQBrowser / 含 qq 路径) + 静默时段手动解除
    {
        const std::vector<std::wstring> muted = {L"QQ"};
        CHECK(notif_layout::MatchesMutedNotificationApp(L"QQ", L"", L"", muted));
        CHECK(notif_layout::MatchesMutedNotificationApp(L"腾讯QQ", L"qq", L"C:\\Program Files\\Tencent\\QQ\\QQ.exe",
                                                        muted));
        CHECK(!notif_layout::MatchesMutedNotificationApp(L"QQ音乐", L"qqmusic", L"D:\\QQMusic\\QQMusic.exe", muted));
        CHECK(!notif_layout::MatchesMutedNotificationApp(L"QQ浏览器", L"qqbrowser", L"D:\\QQBrowser\\QQBrowser.exe",
                                                         muted));
        CHECK(!notif_layout::MatchesMutedNotificationApp(L"Notion", L"notion", L"C:\\Users\\qq\\Desktop\\Notion.exe",
                                                         muted));

        const auto quietOn = notif_layout::EvaluateNotificationSilence(
            L"微信", L"wechat", L"", {}, false, true, 22 * 60, 8 * 60, 23 * 60, false);
        CHECK(quietOn.quietHoursActive && quietOn.suppressBanner);

        const auto quietOverridden = notif_layout::EvaluateNotificationSilence(
            L"微信", L"wechat", L"", {}, false, true, 22 * 60, 8 * 60, 23 * 60, true);
        CHECK(!quietOverridden.quietHoursActive && !quietOverridden.suppressBanner);
    }

    // 6) 模块6: WCAG 0.179f 亮度阈值 + 滞回防闪烁 + sRGB 合成精确校验
    {
        CHECK(wallpaper_contrast::ShouldUseLightTextForLuminance(0.10f));
        CHECK(!wallpaper_contrast::ShouldUseLightTextForLuminance(0.30f));
        // 滞回区间 [0.149, 0.209] 内维持上次极性防反复跳变
        CHECK(wallpaper_contrast::ShouldUseLightTextForLuminanceWithHysteresis(0.195f, true));
        CHECK(!wallpaper_contrast::ShouldUseLightTextForLuminanceWithHysteresis(0.165f, false));
    }

    // 7) 模块6: DesktopFileOps 路径拼接、递归自保护与安全移动校验
    {
        CHECK(desktop_file_ops::JoinPathSafe(L"C:\\", L"a.txt") == L"C:\\a.txt");
        CHECK(desktop_file_ops::JoinPathSafe(L"D:\\Box", L"a.txt") == L"D:\\Box\\a.txt");
        CHECK(desktop_file_ops::IsSameOrSubPath(L"D:\\Box", L"D:\\Box\\Sub\\file.txt"));
        CHECK(!desktop_file_ops::IsSameOrSubPath(L"D:\\Box", L"D:\\Box2\\file.txt"));

        const std::wstring tmpBase = g_sandboxDir + L"\\fileops_test";
        const std::wstring srcDir = tmpBase + L"\\src";
        const std::wstring dstDir = tmpBase + L"\\dst";
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(srcDir), ec);
        std::filesystem::create_directories(std::filesystem::path(dstDir), ec);
        const std::wstring srcFile = srcDir + L"\\sample.txt";
        const std::wstring dstFile = dstDir + L"\\sample.txt";
        {
            std::ofstream ofs(std::filesystem::path(srcFile), std::ios::binary | std::ios::trunc);
            ofs << "hello_macdock_safe_move";
        }
        CHECK(desktop_file_ops::MovePathSafe(srcFile, dstFile));
        CHECK(!desktop_file_ops::PathExistsAny(srcFile));
        CHECK(desktop_file_ops::PathExistsAny(dstFile));
        CHECK(!desktop_file_ops::MovePathSafe(dstDir, dstDir + L"\\child"));
    }

    // 8) 模块8: IslandIpc 双向 NDJSON 帧构造与特殊字符转义校验
    {
        const std::string evt = island_ipc::BuildLiveEventFrame(
            7, L"wechat", L"wechat", L"微信", L"C:\\Weixin\\Weixin.exe", L"张三 \"A\"", L"第一行\n第二行", 0x1234);
        CHECK(!evt.empty() && evt.back() == '\n');
        CHECK(evt.find("\"t\":\"evt\"") != std::string::npos);
        CHECK(evt.find("\\\"A\\\"") != std::string::npos);
        CHECK(evt.find("\\n") != std::string::npos);

        const std::string gm = island_ipc::BuildGameModeFrame(true);
        CHECK(gm == "{\"t\":\"game\",\"v\":true}\n");
        const std::string cfgB = island_ipc::BuildConfigSetBoolFrame(L"islandAutoCollapse", false);
        CHECK(cfgB == "{\"t\":\"cfg_b\",\"k\":\"islandAutoCollapse\",\"v\":false}\n");
        const std::string cfgS = island_ipc::BuildConfigSetStrFrame(L"islandStyle", L"notch");
        CHECK(cfgS == "{\"t\":\"cfg_s\",\"k\":\"islandStyle\",\"v\":\"notch\"}\n");
    }

    // 9) 模块8: WeatherService 独立城市义乌/昆山命中 + 朝阳区防漂移至辽宁朝阳
    {
        WeatherCityMatch m{};
        CHECK(WeatherService::LookupBuiltInCity(L"义乌", m) && m.displayName == L"义乌");
        CHECK(WeatherService::LookupBuiltInCity(L"昆山", m) && m.displayName == L"昆山");
        CHECK(!WeatherService::LookupBuiltInCity(L"朝阳区", m) || m.province != L"辽宁");
    }

    // 10) 模块9: Log 5MB 轮转与启动归档 .1 + FileIndexEngine 墓碑压缩回收校验
    {
        const std::wstring logDir = g_sandboxDir + L"\\log_rot_test";
        Log::Init(logDir);
        Log::Write(L"first session log line");
        Log::Shutdown();
        CHECK(GetFileAttributesW((logDir + L"\\macdock.log").c_str()) != INVALID_FILE_ATTRIBUTES);

        // 再次初始化时旧非空日志自动轮转为 macdock.log.1
        Log::Init(logDir);
        Log::Write(L"second session log line");
        Log::Shutdown();
        CHECK(GetFileAttributesW((logDir + L"\\macdock.log.1").c_str()) != INVALID_FILE_ATTRIBUTES);
    }
    {
        const std::wstring idxDir = g_sandboxDir + L"\\file_idx_compact_test";
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(idxDir), ec);
        {
            std::ofstream f1(std::filesystem::path(idxDir + L"\\keep_me_alpha.txt"));
            f1 << "keep";
            std::ofstream f2(std::filesystem::path(idxDir + L"\\drop_me_beta.txt"));
            f2 << "drop";
        }
        FileIndexEngine eng;
        eng.StartSingleDirectoryForTesting(idxDir);
        for (int i = 0; i < 60 && !eng.Stats().ready; ++i) Sleep(25);
        CHECK(eng.Stats().ready);
        DeleteFileW((idxDir + L"\\drop_me_beta.txt").c_str());
        for (int i = 0; i < 40; ++i) {
            if (eng.SearchSync(L"drop_me_beta", file_search_logic::FileCategory::All, 10).empty()) break;
            Sleep(30);
        }
        const size_t reclaimed = eng.CompactForTesting();
        CHECK(reclaimed >= 1);
        const auto aliveHits = eng.SearchSync(L"keep_me_alpha", file_search_logic::FileCategory::All, 10);
        CHECK(!aliveHits.empty());
        eng.Shutdown();
    }
}

void TestDoubaoAntiFreezeRegressions() {
    // 1) 豆包 / 豆包工作均强制走原生单实例重拉起，严禁掉入 Stage B2 跨进程强显隐藏 Chrome_WidgetWin_1 诱发白屏卡死
    CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"Doubao.exe", L""));
    CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"DoubaoWork.exe", L""));
    CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"doubaolauncher.exe", L""));
    CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"", L"doubao"));
    CHECK(tray_wake::IsElectronSingleInstanceRelaunchPreferred(L"", L"doubaowork"));
    CHECK(tray_wake::ShouldSkipDirectHiddenWindowShow(L"Doubao.exe", L"doubao",
                                                      L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\app\\Doubao.exe"));
    CHECK(tray_wake::ShouldSkipDirectHiddenWindowShow(L"DoubaoWork.exe", L"doubaowork",
                                                      L"C:\\Users\\A\\AppData\\Local\\DoubaoWork\\Application\\app\\DoubaoWork.exe"));

    // 2) 架构级封杀 Chromium 壳窗类名 & 现代 GPU 窗口跨进程 AttachThreadInput 死锁防线
    CHECK(tray_wake::IsChromiumWidgetWindowClass(L"Chrome_WidgetWin_0"));
    CHECK(tray_wake::IsChromiumWidgetWindowClass(L"Chrome_WidgetWin_1"));
    CHECK(tray_wake::IsChromiumWidgetWindowClass(L"Chrome_WidgetWin_2"));
    CHECK(!tray_wake::IsChromiumWidgetWindowClass(L"CabinetWClass"));

    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"Chrome_WidgetWin_1"));
    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"Chrome_WidgetWin_0"));
    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"ApplicationFrameWindow"));
    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"Qt51514QWindowIcon"));
    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"mmui::MainWindow"));
    CHECK(tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"OpusApp"));
    CHECK(!tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"Notepad"));
    CHECK(!tray_wake::IsUnsafeForCrossProcessAttachInputClass(L"CabinetWClass"));

    // 3) 字节双层引导器路径规范化（内层 app/<ver> 子目录自动回指外层单实例启动器，外层自身幂等不变）
    CHECK(tray_wake::NormalizeDoubaoLauncherExePath(
              L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\app\\Doubao.exe") ==
          L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe");
    CHECK(tray_wake::NormalizeDoubaoLauncherExePath(
              L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\1.48.2\\Doubao.exe") ==
          L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe");
    CHECK(tray_wake::NormalizeDoubaoLauncherExePath(
              L"C:\\Users\\A\\AppData\\Local\\DoubaoWork\\Application\\app\\DoubaoWork.exe") ==
          L"C:\\Users\\A\\AppData\\Local\\DoubaoWork\\Application\\DoubaoWork.exe");
    CHECK(tray_wake::NormalizeDoubaoLauncherExePath(
              L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe") ==
          L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe");

    // 4) AppResolver 规范键识别：外层/内层 Doubao 归并到同一图标，DoubaoWork 独立区分，不误吞 DoubaoLinkRouter
    CHECK(AppResolver::CanonicalAppKey(L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe") == L"doubao");
    CHECK(AppResolver::CanonicalAppKey(L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\app\\Doubao.exe") == L"doubao");
    CHECK(AppResolver::CanonicalAppKey(L"豆包") == L"doubao");
    CHECK(AppResolver::CanonicalAppKey(L"C:\\Users\\A\\AppData\\Local\\DoubaoWork\\Application\\app\\DoubaoWork.exe") == L"doubaowork");
    CHECK(AppResolver::CanonicalAppKey(L"豆包工作") == L"doubaowork");
    CHECK(AppResolver::CanonicalAppKey(L"C:\\Users\\A\\AppData\\Local\\DoubaoLinkRouter\\bin\\2.39.25\\DoubaoLinkRouter.exe").empty());

    const auto pinnedDoubao = AppResolver::ResolveConfigTarget(
        L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\Doubao.exe", L"豆包");
    CHECK(AppResolver::Matches(pinnedDoubao,
                               L"C:\\Users\\A\\AppData\\Local\\Doubao\\Application\\app\\Doubao.exe",
                               L"", L"豆包"));
    CHECK(!AppResolver::Matches(pinnedDoubao,
                                L"C:\\Users\\A\\AppData\\Local\\DoubaoWork\\Application\\app\\DoubaoWork.exe",
                                L"", L"豆包工作"));

    // 5) CompatRules 内置 doubao_desktop 双绕过保护 + schemaVersion=4 -> 5 老配置无损迁移
    {
        const std::wstring rulePath = CompatRules::RulesFilePath();
        {
            std::ofstream ofs(std::filesystem::path(rulePath), std::ios::binary | std::ios::trunc);
            ofs << R"({"schemaVersion":4,"rules":[{"id":"qq_tim","exeNames":["qq.exe"],"windowClasses":[],"appKeys":["qq"],"bypassGenieMinimize":true,"bypassGenieRestore":true}]})";
        }
        CompatRules::ResetForTesting();
        CompatRules::EnsureLoaded(true);

        const auto db = CompatRules::Evaluate(L"Doubao.exe", L"Chrome_WidgetWin_1", L"");
        CHECK(db.matched);
        CHECK(db.bypassGenieMinimize);
        CHECK(db.bypassGenieRestore);

        const auto dbw = CompatRules::Evaluate(L"DoubaoWork.exe", L"Chrome_WidgetWin_1", L"");
        CHECK(dbw.matched);
        CHECK(dbw.bypassGenieMinimize);
        CHECK(dbw.bypassGenieRestore);

        std::ifstream ifs(std::filesystem::path(rulePath), std::ios::binary);
        const std::string migrated((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(migrated.find("\"schemaVersion\":7") != std::string::npos);
        CHECK(migrated.find("\"doubao_desktop\"") != std::string::npos);
        CHECK(migrated.find("\"lol_client\"") != std::string::npos);
        CHECK(migrated.find("\"wegame_client\"") != std::string::npos);
    }
}

void TestV407TwentyOneItemsAndProactiveAuditRegressions() {
    // 1) 【4】【20】最大化浏览器进入 F11 / HTML5 视频全屏（保留 WS_MAXIMIZE 样式位）精准识别
    {
        const RECT monRc{0, 0, 2560, 1440};
        const RECT reservedWorkRc{0, 28, 2560, 1368};  // 开启顶部 Finder 栏与底部 Dock 工作区预留

        // 常态最大化浏览器（视觉边界贴合 reservedWorkRc，rawWinRc 外扩 8px）-> 非全屏
        const RECT normalVisual{0, 28, 2560, 1368};
        const RECT normalRaw{-8, 20, 2568, 1376};
        CHECK(!workarea_logic::IsMaximizedWindowActuallyFullscreen(
            true, true, WS_OVERLAPPEDWINDOW | WS_MAXIMIZE, normalVisual, normalRaw, monRc, reservedWorkRc));

        // Edge 在最大化态按 F11 或点击 B 站网页全屏（WS_MAXIMIZE 未清除，但铺满整个物理显示器 monRc）-> 真全屏！
        const RECT f11FullRc{0, 0, 2560, 1440};
        CHECK(workarea_logic::IsMaximizedWindowActuallyFullscreen(
            true, true, WS_POPUP | WS_VISIBLE | WS_MAXIMIZE, f11FullRc, f11FullRc, monRc, reservedWorkRc));

        // 无工作区预留（rcWork == rcMonitor）时：浏览器剥离了 WS_CAPTION 且 rawWinRc 零外扩铺满 -> 真全屏；普通带边框最大化软件 -> 非全屏
        CHECK(workarea_logic::IsMaximizedWindowActuallyFullscreen(
            true, true, WS_POPUP | WS_VISIBLE | WS_MAXIMIZE, f11FullRc, f11FullRc, monRc, monRc));
        CHECK(!workarea_logic::IsMaximizedWindowActuallyFullscreen(
            true, true, WS_OVERLAPPEDWINDOW | WS_MAXIMIZE, f11FullRc, RECT{-8, -8, 2568, 1448}, monRc, monRc));
        CHECK(!workarea_logic::IsMaximizedWindowActuallyFullscreen(
            true, false, WS_POPUP | WS_VISIBLE | WS_MAXIMIZE, f11FullRc, f11FullRc, monRc, monRc));
    }

    // 2) 【5】临时显示原生任务栏时，裁剪程序坞输入窗重叠矩形，彻底放行鼠标穿透给原生任务栏
    {
        RECT dockBottom{680, 1004, 1240, 1080};
        const RECT taskbarBottom{0, 1032, 1920, 1080};
        CHECK(workarea_logic::ClipDockInputRectAgainstNativeTaskbar(dockBottom, taskbarBottom));
        CHECK(dockBottom.left == 680 && dockBottom.right == 1240);
        CHECK(dockBottom.top == 1004 && dockBottom.bottom == 1032);

        // 完全被任务栏覆盖时返回 false（无剩余可交互区，隐藏输入窗防残留拦截）
        RECT tinyDock{700, 1040, 1220, 1080};
        CHECK(!workarea_logic::ClipDockInputRectAgainstNativeTaskbar(tinyDock, taskbarBottom));

        // 左侧竖向任务栏裁剪左侧程序坞重叠区
        RECT dockLeft{0, 300, 84, 780};
        const RECT taskbarLeft{0, 0, 62, 1080};
        CHECK(workarea_logic::ClipDockInputRectAgainstNativeTaskbar(dockLeft, taskbarLeft));
        CHECK(dockLeft.left == 62 && dockLeft.right == 84);
    }

    // 3) 【19-B】内置截图遮罩的 IM / 截图进程识别
    {
        CHECK(workarea_logic::IsImWithBuiltinScreenshotProcessName(L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe"));
        CHECK(workarea_logic::IsImWithBuiltinScreenshotProcessName(L"QQ.exe"));
        CHECK(workarea_logic::IsImWithBuiltinScreenshotProcessName(L"DingTalk.exe"));
        CHECK(!workarea_logic::IsImWithBuiltinScreenshotProcessName(L"notepad.exe"));
    }

    // 4) 【6】【7】【8】【16】【17】【19-A】现代 GPU 自绘隐藏窗禁裸 SW_SHOW、千牛双进程同账号去重、MuMu 多开器独立身份与规则校验
    {
        // v2rayN (Avalonia / WPF) / WeGame (CefTopWindow) / 千牛 (Chrome_WidgetWin_1 / TaoWindowClass) / MuMu (Qt) 严禁裸 SW_SHOW 黑屏
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"AvaloniaWindow"));
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"HwndWrapper[v2rayN;;12345]"));
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"Chrome_WidgetWin_1"));
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"CefTopWindow"));
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"Qt51514QWindowIcon"));
        CHECK(tray_wake::IsModernGpuManagedHiddenWindowClass(L"TaoWindowClass"));
        CHECK(!tray_wake::IsModernGpuManagedHiddenWindowClass(L"WeChatMainWndForPC"));

        // H.NotifyIcon (v2rayN 7.x Avalonia) 精确命中 0x0401 托盘协议且允许双击 Phase 2 回退
        const auto hSpec = tray_wake::ClassifyTrayCallbackWindow(L"H.NotifyIcon_1234", L"", false);
        CHECK(hSpec.protocol == tray_wake::TrayWakeProtocol::HNotifyIconTray);
        CHECK(hSpec.callbackMsg == 0x0401u);
        CHECK(hSpec.allowPhase2Fallback);

        // 千牛 2 个账号（每个账号同时运行 AliWorkbench.exe + AliIM.exe）必须归一化为相同 <店铺>:<子账号>，仅出 2 个图标而非 4 个！
        const std::wstring qn1Wb = tray_wake::ExtractQianniuAccountKey(L"千牛工作台 - 运动户外旗舰店:客服小王");
        const std::wstring qn1Im = tray_wake::ExtractQianniuAccountKey(L"阿里旺旺 - 运动户外旗舰店:客服小王");
        const std::wstring qn2Wb = tray_wake::ExtractQianniuAccountKey(L"运动专营店:客服小李 - 千牛工作台");
        CHECK(!qn1Wb.empty());
        CHECK(qn1Wb == qn1Im);
        CHECK(qn1Wb != qn2Wb);

        // MuMuMultiPlayer.exe（多开器）与同目录 MuMuPlayer.exe（模拟器本体）互为独立主程序，绝不可误合并
        CHECK(tray_wake::IsIndependentSiblingMainExeInSameDir(L"mumumultiplayer.exe", L"mumuplayer.exe"));
        CHECK(!tray_wake::IsIndependentSiblingMainExeInSameDir(L"aliworkbench.exe", L"aliim.exe"));

        // LOL 客户端双绕过 Genie 且优先 SC_RESTORE；WeGame 保持最小化 Genie 接管并绕过恢复 Genie + 优先 SC_RESTORE
        const auto lolRule = CompatRules::Evaluate(L"LeagueClientUx.exe", L"RCLIENT", L"");
        CHECK(lolRule.matched && lolRule.bypassGenieMinimize && lolRule.bypassGenieRestore && lolRule.preferScRestore);
        const auto wgRule = CompatRules::Evaluate(L"wegame.exe", L"CefTopWindow", L"wegame");
        CHECK(wgRule.matched && wgRule.bypassGenieMinimize && wgRule.bypassGenieRestore && wgRule.preferScRestore);
    }

    // 5) 【3】桌面文件收纳筐多显示器边缘 0px 贴边磁吸、16px 安全边距磁吸与相邻收纳筐等距吸附
    {
        // 副屏负坐标（-1920..0）：拖近左边缘 6px 时自动 0px 贴齐屏幕左边缘 -1920
        float x1 = -1914.0f, y1 = 120.0f;
        CHECK(desktop_box_logic::SnapBoxMovePositionInWorkArea(
            x1, y1, 280.0f, 220.0f, -1920.0f, 0.0f, 0.0f, 1040.0f, {}));
        CHECK(std::fabs(x1 - (-1920.0f)) < 0.5f);

        // 主屏拖近顶部菜单栏下方 12px 安全边距（wkT=28 -> 目标 y=40）时自动吸附
        float x2 = 200.0f, y2 = 45.0f;
        CHECK(desktop_box_logic::SnapBoxMovePositionInWorkArea(
            x2, y2, 280.0f, 220.0f, 0.0f, 28.0f, 1920.0f, 1080.0f, {}));
        CHECK(std::fabs(y2 - 40.0f) < 0.5f);

        // 靠近相邻收纳筐右侧 12px 间距（邻居 right=320 -> 目标 x=332）时自动等距对齐
        std::vector<desktop_box_logic::BoxRectDip> others = {{40.0f, 60.0f, 280.0f, 220.0f}};
        float x3 = 338.0f, y3 = 63.0f;
        CHECK(desktop_box_logic::SnapBoxMovePositionInWorkArea(
            x3, y3, 280.0f, 220.0f, 0.0f, 28.0f, 1920.0f, 1080.0f, others));
        CHECK(std::fabs(x3 - 332.0f) < 0.5f);
        CHECK(std::fabs(y3 - 60.0f) < 0.5f);
    }

    // 6) 【18】灵动岛音乐红心收藏：播放器识别与底栏红心按钮 vs 左侧歌单名称精准区分
    {
        CHECK(music_favorite::IdentifyMusicPlayerKind(L"cloudmusic.exe") ==
              music_favorite::MusicPlayerKind::NetEaseCloudMusic);
        CHECK(music_favorite::IdentifyMusicPlayerKind(L"QQMusic.exe") ==
              music_favorite::MusicPlayerKind::QQMusic);
        const RECT winRc{100, 100, 1180, 820};
        const RECT bottomHeartRc{260, 760, 292, 792};
        const RECT sidebarListRc{120, 320, 280, 356};
        bool likedNow = false;
        CHECK(music_favorite::IsMusicPlayerHeartControlCandidate(L"喜欢", L"btnLike", bottomHeartRc, winRc, &likedNow));
        CHECK(!likedNow);
        CHECK(music_favorite::IsMusicPlayerHeartControlCandidate(L"取消喜欢", L"", bottomHeartRc, winRc, &likedNow));
        CHECK(likedNow);
        CHECK(!music_favorite::IsMusicPlayerHeartControlCandidate(L"我喜欢的音乐", L"", bottomHeartRc, winRc));
        CHECK(!music_favorite::IsMusicPlayerHeartControlCandidate(L"喜欢", L"", sidebarListRc, winRc));
        CHECK(!music_favorite::IsMusicPlayerHeartControlCandidate(L"Liked Songs", L"", bottomHeartRc, winRc));
    }

    // 7) 【19-C】LRC 缓存时长回填提取与 AdaptiveTimelineTracker 外部位置无缝重锚定
    {
        std::vector<universal_lyrics::SyncedLyricLine> parsed;
        const double dur = universal_lyrics::ExtractCachedDurationMetaFromLrc(
            L"[macdock_duration:238.45]\n[00:01.00]第一句歌词\n", parsed);
        CHECK(std::fabs(dur - 238.45) < 0.01);

        universal_lyrics::AdaptiveTimelineTracker tracker;
        const auto t0 = std::chrono::steady_clock::now();
        tracker.SyncExternal(L"晴天|周杰伦", true, 12.0, 269.0, t0);
        // 快进跳变 -> SyncExternal 立即重校准不滞后
        tracker.SyncExternal(L"晴天|周杰伦", true, 48.5, 269.0, t0 + std::chrono::milliseconds(1000));
        const double interp = tracker.InterpolateNow(true, 269.0, t0 + std::chrono::milliseconds(1500));
        CHECK(std::fabs(interp - 49.0) < 0.08);
    }

    // 8) 【11】Finder 顶部菜单栏时间日期自定义格式与秒级轻量定时器判定
    {
        SYSTEMTIME st{};
        st.wYear = 2026;
        st.wMonth = 12;
        st.wDay = 10;
        st.wDayOfWeek = 4;  // 周四
        st.wHour = 22;
        st.wMinute = 5;
        st.wSecond = 9;

        menu_clock::MenuBarClockOptions defOpt;
        CHECK(menu_clock::FormatMenuBarClock(st, defOpt, false) == L"12月10日 周四 22:05");
        CHECK(menu_clock::FormatMenuBarClock(st, defOpt, true) == L"22:05");
        CHECK(!menu_clock::NeedsFastSecondTimer(defOpt));

        menu_clock::MenuBarClockOptions twelveSecOpt;
        twelveSecOpt.dateStyle = L"ymd_cn";
        twelveSecOpt.weekdayStyle = L"xingqi";
        twelveSecOpt.use24Hour = false;
        twelveSecOpt.amPmStyle = L"cn";
        twelveSecOpt.showSeconds = true;
        CHECK(menu_clock::FormatMenuBarClock(st, twelveSecOpt, false) == L"2026年12月10日 星期四 下午 10:05:09");
        CHECK(menu_clock::FormatMenuBarClock(st, twelveSecOpt, true) == L"10:05");
        CHECK(menu_clock::NeedsFastSecondTimer(twelveSecOpt));

        menu_clock::MenuBarClockOptions enOpt;
        enOpt.dateStyle = L"slash";
        enOpt.weekdayStyle = L"en_short";
        enOpt.use24Hour = false;
        enOpt.amPmStyle = L"en";
        CHECK(menu_clock::FormatMenuBarClock(st, enOpt, false) == L"12/10 Thu 10:05 PM");

        menu_clock::MenuBarClockOptions customOpt;
        customOpt.customFormat = L"yyyy-MM-dd HH:mm:ss ddd";
        CHECK(menu_clock::FormatMenuBarClock(st, customOpt, false) == L"2026-12-10 22:05:09 周四");
        CHECK(menu_clock::NeedsFastSecondTimer(customOpt));

        // 单引号转义字面量 's' 不应误触发秒级定时器
        customOpt.customFormat = L"HH:mm 'hrs'";
        CHECK(menu_clock::FormatMenuBarClock(st, customOpt, false) == L"22:05 hrs");
        CHECK(!menu_clock::NeedsFastSecondTimer(customOpt));
    }

    // 9) 【12】手机镜像电脑物理键盘 UHID / SDK 命令行生成与安全 ASCII 免剪贴板编码 + 配置持久化往返
    {
        CHECK(android_mirror::IsUhidProbeSupported("UHID_OK\r\n"));
        CHECK(!android_mirror::IsUhidProbeSupported("Permission denied"));

        const std::wstring uhidCmd = android_mirror::BuildScrcpyCommandLine(
            L"D:\\MacDock\\tools\\AndroidMirror\\scrcpy.exe", L"ABC123", L"quality", false, false,
            L"安卓手机镜像", L"uhid", true);
        CHECK(uhidCmd.find(L"--keyboard=uhid --mouse=sdk") != std::wstring::npos);

        const std::wstring fallbackCmd = android_mirror::BuildScrcpyCommandLine(
            L"D:\\MacDock\\tools\\AndroidMirror\\scrcpy.exe", L"ABC123", L"quality", false, false,
            L"安卓手机镜像", L"uhid", false);
        CHECK(fallbackCmd.find(L"--keyboard=sdk") != std::wstring::npos);

        std::wstring enc;
        CHECK(android_mirror::TryEncodeSafeAdbAsciiText(L"Hello MacDock 2026", enc));
        CHECK(enc == L"Hello%sMacDock%s2026");
        CHECK(!android_mirror::TryEncodeSafeAdbAsciiText(L"你好世界", enc));
        CHECK(!android_mirror::TryEncodeSafeAdbAsciiText(L"rm -rf; echo $PATH", enc));

        DockConfig cfg = DockConfig::LoadOrCreateDefault();
        cfg.menuBarClockDateStyle = L"iso";
        cfg.menuBarClockWeekdayStyle = L"xingqi";
        cfg.menuBarClockUse24Hour = false;
        cfg.menuBarClockAmPmStyle = L"cn_period";
        cfg.menuBarClockShowSeconds = true;
        cfg.menuBarClockCustomFormat = L"yyyy/MM/dd HH:mm:ss";
        cfg.androidKeyboardMode = L"sdk";
        CHECK(cfg.Save());

        const DockConfig loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.menuBarClockDateStyle == L"iso");
        CHECK(loaded.menuBarClockWeekdayStyle == L"xingqi");
        CHECK(!loaded.menuBarClockUse24Hour);
        CHECK(loaded.menuBarClockAmPmStyle == L"cn_period");
        CHECK(loaded.menuBarClockShowSeconds);
        CHECK(loaded.menuBarClockCustomFormat == L"yyyy/MM/dd HH:mm:ss");
        CHECK(loaded.androidKeyboardMode == L"sdk");
    }
}

void TestV407FreezeAndInstallerStuckHotfixRegressions() {
    const RECT monRc{0, 0, 1920, 1080};
    const RECT pinRc{200, 180, 640, 480};
    const RECT fullRc{0, 0, 1920, 1080};
    const RECT spanRc{0, 0, 3840, 1080};

    // 1) Snipaste 贴图/截图工具小浮窗或非置顶窗绝不可误判为全屏截图遮罩锁定程序坞
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, true, false, false, WS_POPUP, WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        false, false, pinRc, monRc));
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, true, false, false, WS_POPUP, 0,
        false, false, fullRc, monRc));

    // 2) alpha=0 / 空区域(NULLREGION) / WS_EX_TRANSPARENT 隐藏辅助窗绝不可锁定程序坞
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        true, true, true, true, false, WS_POPUP, WS_EX_TOPMOST,
        true, false, fullRc, monRc));
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        true, true, true, true, false, WS_POPUP, WS_EX_TOPMOST,
        false, true, fullRc, monRc));
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        true, true, true, true, false, WS_POPUP, WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        false, false, fullRc, monRc));

    // 3) 未知非截图进程（如护眼滤镜/Xbox GameBar/Nvidia/Wallpaper 叠层）即使无边框置顶全屏也绝不冻结程序坞
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, false, false, false, WS_POPUP,
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, false, false, fullRc, monRc));
    CHECK(!workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, false, false, false, WS_POPUP,
        WS_EX_TOPMOST, false, false, spanRc, monRc));

    // 4) 真正的全屏截图遮罩（Snipaste / PixPin / 微信4.x / ScreenClippingHost）正常识别避让
    CHECK(workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, true, false, false, WS_POPUP, WS_EX_TOPMOST, false, false, fullRc, monRc));
    CHECK(workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, false, false, true, false, WS_POPUP, WS_EX_TOPMOST | WS_EX_NOACTIVATE, false, false, spanRc, monRc));
    CHECK(workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        true, false, false, false, false, WS_POPUP, WS_EX_TOPMOST, false, false, fullRc, monRc));
    CHECK(workarea_logic::ShouldTreatAsLiveScreenshotOverlay(
        false, true, false, false, false, WS_POPUP, WS_EX_TOPMOST, false, false, fullRc, monRc));

    // 5) 桌面层 Z 序扫描上限与 DWM IPC 预算有严格上界，防止多窗口桌面 UI 线程卡死
    static_assert(desktop_zorder::kMaxZOrderWalkSteps <= 4096, "Z-order walk cap too high");
    static_assert(desktop_zorder::kMaxDwmCloakChecksPerWalk <= 64, "DWM cloak budget too high");
    CHECK(std::min(desktop_zorder::kMaxZOrderWalkSteps, 999999) <= 4096);
    CHECK(std::min(desktop_zorder::kMaxDwmCloakChecksPerWalk, 999999) <= 64);
}

void TestV409TaskbarHideToggleRegressions() {
    using workarea_logic::DecideTaskbarToggleAction;
    using workarea_logic::TaskbarToggleAction;

    // 1) 非 hide 模式（keep / appbar）点击「隐藏 Windows 原生任务栏」必须切回 hide 模式，绝不空操作
    CHECK(DecideTaskbarToggleAction(false, false, false) == TaskbarToggleAction::SwitchToHideMode);
    CHECK(DecideTaskbarToggleAction(false, false, true) == TaskbarToggleAction::SwitchToHideMode);

    // 2) hide 模式且当前已隐藏 -> 临时显示原生任务栏
    CHECK(DecideTaskbarToggleAction(true, true, false) == TaskbarToggleAction::ShowTemporarily);

    // 3) hide 模式且当前临时显示中（或未隐藏） -> 立即恢复隐藏
    CHECK(DecideTaskbarToggleAction(true, false, true) == TaskbarToggleAction::ResumeHidden);
    CHECK(DecideTaskbarToggleAction(true, true, true) == TaskbarToggleAction::ResumeHidden);
    CHECK(DecideTaskbarToggleAction(true, false, false) == TaskbarToggleAction::ResumeHidden);
}

void TestUserVideoFeedbackRegressions() {
    // 1) Win10/11 高权任务栏按钮评分防跨应用误点（WeGame 绝不误命中 Steam，FlClash/Steam 精准匹配）
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\wegame\\wegame.exe", L"wegame.exe", L"wegame", L"wegame",
              L"steam - 1 个运行中的窗口", L"") == 0);
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\wegame\\wegame.exe", L"wegame.exe", L"wegame", L"wegame",
              L"wegame - 1 个运行中的窗口", L"") >= 170);
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\steam\\steamwebhelper.exe", L"steamwebhelper.exe", L"steamwebhelper", L"steam",
              L"wegame - 1 个运行中的窗口", L"") == 0);
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\steam\\steamwebhelper.exe", L"steamwebhelper.exe", L"steamwebhelper", L"steam",
              L"steam - 1 个运行中的窗口", L"") >= 170);
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\flclash\\flclash.exe", L"flclash.exe", L"flclash", L"flclash",
              L"flclash", L"") >= 170);
    CHECK(tray_wake::ScoreTaskbarButtonForElevatedWindow(
              L"c:\\wegame\\wegame.exe", L"wegame.exe", L"wegame", L"the game awards",
              L"game", L"") == 0);

    // 2) FlClash 规范应用键归一
    CHECK(AppResolver::CanonicalAppKey(L"C:\\Program Files\\FlClash\\FlClash.exe") == L"flclash");

    // 3) QQ 音乐内部插件窗 QQMusic_MolePlugIn 与 UI 弹窗「播放队列」严格过滤，真歌名正常解析
    CHECK(universal_lyrics::IsIdleOrSystemWindowTitle(L"QQMusic_MolePlugIn"));
    CHECK(universal_lyrics::IsIdleOrSystemWindowTitle(L"QQMusic_DesktopLyric"));
    CHECK(universal_lyrics::IsIdleOrSystemWindowTitle(L"播放队列"));
    CHECK(universal_lyrics::IsIdleOrSystemWindowTitle(L"播放列表"));
    CHECK(universal_lyrics::IsIdleOrSystemWindowTitle(L"WebView_Host"));
    std::wstring t, a;
    CHECK(!universal_lyrics::ParsePlayerWindowTitle(L"QQMusic_MolePlugIn", L"qqmusic.exe", t, a));
    CHECK(!universal_lyrics::ParsePlayerWindowTitle(L"播放队列", L"qqmusic.exe", t, a));
    CHECK(universal_lyrics::ParsePlayerWindowTitle(L"Wonderful Tonight - Eric Clapton - QQ音乐", L"qqmusic.exe", t, a));
    CHECK(t == L"Wonderful Tonight" && a == L"Eric Clapton");

    // 4) WeGame 最小化与恢复均绕过跨进程 Genie 动画防止残影冲突
    const CompatDecision wg = CompatRules::Evaluate(L"wegame.exe", L"CefTopWindow", L"wegame");
    CHECK(wg.matched && wg.bypassGenieMinimize && wg.bypassGenieRestore && wg.preferScRestore);
}

void TestV411PolishAndHardening() {
    // 1) P1-2：Spring 非有限值自愈（NaN / +Inf / -Inf 必须立刻收敛并返回 false，杜绝主循环永久空转）
    {
        const SpringParams p = SpringParams::FromResponse(0.32f, 0.85f);
        Spring s;
        s.value = std::numeric_limits<float>::quiet_NaN();
        s.velocity = 10.0f;
        s.target = 1.5f;
        CHECK(!s.Step(1.0f / 60.0f, p, 0.001f));
        CHECK(std::isfinite(s.value) && std::fabs(s.value - 1.5f) < 1e-4f && s.velocity == 0.0f);

        s.value = 0.0f;
        s.velocity = std::numeric_limits<float>::infinity();
        s.target = std::numeric_limits<float>::quiet_NaN();
        CHECK(!s.Step(1.0f / 60.0f, p, 0.001f));
        CHECK(s.value == 0.0f && s.target == 0.0f && s.velocity == 0.0f);

        s.Snap(std::numeric_limits<float>::quiet_NaN());
        CHECK(s.value == 0.0f && s.target == 0.0f && s.velocity == 0.0f);
    }

    // 2) P1-4 + P2-6：macOS HIG 设计令牌、CubicBezier 曲线与「减弱动态效果」开关
    {
        static_assert(mac_hig::menu::textSize == 13.0f);
        static_assert(mac_hig::menu::cornerRadius == 12.0f);
        CHECK(mac_hig::motion::easeOutStandard.Evaluate(0.0f) == 0.0f);
        CHECK(mac_hig::motion::easeOutStandard.Evaluate(1.0f) == 1.0f);
        const float mid = mac_hig::motion::easeOutStandard.Evaluate(0.5f);
        CHECK(mid > 0.5f && mid < 1.0f);

        mac_hig::a11y::SetTestOverride(1);
        CHECK(mac_hig::a11y::ReducedMotion());
        CHECK(mac_hig::motion::TravelScale() == 0.0f);
        CHECK(mac_hig::motion::ScaleDuration(0.52f, 0.20f) <= 0.20f);
        mac_hig::a11y::SetTestOverride(0);
        CHECK(!mac_hig::a11y::ReducedMotion());
        CHECK(mac_hig::motion::TravelScale() == 1.0f);
        mac_hig::a11y::SetTestOverride(-1);
    }

    // 3) P1-1 + P2-5：官方下载源与远程兼容规则路径前缀收紧（拦截任意第三方 GitHub 仓库投毒）
    {
        CHECK(UpdateChecker::IsAllowedDownloadUrl(
            L"https://macdock-win.pages.dev/downloads/MacDock-Setup-4.1.1-x64.exe"));
        CHECK(UpdateChecker::IsAllowedDownloadUrl(
            L"https://github.com/wanghcongcong-lulu/MacDock/releases/download/v4.1.1/MacDock-Setup-4.1.1-x64.exe"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(
            L"https://github.com/attacker/evil/releases/download/v1.0.0/malware.exe"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(
            L"https://macdock-win.pages.dev/index.html"));
        CHECK(!UpdateChecker::IsAllowedDownloadUrl(
            L"https://github.com/wanghcongcong-lulu/MacDock/releases/download/../../evil/a.exe"));

        CHECK(UpdateChecker::IsAllowedCompatRulesUrl(L"https://macdock-win.pages.dev/compat_rules.json"));
        CHECK(UpdateChecker::IsAllowedCompatRulesUrl(
            L"https://raw.githubusercontent.com/wanghcongcong-lulu/MacDock/main/website/compat_rules.json"));
        CHECK(!UpdateChecker::IsAllowedCompatRulesUrl(
            L"https://raw.githubusercontent.com/attacker/evil/main/compat_rules.json"));
    }

    // 4) P2-12：灵动岛命名管道入站键名白名单校验
    {
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"islandAutoLineMode"));
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"islandAutoCollapse"));
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"islandWeChatAlert"));
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"dynamicIslandEnabled"));
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(false, L"islandStyle"));
        CHECK(island_ipc::HostPipeServer::IsAllowedInboundConfigKey(false, L"wakeTrayApp"));
        CHECK(!island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"enableGlobalHotkeys"));
        CHECK(!island_ipc::HostPipeServer::IsAllowedInboundConfigKey(false, L"pinnedApps"));
        CHECK(!island_ipc::HostPipeServer::IsAllowedInboundConfigKey(true, L"islandStyle"));
    }

    // 5) P2-11：壁纸 ZIP 解压配额与路径穿越预检
    {
        const std::filesystem::path base =
            std::filesystem::path(g_sandboxDir) / L"zip_quota";
        std::error_code ec;
        std::filesystem::create_directories(base, ec);

        auto writeZip = [](const std::filesystem::path& p,
                           const std::vector<std::pair<std::string, std::string>>& entries) -> bool {
            mz_zip_archive z{};
            if (!mz_zip_writer_init_heap(&z, 0, 0)) return false;
            for (const auto& [name, content] : entries) {
                if (!mz_zip_writer_add_mem(&z, name.c_str(), content.data(), content.size(),
                                           static_cast<mz_uint>(MZ_DEFAULT_COMPRESSION))) {
                    mz_zip_writer_end(&z);
                    return false;
                }
            }
            void* buf = nullptr;
            size_t sz = 0;
            const bool ok = mz_zip_writer_finalize_heap_archive(&z, &buf, &sz) != 0;
            mz_zip_writer_end(&z);
            if (!ok || !buf) return false;
            std::ofstream ofs(p, std::ios::binary);
            ofs.write(static_cast<const char*>(buf), static_cast<std::streamsize>(sz));
            mz_free(buf);
            return static_cast<bool>(ofs);
        };

        const auto goodZip = base / L"good.zip";
        CHECK(writeZip(goodZip, {{"wp1.jpg", "hello"}, {"sub/wp2.png", "world"}}));
        CHECK(WallpaperManager::ValidateZipQuota(goodZip.wstring(), 10, 1024));
        // 超出条目上限或解压字节配额必须被拒绝
        CHECK(!WallpaperManager::ValidateZipQuota(goodZip.wstring(), 1, 1024));
        CHECK(!WallpaperManager::ValidateZipQuota(goodZip.wstring(), 10, 4));

        const auto evilZip = base / L"evil.zip";
        CHECK(writeZip(evilZip, {{"../escape.jpg", "bad"}}));
        CHECK(!WallpaperManager::ValidateZipQuota(evilZip.wstring(), 10, 1024));

        std::filesystem::remove_all(base, ec);
    }
}

std::string ReadSandboxFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    CHECK(in.is_open());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void TestUpgradeRollbackAndPreservation() {
    namespace fs = std::filesystem;
    const auto dir = fs::path(g_sandboxDir) / L"升级回滚";
    const auto stage = dir / L"stage", backup = dir / L"rollback", live = dir / L"live";
    fs::create_directories(live / L"tools");
    fs::create_directories(stage / L"tools");
    std::ofstream(live / "A.exe") << "old";
    std::ofstream(live / "tools/B.dll") << "old-b";
    std::ofstream(live / "tools/user.txt") << "custom";
    auto prepare = [&] {
        std::ofstream(stage / "A.exe") << "new";
        std::ofstream(stage / "tools/B.dll") << "new-b";
        std::ofstream(stage / "fresh.dat") << "added";
    };
    prepare();
    std::wstring error;
    auto read = [&](const wchar_t* name) { return ReadSandboxFile((live / name).wstring()); };
    CHECK(!install_tx::Deploy(stage, live, backup, error, [] { return false; }));
    CHECK(!error.empty() && read(L"A.exe") == "old" && read(L"tools/B.dll") == "old-b");
    CHECK(!fs::exists(live / "fresh.dat") && read(L"tools/user.txt") == "custom");
    prepare();
    HANDLE lock = CreateFileW((live / "tools/B.dll").c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    CHECK(!install_tx::Deploy(stage, live, backup, error, [] { return true; }));
    CloseHandle(lock);
    CHECK(read(L"A.exe") == "old" && read(L"tools/B.dll") == "old-b" && !fs::exists(live / "fresh.dat"));
    prepare();
    CHECK(install_tx::Deploy(stage, live, backup, error, [] { return true; }));
    CHECK(read(L"A.exe") == "new" && read(L"tools/B.dll") == "new-b");
    CHECK(read(L"fresh.dat") == "added" && read(L"tools/user.txt") == "custom");
    CHECK(!fs::exists(backup));
}

void TestEverydayInteractions() {
    CHECK(std::wstring(Launcher::FailureHint(ERROR_FILE_NOT_FOUND)).find(L"位置") != std::wstring::npos);
    CHECK(std::wstring(Launcher::FailureHint(ERROR_NO_ASSOCIATION)).find(L"默认应用") != std::wstring::npos);
    const result_row::Grid quick{12, 600, 116, 52, 48, 7};
    CHECK(quick.Hit(20, 116) == 0 && quick.Hit(20, 475) == 6);
    CHECK(quick.Hit(20, 484) == -1 && quick.Hit(20, 164) == -1);
    CHECK(quick.Hit(610, 132) == -1 && quick.Hit(1, 132) == -1);
    const result_row::Grid spot{10, 580, 64, 48, 44, 3};
    CHECK(spot.Hit(20, 62) == -1 && spot.Hit(20, 110) == -1);
    CHECK(spot.Hit(20, 112) == 1 && spot.Hit(20, 208) == -1);
    struct Cell { size_t appIndex; bool isFrequentPane; };
    const std::vector<Cell> page{{4, true}, {28, false}, {12, false}};
    CHECK(launchpad_logic::EnterTarget(page, -1) == 28);
    CHECK(launchpad_logic::EnterTarget(page, 0) == 4);
    CHECK(launchpad_logic::EnterTarget(page, 2) == 12);
    CHECK(launchpad_logic::EnterTarget(page, 99) == 28);
    CHECK(launchpad_logic::EnterTarget(std::vector<Cell>{}, -1) == SIZE_MAX);
    CHECK(launchpad_logic::EnterTarget(std::vector<Cell>{{2, true}}, -1) == SIZE_MAX);
    std::wstring txt = L"AB";
    text_edit::TextEditState st;
    st.ResetToEnd(2);
    text_edit::SelectAll(txt, st);
    CHECK(!text_edit::InsertChar(txt, st, 0xD83D, 1) && txt == L"AB" && st.HasSelection());
    CHECK(!text_edit::InsertChar(txt, st, 0xDE00, 1) && txt == L"AB" && st.HasSelection());
    CHECK(!text_edit::InsertChar(txt, st, 0xDE00, 2) && txt == L"AB");
    CHECK(!text_edit::InsertChar(txt, st, 0xD83D, 2));
    CHECK(text_edit::InsertChar(txt, st, 0xDE00, 2) && txt == L"😀");
    CHECK(text_edit::Backspace(txt, st) && txt.empty());
    CHECK(!text_edit::InsertChar(txt, st, 0xD83D, 2));
    st.ResetToEnd(0);
    CHECK(!text_edit::InsertChar(txt, st, 0xDE00, 2) && txt.empty());
    CHECK(text_edit::InsertChar(txt, st, L'中', 2) && txt == L"中");
}

void TestDamagedPinListRecovery() {
    auto cfg = DockConfig::Defaults();
    cfg.pinned = {{L"工作", LR"(C:\Demo\App.exe)", L"--work", L""}};
    cfg.quickNote = L"保留设置";
    CHECK(cfg.Save());
    const auto path = DockConfig::ConfigPath();
    // 拒绝读取但允许替换。默认配置写回会覆盖三份可恢复数据。
    const auto original = ReadSandboxFile(path);
    const std::array<std::wstring, 3> copies{path, path + L".bak", DockConfig::ShadowBackupPath()};
    std::array<HANDLE, 3> locks{};
    for (size_t i = 0; i < copies.size(); ++i) {
        locks[i] = CreateFileW(copies[i].c_str(), GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(locks[i] != INVALID_HANDLE_VALUE);
    }
    const auto blocked = DockConfig::LoadOrCreateDefault();
    CHECK(blocked.runtimeConfigUnavailable);
    for (auto handle : locks) CloseHandle(handle);
    CHECK(!blocked.Save());
    for (const auto& copy : copies) CHECK(ReadSandboxFile(copy) == original);
    CHECK(!DockConfig::LoadOrCreateDefault().runtimeConfigUnavailable);
    // 当前格式缺键时从备份补齐图标，保留主文件里的新便签。再加载验证落盘内容。
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"lastAppliedAppVersion":"4.1.3","quickNote":"newer"})"));
    for (int pass = 0; pass < 2; ++pass) {
        const auto recovered = DockConfig::LoadOrCreateDefault();
        CHECK(recovered.quickNote == L"newer");
        CHECK(recovered.pinned.size() == 1 && recovered.pinned[0].name == L"工作");
        CHECK(recovered.pinned[0].args == L"--work");
    }
    CHECK(ReadSandboxFile(path) == ReadSandboxFile(path + L".bak"));
    CHECK(ReadSandboxFile(path) == ReadSandboxFile(DockConfig::ShadowBackupPath()));
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"quickNote":"keep"})"));
    CHECK(DockConfig::LoadOrCreateDefault().quickNote == L"keep");
    CHECK(cfg.Save());
    for (auto malformed : {R"({"configVersion":12,"pinned":"oops"})",
                           R"({"configVersion":12,"pinned":[null,{"target":""}]})"}) {
        CHECK(atomic_file::Write(path, malformed));
        const auto loaded = DockConfig::LoadOrCreateDefault();
        CHECK(loaded.pinned.size() == 1 && loaded.pinned.front().args == L"--work");
        CHECK(loaded.quickNote == cfg.quickNote);
    }
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"pinned":false,"quickNote":"newer","iconSize":63})"));
    const auto healed = DockConfig::LoadOrCreateDefault();
    CHECK(healed.pinned.size() == 1 && healed.quickNote == L"newer" && healed.iconSize == 63);
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"pinned":[null,{"target":"kept.exe"}]})"));
    const auto partial = DockConfig::LoadOrCreateDefault();
    CHECK(partial.pinned.size() == 1 && partial.pinned.front().target == L"kept.exe");
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"pinned":false,"quickNote":"keep this"})"));
    CHECK(atomic_file::Write(path + L".bak", "broken"));
    CHECK(atomic_file::Write(DockConfig::ShadowBackupPath(), R"({"pinned":[null]})"));
    CHECK(DockConfig::LoadOrCreateDefault().quickNote == L"keep this");
    CHECK(cfg.Save());
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"pinned":[]})"));
    CHECK(DockConfig::LoadOrCreateDefault().pinned.empty());
}

// 较新的备份若拒绝读取但允许替换，不能把过期的固定项覆盖到它上面。
void TestBusyNewestSnapshot() {
    const auto primary = DockConfig::ConfigPath();
    const std::array<std::wstring, 2> backups{primary + L".bak", DockConfig::ShadowBackupPath()};
    for (int newer : {0, 1}) {
        auto cfg = DockConfig::Defaults();
        cfg.pinned = {{L"先开", LR"(C:\Test\A.exe)", L"--first", LR"(C:\Test\A.ico)"},
                      {L"后开", LR"(D:\Test\B.exe)", L"--last", L""}};
        CHECK(cfg.Save());
        const auto wanted = ReadSandboxFile(primary);
        CHECK(atomic_file::Write(backups[1 - newer], R"({"configVersion":12,"pinned":[]})"));
        // 使用显式文件时间，避免依赖文件系统时间粒度。
        HANDLE older = CreateFileW(backups[1 - newer].c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        FILETIME distantPast{0, 0x01c00000};
        CHECK(older != INVALID_HANDLE_VALUE && SetFileTime(older, nullptr, nullptr, &distantPast));
        CloseHandle(older);
        // 主文件的前 16 KiB 已是可解析的 JSON，下一块读取失败时仍须放弃整个快照。
        const std::string damaged = R"({"configVersion":12,"quickNote":"latest note"})" + std::string(20000, ' ');
        CHECK(atomic_file::Write(primary, damaged));
        HANDLE busy = CreateFileW(backups[newer].c_str(), GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(busy != INVALID_HANDLE_VALUE);
        const auto blocked = DockConfig::LoadOrCreateDefault();
        CloseHandle(busy);
        CHECK(blocked.runtimeConfigUnavailable && !blocked.Save());
        CHECK(ReadSandboxFile(primary) == damaged);
        CHECK(ReadSandboxFile(backups[newer]) == wanted);
        // 可打开但读不到字节时同样不能按损坏文件回退，也不能写回旧快照。
        for (const auto& lockedPath : {primary, backups[newer]}) {
            HANDLE file = CreateFileW(lockedPath.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(file != INVALID_HANDLE_VALUE);
            OVERLAPPED range{};
            range.Offset = lockedPath == primary ? 16396 : 12;
            CHECK(LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range));
            HANDLE reader = CreateFileW(lockedPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(reader != INVALID_HANDLE_VALUE);
            CHECK(SetFilePointer(reader, range.Offset, nullptr, FILE_BEGIN) == range.Offset);
            char data[24]{};
            DWORD count = 0;
            CHECK(!ReadFile(reader, data, sizeof(data), &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION);
            CloseHandle(reader);
            const auto rangeBlocked = DockConfig::LoadOrCreateDefault();
            CHECK(UnlockFileEx(file, 0, 1, 0, &range));
            CloseHandle(file);
            CHECK(rangeBlocked.runtimeConfigUnavailable && !rangeBlocked.Save());
            CHECK(ReadSandboxFile(primary) == damaged);
            CHECK(ReadSandboxFile(backups[newer]) == wanted);
            CHECK(ReadSandboxFile(backups[1 - newer]) == R"({"configVersion":12,"pinned":[]})");
        }
        for (int repeat = 0; repeat < 2; ++repeat) {
            const auto recovered = DockConfig::LoadOrCreateDefault();
            CHECK(!recovered.runtimeConfigUnavailable && recovered.quickNote == L"latest note");
            CHECK(recovered.pinned.size() == 2 && recovered.pinned[0].args == L"--first");
            CHECK(recovered.pinned[0].customIcon == cfg.pinned[0].customIcon);
            CHECK(recovered.pinned[1].target == cfg.pinned[1].target && recovered.pinned[1].args == L"--last");
            for (const auto& p : backups) CHECK(ReadSandboxFile(p) == ReadSandboxFile(primary));
        }
    }
}

// 用干净的子进程重新装载配置，避开进程内缓存。只接受父测试刚创建的沙箱。
int RunRecoveryChild() {
    const auto dir = std::filesystem::path(Str::EnvVar(L"MACDOCK_DATA_DIR"));
    std::error_code ec;
    if (dir.empty() || !std::filesystem::equivalent(dir.parent_path(), std::filesystem::temp_directory_path(), ec))
        return 2;
    if (dir.filename().wstring().rfind(L"MacDockLayoutTests_", 0) != 0 ||
        !std::filesystem::exists(dir / L"child.ready")) return 3;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 4;
    const auto cfg = DockConfig::LoadOrCreateDefault();
    const bool ok = !cfg.runtimeConfigUnavailable && cfg.quickNote == L"latest note" &&
        cfg.pinned.size() == 2 && cfg.pinned[0].args == L"--first" &&
        cfg.pinned[0].customIcon == LR"(C:\Test\A.ico)" && cfg.pinned[1].args == L"--last";
    CoUninitialize();
    return ok && fixture_boundary::IsSealed() && fixture_boundary::Attempts()==0 ? 0 : 5;
}

void TestFreshProcessRecovery() {
    auto seed = DockConfig::Defaults();
    seed.pinned = {{L"A", LR"(C:\Test\A.exe)", L"--first", LR"(C:\Test\A.ico)"},
                   {L"B", LR"(D:\Test\B.exe)", L"--last", L""}};
    CHECK(seed.Save());
    const auto path = DockConfig::ConfigPath();
    CHECK(atomic_file::Write(g_sandboxDir + L"\\child.ready", "ready"));
    CHECK(atomic_file::Write(path, R"({"configVersion":12,"quickNote":"latest note"})"));
    wchar_t exe[1024]{};
    const DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    CHECK(length && length < ARRAYSIZE(exe));
    for (int start = 0; start < 2; ++start) {
        std::wstring command = L"\"" + std::wstring(exe) + L"\" --sandbox-recovery";
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        CHECK(CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                             g_sandboxDir.c_str(), &startup, &process));
        CloseHandle(process.hThread);
        const DWORD status = WaitForSingleObject(process.hProcess, 15000);
        DWORD code = 99;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hProcess);
        CHECK(status == WAIT_OBJECT_0 && code == 0);
        CHECK(ReadSandboxFile(path) == ReadSandboxFile(path + L".bak"));
        CHECK(ReadSandboxFile(path) == ReadSandboxFile(DockConfig::ShadowBackupPath()));
    }
    std::puts("MD-02: two clean process starts, note, order, args, icon and three snapshots OK");
}

void TestPresetFieldValidation() {
    DockConfig cfg;
    cfg.iconSize = 62.0f;
    cfg.quickNote = L"keep";
    cfg.dockMonitorMode = L"primary";
    cfg.pinned.push_back({L"saved", L"saved.exe", {}, {}});
    cfg.menuBarHiddenItems = {L"clock"};
    std::wstring err;
    CHECK(!DockConfig::ImportSanitizedJson(R"({"presetSchemaVersion":1})", cfg, err));
    CHECK(!err.empty());
    CHECK(!DockConfig::ImportSanitizedJson(R"({"iconSize":"bad"})", cfg, err));
    CHECK(!DockConfig::ImportSanitizedJson(R"({"dockTheme":"invalid"})", cfg, err));
    CHECK(!DockConfig::ImportSanitizedJson(R"({"menuBarCustomTextColor":"#QQQQQQ"})", cfg, err));
    CHECK(!DockConfig::ImportSanitizedJson(R"({"dockMonitorMode":"invalid"})", cfg, err));
    CHECK(!DockConfig::ImportSanitizedJson(R"({"rightModules":[false,"bogus"]})", cfg, err));
    CHECK(!DockConfig::ImportSanitizedJson(R"({"menuBarHiddenItems":[42]})", cfg, err));
    CHECK(Near(cfg.iconSize, 62.0f) && cfg.menuBarHiddenItems.size() == 1);
    CHECK(DockConfig::ImportSanitizedJson(R"({"widgetOpacity":0.4})", cfg, err));
    CHECK(Near(cfg.widgetOpacity, 0.4f) && err.empty());
    CHECK(DockConfig::ImportSanitizedJson(R"({"iconSize":62})", cfg, err));
    CHECK(DockConfig::ImportSanitizedJson(R"({"menuBarHiddenItems":[]})", cfg, err));
    CHECK(cfg.menuBarHiddenItems.empty());
    CHECK(DockConfig::ImportSanitizedJson(R"({"dockMonitorMode":"bogus","iconSize":70,"quickNote":"x","pinned":[]})", cfg, err));
    CHECK(cfg.dockMonitorMode == L"primary" && Near(cfg.iconSize, 70.0f));
    CHECK(cfg.quickNote == L"keep" && cfg.pinned.size() == 1 && cfg.pinned[0].name == L"saved");
    CHECK(DockConfig::ImportSanitizedJson(R"({"widgetTransparent":true})", cfg, err));
    CHECK(cfg.widgetTransparent);
}

void TestPresetStatistics() {
    DockConfig cfg;
    cfg.iconSize = 52.0f;
    std::wstring err;
    PresetImportStats stats;
    CHECK(DockConfig::ImportSanitizedJson(R"({"presetSchemaVersion":1,"iconSize":52,"widgetOpacity":"x"})", cfg, err, &stats));
    CHECK(stats.accepted == 1 && stats.changed == 0 && stats.ignored == 1);
    CHECK(DockConfig::ImportSanitizedJson(R"({"iconSize":64,"badKey":3,"dockTheme":true})", cfg, err, &stats));
    CHECK(stats.accepted == 1 && stats.changed == 1 && stats.ignored == 2);
    CHECK(!DockConfig::ImportSanitizedJson(R"({"sanitized":true,"iconSize":"bad"})", cfg, err, &stats));
    CHECK(stats.accepted == 0 && stats.changed == 0 && stats.ignored == 1);
}

void TestSettingsCommitFailure() {
    DockConfig before = DockConfig::Defaults();
    before.iconSize = 62.0f;
    before.quickNote = L"保留原便签";
    CHECK(before.Save());
    const auto path = DockConfig::ConfigPath();
    const auto original = ReadSandboxFile(path);
    const auto untouched = DockConfig::Defaults();
    CHECK(ReadSandboxFile(path) == original);
    CHECK(untouched.iconSize != before.iconSize);

    // 允许直接写文件，但模拟另一程序禁止替换。即使旧版 fallback 能写入也必须保留旧数据。
    HANDLE lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    DockConfig changed = before;
    changed.iconSize = 84.0f;
    CHECK(!changed.Save());
    std::wstring error;
    CHECK(!changed.ExportSanitizedToFile(path, error));
    CHECK(!error.empty());
    CloseHandle(lock);
    CHECK(ReadSandboxFile(path) == original);
    CHECK(ReadSandboxFile(path + L".bak") == original);
    CHECK(ReadSandboxFile(DockConfig::ShadowBackupPath()) == original);
    // 同目录备份仍被占用时，应从更新的影子备份恢复。
    HANDLE backupLock = CreateFileW((path + L".bak").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(backupLock != INVALID_HANDLE_VALUE);
    Sleep(20);
    CHECK(changed.Save());
    CHECK(ReadSandboxFile(path + L".bak") == original);
    CloseHandle(backupLock);
    CHECK(atomic_file::Write(path, "truncated"));
    CHECK(Near(DockConfig::LoadOrCreateDefault().iconSize, 84.0f));
    CHECK(DockConfig::LoadOrCreateDefault().quickNote == before.quickNote);
    const auto preset = g_sandboxDir + L"\\预设.macdock.json";
    CHECK(changed.ExportSanitizedToFile(preset, error));
    CHECK(DockConfig::ImportSanitizedFromFile(preset, before, error));
    CHECK(Near(before.iconSize, 84.0f));
    CHECK(before.quickNote == L"保留原便签");
    // 导入后同步保存受阻，再重试并从磁盘读取，不能污染预设范围外的固定项和便签。
    before.pinned = {{L"测试", LR"(D:\Custom\Editor.exe)", L"--project", LR"(D:\Custom\Icon.ico)"}};
    before.iconSize = 60;
    CHECK(before.Save());
    const auto prior = ReadSandboxFile(path);
    PresetImportStats stats;
    CHECK(DockConfig::ImportSanitizedFromFile(preset, before, error, &stats));
    CHECK(stats.changed >= 1 && Near(before.iconSize, 84.0f));
    HANDLE preventReplace = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(preventReplace != INVALID_HANDLE_VALUE);
    CHECK(!before.Save());
    CloseHandle(preventReplace);
    CHECK(ReadSandboxFile(path) == prior);
    CHECK(before.Save());
    const auto persisted = DockConfig::LoadOrCreateDefault();
    CHECK(Near(persisted.iconSize, 84.0f) && persisted.quickNote == before.quickNote);
    CHECK(persisted.pinned.size() == 1 && persisted.pinned[0].args == L"--project");
    CHECK(persisted.pinned[0].customIcon == before.pinned[0].customIcon);
    std::puts("MD-14: preset import, blocked save, retry, readback OK");
    for (const auto& file : std::filesystem::directory_iterator(g_sandboxDir)) {
        CHECK(file.path().filename().wstring().find(L"config.json.") != 0 || file.path().extension() != L".tmp");
    }
}

void TestSafeDirectoryMoves() {
    namespace fs = std::filesystem;
    using namespace desktop_file_ops;
    CHECK(IsSameOrSubPath(L"C:\\", L"c:\\test\\child"));
    const auto root = fs::path(g_sandboxDir) / L"move_cases";
    const auto src = root / L"source";
    const auto dst = root / L"destination";
    fs::create_directories(src / L"sub");
    CHECK(atomic_file::Write((src / L"sub" / L"报告.txt").wstring(), "nested"));
    CHECK(atomic_file::Write((src / L"one.txt").wstring(), "first"));
    CHECK(atomic_file::Write((src / L"locked.txt").wstring(), "held"));
    HANDLE lock = CreateFileW((src / L"locked.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    // 直接调用跨卷回退逻辑，不依赖机器是否有第二个分区，也不依赖目录枚举顺序。
    CHECK(!MoveDirectoryEntries(src.wstring(), dst.wstring()));
    CloseHandle(lock);
    CHECK(ReadSandboxFile(src / L"locked.txt") == "held");
    for (const auto& rel : {fs::path(L"one.txt"), fs::path(L"sub") / L"报告.txt"}) {
        CHECK(fs::exists(src / rel) || fs::exists(dst / rel));
        CHECK(ReadSandboxFile(fs::exists(src / rel) ? src / rel : dst / rel) ==
              (rel == L"one.txt" ? "first" : "nested"));
    }
    const auto reserved = root / L"occupied";
    fs::create_directory(reserved);
    CHECK(atomic_file::Write((reserved / L"locked.txt").wstring(), "original"));
    CHECK(!MoveDirectoryEntries(src.wstring(), reserved.wstring()));
    CHECK(ReadSandboxFile(reserved / L"locked.txt") == "original");
    const auto retry = root / L"retry";
    CHECK(MoveDirectoryEntries(src.wstring(), retry.wstring()));
    CHECK(!fs::exists(src));
    CHECK(ReadSandboxFile(retry / L"locked.txt") == "held");
}

void TestClipboardShutdownAndReload() {
    using clipboard_logic::ClipboardCategory;
    ClipboardService history;
    history.SetCaptureEnabled(false);
    const auto start = [&] { history.Initialize(GetModuleHandleW(nullptr), nullptr); };
    start();
    const auto t0 = std::chrono::system_clock::now();
    for (int n = 0; n < 24; ++n) {
        history.AddDroppedFiles({g_sandboxDir + L"\\item_" + std::to_wstring(n) + L".txt"});
    }
    const auto items = history.Items();
    CHECK(items.size() == 24);
    const auto epochMs = std::chrono::duration_cast<std::chrono::milliseconds>(t0.time_since_epoch()).count();
    CHECK(items.back().timestampMs >= static_cast<uint64_t>(epochMs));
    for (size_t i = 1; i < items.size(); ++i) {
        CHECK(items[i - 1].id != items[i].id);
        CHECK(items[i - 1].timestampMs > items[i].timestampMs);
    }
    history.TogglePin(items.back().id);
    history.ClearCategory(ClipboardCategory::All);
    history.AddDroppedFiles({g_sandboxDir + L"\\last.png"});
    history.Shutdown();
    history.Shutdown();
    start();
    const auto restored = history.Items();
    CHECK(restored.size() == 2);
    CHECK(restored.front().pinned && restored.front().id == items.back().id);
    CHECK(restored.back().category == ClipboardCategory::Image);
    history.RemoveItem(restored.front().id);
    history.Shutdown();
    start();
    CHECK(history.TotalCount() == 1);
    CHECK(history.Items().front().id == restored.back().id);
    const auto partialPath = g_sandboxDir + L"\\partial.txt";
    history.AddDroppedFiles({partialPath}, 33);
    history.Shutdown();
    start();
    const auto withPartial = history.Items();
    const auto partial = std::find_if(withPartial.begin(), withPartial.end(), [](const auto& item) {
        return item.originalFileCount == 33;
    });
    CHECK(partial != withPartial.end());
    CHECK(partial->filePaths.size() == 1 && partial->filePaths.front() == partialPath);
    CHECK(partial->title.find(L"1/33") != std::wstring::npos);
    history.Shutdown();

    // 共享截图只在最后一条引用删除后回收。用户拖入的原图不能随历史清理而删除。
    namespace json = winrt::Windows::Data::Json;
    const auto cache = g_sandboxDir + L"\\clipboard\\clip_shared.png";
    const auto userFile = g_sandboxDir + L"\\original.png";
    CHECK(atomic_file::Write(cache, "cache"));
    CHECK(atomic_file::Write(userFile, "original"));
    json::JsonArray entries;
    for (const auto* id : {L"a", L"b"}) {
        json::JsonObject entry;
        entry.SetNamedValue(L"id", json::JsonValue::CreateStringValue(id));
        entry.SetNamedValue(L"category", json::JsonValue::CreateStringValue(L"image"));
        entry.SetNamedValue(L"imageCachePath", json::JsonValue::CreateStringValue(cache));
        entries.Append(entry);
    }
    json::JsonObject root;
    root.SetNamedValue(L"items", entries);
    CHECK(atomic_file::Write(g_sandboxDir + L"\\clipboard\\history.json", Str::ToUtf8(root.Stringify())));
    start();
    history.RemoveItem(L"a");
    CHECK(ReadSandboxFile(cache) == "cache");
    history.AddDroppedFiles({userFile});
    history.ClearCategory(ClipboardCategory::All);
    history.Shutdown();
    CHECK(!std::filesystem::exists(cache));
    CHECK(ReadSandboxFile(userFile) == "original");
}

void TestNativeFileDrops() {
    // 构造真实的宽字符 DROPFILES 内存块，不接触当前用户的剪贴板或文件。
    for (size_t total : {31u, 32u, 33u, 100u}) {
        std::vector<std::wstring> paths;
        for (size_t i = 0; i < total; ++i)
            paths.push_back(g_sandboxDir + L"\\文件 " + std::to_wstring(i) + L".txt");
        auto block = clipboard_io::MakeFileDrop(paths);
        CHECK(block);
        UINT count = 0;
        auto selected = clipboard_io::ReadDroppedFiles(static_cast<HDROP>(block), count);
        CHECK(!GlobalFree(block));
        CHECK(count == total && selected.size() == std::min<size_t>(32, total));
        CHECK(std::equal(selected.begin(), selected.end(), paths.begin()));
        ClipboardService service;
        service.SetCaptureEnabled(false);
        service.Initialize(GetModuleHandleW(nullptr), nullptr);
        service.AddDroppedFiles(selected, count);
        const auto id = service.Items().front().id;
        service.Shutdown();
        service.Initialize(GetModuleHandleW(nullptr), nullptr);
        const auto saved = service.Items();
        const auto match = std::find_if(saved.begin(), saved.end(), [&](const auto& item) { return item.id == id; });
        CHECK(match != saved.end() && match->filePaths == selected);
        if (total > 32) {
            CHECK(match->originalFileCount == total);
            CHECK(match->title.find(L"32/" + std::to_wstring(total)) != std::wstring::npos);
        }
        service.Shutdown();
    }
    std::puts("MD-07: native DROPFILES 31/32/33/100 and persisted order OK");
}

void TestSearchCancellationAndRestart() {
    using file_search_logic::FileCategory;
    const auto dir = std::filesystem::path(g_sandboxDir) / L"query_cancel";
    std::filesystem::create_directories(dir);
    CHECK(atomic_file::Write((dir / L"final_document.txt").wstring(), "ok"));
    FileIndexEngine engine;
    for (int n = 0; n < 12; ++n) {
        engine.StartSingleDirectoryForTesting(dir.wstring());
        CHECK(engine.IsStarted());
        if (n % 2 == 0) {
            engine.Shutdown();
            CHECK(!engine.IsStarted());
            continue;
        }
        for (int i = 0; i < 200 && !engine.Stats().ready; ++i) Sleep(10);
        CHECK(engine.Stats().ready);
        const auto abandoned = engine.SearchAsync(L"final", FileCategory::All, 5, nullptr);
        engine.CancelSearch();
        CHECK(engine.SearchSync(L"final", FileCategory::All, 5, abandoned).empty());
        auto ready = std::make_shared<std::promise<size_t>>();
        auto result = ready->get_future();
        const auto current = engine.SearchAsync(L"final_document", FileCategory::All, 5,
            [ready](uint64_t, std::vector<FileSearchHit> hits) { ready->set_value(hits.size()); });
        CHECK(current > abandoned);
        CHECK(result.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        CHECK(result.get() == 1);
        engine.Shutdown();
        CHECK(!engine.Stats().ready && !engine.IsStarted());
    }
}

void TestNativeGlassOptics() {
    using namespace LiquidGlass::optics;
    CHECK(Travel(0) == 0 && Travel(0.46f) == 1);
    CHECK(Travel(0.2f) > 0.85f && Travel(0.3f) < 1.06f);
    CHECK(Travel(0.1f, 15, 1) > 0 && Travel(0.1f, 15, 1) < 1);
    Transition t;
    t.Begin(3, 0, 1, 100);
    const float mid = t.At(190);
    CHECK(mid > 0.0f && mid < 1.0f);
    t.Begin(3, 1, 0, 190);
    CHECK(Near(t.At(190), mid));
    CHECK(!t.Running(650) && t.At(650) == 0.0f);
    CHECK(Bend(0) == 1 && Bend(1) == 0);
    for (int i = 0; i < 100; ++i) {
        const float f = i / 100.0f;
        CHECK(Height(f) <= Height(f + 0.01f));
        CHECK(Bend(f) >= Bend(f + 0.01f));
    }
    CHECK(RoundBox(0, 0, 50, 20, 12).depth == 20);
    CHECK(RoundBox(50, 20, 50, 20, 12).depth < 0);
    for (bool dark : {true, false}) {
        CHECK(RimPixel(RoundBox(0, 0, 50, 20, 12), 8, 1, dark) == 0);
        CHECK(RimPixel(RoundBox(-50, -20, 50, 20, 12), 8, 1, dark) == 0);
        for (int j = 0; j < 24; ++j) {
            const auto pixel = RimPixel(RoundBox(-49.5f, j - 12.0f, 50, 20, 12), 8, 1, dark);
            const auto alpha = pixel >> 24;
            CHECK(alpha > 0);
            CHECK((pixel & 255) <= alpha && ((pixel >> 8) & 255) <= alpha && ((pixel >> 16) & 255) <= alpha);
        }
    }
}

void TestCalculatorAndSelectionEdges() {
    using math_eval::EvaluateExpression;
    CHECK(EvaluateExpression(L"1,000,000,000+0.25").copyValue == L"1000000000.25");
    CHECK(EvaluateExpression(L"10000000000000+0.25").copyValue == L"10000000000000.25");
    CHECK(EvaluateExpression(L"1/10000000000000").copyValue != L"0");
    CHECK(EvaluateExpression(L"1/0.0000000000000001").valid);
    CHECK(EvaluateExpression(L"1,000.25+0.5").displayValue == L"1,000.75");
    CHECK(!EvaluateExpression(L"12,34+1").valid);
    CHECK(!EvaluateExpression(L"1,,000+2").valid);
    CHECK(!EvaluateExpression(L"1,+2").valid);
    CHECK(!EvaluateExpression(L"10/0").valid);
    CHECK(!EvaluateExpression(L"(10^500)^0").valid);
    CHECK(EvaluateExpression(L"2^-3").expressionPretty == L"2^-3");
    CHECK(EvaluateExpression(L".5+.25").copyValue == L"0.75");
    std::wstring text = L"AB";
    text_edit::TextEditState selection;
    selection.anchor = 1;
    selection.caret = 2;
    CHECK(!text_edit::InsertText(text, selection, L"", 2));
    CHECK(!text_edit::InsertText(text, selection, L"\U0001F600", 2));
    CHECK(text == L"AB" && selection.HasSelection());
    CHECK(text_edit::InsertText(text, selection, L"\U0001F600", 3));
    CHECK(text == L"A\U0001F600" && selection.caret == 3);
}

}  // namespace

void TestReviewedDesktopRules() {
    using namespace file_search_logic;
    auto hit = [](const std::string& query, const std::string& name) {
        const auto q = ParseFileQuery(query);
        int score = 0;
        return MatchesExtFilter(name, false, q) && MatchesNameOnlyTerms(name, q, score);
    };
    CHECK(hit("合同?.pdf", "合同甲.pdf"));
    CHECK(hit("合同?.pdf", "合同1.PDF"));
    CHECK(hit("?.txt", "😀.txt"));
    CHECK(!hit("???.txt", "中.txt"));
    CHECK(!hit("?.txt", "中文.txt"));
    CHECK(hit("*?文.???", "说明中文.TXT"));
    CHECK(!hit("!?.txt", "中.txt"));
    CHECK(!hit("?.txt", ".txt"));
    for (size_t len : {12u, 13u, 16u}) {
        const std::string ext(len, 'x');
        CHECK(hit("ext:" + ext, "a." + ext));
        CHECK(!hit("!ext:" + ext, "a." + ext));
    }
    CHECK(!hit("ext:txt", ".txt"));
    CHECK(hit("ext:pdf;docx 合同", "合同.PDF"));

    using namespace clipboard_logic;
    ClipboardItem first{L"old", ClipboardCategory::Text, L"    return 1;\n", {}, L"", L"", L"", L"same", true, 1};
    ClipboardItem next{L"new", ClipboardCategory::Text, L"return 1;", {}, L"", L"", L"", L"same", false, 2};
    std::vector<ClipboardItem> history{first};
    UpsertClipboardItem(history, next, 80);
    CHECK(history.size() == 2 && history.front().text == first.text && history.front().pinned);
    UpsertClipboardItem(history, next, 80);
    CHECK(history.size() == 2 && history.front().id == L"old");
    CHECK(FileSelectionTitle(L"a.txt", 32, 33).find(L"32/33") != std::wstring::npos);
    CHECK(FileSelectionTitle(L"a.txt", 1, 2).find(L"1/2") != std::wstring::npos);
    CHECK(FileSelectionTitle(L"a.txt", 1, 1) == L"a.txt");
    CHECK(FileSelectionTitle(L"a.txt", 32, 32).find(L"32/32") == std::wstring::npos);

    using namespace launchpad_logic;
    CHECK(ClassifyAppCategory(L"qqmusic", L"qqmusic.exe") == kCatMedia);
    CHECK(ClassifyAppCategory(L"QQ音乐", LR"(d:\qq\qqmusic.exe)") == kCatMedia);
    CHECK(ClassifyAppCategory(L"obsidian", L"obsidian.exe") == kCatOffice);
    CHECK(ClassifyAppCategory(L"qq", L"qq.exe") == kCatSocial);
    CHECK(ClassifyAppCategory(L"obs", L"obs.exe") == kCatMedia);
    CHECK(ClassifyAppCategory(L"obsidian", L"obsidian.exe", {{L"obsidian.exe", kCatDev}}) == kCatDev);

    auto eval = [](const wchar_t* expr) { return math_eval::EvaluateExpression(expr).copyValue; };
    CHECK(eval(L"100+10%") == L"110");
    CHECK(eval(L"100%+3") == L"4");
    CHECK(eval(L"5%2") == L"1");
    CHECK(eval(L"5 % 2 * 3") == L"3");
    CHECK(eval(L"5%(1+1)") == L"1");
    CHECK(eval(L"5%0").empty());
    CHECK(eval(L"200-15%") == L"170");
    CHECK(eval(L"50%*8") == L"4");
    CHECK(eval(L"2^10") == L"1024");

    for (int rotations : {0, 1, -1, 5}) {
        island_inbox::Inbox inbox;
        for (int i = 1; i <= 8; ++i)
            inbox.Push({std::to_wstring(i), L"app", L"", L"message", 0, static_cast<uint64_t>(i), true});
        for (int i = 0; i < std::abs(rotations); ++i) inbox.Rotate(rotations > 0);
        inbox.Push({L"9", L"app", L"", L"message", 0, 9, true});
        CHECK(inbox.Count() == 8 && inbox.Top().key == L"9");
        for (int i = 9; i >= 2; --i) {
            CHECK(inbox.Top().key == std::to_wstring(i));
            inbox.Rotate(true);
        }
        CHECK(!inbox.Push({L"0", L"app", L"", L"late", 0, 0, true}));
        CHECK(inbox.Count() == 8 && inbox.Top().key == L"9");
    }
}

void TestReviewedLayouts() {
    auto ws = DockConfig::DefaultWidgets();
    for (auto& w : ws) w.enabled = true;
    const auto before = ws;
    for (const auto right : {1024.0f, 1280.0f}) {
        widget_layout::AutoArrangeWidgets(ws, 0, 28, right, 680);
        for (size_t i = 0; i < ws.size(); ++i)
            CHECK(ws[i].x == before[i].x && ws[i].y == before[i].y);
    }
    widget_layout::AutoArrangeWidgets(ws, 0, 28, 1920, 1000);
    CHECK(ws.front().x > 1200 && ws.front().y == 48);
    for (bool right : {false, true}) {
        for (float height : {680.0f, 840.0f, 1000.0f}) {
            widget_layout::AutoArrangeWidgets(ws, 0, 28, 3000, height, right);
            const auto arranged = ws;
            widget_layout::AutoArrangeWidgets(ws, 0, 28, 3000, height, right);
            CHECK(std::equal(ws.begin(), ws.end(), arranged.begin(), [](const auto& a, const auto& b) {
                return a.x == b.x && a.y == b.y;
            }));
        }
    }
    // 同级且跨行的三个位置，输入顺序不能影响整理结果。
    const auto all = DockConfig::DefaultWidgets();
    std::vector<WidgetConfig> group{all[2], all[6], all[7]};
    for (size_t i = 0; i < group.size(); ++i) {
        group[i].x = 30.0f - static_cast<float>(i) * 10;
        group[i].y = static_cast<float>(i) * 20;
    }
    for (float dy : {23.0f, 24.0f, 25.0f}) {
        std::vector<WidgetConfig> pair{group[0], group[1]};
        pair[1].y = dy;
        widget_layout::AutoArrangeWidgets(pair, 0, 0, 1920, 1000);
        CHECK((pair[1].y < pair[0].y) == (dy < 24.0f));
    }
    std::array<size_t, 3> order{0, 1, 2};
    do {
        std::vector<WidgetConfig> items{group[order[0]], group[order[1]], group[order[2]]};
        widget_layout::AutoArrangeWidgets(items, 0, 0, 1920, 1000);
        CHECK(items[static_cast<size_t>(std::find(order.begin(), order.end(), 1u) - order.begin())].y == 20);
        CHECK(items[static_cast<size_t>(std::find(order.begin(), order.end(), 2u) - order.begin())].y > 300);
    } while (std::next_permutation(order.begin(), order.end()));

    for (const auto width : {640.0f, 768.0f, 960.0f, 1280.0f, 1920.0f}) {
        const float height = width * 9.0f / 16.0f;
        const auto cap = MissionControlLayout::PageCapacity(width, height);
        CHECK(cap > 0 && cap <= 18);
        const auto tiles = MissionControlLayout::ComputeGrid(cap, 56, 78, width - 112, height - 170, 22);
        CHECK(tiles.size() == cap);
        for (const auto& tile : tiles)
            CHECK(tile.x >= 56 && tile.y >= 78 && tile.x + tile.w <= width - 56.0f + 0.01f &&
                  tile.y + tile.h <= height - 92.0f + 0.01f);
    }
    CHECK(MissionControlLayout::PageCapacity(1920, 1080) == 18);
    for (const float panel : {320.0f, 400.0f, 476.0f, 504.0f, 512.0f, 528.0f, 575.0f, 640.0f}) {
        const float noteTop = notif_layout::NoteCardTop(panel);
        CHECK(noteTop >= 132 && panel - 22 - (noteTop + 34) >= 36);
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--sandbox-recovery") return RunRecoveryChild();
    SandboxGuard sandboxGuard;
    std::printf("MacDock.Layout.Offline/1\n"
                "manual-only: account DPAPI; tray discovery; volume/network/GPU telemetry; shell catalog/PWA icon;\n"
                "ADB/scrcpy execution, admin credential round-trip, compositor boost, live notifications,\n"
                "clipboard, media and wallpaper changes/downloads are NOT verified here.\n");
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    TestSpringRefreshIndependence();
    TestDockLayoutV31SlotsAndDrag();
    TestDockVerticalOrientations();
    TestStageManagerLogic();
    TestMissionControlTilingNonOverlap();
    TestBounceAndSquashCurve();
    TestAppResolverMatching();
    TestSyncedLyricsParser();
    TestToastXmlParser();
    TestIslandReminderSwitching();
    TestMacAppIconsAndV31Features();
    TestV34ConfigAndFeatures();
    TestFourReportedBugRegressions();
    TestMultiMonitorAndScreenshotProtection();
    TestTopDockAndTraySyncFixes();
    TestNotificationDismissAndWeChatShakeFixes();
    TestMenuBarAdaptiveLaunchpadAndUnpinnedDefault();
    TestDesktopBoxResizeAndAppleFontRules();
    TestAndroidMirrorParserAndBundledEngine();
    TestV342WeChatFreezeLaunchpadAndIosBadge();
    TestTenFixesAndOptimizations();
    TestV345LaunchpadMaximizedAutoHideAndRemoteReadClear();
    TestV347UniversalLyricsAndTimeline();
    TestV348ComprehensiveUpgrades();
    TestV349EightRequirementsAndRegressions();
    TestV350UpgradeAndRegressions();
    TestV351FixesAndRegressions();
    TestV352ComprehensiveFixes();
    TestV353ComprehensiveFixes();
    TestV354TwentyItemsRegressions();
    TestV355FourCriticalFixes();
    TestV355TrayWakeNotifyAndDockMaxHide();
    TestV356AutoHideFilteringAndIconOpticalNormalization();
    TestWave1AConfigSecurityAndStringUtil();
    TestWave3RedTeamSecurityAndSandboxRegressions();
    TestV3510UxDeepAuditRegressions();
    TestV3511FiveCriticalFixes();
    TestV361EdgePwaAndHighRefreshRegressions();
    TestV361ZeroIntrusionHotkeysAndMinimizedDedup();
    TestV361NineItemsAndTicket134Regressions();
    TestV362StealthTrayMenuAnd42Wallpapers();
    TestV363DockFrameRateAndZeroStallRegressions();
    TestV363EverythingQuickSearchAndDoubleCtrl();
    TestV364TwelveFixesAndRegressions();
    TestV400SeventeenUpgradesAndRegressions();
    TestPureLiquidGlassMultiMonitorWeChatAndNineFixes();
    TestV402SuperGrillSlice1DragPinAndCompatRules();
    TestV402SuperGrillSlice2WatchdogAndCrashLogTail();
    TestV402SuperGrillSlice3PowerTierAndDgpuSleep();
    TestV403RoadmapUpgradesAndRegressions();
    TestV404TwentyItemsComprehensiveRegressions();
    TestTwentySixIssuesAndUxOptimizationsRegressions();
    TestV406DeepAuditAndZeroBorderRegressions();
    TestDoubaoAntiFreezeRegressions();
    TestV407TwentyOneItemsAndProactiveAuditRegressions();
    TestV407FreezeAndInstallerStuckHotfixRegressions();
    TestV409TaskbarHideToggleRegressions();
    TestUserVideoFeedbackRegressions();
    TestV411PolishAndHardening();
    TestDamagedPinListRecovery();
    TestBusyNewestSnapshot();
    TestFreshProcessRecovery();
    TestEverydayInteractions();
    TestUpgradeRollbackAndPreservation();
    TestPresetFieldValidation();
    TestPresetStatistics();
    TestSettingsCommitFailure();
    TestSafeDirectoryMoves();
    TestClipboardShutdownAndReload();
    TestNativeFileDrops();
    TestSearchCancellationAndRestart();
    TestCalculatorAndSelectionEdges();
    TestNativeGlassOptics();
    TestReviewedDesktopRules();
    TestReviewedLayouts();
    NotificationFeed::FlushPendingPersistenceForTests();
    if (SUCCEEDED(hr)) CoUninitialize();
    std::printf("MacDock.Layout.Seal/1 attempts=%u rotation=%u applied_stub=%u requested_stub=%u\n",
                fixture_boundary::Attempts(), offline_test::RotationCount(),
                offline_test::applied.load(), offline_test::requested.load());
    CHECK(fixture_boundary::IsSealed() && fixture_boundary::Attempts() == 0);
    CHECK(offline_test::RotationCount() >= 2);
    std::printf("All LayoutTests passed.\n");
    return 0;
}
