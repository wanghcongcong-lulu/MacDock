#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

inline constexpr wchar_t kMacDockVersionStr[] = L"4.3.1";

struct DockItemConfig {
    std::wstring name;
    std::wstring target;      // .exe / .lnk / shell:AppsFolder\... / 文件夹 / ms-settings: 等
    std::wstring args;
    std::wstring customIcon;  // 可选自定义 .png / .ico 图标路径
    bool operator==(const DockItemConfig&) const = default;
};

struct WidgetConfig {
    std::wstring id;          // 唯一标识（如 "clock_1", "weather_1", "ai_1" 等）
    std::wstring type;        // "clock" | "weather" | "calendar" | "sysmon" | "note" | "battery" | "music" | "pomodoro" | "ai"
    std::wstring size = L"medium"; // "small" | "medium" | "large"（Item 3 三档响应式小组件尺寸）
    std::wstring monitorId;   // Item 20：所在显示器设备标识（如 "\\\\.\\DISPLAY2"），支持跨副屏与负坐标持久化
    float x = 40.0f;          // 桌面坐标 X（虚拟桌面全局或所属屏 DIP，完整支持左侧副屏负坐标）
    float y = 56.0f;          // 桌面坐标 Y（虚拟桌面全局或所属屏 DIP，完整支持上方副屏负坐标）
    bool enabled = true;
    bool transparent = false; // 独立开启单组件透明显示（无底色纯透悬浮）
    std::wstring stackId;     // 非空且相同时合并为一个可滚轮翻页的桌面组件堆叠卡片
    int stackOrder = 0;       // 堆叠组内顺序
    bool operator==(const WidgetConfig&) const = default;
};

struct DesktopBoxConfig {
    std::wstring id;                   // 唯一标识（如 "box_work", "box_docs"）
    std::wstring title;                // 收纳框名称（对应 %USERPROFILE%\Desktop\<title> 真实子目录）
    std::wstring accent = L"auto";     // "auto" | "blue" | "purple" | "green" | "amber"
    std::wstring monitorId;            // 所在显示器设备标识，支持多屏持久化
    float x = 76.0f;                   // 桌面坐标 X（DIP）
    float y = 68.0f;                   // 桌面坐标 Y（DIP）
    float width = 280.0f;              // 与桌面小组件统一的标准默认宽度（支持自由拉伸）
    float height = 236.0f;             // 可像小组件一样自由拉伸的高度（DIP）
    bool collapsed = false;            // 双击标题栏卷起折叠状态
    bool enabled = true;
    int sortMode = 0;                  // 0=智能排序（常用优先） | 1=按名称 | 2=按修改时间 | 3=按类型
    std::wstring pendingStorageRename;  // Non-empty only across an interrupted storage transaction.
    bool operator==(const DesktopBoxConfig&) const = default;
};

struct AiQuotaProviderConfig {
    std::wstring id;              // "doubao" | "chatgpt" | "deepseek" | "workbuddy" | "codex" | "claude" | "gemini"
    std::wstring name;            // 显示名称
    std::wstring endpoint;        // API Base URL（支持 DeepSeek / OpenAI / OneAPI / NewAPI 等，留空为本地额度账本）
    std::wstring apiKey;          // Bearer API Key（可选）
    double totalQuota = 100.0;    // 总额度
    double usedQuota = 0.0;       // 已用额度
    std::wstring unit = L"$";     // 单位："¥" | "$" | "M Tok"
    bool enabled = false;
    std::wstring apiKeyRawDpapi;  // 解密失败时保留原 dpapi: 密文，避免自动 Save() 覆盖清空
    bool operator==(const AiQuotaProviderConfig&) const = default;
};

