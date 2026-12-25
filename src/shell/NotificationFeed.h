#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "shell/ActivationPolicy.h"
#include "shell/IconExtractor.h"

struct SystemNotificationItem {
    uint64_t id = 0;
    uint32_t winrtId = 0;  // 非 0 表示来自 UserNotificationListener，可直接同步系统移除
    std::wstring appName;
    std::wstring appId;    // 原始 AUMID / Handler PrimaryId，用于精准触发对应 Dock 图标闪烁与弹跳
    std::wstring exePath;  // 可选：来源进程 EXE 路径（用于 0 阻塞提取真实高清应用图标）
    std::wstring iconPath; // 可选：Toast appLogoOverride 或 HandlerAssets 图标本地文件路径
    std::shared_ptr<IconBitmap> preloadedIcon;  // 后台线程预解码的 UWP Logo / 应用图标（仅内存直传）
    std::wstring title;
    std::wstring body;
    std::wstring timeText;
    std::wstring launchUri;  // 结构化动作元数据，不从标题或正文推断
    int64_t arrivalFileTime = 0;
    bool fromPopup = false;
    bool previewUnavailable = false;
    uintptr_t targetHwnd = 0;  // 非 0 时点击横幅/灵动岛/通知卡片可直接精准前置该具体聊天窗口
    bool declaredLaunch = false; // 老历史中的 URI 可能来自可见文本，不默认视为来源声明。
    // Transient: never serialize HWNDs or their lifetime proofs.
    activation_policy::WindowKey targetProof{};
    bool fromWpn = false; // Explicit origin; a low local id does not prove a WPN row.
};

// A saved history row no longer carries an active listener handle. Recover its
// provider label to compare records, never for a call into Windows.
inline uint32_t NotificationProviderId(const SystemNotificationItem& row) noexcept {
    if (row.fromWpn) return 0;
    if (row.winrtId) return row.winrtId;
    return (row.id >> 32) == 1 ? static_cast<uint32_t>(row.id) : 0;
}

// Live notifications and a fallback database row use different local labels.
// The provider id is only a candidate: never bridge on number or text alone.
// A popup, local window or receipt must not acquire authority over a system row.
inline uint32_t NotificationEventNumber(const SystemNotificationItem& row) noexcept {
    if (row.fromPopup || row.targetHwnd || row.appId.empty() || row.arrivalFileTime <= 0) return 0;
    if (const auto id = NotificationProviderId(row)) return id;
    if (row.fromWpn && row.id && (row.id >> 32) == 0) return static_cast<uint32_t>(row.id);
    return 0;
}

inline bool SameNotificationEvent(const SystemNotificationItem& a,
                                  const SystemNotificationItem& b) noexcept {
    const auto number = NotificationEventNumber(a);
    if (!number || number != NotificationEventNumber(b) || a.arrivalFileTime != b.arrivalFileTime ||
        a.appId.size() != b.appId.size() || a.appId.size() >= 32768) return false;
    return CompareStringOrdinal(a.appId.data(), static_cast<int>(a.appId.size()),
                                b.appId.data(), static_cast<int>(b.appId.size()), TRUE) == CSTR_EQUAL;
}

// Identical text and clock labels are not proof of the same sender. This also
// applies when two independently generated IDs happen to collide.
inline bool SameNotificationOrigin(const SystemNotificationItem& a,
                                   const SystemNotificationItem& b) noexcept {
    const auto conflict = [](const std::wstring& x, const std::wstring& y) {
        if (x.empty() || y.empty()) return false;
        return x.size() != y.size() || x.size() >= 32768 ||
               CompareStringOrdinal(x.data(), static_cast<int>(x.size()),
                                    y.data(), static_cast<int>(y.size()), TRUE) != CSTR_EQUAL;
    };
    const bool hasSourceA = !a.appId.empty() || !a.exePath.empty();
    const bool hasSourceB = !b.appId.empty() || !b.exePath.empty();
    if (hasSourceA != hasSourceB) return false;
    if (hasSourceA && (a.appId.empty() || b.appId.empty()) &&
        (a.exePath.empty() || b.exePath.empty())) return false;
    const auto aId = NotificationProviderId(a);
    const auto bId = NotificationProviderId(b);
    if (aId && bId && (aId != bId || a.arrivalFileTime <= 0 ||
                       a.arrivalFileTime != b.arrivalFileTime)) return false;
    if (a.fromWpn && b.fromWpn &&
        (!a.id || a.id != b.id || a.arrivalFileTime != b.arrivalFileTime)) return false;
    if ((a.fromWpn != b.fromWpn || (a.id && a.id == b.id && aId != bId)) &&
        !SameNotificationEvent(a, b)) return false;
    if ((NotificationEventNumber(a) || NotificationEventNumber(b)) &&
        !SameNotificationEvent(a, b)) return false;
    if (conflict(a.appId, b.appId) || conflict(a.exePath, b.exePath)) return false;
    if (a.targetHwnd || b.targetHwnd)
        return a.targetHwnd && a.targetHwnd == b.targetHwnd &&
               a.targetHwnd == a.targetProof.hwnd && activation_policy::Same(a.targetProof, b.targetProof);
    return true;
}

