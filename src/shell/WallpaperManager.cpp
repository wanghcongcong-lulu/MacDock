#include "pch.h"
#include "app/Config.h"
#include "core/FixtureBoundary.h"
#ifdef MACDOCK_TEST_SOURCE_ROOT
#include "core/OfflineTest.h"
#endif

#include <fstream>
#include <exception>
#include <thread>
#include <utility>
#include <unordered_set>

#include "miniz.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/WallpaperManager.h"

namespace {

constexpr wchar_t kCloudBaseUrl[] = L"https://macdock-win.pages.dev/wallpapers/";

struct OfficialCloudDef {
    const wchar_t* id;
    const wchar_t* title;
    bool isNew;
};

// 官方 50 款纯静态真 4K (3840×2160) 云端壁纸目录：
// 规则：每次新增壁纸均排在最前面并标记 isNew = true（界面标注「新」角标），已全面移除动态壁纸。
constexpr OfficialCloudDef kOfficialCloudCatalog[] = {
    // 新增 11 款（置顶 · 标注「新」）：1 张用户定制伦敦雨窗 + 10 款 Google Flow 原创设计 4K 壁纸
    {L"45_london_rain_window", L"城市 · 伦敦雨窗泰晤士", true},
    {L"46_flow_fuji_dawn", L"风景 · 富士晨岚湖影", true},
    {L"47_flow_swiss_ridge", L"风景 · 瑞雪云脊暮光", true},
    {L"48_flow_kyoto_rain", L"城市 · 古都烟雨青瓦", true},
    {L"49_flow_santorini_blue", L"建筑 · 爱琴海蔚蓝白崖", true},
    {L"50_flow_desert_ribbon", L"风景 · 鎏金沙浪晨光", true},
    {L"51_flow_nordic_fjord", L"风景 · 挪威峡湾镜湖", true},
    {L"52_flow_sequoia_silk", L"抽象 · 原生流韵琉璃", true},
    {L"53_flow_obsidian_wave", L"抽象 · 深空曜石微光", true},
    {L"54_flow_forest_sunbeam", L"自然 · 秘境森光晨曦", true},
    {L"55_flow_coastal_lighthouse", L"海岸 · 海角灯塔晚霞", true},
    // 保留全部 39 款经典官方真 4K 静态壁纸
    {L"01_tahoe_lake", L"太浩湖光 · Tahoe", false},
    {L"02_sequoia_dawn", L"红杉晨曦 · Sequoia", false},
    {L"03_liquid_glass", L"液态流光 · iOS 26", false},
    {L"04_bigsur_dusk", L"海岸暮色 · Big Sur", false},
    {L"05_aurora_night", L"极光星夜 · Aurora", false},
    {L"06_sonoma_horizon", L"索诺玛天际 · Sonoma", false},
    {L"07_ventura_bloom", L"文图拉流霞 · Ventura", false},
    {L"08_monterey_canyon", L"蒙特雷峡谷 · Monterey", false},
    {L"09_catalina_island", L"卡塔利娜岛 · Catalina", false},
    {L"10_mojave_dunes", L"莫哈韦沙丘 · Mojave", false},
    {L"16_anime_starlight_train", L"动漫 · 星铁银河列车", false},
    {L"17_anime_sakura_harbor", L"动漫 · 樱花海港晴空", false},
    {L"18_anime_cyber_rain", L"动漫 · 霓虹雨夜天台", false},
    {L"19_anime_cloud_sanctuary", L"动漫 · 云端浮空圣殿", false},
    {L"20_portrait_golden_breeze", L"人物 · 落日金风剪影", false},
    {L"21_portrait_neon_silhouette", L"人物 · 赛博都市霓虹", false},
    {L"22_portrait_snow_lantern", L"人物 · 冬夜雪灯微光", false},
    {L"23_landscape_dolomites_alpenglow", L"风景 · 多洛米蒂日照金山", false},
    {L"24_landscape_iceland_aurora", L"风景 · 冰岛极光冰河", false},
    {L"25_landscape_turquoise_fjord", L"风景 · 翡翠峡湾晨雾", false},
    {L"26_landscape_nyc_bridge_night", L"风景 · 纽约大桥霓虹夜", false},
    {L"27_landscape_alpine_snow_peak", L"风景 · 阿尔卑斯雪峰", false},
    {L"28_landscape_snow_panorama", L"风景 · 雪域群峰全景", false},
    {L"29_landscape_milky_way_dunes", L"风景 · 沙海银河星穹", false},
    {L"30_landscape_antarctica_ice", L"风景 · 南极冰原极境", false},
    {L"31_landscape_storm_lake", L"风景 · 风暴云海静湖", false},
    {L"32_landscape_polar_glacier", L"风景 · 极地蓝冰冰川", false},
    {L"33_landscape_kyoto_autumn", L"风景 · 京都红叶古寺", false},
    {L"34_landscape_amalfi_sunset", L"风景 · 阿马尔菲海岸暮色", false},
    {L"35_arch_minimal_concrete", L"建筑 · 极简光影清水建筑", false},
    {L"36_arch_marina_bay_glass", L"建筑 · 滨海湾未来天际线", false},
    {L"37_arch_nordic_opera", L"建筑 · 北欧奥斯陆纯白歌剧院", false},
    {L"38_nature_pine_mist", L"自然 · 苍翠冷杉晨雾山峦", false},
    {L"39_nature_basalt_waterfall", L"自然 · 冰岛玄武岩秘境飞瀑", false},
    {L"40_nature_bamboo_mist", L"自然 · 幽谷翠竹云海晨光", false},
    {L"41_abstract_liquid_silk", L"抽象 · 液态钛金丝绸波纹", false},
    {L"42_abstract_obsidian_prism", L"抽象 · 黑曜石光学折射棱镜", false},
    {L"43_beach_shell_shore", L"海滩 · 翡翠阳光贝壳海滩", false},
    {L"44_beach_sunset_shells", L"海滩 · 落日鎏金贝壳海滩", false},
};

std::atomic<uint64_t> g_applyWallpaperSeq{0};

void TouchWallpaperLruMtime(const std::wstring& path) {
    if (path.empty()) return;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SetFileTime(h, nullptr, &nowFt, &nowFt);
        CloseHandle(h);
    }
}

