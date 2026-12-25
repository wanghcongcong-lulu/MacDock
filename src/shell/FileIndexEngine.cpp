#include "pch.h"

#include "core/Log.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "shell/FileIndexEngine.h"

namespace {

constexpr uint64_t kNtfsFrnMask = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kNtfsRootFrn48 = 5ULL;
constexpr size_t kMaxRecentPerVolume = 4096;

bool ShouldSkipNtfsMetaEntry(uint64_t frn48, uint64_t parentFrn48, std::string_view nameUtf8) {
    if (nameUtf8.empty()) return true;
    if (frn48 < 16 && frn48 != kNtfsRootFrn48) return true;
    if (parentFrn48 == kNtfsRootFrn48 && nameUtf8[0] == '$') return true;
    if (nameUtf8 == "." || nameUtf8 == "..") return true;
    return false;
}

std::wstring QueryKnownFolderQuiet(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        out = raw;
    }
    if (raw) CoTaskMemFree(raw);
    return out;
}

std::wstring NormalizeWinPathNoTrail(std::wstring p) {
    for (wchar_t& ch : p) {
        if (ch == L'/') ch = L'\\';
    }
    while (p.size() > 3 && p.back() == L'\\') {
        p.pop_back();
    }
    return p;
}

std::wstring ToLowerCopy(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else {
            ch = static_cast<wchar_t>(towlower(ch));
        }
    }
    return s;
}

wchar_t GetSystemDriveLetterUpper() {
    wchar_t winDir[MAX_PATH]{};
    if (GetWindowsDirectoryW(winDir, ARRAYSIZE(winDir)) >= 2 && winDir[1] == L':') {
        return static_cast<wchar_t>(towupper(winDir[0]));
    }
    return L'C';
}

std::vector<std::wstring> CollectPriorityUserFolders(wchar_t filterDriveUpper = 0, bool watchSubsetOnly = false) {
    static const KNOWNFOLDERID kFullFolders[] = {
        FOLDERID_Desktop,
        FOLDERID_Downloads,
        FOLDERID_Documents,
        FOLDERID_Pictures,
        FOLDERID_Videos,
        FOLDERID_Music,
    };
    static const KNOWNFOLDERID kWatchFolders[] = {
        FOLDERID_Desktop,
        FOLDERID_Downloads,
        FOLDERID_Documents,
    };

    std::vector<std::wstring> raw;
    if (watchSubsetOnly) {
        for (const auto& id : kWatchFolders) {
            if (auto p = QueryKnownFolderQuiet(id); !p.empty()) raw.push_back(std::move(p));
        }
    } else {
        for (const auto& id : kFullFolders) {
            if (auto p = QueryKnownFolderQuiet(id); !p.empty()) raw.push_back(std::move(p));
        }
        if (auto prof = QueryKnownFolderQuiet(FOLDERID_Profile); !prof.empty()) {
            const std::wstring oneDrive = NormalizeWinPathNoTrail(prof) + L"\\OneDrive";
            const DWORD attr = GetFileAttributesW(oneDrive.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                raw.push_back(oneDrive);
            }
        }
    }

    std::vector<std::wstring> result;
    std::unordered_set<std::wstring> seen;
    for (auto& item : raw) {
        std::wstring norm = NormalizeWinPathNoTrail(item);
        if (norm.size() < 3 || norm[1] != L':') continue;
        const wchar_t drv = static_cast<wchar_t>(towupper(norm[0]));
        if (filterDriveUpper != 0 && drv != filterDriveUpper) continue;
        const DWORD attr = GetFileAttributesW(norm.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        const std::wstring key = ToLowerCopy(norm);
        if (seen.insert(key).second) {
            result.push_back(std::move(norm));
        }
    }
    return result;
}

bool ShouldSkipFallbackPathComponents(const std::wstring& fullPathLower, wchar_t driveLetter) {
    // 跳过深层或高噪声系统/缓存/开发依赖路径片段
    static constexpr const wchar_t* kSkipSubstrings[] = {
        L"\\node_modules\\",
        L"\\.git\\",
        L"\\appdata\\local\\temp",
        L"\\appdata\\local\\packages",
        L"\\appdata\\local\\crashdumps",
        L"\\appdata\\local\\microsoft\\edge\\user data",
        L"\\appdata\\local\\google\\chrome\\user data",
        L"\\appdata\\local\\nvidia",
        L"\\appdata\\local\\amd",
        L"\\appdata\\local\\intel",
        L"\\appdata\\roaming\\code\\cache",
        L"\\appdata\\roaming\\code\\cacheddata",
        L"\\steamlibrary\\",
        L"\\steamapps\\",
        L"\\windows\\winsxs",
        L"\\windows\\system32",
        L"\\windows\\syswow64",
    };
    for (const wchar_t* sub : kSkipSubstrings) {
        if (fullPathLower.find(sub) != std::wstring::npos) return true;
    }
    const wchar_t sysDrv = static_cast<wchar_t>(towlower(GetSystemDriveLetterUpper()));
    if (static_cast<wchar_t>(towlower(driveLetter)) == sysDrv) {
        const std::wstring winRoot = std::wstring(1, sysDrv) + L":\\windows";
        if (fullPathLower == winRoot ||
            (fullPathLower.size() > winRoot.size() && fullPathLower.compare(0, winRoot.size(), winRoot) == 0 &&
             fullPathLower[winRoot.size()] == L'\\')) {
            return true;
        }
    }
    return false;
}

uint32_t AppendNameUtf8(std::vector<char>& pool, std::string_view utf8, uint16_t& outLen) {
    const size_t clamped = std::min<size_t>(utf8.size(), 65535);
    const uint32_t offset = static_cast<uint32_t>(pool.size());
    pool.insert(pool.end(), utf8.data(), utf8.data() + clamped);
    outLen = static_cast<uint16_t>(clamped);
    return offset;
}

bool WideToUtf8Fast(const wchar_t* src, int srcLen, std::string& out) {
    out.clear();
    if (!src || srcLen <= 0) return false;
    // 快速纯 ASCII 路径（~75% 文件名）：零 API 调用
    bool ascii = true;
    for (int i = 0; i < srcLen; ++i) {
        if (src[i] >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        out.resize(static_cast<size_t>(srcLen));
        for (int i = 0; i < srcLen; ++i) out[static_cast<size_t>(i)] = static_cast<char>(src[i]);
        return true;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, src, srcLen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    out.resize(static_cast<size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, src, srcLen, out.data(), needed, nullptr, nullptr);
    return true;
}

uint64_t FileTimeToU64(FILETIME ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

}  // namespace

bool FileIndexEngine::ShouldSkipFallbackDirectory(const std::wstring& dirName, const std::wstring& fullPathLower,
                                                  wchar_t driveLetter) {
    if (dirName.empty()) return true;
    if (dirName == L"." || dirName == L"..") return true;

    static constexpr const wchar_t* kBlacklistedDirNames[] = {
        L"$Recycle.Bin",
        L"System Volume Information",
        L"Recovery",
        L"Config.Msi",
        L"MSOCache",
        L"PerfLogs",
        L"$Windows.~BT",
        L"$Windows.~WS",
        L"Windows.old",
        L"WinSxS",
        L"Installer",
        L"Assembly",
        L"ProgramData",
        L"System32",
        L"SysWOW64",
        L"node_modules",
        L".git",
        L".hg",
        L".svn",
        L".vs",
        L".vscode",
        L".idea",
        L"__pycache__",
        L".venv",
        L"venv",
        L".mypy_cache",
        L".pytest_cache",
        L".cache",
        L".gradle",
        L".m2",
        L".npm",
        L".pnpm-store",
        L".yarn",
        L".nuget",
        L"bower_components",
        L".next",
        L".nuxt",
        L".turbo",
        L"CrashDumps",
        L"Code Cache",
        L"GPUCache",
        L"ShaderCache",
        L"Service Worker",
        L"Temp",
        L"tmp",
        L"SteamLibrary",
        L"steamapps",
        L"Epic Games",
    };
    for (const wchar_t* blocked : kBlacklistedDirNames) {
        if (_wcsicmp(dirName.c_str(), blocked) == 0) return true;
    }

    const wchar_t sysDrv = GetSystemDriveLetterUpper();
    if (static_cast<wchar_t>(towupper(driveLetter)) == sysDrv && _wcsicmp(dirName.c_str(), L"Windows") == 0) {
        return true;
    }

    if (!fullPathLower.empty() && ShouldSkipFallbackPathComponents(fullPathLower, driveLetter)) {
        return true;
    }
    return false;
}

FileIndexEngine::~FileIndexEngine() {
    Shutdown();
}

void FileIndexEngine::SetStatusCallback(StatusChangedCallback onStatusChanged) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onStatusChanged = std::move(onStatusChanged);
}

void FileIndexEngine::Start(DWORD initialDelayMs, StatusChangedCallback onStatusChanged) {
    std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
    if (m_stopping) return;
    if (onStatusChanged) {
        std::lock_guard<std::mutex> cbLock(m_cbMutex);
        m_onStatusChanged = std::move(onStatusChanged);
    }
    if (m_indexThread.joinable()) {
        if (initialDelayMs == 0 && m_wakeIndexEvent) {
            SetEvent(m_wakeIndexEvent);
        }
        return;
    }
    m_stopRequested.store(false, std::memory_order_release);
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_wakeIndexEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (m_stopEvent && m_wakeIndexEvent) {
        try {
            m_searchThread = std::thread([this]() { SearchThreadMain(); });
            m_indexThread = std::thread([this, initialDelayMs, stop = m_stopEvent, wake = m_wakeIndexEvent,
                                         root = m_testSingleRootDir]() {
                IndexThreadMain(initialDelayMs, stop, wake, root);
            });
            m_started.store(true, std::memory_order_release);
            return;
        } catch (const std::exception&) {
            {
                std::lock_guard<std::mutex> lock(m_searchMutex);
                m_stopRequested.store(true, std::memory_order_release);
            }
            m_searchCv.notify_all();
            if (m_searchThread.joinable()) m_searchThread.join();
        }
    }
    if (m_stopEvent) CloseHandle(m_stopEvent);
    if (m_wakeIndexEvent) CloseHandle(m_wakeIndexEvent);
    m_stopEvent = m_wakeIndexEvent = nullptr;
    LOG(L"FileIndexEngine: unable to start indexing threads or events.");
}

void FileIndexEngine::StartSingleDirectoryForTesting(const std::wstring& rootDir,
                                                     StatusChangedCallback onStatusChanged) {
    Shutdown();
    {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
        m_testSingleRootDir = NormalizeWinPathNoTrail(rootDir);
    }
    Start(0, std::move(onStatusChanged));
}

void FileIndexEngine::EnsureStartedImmediately() {
    if (!m_started.load(std::memory_order_acquire)) {
        Start(0, nullptr);
        return;
    }
    std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
    if (m_wakeIndexEvent) {
        SetEvent(m_wakeIndexEvent);
    }
}

void FileIndexEngine::SetWindowOpenHint(bool open) {
    m_windowOpen.store(open, std::memory_order_release);
    if (open) {
        EnsureStartedImmediately();
    }
}

void FileIndexEngine::Shutdown() {
    std::thread searchToJoin;
    std::thread indexToJoin;
    HANDLE stopEvt = nullptr;
    HANDLE wakeEvt = nullptr;
    {
        std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
        if (m_stopping) return;
        m_stopping = true;
        // 在等待条件使用的同一把锁下更改退出标记，避免检查条件和睡眠之间丢失唤醒。
        {
            std::lock_guard<std::mutex> searchLock(m_searchMutex);
            m_stopRequested.store(true, std::memory_order_release);
            m_started.store(false, std::memory_order_release);
            m_queryGen.fetch_add(1, std::memory_order_acq_rel);
            m_pendingSearch = {};
            m_hasPendingSearch = false;
        }
        m_windowOpen.store(false, std::memory_order_release);
        if (m_stopEvent) SetEvent(m_stopEvent);
        if (m_wakeIndexEvent) SetEvent(m_wakeIndexEvent);
        m_searchCv.notify_all();
        searchToJoin = std::move(m_searchThread);
        indexToJoin = std::move(m_indexThread);
        stopEvt = m_stopEvent;
        wakeEvt = m_wakeIndexEvent;
        m_stopEvent = nullptr;
        m_wakeIndexEvent = nullptr;
        m_testSingleRootDir.clear();
    }

    if (searchToJoin.joinable()) searchToJoin.join();
    if (indexToJoin.joinable()) indexToJoin.join();

    if (stopEvt) CloseHandle(stopEvt);
    if (wakeEvt) CloseHandle(wakeEvt);
    {
        std::unique_lock<std::shared_mutex> lock(m_indexMutex);
        m_volumes.clear();
    }
    m_totalItems.store(0, std::memory_order_release);
    m_indexing.store(false, std::memory_order_release);
    m_ready.store(false, std::memory_order_release);
    m_realTimeUsn.store(false, std::memory_order_release);
    m_ntfsVolCount.store(0, std::memory_order_release);
    m_fallbackVolCount.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        m_onStatusChanged = nullptr;
    }
    std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
    m_stopping = false;
}

FileIndexStats FileIndexEngine::Stats() const {
    FileIndexStats s{};
    s.totalItems = m_totalItems.load(std::memory_order_acquire);
    s.indexing = m_indexing.load(std::memory_order_acquire);
    s.ready = m_ready.load(std::memory_order_acquire);
    s.realTimeUsn = m_realTimeUsn.load(std::memory_order_acquire);
    s.ntfsVolumeCount = m_ntfsVolCount.load(std::memory_order_acquire);
    s.fallbackVolumeCount = m_fallbackVolCount.load(std::memory_order_acquire);
    return s;
}

void FileIndexEngine::NotifyStatusChanged() {
    StatusChangedCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        cb = m_onStatusChanged;
    }
    if (cb) cb();
}

