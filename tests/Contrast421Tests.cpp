// Isolated #521 regression. No HWND, desktop, clipboard, wallpaper or monitor providers.
#ifndef MACDOCK_INTERNAL_VERIFY
#error Build the isolated test only. It must not link the desktop provider.
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include "ui/WallpaperContrastHelper.h"
#include "ui/DesktopLabelContrast.h"

namespace {
int checks = 0, failures = 0;
void Check(bool pass, const char* name) {
    ++checks;
    if (!pass) {
        ++failures;
        if (failures <= 32) std::printf("FAIL: %s\n", name);
    }
}
void Require(HRESULT hr) {
    if (FAILED(hr)) throw hr;
}

void TestSampling() {
    using namespace wallpaper_contrast;
    const RECT mon{-2560, 0, 0, 1600}, other{62976, 0, 65536, 1600};
    Check(MakeMonitorRectKey(mon) != MakeMonitorRectKey(other), "different screen at +65536");
    const RECT area{-2000, 200, -1750, 410};
    CachedWallpaperGrid grid;
    grid.lastCheckMs = grid.validatedMs = 1000;
    grid.width = 4;
    grid.height = 2;
    grid.valid = true;
    grid.lumGrid = {0, 0, 1, 1, 0, 0, 1, 1};
    Check(ReadCachedLuminance(grid, area, mon, 1200) == 0.0f, "secondary left");
    Check(ReadCachedLuminance(grid, {-450, 10, -140, 280}, mon, 1200) == 1.0f, "secondary right");
    Check(ReadCachedLuminance(grid, mon, mon, 1200) == 0.5f, "mixed field");
    Check(!ReadCachedLuminance(grid, {20, 50, 110, 240}, mon, 1200), "disjoint region");
    Check(!ReadCachedLuminance(grid, area, {}, 1200), "invalid bounds");
    grid.decoding = true;
    grid.lastCheckMs = 9000;
    Check(!ReadCachedLuminance(grid, area, mon, 9000), "refresh start does not renew stale data");
    grid.valid = false; grid.decoding = false; grid.lumGrid.clear();
    std::optional<bool> ink = true;
    int flips = 0;
    for (int i = 0; i < 120; ++i) {
        grid.background = (i & 1) ? RGB(25, 25, 25) : RGB(254, 254, 254);
        auto sample = ReadCachedLuminance(grid, area, mon, 10000);
        bool next = SelectCardLightText(sample, {}, 0.0f, ink, false);
        flips += next != *ink;
        ink = next;
    }
    std::printf("failure_fallback_120_flips=%d\n", flips);
    Check(flips == 0 && *ink, "failed lookup must not alternate");
    grid.background = RGB(255, 255, 255);
    grid.lumGrid.assign(8, 0.01f);
    grid.validatedMs = 10000;
    flips = 0;
    for (int i = 0; i < 120; ++i) {
        grid.valid = !(i & 1);
        auto sample = ReadCachedLuminance(grid, area, mon, 10100);
        const bool next = SelectCardLightText(sample, {}, 0.0f, ink, false);
        flips += next != *ink;
        ink = next;
    }
    std::printf("same_black_wallpaper_interleaved_lookup_failures_120_flips=%d\n", flips);
    Check(flips == 0 && *ink, "actual black interrupted by failure, solid white fallback");
    grid.valid = true;
    grid.lumGrid.resize(1);
    Check(!ReadCachedLuminance(grid, {-2540, 1, -2400, 80}, mon, 10100), "truncated grid");
    const uint8_t transparent[]{255, 255, 255, 0}, half[]{255, 255, 255, 128}, opaque[]{0, 0, 255, 255};
    Check(PixelLuminance(transparent, RGB(0, 0, 0)) < 0.0001f, "hidden RGB ignored");
    Check(std::abs(PixelLuminance(half, RGB(0, 0, 0)) - 0.21586f) < 0.001f, "50% white on black");
    Check(std::abs(PixelLuminance(opaque, RGB(0, 0, 0)) - 0.2126f) < 0.0001f, "opaque red");
    Check(SelectCardLightText(0.0f, {}, 0.0f, {}, true), "black wallpaper");
    Check(!SelectCardLightText(0.19f, {}, 0.0f, {}, true), "new instance must not inherit reused HWND");
    Check(!SelectCardLightText(1.0f, {}, 0.0f, true, true), "successful white recovery");
    Check(SelectCardLightText(0.0f, {}, 0.0f, false, false), "successful black recovery");
    Check(!SelectCardLightText({}, {}, 0.0f, {}, false), "cold unknown uses theme");
    Check(SelectCardLightText({}, {}, 0.0f, {}, true), "cold unknown dark theme");
    Check(SelectCardLightText(std::numeric_limits<float>::quiet_NaN(), {}, 0.0f, true, false), "NaN stays stable");
    Check(!SelectCardLightText(-1.0f, {}, 0.0f, false, true), "invalid sample stays stable");
    for (const bool initial : {false, true}) {
        bool light = initial;
        for (int i = 0; i < 120; ++i) {
            light = SelectCardLightText((i & 1) ? 0.16f : 0.20f, {}, 0.0f, light, !initial);
            Check(light == initial, "threshold noise");
        }
    }
    Check(SelectCardLightText(0.03f, {240, 245, 255, 255}, 0.18f, {}, false), "dim translucent");
    Check(!SelectCardLightText(0.92f, {246, 249, 255, 255}, 0.42f, {}, true), "pale translucent");
    Check(!SelectCardLightText(0.90f, {255, 255, 255, 0}, 0.0f, {}, true), "clear card on white");
}

struct Render {
    winrt::com_ptr<IDWriteFactory> write;
    winrt::com_ptr<ID2D1Factory> d2d;
    winrt::com_ptr<IWICImagingFactory> wic;
    Render() {
        Require(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(write.put())));
        Require(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.put()));
        Require(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put())));
    }
    winrt::com_ptr<IDWriteTextFormat> Font(float size, bool box, bool heading = false) const {
        winrt::com_ptr<IDWriteTextFormat> fmt;
        Require(write->CreateTextFormat(L"Microsoft YaHei UI", nullptr, heading ? DWRITE_FONT_WEIGHT_SEMI_BOLD :
                (box ? DWRITE_FONT_WEIGHT_NORMAL : DWRITE_FONT_WEIGHT_MEDIUM),
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", fmt.put()));
        Require(fmt->SetTextAlignment(box ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING));
        Require(fmt->SetParagraphAlignment(box ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
        Require(fmt->SetWordWrapping(box ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP));
        winrt::com_ptr<IDWriteInlineObject> sign;
        Require(write->CreateEllipsisTrimmingSign(fmt.get(), sign.put()));
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        Require(fmt->SetTrimming(&trim, sign.get()));
        return fmt;
    }
};

struct Canvas {
    const UINT width, height;
    winrt::com_ptr<IWICBitmap> bitmap;
    winrt::com_ptr<ID2D1RenderTarget> ctx;
    winrt::com_ptr<ID2D1SolidColorBrush> ink;
    Canvas(Render& r, UINT w, UINT h) : width(w), height(h) {
        Require(r.wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bitmap.put()));
        auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        Require(r.d2d->CreateWicBitmapRenderTarget(bitmap.get(), properties, ctx.put()));
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        Require(ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), ink.put()));
    }
    void Read(std::vector<BYTE>& bytes) const {
        bytes.resize(width * height * 4);
        Require(bitmap->CopyPixels(nullptr, width * 4, static_cast<UINT>(bytes.size()), bytes.data()));
    }
};

