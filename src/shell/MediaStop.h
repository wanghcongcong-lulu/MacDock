#pragma once

#include <windows.h>
#include <atomic>
#include <memory>
#include <stdexcept>

namespace media_stop {

// Never consume the worker wake event for operation completion: normal media
// events must not cancel an in-flight playback command. The stop signal latches.
class Event {
public:
    Event() noexcept : m_event(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~Event() { if (m_event) CloseHandle(m_event); }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;

    HANDLE Get() const noexcept { return m_event; }
    bool IsSet() const noexcept { return m_set.load(std::memory_order_acquire); }
    void Signal() noexcept {
        m_set.store(true, std::memory_order_release);
        if (m_event) SetEvent(m_event);
    }

private:
    HANDLE m_event;
    std::atomic<bool> m_set{false};
};

struct Stopped {};
struct TimedOut {};
// This is an upper bound for a broken provider, not a polling delay. Normal
// completions and shutdown signals wake the worker immediately.
inline constexpr DWORD kOperationLimitMs = 5000;

// Runs on the existing MTA worker. A late provider callback holds the private
// completion event only, never the stop event, session, worker stack or HWND.
// Cancel is requested by the worker, not by the UI thread during destruction.
template<class Start>
auto Await(const Event& stop, Start&& start, DWORD limitMs=kOperationLimitMs) {
    if (stop.IsSet()) throw Stopped{};
    auto done = std::make_shared<Event>();
    if (!stop.Get() || !done->Get()) throw std::runtime_error("SMTC event unavailable");
    if (stop.IsSet()) throw Stopped{};
    auto operation = start();
    operation.Completed([done](auto const&, auto const&) noexcept { done->Signal(); });
    const HANDLE events[] = {stop.Get(), done->Get()};
    const auto wait = WaitForMultipleObjects(2, events, FALSE, limitMs);
    if (wait == WAIT_OBJECT_0 + 1 && !stop.IsSet()) return operation.GetResults();
    operation.Cancel();
    if (stop.IsSet()) throw Stopped{};
    if (wait == WAIT_TIMEOUT) throw TimedOut{};
    throw std::runtime_error("SMTC completion wait failed");
}

}  // namespace media_stop
