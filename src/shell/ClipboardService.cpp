#include "pch.h"
#include "core/AtomicFile.h"
#include "shell/ClipboardIO.h"

#include <chrono>
#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/ClipboardService.h"
#include "shell/ClipboardHistory.h"

namespace {

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;

constexpr wchar_t kClipboardListenerClass[] = L"MacDockClipboardListenerWnd";
constexpr UINT kMsgClipboardWorkerNotify = WM_APP + 77;
constexpr uint64_t kMaxClipboardImageDiskBytes = 20ULL * 1024ULL * 1024ULL;  // 剪贴板截图目录 20 MB 配额上限

std::wstring ClipboardDir() {
    return Str::LocalDataDir() + L"\\clipboard";
}

std::wstring ClipboardHistoryPath() {
    return ClipboardDir() + L"\\history.json";
}

// 历史跨重启持久化，需使用 Unix 毫秒。相同系统时钟刻度下的多次操作也需独立 ID。
uint64_t NextClipboardTimestamp() {
    using namespace std::chrono;
    static std::atomic<uint64_t> lastTimestamp{0};
    const auto now = static_cast<uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    uint64_t prior = lastTimestamp.load(std::memory_order_relaxed);
    while (!lastTimestamp.compare_exchange_weak(prior, std::max(now, prior + 1), std::memory_order_relaxed)) {}
    return std::max(now, prior + 1);
}

std::wstring FormatBytesFriendly(uint64_t bytes) {
    wchar_t buf[64]{};
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        swprintf_s(buf, L"%.0f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::wstring MakeTimeBadgeNow() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    return buf;
}

std::wstring CollapseSingleLine(const std::wstring& s, size_t maxLen) {
    std::wstring out;
    out.reserve(std::min(s.size(), maxLen + 4));
    bool lastSpace = true;
    for (wchar_t ch : s) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
        if (iswspace(ch)) {
            if (!lastSpace) {
                out.push_back(L' ');
                lastSpace = true;
            }
        } else {
            out.push_back(ch);
            lastSpace = false;
        }
        if (out.size() >= maxLen) break;
    }
    while (!out.empty() && iswspace(out.back())) out.pop_back();
    return out;
}

uint64_t HashBytesFnv64(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring ReadJsonStr(const JsonObject& obj, const wchar_t* k, const std::wstring& def = L"") {
    if (!obj.HasKey(k)) return def;
    const auto v = obj.Lookup(k);
    if (v.ValueType() == JsonValueType::String) return std::wstring(v.GetString());
    return def;
}

bool IsClipboardContentSensitiveLocked() {
    static const UINT cfExcludeMonitor =
        RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    static const UINT cfCanIncludeHistory =
        RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    static const UINT cfViewerIgnore = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");

    if (cfExcludeMonitor != 0 && IsClipboardFormatAvailable(cfExcludeMonitor)) {
        return true;
    }
    if (cfViewerIgnore != 0 && IsClipboardFormatAvailable(cfViewerIgnore)) {
        return true;
    }
    if (cfCanIncludeHistory != 0 && IsClipboardFormatAvailable(cfCanIncludeHistory)) {
        bool exclude = false;
        if (HANDLE h = GetClipboardData(cfCanIncludeHistory)) {
            const SIZE_T sz = GlobalSize(h);
            if (sz >= sizeof(DWORD)) {
                if (const auto* pVal = static_cast<const DWORD*>(GlobalLock(h))) {
                    if (*pVal == 0) exclude = true;
                    GlobalUnlock(h);
                }
            }
        }
        if (exclude) return true;
    }
    return false;
}

void CleanupEvictedClipboardItemsLocked(
    const std::vector<clipboard_logic::ClipboardItem>& liveItems,
    const std::vector<clipboard_logic::ClipboardItem>& evicted,
    std::unordered_map<std::wstring, IconBitmap>& thumbCache,
    std::unordered_set<std::wstring>& pruneAfterSave) {
    for (const auto& old : evicted) {
        thumbCache.erase(old.id);
        if (!old.imageCachePath.empty() && old.filePaths.empty()) {
            const auto key = clipboard_history::ImageKey(old.imageCachePath);
            const bool stillReferenced = std::any_of(liveItems.begin(), liveItems.end(),
                [&](const auto& item) { return clipboard_history::References(item, key); });
            if (!stillReferenced && old.category == clipboard_logic::ClipboardCategory::Image &&
                clipboard_history::IndexedImage(old.imageCachePath, ClipboardDir()))
                pruneAfterSave.insert(old.imageCachePath);
        }
    }
}

}  // namespace

ClipboardService::~ClipboardService() {
    Shutdown();
}

void ClipboardService::Initialize(HINSTANCE hInst, ChangeCallback onChanged) {
    Shutdown();
    m_onChanged = std::move(onChanged);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_items.clear();
        m_thumbCache.clear();
        m_pruneAfterSave.clear();
        m_ignoreNextSeq = 0;
    }
    bool pruning = false;
    if (LoadFromDisk()) {
        std::lock_guard<std::mutex> lk(m_mutex);
        EnforceDiskQuotaLocked();
        pruning = !m_pruneAfterSave.empty();
    } else if (!m_history.writable) {
        LOG(L"ClipboardService: history unreadable or incompatible; existing disk contents protected.");
    }

#ifndef MACDOCK_TEST_SOURCE_ROOT
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.lpfnWndProc = &ClipboardService::WndProc;
    wc.lpszClassName = kClipboardListenerClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(0, kClipboardListenerClass, L"MacDockClipboardListener", 0,
                             0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, this);
    if (m_hwnd) {
        AddClipboardFormatListener(m_hwnd);
    }
#endif
    {
        std::lock_guard<std::mutex> lk(m_ioMutex);
        StartWorkerLocked();
    }
    if (pruning) EnqueueDiskSave();
}