struct EmailAccountConfig {
    std::wstring id;                // 唯一标识（如 "mail_1"）
    std::wstring address;           // 邮箱地址（如 xxx@qq.com / xxx@163.com / xxx@gmail.com）
    std::wstring imapHost;          // IMAP 服务器地址（留空自动识别）
    int imapPort = 993;             // IMAP SSL 端口（默认 993）
    std::wstring authCode;          // 邮箱 IMAP 授权码 / 应用专用密码
    bool enabled = true;            // 是否启用该邮箱的新邮件轮询
    bool confirmed = true;          // 是否已完成二次确认绑定
    std::wstring authCodeRawDpapi;  // 解密失败时保留原 dpapi: 密文，避免自动 Save() 覆盖清空
    bool operator==(const EmailAccountConfig&) const = default;
};

struct PresetImportStats {
    unsigned accepted = 0;
    unsigned changed = 0;
    unsigned ignored = 0;
};

namespace config_runtime { struct Revision; struct IslandView; }

struct DockConfig {
    int configVersion = 12;

    // ---- Dock 外观、毛玻璃透明控制与缩放 ----
    float iconSize = 48.0f;           // 基础图标尺寸（DIP）
    float magnification = 1.65f;      // 鱼眼最大放大倍率（1.0 ~ 2.4）
    float sigmaIcons = 1.45f;         // 高斯影响半径（单位：图标槽位）
    float iconSpacing = 8.0f;         // 图标间距（DIP）
    float paddingX = 12.0f;           // 底托左右内边距（DIP）
    float paddingY = 7.0f;            // 底托上下内边距（DIP）
    float bottomMargin = 10.0f;       // 距屏幕边缘距离（DIP）
    float cornerRadius = 18.0f;       // 底托圆角（DIP）
    float blurRadius = 30.0f;         // 毛玻璃高斯模糊半径（DIP）
    float glassOpacity = 0.22f;       // 毛玻璃底色浓度（0.00 纯透毛玻璃 ~ 0.92 浓郁磨砂）
    float springResponse = 0.20f;     // 弹簧响应周期（秒）
    float springDamping = 0.82f;      // 弹簧阻尼比
    float separatorWidth = 14.0f;     // 分割线占位宽度（DIP）
    float tooltipDelayMs = 110.0f;    // 悬停气泡弹出延迟（毫秒）
    float hideRevealDelayMs = 120.0f; // 自动隐藏触边唤出延迟（毫秒）

    bool dockGlassEnabled = true;               // 开启程序坞实时毛玻璃透明效果（关闭则为实色底托）
    std::wstring dockTheme = L"lume_liquid";    // 默认纯液态玻璃："lume_liquid" | "sequoia_glass" | "obsidian_noir" | "pearl_frost" | "aurora_neon" | "minimal_float"
    std::wstring dockTintStyle = L"ice_crystal";// "ice_crystal" (冰晶亮透，绝不发黑) | "auto" | "frost_white" | "ocean_cyan" | "rose_quartz" | "obsidian_dark"
    std::wstring indicatorStyle = L"dot";       // "dot" | "pill" | "none"
    bool useMacSystemIcons = true;              // 将 Windows 系统内置图标自动替换为 1:1 macOS 原生高清图标

    // ---- Dock 位置、多显示器策略、工作区预留与任务栏联动 ----
    std::wstring dockPosition = L"bottom";  // "bottom" | "left" | "right" | "top"
    std::wstring dockMonitorMode = L"all";  // 默认开启主副屏都显示："primary" (仅主屏) | "secondary" (仅副屏) | "all" (主副屏都显示)
    bool dockPerMonitorApps = false;        // 多屏独立应用模式：开启后各屏幕 Dock 仅显示当前屏幕已打开应用与运行指示灯
    bool followMouseMonitor = false;        // 旧版字段（兼容迁移，不再跨屏重排跳动）
    std::wstring taskbarMode = L"hide";     // "keep" | "hide" | "appbar"
    bool dockReserveWorkArea = true;        // 默认开启：为程序坞预留边缘工作区（防止浏览器最大化被遮挡）

