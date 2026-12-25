#pragma once

#include <d2d1_1.h>
#include <winrt/base.h>
#include <array>
#include <vector>
#include "render/GlassOptics.h"

// The shared lens is an alpha-only overlay in the sense that it never replaces the
// native HostBackdrop, app labels, or hit regions. Its coloured pixels are premultiplied.
namespace LiquidGlass::lens {

struct Atlas {
    unsigned radius = 0, scale = 0;
    bool dark = false;
    winrt::com_ptr<ID2D1Bitmap> bitmap;
};
struct Cache {
    winrt::com_ptr<IUnknown> owner;
    std::array<Atlas, 32> maps{};
    size_t hand = 0;
    winrt::com_ptr<ID2D1SolidColorBrush> solid;
};
inline Cache& State() {
    thread_local Cache state;
    return state;
}
inline void Clear() { State() = {}; }

inline Cache& ForTarget(ID2D1RenderTarget* rt) {
    auto& cache = State();
    winrt::com_ptr<ID2D1DeviceContext> dc;
    winrt::com_ptr<ID2D1Device> device;
    if (SUCCEEDED(rt->QueryInterface(IID_PPV_ARGS(dc.put())))) dc->GetDevice(device.put());
    // Composition may hand out a different context every frame. Bitmaps are scoped
    // to its device. A legacy DC target (the Island) owns its own resource domain.
    IUnknown* key = device ? static_cast<IUnknown*>(device.get()) : static_cast<IUnknown*>(rt);
    if (key != cache.owner.get()) {
        Clear();
        cache.owner.copy_from(key);
    }
    return cache;
}

inline ID2D1Bitmap* Map(ID2D1RenderTarget* rt, Cache& cache, unsigned radius, unsigned scale, bool dark) {
    for (const auto& item : cache.maps) {
        if (item.radius == radius && item.scale == scale && item.dark == dark && item.bitmap)
            return item.bitmap.get();
    }
    const unsigned side = 2 * radius + 4;
    const float mid = side * 0.5f, r = static_cast<float>(radius);
    const float dpi = scale * 0.25f;
    const float bevel = std::min(r, std::clamp(r * 0.40f, 2.0f * dpi, 6.0f * dpi));
    const float line = std::min(0.32f * r, std::max(0.83f, dpi * 0.94f));
    std::vector<uint32_t> pixels(side * side);
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            const auto p = optics::RoundBox(x + 0.5f - mid, y + 0.5f - mid, mid, mid, r);
            pixels[y * side + x] = optics::RimPixel(p, bevel, line, dark);
        }
    }
    const auto props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    winrt::com_ptr<ID2D1Bitmap> bitmap;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(side, side), pixels.data(), side * 4, props, bitmap.put()))) return nullptr;
    auto& item = cache.maps[cache.hand++ % cache.maps.size()];
    item = {radius, scale, dark, std::move(bitmap)};
    return item.bitmap.get();
}

inline void Rim(ID2D1RenderTarget* rt, D2D1_RECT_F rect, float radius, bool dark, float scale,
                float intensity = 1.0f) {
    if (!rt || !(intensity > 0.0f)) return;
    const float w = rect.right - rect.left, h = rect.bottom - rect.top;
    const float r = std::min({radius, w * 0.5f, h * 0.5f});
    if (!(r >= 1.5f) || !std::isfinite(r) || !std::isfinite(scale)) return;
    const unsigned cap = static_cast<unsigned>(std::clamp(std::round(r), 2.0f, 64.0f));
    const auto dpiKey = static_cast<unsigned>(std::clamp(std::round(scale * 4), 3.0f, 16.0f));
    auto& cache = ForTarget(rt);
    auto* map = Map(rt, cache, cap, dpiKey, dark);
    if (!map) return;  // native fill remains usable even if the optional texture failed
    const float c = static_cast<float>(cap);
    const float uv[]{0, c, c + 4, 2 * c + 4};
    const float xs[]{rect.left, rect.left + r, rect.right - r, rect.right};
    const float ys[]{rect.top, rect.top + r, rect.bottom - r, rect.bottom};
    for (int j = 0; j != 3; ++j) {
        for (int i = 0; i != 3; ++i) {
            if ((i == 1 && j == 1) || xs[i + 1] <= xs[i] || ys[j + 1] <= ys[j]) continue;
            const auto dst = D2D1::RectF(xs[i], ys[j], xs[i + 1], ys[j + 1]);
            const auto src = D2D1::RectF(uv[i], uv[j], uv[i + 1], uv[j + 1]);
            rt->DrawBitmap(map, dst, optics::Unit(intensity), D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
        }
    }
}

inline void Fill(ID2D1RenderTarget* rt, D2D1_RECT_F rect, float radius, D2D1_COLOR_F color) {
    if (!rt || rect.right <= rect.left || rect.bottom <= rect.top || color.a <= 0) return;
    auto& brush = ForTarget(rt).solid;
    if (!brush && FAILED(rt->CreateSolidColorBrush(color, brush.put()))) return;
    brush->SetColor(color);
    rt->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush.get());
}

