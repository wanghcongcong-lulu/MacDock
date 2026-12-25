#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app/Config.h"
#include "shell/WeChatAlertLogic.h"

struct AiQuotaStatusItem {
    std::wstring id;
    std::wstring name;
    std::wstring unit = L"$";
    double total = 100.0;
    double used = 0.0;
    double remaining = 100.0;
    float remainingPct = 100.0f;
    bool enabled = false;
    bool lowAlert = false;
    bool syncedFromApi = false;
    std::wstring statusNote;
};

struct EmailAccountStatus {
    std::wstring id;
    std::wstring address;
    bool enabled = true;
    bool connected = false;
    int unread = 0;
    std::wstring statusText;
};

struct IslandHubSnapshot {
    std::vector<AiQuotaStatusItem> aiItems;
    int activeAiCount = 0;
    bool anyLowQuota = false;

    bool emailEnabled = false;
    bool emailConnected = false;
    int boundEmailCount = 0;
    int unreadEmails = 0;
    std::wstring emailAccount;
    std::wstring emailStatusText = L"未绑定邮箱";
    std::vector<EmailAccountStatus> emailAccounts;

    bool wechatRunning = false;
    int wechatUnreadHint = 0;
};

struct IslandHubAlert {
    enum class Kind { LowAiQuota, NewEmail, WeChatMessage, WeChatReadCleared, EmailReadCleared };
    Kind kind = Kind::WeChatMessage;
    std::wstring title;
    std::wstring body;
    HWND popup = nullptr;
    DWORD popupPid = 0;
};

class IslandHubService {
public:
    IslandHubService();
    ~IslandHubService();

    void Configure(const DockConfig& cfg, HWND notifyHwnd, UINT notifyMsg);
    void RequestSyncNow();
    void PollWeChatLightweight();

    IslandHubSnapshot Snapshot() const;
    bool PopPendingAlert(IslandHubAlert& outAlert);

    static std::wstring InferImapHost(const std::wstring& emailAddr);

    static void WriteIslandLiveEventJson(const std::wstring& kind, const std::wstring& appKey,
                                         const std::wstring& appName, const std::wstring& exePath,
                                         const std::wstring& title, const std::wstring& body,
                                         uintptr_t targetHwnd = 0);
    static void NotifyIslandAppHandled(const std::wstring& appKey);
    static bool TakeIslandAction(const std::wstring& ticket, std::wstring& key, std::wstring& hint);

private:
    struct SharedState {
        mutable std::mutex mutex;
        DockConfig cfg;
        HWND notifyHwnd = nullptr;
        UINT notifyMsg = 0;
        IslandHubSnapshot snap;
        std::vector<IslandHubAlert> alerts;
        std::unordered_set<std::wstring> lowWarnedIds;
        std::unordered_map<std::wstring, int> lastNotifiedPerEmail;
        int lastNotifiedUnreadMail = -1;
        ULONGLONG lastWeChatNotifyMs = 0;
        int lastWeChatBadge = 0;
        wechat_alert_logic::TrayFlashDetector wechatFlashDetector;
        std::wstring cachedWeChatTraySubKey;
        bool wechatBaselineReady = false;
        std::atomic<bool> syncing{false};
        std::atomic<bool> resyncQueued{false};
        std::atomic<bool> shuttingDown{false};
    };

    static void SyncWorker(const std::shared_ptr<SharedState>& state);
    std::shared_ptr<SharedState> m_state;
    ULONGLONG m_lastAutoSyncMs = 0;
};