void ClipboardService::SetCaptureEnabled(bool enabled) {
    m_captureEnabled.store(enabled, std::memory_order_release);
}

void ClipboardService::StartWorkerLocked() {
    if (m_ioThread.joinable()) return;
    m_ioStop = false;
    m_ioThread = std::thread([this]() { WorkerLoop(); });
}

void ClipboardService::StopWorker() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lk(m_ioMutex);
        m_ioStop = true;
        toJoin = std::move(m_ioThread);
    }
    m_ioCv.notify_all();
    if (toJoin.joinable()) toJoin.join();
}

void ClipboardService::EnqueueDiskSave() {
    {
        std::lock_guard<std::mutex> lk(m_ioMutex);
        if (!m_ioThread.joinable() && !m_ioStop) {
            StartWorkerLocked();
        }
        m_pendingDiskSave = true;
    }
    m_ioCv.notify_one();
}

void ClipboardService::EnforceDiskQuotaLocked() {
    if (!m_history.writable) return;
    const std::wstring dir = ClipboardDir();
    if (!clipboard_history::SafeDirectory(dir)) return;
    struct CachedFile {
        uint64_t mtime = 0;
        uint64_t bytes = 0;
        std::wstring path;
        std::wstring lowerPath;
    };
    std::vector<CachedFile> files;
    uint64_t totalBytes = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dir + L"\\clip_*.png").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
            !clipboard_history::IsCacheName(fd.cFileName)) continue;
        const uint64_t bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        const uint64_t mtime =
            (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        const std::wstring full = dir + L"\\" + fd.cFileName;
        std::wstring low = clipboard_history::ImageKey(full);
        totalBytes += bytes;
        files.push_back({mtime, bytes, full, std::move(low)});
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    std::unordered_set<std::wstring> referenced;
    std::unordered_set<std::wstring> protectedNames;
    for (const auto& it : m_items) {
        if (!it.imageCachePath.empty()) {
            const auto key = clipboard_history::ImageKey(it.imageCachePath);
            referenced.insert(key);
            if (it.pinned || !it.filePaths.empty()) protectedNames.insert(key);
        }
        // A dropped file list can reference the same image at any position.
        // Cache quota must never remove an original file in a live selection.
        for (const auto& path : it.filePaths) {
            if (path.empty()) continue;
            const auto key = clipboard_history::ImageKey(path);
            referenced.insert(key);
            protectedNames.insert(key);
        }
    }
    for (auto it = files.begin(); it != files.end();) {
        if (referenced.count(it->lowerPath) == 0) {
            m_pruneAfterSave.insert(it->path);
            totalBytes = (totalBytes > it->bytes) ? (totalBytes - it->bytes) : 0;
            it = files.erase(it);
        } else {
            ++it;
        }
    }

    if (totalBytes <= kMaxClipboardImageDiskBytes) return;
    std::sort(files.begin(), files.end(), [](const CachedFile& a, const CachedFile& b) { return a.mtime < b.mtime; });
    for (const auto& f : files) {
        if (totalBytes <= kMaxClipboardImageDiskBytes) break;
        if (protectedNames.count(f.lowerPath)) continue;
        {
            m_pruneAfterSave.insert(f.path);
            totalBytes = (totalBytes > f.bytes) ? (totalBytes - f.bytes) : 0;
            for (auto it = m_items.begin(); it != m_items.end();) {
                if (!it->imageCachePath.empty() && it->filePaths.empty() &&
                    clipboard_history::ImageKey(it->imageCachePath) == f.lowerPath) {
                    m_thumbCache.erase(it->id);
                    it = m_items.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
}

void ClipboardService::WorkerLoop() {
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (true) {
        PendingBitmapJob job{};
        bool hasJob = false;
        bool doSave = false;
        {
            std::unique_lock<std::mutex> lk(m_ioMutex);
            m_ioCv.wait(lk, [&]() { return m_ioStop || !m_pendingBitmaps.empty() || m_pendingDiskSave; });
            // 停止接收后排空已接受的有界队列及最后一次保存，避免立即退出丢记录。
            if (m_ioStop && m_pendingBitmaps.empty() && !m_pendingDiskSave) break;
            if (!m_pendingBitmaps.empty()) {
                job = m_pendingBitmaps.front();
                m_pendingBitmaps.pop_front();
                hasJob = true;
            } else if (m_pendingDiskSave) {
                m_pendingDiskSave = false;
                doSave = true;
            }
        }

        try {
            if (hasJob && job.hbm) {
                struct BitmapOwner {
                    HBITMAP handle;
                    ~BitmapOwner() { DeleteObject(handle); }
                } bitmap{job.hbm};
                std::wstring pngPath;
                int iw = 0, ih = 0;
                // Busy metadata must not turn sustained input into unindexed files.
                // Retry the preceding image first, never stage an unbounded backlog.
                if (m_history.uncommittedImage) SaveToDisk();
                if (!m_history.MayStageImage(ClipboardHistoryPath())) continue;
                const bool saved = SaveBitmapAsPngFile(job.hbm, job.timestampMs, pngPath, iw, ih);
                DIBSECTION ds{};
                uint64_t pixHash = job.timestampMs;
                if (GetObjectW(job.hbm, sizeof(ds), &ds) > 0 && ds.dsBm.bmBits) {
                    // 同尺寸截图常有相同的顶部或底部，不能只对首 64 KB 去重。
                    const size_t bytes = static_cast<size_t>(ds.dsBm.bmWidthBytes) * std::abs(ds.dsBm.bmHeight);
                    pixHash = HashBytesFnv64(ds.dsBm.bmBits, bytes) ^ (static_cast<uint64_t>(iw) << 32) ^ ih;
                }

                if (saved && !pngPath.empty()) {
                    clipboard_logic::ClipboardItem item;
                    item.id = L"cb_img_" + std::to_wstring(job.timestampMs);
                    item.category = clipboard_logic::ClipboardCategory::Image;
                    item.imageCachePath = pngPath;
                    item.title = L"剪贴板截图 (" + std::to_wstring(iw) + L"×" + std::to_wstring(ih) + L")";
                    item.subtitle = L"图片 · " + job.timeStr;
                    item.signature = L"img:" + std::to_wstring(pixHash);
                    item.timestampMs = job.timestampMs;

                    {
                        std::lock_guard<std::mutex> lk(m_mutex);
                        if (job.generation != m_imageGeneration) {
                            DeleteFileW(pngPath.c_str());
                            continue;
                        }
                        m_history.uncommittedImage = true;
                        const auto evicted = clipboard_logic::UpsertClipboardItem(m_items, std::move(item), 80);
                        CleanupEvictedClipboardItemsLocked(m_items, evicted, m_thumbCache, m_pruneAfterSave);
                        EnforceDiskQuotaLocked();
                        m_revision.fetch_add(1, std::memory_order_acq_rel);
                    }
                    EnqueueDiskSave();
                    if (m_hwnd && IsWindow(m_hwnd)) {
                        PostMessageW(m_hwnd, kMsgClipboardWorkerNotify, 0, 0);
                    }
                }
                continue;
            }

            if (doSave) {
                SaveToDisk();
            }
        } catch (...) {
            LOG(L"ClipboardService: could not process clipboard history update.");
        }
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();
}

void ClipboardService::Shutdown() {
    if (m_hwnd) {
        KillTimer(m_hwnd, 1);
        RemoveClipboardFormatListener(m_hwnd);
    }
    StopWorker();  // 工作线程不再投递消息之后才能销毁窗口或改变 m_hwnd。
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

LRESULT CALLBACK ClipboardService::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ClipboardService* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ClipboardService*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ClipboardService*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ClipboardService::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgClipboardWorkerNotify) {
        NotifyChanged();
        return 0;
    }
    if (msg == WM_CLIPBOARDUPDATE) {
        if (!m_captureEnabled.load(std::memory_order_acquire)) {
            return 0;
        }
        const DWORD seq = GetClipboardSequenceNumber();
        if (m_ignoreNextSeq != 0 && seq == m_ignoreNextSeq) {
            KillTimer(hwnd, 1);
            return 0;
        }
        m_ignoreNextSeq = 0;
        // Item 15：延迟 160ms 防抖异步读取剪贴板，避免在 Word/Excel OLE 初始化或打印准备瞬间同步争抢全局 OpenClipboard 锁
        SetTimer(hwnd, 1, 160, nullptr);
        return 0;
    }
    if (msg == WM_TIMER && wParam == 1) {
        KillTimer(hwnd, 1);
        if (m_captureEnabled.load(std::memory_order_acquire) &&
            (!m_ignoreNextSeq || m_ignoreNextSeq != GetClipboardSequenceNumber())) {
            CaptureCurrentClipboard();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ClipboardService::SaveBitmapAsPngFile(HBITMAP hbm, uint64_t timestampMs, std::wstring& outPath, int& outW, int& outH) {
    if (!hbm) return false;
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())))) {
        return false;
    }
    winrt::com_ptr<IWICBitmap> wicBmp;
    if (FAILED(wic->CreateBitmapFromHBITMAP(hbm, nullptr, WICBitmapIgnoreAlpha, wicBmp.put()))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(wicBmp->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);

    const std::wstring dir = ClipboardDir();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    const uint64_t nowMs = timestampMs;
    outPath = dir + L"\\clip_" + std::to_wstring(nowMs) + L"_" + std::to_wstring(w) + L"x" + std::to_wstring(h) + L".png";
    if (!clipboard_history::ReserveImage(outPath, dir)) {
        outPath.clear();
        return false;
    }

    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> enc;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    auto failAndCleanup = [&]() -> bool {
        frame = nullptr;
        enc = nullptr;
        stream = nullptr;
        if (!outPath.empty()) {
            DeleteFileW(outPath.c_str());
            outPath.clear();
        }
        return false;
    };
    if (FAILED(wic->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.put())) ||
        FAILED(enc->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h))) {
        return failAndCleanup();
    }
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf)) || FAILED(frame->WriteSource(wicBmp.get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit())) {
        return failAndCleanup();
    }
    return true;
}

