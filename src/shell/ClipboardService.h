#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shell/ClipboardLogic.h"
#include "shell/ClipboardHistory.h"
#include "shell/IconExtractor.h"

// MacDock 原生剪贴板实时监听与分类持久化服务：
// • 独立 HWND_MESSAGE 窗口挂载 AddClipboardFormatListener（按需启用开关，关闭全盘双Ctrl与粘贴板小组件时零后台占用）
// • 自动识别并分类：文字 / 链接 / 图片（后台工作线程异步 PNG 编码 + 20 MB 配额上限）/ 文件 / 视频
// • 点击一键按原始格式回写剪贴板（CF_UNICODETEXT / CF_DIB / CF_HDROP），并防自写死循环
class ClipboardService {
public:
    using ChangeCallback = std::function<void()>;

    ClipboardService() = default;
    ~ClipboardService();

    ClipboardService(const ClipboardService&) = delete;
    ClipboardService& operator=(const ClipboardService&) = delete;

    void Initialize(HINSTANCE hInst, ChangeCallback onChanged);
    void Shutdown();

    // 仅当启用「双按 Ctrl 搜索/剪贴板」或桌面开启「粘贴板小组件」时激活后台采集与 4K PNG 编码，否则静默休眠
    void SetCaptureEnabled(bool enabled);
    bool IsCaptureEnabled() const { return m_captureEnabled.load(std::memory_order_acquire); }

    std::vector<clipboard_logic::ClipboardItem> Items(
        clipboard_logic::ClipboardCategory cat = clipboard_logic::ClipboardCategory::All) const;
    size_t TotalCount() const;
    uint64_t Revision() const { return m_revision.load(std::memory_order_acquire); }

    // 将历史项按原始格式回写到系统剪贴板（文字/链接/图片位图/多文件或视频）
    bool CopyItemToClipboard(const std::wstring& itemId, HWND owner = nullptr, bool* cancelled = nullptr);

    // 直接打开链接、图片、视频或文件所在目录
    bool OpenItem(const std::wstring& itemId);

    // 支持拖放文件/图片/视频直接收纳进粘贴板小组件
    void AddDroppedFiles(const std::vector<std::wstring>& paths, size_t originalCount = 0);

    void TogglePin(const std::wstring& itemId);
    void RemoveItem(const std::wstring& itemId);
    void ClearCategory(clipboard_logic::ClipboardCategory cat);

    // 获取图片条目缩略图（懒加载 WIC 解码缓存，最大边 128px）
    IconBitmap GetThumbnailForItem(const clipboard_logic::ClipboardItem& item);

private:
    struct PendingBitmapJob {
        HBITMAP hbm = nullptr;
        uint64_t timestampMs = 0;
        std::wstring timeStr;
        uint64_t generation = 0;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void StartWorkerLocked();
    void StopWorker();
    void WorkerLoop();
    void EnqueueDiskSave();
    void EnforceDiskQuotaLocked();
    void CaptureCurrentClipboard();
    bool SaveBitmapAsPngFile(HBITMAP hbm, uint64_t timestampMs, std::wstring& outPath, int& outW, int& outH);
    bool WriteImageFileToClipboardDib(const std::wstring& imagePath);
    bool LoadFromDisk();
    void SaveToDisk();
    void NotifyChanged();

    HWND m_hwnd = nullptr;
    ChangeCallback m_onChanged;
    mutable std::mutex m_mutex;
    std::vector<clipboard_logic::ClipboardItem> m_items;
    clipboard_history::Lease m_history; // initialized before the sole I/O worker starts
    std::unordered_set<std::wstring> m_pruneAfterSave; // protected by m_mutex
    std::unordered_map<std::wstring, IconBitmap> m_thumbCache;
    DWORD m_ignoreNextSeq = 0;
    uint64_t m_imageGeneration = 0;  // m_mutex 保护，清空后丢弃已在编码的旧截图
    std::atomic<uint64_t> m_revision{1};
    std::atomic<bool> m_captureEnabled{true};

    std::mutex m_ioMutex;
    std::condition_variable m_ioCv;
    std::deque<PendingBitmapJob> m_pendingBitmaps;
    bool m_pendingDiskSave = false;
    bool m_ioStop = false;
    std::thread m_ioThread;
};
