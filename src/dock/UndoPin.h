#pragma once
#include "app/Config.h"
#include <algorithm>
#include <cstdint>
#include <optional>
namespace dock_undo {
struct Removed {
    DockItemConfig item;
    size_t index;
    uint64_t at;
    bool Available(uint64_t now) const { return now>=at && now-at<=6000; }
    std::optional<size_t> Position(const std::vector<DockItemConfig>& pins) const {
        if (item.target.empty()) return {};
        for (const auto& pinned:pins)
            if (!_wcsicmp(pinned.target.c_str(),item.target.c_str()) && pinned.args==item.args) return {};
        return std::min(index,pins.size());
    }
};
}