struct Scene { const char* name; const wchar_t* caption; UINT32 bg; bool light; };
constexpr Scene scenes[] = {
    {"dark", L"均匀深色", 0x0d1422, true},
    {"light", L"均匀浅色", 0xf4f7fa, false},
    {"local_dark", L"浅底局部深色", 0x08090b, false},
    {"local_light", L"深底局部浅色", 0xffffff, true},
    {"missing", L"取色失败 · 透明", 0x000000, false},
    {"middle", L"阈值附近", 0x777777, true},
    {"copied", L"已复制反馈", 0x30d158, true},
};
D2D1_COLOR_F Ink(bool light) {
    return light ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f) : D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.96f);
}
D2D1_DRAW_TEXT_OPTIONS Opts(bool box) {
    return box ? D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT
               : D2D1_DRAW_TEXT_OPTIONS_CLIP;
}
// Independent reference: peak glyph cores vs blank pixels inside the ink bounds.
// Pixels in the antialiasing fringe are intentionally not counted as solid text.
double CoreContrast(const std::vector<BYTE>& image, const std::vector<BYTE>& mask, UINT width) {
    UINT left = width, top = UINT_MAX, right = 0, bottom = 0;
    BYTE peak = 0;
    for (UINT p = 0; p < mask.size() / 4; ++p) {
        const BYTE coverage = mask[p * 4];
        if (coverage > 64) {
            left = std::min(left, p % width); right = std::max(right, p % width);
            top = std::min(top, p / width); bottom = std::max(bottom, p / width);
            peak = std::max(peak, coverage);
        }
    }
    if (peak < 170 || left >= right || top >= bottom) return 0;
    auto linear = [](BYTE b) {
        double v = b / 255.0;
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    std::vector<double> cores, field;
    for (UINT y = top; y <= bottom; ++y) for (UINT x = left; x <= right; ++x) {
        const UINT p = (y * width + x) * 4;
        const BYTE* b = image.data() + p;
        double lum = 0.2126 * linear(b[2]) + 0.7152 * linear(b[1]) + 0.0722 * linear(b[0]);
        if (mask[p] >= peak - 4) cores.push_back(lum);
        else if (mask[p] <= 1) field.push_back(lum);
    }
    if (field.empty() || cores.empty()) return 0;
    auto median = [](auto& values) {
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    const auto a = median(cores), b = median(field);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

void TestRender(Render& r) {
    using Clock = std::chrono::steady_clock;
    std::vector<double> us;
    unsigned stable = 0, mismatches = 0, contrastFailures = 0, groups = 0;
    double worst = 21.0;
    for (float scale : {1.0f, 1.10f, 1.25f, 1.50f, 1.75f, 2.00f}) {
        for (int path = 0; path < 3; ++path) {
            const bool box = path == 0;
            Canvas c(r, static_cast<UINT>(190 * scale), static_cast<UINT>(40 * scale));
            const std::wstring text = path == 2 ? L"★ 资料  B.pdf" : L"报告  A.pdf";
            const auto rc = D2D1::RectF(6, 5, std::round((box ? 87 : 144) * scale), std::round((box ? 28 : 17) * scale) + 5);
            auto fmt = r.Font((box ? 11.5f : 11.0f) * scale, box);
            std::vector<BYTE> mask, first, current;
            c.ctx->BeginDraw();
            c.ctx->Clear(D2D1::ColorF(0, 0, 0, 1));
            c.ctx->DrawTextW(text.data(), static_cast<UINT32>(text.size()), fmt.get(), rc, c.ink.get(), Opts(box));
            Require(c.ctx->EndDraw());
            c.Read(mask);
            for (const auto& sc : scenes) {
                if (sc.bg == 0x30d158 && path != 2) continue;
                const auto color = Ink(sc.light);
                c.ink->SetColor(color);
                for (int frame = 0; frame < 120; ++frame) {
                    auto start = Clock::now();
                    c.ctx->BeginDraw();
                    c.ctx->Clear(D2D1::ColorF(sc.bg));
                    desktop_label::Draw(c.ctx.get(), r.write.get(), text, fmt.get(), rc, c.ink.get(), sc.light, scale, Opts(box));
                    Require(c.ctx->EndDraw());
                    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
                    c.Read(current);
                    if (!frame) first = current;
                    if (current == first) ++stable; else ++mismatches;
                }
                const auto back = c.ink->GetColor();
                Check(std::memcmp(&back, &color, sizeof(color)) == 0, "restore brush");
                const double ratio = CoreContrast(first, mask, c.width);
                if (ratio < 4.5) ++contrastFailures;
                worst = std::min(worst, ratio);
                ++groups;
                std::printf("pixels path=%d dpi=%.0f scene=%s contrast=%.3f\n", path, scale*100, sc.name, ratio);
                Check(ratio >= 4.5, "glyph core contrast");
            }
            c.ctx->BeginDraw();
            c.ctx->Clear(D2D1::ColorF(0, 0, 0, 1));
            c.ink->SetColor(Ink(false));
            desktop_label::Draw(c.ctx.get(), nullptr, text, fmt.get(), rc, c.ink.get(), false, scale, Opts(box));
            Require(c.ctx->EndDraw());
            c.Read(current);
            Check(CoreContrast(current, mask, c.width) >= 4.5, "no layout factory still readable");
        }
    }
    std::sort(us.begin(), us.end());
    std::printf("groups=%u contrastFailures=%u min=%.3f stableFrames=%u frameMismatches=%u "
                "draw_us_p50=%.2f p95=%.2f max=%.2f\n", groups, contrastFailures, worst, stable, mismatches,
                us[us.size()/2], us[us.size()*95/100], us.back());
    Check(mismatches == 0 && stable == groups*120, "stable pixels");

    // 4.2.1 液态玻璃收纳筐/小组件无灰框回归校验：drawPlate=false 严禁在空白背景区域叠画半透明灰/白底板矩形
    {
        Canvas clean(r, 200, 40);
        auto fmt = r.Font(12.0f, false);
        const auto rc = D2D1::RectF(10, 6, 180, 32);
        std::vector<BYTE> px;
        clean.ctx->BeginDraw();
        clean.ctx->Clear(D2D1::ColorF(0x3a6aa8, 1.0f));
        clean.ink->SetColor(Ink(false));
        desktop_label::Draw(clean.ctx.get(), r.write.get(), L"I", fmt.get(), rc, clean.ink.get(), false, 1.0f,
                            D2D1_DRAW_TEXT_OPTIONS_CLIP, false);
        Require(clean.ctx->EndDraw());
        clean.Read(px);
        // 文字右侧远端（同 rect 内）必须严格保持原始背景像素，绝无灰/白矩形底框
        const size_t probe = (18 * 200 + 140) * 4;
        Check(px[probe + 0] == 0xA8 && px[probe + 1] == 0x6A && px[probe + 2] == 0x3A,
              "drawPlate=false must not paint gray plate inside label rect");
        // 文字紧邻左侧（原 plate pad 区）也必须保持原始背景色
        const size_t padProbe = (10 * 200 + 9) * 4;
        Check(px[padProbe + 0] == 0xA8 && px[padProbe + 1] == 0x6A && px[padProbe + 2] == 0x3A,
              "drawPlate=false must not paint gray plate around glyph edge");
    }
}
}  // namespace

int main() {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    int rc = 2;
    try {
        TestSampling();
        Render renderer;
        TestRender(renderer);
        std::printf("checks=%d failures=%d\n", checks, failures);
        rc = failures == 0 ? 0 : 1;
    } catch (HRESULT hr) {
        std::printf("renderer HRESULT=0x%08lX\n", static_cast<unsigned long>(hr));
    }
    CoUninitialize();
    return rc;
}
