#pragma once
#include <algorithm>
#include <cstdint>
namespace veyrell {
struct FocusTimer {
    static constexpr int limit = 180 * 60;
    bool running = false, active = false;
    // Preserve subsecond progress across pauses, extension and resume.
    uint64_t durationMs = 25 * 60000;
    uint64_t started = 0;
    uint64_t RemainingMs(uint64_t now) const {
        if (!running || now < started) return durationMs;
        return durationMs - std::min(durationMs, now-started);
    }
    int Remaining(uint64_t now) const {
        return static_cast<int>((RemainingMs(now)+999)/1000);
    }
    bool Start(int minutes, uint64_t now) {
        if (minutes < 1 || minutes > 180 || (active && RemainingMs(now))) return false;
        durationMs = static_cast<uint64_t>(minutes)*60000;
        started=now; active=running=true;
        return true;
    }
    void Reset() { *this = FocusTimer{}; }
    bool Finish(uint64_t now) {
        if (!running || RemainingMs(now)) return false;
        Reset();
        return true;
    }
    void Toggle(uint64_t now) {
        if (running) {
            if (Finish(now)) return;
            durationMs=RemainingMs(now);
            running=false;
        } else {
            started=now;
            active=running=true;
        }
    }
    bool AddMinute(uint64_t now) {
        const auto left=RemainingMs(now);
        if (!left || Remaining(now)>=limit) return false;
        durationMs=std::min<uint64_t>(limit*1000, left+60000);
        if (running) started=now;
        return true;
    }
};
} // namespace veyrell