uint64_t FileIndexEngine::SearchAsync(const std::wstring& query, file_search_logic::FileCategory category,
                                      size_t maxResults, SearchDoneCallback onDone) {
    EnsureStartedImmediately();
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_searchMutex);
        if (!m_started.load(std::memory_order_acquire) || m_stopRequested.load(std::memory_order_acquire)) return 0;
        gen = m_queryGen.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_pendingSearch.gen = gen;
        m_pendingSearch.query = query;
        m_pendingSearch.category = category;
        m_pendingSearch.maxResults = maxResults;
        m_pendingSearch.callback = std::move(onDone);
        m_hasPendingSearch = true;
    }
    m_searchCv.notify_one();
    return gen;
}

void FileIndexEngine::CancelSearch() {
    std::lock_guard<std::mutex> lock(m_searchMutex);
    m_queryGen.fetch_add(1, std::memory_order_acq_rel);
    m_pendingSearch = {};
    m_hasPendingSearch = false;
}

void FileIndexEngine::SearchThreadMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!m_stopRequested.load(std::memory_order_acquire)) {
        PendingSearch task;
        {
            std::unique_lock<std::mutex> lock(m_searchMutex);
            m_searchCv.wait(lock, [this]() {
                return m_stopRequested.load(std::memory_order_acquire) || m_hasPendingSearch;
            });
            if (m_stopRequested.load(std::memory_order_acquire)) break;
            task = std::move(m_pendingSearch);
            m_hasPendingSearch = false;
        }
        if (task.gen != m_queryGen.load(std::memory_order_acquire)) continue;

        std::vector<FileSearchHit> hits = SearchSync(task.query, task.category, task.maxResults, task.gen);
        if (m_stopRequested.load(std::memory_order_acquire)) break;
        if (task.gen != m_queryGen.load(std::memory_order_acquire)) continue;
        if (task.callback) {
            task.callback(task.gen, std::move(hits));
        }
    }
}

void FileIndexEngine::IndexThreadMain(DWORD initialDelayMs, HANDLE stopEvt, HANDLE wakeEvt,
                                      const std::wstring& testSingleDir) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    if (initialDelayMs > 0 && stopEvt && wakeEvt) {
        HANDLE waits[2] = {stopEvt, wakeEvt};
        const DWORD w = WaitForMultipleObjects(2, waits, FALSE, initialDelayMs);
        if (w == WAIT_OBJECT_0 || m_stopRequested.load(std::memory_order_acquire)) return;
    }

    m_indexing.store(true, std::memory_order_release);
    NotifyStatusChanged();

    const ULONGLONG t0 = GetTickCount64();

    // 单元测试专用单目录隔离分支：零全盘扫描，仅索引指定沙箱目录并开启实时目录监听
    if (m_stopRequested.load(std::memory_order_acquire)) return;
    if (!testSingleDir.empty()) {
        VolumeIndex vol{};
        if (BuildSingleDirectoryVolume(testSingleDir, vol)) {
            const uint64_t cnt = vol.liveCount;
            {
                std::unique_lock<std::shared_mutex> lock(m_indexMutex);
                m_volumes.clear();
                m_volumes.push_back(std::move(vol));
            }
            m_totalItems.store(cnt, std::memory_order_release);
            m_fallbackVolCount.store(1, std::memory_order_release);
        }
        m_indexing.store(false, std::memory_order_release);
        RunDirectoryWatchLoop({testSingleDir}, stopEvt, [this]() {
            m_ready.store(true, std::memory_order_release);
            NotifyStatusChanged();
        });
        m_ready.store(true, std::memory_order_release);
        return;
    }

    // 枚举全部本地固定磁盘
    wchar_t drivesBuf[256]{};
    const DWORD drivesLen = GetLogicalDriveStringsW(ARRAYSIZE(drivesBuf) - 1, drivesBuf);
    std::vector<wchar_t> fixedDrives;
    for (const wchar_t* p = drivesBuf; p < drivesBuf + drivesLen && *p; p += wcslen(p) + 1) {
        if (GetDriveTypeW(p) == DRIVE_FIXED && ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z'))) {
            fixedDrives.push_back(static_cast<wchar_t>(towupper(p[0])));
        }
    }

    int ntfsOk = 0;
    int fallbackOk = 0;
    std::vector<std::wstring> watchDirs;
    uint64_t grandTotal = 0;

    for (wchar_t drive : fixedDrives) {
        if (m_stopRequested.load(std::memory_order_acquire)) break;

        wchar_t rootPath[4] = {drive, L':', L'\\', L'\0'};
        wchar_t fsName[32]{};
        const bool isNtfs =
            GetVolumeInformationW(rootPath, nullptr, 0, nullptr, nullptr, nullptr, fsName, ARRAYSIZE(fsName)) &&
            _wcsicmp(fsName, L"NTFS") == 0;

        VolumeIndex vol{};
        bool built = false;
        if (isNtfs) {
            built = BuildNtfsVolume(drive, vol);
            if (built) ++ntfsOk;
        }
        if (!built && !m_stopRequested.load(std::memory_order_acquire)) {
            built = BuildFallbackVolume(drive, vol);
            if (built) {
                ++fallbackOk;
                auto dirs = CollectPriorityUserFolders(drive, true);
                watchDirs.insert(watchDirs.end(), dirs.begin(), dirs.end());
            }
        }
        if (built) {
            grandTotal += vol.liveCount;
            {
                std::unique_lock<std::shared_mutex> lock(m_indexMutex);
                m_volumes.push_back(std::move(vol));
            }
            m_totalItems.store(grandTotal, std::memory_order_release);
            m_ntfsVolCount.store(ntfsOk, std::memory_order_release);
            m_fallbackVolCount.store(fallbackOk, std::memory_order_release);
            m_realTimeUsn.store(ntfsOk > 0, std::memory_order_release);
            NotifyStatusChanged();
        }
    }

    m_indexing.store(false, std::memory_order_release);
    m_ready.store(true, std::memory_order_release);
    const ULONGLONG elapsedMs = GetTickCount64() - t0;
    LOG(L"FileIndexEngine: indexed %llu items across %d NTFS + %d fallback volumes in %llu ms",
        static_cast<unsigned long long>(grandTotal), ntfsOk, fallbackOk,
        static_cast<unsigned long long>(elapsedMs));
    NotifyStatusChanged();

    // 混合卷共用索引线程：同时处理 NTFS 日志与回退卷的用户目录变更。
    if (!m_stopRequested.load(std::memory_order_acquire)) RunDirectoryWatchLoop(watchDirs, stopEvt);
}

