#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace genie_geometry {

// Do not animate a compositor placeholder (zero size, minimized sentinel or a thin strip).
// Ordinary phone portrait and ultra-wide window ratios are well inside this envelope.
inline bool ValidFrame(const RECT& r) {
    const auto w = static_cast<int64_t>(r.right) - r.left;
    const auto h = static_cast<int64_t>(r.bottom) - r.top;
    return w >= 40 && h >= 30 && w <= 32768 && h <= 32768 && w <= h * 24 && h <= w * 24;
}

inline bool VisibleFrame(const RECT& frame, const RECT& screen) {
    if (!ValidFrame(frame) || !ValidFrame(screen)) return false;
    const auto w = static_cast<int64_t>(std::min(frame.right, screen.right)) - std::max(frame.left, screen.left);
    const auto h = static_cast<int64_t>(std::min(frame.bottom, screen.bottom)) - std::max(frame.top, screen.top);
    return w >= 24 && h >= 18;
}

struct Plan {
    RECT box{};
    SIZE surface{};
};

// Preserve negative desktop coordinates. Validate both ends before changing any overlay state.
inline bool BuildPlan(const RECT& frame, POINT destination, const RECT& srcScreen, const RECT& dstScreen,
                      int maxW, int maxH, Plan& out) {
    if (!VisibleFrame(frame, srcScreen) || !ValidFrame(dstScreen) || maxW < 64 || maxH < 64 ||
        destination.x < dstScreen.left || destination.x >= dstScreen.right ||
        destination.y < dstScreen.top || destination.y >= dstScreen.bottom) {
        return false;
    }
    const int64_t x = destination.x, y = destination.y;
    constexpr int64_t pad = 20;
    constexpr int64_t reach = 48;
    const int64_t l = std::max<int64_t>(std::min(srcScreen.left, dstScreen.left),
                                         std::min<int64_t>(frame.left, x - reach) - pad);
    const int64_t t = std::max<int64_t>(std::min(srcScreen.top, dstScreen.top),
                                         std::min<int64_t>(frame.top, y - reach) - pad);
    const int64_t r = std::min<int64_t>(std::max(srcScreen.right, dstScreen.right),
                                         std::max<int64_t>(frame.right, x + reach) + pad);
    const int64_t b = std::min<int64_t>(std::max(srcScreen.bottom, dstScreen.bottom),
                                         std::max<int64_t>(frame.bottom, y + reach) + pad);
    const int64_t w = r - l, h = b - t;
    if (w < 24 || h < 18 || w > 32768 || h > 32768) return false;

    const double scale = std::min({1.0, static_cast<double>(maxW) / static_cast<double>(w),
                                  static_cast<double>(maxH) / static_cast<double>(h)});
    out.box = {static_cast<LONG>(l), static_cast<LONG>(t), static_cast<LONG>(r), static_cast<LONG>(b)};
    out.surface = {std::clamp<LONG>(std::lround(static_cast<double>(w) * scale), 64, maxW),
                   std::clamp<LONG>(std::lround(static_cast<double>(h) * scale), 64, maxH)};
    return true;
}

}  // namespace genie_geometry
