#pragma once

#include <windows.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <process.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/Theme.h"

namespace wallpaper_contrast {

// A retry only advances lastCheckMs. Only a successful observation can renew a sample.
inline constexpr ULONGLONG kRefreshMs = 2400;
struct CachedWallpaperGrid {
    std::wstring path;
    uint64_t writeTimeKey = 0;
    ULONGLONG lastCheckMs = 0;
    ULONGLONG validatedMs = 0;
    int width = 0;
    int height = 0;
    int srcWidth = 0;
    int srcHeight = 0;
    std::vector<float> lumGrid;
    COLORREF background = 0;
    bool valid = false;
    bool decoding = false;
};

inline float ComputeSrgbLuminance(uint8_t r, uint8_t g, uint8_t b) {
    auto toLin = [](uint8_t c) -> float {
        const float v = static_cast<float>(c) / 255.0f;
        return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * toLin(r) + 0.7152f * toLin(g) + 0.0722f * toLin(b);
}

inline float PixelLuminance(const uint8_t* bgra, COLORREF background) {
    const unsigned alpha = bgra[3];  // WIC 32bppBGRA is straight, not premultiplied.
    const auto blend = [alpha](BYTE fg, BYTE bg) {
        return static_cast<BYTE>((fg * alpha + bg * (255u - alpha) + 127u) / 255u);
    };
    return ComputeSrgbLuminance(blend(bgra[2], GetRValue(background)), blend(bgra[1], GetGValue(background)),
                                blend(bgra[0], GetBValue(background)));
}

using MonitorKey = std::array<LONG, 4>;
inline MonitorKey MakeMonitorRectKey(const RECT& rc) {
    return {rc.left, rc.top, rc.right, rc.bottom};
}

inline std::optional<float> ReadCachedLuminance(const CachedWallpaperGrid& entry, const RECT& screenRc,
                                                 const RECT& monRc, ULONGLONG nowMs) {
    const int gridW = entry.width, gridH = entry.height;
    const int srcW = entry.srcWidth, srcH = entry.srcHeight;
    if (!entry.valid || !entry.validatedMs || nowMs < entry.validatedMs ||
        nowMs - entry.validatedMs > 3 * kRefreshMs || gridW < 1 || gridH < 1 ||
        gridW > 64 || gridH > 36 || entry.lumGrid.size() != static_cast<size_t>(gridW * gridH) ||
        std::max(screenRc.left, monRc.left) >= std::min(screenRc.right, monRc.right) ||
        std::max(screenRc.top, monRc.top) >= std::min(screenRc.bottom, monRc.bottom)) {
        return std::nullopt;
    }

    const auto delta = [](LONG end, LONG start) { return static_cast<float>(static_cast<int64_t>(end) - start); };
    const float monW = delta(monRc.right, monRc.left), monH = delta(monRc.bottom, monRc.top);
    float u0 = std::clamp(delta(screenRc.left, monRc.left) / monW, 0.0f, 1.0f);
    float v0 = std::clamp(delta(screenRc.top, monRc.top) / monH, 0.0f, 1.0f);
    float u1 = std::clamp(delta(screenRc.right, monRc.left) / monW, u0, 1.0f);
    float v1 = std::clamp(delta(screenRc.bottom, monRc.top) / monH, v0, 1.0f);

    // Windows 默认「填充 (Fill)」壁纸居中裁剪 UV 映射：适配带鱼屏/竖屏避免采样区域错位
    if (srcW > 0 && srcH > 0) {
        const float monAspect = monW / monH;
        const float imgAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
        if (imgAspect > monAspect + 0.01f) {
            const float visU = monAspect / imgAspect;
            const float offU = (1.0f - visU) * 0.5f;
            u0 = offU + u0 * visU;
            u1 = offU + u1 * visU;
        } else if (monAspect > imgAspect + 0.01f) {
            const float visV = imgAspect / monAspect;
            const float offV = (1.0f - visV) * 0.5f;
            v0 = offV + v0 * visV;
            v1 = offV + v1 * visV;
        }
    }

    const int x0 = std::clamp(static_cast<int>(std::floor(u0 * gridW)), 0, gridW - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(v0 * gridH)), 0, gridH - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(u1 * gridW)) - 1, x0, gridW - 1);
    const int y1 = std::clamp(static_cast<int>(std::ceil(v1 * gridH)) - 1, y0, gridH - 1);