bool FileIndexEngine::BuildNtfsVolume(wchar_t driveLetter, VolumeIndex& outVol) {
    wchar_t volPath[16]{};
    swprintf_s(volPath, L"\\\\.\\%c:", driveLetter);
    HANDLE hVol = CreateFileW(volPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false;
    }

    USN_JOURNAL_DATA_V0 journal{};
    DWORD bytesRet = 0;
    if (!DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journal, sizeof(journal), &bytesRet,
                         nullptr)) {
        if (GetLastError() == ERROR_JOURNAL_NOT_ACTIVE) {
            CREATE_USN_JOURNAL_DATA cujd{};
            cujd.MaximumSize = 16ULL * 1024 * 1024;
            cujd.AllocationDelta = 2ULL * 1024 * 1024;
            DeviceIoControl(hVol, FSCTL_CREATE_USN_JOURNAL, &cujd, sizeof(cujd), nullptr, 0, &bytesRet, nullptr);
        }
        if (!DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &journal, sizeof(journal), &bytesRet,
                             nullptr)) {
            CloseHandle(hVol);
            return false;
        }
    }

    outVol = VolumeIndex{};
    outVol.driveLetter = driveLetter;
    outVol.isNtfsLive = true;
    outVol.journalId = journal.UsnJournalID;
    outVol.nextUsn = journal.NextUsn;
    outVol.rootFrn48 = kNtfsRootFrn48;
    outVol.entries.reserve(262144);
    outVol.namePool.reserve(6 * 1024 * 1024);

    // 预留 64KB 枚举缓冲区，高速批量读取全盘 MFT 记录
    std::vector<uint8_t> buf(64 * 1024);
    MFT_ENUM_DATA_V0 med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = journal.NextUsn;

    std::string utf8Scratch;
    utf8Scratch.reserve(256);

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        DWORD outBytes = 0;
        const BOOL ok = DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &med, sizeof(med), buf.data(),
                                        static_cast<DWORD>(buf.size()), &outBytes, nullptr);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_HANDLE_EOF) break;
            CloseHandle(hVol);
            return false;
        }
        if (outBytes <= sizeof(USN)) break;

        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());

        DWORD offset = sizeof(USN);
        while (offset + sizeof(USN_RECORD_V2) <= outBytes) {
            const auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + offset);
            if (rec->RecordLength == 0 || offset + rec->RecordLength > outBytes) break;

            if (rec->MajorVersion == 2 && rec->FileNameLength > 0 &&
                static_cast<DWORD>(rec->FileNameOffset) + rec->FileNameLength <= rec->RecordLength) {
                const uint64_t frn48 = static_cast<uint64_t>(rec->FileReferenceNumber) & kNtfsFrnMask;
                const uint64_t parent48 = static_cast<uint64_t>(rec->ParentFileReferenceNumber) & kNtfsFrnMask;
                const auto* wname =
                    reinterpret_cast<const wchar_t*>(reinterpret_cast<const uint8_t*>(rec) + rec->FileNameOffset);
                const int wlen = static_cast<int>(rec->FileNameLength / sizeof(wchar_t));
                if (WideToUtf8Fast(wname, wlen, utf8Scratch) &&
                    !ShouldSkipNtfsMetaEntry(frn48, parent48, utf8Scratch)) {
                    const bool isDir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    CompactEntry e{};
                    e.frn48 = frn48;
                    e.parentFrn48 = parent48;
                    e.nameOffset = AppendNameUtf8(outVol.namePool, utf8Scratch, e.nameLen);
                    e.category = static_cast<uint8_t>(
                        file_search_logic::ClassifyFileCategory(utf8Scratch, isDir));
                    e.flags = isDir ? kFlagDir : 0;
                    outVol.entries.push_back(e);
                }
            }
            offset += rec->RecordLength;
        }
    }

    CloseHandle(hVol);
    if (m_stopRequested.load(std::memory_order_acquire)) return false;

    // 确认初始表严格按 frn48 升序（通常 MFT 枚举天然升序，仅极罕见非单调时排序）
    const bool alreadySorted = std::is_sorted(
        outVol.entries.begin(), outVol.entries.end(),
        [](const CompactEntry& a, const CompactEntry& b) { return a.frn48 < b.frn48; });
    if (!alreadySorted) {
        std::sort(outVol.entries.begin(), outVol.entries.end(),
                  [](const CompactEntry& a, const CompactEntry& b) { return a.frn48 < b.frn48; });
    }
    outVol.initialSortedCount = outVol.entries.size();
    outVol.liveCount = outVol.entries.size();
    outVol.entries.shrink_to_fit();
    outVol.namePool.shrink_to_fit();
    return true;
}

uint64_t FileIndexEngine::EnsureFallbackDirChainLocked(VolumeIndex& vol, const std::wstring& dirPath,
                                                       bool isLiveUpdate) {
    const std::wstring norm = NormalizeWinPathNoTrail(dirPath);
    if (norm.size() <= 3 || norm[1] != L':') return vol.rootFrn48;

    const std::string fullKeyUtf8 = Str::ToUtf8(ToLowerCopy(norm));
    if (auto it = vol.fallbackDirFrnMap.find(fullKeyUtf8); it != vol.fallbackDirFrnMap.end()) {
        return it->second;
    }

    uint64_t curParent = vol.rootFrn48;
    std::wstring curAccum = norm.substr(0, 2);
    size_t pos = 3;
    std::string utf8Scratch;
    while (pos < norm.size()) {
        const size_t slash = norm.find(L'\\', pos);
        const size_t end = (slash == std::wstring::npos) ? norm.size() : slash;
        if (end > pos) {
            const std::wstring seg = norm.substr(pos, end - pos);
            curAccum.push_back(L'\\');
            curAccum.append(seg);
            const std::string keyUtf8 = Str::ToUtf8(ToLowerCopy(curAccum));
            if (auto it = vol.fallbackDirFrnMap.find(keyUtf8); it != vol.fallbackDirFrnMap.end()) {
                curParent = it->second;
            } else if (WideToUtf8Fast(seg.c_str(), static_cast<int>(seg.size()), utf8Scratch) && !utf8Scratch.empty()) {
                const uint64_t myId = vol.nextSynthFrn++;
                CompactEntry e{};
                e.frn48 = myId;
                e.parentFrn48 = curParent;
                e.nameOffset = AppendNameUtf8(vol.namePool, utf8Scratch, e.nameLen);
                e.category = static_cast<uint8_t>(file_search_logic::FileCategory::Folder);
                e.flags = kFlagDir;
                const uint32_t idx = static_cast<uint32_t>(vol.entries.size());
                vol.entries.push_back(e);
                ++vol.liveCount;
                vol.fallbackDirFrnMap[keyUtf8] = myId;
                if (isLiveUpdate) {
                    vol.liveFrnMap[myId] = idx;
                    vol.fallbackWatchPathMap[keyUtf8] = idx;
                }
                curParent = myId;
            }
        }
        if (slash == std::wstring::npos) break;
        pos = slash + 1;
    }
    return curParent;
}