// A live card is not identified by its numeric id or its caption alone.
// These are local lookup keys, not authenticity or authorization checks.
inline uint64_t MixNotificationKey(uint64_t key, uint64_t value) noexcept {
    key ^= value;
    key *= 1099511628211ull;
    return key ? key : 1;
}
inline uint64_t NotificationCardId(const SystemNotificationItem& item) noexcept {
    if (!item.id) return 0;
    const auto number = NotificationEventNumber(item);
    const uint64_t local = number ? (0x100000000ull | number) : item.id;
    uint64_t key = MixNotificationKey(14695981039346656037ull, local);
    const auto token = [&](const std::wstring& raw) {
        key = MixNotificationKey(key, raw.size());
        for (const wchar_t c : raw)
            key = MixNotificationKey(key, c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c);
    };
    token(item.appId);
    token(item.exePath);
    if (item.appId.empty() && item.exePath.empty()) token(item.appName);
    // The Windows listener id is already encoded in the saved local record id.
    // Recover that label only for grouping, never as an OS removal handle.
    const uint32_t origin = number ? number : NotificationProviderId(item);
    key = MixNotificationKey(key, origin);
    if (origin || item.fromWpn) key = MixNotificationKey(key, static_cast<uint64_t>(item.arrivalFileTime));
    if (item.targetHwnd) {
        key = MixNotificationKey(key, item.targetHwnd);
        key = MixNotificationKey(key, item.targetProof.pid);
        key = MixNotificationKey(key, item.targetProof.tid);
        key = MixNotificationKey(key, item.targetProof.epoch);
    }
    return key;
}
inline uint64_t NotificationDismissId(const SystemNotificationItem& item) noexcept {
    // Local window pings originate in history only. Removing the selected history
    // row is sufficient; no window-derived id is retained as a suppression key.
    return item.targetHwnd ? 0 : NotificationCardId(item);
}
inline bool SameNotificationRecord(const SystemNotificationItem& a,
                                   const SystemNotificationItem& b) noexcept {
    return a.id && b.id && (a.id == b.id || SameNotificationEvent(a, b)) &&
           SameNotificationOrigin(a, b);
}

// A clear intent is for a snapshot. Never turn it into a later blanket
// operation on the whole notification center, or persist any window details.
struct NotificationRemovalReceipt {
    uint32_t id{};
    int64_t created{};
    std::wstring app;
};
template<class Listener>
bool RemoveNotificationIfCurrent(const Listener& listener, const NotificationRemovalReceipt& receipt) {
    if (!receipt.id || receipt.created <= 0 || receipt.app.empty()) return false;
    const auto row = listener.GetNotification(receipt.id);
    if (!row || row.Id() != receipt.id ||
        row.CreationTime().time_since_epoch().count() != receipt.created) return false;
    const auto app = row.AppInfo();
    const std::wstring appId = app ? std::wstring(app.AppUserModelId()) : std::wstring{};
    if (receipt.app != appId) return false;
    listener.RemoveNotification(receipt.id);
    return true;
}

inline int64_t ValidNotificationClearTime(int64_t cutoff, int64_t now) noexcept {
    // A bad timestamp or a wall-clock correction cannot suppress all later cards.
    return cutoff > 0 && cutoff <= now ? cutoff : 0;
}

inline bool IsConfigSaveReceipt(const SystemNotificationItem& item) noexcept {
    return !item.winrtId && item.appName==L"MacDock" && item.appId==L"macdock" &&
           (item.title==L"设置未能保存" || item.title.starts_with(L"设置未能保存（"));
}

// 双引擎 Windows 系统通知读取器 + 原生 Toast 隐藏 + 第三方右下角消息卡片右上角智能迁移器 + 微信多窗口物理抖动检测器
class NotificationFeed {
public:
    NotificationFeed();
#ifdef MACDOCK_INTERNAL_VERIFY
    // Construct without a provider. This must happen before the owner runs
    // any setup code: even one normal media worker can enumerate sessions.
    struct OfflineOnly {};
    explicit NotificationFeed(OfflineOnly) noexcept {}
    bool IsOffline() const noexcept { return !m_state; }
    static unsigned DefaultStarts() noexcept { return s_defaultStarts.load(); }
#endif
    ~NotificationFeed();

