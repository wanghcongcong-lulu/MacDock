#pragma once

#include <windows.h>
#include <cstdint>

namespace fullscreen_signals {

struct Target {
    HWND hwnd{};
    HMONITOR monitor{};
    DWORD pid{};
    DWORD tid{};
    explicit operator bool() const noexcept { return hwnd && monitor && pid && tid; }
    bool operator==(const Target&) const = default;
};

enum class Hint { None, Presentation, Game };

// The hint is system-wide, not evidence about an arbitrary foreground HWND.
// Callers of this policy hold a short lock, never across a provider call.
struct Sampler {
    static constexpr uint64_t kMaxAgeMs = 800;
    static constexpr uint64_t kMinQueryGapMs = 200;
    struct Ticket {
        Target target{};
        uint64_t generation{};
        uint64_t sent{};
    };

    Target observed{};
    uint64_t generation{};
    Ticket work{};
    bool busy{};
    bool attempted{};
    bool refreshArmed{};
    Hint hint{};
    uint64_t sampled{};

    void Observe(Target target) noexcept {
        if (observed == target) return;
        observed = target;
        ++generation;
        attempted = false;
        refreshArmed = false;
        hint = Hint::None;
        sampled = 0;
    }

    // A throttled foreground pass can take longer than a hint's lifetime.
    // Permit just one mid-interval renewal for the same eligible target;
    // never prolong the life of a stale hint or a slow provider response.
    bool Start(uint64_t now, bool refresh = false) noexcept {
        if (!observed) return false;
        if (!refresh) refreshArmed = true;
        if (busy) return false;
        if (refresh && (!refreshArmed || !attempted || now < work.sent ||
                        now - work.sent < kMaxAgeMs / 2)) return false;
        if (attempted && now >= work.sent && now - work.sent < kMinQueryGapMs) return false;
        work = {observed, generation, now};
        attempted = true;
        busy = true;
        if (refresh) refreshArmed = false;
        return true;
    }

    bool Current() const noexcept {
        return busy && work.generation == generation && work.target == observed;
    }

    void Complete(Hint value, uint64_t now) noexcept {
        if (Current() && now >= work.sent && now - work.sent <= kMaxAgeMs) {
            hint = value;
            sampled = work.sent;
        }
        busy = false;
    }

    Hint Read(uint64_t now) const noexcept {
        return now >= sampled && now - sampled <= kMaxAgeMs ? hint : Hint::None;
    }
};

}  // namespace fullscreen_signals