bool FileIndexEngine::BuildFallbackVolume(wchar_t driveLetter, VolumeIndex& outVol) {
    outVol = VolumeIndex{};
    outVol.driveLetter = driveLetter;
    outVol.isNtfsLive = false;
    outVol.rootFrn48 = 1;
    outVol.nextSynthFrn = 2;
    outVol.entries.reserve(32768);
    outVol.namePool.reserve(1024 * 1024);

    constexpr size_t kPriorityUserQuota = 120000;
    constexpr size_t kMaxFallbackEntries = 200000;
    constexpr int kMaxPriorityDepth = 12;
    constexpr int kMaxDriveDepth = 9;

    std::unordered_set<std::wstring> visitedDirs;
    visitedDirs.reserve(4096);
    std::string utf8Scratch;

    struct QueueItem {
        std::wstring dirWithTrail;
        uint64_t parentId = 1;
        int depth = 0;
    };

    auto scanTreeBfs = [&](const std::wstring& startDir, size_t entryQuota, int maxDepth, bool trackWatchMap) {
        const std::wstring normStart = NormalizeWinPathNoTrail(startDir);
        const std::wstring normStartLower = ToLowerCopy(normStart);
        if (!visitedDirs.insert(normStartLower).second) return;

        const uint64_t startFrn = EnsureFallbackDirChainLocked(outVol, normStart, false);
        std::vector<QueueItem> queue;
        queue.reserve(1024);
        std::wstring startWithTrail = normStart;
        if (startWithTrail.empty() || startWithTrail.back() != L'\\') startWithTrail.push_back(L'\\');
        queue.push_back({std::move(startWithTrail), startFrn, 0});

        size_t head = 0;
        while (head < queue.size() && outVol.entries.size() < entryQuota &&
               !m_stopRequested.load(std::memory_order_acquire)) {
            const std::wstring dirPath = queue[head].dirWithTrail;
            const uint64_t parentId = queue[head].parentId;
            const int curDepth = queue[head].depth;
            ++head;

            const std::wstring pattern = dirPath + L"*";
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                            FIND_FIRST_EX_LARGE_FETCH);
            if (hFind == INVALID_HANDLE_VALUE) continue;

            do {
                if (m_stopRequested.load(std::memory_order_acquire)) break;
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

                const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const std::wstring childPathNoTrail = dirPath + fd.cFileName;
                const std::wstring childLower = ToLowerCopy(childPathNoTrail);
                if (isDir) {
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
                    if (ShouldSkipFallbackDirectory(fd.cFileName, childLower, driveLetter)) continue;
                    if (visitedDirs.count(childLower) > 0) continue;
                }

                const int wlen = static_cast<int>(wcslen(fd.cFileName));
                if (!WideToUtf8Fast(fd.cFileName, wlen, utf8Scratch) || utf8Scratch.empty()) continue;

                const std::string dirKeyUtf8 = isDir ? Str::ToUtf8(childLower) : std::string{};
                uint64_t myId = 0;
                if (isDir) {
                    if (auto existIt = outVol.fallbackDirFrnMap.find(dirKeyUtf8);
                        existIt != outVol.fallbackDirFrnMap.end()) {
                        myId = existIt->second;
                        if (curDepth < maxDepth && outVol.entries.size() < entryQuota) {
                            visitedDirs.insert(childLower);
                            queue.push_back({childPathNoTrail + L"\\", myId, curDepth + 1});
                        }
                        continue;
                    }
                }

                myId = outVol.nextSynthFrn++;
                CompactEntry e{};
                e.frn48 = myId;
                e.parentFrn48 = parentId;
                e.nameOffset = AppendNameUtf8(outVol.namePool, utf8Scratch, e.nameLen);
                e.category =
                    static_cast<uint8_t>(file_search_logic::ClassifyFileCategory(utf8Scratch, isDir));
                e.flags = isDir ? kFlagDir : 0;
                const uint32_t idx = static_cast<uint32_t>(outVol.entries.size());
                outVol.entries.push_back(e);
                ++outVol.liveCount;

                if (isDir) {
                    outVol.fallbackDirFrnMap[dirKeyUtf8] = myId;
                    if (trackWatchMap) {
                        outVol.fallbackWatchPathMap[dirKeyUtf8] = idx;
                    }
                    if (curDepth < maxDepth && outVol.entries.size() < entryQuota) {
                        visitedDirs.insert(childLower);
                        queue.push_back({childPathNoTrail + L"\\", myId, curDepth + 1});
                    }
                } else if (trackWatchMap) {
                    outVol.fallbackWatchPathMap[Str::ToUtf8(childLower)] = idx;
                }
            } while (FindNextFileW(hFind, &fd) && outVol.entries.size() < entryQuota);
            FindClose(hFind);
        }
    };

    // 阶段 1：优先索引当前盘符上的高价值用户目录（桌面 / 下载 / 文档 / 图片 / 视频 / 音乐 / OneDrive），
    // 确保非管理员环境下日常文件毫秒级建好索引且绝不被开发缓存或系统目录抢占配额！
    const std::vector<std::wstring> priorityDirs = CollectPriorityUserFolders(driveLetter, false);
    for (const auto& pf : priorityDirs) {
        if (m_stopRequested.load(std::memory_order_acquire)) break;
        if (outVol.entries.size() >= kPriorityUserQuota) break;
        scanTreeBfs(pf, kPriorityUserQuota, kMaxPriorityDepth, true);
    }

    // 阶段 2：在跳过完整黑名单与已扫目录的前提下，轻量补扫当前盘符剩余浅层目录
    if (!m_stopRequested.load(std::memory_order_acquire) && outVol.entries.size() < kMaxFallbackEntries) {
        wchar_t rootBuf[4] = {driveLetter, L':', L'\\', L'\0'};
        scanTreeBfs(rootBuf, kMaxFallbackEntries, kMaxDriveDepth, false);
    }

    outVol.initialSortedCount = outVol.entries.size();
    outVol.liveCount = outVol.entries.size();
    return !outVol.entries.empty();
}