void ClipboardService::CaptureCurrentClipboard() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return;
#else
    std::vector<std::wstring> dropPaths;
    UINT originalCount = 0;
    HBITMAP copiedBmp = nullptr;
    std::wstring clipText;
    {
        clipboard_io::Session session(m_hwnd);
        if (!session) return;

        // 尊重 Windows 剪贴板隐私标记（密码管理器 / 隐私输入框），绝不将敏感凭据明文采集或落盘
        if (IsClipboardContentSensitiveLocked()) return;

        if (IsClipboardFormatAvailable(CF_HDROP)) {
            if (HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
                dropPaths = clipboard_io::ReadDroppedFiles(hDrop, originalCount);
            }
        }
        if (dropPaths.empty()) {
            // UX-12：从 Excel / Word / 浏览器复制单元格或富文本时，系统剪贴板会同时放入 CF_UNICODETEXT 与 CF_BITMAP 预览图；
            // 必须优先采集非空文本，仅在无文本时才作为纯截图/位图保存，防止文字复制被劫持成 PNG 图片！
            if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
                clipText = clipboard_io::ReadTextLocked(65536, clipboard_io::TextMode::Raw);
            }
            const bool hasNonWhitespaceText = std::any_of(clipText.begin(), clipText.end(), [](wchar_t ch) {
                return ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n';
            });
            if (!hasNonWhitespaceText) {
                clipText.clear();
                if (IsClipboardFormatAvailable(CF_BITMAP)) {
                    if (HANDLE h = GetClipboardData(CF_BITMAP)) {
                        copiedBmp = static_cast<HBITMAP>(CopyImage(h, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
                    }
                }
            }
        }
    }

    if (!dropPaths.empty()) {
        AddDroppedFiles(dropPaths, originalCount);
        return;
    }

    const uint64_t nowMs = NextClipboardTimestamp();
    const std::wstring timeStr = MakeTimeBadgeNow();

    if (copiedBmp) {
        // 模块9 #4：将 4K 截图 WIC PNG 编码与落盘彻底移出 UI 主线程，杜绝复制截图时 Dock/主线程卡顿！
        {
            std::lock_guard<std::mutex> lk(m_ioMutex);
            if (!m_ioThread.joinable() && !m_ioStop) StartWorkerLocked();
            while (m_pendingBitmaps.size() >= 4) {
                if (m_pendingBitmaps.front().hbm) DeleteObject(m_pendingBitmaps.front().hbm);
                m_pendingBitmaps.pop_front();
            }
            std::lock_guard<std::mutex> itemsLock(m_mutex);
            m_pendingBitmaps.push_back(PendingBitmapJob{copiedBmp, nowMs, timeStr, m_imageGeneration});
        }
        m_ioCv.notify_one();
        return;
    }

    const std::wstring trimmed = clipboard_logic::TrimCopy(clipText);
    if (trimmed.empty()) return;

    const auto cat = clipboard_logic::ClassifyTextCategory(trimmed);
    clipboard_logic::ClipboardItem item;
    item.id = L"cb_txt_" + std::to_wstring(nowMs);
    item.category = cat;
    item.text = (clipText.size() > 16384) ? clipText.substr(0, 16384) : clipText;
    if (!item.text.empty() && IS_HIGH_SURROGATE(item.text.back())) item.text.pop_back();
    item.title = CollapseSingleLine(trimmed, 72);
    item.subtitle = std::wstring(clipboard_logic::CategoryLabel(cat)) + L" · " +
                    std::to_wstring(item.text.size()) + (item.text.size() < clipText.size() ? L" 字（已截取） · " : L" 字 · ") +
                    timeStr;
    item.signature = clipboard_logic::CategoryKey(cat) + L":" +
                     std::to_wstring(HashBytesFnv64(trimmed.data(), trimmed.size() * sizeof(wchar_t)));
    item.timestampMs = nowMs;

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        const auto evicted = clipboard_logic::UpsertClipboardItem(m_items, std::move(item), 80);
        CleanupEvictedClipboardItemsLocked(m_items, evicted, m_thumbCache, m_pruneAfterSave);
        m_revision.fetch_add(1, std::memory_order_acq_rel);
    }
    EnqueueDiskSave();
    NotifyChanged();