// Only evict known, replaceable cloud JPEGs. A suffix fragment, a retired
// prefix, or an in-flight .verify file is not proof of ownership.
void PruneWallpaperCloudCache(const std::wstring& cacheDir, const std::wstring& protectedPath, uint64_t seq = 0) {
    if (cacheDir.empty() || protectedPath.empty()) return;
    const DWORD dir = GetFileAttributesW(cacheDir.c_str());
    if (dir == INVALID_FILE_ATTRIBUTES || !(dir & FILE_ATTRIBUTE_DIRECTORY) ||
        (dir & FILE_ATTRIBUTE_REPARSE_POINT)) return;

    constexpr uint64_t kMaxCacheBytes = 250ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kTargetCacheBytes = 200ULL * 1024ULL * 1024ULL;
    constexpr DWORD skip = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                           FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN |
                           FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_TEMPORARY;
    struct CachedWp {
        uint64_t mtime, bytes;
        std::wstring path;
    };
    std::vector<CachedWp> items;
    uint64_t totalBytes = 0;
    const auto pair64 = [](DWORD hi, DWORD lo) { return (uint64_t(hi) << 32) | lo; };
    const auto stamp = [&](FILETIME time) { return pair64(time.dwHighDateTime, time.dwLowDateTime); };
    {
        WIN32_FIND_DATAW fd{};
        struct Cursor {
            HANDLE h;
            ~Cursor() { if (h != INVALID_HANDLE_VALUE) FindClose(h); }
        } cursor{FindFirstFileW((cacheDir + L"\\*").c_str(), &fd)};
        if (cursor.h == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & skip) continue;
            const std::wstring name = fd.cFileName;
            if (name.size() <= 4 || _wcsicmp(name.c_str() + name.size() - 4, L".jpg") != 0) continue;
            const std::wstring stem = name.substr(0, name.size() - 4);
            bool managed = false;
            for (const auto& def : kOfficialCloudCatalog) {
                if (_wcsicmp(stem.c_str(), def.id) == 0) { managed = true; break; }
            }
            if (!managed) continue;
            const uint64_t bytes = pair64(fd.nFileSizeHigh, fd.nFileSizeLow);
            if (bytes < 250ull * 1024ull || totalBytes > UINT64_MAX - bytes) continue;
            totalBytes += bytes;
            const auto full = cacheDir + L"\\" + name;
            if (_wcsicmp(full.c_str(), protectedPath.c_str()) != 0) {
                items.push_back({stamp(fd.ftLastWriteTime), bytes, full});
            }
        } while (FindNextFileW(cursor.h, &fd));
        if (GetLastError() != ERROR_NO_MORE_FILES) return;
    }
    if (totalBytes <= kMaxCacheBytes) return;
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.mtime < b.mtime; });
    for (const auto& it : items) {
        if (totalBytes <= kTargetCacheBytes || (seq && g_applyWallpaperSeq.load() != seq)) break;
        // Refuse a moving, linked or replaced entry. Inspect and retire
        // through the same handle, never a second lookup of the name.
        HANDLE file = CreateFileW(it.path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        BY_HANDLE_FILE_INFORMATION info{};
        BYTE header[3]{};
        DWORD got = 0;
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (GetFileInformationByHandle(file, &info) &&
            !(info.dwFileAttributes & skip) && info.nNumberOfLinks == 1 &&
            pair64(info.nFileSizeHigh, info.nFileSizeLow) == it.bytes &&
            stamp(info.ftLastWriteTime) == it.mtime &&
            ReadFile(file, header, sizeof(header), &got, nullptr) && got == sizeof(header) &&
            header[0] == 0xff && header[1] == 0xd8 && header[2] == 0xff &&
            (!seq || g_applyWallpaperSeq.load() == seq) &&
            SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))) {
            totalBytes -= it.bytes;
        }
        CloseHandle(file);
    }
}

std::filesystem::path MakeUniqueDestPath(const std::filesystem::path& dstDir,
                                         const std::filesystem::path& filename) {
    std::error_code ec;
    std::filesystem::path cand = dstDir / filename;
    if (!std::filesystem::exists(cand, ec)) return cand;
    const std::wstring stem = filename.stem().wstring();
    const std::wstring ext = filename.extension().wstring();
    for (int seq = 1; seq < 10000; ++seq) {
        cand = dstDir / (stem + L"_" + std::to_wstring(seq) + ext);
        if (!std::filesystem::exists(cand, ec)) return cand;
    }
    return dstDir / (stem + L"_" + std::to_wstring(GetTickCount64()) + ext);
}

bool IsSupportedImageExt(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    if (!ext.empty()) CharLowerBuffW(ext.data(), static_cast<DWORD>(ext.size()));
    return ext == L".jpg" || ext == L".jpeg" || ext == L".png" || ext == L".bmp" || ext == L".webp";
}

bool VerifyWicImageMinDimensions(const std::wstring& path, UINT minW, UINT minH) {
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool valid = false;
    {
        winrt::com_ptr<IWICImagingFactory> wic;
        winrt::com_ptr<IWICBitmapDecoder> dec;
        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(wic.put()))) &&
            wic &&
            SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnDemand, dec.put())) &&
            dec && SUCCEEDED(dec->GetFrame(0, frame.put())) && frame) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(frame->GetSize(&w, &h)) && w >= minW && h >= minH) {
                valid = true;
            }
        }
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
    return valid;
}

}  // namespace

void WallpaperManager::SharedState::NotifyUiChanged() const {
    HWND hwnd = nullptr;
    UINT msg = 0;
    {
        std::lock_guard<std::mutex> lk(mutex);
        if (!alive.load()) return;
        hwnd = notifyHwnd;
        msg = notifyMsg;
    }
    if (hwnd && msg != 0 && IsWindow(hwnd) && alive.load()) {
        PostMessageW(hwnd, msg, 0, 0);
    }
}

WallpaperManager::WallpaperManager() {
    m_state->lastRotateTickMs = GetTickCount64();
}

WallpaperManager::~WallpaperManager() {
    if (m_scan) m_scan->cancelled.store(true);
    if (m_state) m_state->alive.store(false);
}

void WallpaperManager::SetNotifyTarget(HWND notifyHwnd, UINT notifyMsg) {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    m_state->notifyHwnd = notifyHwnd;
    m_state->notifyMsg = notifyMsg;
}

void WallpaperManager::NotifyUiChanged() const {
    if (m_state) m_state->NotifyUiChanged();
}

std::wstring WallpaperManager::StatusText() const {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->statusText;
}

std::wstring WallpaperManager::CurrentWallpaperPath() const {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    if (m_state->entries.empty()) return m_state->lastAppliedPath;
    const int idx = std::clamp(m_state->currentIndex, 0, static_cast<int>(m_state->entries.size()) - 1);
    return m_state->entries[idx].path;
}

std::wstring WallpaperManager::UserWallpaperDir() {
    const std::wstring dir = Str::RoamingDataDir() + L"\\wallpapers";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

std::wstring WallpaperManager::CloudCacheDir() {
    const std::wstring dir = Str::LocalDataDir() + L"\\wallpapers_4k";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

std::wstring WallpaperManager::BuiltInThumbsDir() {
    if (const std::wstring found = Str::ResolveBundledPath(L"wallpapers\\thumbs"); !found.empty()) {
        return found;
    }
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, ARRAYSIZE(exeBuf));
    return (std::filesystem::path(exeBuf).parent_path() / L"wallpapers" / L"thumbs").wstring();
}

std::wstring WallpaperManager::BuiltInWallpaperDir() {
    if (const std::wstring found = Str::ResolveBundledPath(L"wallpapers"); !found.empty()) {
        return found;
    }
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, ARRAYSIZE(exeBuf));
    return (std::filesystem::path(exeBuf).parent_path() / L"wallpapers").wstring();
}

bool WallpaperManager::IsValidImageFile(const std::wstring& filePath, uint64_t minBytes) {
    if (filePath.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(filePath.c_str(), GetFileExInfoStandard, &fad)) return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    const uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (sz < minBytes) return false;

    // 校验真实图片文件魔数（JPEG / PNG / BMP / WebP），杜绝把 HTTP 报错 HTML 或损坏半截文件误判为缓存
    std::ifstream ifs(std::filesystem::path(filePath), std::ios::binary);
    if (!ifs.is_open()) return false;
    unsigned char hdr[12]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    const std::streamsize got = ifs.gcount();
    if (got < 4) return false;

    const bool isJpg = (hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF);
    const bool isPng = (hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47);
    const bool isBmp = (hdr[0] == 0x42 && hdr[1] == 0x4D);
    const bool isWebp = (got >= 12 && hdr[0] == 'R' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F' &&
                         hdr[8] == 'W' && hdr[9] == 'E' && hdr[10] == 'B' && hdr[11] == 'P');
    return isJpg || isPng || isBmp || isWebp;
}

bool WallpaperManager::IsValidCached4KFile(const std::wstring& filePath) {
    return IsValidImageFile(filePath, 250ull * 1024ull);
}

bool WallpaperManager::IsDynamicWallpaperPath(const std::filesystem::path&) {
    return false;
}

