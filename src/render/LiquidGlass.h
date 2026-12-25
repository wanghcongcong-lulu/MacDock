#pragma once

#include <d2d1_1.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "render/GlassLens.h"

// One native drawing path for shared controls, window rims and the nine-grid Dock.
// HostBackdrop remains a separate Windows Composition layer underneath this material.
namespace LiquidGlass {

// Shared tint for text-heavy panels. Applied once by the Composition background,
// never by individual sections. Matches the opaque fallback's colour family.
inline constexpr float ContentTint(bool dark) { return dark ? 0.78f : 0.82f; }

namespace detail {

inline constexpr UINT32 kMaxCachedStops = 5;
inline constexpr size_t kMaxCachedLinearBrushes = 96;

struct CachedLinearEntry {
    D2D1_POINT_2F p0{};
    D2D1_POINT_2F p1{};
    UINT32 stopCount = 0;
    std::array<D2D1_GRADIENT_STOP, kMaxCachedStops> stops{};
    winrt::com_ptr<ID2D1LinearGradientBrush> brush;
};

struct BrushCacheState {
    winrt::com_ptr<ID2D1Device> owner;
    std::vector<CachedLinearEntry> entries;
    size_t nextEvict = 0;
};

inline BrushCacheState& LinearBrushCache() {
    thread_local BrushCacheState s_cache;
    return s_cache;
}

inline bool ColorEqual(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

inline winrt::com_ptr<ID2D1LinearGradientBrush> CachedLinearBrush(
    ID2D1DeviceContext* ctx, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
    const D2D1_GRADIENT_STOP* stops, UINT32 stopCount) {
    if (!ctx || !stops || stopCount == 0 || stopCount > kMaxCachedStops) return {};
    auto& state = LinearBrushCache();
    winrt::com_ptr<ID2D1Device> device;
    ctx->GetDevice(device.put());
    if (device.get() != state.owner.get()) {
        state.entries.clear();
        state.owner = std::move(device);
        state.nextEvict = 0;
    }
    for (const auto& e : state.entries) {
        if (e.stopCount != stopCount) continue;
        if (e.p0.x != p0.x || e.p0.y != p0.y || e.p1.x != p1.x || e.p1.y != p1.y) continue;
        bool match = true;
        for (UINT32 i = 0; i < stopCount; ++i) {
            if (e.stops[i].position != stops[i].position || !ColorEqual(e.stops[i].color, stops[i].color)) {
                match = false;
                break;
            }
        }
        if (match) return e.brush;
    }

    winrt::com_ptr<ID2D1GradientStopCollection> col;
    winrt::com_ptr<ID2D1LinearGradientBrush> br;
    if (FAILED(ctx->CreateGradientStopCollection(stops, stopCount, col.put())) || !col) return {};
    if (FAILED(ctx->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), col.get(), br.put())) ||
        !br) {
        return {};
    }

    CachedLinearEntry entry;
    entry.p0 = p0;
    entry.p1 = p1;
    entry.stopCount = stopCount;
    for (UINT32 i = 0; i < stopCount; ++i) entry.stops[i] = stops[i];
    entry.brush = br;

    if (state.entries.size() < kMaxCachedLinearBrushes) {
        state.entries.push_back(std::move(entry));
    } else {
        state.entries[state.nextEvict % kMaxCachedLinearBrushes] = std::move(entry);
        state.nextEvict = (state.nextEvict + 1) % kMaxCachedLinearBrushes;
    }
    return br;
}

}  // namespace detail

// 设备丢失或重建渲染目标时必须清空，杜绝持有已失效 ID2D1DeviceContext 引用导致泄漏
inline void ClearBrushCache() {
    lens::Clear();
    detail::LinearBrushCache() = {};
}

inline void DrawGlassShell(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius, bool dark,
                           float dpiScale, bool accentFocus = false) {
    if (!ctx || rect.right <= rect.left || rect.bottom <= rect.top) return;
    const float depth = std::min(35.0f * dpiScale, (rect.bottom - rect.top) * 0.38f);
    const D2D1_GRADIENT_STOP sheen[]{
        {0, D2D1::ColorF(1, 1, 1, dark ? 0.088f : 0.16f)},
        {0.24f, D2D1::ColorF(0.90f, 0.96f, 1, dark ? 0.025f : 0.05f)},
        {1, D2D1::ColorF(0.83f, 0.92f, 1, 0)}
    };
    if (auto b = detail::CachedLinearBrush(ctx, {rect.left, rect.top}, {rect.left, rect.top + depth}, sheen, 3))
        ctx->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), b.get());
    if (!accentFocus) lens::Rim(ctx, rect, radius, dark, dpiScale, 0.95f);
    if (accentFocus) {
        winrt::com_ptr<ID2D1SolidColorBrush> focus;
        if (SUCCEEDED(ctx->CreateSolidColorBrush(D2D1::ColorF(0.1f, 0.60f, 1, 0.88f), focus.put()))) {
            const float r = std::max(0.0f, radius - dpiScale);
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(lens::Expand(rect, -dpiScale, -dpiScale), r, r),
                                      focus.get(), 1.5f * dpiScale);
        }
    }
}

