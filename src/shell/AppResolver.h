#pragma once

#include <string>

#include "app/Config.h"

struct ResolvedAppIdentity {
    std::wstring displayName;   // 友好显示名称（用于 Tooltip / 拖入固定）
    std::wstring targetPath;    // 规范化的启动目标或真实 exe 路径
    std::wstring exePathLower;  // 小写规范完整 exe 路径（如适用）
    std::wstring exeNameLower;  // 小写文件名（如 "msedge.exe"）
    std::wstring aumidLower;    // 小写 UWP / Win32 AUMID（如适用）
    std::wstring canonicalKey;  // 跨渠道统一应用别名键（如 "wechat", "douyin", "qq", "telegram"）
    bool hasEntryArguments = false; // 已知有参数或快捷方式参数不可读。仅保留原入口，不复制参数内容。
};

namespace AppResolver {

// 两个已知的同名桌面程序不能仅凭文件名或共享 AppUserModelID 合并。
bool DifferentInstallations(const std::wstring& left, const std::wstring& right);
bool UseDesktopPath(const std::wstring& exeLower, const std::wstring& aumidLower);


// 规范化路径（展开环境变量、小写化）。
std::wstring NormalizeLower(const std::wstring& s);

// 从任意名称 / AUMID / exe 名推导跨渠道规范别名键（解决 shell:AppsFolder 与 Win32 进程互认问题）。
std::wstring CanonicalAppKey(const std::wstring& nameOrPathOrAumid);

// 解析 .lnk 快捷方式，返回指向的目标路径（非 .lnk 或失败返回空）。
std::wstring ResolveShortcutTarget(const std::wstring& lnkPath);

// 将拖入程序坞的路径（.lnk / UWP 快捷方式 / .exe / 文件夹等）脱敏解析为持久 DockItemConfig，
// 使桌面快捷方式被删除后程序坞图标依然有效。
bool ResolveDroppedItemForPin(const std::wstring& droppedPath, DockItemConfig& outItem);

// 解析 shell:AppsFolder\<AUMID> 关联的本地 Win32 可执行文件路径（若为传统桌面应用）。
std::wstring ResolveAppsFolderExePath(const std::wstring& aumid);

// 解析 shell:AppsFolder\<AUMID> 关联的启动路径、命令行参数与图标资源（兼容 Edge/Chrome PWA 的 msedge_proxy.exe + --app-id=...）。
bool ResolveAppsFolderLaunchInfo(const std::wstring& aumid, std::wstring& outExePath,
                                 std::wstring& outArgs, std::wstring* outIconSpec = nullptr);

// 判断是否为 Edge/Chrome 等浏览器的网页应用代理可执行文件（msedge_proxy.exe / chrome_proxy.exe 等，无内嵌图标、必须带参启动）。
bool IsBrowserProxyExe(const std::wstring& pathOrName);

// 判断命令行字符串（如窗口 PKEY_AppUserModel_RelaunchCommand）是否为浏览器 PWA 启动指令。
bool IsBrowserPwaCommandLine(const std::wstring& cmdLine);

// 将命令行拆分为可执行路径与参数（正确处理带引号的路径）。
bool SplitCommandLineExeAndArgs(const std::wstring& cmdLine, std::wstring& outExe, std::wstring& outArgs);

// 从命令行中提取浏览器 PWA 的 --app-id=... 或 --app=... 规范键（小写）。
std::wstring ExtractBrowserPwaAppId(const std::wstring& cmdLineOrArgs);

// 解析 WindowsApps App Execution Alias（IO_REPARSE_TAG_APPEXECLINK），得到 AUMID 与真实 exe 路径。
bool ResolveAppExecAlias(const std::wstring& path, std::wstring& outAumid, std::wstring& outRealExe);

// 从配置目标（.exe / .lnk / shell:AppsFolder\... / ms-settings:）构建匹配身份。
ResolvedAppIdentity ResolveConfigTarget(const std::wstring& target, const std::wstring& fallbackName = L"");

// 从路径提取友好显示名（内部带内存缓存，零重复磁盘阻塞）。
std::wstring FriendlyNameForPath(const std::wstring& path);

// 判断两个身份是否属于同一个应用程序。
bool Matches(const ResolvedAppIdentity& pinned, const std::wstring& winExeLower,
             const std::wstring& winAumidLower, const std::wstring& winDisplayName = L"");

// UI grouping may use a family alias or label. Dispatch must have a compatible
// image or app ID, and must not pick a sibling installation of a chat client.
bool MatchesActivationTarget(const ResolvedAppIdentity& pinned, const std::wstring& winExe,
                             const std::wstring& winAumid);

// 严格判断 Edge/Chrome 窗口 AUMID 是否为独立安装的 PWA 应用（区别于普通浏览器主窗及多 Profile 窗口）。
bool IsBrowserPwaAumid(const std::wstring& aumidLower, const std::wstring& exeNameLower = L"");

// 严格判断后台托盘条目是否匹配某个 Dock 应用身份（杜绝短 pinKey 如 "qq" 子串误命中 "qqmusic"）。
bool MatchesTrayApp(const ResolvedAppIdentity& pinned, const std::wstring& trayExePath,
                    const std::wstring& trayAppName, const std::wstring& trayPinKey);

// 判断通知来源（appName / primaryId / exePath）是否对应某个 Dock 应用身份。
bool MatchesNotificationApp(const ResolvedAppIdentity& pinned, const std::wstring& notifAppName,
                            const std::wstring& notifAppId = L"");

}  // namespace AppResolver
