#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "shell/IconExtractor.h"
#include "shell/ActivationPolicy.h"
#include "ui/ContextMenuWindow.h"

struct TrayIconEntry {
    std::wstring name;
    std::wstring automationId;
    RECT bounds{};
    bool fromOverflow = false;
};

struct BackgroundTrayApp {
    std::wstring name;          // 友好名称（如 "WorkBuddy" / "KeyBuddy" / "微信" / "Clash Verge"）
    std::wstring pinKey;        // 稳定的小写固定键（去除版本号后缀，如 "weixin" / "keybuddy"）
    std::wstring tooltip;       // 托盘初始提示文本
    std::wstring exePath;       // 完整可执行文件路径
    DWORD pid = 0;              // 主进程 PID
    std::vector<DWORD> pids;    // 同应用家族发现线索；不可据此向其他窗口请求退出
    HWND mainHwnd = nullptr;    // 可见或隐藏主窗口句柄（若有）
    HWND trayCallbackHwnd = nullptr; // 实例专属托盘消息回调窗口（支持千牛等多账号双开精准唤醒）
    DWORD notifyUid = 0;        // Windows NotifyIconSettings 注册的 uID
    bool isMultiInstanceAccount = false; // 是否为多开/双开独立账号实例（如千牛多账号同时在线）
    bool isVirtualGameWindow = false;    // 是否为无系统托盘图标的独立游戏窗口直达入口（如英雄联盟对局窗口）
    uint64_t iconRevision = 0;  // 动态托盘图标版本哈希（当 Clash/v2rayN 切换代理状态或图标变化时自动递增刷新）
    bool proxyActive = false;   // 代理类工具（Clash / v2rayN）当前是否已开启系统代理或 TUN 节点
    IconBitmap colorIcon;       // 原始或动态着色后的彩色图标
    IconBitmap monoWhiteIcon;   // 单色图标缓存（备用）
    IconBitmap monoDarkIcon;    // 深色单色图标缓存（备用）
    activation_policy::WindowKey mainProof;
    activation_policy::WindowKey callbackProof;
    uint64_t processBirth = 0, callbackBirth = 0;
    bool notifyUidKnown = false;  // Registration may explicitly specify ID zero.
    // Set only on a transient user selection, never used as identity or persisted.
    enum class Origin : unsigned char { Dock, Bar, Drawer, DrawerExit };
    Origin origin = Origin::Dock;
    ULONGLONG trayInputAt = 0;  // Only on a transient selection with trusted pointer timing.
};

namespace TrayBridge {

// Value-only completion, invalidated by its original UI owner before destruction.
std::function<void()> RefreshSignal(HWND owner, UINT message, WPARAM payload,
                                    const std::shared_ptr<std::atomic<bool>>& lifetime);

// Store semantic targets, never pointers or indices into a refreshable snapshot.
// An icon/color refresh is benign; a PID, instance or HWND substitution is not.
struct TrayPress {
    int part = 0;
    bool right = false;
    bool armed = false;
    bool appTarget = false;
    std::wstring pin, image;
    DWORD pid = 0;
    DWORD uid = 0;
    bool uidKnown = false;
    uint64_t processBirth = 0, callbackBirth = 0;
    activation_policy::WindowKey main, callback;

    void Bind(bool context, int action, const BackgroundTrayApp* app);
    void Cancel() noexcept { armed = false; }
    bool Matches(bool context, int action, const BackgroundTrayApp* app) const;
};

enum class TrayGesture { Wake, Single, Double };

// Resolve a *physical* second click, not an inferred retry after a slow app.
// Only protocols that support a distinct double-click defer the first tap.
// The UI owns this timer and validates the row again before dispatch.
class TrayClicks {
public:
    enum class Result { Pending, Single, Double, Ignore };
    void CaptureDown() noexcept;
    void ObserveDown(HWND owner, UINT_PTR timer, const TrayPress& next, const BackgroundTrayApp* row);
    ULONGLONG InputAt() const noexcept { return m_started; }
    Result Press(HWND owner, UINT_PTR timer, const BackgroundTrayApp& app, POINT point);
    bool Poll(HWND owner, UINT_PTR timer, const std::vector<BackgroundTrayApp>& rows,
              BackgroundTrayApp& selected);
    void Cancel(HWND owner, UINT_PTR timer) noexcept;
private:
    TrayPress m_press;
    activation_policy::Intent m_intent{};
    POINT m_point{};
    ULONGLONG m_downAt = 0, m_started = 0, m_consumed = 0, m_dueAt = 0;
    uint64_t m_epoch = 0;
    bool m_yielded = false, m_expired = false;
    UINT m_interval = 0;
    bool m_pending = false;
};

bool HasUniqueTrayMain(const BackgroundTrayApp& app);

class NativeMenuRequest {
public:
    NativeMenuRequest() = default;
    ~NativeMenuRequest() { Cancel(); }
    NativeMenuRequest(const NativeMenuRequest&) = delete;
    NativeMenuRequest& operator=(const NativeMenuRequest&) = delete;