inline void DrawGlassPill(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius, bool hovered,
                          bool active, D2D1_COLOR_F accent, bool dark, float dpiScale, bool pressed = false,
                          float rimOpacityScale = 1.0f) {
    if (!ctx) return;
    const float h = rect.bottom - rect.top, w = rect.right - rect.left;
    if (w < 3 || h < 3) return;
    const float half = std::min(w, h) * 0.5f;
    const float swell = std::min(half * 0.042f, 0.85f * dpiScale) * (pressed ? 1.0f : (hovered ? 0.52f : 0));
    const auto rc = lens::Expand(rect, swell, swell);
    const float r = std::clamp(radius + swell, 1.0f, half + swell);
    const float lift = pressed ? 0.18f : (hovered ? 0.10f : 0);
    const auto body = [&](float a, float factor, float white) {
        if (active) {
            const auto channel = [=](float v) { return optics::Unit(v * factor + white + lift * 0.17f); };
            return D2D1::ColorF(channel(accent.r), channel(accent.g), channel(accent.b), pressed ? 0.86f : 0.97f);
        }
        return dark ? D2D1::ColorF(0.92f, 0.96f, 1, a + lift)
                    : D2D1::ColorF(0.94f, 0.965f, 0.99f, optics::Unit(a * 1.35f + 0.34f + lift));
    };
    const D2D1_GRADIENT_STOP stops[]{
        {0.0f, body(0.17f, 1.0f, 0.065f)}, {0.22f, body(0.13f, 0.94f, 0.016f)},
        {0.70f, body(0.106f, 0.89f, 0)}, {1.0f, body(0.13f, 0.95f, 0.022f)}
    };
    if (active || hovered || !dark) lens::Shadow(ctx, rc, r, dpiScale, pressed ? 0.025f : (dark ? 0.09f : 0.055f));
    if (auto b = detail::CachedLinearBrush(ctx, {0, rc.top}, {0, rc.bottom}, stops, 4)) {
        ctx->FillRoundedRectangle(D2D1::RoundedRect(rc, r, r), b.get());
    } else {
        lens::Fill(ctx, rc, r, stops[1].color);
    }
    lens::Rim(ctx, rc, r, dark || active, dpiScale, rimOpacityScale * ((active || hovered) ? 0.87f : 0.36f));
}

// Rows share their parent surface. Only a tonal change separates independent items.
inline void DrawGlassCard(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius, bool hovered,
                          bool dark, float /*dpiScale*/) {
    lens::Fill(ctx, rect, radius, dark ? D2D1::ColorF(0.80f, 0.89f, 1, hovered ? 0.13f : 0.035f)
                                      : D2D1::ColorF(1, 1, 1, hovered ? 0.40f : 0.15f));
}

inline void DrawGlassOrb(ID2D1DeviceContext* ctx, float cx, float cy, float radius, bool hovered, bool active,
                         D2D1_COLOR_F accent, bool dark, float dpiScale, bool pressed = false) {
    DrawGlassPill(ctx, D2D1::RectF(cx - radius, cy - radius, cx + radius, cy + radius),
                  radius, hovered, active, accent, dark, dpiScale, pressed);
}