#endif
}

void ClipboardService::AddDroppedFiles(const std::vector<std::wstring>& paths, size_t originalCount) {
    if (paths.empty()) return;
    const auto cat = clipboard_logic::ClassifyFilesCategory(paths);
    const uint64_t nowMs = NextClipboardTimestamp();

    uint64_t totalBytes = 0;
    std::wstring sig = clipboard_logic::CategoryKey(cat) + L":";
    for (const auto& p : paths) {
        sig += clipboard_logic::ToLowerCopy(p) + L"|";
        std::error_code ec;
        if (std::filesystem::is_regular_file(std::filesystem::path(p), ec)) {
            const auto size = std::filesystem::file_size(std::filesystem::path(p), ec);
            if (!ec) totalBytes += size;
        }
    }

    std::wstring firstName = std::filesystem::path(paths[0]).filename().wstring();
    if (firstName.empty()) firstName = paths[0];

    clipboard_logic::ClipboardItem item;
    item.id = L"cb_file_" + std::to_wstring(nowMs);
    item.category = cat;
    item.filePaths = paths;
    item.originalFileCount = std::max(originalCount, paths.size());
    if (cat == clipboard_logic::ClipboardCategory::Image && !paths.empty()) {
        item.imageCachePath = paths[0];
    }
    item.title = clipboard_logic::FileSelectionTitle(firstName, paths.size(), originalCount);
    if (originalCount > paths.size()) sig += L"partial:" + std::to_wstring(originalCount);
    item.subtitle = std::wstring(clipboard_logic::CategoryLabel(cat)) +
                    (totalBytes > 0 ? (L" · " + FormatBytesFriendly(totalBytes)) : L"") +
                    L" · " + MakeTimeBadgeNow();
    item.signature = sig;
    item.timestampMs = nowMs;

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        const auto evicted = clipboard_logic::UpsertClipboardItem(m_items, std::move(item), 80);
        CleanupEvictedClipboardItemsLocked(m_items, evicted, m_thumbCache, m_pruneAfterSave);
        m_revision.fetch_add(1, std::memory_order_acq_rel);
    }
    EnqueueDiskSave();
    NotifyChanged();
}