    void RequestRefresh();
    std::vector<SystemNotificationItem> Items() const;
    size_t UnreadCount() const;
    bool PopNewBanner(SystemNotificationItem& outItem);

    void Dismiss(const SystemNotificationItem& target);
    static uint64_t AllocateLocalId();
    void ClearAll();

    // 按应用静默黑名单（v3.6.1）：命中的应用直接拦截活跃横幅与未读计数，同时保留已见应用名列表供设置页一键勾选
    void SetMutedApps(const std::vector<std::wstring>& mutedApps);
    std::vector<std::wstring> KnownAppNames() const;

    // 灵动岛与通知中心共用：持久化保存已消失的历史弹窗消息（最多 80 条），支持查阅与清空
    void RecordHistoryItem(const SystemNotificationItem& item);
    // Existing local id and readable count are shared with the banner. False means muted.
    bool RecordConfigSaveReceipt(SystemNotificationItem& item);
    std::vector<SystemNotificationItem> HistoryItems() const;
    void ClearHistory();

    // 启用原生 Toast 拦截、第三方右下角通知窗迁移与微信多窗口抖动监测
    void ConfigureNativeToastSuppression(bool enabled, HWND notifyHwnd, UINT notifyMsg,
                                         bool relocateThirdParty = true, bool menuBarVisible = true,
                                         UINT attentionMsg = 0, UINT shakeAlertMsg = 0);

    bool SuppressVisibleNativeToasts();

    // 极速检测 wpndatabase.db / -wal / -shm 内存索引帧号变化（<0.02ms），毫秒级感知 WAL 新通知落库！
    bool PollWpnFileChanged();

    static void ParseToastXml(const std::wstring& xml, std::wstring& outTitle, std::wstring& outBody,
                              std::wstring* outLaunchUri = nullptr, std::wstring* outImagePath = nullptr);

    // 已筛选的微信通知卡片，异步等待可访问文本就绪。
    bool QueueWeChatPopup(HWND hwnd, DWORD pid);

    // 等待全部后台通知持久化线程完成（供单元测试清理沙箱前调用，杜绝退出竞态与沙箱残留）
    static void FlushPendingPersistenceForTests(uint32_t timeoutMs = 5000);

private:
    bool RecordHistoryItemImpl(const SystemNotificationItem& item, SystemNotificationItem* configReceipt);
    struct SharedState {
        mutable std::mutex mutex;
        HWND notifyHwnd = nullptr;
        UINT notifyMsg = 0;
        std::vector<SystemNotificationItem> items;
        std::deque<SystemNotificationItem> historyItems;
        std::unordered_set<uint64_t> dismissedIds;
        std::deque<uint64_t> dismissedIdOrder;
        std::unordered_set<uint64_t> dismissedFingerprints;
        std::deque<uint64_t> dismissedFpOrder;
        int64_t clearedBeforeFileTime = 0;
        std::unordered_set<uint64_t> seenIds;
        std::deque<SystemNotificationItem> pendingBanners;
        struct Popup { HWND hwnd; DWORD pid; ULONGLONG tick; int64_t arrival; };
        std::deque<Popup> popups;
        bool popupWorker = false;
        HWND lastPopup = nullptr;
        ULONGLONG lastPopupTick = 0;
        std::vector<std::wstring> mutedApps;
        std::vector<std::wstring> seenAppNames;
        bool initializedSeen = false;
        std::atomic<bool> refreshing{false};
        std::atomic<bool> refreshQueued{false};
        std::atomic<bool> shuttingDown{false};
    };

    static void CALLBACK ToastWinEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                                           LONG idChild, DWORD idEventThread, DWORD dwmsEventTime);
    static void PopupWorker(const std::shared_ptr<SharedState>& state);
    static void RefreshWorker(const std::shared_ptr<SharedState>& state);

#ifdef MACDOCK_INTERNAL_VERIFY
    inline static std::atomic<unsigned> s_defaultStarts{0};
#endif
    std::shared_ptr<SharedState> m_state;
    HWINEVENTHOOK m_toastHook = nullptr;
    HWINEVENTHOOK m_toastLocHook = nullptr;
    HWINEVENTHOOK m_uncloakHook = nullptr;
    bool m_suppressionEnabled = false;
    ULONGLONG m_lastWpnStamp = 0;
};