    float sum = 0.0f;
    int cnt = 0;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const float lum = entry.lumGrid[static_cast<size_t>(y * gridW + x)];
            if (!(lum >= 0.0f && lum <= 1.0f)) return std::nullopt;
            sum += lum;
            ++cnt;
        }
    }
    return std::clamp(sum / static_cast<float>(cnt), 0.0f, 1.0f);
}

// 纯函数亮度融合判定（估算 D2D B8G8R8A8_UNORM 的 sRGB 空间 Alpha 合成，再转回 WCAG 线性亮度，
// 避免在深色壁纸叠半透明浅色玻璃时被线性混合高估 2 倍亮度）
inline float ComputeCompositeCardLuminance(float wallpaperLum, RgbaColor cardTint, float cardAlpha) {
    auto linToSrgb = [](float lin) -> float {
        const float v = std::clamp(lin, 0.0f, 1.0f);
        return (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    };
    auto srgbToLin = [](float s) -> float {
        const float v = std::clamp(s, 0.0f, 1.0f);
        return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    const float effAlpha = std::clamp(cardAlpha, 0.0f, 1.0f);
    const float wpSrgb = linToSrgb(wallpaperLum);
    const float tintSrgb = linToSrgb(ComputeSrgbLuminance(cardTint.r, cardTint.g, cardTint.b));
    const float blendedSrgb = wpSrgb * (1.0f - effAlpha) + tintSrgb * effAlpha;
    return std::clamp(srgbToLin(blendedSrgb), 0.0f, 1.0f);
}

// WCAG 2.1 黑白等对比度精确线性亮度阈值：sqrt(1.05 * 0.05) - 0.05 ≈ 0.1791
inline constexpr float kWcagEqualContrastLuminance = 0.179f;

inline bool ShouldUseLightTextForLuminance(float compositeLum) {
    return compositeLum < kWcagEqualContrastLuminance;
}

// 带 ±0.03 滞回区间的防抖判定：防止组件停在明暗交界壁纸处出现黑白文字反复闪烁
inline bool ShouldUseLightTextForLuminanceWithHysteresis(float compositeLum, bool prevLightText) {
    if (prevLightText) {
        return compositeLum < (kWcagEqualContrastLuminance + 0.03f);
    }
    return compositeLum < (kWcagEqualContrastLuminance - 0.03f);
}

inline bool SelectCardLightText(std::optional<float> sample, RgbaColor tint, float alpha,
                                std::optional<bool> previous, bool themeDark) {
    if (!sample || !(*sample >= 0.0f && *sample <= 1.0f) || !std::isfinite(alpha)) {
        return previous.value_or(themeDark);
    }
    const float composite = ComputeCompositeCardLuminance(*sample, tint, alpha);
    return previous ? ShouldUseLightTextForLuminanceWithHysteresis(composite, *previous)
                    : ShouldUseLightTextForLuminance(composite);
}

#if !defined(MACDOCK_INTERNAL_VERIFY) && !defined(MACDOCK_TEST_SOURCE_ROOT)
// A positively identified solid desktop is different from a failed wallpaper lookup.
// Never substitute the primary wallpaper for a disconnected or unknown secondary.
inline std::optional<std::wstring> ResolveWallpaperPathForMonitorRect(const RECT& monitor, bool primary,
                                                                       COLORREF& background) {
    background = GetSysColor(COLOR_BACKGROUND);
    winrt::com_ptr<IDesktopWallpaper> desktop;
    if (SUCCEEDED(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(desktop.put()))) &&
        desktop) {
        COLORREF color{};
        if (SUCCEEDED(desktop->GetBackgroundColor(&color))) background = color;
        UINT count = 0;
        if (SUCCEEDED(desktop->GetMonitorDevicePathCount(&count))) {
            using TaskString = std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)>;
            for (UINT i = 0; i < count; ++i) {
                LPWSTR rawId = nullptr;
                const HRESULT idStatus = desktop->GetMonitorDevicePathAt(i, &rawId);
                TaskString id(rawId, CoTaskMemFree);
                RECT rc{};
                if (FAILED(idStatus) || !id || FAILED(desktop->GetMonitorRECT(id.get(), &rc)) ||
                    MakeMonitorRectKey(rc) != MakeMonitorRectKey(monitor)) continue;
                LPWSTR rawPath = nullptr;
                const HRESULT status = desktop->GetWallpaper(id.get(), &rawPath);
                TaskString path(rawPath, CoTaskMemFree);
                if (status == S_OK && path) return std::wstring(path.get());
                break;
            }
        }
    }
    wchar_t path[MAX_PATH * 2]{};
    if (primary && SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH * 2, path, 0) && path[0]) {
        return std::wstring(path);
    }
    return std::nullopt;
}