std::wstring WallpaperManager::FriendlyWallpaperTitle(const std::filesystem::path& p, bool builtIn) {
    std::wstring stem = p.stem().wstring();
    std::wstring lower = stem;
    if (!lower.empty()) CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));

    if (builtIn) {
        for (const auto& def : kOfficialCloudCatalog) {
            if (lower == def.id) return def.title;
        }
    }
    if (stem.size() > 18) stem = stem.substr(0, 17) + L"…";
    return stem;
}

bool WallpaperManager::RefreshCatalog(const std::wstring& customDir) {
    // Explicit import must see the copied items before selecting one. Invalidate
    // any older cold lookup, including a result waiting to be collected.
    if (m_scan) m_scan->cancelled.store(true);
    m_requestedDir.reset();
    m_catalogIntent.reset();
    std::vector<WallpaperEntry> rows;
    try {
        rows = DiscoverCatalog(customDir, nullptr);
    } catch (const std::exception&) {
        // The previous list stays intact; the caller must not select from it.
    }
    if (rows.empty()) {
        m_failedDir = customDir;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->statusText = L"未能重新读取壁纸目录，已保留原列表。";
        return false;
    }
    CommitCatalog(customDir, std::move(rows));
    return true;
}

bool WallpaperManager::RequestCatalog(const std::wstring& customDir, bool retry) {
    bool managed = false;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (!m_state->entries.empty() && customDir == m_state->customDir) {
            if (m_requestedDir && *m_requestedDir != customDir) {
                if (m_scan) m_scan->cancelled.store(true);
                m_requestedDir.reset();
                m_catalogIntent.reset();
                m_state->statusText.clear();
            }
            return true;
        }
        managed = m_state->notifyHwnd != nullptr;
    }
    if (!managed) return RefreshCatalog(customDir);
    if (!retry && m_failedDir && *m_failedDir == customDir) return false;
    m_failedDir.reset();
    m_requestedDir = customDir;
    if (m_scan) {
        if (m_scan->dir != customDir) m_scan->cancelled.store(true);
        return false; // DrainCatalog will service only the newest pending request.
    }
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->statusText = L"正在读取壁纸列表…";
    }
    try {
        auto scan = std::make_shared<CatalogScan>();
        scan->dir = customDir;
        std::thread([scan]() {
            try {
                if (!scan->cancelled.load()) scan->rows = DiscoverCatalog(scan->dir, &scan->cancelled);
            } catch (const std::exception&) {
                scan->rows.clear(); // DrainCatalog will report the failed lookup.
            }
            scan->done.store(true, std::memory_order_release);
        }).detach();
        m_scan = std::move(scan);
    } catch (const std::exception&) {
        m_requestedDir.reset();
        m_failedDir = customDir;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->statusText = L"壁纸目录暂时无法加载，请重新打开此页重试。";
    }
    return false;
}

bool WallpaperManager::DrainCatalog() {
    if (!m_scan || !m_scan->done.load(std::memory_order_acquire)) return false;
    auto scan = std::move(m_scan);
    if (!m_requestedDir) return false;
    const auto next = std::move(*m_requestedDir);
    m_requestedDir.reset();
    if (scan->cancelled.load() || scan->dir != next) {
        RequestCatalog(next, true);
        return m_failedDir.has_value();
    }
    if (scan->rows.empty()) {
        m_failedDir = next;
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->statusText = L"读取壁纸列表失败，未自动切换。请检查目录并重新打开此页。";
        return true;
    }
    CommitCatalog(next, std::move(scan->rows));
    if (auto intent = std::exchange(m_catalogIntent, std::nullopt); intent && intent->dir == next) {
        Configure(intent->mode, intent->index, intent->path, intent->minutes, next);
    }
    return true;
}

void WallpaperManager::CommitCatalog(const std::wstring& customDir, std::vector<WallpaperEntry> rows) {
    // IDs of local files can change when an earlier same-stem item is inserted.
    // Reuse thumbnails and preserve selection by full path, not ID or old slot.
    const auto key = [](std::wstring path) {
        if (!path.empty()) CharLowerBuffW(path.data(), static_cast<DWORD>(path.size()));
        return path;
    };
    m_failedDir.reset();
    std::lock_guard<std::mutex> lock(m_state->mutex);
    std::unordered_map<std::wstring, size_t> prior;
    prior.reserve(m_state->entries.size());
    for (size_t i = 0; i < m_state->entries.size(); ++i) {
        prior.emplace(key(m_state->entries[i].path), i);
    }
    int selected = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        auto& row = rows[i];
        auto found = prior.find(key(row.path));
        if (found == prior.end()) continue;
        auto& old = m_state->entries[found->second];
        if (row.isCloud != old.isCloud || (row.isCloud && row.id != old.id)) continue;
        if (static_cast<int>(found->second) == m_state->currentIndex) selected = static_cast<int>(i);
        row.thumb = std::move(old.thumb);
        row.isDownloading = old.isDownloading;
        row.downloadProgress = old.downloadProgress;
    }
    m_state->entries = std::move(rows);
    m_state->customDir = customDir;
    m_state->currentIndex = selected;
    m_state->statusText.clear();
}

std::vector<WallpaperEntry> WallpaperManager::DiscoverCatalog(
    const std::wstring& customDir, const std::atomic<bool>* cancel) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    const auto cancelled = [cancel] { return cancel && cancel->load(); };
    if (cancelled()) return {};
    std::vector<WallpaperEntry> discovered;
    std::unordered_set<std::wstring> seenLower;
    std::unordered_set<std::wstring> seenIdsLower;
    const std::wstring cacheDir = CloudCacheDir();
    const std::wstring cacheThumbsDir = cacheDir + L"\\thumbs";
    SHCreateDirectoryExW(nullptr, cacheThumbsDir.c_str(), nullptr);
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // The isolated suite exercises the skip path; never evict fixture data.
    ++offline_test::prunes;
    PruneWallpaperCloudCache(cacheDir, L"");
