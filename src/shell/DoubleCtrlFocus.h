#pragma once

#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <optional>

namespace double_ctrl_focus {
struct Outcome {
    bool completed = false;
    bool editable = false;
    bool knownNonEditable = false;
};

// A provider can block indefinitely, including inside COM startup or teardown.
// Only its request survives a timeout. Neither a callback nor a late result owns
// a window/monitor, and a blocked call cannot consume a second worker on restart.
class Probe {
public:
    using Provider = Outcome (*)();
    static bool Busy() { return busy_.test(std::memory_order_acquire); }

    static Outcome Try(Provider read, DWORD timeoutMs) {
        if (!read || !timeoutMs || Busy()) return {};
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        auto job = std::make_shared<Request>();
        job->read = read;
        job->deadline = deadline;
        auto holder = std::make_unique<std::shared_ptr<Request>>(job);
        if (busy_.test_and_set(std::memory_order_acq_rel)) return {};
        auto* context = holder.release();
        if (!TrySubmitThreadpoolCallback(&Run, context, nullptr)) {
            delete context;
            busy_.clear(std::memory_order_release);
            return {};
        }
        std::unique_lock lock(job->mutex);
        if (!job->ready.wait_until(lock, deadline, [&] { return job->result.has_value(); })) return {};
        return *job->result;
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Request {
        Provider read = nullptr;
        Clock::time_point deadline;
        std::mutex mutex;
        std::condition_variable ready;
        std::optional<Outcome> result;
    };
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
        const std::unique_ptr<std::shared_ptr<Request>> holder(static_cast<std::shared_ptr<Request>*>(context));
        auto& job = **holder;
        if (instance) CallbackMayRunLong(instance);
        Outcome result;
        if (Clock::now() < job.deadline) {
            try {
                result = job.read();
            } catch (...) {
                OutputDebugStringW(L"MacDock: UIA focus probe failed; using local context only.\n");
            }
        }
        {
            std::lock_guard lock(job.mutex);
            job.result = Clock::now() < job.deadline ? result : Outcome{};
            busy_.clear(std::memory_order_release);
        }
        job.ready.notify_one();
    }
    static inline std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
};
}  // namespace double_ctrl_focus