    enum class Result { Waiting, Opened, Fallback, Cancelled };
    bool Start(HWND owner, const BackgroundTrayApp& app, int x, int y);
    Result Poll(const std::vector<BackgroundTrayApp>& visibleApps, BackgroundTrayApp& selected,
                int& x, int& y);
    void Cancel() noexcept;
    void ObserveRows(const std::vector<BackgroundTrayApp>& rows);
    bool ForSameTarget(const BackgroundTrayApp& app) const;
    bool Pending() const noexcept { return static_cast<bool>(m_pending); }

private:
    struct Work;
    std::shared_ptr<Work> m_pending;
};

// 通过 Windows UI Automation 安全枚举系统托盘图标（零 Explorer 进程注入，兼容 Win10/11）。
std::vector<TrayIconEntry> EnumerateTrayIcons();

// 枚举当前电脑全部正在后台运行的真实托盘应用（四源融合，兼容 Win10/11 与桌面态），保留原始彩色图标及动态代理状态着色。
std::vector<BackgroundTrayApp> EnumerateBackgroundApps(size_t maxCount = 64, bool forceRefresh = false);

// 零阻塞读取最近一次枚举到的后台托盘应用缓存快照。
std::vector<BackgroundTrayApp> GetCachedBackgroundApps();

// 点击后台应用图标：优先唤起/切换到其主窗口，或重新拉起单实例托盘主界面（如 WorkBuddy / KeyBuddy）。
bool ActivateOrLaunchBackgroundApp(const BackgroundTrayApp& app, HMONITOR monitor = nullptr,
                                   TrayGesture gesture = TrayGesture::Wake,
                                   std::shared_ptr<const activation_policy::Intent> pending = {});

// Item 10（顶部 Finder 应用开合切换）：若目标后台应用主窗当前已处于可见非最小化前台状态则立即收起最小化，否则执行安全唤醒。
bool ToggleBackgroundApp(const BackgroundTrayApp& app, TrayGesture gesture = TrayGesture::Single);

// 捕获后台托盘应用的原生右键 HMENU 菜单树（含多级子菜单、勾选状态与命令 ID），供 MacDock 液态玻璃菜单直接渲染。
std::vector<ContextMenuItem> CaptureNativeTrayMenu(const BackgroundTrayApp& app, HWND& outCallbackHwnd);

// 触发由 CaptureNativeTrayMenu 捕获到的原生托盘菜单命令项（WM_COMMAND）。
bool InvokeNativeTrayMenuCommand(HWND callbackHwnd, int commandId);

// 记录用户主动点击/右击顶部菜单栏后台托盘图标的时间戳，在交互抑制窗口期内屏蔽由 SetForegroundWindow 派生的虚假 HSHELL_FLASH 闪烁。
void RecordUserTrayInteraction();
bool IsWithinUserTrayClickSuppressionWindow(uint64_t windowMs = 2800);
bool IsExplorerTrayProxyActive();

// 关闭当前屏幕上可能正打开的第三方原生托盘右键菜单（#32768 或 Qt5/Qt6 QWindowPopupSaveBits），防止切换点击时菜单残留重叠。
void DismissActiveNativeTrayPopup();

// 切换系统代理状态（供 v2rayN 等代理工具在玻璃菜单中一键开启/关闭系统代理）。
bool SetSystemProxyEnabled(bool enable, const std::wstring& exePath = {});

// Normal exit only. A pending save or tray process is never force-terminated.
void QuitBackgroundApp(const BackgroundTrayApp& app, std::function<void()> onCompleted = {});

// 触发指定托盘项（优先调用 UIA InvokePattern，失败则安全跳过）。
bool InvokeTrayIcon(const std::wstring& name);

// 将彩色应用图标转换为 macOS 顶部菜单栏单色剪影/线框镂空图标（纯函数，便于测试）。
IconBitmap MakeMonochromeMenuIcon(const IconBitmap& src, bool pureWhite);

}  // namespace TrayBridge
