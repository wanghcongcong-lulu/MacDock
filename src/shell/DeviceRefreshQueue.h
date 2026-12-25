#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

// A copy may be held by a background operation, but owns no window. One reader at a
// time; events arriving during a read invalidate its result and request one more pass.
template<class T>
class DeviceRefreshQueue {
    struct State {
        std::mutex mutex;
        std::optional<T> pending;
        bool busy = false;
        bool again = false;
        bool stopped = false;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();

public:
    // notify runs under the short lifetime lock: only post a message, never call the UI.
    template<class Read, class Notify>
    void Request(bool force, Read read, Notify notify) const {
        const auto state = state_;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->stopped) return;
            if (force) state->pending.reset();
            if (state->busy) {
                state->again |= force;
                return;
            }
            state->busy = true;
        }
        try {
            std::thread([state, force, read = std::move(read), notify = std::move(notify)]() mutable {
                bool retried = false;
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        if (state->stopped) return;
                    }
                    std::optional<T> sample;
                    try {
                        sample.emplace(read(force));
                    } catch (...) {
                        // The first failed read gets one retry. Never publish an empty
                        // list on failure; retain the UI's last valid snapshot.
                    }
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->stopped) return;
                    if (std::exchange(state->again, false)) {
                        force = true;
                        retried = false;
                        continue;
                    }
                    if (!sample && !retried) {
                        retried = force = true;
                        continue;
                    }
                    state->busy = false;
                    if (sample) {
                        state->pending = std::move(sample);
                        notify();
                    }
                    return;
                }
            }).detach();
        } catch (const std::system_error&) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->again = state->busy = false;
        }
    }

    std::optional<T> Take() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return std::exchange(state_->pending, std::nullopt);
    }

    void Stop() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stopped = true;
        state_->pending.reset();
    }
};