#endif
    const std::wstring bundledThumbsDir = BuiltInThumbsDir();

    // 1. 50 款官方云端真 4K 静态壁纸（新增壁纸自动置顶并标注「新」，零安装包膨胀）
    for (const auto& def : kOfficialCloudCatalog) {
        if (cancelled()) return {};
        WallpaperEntry we;
        we.id = def.id;
        we.displayName = def.title;
        we.builtIn = true;
        we.isCloud = true;
        we.isDynamic = false;
        we.isNew = def.isNew;
        we.path = cacheDir + L"\\" + def.id + L".jpg";
        we.cloudUrl = std::wstring(kCloudBaseUrl) + def.id + L".jpg";
        we.thumbUrl = std::wstring(kCloudBaseUrl) + L"thumbs/" + def.id + L".jpg";
        const std::wstring bundledThumb = bundledThumbsDir + L"\\" + def.id + L".jpg";
        const std::wstring cachedThumb = cacheThumbsDir + L"\\" + def.id + L".jpg";
        if (IsValidImageFile(bundledThumb, 512)) {
            we.thumbPath = bundledThumb;
        } else {
            we.thumbPath = cachedThumb;
        }
        if (!IsValidCached4KFile(we.path)) {
            const std::wstring localBuiltIn4k = BuiltInWallpaperDir() + L"\\" + def.id + L".jpg";
            const std::wstring localRepo4k = Str::ResolveBundledPath(std::wstring(L"website\\wallpapers\\") + def.id + L".jpg");
            if (IsValidCached4KFile(localBuiltIn4k)) {
                CopyFileW(localBuiltIn4k.c_str(), we.path.c_str(), TRUE);
            } else if (!localRepo4k.empty() && IsValidCached4KFile(localRepo4k)) {
                CopyFileW(localRepo4k.c_str(), we.path.c_str(), TRUE);
            }
        }
        we.isDownloaded = IsValidCached4KFile(we.path);

        std::wstring key = we.path;
        CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
        seenLower.insert(key);
        std::wstring idLow = we.id;
        CharLowerBuffW(idLow.data(), static_cast<DWORD>(idLow.size()));
        seenIdsLower.insert(idLow);
        discovered.push_back(std::move(we));
    }

    // 2. 用户导入的本地自定义壁纸（%APPDATA%\MacDock\wallpapers 与自定义目录）
    auto scanUserFolder = [&](const std::wstring& dir) {
        if (dir.empty()) return true;
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec)) return !ec;
        std::vector<std::filesystem::path> files;
        std::filesystem::directory_iterator it(dir, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            if (cancelled()) return false;
            std::error_code itemEc;
            if (it->is_regular_file(itemEc) && IsSupportedImageExt(it->path())) files.push_back(it->path());
        }
        if (ec) return false; // Never publish a partially enumerated set of rows.
        std::sort(files.begin(), files.end());
        int dupSeq = 1;
        for (const auto& f : files) {
            if (cancelled()) return false;
            std::wstring full = f.wstring();
            std::wstring key = full;
            CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
            if (seenLower.insert(key).second) {
                WallpaperEntry we;
                std::wstring candId = f.stem().wstring();
                std::wstring candLow = candId;
                if (!candLow.empty()) CharLowerBuffW(candLow.data(), static_cast<DWORD>(candLow.size()));
                while (candId.empty() || seenIdsLower.count(candLow) > 0) {
                    candId = L"local_" + f.stem().wstring() + L"_" + std::to_wstring(++dupSeq);
                    candLow = candId;
                    CharLowerBuffW(candLow.data(), static_cast<DWORD>(candLow.size()));
                }
                seenIdsLower.insert(candLow);
                we.id = std::move(candId);
                we.path = full;
                we.thumbPath = full;
                we.displayName = FriendlyWallpaperTitle(f, false);
                we.builtIn = false;
                we.isCloud = false;
                we.isDynamic = false;
                we.isNew = false;
                we.isDownloaded = IsValidImageFile(full, 256);
                discovered.push_back(std::move(we));
            }
        }
        return true;
    };

    if (!scanUserFolder(UserWallpaperDir()) ||
        (!customDir.empty() && !scanUserFolder(Str::ExpandEnv(customDir))) || cancelled()) return {};
    return discovered;
#endif
}

std::vector<WallpaperEntry> WallpaperManager::Entries() {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    for (auto& e : m_state->entries) {
        if (e.isCloud && !e.isDownloading) {
            // 双向实时同步缓存状态：用户手动删除本地缓存 .jpg 后立即反映为未缓存，点击即可重新拉取！
            e.isDownloaded = IsValidCached4KFile(e.path);
        } else if (!e.isCloud) {
            e.isDownloaded = IsValidImageFile(e.path, 256);
        }
    }
    return m_state->entries;
}

std::vector<WallpaperEntry> WallpaperManager::EntriesMeta() {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    std::vector<WallpaperEntry> out;
    out.reserve(m_state->entries.size());
    for (const auto& e : m_state->entries) {
        // Clearing a copied vector retains its allocated pixel buffer.
        out.push_back({e.id, e.path, e.thumbPath, e.cloudUrl, e.thumbUrl, e.displayName,
                       e.builtIn, e.isCloud, e.isDynamic, e.isNew, e.isDownloaded,
                       e.isDownloading, e.downloadProgress, {}});
    }
    return out;
}

size_t WallpaperManager::Count() const {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    return m_state->entries.size();
}

IconBitmap WallpaperManager::DecodeThumbWic(const std::wstring& imagePath, int dstW, int dstH) {
    IconBitmap out;
    if (imagePath.empty() || dstW <= 0 || dstH <= 0) return out;
    if (!IsValidImageFile(imagePath, 256)) return out;

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return out;
    }
    winrt::com_ptr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(imagePath.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, dec.put())) ||
        !dec) {
        return out;
    }
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.put())) || !frame) return out;

    winrt::com_ptr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(scaler.put())) || !scaler) return out;
    if (FAILED(scaler->Initialize(frame.get(), static_cast<UINT>(dstW), static_cast<UINT>(dstH),
                                  WICBitmapInterpolationModeHighQualityCubic))) {
        return out;
    }

    winrt::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(conv.put())) || !conv) return out;
    if (FAILED(conv->Initialize(scaler.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return out;
    }

    out.width = dstW;
    out.height = dstH;
    out.bgra.resize(static_cast<size_t>(dstW) * dstH * 4);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(dstW * 4),
                                static_cast<UINT>(out.bgra.size()), out.bgra.data()))) {
        return {};
    }
    return out;
}

void WallpaperManager::TrimDecodedThumbnails() {
    if (!m_state) return;
    std::lock_guard<std::mutex> lk(m_state->mutex);
    for (auto& e : m_state->entries) {
        e.thumb = {};
    }
}

IconBitmap WallpaperManager::GetThumbnail(size_t index) {
    std::wstring decodeSrc;
    std::wstring decodeEntryId;
    std::wstring decodeEntryPath;
    std::wstring entryId;
    std::wstring thumbUrl;
    std::wstring cacheThumbDst;
    const ULONGLONG nowMs = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (index >= m_state->entries.size()) return {};
        auto& e = m_state->entries[index];
        if (!e.thumb.Empty()) return e.thumb;

        if (!e.thumbPath.empty() && IsValidImageFile(e.thumbPath, 256)) {
            decodeSrc = e.thumbPath;
            decodeEntryId = e.id;
            decodeEntryPath = e.path;
        } else if (IsValidCached4KFile(e.path)) {
            decodeSrc = e.path;
            decodeEntryId = e.id;
            decodeEntryPath = e.path;
        } else if (e.isCloud && !e.thumbUrl.empty()) {
            auto itFail = m_state->thumbFailUntilMs.find(e.id);
            if (itFail == m_state->thumbFailUntilMs.end() || nowMs >= itFail->second) {
                entryId = e.id;
                thumbUrl = e.thumbUrl;
                cacheThumbDst = CloudCacheDir() + L"\\thumbs\\" + e.id + L".jpg";
            }
        }
    }

    if (!decodeSrc.empty()) {
        IconBitmap decoded = DecodeThumbWic(decodeSrc, 192, 108);
        if (!decoded.Empty()) {
            std::lock_guard<std::mutex> lk(m_state->mutex);
            if (index >= m_state->entries.size()) return {};
            auto& live = m_state->entries[index];
            if (live.id != decodeEntryId || _wcsicmp(live.path.c_str(), decodeEntryPath.c_str()) != 0) return {};
            live.thumb = decoded;
        }
        return decoded;
    }

    // 单文件裸运行未带 thumbs 目录时，异步从云端拉取 18KB 超轻预览图并自动刷新界面（失败退避 60s）
#ifdef MACDOCK_TEST_SOURCE_ROOT
    if (!thumbUrl.empty()) ++offline_test::thumbnailMisses;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    if (!thumbUrl.empty()) (void)fixture_boundary::BlockExternal();
#else
    if (!thumbUrl.empty() && !cacheThumbDst.empty() && m_state) {
        static std::mutex s_inflightMtx;
        static std::unordered_set<std::wstring> s_inflightThumbs;
        bool shouldStart = false;
        {
            std::lock_guard<std::mutex> lk(s_inflightMtx);
            shouldStart = s_inflightThumbs.insert(entryId).second;
        }
        if (shouldStart) {
            auto state = m_state;
            std::thread([state, entryId, thumbUrl, cacheThumbDst]() {
                const bool dlOk = DownloadUrlToFileWinHttp(thumbUrl, cacheThumbDst, 1024, nullptr) &&
                                  IsValidImageFile(cacheThumbDst, 1024);
                if (!dlOk) DeleteFileW(cacheThumbDst.c_str());
                if (state->alive.load()) {
                    bool notify = false;
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        if (state->alive.load()) {
                            if (dlOk) {
                                state->thumbFailUntilMs.erase(entryId);
                                for (auto& e : state->entries) {
                                    if (e.id == entryId) {
                                        e.thumbPath = cacheThumbDst;
                                        break;
                                    }
                                }
                                notify = true;
                            } else {
                                state->thumbFailUntilMs[entryId] = GetTickCount64() + 60000ULL;
                            }
                        }
                    }
                    if (notify) state->NotifyUiChanged();
                }
                std::lock_guard<std::mutex> lk(s_inflightMtx);
                s_inflightThumbs.erase(entryId);
            }).detach();
        }
    }
