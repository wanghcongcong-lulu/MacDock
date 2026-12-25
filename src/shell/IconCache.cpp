#include "pch.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/IconCache.h"

namespace {

std::wstring g_cacheDir;
thread_local const std::wstring* t_cacheDir = nullptr;

uint64_t Fnv1a64(std::wstring_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring CacheFilePath(const std::wstring& key) {
    const auto& directory = t_cacheDir ? *t_cacheDir : g_cacheDir;
    if (directory.empty()) return {};
    wchar_t hex[24]{};
    swprintf_s(hex, L"%016llx.png", static_cast<unsigned long long>(Fnv1a64(key)));
    return directory + L"\\" + hex;
}

void TouchFileMtimeIfStale(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t nowU64 = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    const uint64_t mtimeU64 =
        (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
    // 节流刷新 mtime（仅落后超过 1 小时才写回）：零 SSD 写放大，同时实现真 LRU，避免最常用固定图标最早淘汰！
    constexpr uint64_t kOneHour100ns = 3600ULL * 10000000ULL;
    if (nowU64 > mtimeU64 && (nowU64 - mtimeU64) >= kOneHour100ns) {
        HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            SetFileTime(h, nullptr, &nowFt, &nowFt);
            CloseHandle(h);
        }
    }
}

void PruneIconCacheIfNeeded(const std::wstring& dir) {
    if (dir.empty()) return;
    constexpr size_t kMaxFiles = 800;
    constexpr uint64_t kMaxBytes = 120ULL * 1024ULL * 1024ULL;
    constexpr size_t kTargetFiles = 680;
    constexpr uint64_t kTargetBytes = 96ULL * 1024ULL * 1024ULL;

    struct CacheEntry {
        uint64_t mtime = 0;
        uint64_t bytes = 0;
        std::wstring path;
    };
    std::vector<CacheEntry> entries;
    uint64_t totalBytes = 0;

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((dir + L"\\*.png").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const uint64_t bytes = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        const uint64_t mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                               fd.ftLastWriteTime.dwLowDateTime;
        totalBytes += bytes;
        entries.push_back({mtime, bytes, dir + L"\\" + fd.cFileName});
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    if (entries.size() <= kMaxFiles && totalBytes <= kMaxBytes) return;

    std::sort(entries.begin(), entries.end(),
              [](const CacheEntry& a, const CacheEntry& b) { return a.mtime < b.mtime; });
    size_t remaining = entries.size();
    for (const auto& e : entries) {
        if (remaining <= kTargetFiles && totalBytes <= kTargetBytes) break;
        if (DeleteFileW(e.path.c_str())) {
            --remaining;
            totalBytes = (totalBytes > e.bytes) ? (totalBytes - e.bytes) : 0;
        }
    }
}

}  // namespace

std::wstring IconCache::CaptureDirectory() {
    return t_cacheDir ? *t_cacheDir : g_cacheDir;
}

IconCache::ScopedDirectory::ScopedDirectory(const std::wstring& dir) : previous_(t_cacheDir) {
    t_cacheDir = &dir;
}

IconCache::ScopedDirectory::~ScopedDirectory() {
    t_cacheDir = previous_;
}

void IconCache::Init(const std::wstring& cacheDir) {
    g_cacheDir = cacheDir;
    if (!g_cacheDir.empty()) {
        SHCreateDirectoryExW(nullptr, g_cacheDir.c_str(), nullptr);
        // 异步执行轻量级 LRU 缓存上限回收（800 文件 / 120 MB 上限，不阻塞主线程启动 — BUG-10）
        const std::wstring dirCopy = g_cacheDir;
        std::thread([dirCopy]() { PruneIconCacheIfNeeded(dirCopy); }).detach();
    }
}

std::wstring IconCache::MakeKey(const std::wstring& target, int desiredSizePx) {
    std::wstring expanded = Str::ExpandEnv(target);
    std::wstring lower = expanded;
    CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));

    std::wstring statPath = expanded;
    if (_wcsnicmp(statPath.c_str(), L"custom://", 9) == 0) {
        statPath = statPath.substr(9);
    }

    uint64_t stamp = 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!statPath.empty() && GetFileAttributesExW(statPath.c_str(), GetFileExInfoStandard, &fad)) {
        stamp = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                fad.ftLastWriteTime.dwLowDateTime;
    }

    wchar_t suffix[64]{};
    swprintf_s(suffix, L"|v34|%llu|%d", static_cast<unsigned long long>(stamp), desiredSizePx);
    return lower + suffix;
}

IconBitmap IconCache::Load(const std::wstring& cacheKey) {
    const std::wstring path = CacheFilePath(cacheKey);
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return {};

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return {};
    }

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, decoder.put())) ||
        !decoder) {
        return {};
    }

    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())) || !frame) return {};

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 512 || h > 512) return {};

    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.put())) || !converter) return {};
    if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return {};
    }

    IconBitmap bmp;
    bmp.width = static_cast<int>(w);
    bmp.height = static_cast<int>(h);
    bmp.bgra.resize(static_cast<size_t>(w) * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(bmp.bgra.size()), bmp.bgra.data()))) {
        return {};
    }
    TouchFileMtimeIfStale(path);
    return bmp;
}

void IconCache::Save(const std::wstring& cacheKey, const IconBitmap& bmp) {
    if (bmp.Empty()) return;
    const std::wstring path = CacheFilePath(cacheKey);
    if (path.empty()) return;

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return;
    }

    const std::wstring tmpPath = path + L".tmp." + std::to_wstring(GetCurrentThreadId());
    bool ok = false;
    {
        winrt::com_ptr<IWICStream> stream;
        winrt::com_ptr<IWICBitmapEncoder> encoder;
        winrt::com_ptr<IWICBitmapFrameEncode> frame;
        if (SUCCEEDED(wic->CreateStream(stream.put())) && stream &&
            SUCCEEDED(stream->InitializeFromFilename(tmpPath.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) && encoder &&
            SUCCEEDED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(frame.put(), nullptr)) && frame &&
            SUCCEEDED(frame->Initialize(nullptr)) &&
            SUCCEEDED(frame->SetSize(static_cast<UINT>(bmp.width), static_cast<UINT>(bmp.height)))) {
            // PNG 规范采用非预乘 Alpha，写出前将 PBGRA 还原为 straight BGRA，避免半透明边缘变暗。
            std::vector<uint8_t> straight = bmp.bgra;
            for (size_t i = 0; i < straight.size(); i += 4) {
                const uint32_t a = straight[i + 3];
                if (a > 0 && a < 255) {
                    straight[i + 0] =
                        static_cast<uint8_t>(std::min<uint32_t>(255, (straight[i + 0] * 255 + a / 2) / a));
                    straight[i + 1] =
                        static_cast<uint8_t>(std::min<uint32_t>(255, (straight[i + 1] * 255 + a / 2) / a));
                    straight[i + 2] =
                        static_cast<uint8_t>(std::min<uint32_t>(255, (straight[i + 2] * 255 + a / 2) / a));
                }
            }

            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            if (SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
                SUCCEEDED(frame->WritePixels(static_cast<UINT>(bmp.height), static_cast<UINT>(bmp.width) * 4,
                                             static_cast<UINT>(straight.size()), straight.data())) &&
                SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
                ok = true;
            }
        }
    }
    if (ok) {
        if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpPath.c_str());
        }
    } else {
        DeleteFileW(tmpPath.c_str());
    }
}