inline bool DecodeWallpaperGridSync(CachedWallpaperGrid& out) {
    winrt::com_ptr<IWICImagingFactory> factory;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::com_ptr<IWICBitmapScaler> scaler;
    winrt::com_ptr<IWICFormatConverter> converter;
    constexpr UINT w = 64, h = 36;
    UINT originalW = 0, originalH = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.put()))) || !factory ||
        FAILED(factory->CreateDecoderFromFilename(out.path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, decoder.put())) || !decoder ||
        FAILED(decoder->GetFrame(0, frame.put())) || !frame || FAILED(frame->GetSize(&originalW, &originalH)) ||
        !originalW || !originalH || originalW > INT_MAX || originalH > INT_MAX ||
        FAILED(factory->CreateBitmapScaler(scaler.put())) || !scaler ||
        FAILED(scaler->Initialize(frame.get(), w, h, WICBitmapInterpolationModeLinear)) ||
        FAILED(factory->CreateFormatConverter(converter.put())) || !converter ||
        FAILED(converter->Initialize(scaler.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;

    std::array<BYTE, w * h * 4> pixels{};
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data()))) return false;
    out.width = w;
    out.height = h;
    out.srcWidth = static_cast<int>(originalW);
    out.srcHeight = static_cast<int>(originalH);
    out.lumGrid.resize(w * h);
    for (size_t i = 0; i < w * h; ++i) {
        out.lumGrid[i] = PixelLuminance(pixels.data() + 4 * i, out.background);
    }
    return true;
}

struct WallpaperSlot {
    std::mutex lock;
    CachedWallpaperGrid grid;
};

inline std::shared_ptr<WallpaperSlot> MonitorSlot(const RECT& monitor) {
    static std::mutex mutex;
    static std::map<MonitorKey, std::shared_ptr<WallpaperSlot>> slots;
    std::lock_guard guard(mutex);
    const auto key = MakeMonitorRectKey(monitor);
    if (auto it = slots.find(key); it != slots.end()) return it->second;
    if (slots.size() >= 32) {
        const auto idle = std::find_if(slots.begin(), slots.end(), [](const auto& pair) {
            return pair.second.use_count() == 1;
        });
        if (idle == slots.end()) return {};
        slots.erase(idle);
    }
    return slots.emplace(key, std::make_shared<WallpaperSlot>()).first->second;
}

struct RefreshJob {
    std::shared_ptr<WallpaperSlot> slot;
    RECT monitor;
    bool primary;
    ULONGLONG started;
};