#endif
    return {};
}

bool WallpaperManager::DownloadUrlToFileWinHttp(const std::wstring& url, const std::wstring& dstPath,
                                                uint64_t minExpectedBytes,
                                                const std::function<void(int)>& onProgress) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    // No retry, proxy lookup or network I/O, even for a missing thumbnail.
    return false;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[1024]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = ARRAYSIZE(hostBuf);
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = ARRAYSIZE(pathBuf);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        return false;
    }

    // 注意：<shlobj.h> 会间接引入 <wininet.h>（INTERNET_SCHEME_HTTPS=4），而 WinHttpCrackUrl 返回 WinHTTP 协议值 2
    const bool isHttps = (static_cast<int>(uc.nScheme) == 2) ||
                         (uc.nPort == INTERNET_DEFAULT_HTTPS_PORT) ||
                         (_wcsnicmp(url.c_str(), L"https://", 8) == 0);
    const std::wstring partPath = dstPath + L".part";
    SHCreateDirectoryExW(nullptr, std::filesystem::path(dstPath).parent_path().wstring().c_str(), nullptr);

    auto tryDownload = [&](DWORD accessType, LPCWSTR proxyName, LPCWSTR proxyBypass, const wchar_t* tag) -> bool {
        HINTERNET hSession = WinHttpOpen(
            (std::wstring(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) MacDock/") +
             kMacDockVersionStr + L" (+https://macdock-win.pages.dev)").c_str(),
            accessType, proxyName, proxyBypass, 0);
        if (!hSession) return false;
        WinHttpSetTimeouts(hSession, 8000, 10000, 20000, 30000);
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(hSession, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));

        bool ok = false;
        HINTERNET hConn = WinHttpConnect(hSession, hostBuf, uc.nPort, 0);
        if (hConn) {
            const DWORD flags = isHttps ? WINHTTP_FLAG_SECURE : 0;
            HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", pathBuf, nullptr, WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
            if (hReq) {
                DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
                WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
                const wchar_t* reqHdrs = L"Accept: image/jpeg,image/*,*/*;q=0.8\r\nAccept-Encoding: identity\r\n";
                if (WinHttpSendRequest(hReq, reqHdrs, static_cast<DWORD>(-1L),
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hReq, nullptr)) {
                    DWORD statusCode = 0, scSz = sizeof(statusCode);
                    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSz,
                                        WINHTTP_NO_HEADER_INDEX);
                    if (statusCode == 200) {
                        constexpr uint64_t kMaxWallpaperDownloadBytes = 64ULL * 1024ULL * 1024ULL;
                        wchar_t lenBuf[64]{};
                        DWORD lenSz = sizeof(lenBuf);
                        uint64_t totalBytes = 0;
                        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH,
                                                WINHTTP_HEADER_NAME_BY_INDEX, lenBuf, &lenSz,
                                                WINHTTP_NO_HEADER_INDEX)) {
                            totalBytes = _wcstoui64(lenBuf, nullptr, 10);
                        }

                        if (totalBytes > kMaxWallpaperDownloadBytes) {
                            LOG(L"WallpaperManager[%s]: Content-Length %llu exceeds 64MB limit", tag,
                                static_cast<unsigned long long>(totalBytes));
                        } else {
                            std::ofstream ofs(std::filesystem::path(partPath),
                                              std::ios::binary | std::ios::trunc);
                            if (ofs.is_open()) {
                                uint64_t downloaded = 0;
                                int lastReportedPct = -1;
                                DWORD avail = 0;
                                std::vector<char> chunk(65536);
                                bool readErr = false;
                                for (;;) {
                                    avail = 0;
                                    if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                                        readErr = true;
                                        break;
                                    }
                                    if (avail == 0) break;
                                    const DWORD toRead =
                                        std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
                                    DWORD got = 0;
                                    if (!WinHttpReadData(hReq, chunk.data(), toRead, &got) || got == 0) {
                                        readErr = true;
                                        break;
                                    }
                                    if (got > kMaxWallpaperDownloadBytes - downloaded) {
                                        LOG(L"WallpaperManager[%s]: stream exceeded 64MB limit", tag);
                                        readErr = true;
                                        break;
                                    }
                                    ofs.write(chunk.data(), got);
                                    if (!ofs.good()) {
                                        readErr = true;
                                        break;
                                    }
                                    downloaded += got;
                                    if (onProgress && totalBytes > 0) {
                                        const int pct = static_cast<int>(
                                            std::min<uint64_t>(99, (downloaded * 100) / totalBytes));
                                        if (pct >= lastReportedPct + 4) {
                                            lastReportedPct = pct;
                                            onProgress(pct);
                                        }
                                    }
                                }
                                ofs.flush();
                                if (!ofs.good()) readErr = true;
                                ofs.close();
                                const bool sizeMatches =
                                    (totalBytes == 0 || downloaded == totalBytes) &&
                                    (downloaded >= minExpectedBytes) &&
                                    (downloaded <= kMaxWallpaperDownloadBytes);
                                if (!readErr && sizeMatches) {
                                    ok = MoveFileExW(partPath.c_str(), dstPath.c_str(),
                                                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) !=
                                         FALSE;
                                } else {
                                    LOG(L"WallpaperManager[%s]: incomplete stream readErr=%d got=%llu expected=%llu",
                                        tag, static_cast<int>(readErr),
                                        static_cast<unsigned long long>(downloaded),
                                        static_cast<unsigned long long>(totalBytes));
                                }
                            }
                        }
                    } else {
                        LOG(L"WallpaperManager[%s]: HTTP status %lu", tag, statusCode);
                    }
                } else {
                    LOG(L"WallpaperManager[%s]: WinHttp request failed err=%lu", tag, GetLastError());
                }
                WinHttpCloseHandle(hReq);
            }
            WinHttpCloseHandle(hConn);
        }
        WinHttpCloseHandle(hSession);
        if (!ok) DeleteFileW(partPath.c_str());
        return ok;
    };

    // 1. 优先走系统自动代理（Win10/11 系统代理 / PAC）
    if (tryDownload(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, L"auto")) {
        return true;
    }

    // 2. 兼容管理员提权进程下显式读取当前用户 IE/Clash 系统代理（如 127.0.0.1:7897）
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ieCfg{};
    bool triedNamed = false;
    if (WinHttpGetIEProxyConfigForCurrentUser(&ieCfg)) {
        if (ieCfg.lpszProxy && ieCfg.lpszProxy[0] != L'\0') {
            triedNamed = true;
            const bool namedOk = tryDownload(
                WINHTTP_ACCESS_TYPE_NAMED_PROXY, ieCfg.lpszProxy,
                (ieCfg.lpszProxyBypass && ieCfg.lpszProxyBypass[0] != L'\0') ? ieCfg.lpszProxyBypass
                                                                             : WINHTTP_NO_PROXY_BYPASS,
                L"ie_proxy");
            if (ieCfg.lpszProxy) GlobalFree(ieCfg.lpszProxy);
            if (ieCfg.lpszProxyBypass) GlobalFree(ieCfg.lpszProxyBypass);
            if (ieCfg.lpszAutoConfigUrl) GlobalFree(ieCfg.lpszAutoConfigUrl);
            if (namedOk) return true;
        } else {
            if (ieCfg.lpszProxy) GlobalFree(ieCfg.lpszProxy);
            if (ieCfg.lpszProxyBypass) GlobalFree(ieCfg.lpszProxyBypass);
            if (ieCfg.lpszAutoConfigUrl) GlobalFree(ieCfg.lpszAutoConfigUrl);
        }
    }
    (void)triedNamed;

    // 3. 兜底直连（防止用户关闭代理软件后残留注册表导致代理端口拒绝连接）
    return tryDownload(WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, L"direct");