std::vector<clipboard_logic::ClipboardItem> ClipboardService::Items(clipboard_logic::ClipboardCategory cat) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return clipboard_logic::FilterClipboardItems(m_items, cat);
}

size_t ClipboardService::TotalCount() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_items.size();
}

bool ClipboardService::WriteImageFileToClipboardDib(const std::wstring& imagePath) {
    if (imagePath.empty()) return false;
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())))) {
        return false;
    }
    winrt::com_ptr<IWICBitmapDecoder> dec;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateDecoderFromFilename(imagePath.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, dec.put())) ||
        FAILED(dec->GetFrame(0, frame.put())) ||
        FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;

    if (w > MAXDWORD / 4 || h > MAXDWORD / (w * 4)) return false;
    const UINT stride = w * 4;
    const UINT pixelBytes = stride * h;
    const size_t dibBytes = sizeof(BITMAPINFOHEADER) + static_cast<size_t>(pixelBytes);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dibBytes);
    if (!hMem) return false;

    auto* hdr = static_cast<BITMAPINFOHEADER*>(GlobalLock(hMem));
    if (!hdr) {
        GlobalFree(hMem);
        return false;
    }
    ZeroMemory(hdr, sizeof(BITMAPINFOHEADER));
    hdr->biSize = sizeof(BITMAPINFOHEADER);
    hdr->biWidth = static_cast<LONG>(w);
    hdr->biHeight = static_cast<LONG>(h);  // 标准自底向上 DIB 兼容所有微信/QQ/PS/浏览器粘贴！
    hdr->biPlanes = 1;
    hdr->biBitCount = 32;
    hdr->biCompression = BI_RGB;
    hdr->biSizeImage = pixelBytes;
    auto* dst = reinterpret_cast<uint8_t*>(hdr + 1);
    if (FAILED(conv->CopyPixels(nullptr, stride, pixelBytes, dst))) {
        GlobalUnlock(hMem);
        GlobalFree(hMem);
        return false;
    }
    // 就地翻转扫描行以保留正高度 DIB 兼容性，避免同时持有两份全尺寸像素。
    for (UINT y = 0; y < h / 2; ++y) {
        auto* row = dst + static_cast<size_t>(y) * stride;
        std::swap_ranges(row, row + stride, dst + static_cast<size_t>(h - 1 - y) * stride);
    }
    GlobalUnlock(hMem);
    return clipboard_io::Publish(m_hwnd, CF_DIB, hMem, &m_ignoreNextSeq);
}

