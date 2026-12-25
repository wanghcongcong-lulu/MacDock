#pragma once

#include <algorithm>
#include <cstdint>

namespace audio_pulse {

// No audio service/output device: avoid enumerating all roles ten times
// a second. The first reconnect is fast; continuous absence saturates.
class RetryGate {
public:
    bool Due(std::uint64_t now) const noexcept { return now >= next_; }
    void Unavailable(std::uint64_t now) noexcept {
        next_ = now + intervalMs_;
        intervalMs_ = std::min(2000u, 2 * intervalMs_);
    }
    void Ready() noexcept { next_ = 0; intervalMs_ = 100; }
private:
    std::uint64_t next_ = 0;
    unsigned intervalMs_ = 100;
};

}  // namespace audio_pulse