    // ---- Dock 内置入口与音乐播放器自由外观搭配 ----
    bool showLaunchpadIcon = true;          // 左侧固定「启动台」入口
    bool showDockMusic = true;              // Dock 整合音乐播放与实时歌词
    std::wstring preferredMusicApp;         // 点击 Dock 音乐图标调起的音乐软件路径
    std::wstring preferredMusicAppName;     // 关联音乐软件友好名称
    std::wstring musicSkin = L"frosted_glass"; // "frosted_glass" | "obsidian" | "album_tint" | "aurora" | "minimal_icon"
    std::wstring musicAccent = L"cyan";        // "cyan" | "emerald" | "pink" | "gold" | "white"
    std::wstring musicSizeMode = L"standard";  // "compact" | "standard" | "wide"
    bool musicShowLyrics = true;               // 显示实时同步歌词（关闭则显示歌手/来源）
    bool musicShowEqualizer = true;            // 显示右侧动态音频律动柱

    bool showDockIPhoneMirror = true;       // Dock 右侧显示「iPhone 镜像」入口
    bool showDockTray = false;              // Dock 右侧系统托盘入口（开启顶部 Finder 栏时默认去重关闭，可随时手动开启）
    bool showDockPower = true;              // Dock 右侧电源中心入口
    bool showDockClock = false;             // Dock 右侧时间与日期模块（开启顶部 Finder 栏时默认去重关闭，可随时手动开启）
    bool showRecycleBin = true;             // 右侧显示系统回收站
    bool showDownloadsStack = true;         // 右侧显示「下载」文件夹堆栈
    std::wstring downloadsStackPath;        // 自定义右侧堆栈文件夹路径
    std::wstring downloadsStackName;        // 自定义右侧堆栈显示名称
    std::vector<std::wstring> rightModules = {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"};
    std::unordered_map<std::wstring, std::wstring> moduleCustomIcons;
    bool showRunningUnpinned = true;        // 默认开启：打开未固定在 Dock 的软件自动显示在程序坞右侧运行区
    bool enableIconReflections = true;      // 启用程序坞图标底部玻璃镜面倒影
    bool enableBounce = true;               // 点击启动弹性跳动动画
    bool attentionBounce = true;            // 默认开启：后台应用来新消息时轻巧跳动提醒（配合右上角持久数字角标）
    bool enableTooltip = true;              // 悬停毛玻璃气泡提示
    bool enableWindowPreview = true;        // 悬停运行中应用弹出 DWM 实时缩略图预览
    bool enableMinimizeAnim = true;         // 窗口最小化/恢复神奇沙漏动效
    bool enableRestoreAnim = true;          // 窗口从 Dock 恢复时播放神奇沙漏反向吐出动画
    bool minimizeToAppIcon = true;          // 默认开启：将窗口直接最小化到其应用程序图标（零重复图标；关闭后则在右侧单独显示最小化卡片）
    float genieDurationSec = 0.52f;         // 神奇沙漏吸入/吐出动画时长（秒，0.20~1.20，可自由调节）
    bool smartHide = false;                 // 智能隐藏（有窗口遮挡边缘时自动滑出）
    bool alwaysAutoHide = false;            // 总是自动隐藏（离开即收起，类似 MyDock）
    bool hideOnMaximized = false;           // 默认关闭：打开任意窗口最大化时同时自动隐藏 Dock 栏与顶部菜单栏（贴边随时滑出）
    bool dockHideOnMaximized = false;       // 默认关闭：窗口最大化时仅自动隐藏 Dock 栏，保持顶部 Finder 菜单栏常驻并预留顶栏工作区
    bool hideOnFullscreen = true;           // 全屏游戏/视频自动隐藏

    // ---- 7 大 AI 额度管家 + 多邮箱确认绑定 + 微信提醒（灵动岛 UI 已在 v3.4.4 正式下线移除）----
    bool dynamicIslandEnabled = false;       // 已下线移除顶部灵动岛
    std::wstring islandStyle = L"capsule";
    bool islandNotifications = false;
    bool islandAutoCollapse = true;
    bool islandAutoLineMode = true;          // 无消息且未播放音乐，或进入游戏/全屏时自动收缩为屏幕顶部细微光线
    float islandIdleCollapseSec = 5.0f;
    bool islandWeChatAlert = true;           // 微信后台新消息右上角与程序坞即时提醒
    float aiLowQuotaWarnPct = 15.0f;         // AI 剩余额度低于该百分比时触发提醒
    std::vector<AiQuotaProviderConfig> aiProviders;

    bool emailEnabled = false;               // 启用多邮箱 IMAP 新邮件检测提醒
    std::vector<EmailAccountConfig> emailAccounts;
    // 兼容旧版单邮箱字段迁移
    std::wstring emailAddress;
    std::wstring emailImapHost;
    int emailImapPort = 993;
    std::wstring emailAuthCode;
    std::wstring emailAuthCodeRawDpapi;

    // ---- 台前调度与 Alt+Tab 替代（已按稳定性审计下线 Beta 窗口三色遮罩）----
    bool stageManagerEnabled = false;       // 台前调度左侧缩略图条
    bool stageManagerAutoHide = true;       // 台前调度贴边/最大化自动隐藏
    int stageManagerMaxGroups = 5;          // 台前调度左侧最多显示应用组数（3 ~ 7）
    bool replaceAltTabWithStage = false;    // 以台前调度任务切换器替代原生 Alt+Tab
    std::wstring stageSwitcherHotkey = L"alt+tab";

    // ---- Finder 毛玻璃菜单栏（支持全透 / 自动吸取全屏页面顶色 / 自动隐藏 / 尺寸缩放 / 上左右贴边）与通知接管 ----
    bool menuBarEnabled = true;             // 启用 macOS 透明毛玻璃菜单栏
    bool menuBarAutoHide = false;           // Finder 栏自动隐藏（平时贴边收起，鼠标触边自动滑出）
    bool menuBarReserveTop = true;          // 默认开启：菜单栏常驻时通过 AppBar 预留边缘工作区
    std::wstring menuBarStyle = L"adaptive";// "adaptive" (桌面全透+最大化自动跟色) | "transparent" | "glass"
    float menuBarOpacity = 0.16f;           // 毛玻璃菜单栏透明度浓度（0.00 ~ 0.85，支持 1% 精细无断层调节）
    float menuBarBlurRadius = 24.0f;        // Item 12：顶部 Finder 栏独立背景模糊度（0.0 纯透无模糊 ~ 48.0 浓郁毛玻璃）
    std::wstring menuBarTextColorMode = L"auto"; // Item 12："auto" (自动跟随壁纸/底色) | "dark" (深墨黑字) | "light" (纯亮白字) | "custom" (自定义颜色)
    std::wstring menuBarCustomTextColor = L"#1D1D1F"; // Item 12：自定义顶部栏字体颜色（#RRGGBB）
    float menuBarBorderOpacity = 0.0f;      // Item 12 / v12 默认 0%：顶部 Finder 栏与胶囊描边对比度强度（0.0 无边框 ~ 1.0 高对比描边）
    float menuBarScale = 1.0f;              // Finder 栏整体尺寸缩放倍率（0.80 紧凑 ~ 1.45 醒目，默认 1.0 = 28 DIP）
    std::wstring menuBarPosition = L"top";  // "top" | "left" | "right"（支持自由固定在屏幕顶部或左右两侧）
    bool menuBarTrayCollapsed = false;      // 菜单栏后台应用收缩状态
    std::vector<std::wstring> pinnedTrayApps;
    std::vector<std::wstring> menuBarHiddenItems;  // 用户选择隐藏的 Finder 菜单栏右侧系统图标键（如 wifi/bluetooth/display/volume/battery/search/control_center/tray_quick/clock）
    std::wstring menuBarClockDateStyle = L"month_day_cn"; // "month_day_cn" | "ymd_cn" | "iso" | "slash" | "none"
    std::wstring menuBarClockWeekdayStyle = L"zhou";      // "zhou" | "xingqi" | "en_short" | "none"
    bool menuBarClockUse24Hour = true;                    // true=24小时制, false=12小时制
    std::wstring menuBarClockAmPmStyle = L"cn";           // "cn" | "cn_period" | "en" | "none"
    bool menuBarClockShowSeconds = false;                 // 是否显示秒
    std::wstring menuBarClockCustomFormat;                // 高级自定义格式（非空时优先生效，如 "yyyy-MM-dd HH:mm:ss ddd"）
    bool showNotificationBanners = true;    // MacDock 右上角液态玻璃通知横幅弹窗
    bool suppressNativeToast = true;        // 拦截隐藏 Windows 原生右下角通知弹窗
    bool relocateThirdPartyPopups = true;   // 将抖音/QQ/微信等第三方右下角消息卡片自动迁移至右上角并闪烁 Dock
    bool notificationDndEnabled = false;    // 通知免打扰模式（静默所有弹窗与提示音）
    bool notificationQuietHoursEnabled = false; // 定时静默时段开关
    int notificationQuietStartMin = 22 * 60;    // 静默时段开始（0~1439，默认 22:00）
    int notificationQuietEndMin = 8 * 60;       // 静默时段结束（0~1439，默认 08:00）
    std::vector<std::wstring> notificationMutedApps; // 按应用静默黑名单（如坚果云等不再弹出通知）
    bool gameModeAutoDetect = true;         // 游戏模式：自动识别 LOL 等全屏/大型游戏，屏蔽弹窗、热角与快捷键防意外切回桌面
    std::vector<std::wstring> gameModeApps; // 游戏模式自定义名单（exe 进程名，挂在前台时默认强制隐藏 Dock 栏）

    // ---- 超清壁纸引擎（含实时动态壁纸 + 在线动漫/人物/风景壁纸 + 仅轮播勾选壁纸）----
    std::wstring wallpaperMode = L"off";    // "off" | "fixed" | "rotate"
    int wallpaperIndex = 0;
    std::wstring fixedWallpaperPath;
    int wallpaperRotateMinutes = 30;
    std::wstring customWallpaperDir;
    bool wallpaperRotateSelectionCustom = false;
    std::vector<std::wstring> wallpaperRotateSelectedIds;

    // ---- 三生态手机屏幕镜像（iPhone AirPlay + 安卓 scrcpy + 鸿蒙 HarmonyOS 投屏）----
    std::wstring phoneMirrorTab = L"iphone";// "iphone" | "android" | "harmony"
    std::wstring iphoneMirrorName = L"MacDock AirPlay";
    std::wstring iphoneMirrorMode = L"quality";  // "quality" | "balanced" | "performance"
    bool iphoneMirrorAutoCrop = false;      // 默认关闭自动裁剪：竖屏保留完整长手机页面，仅横屏适配横向显示
    bool iphoneMirrorAutoFold = true;       // 手机投屏连接上屏时自动将控制框折叠为精简悬浮条
    std::wstring androidMirrorMode = L"quality"; // "quality" (120fps) | "balanced" (60fps) | "performance"
    std::wstring androidKeyboardMode = L"uhid";  // "uhid" (物理 HID 硬件键盘直输，默认优先) | "sdk" (系统兼容按键模式)
    std::wstring androidWirelessAddr;       // 最近使用的安卓无线投屏 IP:端口
    bool androidTurnScreenOff = false;      // 安卓投屏时手机自动息屏省电
    bool androidStayOnTop = false;          // 安卓投屏窗口始终置顶
    std::wstring harmonyMirrorMode = L"quality"; // 鸿蒙 2/3/4 触控投屏画质档位
    std::wstring harmonyWirelessAddr;       // 鸿蒙无线调试 IP:端口
    bool harmonyTurnScreenOff = false;      // 鸿蒙投屏时手机自动息屏省电
    bool harmonyStayOnTop = false;          // 鸿蒙投屏窗口始终置顶

    // ---- 桌面图标隐藏状态持久化（防止电脑或 Explorer 重启后自动还原）----
    bool hideDesktopIcons = false;

    // ---- 多桌面小组件系统（12 款，支持透明显示与纯液态玻璃）与桌面文件夹收纳框（支持自由调整大小与安全删除）----
    bool desktopWidgetsEnabled = false;
    bool widgetTransparent = false;         // 全局开启小组件透明无底色显示
    float widgetOpacity = 0.36f;            // 小组件玻璃底色浓度（0.00 纯透无底色 ~ 0.85 浓郁磨砂）
    bool desktopBoxesEnabled = false;
    std::vector<DesktopBoxConfig> desktopBoxes;
    std::wstring weatherCity;
    std::vector<WidgetConfig> widgets;
    std::wstring quickNote;
    std::wstring docWidgetFolderPath;       // 文档映射小组件绑定的文件夹路径（留空默认映射用户「文档」目录）

    // ---- 启动台（iOS 26 透明液态玻璃框 · 可选双栏 · 分类 · 自定义移除图标）、苹果字体引擎、快捷键与热角 ----
    bool launchpadWindowed = true;          // 默认开启：iOS 26 / macOS Tahoe 悬浮透明液态玻璃启动台框
    bool launchpadDualPane = false;         // 默认关闭：开启后左侧展示常用应用，右侧展示全部应用
    bool launchpadHideAppNames = false;     // 默认关闭：开启后启动台仅显示应用图标、隐藏下方文字名称
    std::wstring launchpadGlassStyle = L"ios26_clear"; // "ios26_clear" | "zero_pure" | "aurora_prism" | "frosted_silk" | "sync_dock"
    float launchpadGlassOpacity = 0.22f;    // 启动台液态玻璃底色浓度（0.00 全透水晶框 ~ 0.92 浓郁磨砂，与程序坞光学统一且独立可调）
    float launchpadBlurRadius = 15.0f;      // 启动台光学折射模糊半径（0.0 纯透无模糊 ~ 44.0）
    float launchpadWidthDip = 1080.0f;      // 悬浮启动台框自定义宽度（支持四边四角拖拽缩放）
    float launchpadHeightDip = 684.0f;      // 悬浮启动台框自定义高度（支持四边四角拖拽缩放）
    std::vector<DockItemConfig> launchpadCustomApps; // 用户手动添加到启动台的自定义应用 / 绿色便携软件
    std::vector<std::wstring> launchpadHiddenApps;
    std::unordered_map<std::wstring, std::wstring> launchpadAppCategories;
    std::unordered_map<std::wstring, int> launchpadUseCounts;
    bool useAppleFont = true;               // 默认开启苹果字体渲染栈（SF Pro + 苹方 / 雅黑混排）
    bool syncSystemAppleFont = false;       // 可选同步替换 Windows 当前用户桌面与标题栏字体（含备份还原）
    bool enableGlobalHotkeys = false;       // 默认关闭：零系统快捷键占用，需要时可在偏好设置开启并逐项自定义/禁用
    bool enableWinDigitHotkeys = false;     // 默认关闭：不挂接底层键盘钩子拦截 Win+1..9（避免与锁屏/输入法产生任何干扰）
    bool enableMouseSideSnap = false;       // 默认关闭：不挂接底层鼠标钩子拦截鼠标前进/后退侧键
    bool enableSnapHotkeys = false;         // 默认关闭：不占用 Ctrl+Alt+方向键 / Enter 分屏快捷键
    bool enableDoubleCtrlSearch = false;    // 默认关闭（零钩子零热键占用）：按需开启后支持零钩子 Raw Input 双击 Ctrl 唤出全盘搜索 / 智能剪贴板（游戏模式自动静默）
    std::wstring quickSearchHotkey = L"double_ctrl";  // 全局索引唤起方式："double_ctrl"（默认）| "off" | 任意合法快捷键（如 "alt+space"）
    std::wstring launchpadHotkey = L"ctrl+alt+l";
    std::wstring spotlightHotkey = L"ctrl+alt+f";
    std::wstring missionControlHotkey = L"ctrl+alt+up";
    std::wstring stageManagerHotkey = L"ctrl+alt+s";
    std::wstring controlCenterHotkey = L"ctrl+alt+c";
    std::wstring notificationCenterHotkey = L"ctrl+alt+n";
    std::wstring toggleTaskbarHotkey = L"ctrl+alt+t";
    bool enableHotCorners = false;

    // ---- 官方网站唯一更新源自动推送与版本更新默认策略记录 ----
    bool launchAtLogin = true;              // Item 24：开机自动启动持久化状态（与任务计划程序/注册表实时双向同步）
    bool launchAtLoginConfigured = false;   // Item 24：用户是否显式操作过开机自启开关（防止覆盖升级重置用户关闭状态）
    bool autoCheckUpdates = true;
    std::wstring ignoredUpdateVersion;
    std::wstring lastAppliedAppVersion;     // 记录上次写入配置的版本号（仅首次全新建档时应用开箱默认预设，版本升级绝不覆写老用户布局与隐藏偏好）
    std::wstring onboardingSeenVersion;     // 已看过或跳过一次性引导的版本号（匹配 kMacDockVersionStr 时不再弹出）
    // Runtime-only revision shared by pending saves from the same accepted
    // load. A separately observed Island view can change without replacing it.
    std::shared_ptr<config_runtime::Revision> runtimeRevision;
    std::shared_ptr<config_runtime::IslandView> runtimeIslandView;
    bool runtimeConfigUnavailable = false; // 读取被阻止时不得将临时默认值写回磁盘，不序列化
    int runtimeStartupOnboardingMode = 0;   // 运行时瞬态（不写盘）：0=无需引导, 1=全新下载首次引导, 2=版本升级亮点引导

    std::vector<DockItemConfig> pinned;

    static std::wstring ConfigPath();
    static std::wstring ShadowBackupPath();
    static void ApplyMandatoryUpdateDefaults(DockConfig& cfg, bool migrateLegacyPrimaryMonitor = false);
    static DockConfig LoadOrCreateDefault();
    static DockConfig Defaults();  // 仅构造，不写盘
    static DockConfig ResetToDefault();
    static std::wstring ProtectSecret(const std::wstring& plain, bool preserveExistingDpapi = false);
    static std::wstring UnprotectSecret(const std::wstring& stored, bool* outDecryptFailed = nullptr);
    static std::vector<WidgetConfig> DefaultWidgets();
    static std::vector<AiQuotaProviderConfig> DefaultAiProviders();
    std::string ExportSanitizedJson() const;
    bool ExportSanitizedToFile(const std::wstring& filePath, std::wstring& outError) const;
    static bool ImportSanitizedJson(const std::string& utf8Json, DockConfig& ioTarget, std::wstring& outError,
                                    PresetImportStats* stats = nullptr);
    static bool ImportSanitizedFromFile(const std::wstring& filePath, DockConfig& ioTarget, std::wstring& outError,
                                        PresetImportStats* stats = nullptr);
    bool Save() const;
    bool SaveWithStatus(unsigned long& error) const;
    bool operator==(const DockConfig&) const = default;
};

inline constexpr const wchar_t* kMacDockVersionW = kMacDockVersionStr;