bool FileIndexEngine::BuildSingleDirectoryVolume(const std::wstring& rootDir, VolumeIndex& outVol) {
    const std::wstring norm = NormalizeWinPathNoTrail(rootDir);
    if (norm.size() < 3 || norm[1] != L':') return false;

    outVol = VolumeIndex{};
    outVol.driveLetter = static_cast<wchar_t>(towupper(norm[0]));
    outVol.isNtfsLive = false;
    outVol.rootFrn48 = 1;
    outVol.nextSynthFrn = 2;

    const uint64_t rootFrn = EnsureFallbackDirChainLocked(outVol, norm, false);
    std::vector<std::pair<std::wstring, uint64_t>> queue;
    queue.emplace_back(norm + L"\\", rootFrn);

    std::string utf8Scratch;
    size_t head = 0;
    while (head < queue.size() && outVol.entries.size() < 50000 &&
           !m_stopRequested.load(std::memory_order_acquire)) {
        const std::wstring dirPath = queue[head].first;
        const uint64_t parentId = queue[head].second;
        ++head;

        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileExW((dirPath + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) continue;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const std::wstring childPath = dirPath + fd.cFileName;
            const std::wstring childLower = ToLowerCopy(childPath);
            if (isDir) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
                if (ShouldSkipFallbackDirectory(fd.cFileName, L"", outVol.driveLetter)) continue;
            }
            const int wlen = static_cast<int>(wcslen(fd.cFileName));
            if (!WideToUtf8Fast(fd.cFileName, wlen, utf8Scratch) || utf8Scratch.empty()) continue;

            const uint64_t myId = outVol.nextSynthFrn++;
            CompactEntry e{};
            e.frn48 = myId;
            e.parentFrn48 = parentId;
            e.nameOffset = AppendNameUtf8(outVol.namePool, utf8Scratch, e.nameLen);
            e.category = static_cast<uint8_t>(file_search_logic::ClassifyFileCategory(utf8Scratch, isDir));
            e.flags = isDir ? kFlagDir : 0;
            const uint32_t idx = static_cast<uint32_t>(outVol.entries.size());
            outVol.entries.push_back(e);
            ++outVol.liveCount;

            const std::string keyUtf8 = Str::ToUtf8(childLower);
            outVol.fallbackWatchPathMap[keyUtf8] = idx;
            if (isDir) {
                outVol.fallbackDirFrnMap[keyUtf8] = myId;
                queue.emplace_back(childPath + L"\\", myId);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    outVol.initialSortedCount = outVol.entries.size();
    outVol.liveCount = outVol.entries.size();
    return true;
}

void FileIndexEngine::ApplyFallbackDirectoryChange(const std::wstring& baseDir, const std::wstring& relPath,
                                                   DWORD action) {
    if (baseDir.empty() || relPath.empty()) return;
    const std::wstring normBase = NormalizeWinPathNoTrail(baseDir);
    if (normBase.size() < 3 || normBase[1] != L':') return;
    const wchar_t drv = static_cast<wchar_t>(towupper(normBase[0]));

    // 仅对被监听根目录之下的相对路径各段执行黑名单过滤（避免父目录本身如测试沙箱 %TEMP% 误伤）
    {
        std::wstring relNorm = relPath;
        for (wchar_t& ch : relNorm) {
            if (ch == L'/') ch = L'\\';
        }
        size_t pos = 0;
        while (pos < relNorm.size()) {
            const size_t slash = relNorm.find(L'\\', pos);
            const size_t end = (slash == std::wstring::npos) ? relNorm.size() : slash;
            if (end > pos) {
                const std::wstring seg = relNorm.substr(pos, end - pos);
                if (ShouldSkipFallbackDirectory(seg, L"", drv)) return;
            }
            if (slash == std::wstring::npos) break;
            pos = slash + 1;
        }
    }

    const std::wstring norm = NormalizeWinPathNoTrail(normBase + L"\\" + relPath);
    if (norm.size() < 4 || norm[1] != L':') return;

    const std::wstring normLower = ToLowerCopy(norm);
    const size_t slash = norm.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= norm.size()) return;
    const std::wstring parentW = norm.substr(0, slash);
    const std::wstring leafW = norm.substr(slash + 1);

    std::string leafUtf8;
    if (!WideToUtf8Fast(leafW.c_str(), static_cast<int>(leafW.size()), leafUtf8) || leafUtf8.empty()) return;
    const std::string fullKeyUtf8 = Str::ToUtf8(normLower);

    bool changed = false;
    uint64_t totalLive = 0;
    {
        std::unique_lock<std::shared_mutex> lock(m_indexMutex);
        VolumeIndex* targetVol = nullptr;
        for (auto& v : m_volumes) {
            if (!v.isNtfsLive && v.driveLetter == drv) {
                targetVol = &v;
                break;
            }
        }
        if (!targetVol) return;
        VolumeIndex& vol = *targetVol;

        if (action == FILE_ACTION_REMOVED || action == FILE_ACTION_RENAMED_OLD_NAME) {
            auto it = vol.fallbackWatchPathMap.find(fullKeyUtf8);
            if (it != vol.fallbackWatchPathMap.end() && it->second < vol.entries.size()) {
                CompactEntry& e = vol.entries[it->second];
                if ((e.flags & kFlagDeleted) == 0) {
                    e.flags |= kFlagDeleted;
                    if (vol.liveCount > 0) --vol.liveCount;
                    changed = true;
                }
            } else {
                const std::string parentKeyUtf8 = Str::ToUtf8(ToLowerCopy(parentW));
                auto pit = vol.fallbackDirFrnMap.find(parentKeyUtf8);
                if (pit != vol.fallbackDirFrnMap.end()) {
                    const uint64_t pFrn = pit->second;
                    for (uint32_t i = 0; i < vol.entries.size(); ++i) {
                        CompactEntry& e = vol.entries[i];
                        if ((e.flags & kFlagDeleted) != 0 || e.parentFrn48 != pFrn) continue;
                        const std::string_view nameView(vol.namePool.data() + e.nameOffset, e.nameLen);
                        if (nameView.size() == leafUtf8.size() &&
                            _strnicmp(nameView.data(), leafUtf8.data(), leafUtf8.size()) == 0) {
                            e.flags |= kFlagDeleted;
                            if (vol.liveCount > 0) --vol.liveCount;
                            changed = true;
                            break;
                        }
                    }
                }
            }
            vol.fallbackDirFrnMap.erase(fullKeyUtf8);
        } else if (action == FILE_ACTION_ADDED || action == FILE_ACTION_RENAMED_NEW_NAME) {
            const DWORD attr = GetFileAttributesW(norm.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) return;
            const bool isDir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const uint64_t parentFrn = EnsureFallbackDirChainLocked(vol, parentW, true);

            auto it = vol.fallbackWatchPathMap.find(fullKeyUtf8);
            if (it != vol.fallbackWatchPathMap.end() && it->second < vol.entries.size()) {
                CompactEntry& e = vol.entries[it->second];
                const bool wasDeleted = (e.flags & kFlagDeleted) != 0;
                e.parentFrn48 = parentFrn;
                e.nameOffset = AppendNameUtf8(vol.namePool, leafUtf8, e.nameLen);
                e.category = static_cast<uint8_t>(file_search_logic::ClassifyFileCategory(leafUtf8, isDir));
                e.flags = isDir ? kFlagDir : 0;
                if (wasDeleted) ++vol.liveCount;
                if (isDir) vol.fallbackDirFrnMap[fullKeyUtf8] = e.frn48;
                vol.recentIndices.push_back(it->second);
            } else {
                const uint64_t myFrn = vol.nextSynthFrn++;
                CompactEntry e{};
                e.frn48 = myFrn;
                e.parentFrn48 = parentFrn;
                e.nameOffset = AppendNameUtf8(vol.namePool, leafUtf8, e.nameLen);
                e.category = static_cast<uint8_t>(file_search_logic::ClassifyFileCategory(leafUtf8, isDir));
                e.flags = isDir ? kFlagDir : 0;
                const uint32_t idx = static_cast<uint32_t>(vol.entries.size());
                vol.entries.push_back(e);
                vol.liveFrnMap[myFrn] = idx;
                vol.fallbackWatchPathMap[fullKeyUtf8] = idx;
                if (isDir) vol.fallbackDirFrnMap[fullKeyUtf8] = myFrn;
                ++vol.liveCount;
                vol.recentIndices.push_back(idx);
            }
            if (vol.recentIndices.size() > kMaxRecentPerVolume) {
                vol.recentIndices.erase(vol.recentIndices.begin(),
                                        vol.recentIndices.begin() + kMaxRecentPerVolume / 2);
            }
            changed = true;
        } else if (action == FILE_ACTION_MODIFIED) {
            auto it = vol.fallbackWatchPathMap.find(fullKeyUtf8);
            if (it != vol.fallbackWatchPathMap.end() && it->second < vol.entries.size() &&
                (vol.entries[it->second].flags & kFlagDeleted) == 0) {
                vol.recentIndices.push_back(it->second);
                if (vol.recentIndices.size() > kMaxRecentPerVolume) {
                    vol.recentIndices.erase(vol.recentIndices.begin(),
                                            vol.recentIndices.begin() + kMaxRecentPerVolume / 2);
                }
            }
        }

        if (changed) {
            CompactVolumeLocked(vol, false);
            for (const auto& v : m_volumes) totalLive += v.liveCount;
        }
    }

    if (changed) {
        m_totalItems.store(totalLive, std::memory_order_release);
        NotifyStatusChanged();
    }
}

size_t FileIndexEngine::CompactVolumeLocked(VolumeIndex& vol, bool force) {
    const size_t total = vol.entries.size();
    const size_t dead = (total > static_cast<size_t>(vol.liveCount))
                            ? (total - static_cast<size_t>(vol.liveCount))
                            : 0;
    if (!force) {
        const size_t deadThreshold = std::max<size_t>(4096, total / 4);
        size_t liveNameBytes = 0;
        bool poolBloated = false;
        if (vol.namePool.size() > 16ULL * 1024ULL * 1024ULL) {
            for (const auto& e : vol.entries) {
                if ((e.flags & kFlagDeleted) == 0) liveNameBytes += e.nameLen;
            }
            poolBloated = (vol.namePool.size() > liveNameBytes + (vol.namePool.size() / 3));
        }
        if (dead < deadThreshold && !poolBloated) return 0;
    } else if (dead == 0) {
        return 0;
    }

    std::vector<uint32_t> remap(total, UINT32_MAX);
    std::vector<CompactEntry> newEntries;
    newEntries.reserve(static_cast<size_t>(vol.liveCount));
    std::vector<char> newPool;
    newPool.reserve(vol.namePool.size() > 0 ? std::min(vol.namePool.size(), static_cast<size_t>(vol.liveCount) * 32) : 0);

    for (size_t i = 0; i < total; ++i) {
        const CompactEntry& old = vol.entries[i];
        if ((old.flags & kFlagDeleted) != 0) continue;
        CompactEntry copy = old;
        if (old.nameLen > 0 && static_cast<size_t>(old.nameOffset) + old.nameLen <= vol.namePool.size()) {
            const std::string_view sv(vol.namePool.data() + old.nameOffset, old.nameLen);
            copy.nameOffset = AppendNameUtf8(newPool, sv, copy.nameLen);
        } else {
            copy.nameOffset = 0;
            copy.nameLen = 0;
        }
        remap[i] = static_cast<uint32_t>(newEntries.size());
        newEntries.push_back(copy);
    }

    // 保持前缀有序以继续支持 O(log N) 二分查找：整体按 frn48 排序并同步建立最终下标映射
    std::vector<uint32_t> order(newEntries.size());
    for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return newEntries[a].frn48 < newEntries[b].frn48;
    });

    std::vector<CompactEntry> sortedEntries;
    sortedEntries.reserve(newEntries.size());
    std::vector<uint32_t> newToSorted(newEntries.size(), UINT32_MAX);
    for (uint32_t s = 0; s < order.size(); ++s) {
        newToSorted[order[s]] = s;
        sortedEntries.push_back(newEntries[order[s]]);
    }

    auto translateOldIdx = [&](uint32_t oldIdx) -> uint32_t {
        if (oldIdx >= remap.size()) return UINT32_MAX;
        const uint32_t mid = remap[oldIdx];
        if (mid == UINT32_MAX || mid >= newToSorted.size()) return UINT32_MAX;
        return newToSorted[mid];
    };

    vol.entries = std::move(sortedEntries);
    vol.entries.shrink_to_fit();
    vol.namePool = std::move(newPool);
    vol.namePool.shrink_to_fit();
    vol.initialSortedCount = vol.entries.size();
    vol.liveCount = vol.entries.size();
    vol.liveFrnMap.clear();

    if (!vol.fallbackWatchPathMap.empty()) {
        std::unordered_map<std::string, uint32_t> rebuiltWatch;
        rebuiltWatch.reserve(vol.fallbackWatchPathMap.size());
        for (const auto& [pathKey, oldIdx] : vol.fallbackWatchPathMap) {
            const uint32_t nextIdx = translateOldIdx(oldIdx);
            if (nextIdx != UINT32_MAX) {
                rebuiltWatch.emplace(pathKey, nextIdx);
            }
        }
        vol.fallbackWatchPathMap = std::move(rebuiltWatch);
    }

    if (!vol.recentIndices.empty()) {
        std::vector<uint32_t> rebuiltRecent;
        rebuiltRecent.reserve(vol.recentIndices.size());
        for (uint32_t oldIdx : vol.recentIndices) {
            const uint32_t nextIdx = translateOldIdx(oldIdx);
            if (nextIdx != UINT32_MAX) rebuiltRecent.push_back(nextIdx);
        }
        vol.recentIndices = std::move(rebuiltRecent);
    }

    return dead;
}

