#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "shell/FileSearchLogic.h"

struct FileSearchHit {
    std::wstring name;
    std::wstring parentDir;
    std::wstring fullPath;
    uint64_t sizeBytes = 0;
    FILETIME lastWriteUtc{};
    file_search_logic::FileCategory category = file_search_logic::FileCategory::All;
    bool isDir = false;
    bool metaLoaded = false;
    int score = 0;
};

struct FileIndexStats {
    uint64_t totalItems = 0;
    bool indexing = false;
    bool ready = false;
    bool realTimeUsn = false;
    int ntfsVolumeCount = 0;
    int fallbackVolumeCount = 0;
};

// 真 Everything 级全盘极速文件索引与查询引擎：
// • 管理员权限下直接读取全部固定 NTFS 分区 MFT（FSCTL_ENUM_USN_DATA）并用 USN Journal（FSCTL_READ_USN_JOURNAL）毫秒实时同步
// • 极简内存布局：24 字节紧凑结构体 + 连续 UTF-8 字符串池 + MFT 原生有序 FRN 二分回溯，275 万文件仅占 ~120MB 内存
// • 非管理员便携模式自动无感降级为多线程目录扫描，零崩溃、零 UAC 弹窗打扰
// • 异步可取消查询：每次按键递增 generation，后台工作线程 < 20ms 返回排序结果 + 懒加载大小/时间元数据，绝不阻塞 144Hz 主线程
class FileIndexEngine {
public:
    using SearchDoneCallback = std::function<void(uint64_t queryGen, std::vector<FileSearchHit> hits)>;
    using StatusChangedCallback = std::function<void()>;

    FileIndexEngine() = default;
    FileIndexEngine(const FileIndexEngine&) = delete;
    FileIndexEngine& operator=(const FileIndexEngine&) = delete;
    ~FileIndexEngine();

    // 注册状态变化回调但不立即启动扫盘（支持真正懒加载，冷启动零扫盘）
    void SetStatusCallback(StatusChangedCallback onStatusChanged);

    // 启动后台索引（delayMs 用于错开冷启动，用户提前打开面板可调用 EnsureStartedImmediately() 立刻跳过等待）
    void Start(DWORD initialDelayMs = 1800, StatusChangedCallback onStatusChanged = nullptr);
    void EnsureStartedImmediately();
    bool IsStarted() const { return m_started.load(std::memory_order_acquire); }
    void SetWindowOpenHint(bool open);
    void Shutdown();
    void CancelSearch();

    // 非管理员回退遍历目录黑名单（排除 node_modules/.git/Temp/Windows/ProgramData/SteamLibrary 等噪声目录）
    static bool ShouldSkipFallbackDirectory(const std::wstring& dirName, const std::wstring& fullPathLower,
                                            wchar_t driveLetter);

    // 单元测试专用：仅对指定沙箱目录建回退索引并开启 ReadDirectoryChangesW 实时监听（零全盘扫描）
    void StartSingleDirectoryForTesting(const std::wstring& rootDir, StatusChangedCallback onStatusChanged = nullptr);

    // 单元测试专用：主动触发一次卷压缩并返回回收的墓碑条目数
    size_t CompactForTesting();

    FileIndexStats Stats() const;

    // 发起异步搜索，返回递增 queryGen（仅最新 generation 的回调应被 UI 采用）
    uint64_t SearchAsync(const std::wstring& query, file_search_logic::FileCategory category, size_t maxResults,
                         SearchDoneCallback onDone);

    // 同步测试/工具接口：支持对任意内存数据集验证或直接按当前索引同步检索
    std::vector<FileSearchHit> SearchSync(const std::wstring& query, file_search_logic::FileCategory category,
                                          size_t maxResults, uint64_t cancelToken = 0) const;

private:
    struct CompactEntry {
        uint64_t frn48 = 0;
        uint64_t parentFrn48 = 0;
        uint32_t nameOffset = 0;
        uint16_t nameLen = 0;
        uint8_t category = 0;
        uint8_t flags = 0;  // bit0=isDir, bit1=deleted
    };

    static constexpr uint8_t kFlagDir = 0x01;
    static constexpr uint8_t kFlagDeleted = 0x02;