#endif
}

void WallpaperManager::StartCloudDownloadAsync(const std::wstring& entryId, const std::wstring& cloudUrl,
                                               const std::wstring& dstPath, const std::wstring& displayName,
                                               bool) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    ++offline_test::requested;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return;
#else
    auto state = m_state;
    if (!state) return;
    {
        std::lock_guard<std::mutex> lk(state->mutex);
        for (auto& e : state->entries) {
            if (e.isCloud && e.id == entryId && e.path == dstPath) {
                if (e.isDownloading) return;
                e.isDownloading = true;
                e.downloadProgress = 2;
                break;
            }
        }
        state->statusText = L"☁ 正在从云端服务器下载真 4K 原画「" + displayName + L"」(2%)…";
    }
    state->NotifyUiChanged();

    try {
        std::thread([state, entryId, cloudUrl, dstPath, displayName]() {
            if (!state->alive.load()) return;
            const std::wstring stagingPath = dstPath + L".verify";
            const bool netOk = DownloadUrlToFileWinHttp(
                cloudUrl, stagingPath, 250ull * 1024ull, [state, entryId, dstPath, displayName](int pct) {
                    if (!state->alive.load()) return;
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        if (!state->alive.load()) return;
                        for (auto& e : state->entries) {
                            if (e.isCloud && e.id == entryId && e.path == dstPath) {
                                e.downloadProgress = pct;
                                break;
                            }
                        }
                        if (state->mode == L"off" || state->requestedApplyId != entryId ||
                            state->requestedApplyPath != dstPath) return;
                        state->statusText = L"☁ 正在从云端服务器下载真 4K 原画「" + displayName + L"」(" +
                                            std::to_wstring(pct) + L"%)…";
                    }
                    state->NotifyUiChanged();
                });

            bool verifiedOk = false;
            if (netOk && IsValidImageFile(stagingPath, 250ull * 1024ull) &&
                VerifyWicImageMinDimensions(stagingPath, 3840, 2160)) {
                verifiedOk = MoveFileExW(stagingPath.c_str(), dstPath.c_str(),
                                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
            } else {
                DeleteFileW(stagingPath.c_str());
            }

            if (!state->alive.load()) return;

            uint64_t seq = 0;
            {
                std::lock_guard<std::mutex> lk(state->mutex);
                if (!state->alive.load()) return;
                for (auto& e : state->entries) {
                    if (!e.isCloud || e.id != entryId || e.path != dstPath) continue;
                    e.isDownloading = false;
                    e.downloadProgress = verifiedOk ? 100 : 0;
                    e.isDownloaded = verifiedOk;
                    if (state->mode != L"off" && state->requestedApplyId == entryId &&
                        state->requestedApplyPath == dstPath) {
                        if (verifiedOk) {
                            seq = state->requestedApplySeq;
                            state->applying = true;
                            state->statusText = L"原画已下载，正在请求切换壁纸。";
                        } else {
                            state->statusText = L"壁纸下载失败，请检查网络连接后重试。";
                        }
                    }
                    break;
                }
            }
            if (seq) ApplyDesktopWallpaperAsync(state, dstPath, seq, true);
            state->NotifyUiChanged();
        }).detach();
    } catch (const std::exception&) {
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            for (auto& e : state->entries) {
                if (e.isCloud && e.id == entryId && e.path == dstPath) {
                    e.isDownloading = false;
                    e.downloadProgress = 0;
                    break;
                }
            }
            if (state->mode != L"off" && state->requestedApplyId == entryId &&
                state->requestedApplyPath == dstPath) state->statusText = L"无法开始下载，请稍后重试。";
        }
        state->NotifyUiChanged();
    }
#endif
}

void WallpaperManager::SyncLiveDynamicOverlayState(bool, const std::wstring&, const std::wstring&, bool) {}

void WallpaperManager::OnDisplayOrDeviceChanged() {}

void WallpaperManager::ReloadDynamicWallpaper() {}

void WallpaperManager::SetRotationSelection(bool customOnly, const std::vector<std::wstring>& selectedIds) {
    std::lock_guard<std::mutex> lk(m_state->mutex);
    m_state->rotateCustomOnly = customOnly;
    m_state->rotateSelectedIds.clear();
    for (const auto& id : selectedIds) {
        if (!id.empty()) {
            std::wstring low = id;
            CharLowerBuffW(low.data(), static_cast<DWORD>(low.size()));
            m_state->rotateSelectedIds.insert(std::move(low));
        }
    }
}

bool WallpaperManager::RotationAllowsLocked(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= m_state->entries.size()) return false;
    if (!m_state->rotateCustomOnly) return true;
    auto matches = [&](std::wstring value) {
        if (value.empty()) return false;
        CharLowerBuffW(value.data(), static_cast<DWORD>(value.size()));
        return m_state->rotateSelectedIds.count(value) != 0;
    };
    const auto& row = m_state->entries[index];
    return matches(row.id) || matches(row.path);
}

int WallpaperManager::PickNextRotationIndexLocked(int fromIndex) const {
    const int n = static_cast<int>(m_state->entries.size());
    if (n <= 0) return -1;
    const int start = std::clamp(fromIndex, 0, n - 1);
    for (int step = 1; step <= n; ++step) {
        const int candidate = (start + step) % n;
        if (RotationAllowsLocked(candidate)) return candidate;
    }
    return -1; // No matching checked rows: keep the current desktop as-is.
}

void WallpaperManager::EnsureEntryAvailableAndApply(size_t index, bool) {
    std::wstring pathToApply;
    std::wstring entryId;
    std::wstring cloudUrl;
    std::wstring dstPath;
    std::wstring displayName;
    bool needCloudDownload = false;
    bool cloud = false;
    uint64_t seq = 0;

    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (index >= m_state->entries.size()) return;
        auto& e = m_state->entries[index];
        // Issue the generation at selection, not in a delayed completion.
        // A cloud miss must supersede an older ready file immediately.
        seq = g_applyWallpaperSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_state->requestedApplyId = e.id;
        m_state->requestedApplyPath = e.path;
        m_state->requestedApplySeq = seq;
        m_state->applying = false;
        cloud = e.isCloud;
        entryId = e.id;
        displayName = e.displayName;

        const bool fileReady = e.isCloud ? IsValidCached4KFile(e.path) : IsValidImageFile(e.path, 256);
        if (fileReady) {
            e.isDownloaded = true;
            m_state->applying = true;
            pathToApply = e.path;
            m_state->statusText = L"正在请求切换壁纸…";
        } else if (e.isCloud) {
            e.isDownloaded = false;
            needCloudDownload = true;
            cloudUrl = e.cloudUrl;
            dstPath = e.path;
        } else {
            e.isDownloaded = false;
            m_state->statusText = L"⚠ 本地壁纸文件不存在或已损坏：「" + e.displayName + L"」";
        }
    }

    if (!pathToApply.empty()) {
        ApplyDesktopWallpaperAsync(m_state, pathToApply, seq, cloud);
        NotifyUiChanged();
    } else if (needCloudDownload) {
        StartCloudDownloadAsync(entryId, cloudUrl, dstPath, displayName, false);
    } else {
        NotifyUiChanged();
    }
}