bool ClipboardService::CopyItemToClipboard(const std::wstring& itemId, HWND owner, bool* cancelled) {
    if (cancelled) *cancelled = false;
    clipboard_logic::ClipboardItem target;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (const auto& it : m_items) {
            if (it.id == itemId) {
                target = it;
                found = true;
                break;
            }
        }
    }
    if (!found) return false;

    if (!target.filePaths.empty()) {
        // 提示框可能派发其他消息。只使用锁外的快照，取消时不改动系统剪贴板。
        if (target.originalFileCount > target.filePaths.size()) {
            const auto prompt = L"原来有 " + std::to_wstring(target.originalFileCount) + L" 项，历史记录只保存了 " +
                                std::to_wstring(target.filePaths.size()) + L" 项。是否仅复制已保存的文件？";
            if (MessageBoxW(owner, prompt.c_str(), L"文件记录不完整",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                if (cancelled) *cancelled = true;
                return false;
            }
        }
        if (target.category == clipboard_logic::ClipboardCategory::Image && target.filePaths.size() == 1) {
            // 图片文件优先以 CF_DIB 回写，若失败回退 CF_HDROP
            if (WriteImageFileToClipboardDib(target.filePaths[0])) return true;
        }
        return clipboard_io::WriteFiles(m_hwnd, target.filePaths, &m_ignoreNextSeq);
    }
    if (target.category == clipboard_logic::ClipboardCategory::Image && !target.imageCachePath.empty()) {
        return WriteImageFileToClipboardDib(target.imageCachePath);
    }
    if (!target.text.empty()) {
        return clipboard_io::WriteText(m_hwnd, target.text, &m_ignoreNextSeq);
    }
    return false;
}

bool ClipboardService::OpenItem(const std::wstring& itemId) {
    clipboard_logic::ClipboardItem target;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (const auto& it : m_items) {
            if (it.id == itemId) {
                target = it;
                found = true;
                break;
            }
        }
    }
    if (!found) return false;

    if (target.category == clipboard_logic::ClipboardCategory::Link && !target.text.empty()) {
        std::wstring url = clipboard_logic::TrimCopy(target.text);
        const std::wstring low = clipboard_logic::ToLowerCopy(url);
        if (low.rfind(L"www.", 0) == 0) url = L"https://" + url;
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", url.c_str(),
                                                        nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }
    if (!target.filePaths.empty()) {
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", target.filePaths[0].c_str(),
                                                        nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }
    if (!target.imageCachePath.empty()) {
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", target.imageCachePath.c_str(),
                                                        nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }
    return CopyItemToClipboard(itemId);
}

void ClipboardService::TogglePin(const std::wstring& itemId) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto& it : m_items) {
            if (it.id == itemId) {
                it.pinned = !it.pinned;
                break;
            }
        }
        std::stable_sort(m_items.begin(), m_items.end(),
                         [](const clipboard_logic::ClipboardItem& a, const clipboard_logic::ClipboardItem& b) {
                             if (a.pinned != b.pinned) return a.pinned > b.pinned;
                             return a.timestampMs > b.timestampMs;
                         });
        ++m_revision;
    }
    EnqueueDiskSave();
    NotifyChanged();
}