inline D2D1_RECT_F Expand(D2D1_RECT_F rc, float x, float y) {
    return D2D1::RectF(rc.left - x, rc.top - y, rc.right + x, rc.bottom + y);
}

inline void Shadow(ID2D1RenderTarget* rt, D2D1_RECT_F rc, float r, float scale, float opacity) {
    for (int i = 1; i <= 3; ++i) {
        const float k = i * scale * 0.42f;
        auto shadow = Expand(rc, k, k);
        shadow.top += k;
        shadow.bottom += k;
        Fill(rt, shadow, r + k, D2D1::ColorF(0.015f, 0.035f, 0.085f, opacity * (4 - i) / 6.0f));
    }
}

// The masked slider track is known analytically. Sample it through the curved lens
// instead of copying a screenshot or reading the Composition surface back to the CPU.
inline void Thumb(ID2D1RenderTarget* rt, float cx, float cy, float rx, float ry, float scale,
                  float open, D2D1_COLOR_F accent, bool dark, float halfTrack = 0.0f,
                  float leftEnd = -1.0e6f, float rightEnd = 1.0e6f) {
    if (!rt || rx < 1.0f || ry < 1.0f) return;
    const auto rc = D2D1::RectF(cx - rx, cy - ry, cx + rx, cy + ry);
    const float rad = std::min(rx, ry);
    open = optics::Unit(open);
    Shadow(rt, rc, rad, scale, dark ? 0.24f : 0.15f);
    Fill(rt, rc, rad, D2D1::ColorF(0.995f, 0.998f, 1.0f, 0.99f - 0.63f * open));
    if (open > 0.01f && halfTrack > 0) {
        // The track is centred under the handle. The cap bends the top and bottom
        // contours towards the normal, magnifying the stripe near the rounded ends.
        // Adjacent antialiased rectangles would leave seams in the refracted stripe.
        auto* brush = ForTarget(rt).solid.get();
        if (!brush) {
            Rim(rt, rc, rad, false, scale);
            return;
        }
        const auto aa = rt->GetAntialiasMode();
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        const int slices = std::clamp(static_cast<int>(std::ceil(rx * 2.0f)), 12, 80);
        const float slice = 2.0f * rx / slices;
        for (int i = 0; i < slices; ++i) {
            const float x = (i + 0.5f) * slice - rx;
            const float dx = std::max(0.0f, std::fabs(x) - (rx - rad));
            const float cap = std::sqrt(std::max(0.0f, rad * rad - dx * dx));
            const float inside = optics::Unit((rx - std::fabs(x)) / rad);
            const float bend = optics::Bend(inside);
            const float readX = cx + x / (1.0f + 0.16f * open) - std::copysign(rad * 0.48f * bend, x);
            if (readX < leftEnd || readX > rightEnd) continue;
            const float dh = std::min(cap, halfTrack * (1.0f + open * (0.48f + 1.9f * bend)));
            const auto col = readX <= cx ? accent : D2D1::ColorF(0.66f, 0.79f, 0.93f, 1);
            brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, open * 0.52f));
            rt->FillRectangle(D2D1::RectF(cx - rx + i * slice, cy - dh,
                                           cx - rx + (i + 1) * slice, cy + dh), brush);
        }
        rt->SetAntialiasMode(aa);
    }
    Rim(rt, rc, rad, false, scale, 0.28f + 0.72f * open);
}

}  // namespace LiquidGlass::lens