inline void DrawWindowGlass(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius,
                                      bool dark, float dpiScale, float cursorPxX = -1.0f,
                                      float cursorPxY = -1.0f, bool auroraPrism = false) {
    if (!ctx || rect.right - rect.left < 8 || rect.bottom - rect.top < 8) return;
    if (!auroraPrism) DrawGlassShell(ctx, rect, radius, dark, dpiScale);
    if (auroraPrism) {
        const D2D1_GRADIENT_STOP prism[]{
            {0, D2D1::ColorF(0.53f, 0.97f, 1, 0.77f)}, {0.5f, D2D1::ColorF(0.74f, 0.54f, 1, 0.58f)},
            {1, D2D1::ColorF(0.47f, 0.92f, 1, 0.73f)}};
        if (auto b = detail::CachedLinearBrush(ctx, {rect.left, rect.top}, {rect.right, rect.bottom}, prism, 3)) {
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(lens::Expand(rect, -dpiScale, -dpiScale), radius, radius),
                                      b.get(), 1.25f * dpiScale);
        }
    }
    // Pointer highlight stays within the outer silhouette.
    if (cursorPxX >= rect.left && cursorPxX <= rect.right && cursorPxY >= rect.top && cursorPxY <= rect.bottom) {
        const float rad = std::min(160.0f * dpiScale, std::max(rect.right - rect.left, rect.bottom - rect.top) * 0.34f);
        const auto rr = D2D1::RoundedRect(rect, radius, radius);
        const D2D1_GRADIENT_STOP glStops[3] = {
            {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.085f)},
            {0.45f, D2D1::ColorF(0.78f, 0.92f, 1.0f, 0.030f)},
            {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
        };
        winrt::com_ptr<ID2D1GradientStopCollection> gCol;
        winrt::com_ptr<ID2D1RadialGradientBrush> radB;
        if (SUCCEEDED(ctx->CreateGradientStopCollection(glStops, 3, gCol.put())) &&
            SUCCEEDED(ctx->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cursorPxX, cursorPxY), D2D1::Point2F(0, 0),
                                                    rad, rad),
                gCol.get(), radB.put()))) {
            ctx->FillRoundedRectangle(rr, radB.get());
        }
    }

}

inline void DrawLumeLiquidGlassFrame(ID2D1RenderTarget* ctx, const D2D1_RECT_F& rect, float radius,
                                     bool dark, float dpiScale, bool vertical = false) {
    // A normal field in screen coordinates keeps the key light fixed when the Dock rotates.
    (void)vertical;
    lens::Rim(ctx, rect, radius, dark, dpiScale);
}

inline void DrawGlassSwitch(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, bool on, bool hovered,
                            D2D1_COLOR_F accent, bool dark, float dpiScale, float position = -2.0f) {
    if (!ctx) return;
    const float w = rect.right - rect.left, h = rect.bottom - rect.top;
    if (h <= 4 || w < h) return;
    const float t = position < -1 ? (on ? 1.0f : 0.0f) : std::clamp(position, -0.045f, 1.045f);
    const float amount = optics::Unit(t);
    const float open = std::max(hovered ? 0.22f : 0.0f, 4.0f * amount * (1.0f - amount));
    const float r = h * 0.5f;
    lens::Fill(ctx, rect, r, dark ? D2D1::ColorF(0.82f, 0.89f, 0.99f, 0.24f)
                                  : D2D1::ColorF(0.14f, 0.20f, 0.30f, 0.27f));
    accent.a = amount * 0.96f;
    lens::Fill(ctx, rect, r, accent);
    // Adapt the reference 81 x 51 knob / 60 track to the narrower native hit box.
    const float pad = h * 0.075f;
    const float halfWidth = std::min(0.675f * h, w * 0.286f);
    const float cx = rect.left + pad + halfWidth + t * (w - 2 * (pad + halfWidth));
    lens::Thumb(ctx, cx, rect.top + r, halfWidth * (1.0f + open * 0.15f),
                h * (0.425f + 0.158f * open), dpiScale, open, accent, dark);
}

inline void DrawGlassSlider(ID2D1DeviceContext* ctx, float x0, float x1, float cy, float ratio,
                            D2D1_COLOR_F accent, bool dark, float scale, bool hovered, bool dragging) {
    if (!ctx || x1 <= x0 || !(scale > 0)) return;
    const float x = x0 + (x1 - x0) * optics::Unit(ratio);
    const float d = 2.75f * scale;
    const auto track = D2D1::RectF(x0, cy - d, x1, cy + d);
    lens::Fill(ctx, track, d, dark ? D2D1::ColorF(0.78f, 0.87f, 1, 0.23f)
                                    : D2D1::ColorF(0.10f, 0.15f, 0.23f, 0.19f));
    lens::Fill(ctx, D2D1::RectF(x0, cy - d, x, cy + d), d, accent);
    const float open = dragging ? 1.0f : (hovered ? 0.48f : 0.11f);
    lens::Thumb(ctx, x, cy, (10.0f + 3.6f * open) * scale, (7.1f + 2.5f * open) * scale,
                scale, open, accent, dark, d, x0, x1);
}