void ClipboardService::RemoveItem(const std::wstring& itemId) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto it = m_items.begin(); it != m_items.end(); ++it) {
            if (it->id == itemId) {
                std::vector<clipboard_logic::ClipboardItem> removed;
                removed.push_back(std::move(*it));
                m_items.erase(it);
                CleanupEvictedClipboardItemsLocked(m_items, removed, m_thumbCache, m_pruneAfterSave);
                ++m_revision;
                break;
            }
        }
    }
    EnqueueDiskSave();
    NotifyChanged();
}

void ClipboardService::ClearCategory(clipboard_logic::ClipboardCategory cat) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (cat == clipboard_logic::ClipboardCategory::All || cat == clipboard_logic::ClipboardCategory::Image) {
            ++m_imageGeneration;
        }
        std::vector<clipboard_logic::ClipboardItem> removed;
        for (auto it = m_items.begin(); it != m_items.end();) {
            const bool match = (cat == clipboard_logic::ClipboardCategory::All || it->category == cat);
            if (match && !it->pinned) {
                removed.push_back(std::move(*it));
                it = m_items.erase(it);
            } else {
                ++it;
            }
        }
        CleanupEvictedClipboardItemsLocked(m_items, removed, m_thumbCache, m_pruneAfterSave);
        ++m_revision;
    }
    EnqueueDiskSave();
    NotifyChanged();
}

