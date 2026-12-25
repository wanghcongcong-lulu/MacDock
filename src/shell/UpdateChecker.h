#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "app/Config.h"

struct UpdateCheckStatus {
    bool checking = false;
    bool downloading = false;
    bool waitingForInstaller = false;  // Exact handle still running; zero-wait observation can be refreshed.
    bool installationUnconfirmed = false;  // No trustworthy terminal result; do not offer another install.
    bool hasUpdate = false;
    int downloadProgressPct = 0;
    uint64_t expectedSetupBytes = 0;
    std::wstring expectedSetupSha256;
    std::wstring quarkUrl;
    std::wstring baiduUrl;
    std::wstring currentVersion = kMacDockVersionStr;
    std::wstring latestVersion = kMacDockVersionStr;
    std::wstring releaseUrl = L"https://macdock-win.pages.dev/#download";
    std::wstring downloadUrl;
    std::wstring releaseNotes;
    std::wstring statusText = std::wstring(L"当前已是最新版本 v") + kMacDockVersionStr;
};

struct ByteRangeSlice {
    uint64_t start = 0;
    uint64_t end = 0;  // 闭区间 [start, end]
};

struct ParsedReleaseManifest {
    std::wstring version;
    std::wstring htmlUrl;
    std::wstring downloadUrl;
    uint64_t expectedSetupBytes = 0;
    std::wstring expectedSetupSha256;
    std::wstring quarkUrl;
    std::wstring baiduUrl;
    std::wstring compatRulesUrl;
    std::wstring notes;
};

class UpdateChecker {
public:
    UpdateChecker();
    ~UpdateChecker();

    // 纯函数比较两个语义版本号（返回 <0 表示 a<b，0 表示相等，>0 表示 a>b）
    static int CompareSemver(const std::wstring& a, const std::wstring& b);

    // 校验远程跳转 URL 是否属于官方允许的 HTTPS 域名白名单（官网 / 夸克 / 百度 / GitHub）
    static bool IsAllowedRemoteShellUrl(const std::wstring& url);

    // P0-13 / P1-1：校验安装包下载 URL 是否属于官方受信 HTTPS 下载源与精确仓库路径白名单（防任意仓库投毒）
    static bool IsAllowedDownloadUrl(const std::wstring& url);

    // P2-5：校验远程兼容规则 URL 是否属于官方受信路径白名单
    static bool IsAllowedCompatRulesUrl(const std::wstring& url);

    // P0-13：使用 Windows CNG 校验清单签名（可选字段 sig_p256 存在时强制 ECDSA P-256 验签，防篡改）
    static bool VerifyManifestSignatureP256(const std::string& canonicalPayloadUtf8,
                                            const std::wstring& sigBase64,
                                            const uint8_t* pubKeyX,
                                            const uint8_t* pubKeyY);

    // 解析官网 version.json 或 GitHub Releases API JSON 响应为统一更新清单（供在线检查与单测复用）
    static bool ParseReleaseManifestJson(const std::string& jsonUtf8, ParsedReleaseManifest& out);

    // 计算多线程 HTTP Range 分片区间（零重叠、零缝隙完整覆盖 [0, totalBytes - 1]）
    static std::vector<ByteRangeSlice> ComputeParallelByteRanges(uint64_t totalBytes, size_t maxParts = 6);

    // 计算本地文件的 SHA-256（大写 64 位十六进制），失败返回空串
    static std::wstring ComputeFileSha256Hex(const std::wstring& filePath);

    // 校验已下载安装包完整性（存在性 + PE MZ 头 + 字节大小 + SHA-256）
    static bool VerifyDownloadedSetup(const std::wstring& filePath, uint64_t expectedBytes,
                                      const std::wstring& expectedSha256, std::wstring& outReason);

    // 读取当前版本的完整开发者日志（优先读取 changelogs/CHANGELOG-v3.4.0.md，内置完整兜底文本）
    static std::vector<std::wstring> LoadDeveloperChangelogLines();

    // 异步向官方宣传网站 (macdock-win.pages.dev/version.json) 检查新版本，完成后向 notifyHwnd 发送 notifyMsg
    void CheckAsync(HWND notifyHwnd, UINT notifyMsg, bool manualTrigger = false);

    // 下载并核验后提交安装请求；由安装器复核目标再请求退出
    void DownloadAndUpgradeAsync(HWND notifyHwnd, UINT notifyMsg);

    UpdateCheckStatus Status() const;

    // Fence late Shell requests. BeginClose returns whether this close may
    // belong to an upgrade, and therefore must preserve the current profile.
    bool BeginClose();
    void ResumeAfterBlockedClose();
    void BeginShutdown() noexcept;

private:
    struct SharedState {
        mutable std::mutex mutex;
        UpdateCheckStatus status;
        std::atomic<bool> busy{false};
        std::atomic<bool> shuttingDown{false};
        // Only the process handle returned by this instance's own installer
        // request. Never infer identity from a filename or reuse a bare PID.
        bool submitting = false;
        bool submittedWithoutHandle = false;
        HANDLE installer = nullptr;
        ~SharedState() { if (installer) CloseHandle(installer); }
    };
    std::shared_ptr<SharedState> m_state;
};