size_t FileIndexEngine::CompactForTesting() {
    std::unique_lock<std::shared_mutex> lock(m_indexMutex);
    size_t reclaimed = 0;
    uint64_t totalLive = 0;
    for (auto& vol : m_volumes) {
        reclaimed += CompactVolumeLocked(vol, true);
        totalLive += vol.liveCount;
    }
    m_totalItems.store(totalLive, std::memory_order_release);
    return reclaimed;
}

void FileIndexEngine::RunDirectoryWatchLoop(const std::vector<std::wstring>& watchDirs, HANDLE stopEvt,
                                                    const std::function<void()>& onArmed) {
    struct WatchSlot {
        std::wstring baseDir;
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEvent = nullptr;
        OVERLAPPED ov{};
        std::vector<uint32_t> buffer;  // 4 字节对齐，满足 FILE_NOTIFY_INFORMATION 对齐要求
        bool pending = false;
    };

    std::vector<std::unique_ptr<WatchSlot>> slots;
    constexpr DWORD kWatchFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                   FILE_NOTIFY_CHANGE_LAST_WRITE;

    auto armSlot = [&](WatchSlot& s) -> bool {
        ResetEvent(s.hEvent);
        s.ov = OVERLAPPED{};
        s.ov.hEvent = s.hEvent;
        DWORD bytesDummy = 0;
        const BOOL ok = ReadDirectoryChangesW(s.hDir, s.buffer.data(),
                                              static_cast<DWORD>(s.buffer.size() * sizeof(uint32_t)), TRUE,
                                              kWatchFilter, &bytesDummy, &s.ov, nullptr);
        s.pending = (ok != FALSE);
        return s.pending;
    };

    for (const auto& dir : watchDirs) {
        if (slots.size() >= 8) break;
        const std::wstring norm = NormalizeWinPathNoTrail(dir);
        HANDLE hDir = CreateFileW(norm.c_str(), FILE_LIST_DIRECTORY,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (hDir == INVALID_HANDLE_VALUE) continue;
        HANDLE hEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEvt) {
            CloseHandle(hDir);
            continue;
        }
        auto slot = std::make_unique<WatchSlot>();
        slot->baseDir = norm;
        slot->hDir = hDir;
        slot->hEvent = hEvt;
        slot->buffer.resize(8192);  // 32 KB
        if (armSlot(*slot)) {
            slots.push_back(std::move(slot));
        } else {
            CloseHandle(hEvt);
            CloseHandle(hDir);
        }
    }

    if (onArmed) onArmed();
    const bool pollUsn = m_realTimeUsn.load(std::memory_order_acquire);
    if (slots.empty() && !pollUsn) return;
    const auto pollInterval = [this]() -> ULONGLONG {
        return m_windowOpen.load(std::memory_order_acquire) ? 300ULL : 1200ULL;
    };
    ULONGLONG nextPoll = GetTickCount64() + pollInterval();

    std::vector<HANDLE> waitHandles;
    waitHandles.reserve(1 + slots.size());
    waitHandles.push_back(stopEvt);
    for (const auto& s : slots) waitHandles.push_back(s->hEvent);

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        DWORD timeout = INFINITE;
        if (pollUsn) {
            const auto now = GetTickCount64();
            if (now >= nextPoll) {
                if (m_windowOpen.load(std::memory_order_acquire) || !perf_state::ShouldSkipHeavyTelemetry()) {
                    PollUsnUpdates();
                }
                nextPoll = GetTickCount64() + pollInterval();
                continue;
            }
            timeout = static_cast<DWORD>(nextPoll - now);
        }
        const DWORD w = WaitForMultipleObjects(static_cast<DWORD>(waitHandles.size()), waitHandles.data(), FALSE,
                                               timeout);
        if (w == WAIT_TIMEOUT) continue;
        if (w == WAIT_OBJECT_0 || m_stopRequested.load(std::memory_order_acquire)) break;
        if (w >= WAIT_OBJECT_0 + 1 && w < WAIT_OBJECT_0 + static_cast<DWORD>(waitHandles.size())) {
            const size_t idx = static_cast<size_t>(w - (WAIT_OBJECT_0 + 1));
            WatchSlot& slot = *slots[idx];
            slot.pending = false;
            DWORD bytesTransferred = 0;
            if (GetOverlappedResult(slot.hDir, &slot.ov, &bytesTransferred, FALSE) && bytesTransferred > 0) {
                const uint8_t* ptr = reinterpret_cast<const uint8_t*>(slot.buffer.data());
                DWORD offset = 0;
                while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= bytesTransferred) {
                    const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr + offset);
                    const size_t nameChars = fni->FileNameLength / sizeof(wchar_t);
                    if (nameChars > 0 &&
                        offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + fni->FileNameLength <=
                            bytesTransferred) {
                        const std::wstring rel(fni->FileName, nameChars);
                        ApplyFallbackDirectoryChange(slot.baseDir, rel, fni->Action);
                    }
                    if (fni->NextEntryOffset == 0) break;
                    offset += fni->NextEntryOffset;
                }
            }
            if (!m_stopRequested.load(std::memory_order_acquire) && !armSlot(slot)) {
                // 目录已移除或不再可读。移除无效等待项，其他目录及 USN 继续工作。
                CloseHandle(slot.hDir);
                CloseHandle(slot.hEvent);
                slots.erase(slots.begin() + static_cast<ptrdiff_t>(idx));
                waitHandles.erase(waitHandles.begin() + static_cast<ptrdiff_t>(idx + 1));
                if (slots.empty() && !pollUsn) break;
            }
        } else {
            break;
        }
    }

    // 安全取消全部异步 I/O 并等待完成，杜绝线程退出后悬空 OVERLAPPED 写坏栈/堆内存
    for (auto& s : slots) {
        if (s->pending) {
            CancelIoEx(s->hDir, &s->ov);
            DWORD dummy = 0;
            GetOverlappedResult(s->hDir, &s->ov, &dummy, TRUE);
            s->pending = false;
        }
        if (s->hEvent) CloseHandle(s->hEvent);
        if (s->hDir != INVALID_HANDLE_VALUE) CloseHandle(s->hDir);
    }
}

