#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include "shell/IconExtractor.h"

namespace trash_image {

struct Request {
    std::wstring custom, directory;
    int pixels;
    bool full, mac;
    bool operator==(const Request&) const = default;
};

struct Rendered {
    IconBitmap bitmap;
    bool custom = false;
};

struct Frame {
    Request request;
    Rendered image;
};

// One extractor at a time. A slow decoder holds only its copied parameters
// and the mailbox, never a Dock, HWND, graphics device or completion pointer.
class Queue {
public:
    using Extract = Rendered(*)(const Request&);
    using Submit = bool(*)(std::function<void()>);

    Queue() = default;
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    ~Queue() { Cancel(); }

    // Caller is the UI thread. Keep at most the running request and one successor.
    void RequestImage(Request key, Extract extract, Submit submit) {
        if (!state_) state_ = std::make_shared<State>();
        {
            const std::lock_guard guard(state_->gate);
            ++state_->epoch;
            state_->waiting = Job{std::move(key), state_->epoch, extract};
            state_->ready.reset();
        }
        attempts_ = 0;
        waiting_ = true;
        Start(submit);
    }

    const IconBitmap* Cached(const Request& key) const {
        if (!cache_ || cache_->image.bitmap.Empty()) return nullptr;
        const auto& old = cache_->request;
        // A custom image is independent of the full/empty state.
        if (old == key || (cache_->image.custom && !key.custom.empty() && old.custom == key.custom &&
            old.pixels == key.pixels && old.directory == key.directory)) return &cache_->image.bitmap;
        return nullptr;
    }

    // Called by the existing low-rate UI timer, never the render worker.
    const Frame* Collect(Submit submit) {
        if (!waiting_) return nullptr;
        Start(submit);
        const std::lock_guard guard(state_->gate);
        if (!state_->ready) return nullptr;
        waiting_ = false;
        cache_ = std::move(state_->ready);
        state_->ready.reset();
        return &*cache_;
    }

    void Cancel() {
        if (!state_) return;
        const std::lock_guard guard(state_->gate);
        ++state_->epoch;
        state_->waiting.reset();
        state_->ready.reset();
        waiting_ = false;
    }

private:
    struct Job { Request key; uint64_t epoch; Extract extract; };
    struct State {
        std::mutex gate;
        uint64_t epoch = 0;
        bool running = false;
        std::optional<Job> waiting;
        std::optional<Frame> ready;
    };
    std::shared_ptr<State> state_;
    std::optional<Frame> cache_;
    bool waiting_ = false;
    unsigned attempts_ = 0;

    static void Work(const std::shared_ptr<State>& state) {
        for (;;) {
            std::optional<Job> job;
            {
                const std::lock_guard guard(state->gate);
                if (!state->waiting) { state->running = false; return; }
                job = std::exchange(state->waiting, std::nullopt);
            }
            Rendered image;
            try {
                image = job->extract(job->key);
            } catch (...) {
                // Return a failed frame. UI keeps the local fallback, reports
                // the failure and can accept another request normally.
                image = {};
            }
            const std::lock_guard guard(state->gate);
            if (job->epoch == state->epoch)
                state->ready = Frame{std::move(job->key), std::move(image)};
            if (!state->waiting) { state->running = false; return; }
        }
    }

    void Start(Submit submit) {
        {
            const std::lock_guard guard(state_->gate);
            if (state_->running || !state_->waiting) return;
            state_->running = true;
        }
        try {
            if (submit([state = state_] { Work(state); })) return;
        } catch (...) {
            // Submission can fail before ownership is transferred. Retry on
            // the existing timer, then expose a failed result, never block.
        }
        const std::lock_guard guard(state_->gate);
        state_->running = false;
        if (++attempts_ >= 3 && state_->waiting) {
            state_->ready = Frame{std::move(state_->waiting->key), {}};
            state_->waiting.reset();
        }
    }
};

} // namespace trash_image