    struct VolumeIndex {
        wchar_t driveLetter = L'C';
        bool isNtfsLive = false;
        uint64_t journalId = 0;
        USN nextUsn = 0;
        uint64_t rootFrn48 = 5;
        uint64_t nextSynthFrn = 2;
        size_t initialSortedCount = 0;
        uint64_t liveCount = 0;
        std::vector<CompactEntry> entries;
        std::vector<char> namePool;
        // 仅记录初始扫描之后通过 USN 或 ReadDirectoryChangesW 实时新增/改名的条目 FRN -> entries 索引（常驻极小）
        std::unordered_map<uint64_t, uint32_t> liveFrnMap;
        // 非管理员回退卷的目录路径(小写 UTF-8, 无尾斜杠) -> synthetic FRN，供增量目录变更监听快速挂载父节点
        std::unordered_map<std::string, uint64_t> fallbackDirFrnMap;
        // 非管理员实时监听目录内的完整路径(小写 UTF-8) -> entries 索引，供 O(1) 删除/重命名同步
        std::unordered_map<std::string, uint32_t> fallbackWatchPathMap;
        // 最近变更（USN / 目录监听实时写入）索引环，空查询切分类时秒出最新文件
        std::vector<uint32_t> recentIndices;
    };

    struct PendingSearch {
        uint64_t gen = 0;
        std::wstring query;
        file_search_logic::FileCategory category = file_search_logic::FileCategory::All;
        size_t maxResults = 120;
        SearchDoneCallback callback;
    };

    void IndexThreadMain(DWORD initialDelayMs, HANDLE stopEvt, HANDLE wakeEvt, const std::wstring& testSingleDir);
    void SearchThreadMain();
    bool BuildNtfsVolume(wchar_t driveLetter, VolumeIndex& outVol);
    bool BuildFallbackVolume(wchar_t driveLetter, VolumeIndex& outVol);
    bool BuildSingleDirectoryVolume(const std::wstring& rootDir, VolumeIndex& outVol);
    void RunDirectoryWatchLoop(const std::vector<std::wstring>& watchDirs, HANDLE stopEvt,
                                       const std::function<void()>& onArmed = nullptr);
    void ApplyFallbackDirectoryChange(const std::wstring& baseDir, const std::wstring& relPath, DWORD action);
    void PollUsnUpdates();
    static size_t CompactVolumeLocked(VolumeIndex& vol, bool force);

    static uint64_t EnsureFallbackDirChainLocked(VolumeIndex& vol, const std::wstring& dirPath, bool isLiveUpdate);
    static uint32_t FindEntryIndexByFrn(const VolumeIndex& vol, uint64_t frn48);
    static bool BuildFullPathUtf8(const VolumeIndex& vol, const CompactEntry& entry, std::string& outFullPath,
                                  std::string& outParentDir);
    void PopulateMetadata(std::vector<FileSearchHit>& hits, bool sortByMtimeDesc, uint64_t cancelToken) const;
    void NotifyStatusChanged();

    mutable std::mutex m_lifecycleMutex;
    bool m_stopping = false;  // 线程退出并清理索引前禁止重启
    mutable std::shared_mutex m_indexMutex;
    std::vector<VolumeIndex> m_volumes;
    std::wstring m_testSingleRootDir;

    std::atomic<bool> m_started{false};
    std::atomic<uint64_t> m_totalItems{0};
    std::atomic<bool> m_indexing{false};
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_realTimeUsn{false};
    std::atomic<int> m_ntfsVolCount{0};
    std::atomic<int> m_fallbackVolCount{0};
    std::atomic<bool> m_windowOpen{false};
    std::atomic<bool> m_stopRequested{false};

    HANDLE m_stopEvent = nullptr;
    HANDLE m_wakeIndexEvent = nullptr;
    std::thread m_indexThread;

    mutable std::mutex m_searchMutex;
    std::condition_variable m_searchCv;
    std::atomic<uint64_t> m_queryGen{0};
    PendingSearch m_pendingSearch;
    bool m_hasPendingSearch = false;
    std::thread m_searchThread;

    mutable std::mutex m_cbMutex;
    StatusChangedCallback m_onStatusChanged;
};