inline void RefreshGrid(const RefreshJob& job) {
    CachedWallpaperGrid next;
    auto path = ResolveWallpaperPathForMonitorRect(job.monitor, job.primary, next.background);
    if (path && path->empty()) {
        next.width = next.height = 1;
        next.lumGrid.push_back(ComputeSrgbLuminance(GetRValue(next.background), GetGValue(next.background),
                                                    GetBValue(next.background)));
        next.valid = true;
    } else if (path) {
        next.path = std::move(*path);
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(next.path.c_str(), GetFileExInfoStandard, &data)) {
            next.writeTimeKey = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                                data.ftLastWriteTime.dwLowDateTime;
        }
        if (next.writeTimeKey) {
            {
                std::lock_guard guard(job.slot->lock);
                auto& old = job.slot->grid;
                if (old.valid && old.path == next.path && old.writeTimeKey == next.writeTimeKey &&
                    old.background == next.background) {
                    old.validatedMs = job.started;
                    old.decoding = false;
                    return;
                }
            }
            next.valid = DecodeWallpaperGridSync(next);
        }
    }
    next.lastCheckMs = job.started;
    if (next.valid) next.validatedMs = job.started;
    std::lock_guard guard(job.slot->lock);
    job.slot->grid = std::move(next);
}

inline void FailedRefresh(WallpaperSlot& slot) {
    std::lock_guard guard(slot.lock);
    slot.grid.valid = false;
    slot.grid.decoding = false;
}

// The worker owns its slot, not a window or a reference to a static cache.
// No COM, file I/O or decoding on the paint thread. A failed launch permits retry.
inline unsigned __stdcall RefreshWorker(void* raw) {
    std::unique_ptr<RefreshJob> job(static_cast<RefreshJob*>(raw));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        FailedRefresh(*job->slot);
        return 1;
    }
    try {
        RefreshGrid(*job);
    } catch (const std::bad_alloc&) {
        FailedRefresh(*job->slot);
    }
    CoUninitialize();
    return 0;
}

inline std::optional<float> SampleWallpaperRegionLuminance(const RECT& area, const RECT& monitor, bool primary) {
    auto slot = MonitorSlot(monitor);
    if (!slot) return std::nullopt;
    const auto now = GetTickCount64();
    std::optional<float> result;
    {
        std::lock_guard guard(slot->lock);
        auto& grid = slot->grid;
        result = ReadCachedLuminance(grid, area, monitor, now);
        if (grid.decoding || (grid.lastCheckMs && now - grid.lastCheckMs < kRefreshMs)) return result;
        grid.decoding = true;
        grid.lastCheckMs = now;
    }
    auto job = new (std::nothrow) RefreshJob{slot, monitor, primary, now};
    const auto thread = job ? _beginthreadex(nullptr, 0, RefreshWorker, job, 0, nullptr) : 0;
    if (thread) {
        CloseHandle(reinterpret_cast<HANDLE>(thread));
    } else {
        delete job;
        FailedRefresh(*slot);
    }
    return result;
}

inline std::optional<float> SampleDesktopCard(HWND hwnd, HMONITOR fallbackMon, float shadowPadPx) {
    RECT area{};
    if (!hwnd || !GetWindowRect(hwnd, &area)) return std::nullopt;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!monitor) monitor = fallbackMon;
    MONITORINFO info{sizeof(info)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return std::nullopt;
    const int pad = static_cast<int>(std::round(shadowPadPx));
    if (!InflateRect(&area, -pad, -pad) || area.right <= area.left || area.bottom <= area.top) {
        return std::nullopt;
    }
    return SampleWallpaperRegionLuminance(area, info.rcMonitor, (info.dwFlags & MONITORINFOF_PRIMARY) != 0);
}
#else
inline std::optional<float> SampleDesktopCard(HWND, HMONITOR, float) {
    return std::nullopt; // Never instantiate a desktop provider in the sealed client or LayoutTests.
}
#endif

inline bool ShouldUseLightTextOnDesktopCard(HWND hwnd, HMONITOR fallbackMon, RgbaColor tint, float alpha,
                                            std::optional<bool>& previous, bool themeDark, float shadowPadPx) {
    const auto sample = SampleDesktopCard(hwnd, fallbackMon, shadowPadPx);
    const bool light = SelectCardLightText(sample, tint, alpha, previous, themeDark);
    if (sample && std::isfinite(alpha)) previous = light;
    return light;
}

}  // namespace wallpaper_contrast