void FileIndexEngine::PollUsnUpdates() {
    size_t volCount = 0;
    {
        std::shared_lock<std::shared_mutex> lock(m_indexMutex);
        volCount = m_volumes.size();
    }

    bool anyChanged = false;
    uint64_t totalLive = 0;
    for (size_t vi = 0; vi < volCount; ++vi) {
        if (m_stopRequested.load(std::memory_order_acquire)) return;

        wchar_t drive = L'C';
        uint64_t journalId = 0;
        USN startUsn = 0;
        bool isLive = false;
        {
            std::shared_lock<std::shared_mutex> lock(m_indexMutex);
            if (vi >= m_volumes.size()) break;
            drive = m_volumes[vi].driveLetter;
            journalId = m_volumes[vi].journalId;
            startUsn = m_volumes[vi].nextUsn;
            isLive = m_volumes[vi].isNtfsLive;
        }
        if (!isLive) continue;

        // 锁外拉取本次增量 USN 记录，避免在 IO 期间占用索引锁
        wchar_t volPath[16]{};
        swprintf_s(volPath, L"\\\\.\\%c:", drive);
        HANDLE hVol = CreateFileW(volPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) continue;

        struct UsnDelta {
            uint64_t frn48 = 0;
            uint64_t parentFrn48 = 0;
            DWORD reason = 0;
            bool isDir = false;
            std::string nameUtf8;
        };
        std::vector<UsnDelta> deltas;
        std::vector<uint8_t> buf(32 * 1024);
        USN curUsn = startUsn;
        std::string utf8Scratch;

        for (int round = 0; round < 6 && !m_stopRequested.load(std::memory_order_acquire); ++round) {
            READ_USN_JOURNAL_DATA_V0 ruj{};
            ruj.StartUsn = curUsn;
            ruj.ReasonMask = USN_REASON_FILE_CREATE | USN_REASON_FILE_DELETE | USN_REASON_RENAME_NEW_NAME |
                             USN_REASON_RENAME_OLD_NAME | USN_REASON_DATA_OVERWRITE | USN_REASON_DATA_EXTEND |
                             USN_REASON_BASIC_INFO_CHANGE;
            ruj.ReturnOnlyOnClose = FALSE;
            ruj.Timeout = 0;
            ruj.BytesToWaitFor = 0;
            ruj.UsnJournalID = journalId;

            DWORD outBytes = 0;
            bool needRebuildVolume = false;
            if (!DeviceIoControl(hVol, FSCTL_READ_USN_JOURNAL, &ruj, sizeof(ruj), buf.data(),
                                 static_cast<DWORD>(buf.size()), &outBytes, nullptr)) {
                const DWORD err = GetLastError();
                // 模块9 #4：捕获 USN 日志回绕/删除（ERROR_JOURNAL_ENTRY_DELETED=1181 等），自动全量重建该卷防止永久僵尸化！
                if (err == ERROR_JOURNAL_ENTRY_DELETED || err == ERROR_JOURNAL_NOT_ACTIVE ||
                    err == ERROR_JOURNAL_DELETE_IN_PROGRESS) {
                    needRebuildVolume = true;
                }
                if (needRebuildVolume) {
                    CloseHandle(hVol);
                    hVol = INVALID_HANDLE_VALUE;
                    VolumeIndex rebuilt{};
                    if (!m_stopRequested.load(std::memory_order_acquire) && BuildNtfsVolume(drive, rebuilt)) {
                        std::unique_lock<std::shared_mutex> lock(m_indexMutex);
                        if (vi < m_volumes.size() && m_volumes[vi].driveLetter == drive) {
                            m_volumes[vi] = std::move(rebuilt);
                            anyChanged = true;
                        }
                        LOG(L"FileIndexEngine: USN journal wrapped/reset on %c:, rebuilt NTFS index automatically",
                            drive);
                    }
                    deltas.clear();
                    curUsn = startUsn;
                }
                break;
            }
            if (outBytes <= sizeof(USN)) break;

            const USN next = *reinterpret_cast<const USN*>(buf.data());
            if (next <= curUsn) break;
            curUsn = next;

            DWORD offset = sizeof(USN);
            while (offset + sizeof(USN_RECORD_V2) <= outBytes) {
                const auto* rec = reinterpret_cast<const USN_RECORD_V2*>(buf.data() + offset);
                if (rec->RecordLength == 0 || offset + rec->RecordLength > outBytes) break;
                if (rec->MajorVersion == 2 && rec->FileNameLength > 0 &&
                    static_cast<DWORD>(rec->FileNameOffset) + rec->FileNameLength <= rec->RecordLength) {
                    const uint64_t frn48 = static_cast<uint64_t>(rec->FileReferenceNumber) & kNtfsFrnMask;
                    const uint64_t parent48 =
                        static_cast<uint64_t>(rec->ParentFileReferenceNumber) & kNtfsFrnMask;
                    const auto* wname = reinterpret_cast<const wchar_t*>(
                        reinterpret_cast<const uint8_t*>(rec) + rec->FileNameOffset);
                    const int wlen = static_cast<int>(rec->FileNameLength / sizeof(wchar_t));
                    if (WideToUtf8Fast(wname, wlen, utf8Scratch) &&
                        !ShouldSkipNtfsMetaEntry(frn48, parent48, utf8Scratch)) {
                        UsnDelta d{};
                        d.frn48 = frn48;
                        d.parentFrn48 = parent48;
                        d.reason = rec->Reason;
                        d.isDir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        d.nameUtf8 = utf8Scratch;
                        deltas.push_back(std::move(d));
                    }
                }
                offset += rec->RecordLength;
            }
            if (outBytes < buf.size() / 2) break;
        }
        if (hVol != INVALID_HANDLE_VALUE) {
            CloseHandle(hVol);
        }

        if (curUsn != startUsn || !deltas.empty()) {
            std::unique_lock<std::shared_mutex> lock(m_indexMutex);
            if (vi < m_volumes.size()) {
                VolumeIndex& vol = m_volumes[vi];
                vol.nextUsn = curUsn;
                for (const auto& d : deltas) {
                    const uint32_t existing = FindEntryIndexByFrn(vol, d.frn48);
                    if ((d.reason & USN_REASON_FILE_DELETE) != 0) {
                        if (existing != UINT32_MAX && (vol.entries[existing].flags & kFlagDeleted) == 0) {
                            vol.entries[existing].flags |= kFlagDeleted;
                            if (vol.liveCount > 0) --vol.liveCount;
                            anyChanged = true;
                        }
                    } else if ((d.reason & (USN_REASON_FILE_CREATE | USN_REASON_RENAME_NEW_NAME)) != 0) {
                        if (existing != UINT32_MAX) {
                            CompactEntry& e = vol.entries[existing];
                            const bool wasDeleted = (e.flags & kFlagDeleted) != 0;
                            e.parentFrn48 = d.parentFrn48;
                            e.nameOffset = AppendNameUtf8(vol.namePool, d.nameUtf8, e.nameLen);
                            e.category = static_cast<uint8_t>(
                                file_search_logic::ClassifyFileCategory(d.nameUtf8, d.isDir));
                            e.flags = d.isDir ? kFlagDir : 0;
                            if (wasDeleted) ++vol.liveCount;
                            vol.recentIndices.push_back(existing);
                        } else {
                            CompactEntry e{};
                            e.frn48 = d.frn48;
                            e.parentFrn48 = d.parentFrn48;
                            e.nameOffset = AppendNameUtf8(vol.namePool, d.nameUtf8, e.nameLen);
                            e.category = static_cast<uint8_t>(
                                file_search_logic::ClassifyFileCategory(d.nameUtf8, d.isDir));
                            e.flags = d.isDir ? kFlagDir : 0;
                            const uint32_t idx = static_cast<uint32_t>(vol.entries.size());
                            vol.entries.push_back(e);
                            vol.liveFrnMap[d.frn48] = idx;
                            ++vol.liveCount;
                            vol.recentIndices.push_back(idx);
                        }
                        if (vol.recentIndices.size() > kMaxRecentPerVolume) {
                            vol.recentIndices.erase(vol.recentIndices.begin(),
                                                    vol.recentIndices.begin() + kMaxRecentPerVolume / 2);
                        }
                        anyChanged = true;
                    } else if (existing != UINT32_MAX &&
                               (vol.entries[existing].flags & kFlagDeleted) == 0 &&
                               (d.reason & (USN_REASON_DATA_OVERWRITE | USN_REASON_DATA_EXTEND)) != 0) {
                        vol.recentIndices.push_back(existing);
                        if (vol.recentIndices.size() > kMaxRecentPerVolume) {
                            vol.recentIndices.erase(vol.recentIndices.begin(),
                                                    vol.recentIndices.begin() + kMaxRecentPerVolume / 2);
                        }
                    }
                }
                CompactVolumeLocked(vol, false);
            }
        }
    }

    if (anyChanged) {
        {
            std::shared_lock<std::shared_mutex> lock(m_indexMutex);
            for (const auto& v : m_volumes) totalLive += v.liveCount;
        }
        m_totalItems.store(totalLive, std::memory_order_release);
        NotifyStatusChanged();
    }
}

uint32_t FileIndexEngine::FindEntryIndexByFrn(const VolumeIndex& vol, uint64_t frn48) {
    if (!vol.liveFrnMap.empty()) {
        auto it = vol.liveFrnMap.find(frn48);
        if (it != vol.liveFrnMap.end()) return it->second;
    }
    if (vol.initialSortedCount == 0) return UINT32_MAX;

    size_t lo = 0;
    size_t hi = vol.initialSortedCount;
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        const uint64_t key = vol.entries[mid].frn48;
        if (key < frn48) {
            lo = mid + 1;
        } else if (key > frn48) {
            hi = mid;
        } else {
            return static_cast<uint32_t>(mid);
        }
    }
    return UINT32_MAX;
}

bool FileIndexEngine::BuildFullPathUtf8(const VolumeIndex& vol, const CompactEntry& entry,
                                        std::string& outFullPath, std::string& outParentDir) {
    std::string_view chain[64];
    int depth = 0;

    uint64_t curParent = entry.parentFrn48;
    while (curParent != vol.rootFrn48 && curParent != 0 && depth < 60) {
        const uint32_t pIdx = FindEntryIndexByFrn(vol, curParent);
        if (pIdx == UINT32_MAX) return false;
        const CompactEntry& pe = vol.entries[pIdx];
        if ((pe.flags & kFlagDeleted) != 0) return false;
        if (pe.frn48 == pe.parentFrn48) break;
        chain[depth++] = std::string_view(vol.namePool.data() + pe.nameOffset, pe.nameLen);
        curParent = pe.parentFrn48;
    }

    size_t parentBytes = 3;  // "X:\"
    for (int i = depth - 1; i >= 0; --i) {
        parentBytes += chain[i].size() + (i > 0 ? 1 : 0);
    }
    outParentDir.clear();
    outParentDir.reserve(parentBytes + 1);
    outParentDir.push_back(static_cast<char>(vol.driveLetter));
    outParentDir.push_back(':');
    outParentDir.push_back('\\');
    for (int i = depth - 1; i >= 0; --i) {
        outParentDir.append(chain[i].data(), chain[i].size());
        if (i > 0) outParentDir.push_back('\\');
    }

    const std::string_view selfName(vol.namePool.data() + entry.nameOffset, entry.nameLen);
    outFullPath.clear();
    outFullPath.reserve(outParentDir.size() + 1 + selfName.size());
    outFullPath.append(outParentDir);
    if (!outFullPath.empty() && outFullPath.back() != '\\') outFullPath.push_back('\\');
    outFullPath.append(selfName.data(), selfName.size());
    return true;
}

