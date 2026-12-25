#pragma once

#include <algorithm>
#include <optional>
#include "shell/AudioRetry.h"

namespace volume_intent {

// A bounded composition of slider, wheel and mute events. Clamp *each* wheel
// step: at the top, +5% followed by -5% must still end at 95%. Relative steps
// are evaluated on the current endpoint, never on another device's UI cache.
struct Pending {
    bool level = false;
    float shift = 0.0f;
    float low = 0.0f;
    float high = 1.0f;
    std::optional<bool> mute;

    bool Empty() const noexcept { return !level && !mute.has_value(); }
    bool NeedsBase() const noexcept { return level && low != high; }

    void Set(float value) noexcept {
        level = true;
        shift = 0.0f;
        low = high = std::clamp(value, 0.0f, 1.0f);
        mute.reset();
    }
    void Adjust(float delta) noexcept {
        level = true;
        low = std::clamp(low + delta, 0.0f, 1.0f);
        high = std::clamp(high + delta, 0.0f, 1.0f);
        shift = low == high ? 0.0f : shift + delta;
        mute.reset();
    }
    void Resolve(float& value, bool& muted) const noexcept {
        if (level) {
            value = std::clamp(value + shift, low, high);
            muted = value <= 0.005f;
        }
        if (mute) muted = *mute;
    }
};

}  // namespace volume_intent