void WallpaperManager::FinishWallpaperApply(const std::shared_ptr<SharedState>& state,
                                             uint64_t seq, const std::wstring& path, bool applied) {
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->alive.load() || state->mode == L"off" ||
            state->requestedApplySeq != seq || state->requestedApplyPath != path ||
            g_applyWallpaperSeq.load(std::memory_order_acquire) != seq) return;
        state->applying = false;
        if (applied) state->lastAppliedPath = path;
        state->statusText = applied ? L"✓ 系统已接受壁纸切换。" : L"壁纸切换未成功，请确认文件可用后重试。";
    }
    state->NotifyUiChanged();
}

void WallpaperManager::ApplyDesktopWallpaperAsync(const std::shared_ptr<SharedState>& state,
                                                   const std::wstring& imagePath, uint64_t seq, bool cloud) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    ++offline_test::applied;
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return;
#else
    try {
        std::thread([state, imagePath, seq, cloud]() {
            const auto current = [&] {
                return state->alive.load() && g_applyWallpaperSeq.load(std::memory_order_acquire) == seq;
            };
            if (!current()) return;
            if (imagePath.empty() || GetFileAttributesW(imagePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                FinishWallpaperApply(state, seq, imagePath, false);
                return;
            }
            if (!current()) return;
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            bool applied = false;
            if (current()) {
                winrt::com_ptr<IDesktopWallpaper> dw;
                if (SUCCEEDED(CoCreateInstance(__uuidof(DesktopWallpaper), nullptr, CLSCTX_ALL,
                                               IID_PPV_ARGS(dw.put()))) && dw && current()) {
                    dw->SetPosition(DWPOS_FILL);
                    if (current() && SUCCEEDED(dw->SetWallpaper(nullptr, imagePath.c_str()))) applied = true;
                }
            }
            if (!applied && current()) {
                applied = SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, const_cast<wchar_t*>(imagePath.c_str()),
                                               SPIF_UPDATEINIFILE | SPIF_SENDWININICHANGE) != FALSE;
            }
            if (SUCCEEDED(hr)) CoUninitialize();
            FinishWallpaperApply(state, seq, imagePath, applied);
            if (applied && cloud && current()) {
                TouchWallpaperLruMtime(imagePath);
                if (current()) PruneWallpaperCloudCache(CloudCacheDir(), imagePath, seq);
            }
        }).detach();
    } catch (const std::exception&) {
        FinishWallpaperApply(state, seq, imagePath, false);
    }
#endif
}

void WallpaperManager::Configure(const std::wstring& mode, int selectedIndex, const std::wstring& fixedPath,
                                 int rotateMinutes, const std::wstring& customDir) {
    m_catalogIntent.reset();
    if (mode != L"off" && !RequestCatalog(customDir, true)) {
        // A newer selection replaces any pending one. Pause the prior rotation
        // and do not apply an entry from the old directory while this loads.
        m_catalogIntent = CatalogIntent{mode, selectedIndex, fixedPath, rotateMinutes, customDir};
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->mode = L"off";
        m_state->requestedApplyId.clear();
        m_state->requestedApplyPath.clear();
        m_state->applying = false;
        g_applyWallpaperSeq.fetch_add(1, std::memory_order_acq_rel);
        return;
    }
    if (mode == L"off" && m_requestedDir && *m_requestedDir != customDir) {
        if (m_scan) m_scan->cancelled.store(true);
        m_requestedDir.reset();
    }

    bool shouldTriggerApply = false;
    bool turnedOff = false;
    size_t targetIdx = 0;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        const bool modeChanged = (mode != m_state->mode);
        m_state->mode = mode;
        m_state->rotateMinutes = std::clamp(rotateMinutes, 1, 10080);

        if (m_state->mode == L"off") {
            turnedOff = true;
            m_state->requestedApplyId.clear();
            m_state->requestedApplyPath.clear();
            m_state->applying = false;
        } else if (!m_state->entries.empty()) {
            const auto decline = [&](const wchar_t* reason) {
                m_state->mode = L"off";
                m_state->requestedApplyPath.clear();
                m_state->requestedApplyId.clear();
                m_state->applying = false;
                m_state->statusText = reason;
                g_applyWallpaperSeq.fetch_add(1, std::memory_order_acq_rel);
            };
            if (!fixedPath.empty() && mode == L"fixed") {
                const auto path = std::filesystem::path(fixedPath);
                const std::wstring fixedStem = path.stem().wstring();
                const bool legacyCloud = _wcsicmp(path.parent_path().filename().c_str(), L"wallpapers_4k") == 0 &&
                                         _wcsicmp(path.extension().c_str(), L".jpg") == 0;
                int legacyMatch = -1;
                for (size_t i = 0; i < m_state->entries.size(); ++i) {
                    const auto& row = m_state->entries[i];
                    if (_wcsicmp(row.path.c_str(), fixedPath.c_str()) == 0) {
                        legacyMatch = static_cast<int>(i);
                        break;
                    }
                    // Old settings may contain a relocated cache path. Its stem
                    // must never shadow an exact user path later in the list.
                    if (legacyCloud && row.isCloud && legacyMatch < 0 && !fixedStem.empty() &&
                        _wcsicmp(row.id.c_str(), fixedStem.c_str()) == 0) {
                        legacyMatch = static_cast<int>(i);
                    }
                }
                if (legacyMatch < 0) {
                    decline(L"未找到上次选中的壁纸，已保留当前桌面。");
                    return;
                }
                selectedIndex = legacyMatch;
            }
            m_state->currentIndex = std::clamp(selectedIndex, 0, static_cast<int>(m_state->entries.size()) - 1);
            if (m_state->mode == L"rotate" && !RotationAllowsLocked(m_state->currentIndex)) {
                const int next = PickNextRotationIndexLocked(m_state->currentIndex);
                if (next < 0) {
                    decline(L"没有可用的已勾选壁纸，已暂停轮换。");
                    return;
                }
                m_state->currentIndex = next;
            }
            targetIdx = static_cast<size_t>(m_state->currentIndex);
            const auto& entry = m_state->entries[m_state->currentIndex];
            const bool fileReady = entry.isCloud ? IsValidCached4KFile(entry.path) : IsValidImageFile(entry.path, 256);
            const bool applying = m_state->applying && m_state->requestedApplyPath == entry.path &&
                                  m_state->requestedApplySeq == g_applyWallpaperSeq.load();
            const bool superseding = !m_state->requestedApplyPath.empty() && m_state->requestedApplyPath != entry.path;
            if (!applying && (modeChanged || superseding ||
                _wcsicmp(entry.path.c_str(), m_state->lastAppliedPath.c_str()) != 0 || !fileReady)) {
                shouldTriggerApply = true;
            }
        }
        if (modeChanged) {
            m_state->lastRotateTickMs = GetTickCount64();
        }
    }

    if (turnedOff) {
        g_applyWallpaperSeq.fetch_add(1, std::memory_order_acq_rel);
    } else if (shouldTriggerApply) {
        EnsureEntryAvailableAndApply(targetIdx, false);
    }
}

bool WallpaperManager::ApplyByIndex(int index) {
    size_t targetIdx = 0;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (m_requestedDir || index < 0 || static_cast<size_t>(index) >= m_state->entries.size()) return false;
        m_catalogIntent.reset();
        m_state->currentIndex = index;
        if (m_state->mode == L"off") m_state->mode = L"fixed";
        m_state->lastRotateTickMs = GetTickCount64();
        m_state->lastDynamicTickMs = m_state->lastRotateTickMs;
        targetIdx = static_cast<size_t>(m_state->currentIndex);
    }
    // 用户显式点击壁纸卡片时传入 forceReloadDynamic=true，即使删缓存重下同名 .jpg 也强制重载 GPU 纹理与 Z-order
    EnsureEntryAvailableAndApply(targetIdx, true);
    return true;
}