void FileIndexEngine::PopulateMetadata(std::vector<FileSearchHit>& hits, bool sortByMtimeDesc,
                                       uint64_t cancelToken) const {
    for (auto& h : hits) {
        if (cancelToken && m_queryGen.load(std::memory_order_acquire) != cancelToken) return;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(h.fullPath.c_str(), GetFileExInfoStandard, &fad)) {
            h.lastWriteUtc = fad.ftLastWriteTime;
            if (!h.isDir) {
                h.sizeBytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                              static_cast<uint64_t>(fad.nFileSizeLow);
            }
            h.metaLoaded = true;
        }
    }
    if (sortByMtimeDesc) {
        std::stable_sort(hits.begin(), hits.end(), [](const FileSearchHit& a, const FileSearchHit& b) {
            if (a.metaLoaded != b.metaLoaded) return a.metaLoaded > b.metaLoaded;
            const uint64_t ta = FileTimeToU64(a.lastWriteUtc);
            const uint64_t tb = FileTimeToU64(b.lastWriteUtc);
            if (ta != tb) return ta > tb;
            return a.score > b.score;
        });
    }
}

std::vector<FileSearchHit> FileIndexEngine::SearchSync(const std::wstring& query,
                                                       file_search_logic::FileCategory category,
                                                       size_t maxResults, uint64_t cancelToken) const {
    using namespace file_search_logic;

    std::vector<FileSearchHit> results;
    if (maxResults == 0) return results;

    const std::string queryUtf8 = Str::ToUtf8(query);
    const ParsedFileQuery parsed = ParseFileQuery(queryUtf8);

    // 全部 + 空搜索词：展示语法帮助页，无需扫描
    if (parsed.isEmpty && category == FileCategory::All) {
        return results;
    }

    const size_t candidateCap = std::clamp<size_t>(maxResults, 40, 150) * 4;
    struct RawCandidate {
        size_t volIdx = 0;
        uint32_t entryIdx = 0;
        int score = 0;
        std::string fullPathUtf8;
        std::string parentDirUtf8;
    };
    std::vector<RawCandidate> candidates;
    candidates.reserve(candidateCap);

    auto isCancelled = [&]() -> bool {
        return cancelToken != 0 && m_queryGen.load(std::memory_order_acquire) != cancelToken;
    };

    {
        std::shared_lock<std::shared_mutex> lock(m_indexMutex);
        if (m_volumes.empty()) return results;

        // 场景 A：空搜索词 + 指定类型胶囊（如点击「压缩包」/「图片」/「文档」），优先取 USN 实时变更 + 非系统盘/高优先级目录样本，按修改时间倒序！
        if (parsed.isEmpty && category != FileCategory::All) {
            const uint8_t targetCat = static_cast<uint8_t>(category);
            std::string fullPathUtf8;
            std::string parentDirUtf8;
            std::unordered_set<uint64_t> seenKeys;
            seenKeys.reserve(candidateCap * 2);

            auto tryCollect = [&](size_t vi, uint32_t ei, int baseBonus) {
                const VolumeIndex& vol = m_volumes[vi];
                const CompactEntry& e = vol.entries[ei];
                if ((e.flags & kFlagDeleted) != 0) return;
                if (e.category != targetCat) return;
                const uint64_t key = (static_cast<uint64_t>(vi) << 48) | e.frn48;
                if (!seenKeys.insert(key).second) return;
                if (!BuildFullPathUtf8(vol, e, fullPathUtf8, parentDirUtf8)) return;
                const int pathBonus = PathRelevanceBonusUtf8(fullPathUtf8);
                if (pathBonus <= -200) return;  // 空查询浏览分类时过滤 WinSxS / 回收站噪音
                candidates.push_back({vi, ei, baseBonus + pathBonus, fullPathUtf8, parentDirUtf8});
            };

            // 先倒序取各盘最新实时 USN 变更文件
            for (size_t vi = 0; vi < m_volumes.size() && candidates.size() < candidateCap; ++vi) {
                const auto& rec = m_volumes[vi].recentIndices;
                for (auto it = rec.rbegin(); it != rec.rend() && candidates.size() < candidateCap; ++it) {
                    tryCollect(vi, *it, 300);
                }
            }

            // 再倒序扫各卷尾部最新 MFT 记录（MFT 记录号越大通常越新创建！速度极快 < 4ms！）
            for (size_t vi = 0; vi < m_volumes.size() && candidates.size() < candidateCap; ++vi) {
                const VolumeIndex& vol = m_volumes[vi];
                const size_t n = vol.entries.size();
                for (size_t k = 0; k < n && candidates.size() < candidateCap; ++k) {
                    if ((k & 4095) == 0 && isCancelled()) return {};
                    const uint32_t ei = static_cast<uint32_t>(n - 1 - k);
                    if (vol.entries[ei].category != targetCat) continue;
                    tryCollect(vi, ei, 100);
                }
            }
        } else {
            // 场景 B：含关键词 / 扩展名 / 通配符 / 路径的全盘极速扫描
            const uint8_t targetCat = static_cast<uint8_t>(category);
            const bool filterCat = (category != FileCategory::All);
            std::string fullPathUtf8;
            std::string parentDirUtf8;

            // 所有卷共用一个有序候选集。切换盘符不能重置末位分数。
            int minKeptScore = -100000;
            for (size_t vi = 0; vi < m_volumes.size(); ++vi) {
                const VolumeIndex& vol = m_volumes[vi];
                const char* pool = vol.namePool.data();
                const size_t n = vol.entries.size();

                for (size_t ei = 0; ei < n; ++ei) {
                    if ((ei & 4095) == 0 && isCancelled()) return {};

                    const CompactEntry& e = vol.entries[ei];
                    if ((e.flags & kFlagDeleted) != 0) continue;
                    if (filterCat && e.category != targetCat) continue;

                    const std::string_view nameUtf8(pool + e.nameOffset, e.nameLen);
                    const bool isDir = (e.flags & kFlagDir) != 0;
                    if (!MatchesExtFilter(nameUtf8, isDir, parsed)) continue;

                    int score = 0;
                    if (!MatchesNameOnlyTerms(nameUtf8, parsed, score)) continue;

                    // 如果候选已满且文件名基础分明显低于门槛，直接跳过昂贵的路径重建
                    if (candidates.size() >= candidateCap && !parsed.hasPathTerms &&
                        (score + 120) < minKeptScore) {
                        continue;
                    }

                    if (!BuildFullPathUtf8(vol, e, fullPathUtf8, parentDirUtf8)) continue;
                    if (!MatchesPathTerms(fullPathUtf8, parsed, score)) continue;

                    score += PathRelevanceBonusUtf8(fullPathUtf8);

                    if (candidates.size() < candidateCap) {
                        candidates.push_back({vi, static_cast<uint32_t>(ei), score, fullPathUtf8, parentDirUtf8});
                        if (candidates.size() == candidateCap) {
                            std::sort(candidates.begin(), candidates.end(),
                                      [](const RawCandidate& a, const RawCandidate& b) { return a.score > b.score; });
                            minKeptScore = candidates.back().score;
                        }
                    } else if (score > minKeptScore) {
                        candidates.back() = {vi, static_cast<uint32_t>(ei), score, fullPathUtf8, parentDirUtf8};
                        // 仅将新元素向前冒泡至有序位置（极快）
                        for (size_t j = candidates.size() - 1; j > 0 && candidates[j].score > candidates[j - 1].score;
                             --j) {
                            std::swap(candidates[j], candidates[j - 1]);
                        }
                        minKeptScore = candidates.back().score;
                    }
                }
            }
        }

        if (isCancelled()) return {};

        std::sort(candidates.begin(), candidates.end(),
                  [](const RawCandidate& a, const RawCandidate& b) { return a.score > b.score; });

        const size_t takeCount = std::min(candidates.size(), parsed.isEmpty ? std::min<size_t>(candidateCap, 220) : maxResults);
        results.reserve(takeCount);
        for (size_t i = 0; i < takeCount; ++i) {
            const auto& c = candidates[i];
            const VolumeIndex& vol = m_volumes[c.volIdx];
            const CompactEntry& e = vol.entries[c.entryIdx];
            const std::string_view nameUtf8(vol.namePool.data() + e.nameOffset, e.nameLen);

            FileSearchHit hit{};
            hit.name = Str::FromUtf8(nameUtf8);
            hit.parentDir = Str::FromUtf8(c.parentDirUtf8);
            hit.fullPath = Str::FromUtf8(c.fullPathUtf8);
            hit.category = static_cast<FileCategory>(e.category);
            hit.isDir = (e.flags & kFlagDir) != 0;
            hit.score = c.score;
            results.push_back(std::move(hit));
        }
    }

    if (isCancelled()) return {};

    // 在锁外快速补齐结果条目的真实文件大小与修改时间（空查询分类浏览按最近修改时间倒序，复刻截图 2！）
    PopulateMetadata(results, parsed.isEmpty, cancelToken);
    if (isCancelled()) return {};
    if (results.size() > maxResults) {
        results.resize(maxResults);
    }
    return results;
}
