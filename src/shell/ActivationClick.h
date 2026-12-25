#pragma once

#include <cstdint>

#include "dock/DockLayout.h"

// A slot number is local to one layout, and both pointers and source tokens can be reused.
namespace activation_click {
inline bool Matches(uint64_t pressed, uint64_t current) {
    return pressed != 0 && pressed == current;
}

inline bool Visible(const DockItemLayout& slot) {
    return slot.kind != DockSlotKind::Separator && slot.width > 0 && slot.height > 0;
}

inline int ExactHit(const DockLayoutResult& layout, float x, float y) {
    // Both docks InsertAtTop in index order. A later icon can cover the nearest
    // center while the list reorders. Test painted rectangles first.
    for (size_t n = layout.items.size(); n > 0; --n) {
        const auto& slot = layout.items[n - 1];
        if (Visible(slot) && x >= slot.x && x < slot.x + slot.width &&
            y >= slot.y && y < slot.y + slot.height) {
            return static_cast<int>(n - 1);
        }
    }
    return -1;
}

inline int Hit(const DockLayoutResult& layout, float x, float y) {
    const int direct = ExactHit(layout, x, y);
    if (direct >= 0) return direct;
    // Retain the original edge/gap hit zones beyond the visible rectangles.
    const int hit = DockLayout::HitTest(layout, x, y);
    return hit >= 0 && Visible(layout.items[hit]) ? hit : -1;
}

template <typename IdAt>
int Release(const DockLayoutResult& layout, uint64_t pressed, float x, float y, IdAt idAt) {
    if (!pressed) return -1;
    const int hit = Hit(layout, x, y);
    if (hit >= 0) return Matches(pressed, idAt(hit)) ? hit : -1;

    // Preserve the R3 movement allowance in empty space only. Never let it
    // overrule a positive hit on a different icon, even inside the allowance.
    for (size_t i = 0; i < layout.items.size(); ++i) {
        const auto& slot = layout.items[i];
        if (!Visible(slot) || !Matches(pressed, idAt(static_cast<int>(i)))) continue;
        if (x >= slot.x - 10.0f && x <= slot.x + slot.width + 10.0f &&
            y >= slot.y - 12.0f && y <= slot.y + slot.height + 24.0f) {
            return static_cast<int>(i);
        }
        break;
    }
    return -1;
}
}  // namespace activation_click
