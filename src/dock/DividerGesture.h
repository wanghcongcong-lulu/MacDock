#pragma once
#include "dock/DockLayout.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace divider {
inline bool Vertical(DockOrientation edge) {
    return edge==DockOrientation::Left || edge==DockOrientation::Right;
}
// Called only after ruling out direct hits on a painted icon.
inline bool Hit(const DockLayoutResult& layout,float x,float y) {
    for (const auto& l:layout.items) {
        if (l.kind!=DockSlotKind::Separator || l.width<=0 || l.height<=0) continue;
        if (Vertical(layout.orientation)) {
            if (std::abs(y-l.centerY)<=3.5f && x>=l.x && x<=l.x+l.width) return true;
        } else if (std::abs(x-l.centerX)<=3.5f && y>=l.y && y<=l.y+l.height) return true;
    }
    return false;
}
// Screen coordinates prevent feedback from layout changes during a drag.
// Same direction as Veyrell model.js, with the native 32..76 DIP limits.
struct Drag {
    DockOrientation edge;
    float original,dpi;
    int x,y;
    uint64_t epoch;
    float preview;
    float Size(int px,int py) const {
        if (!(dpi>0)) return original;
        const float dx=(static_cast<float>(px)-x)/dpi, dy=(static_cast<float>(py)-y)/dpi;
        const float delta=edge==DockOrientation::Bottom ? -dy : edge==DockOrientation::Top ? dy :
                          edge==DockOrientation::Left ? dx : -dx;
        return std::abs(delta)<3.f ? original : std::clamp(std::round(original+delta),32.f,76.f);
    }
    bool Current(uint64_t input,DockOrientation orientation,float scale,float size) const {
        return epoch==input && orientation==edge && dpi==scale && size==original;
    }
};
} // namespace divider
