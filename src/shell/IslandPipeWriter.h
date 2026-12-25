#pragma once

#include <windows.h>
#include <atomic>
#include <mutex>
#include <string_view>
#include <utility>

namespace island_ipc {

// The verified, local, byte-stream connection is opened and closed by the
// reader thread. UI messages must not wait for the peer to drain a full
// buffer, nor wait behind handle cancellation on disconnect.
class ClientWriter {
public:
    bool Bind(HANDLE handle) {
        if (!handle || handle == INVALID_HANDLE_VALUE) return false;
        DWORD state = PIPE_READMODE_BYTE | PIPE_NOWAIT;
        if (!SetNamedPipeHandleState(handle, &state, nullptr, nullptr)) return false;
        std::lock_guard lock(mutex_);
        if (handle_ != INVALID_HANDLE_VALUE) return false;
        handle_ = handle;
        active_.store(true, std::memory_order_release);
        return true;
    }

    bool Connected() const noexcept {
        return active_.load(std::memory_order_acquire);
    }

    HANDLE Detach() {
        std::lock_guard lock(mutex_);
        active_.store(false, std::memory_order_release);
        return std::exchange(handle_, INVALID_HANDLE_VALUE);
    }

    bool Send(std::string_view frame) {
        // A single final delimiter is essential: if a nonblocking byte write
        // is short, no complete command can be delivered by that prefix.
        if (frame.size() < 2 || frame.size() > 65536 || frame.find('\n') != frame.size() - 1)
            return false;
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock() || !Connected()) return false;
        DWORD written = 0;
        if (WriteFile(handle_, frame.data(), static_cast<DWORD>(frame.size()), &written, nullptr) &&
            written == frame.size()) return true;
        // A short write is NOT a retryable frame. Retire this byte stream,
        // otherwise the next action can join a prefix left at the receiver.
        active_.store(false, std::memory_order_release);
        return false;
    }

private:
    std::mutex mutex_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> active_{false};
};

} // namespace island_ipc
