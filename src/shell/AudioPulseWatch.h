#pragma once

#include "shell/AudioRetry.h"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace audio_pulse {

// One UI endpoint per worker. A hint is not evidence of an unread message:
// it can only wake the regular notification feed. Do not carry a process ID,
// audio data or third-party window pointer in an application message.
class Watch {
public:
    explicit Watch(bool paused=false) : paused_(paused) {}
    bool Next(std::uint64_t& epoch) {
        std::unique_lock lock(mutex_);
        for (;;) {
            changed_.wait(lock, [&]{ return closed_ || !paused_; });
            if (closed_) return false;
            epoch = epoch_;
            if (!changed_.wait_for(lock, std::chrono::milliseconds(100),
                                   [&]{ return closed_ || epoch != epoch_; })) return true;
        }
    }

    // The caller has already returned from all provider calls. Only a
    // nonblocking post to the application's own window is allowed here.
    template<class Post> bool Publish(std::uint64_t epoch, Post&& post) {
        std::lock_guard lock(mutex_);
        if (closed_ || paused_ || epoch != epoch_ || pending_) return false;
        if (!++ticket_) ++ticket_;
        pending_ = post(ticket_);
        return pending_;
    }
    bool Take(std::uintptr_t ticket) {
        std::lock_guard lock(mutex_);
        if (closed_ || paused_ || !pending_ || ticket != ticket_) return false;
        pending_ = false;
        return true;
    }
    void Pause(bool pause) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || pause == paused_) return;
            paused_ = pause;
            pending_ = false;
            ++epoch_;
        }
        changed_.notify_all();
    }
    void Close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            pending_ = false;
            ++epoch_;
        }
        changed_.notify_all();
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t epoch_ = 0;
    std::uintptr_t ticket_ = 0;
    bool paused_ = false;
    bool closed_ = false;
    bool pending_ = false;
};

}  // namespace audio_pulse