// macOS Sequoia 原生窗口三色红绿灯按钮（带立体玻璃微高光内圈 + 悬停符号 × / − / ⤢）
inline void DrawMacTrafficLights(ID2D1DeviceContext* ctx, float firstCxPx, float cyPx, float spacingPx,
                                 float radiusPx, bool hoveredGroup, int hoverIdx, float dpiScale) {
    if (!ctx || radiusPx <= 1.0f) return;
    const D2D1_COLOR_F cols[3] = {
        D2D1::ColorF(1.0f, 95 / 255.0f, 86 / 255.0f, 0.98f),
        D2D1::ColorF(1.0f, 189 / 255.0f, 46 / 255.0f, 0.98f),
        D2D1::ColorF(39 / 255.0f, 201 / 255.0f, 63 / 255.0f, 0.98f),
    };
    winrt::com_ptr<ID2D1SolidColorBrush> rimB, sheenB, symB;
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f), rimB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), sheenB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.09f, 0.04f, 0.88f), symB.put());

    for (int i = 0; i < 3; ++i) {
        const float cx = firstCxPx + i * spacingPx;
        const float r = (hoverIdx == i) ? radiusPx * 1.06f : radiusPx;
        winrt::com_ptr<ID2D1SolidColorBrush> fillB;
        ctx->CreateSolidColorBrush(cols[i], fillB.put());
        if (fillB) ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cyPx), r, r), fillB.get());
        if (sheenB) {
            ctx->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(cx, cyPx - r * 0.36f), r * 0.62f, r * 0.34f), sheenB.get());
        }
        if (rimB) {
            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cyPx), r, r), rimB.get(),
                             std::max(0.75f, 0.8f * dpiScale));
        }
        if ((hoveredGroup || hoverIdx == i) && symB) {
            const float sw = std::max(1.1f, 1.25f * dpiScale);
            if (i == 0) {
                const float d = r * 0.40f;
                ctx->DrawLine(D2D1::Point2F(cx - d, cyPx - d), D2D1::Point2F(cx + d, cyPx + d), symB.get(), sw);
                ctx->DrawLine(D2D1::Point2F(cx + d, cyPx - d), D2D1::Point2F(cx - d, cyPx + d), symB.get(), sw);
            } else if (i == 1) {
                const float d = r * 0.48f;
                ctx->DrawLine(D2D1::Point2F(cx - d, cyPx), D2D1::Point2F(cx + d, cyPx), symB.get(), sw);
            } else {
                const float d = r * 0.42f;
                ctx->DrawLine(D2D1::Point2F(cx - d, cyPx), D2D1::Point2F(cx + d, cyPx), symB.get(), sw);
                ctx->DrawLine(D2D1::Point2F(cx, cyPx - d), D2D1::Point2F(cx, cyPx + d), symB.get(), sw);
            }
        }
    }
}

// Shortcut legends are passive hints, not another raised interactive surface.
inline void DrawKeycapBadge(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, const wchar_t* label,
                            IDWriteTextFormat* fmt, bool dark, bool onAccentRow, float dpiScale) {
    if (!ctx || !label) return;
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    if (w <= 4.0f || h <= 4.0f) return;
    const float r = std::min(6.0f * dpiScale, h * 0.36f);

    const auto capRR = D2D1::RoundedRect(rect, r, r);
    lens::Fill(ctx, rect, r, onAccentRow ? D2D1::ColorF(1, 1, 1, 0.22f)
        : (dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0.09f, 0.15f, 0.22f, 0.09f)));
    winrt::com_ptr<ID2D1SolidColorBrush> txtB;
    ctx->CreateSolidColorBrush(
        onAccentRow ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f)
                    : (dark ? D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.88f)
                            : D2D1::ColorF(0.20f, 0.24f, 0.32f, 0.90f)),
        txtB.put());
    if (fmt && txtB) {
        const size_t len = std::char_traits<wchar_t>::length(label);
        if (len > 0) {
            ctx->DrawTextW(label, static_cast<UINT32>(len), fmt, capRR.rect, txtB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
}

// macOS Sequoia 高饱和通透高亮行（用于右键菜单、Spotlight 选中项，上下微妙光泽渐变 + 顶部柔白边缘）
inline void DrawVibrantSelectionRow(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radiusPx,
                                    bool destructive, float dpiScale) {
    if (!ctx) return;
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    if (w <= 2.0f || h <= 2.0f) return;
    const float r = std::min(radiusPx, std::min(w, h) * 0.5f);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, r, r);

    // Keep short white captions legible on both the lightest and darkest wallpapers.
    const D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, D2D1::ColorF(destructive ? 0xC73431u : 0x0965CFu, 1.0f)},
        {1.0f, D2D1::ColorF(destructive ? 0xB62728u : 0x055AC9u, 1.0f)},
    };
    if (auto fill = detail::CachedLinearBrush(
            ctx, D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom), stops, 2)) {
        ctx->FillRoundedRectangle(rr, fill.get());
    }
    lens::Rim(ctx, rect, r, true, dpiScale, 0.28f);
}

}  // namespace LiquidGlass
