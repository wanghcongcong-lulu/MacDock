#pragma once

#include <d2d1_1.h>
#include <dwrite.h>
#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace desktop_label {

// A wallpaper grid cannot see a narrow stripe under a name, or a backdrop supplied
// by another compositor. Back the ink, not the whole card, even on a cache hit.
// Use the same layout for bounds and text so wrapping, ellipses and clipping agree.
inline void Draw(ID2D1RenderTarget* ctx, IDWriteFactory* factory, const std::wstring& text,
                 IDWriteTextFormat* format, D2D1_RECT_F rect, ID2D1SolidColorBrush* ink,
                 bool lightText, float scale, D2D1_DRAW_TEXT_OPTIONS opts = D2D1_DRAW_TEXT_OPTIONS_CLIP,
                 bool drawPlate = true) {
    if (!ctx || !format || text.empty() || text.size() > UINT32_MAX ||
        !(rect.right > rect.left && rect.bottom > rect.top)) return;

    winrt::com_ptr<ID2D1SolidColorBrush> spare;
    if (!ink) {
        const auto color = lightText ? D2D1::ColorF(1, 1, 1) : D2D1::ColorF(0.08f, 0.10f, 0.14f);
        if (FAILED(ctx->CreateSolidColorBrush(color, spare.put())) || !spare) return;
        ink = spare.get();
    }
    const auto count = static_cast<UINT32>(text.size());
    winrt::com_ptr<IDWriteTextLayout> layout;
    D2D1_RECT_F plate = rect;
    if (drawPlate && factory && SUCCEEDED(factory->CreateTextLayout(text.data(), count, format, rect.right - rect.left,
                                                                    rect.bottom - rect.top, layout.put())) && layout) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.width > 0 && metrics.height > 0) {
            const float left = rect.left + metrics.left;
            const float top = rect.top + metrics.top;
            const float pad = std::max(1.0f, std::round(2.0f * scale));
            plate.left = std::floor(std::max(rect.left, left)) - pad;
            plate.right = std::ceil(std::min(rect.right, left + metrics.width)) + pad;
            plate.top = std::max(rect.top, std::floor(top));
            plate.bottom = std::min(rect.bottom, std::ceil(top + metrics.height));
            if (plate.bottom <= plate.top || plate.right <= plate.left) plate = rect;
        }
    }

    // Reuse the caller's solid brush and restore it before any glyph draw.
    const auto original = ink->GetColor();
    if (drawPlate) {
        ink->SetColor(lightText ? D2D1::ColorF(0.01f, 0.02f, 0.04f, 0.64f)
                                : D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.62f));
        const float radius = std::max(1.0f, 3.0f * scale);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(plate, radius, radius), ink);
        ink->SetColor(original);
    } else {
        // 液态玻璃卡片上严禁叠画半透明灰色文字底框：改用 macOS 极轻文字柔阴影，保留纯净通透观感
        const float dy = std::max(0.7f, 0.75f * scale);
        const D2D1_RECT_F shRc = D2D1::RectF(rect.left, rect.top + dy, rect.right, rect.bottom + dy);
        ink->SetColor(lightText ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.50f)
                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f));
        ctx->DrawTextW(text.data(), count, format, shRc, ink, opts);
        ink->SetColor(original);
    }
    if (layout) {
        ctx->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.get(), ink, opts);
    } else {
        ctx->DrawTextW(text.data(), count, format, rect, ink, opts);
    }
}

}  // namespace desktop_label