int WallpaperManager::NextWallpaper() {
    int nextIdx = 0;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (m_requestedDir || m_state->entries.empty()) return -1;
        m_catalogIntent.reset();
        const int candidate = PickNextRotationIndexLocked(m_state->currentIndex);
        if (candidate < 0) {
            m_state->statusText = L"没有可用的已勾选壁纸，未切换。";
            return -1;
        }
        m_state->currentIndex = candidate;
        if (m_state->mode == L"off") m_state->mode = L"fixed";
        nextIdx = m_state->currentIndex;
        m_state->lastRotateTickMs = GetTickCount64();
    }
    EnsureEntryAvailableAndApply(static_cast<size_t>(nextIdx), true);
    return nextIdx;
}

bool WallpaperManager::TickRotation(int& outNewIndex) {
    size_t targetIdx = 0;
    {
        std::lock_guard<std::mutex> lk(m_state->mutex);
        if (m_state->mode != L"rotate" || m_state->entries.size() < 2) return false;
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG intervalMs = static_cast<ULONGLONG>(m_state->rotateMinutes) * 60ull * 1000ull;
        if (now - m_state->lastRotateTickMs < intervalMs) return false;

        m_state->lastRotateTickMs = now;
        const int nextCand = PickNextRotationIndexLocked(m_state->currentIndex);
        if (nextCand < 0 || nextCand == m_state->currentIndex) return false;
        m_state->currentIndex = nextCand;
        outNewIndex = m_state->currentIndex;
        targetIdx = static_cast<size_t>(m_state->currentIndex);
    }
    EnsureEntryAvailableAndApply(targetIdx, true);
    return true;
}

void WallpaperManager::RenderAndApplyDynamicFrameAsync(const std::wstring& baseImagePath, float) {
    // Legacy hook: it must not bypass the current selection or revive an
    // already disabled session if it is wired up again.
    size_t index = 0;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        index = static_cast<size_t>(m_state->currentIndex);
        if (m_state->mode == L"off" || index >= m_state->entries.size() ||
            m_state->entries[index].path != baseImagePath) return;
    }
    EnsureEntryAvailableAndApply(index, true);
}

void WallpaperManager::TickDynamicLiveFrame() {}

bool WallpaperManager::ValidateZipQuota(const std::wstring& zipPath, size_t maxEntries,
                                        uint64_t maxTotalUncompressedBytes) {
    std::error_code ec;
    const uint64_t rawSize = std::filesystem::file_size(zipPath, ec);
    // 单包原始体积上限 256 MB，避免恶意超大文件一次性耗尽内存
    constexpr uint64_t kMaxRawZipBytes = 256ULL * 1024 * 1024;
    if (ec || rawSize == 0 || rawSize > kMaxRawZipBytes) return false;

    std::ifstream ifs(std::filesystem::path(zipPath), std::ios::binary);
    if (!ifs) return false;
    std::vector<uint8_t> raw(static_cast<size_t>(rawSize));
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()))) {
        return false;
    }

    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, raw.data(), raw.size(), 0)) {
        return false;
    }
    const mz_uint numFiles = mz_zip_reader_get_num_files(&zip);
    if (numFiles == 0 || numFiles > maxEntries) {
        mz_zip_reader_end(&zip);
        return false;
    }

    uint64_t totalUncompressed = 0;
    bool ok = true;
    for (mz_uint i = 0; i < numFiles; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&zip, i, &st)) {
            ok = false;
            break;
        }
        // 拒绝绝对路径或含 ".." 的路径穿越条目
        const std::string name(st.m_filename);
        if (!name.empty() && (name[0] == '/' || name[0] == '\\' || name.find(':') != std::string::npos ||
                              name.find("..") != std::string::npos)) {
            ok = false;
            break;
        }
        if (st.m_uncomp_size > maxTotalUncompressedBytes ||
            totalUncompressed > maxTotalUncompressedBytes - st.m_uncomp_size) {
            ok = false;
            break;
        }
        totalUncompressed += st.m_uncomp_size;
    }
    mz_zip_reader_end(&zip);
    return ok;
}

bool WallpaperManager::ImportArchiveOrImage(const std::wstring& filePath, int& outImportedCount,
                                             std::wstring* firstImportedPath) {
    outImportedCount = 0;
    if (firstImportedPath) firstImportedPath->clear();
    if (filePath.empty() || GetFileAttributesW(filePath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    const std::filesystem::path src(filePath);
    const std::filesystem::path dstDir(UserWallpaperDir());
    std::wstring ext = src.extension().wstring();
    if (!ext.empty()) CharLowerBuffW(ext.data(), static_cast<DWORD>(ext.size()));

    if (IsSupportedImageExt(src)) {
        std::error_code ec;
        if (std::filesystem::is_symlink(src, ec)) return false;
        const std::filesystem::path dst = MakeUniqueDestPath(dstDir, src.filename());
        if (std::filesystem::copy_file(src, dst, std::filesystem::copy_options::none, ec)) {
            if (firstImportedPath) *firstImportedPath = dst.wstring();
            outImportedCount = 1;
            return true;
        }
        return false;
    }

    if (ext == L".zip") {
        // P2-11：解压前严格校验条目数、解压总配额与路径穿越，阻断 ZIP 压缩炸弹
        if (!ValidateZipQuota(filePath)) {
            LOG(L"WallpaperManager: rejected zip archive failing quota/safety check");
            return false;
        }
        wchar_t tmpBase[MAX_PATH]{};
        const DWORD tempLength = GetTempPathW(ARRAYSIZE(tmpBase), tmpBase);
        if (!tempLength || tempLength >= ARRAYSIZE(tmpBase)) return false;
        const std::filesystem::path stageDir =
            std::filesystem::path(tmpBase) / (L"macdock_wp_" + std::to_wstring(GetTickCount64()));
        std::error_code ec;
        // Cleanup below is permitted only for a directory this import created.
        if (!std::filesystem::create_directory(stageDir, ec) || ec) return false;

        wchar_t sysDir[MAX_PATH]{};
        GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
        const std::wstring tarExe = std::wstring(sysDir) + L"\\tar.exe";
        std::wstring cmd = L"\"" + tarExe + L"\" -xf \"" + filePath + L"\" -C \"" + stageDir.wstring() + L"\"";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        bool tarOk = false;
        if (CreateProcessW(tarExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                           nullptr, &si, &pi)) {
            const DWORD waitRes = WaitForSingleObject(pi.hProcess, 15000);
            if (waitRes == WAIT_OBJECT_0) {
                DWORD exitCode = 1;
                if (GetExitCodeProcess(pi.hProcess, &exitCode) && exitCode == 0) {
                    tarOk = true;
                }
            } else {
                TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 1000);
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        if (tarOk) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(
                     stageDir, std::filesystem::directory_options::skip_permission_denied, ec)) {
                std::error_code entryEc;
                if (entry.is_symlink(entryEc) || entryEc) continue;
                if (!entry.is_regular_file(entryEc) || entryEc) continue;
                if (!IsSupportedImageExt(entry.path())) continue;
                const std::wstring fn = entry.path().filename().wstring();
                if (!fn.empty() && fn[0] == L'.') continue;
                const std::filesystem::path dst = MakeUniqueDestPath(dstDir, entry.path().filename());
                if (std::filesystem::copy_file(entry.path(), dst, std::filesystem::copy_options::none,
                                               entryEc)) {
                    if (firstImportedPath && outImportedCount == 0) *firstImportedPath = dst.wstring();
                    ++outImportedCount;
                }
            }
        }
        std::filesystem::remove_all(stageDir, ec);
        return tarOk && outImportedCount > 0;
    }
    return false;
}