IconBitmap ClipboardService::GetThumbnailForItem(const clipboard_logic::ClipboardItem& item) {
    if (item.imageCachePath.empty()) return {};
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (auto it = m_thumbCache.find(item.id); it != m_thumbCache.end()) {
            return it->second;
        }
    }

    IconBitmap bmp;
    winrt::com_ptr<IWICImagingFactory> wic;
    winrt::com_ptr<IWICBitmapDecoder> dec;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) &&
        SUCCEEDED(wic->CreateDecoderFromFilename(item.imageCachePath.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnLoad, dec.put())) &&
        SUCCEEDED(dec->GetFrame(0, frame.put()))) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0) {
            constexpr UINT kMaxThumb = 128;
            const double sc = std::min(1.0, static_cast<double>(kMaxThumb) / static_cast<double>(std::max(w, h)));
            const UINT tw = std::max<UINT>(1, static_cast<UINT>(std::lround(w * sc)));
            const UINT th = std::max<UINT>(1, static_cast<UINT>(std::lround(h * sc)));
            winrt::com_ptr<IWICBitmapScaler> scaler;
            winrt::com_ptr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic->CreateBitmapScaler(scaler.put())) &&
                SUCCEEDED(scaler->Initialize(frame.get(), tw, th, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(wic->CreateFormatConverter(conv.put())) &&
                SUCCEEDED(conv->Initialize(scaler.get(), GUID_WICPixelFormat32bppPBGRA,
                                           WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                bmp.width = static_cast<int>(tw);
                bmp.height = static_cast<int>(th);
                bmp.bgra.resize(static_cast<size_t>(tw) * th * 4);
                if (FAILED(conv->CopyPixels(nullptr, tw * 4, static_cast<UINT>(bmp.bgra.size()), bmp.bgra.data()))) {
                    bmp = {};
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        // 即使解码失败也写入空哨兵（负缓存），避免损坏/已删/不支持的图片在每次重绘中同步反复调用 WIC 解码！
        m_thumbCache[item.id] = bmp;
    }
    return bmp;
}

bool ClipboardService::LoadFromDisk() try {
    m_history = {};
    if (!clipboard_history::SafeDirectory(ClipboardDir())) return false;
    const auto path = ClipboardHistoryPath();
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return false;
    JsonObject root{nullptr};
    std::string utf8;
    const auto result = config_file::Read(path, root, &utf8);
    if (result == config_file::ReadResult::Missing) {
        m_history.writable = m_history.missing = true;
        return false;
    }
    if (result != config_file::ReadResult::Complete || !root.HasKey(L"items")) return false;
    const auto arrVal = root.Lookup(L"items");
    if (arrVal.ValueType() != JsonValueType::Array) return false;

    std::vector<clipboard_logic::ClipboardItem> restored;
    for (const auto& elem : arrVal.GetArray()) {
        if (elem.ValueType() != JsonValueType::Object) continue;
        const auto o = elem.GetObject();
        clipboard_logic::ClipboardItem it;
        it.id = ReadJsonStr(o, L"id");
        it.category = clipboard_logic::ParseCategoryKey(ReadJsonStr(o, L"category", L"text"));
        it.text = ReadJsonStr(o, L"text");
        it.imageCachePath = ReadJsonStr(o, L"imageCachePath");
        it.title = ReadJsonStr(o, L"title");
        it.subtitle = ReadJsonStr(o, L"subtitle");
        it.signature = ReadJsonStr(o, L"signature");
        if (o.HasKey(L"pinned") && o.Lookup(L"pinned").ValueType() == JsonValueType::Boolean) {
            it.pinned = o.Lookup(L"pinned").GetBoolean();
        }
        if (o.HasKey(L"timestampMs") && o.Lookup(L"timestampMs").ValueType() == JsonValueType::Number) {
            const double ms = o.Lookup(L"timestampMs").GetNumber();
            if (ms >= 0 && ms < 253402300800000.0) it.timestampMs = static_cast<uint64_t>(ms);
        }
        if (o.HasKey(L"originalFileCount") && o.Lookup(L"originalFileCount").ValueType() == JsonValueType::Number) {
            const double count = o.Lookup(L"originalFileCount").GetNumber();
            if (count > 0 && count <= UINT_MAX) it.originalFileCount = static_cast<size_t>(count);
        }
        if (o.HasKey(L"filePaths") && o.Lookup(L"filePaths").ValueType() == JsonValueType::Array) {
            for (const auto& fp : o.Lookup(L"filePaths").GetArray()) {
                if (fp.ValueType() == JsonValueType::String) {
                    it.filePaths.push_back(std::wstring(fp.GetString()));
                }
            }
        }
        if (!it.id.empty()) restored.push_back(std::move(it));
    }
    const bool verified = clipboard_history::CanRoundTrip(root) &&
                          clipboard_history::Fingerprint(utf8, m_history.expected);
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_items.swap(restored);
        m_history.writable = verified;
    }
    return verified;
} catch (...) {
    LOG(L"ClipboardService: could not load clipboard history.");
    return false;
}

void ClipboardService::SaveToDisk() {
    if (!m_history.writable) return;
    JsonArray arr;
    std::unordered_set<std::wstring> prune;
    std::vector<clipboard_logic::ClipboardItem> snapshot;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        snapshot = m_items;
        prune = m_pruneAfterSave;
    }
    for (const auto& it : snapshot) {
        JsonObject o;
        o.Insert(L"id", JsonValue::CreateStringValue(it.id));
        o.Insert(L"category", JsonValue::CreateStringValue(clipboard_logic::CategoryKey(it.category)));
        o.Insert(L"text", JsonValue::CreateStringValue(it.text));
        o.Insert(L"imageCachePath", JsonValue::CreateStringValue(it.imageCachePath));
        o.Insert(L"title", JsonValue::CreateStringValue(it.title));
        o.Insert(L"subtitle", JsonValue::CreateStringValue(it.subtitle));
        o.Insert(L"signature", JsonValue::CreateStringValue(it.signature));
        o.Insert(L"pinned", JsonValue::CreateBooleanValue(it.pinned));
        o.Insert(L"timestampMs", JsonValue::CreateNumberValue(static_cast<double>(it.timestampMs)));
        JsonArray fps;
        for (const auto& p : it.filePaths) fps.Append(JsonValue::CreateStringValue(p));
        o.Insert(L"filePaths", fps);
        if (it.originalFileCount > it.filePaths.size()) {
            o.Insert(L"originalFileCount", JsonValue::CreateNumberValue(static_cast<double>(it.originalFileCount)));
        }
        arr.Append(o);
    }
    JsonObject root;
    root.Insert(L"items", arr);

    const std::wstring dir = ClipboardDir();
    if (!clipboard_history::SafeDirectory(dir) || !clipboard_history::CanRoundTrip(root)) return;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    const std::string out = Str::ToUtf8(std::wstring(root.Stringify()));
    const auto path = ClipboardHistoryPath();
    if (!m_history.Commit(path, out)) {
        LOG(L"ClipboardService: history changed or unavailable, commit skipped (err=%lu).", GetLastError());
        return;
    }

    // Never delete an image still referenced by the last durable metadata.
    // A failed write retains pending cleanup for the next successful save.
    if (prune.empty() || !m_history.Current(path)) return;
    for (const auto& candidate : prune) {
        if (!clipboard_history::IndexedImage(candidate, dir)) continue;
        const auto key = clipboard_history::ImageKey(candidate);
        const auto usesPath = [&](const auto& item) { return clipboard_history::References(item, key); };
        if (std::any_of(snapshot.begin(), snapshot.end(), usesPath)) continue;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (std::any_of(m_items.begin(), m_items.end(), usesPath)) continue;
        }
        const DWORD attr = GetFileAttributesW(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES &&
            ((attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
             !DeleteFileW(candidate.c_str()))) continue;
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pruneAfterSave.erase(candidate);
    }
}

void ClipboardService::NotifyChanged() {
    if (m_onChanged) m_onChanged();
}
