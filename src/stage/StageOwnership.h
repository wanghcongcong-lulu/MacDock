#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include "shell/ActivationPolicy.h"
#include "shell/DesktopRecovery.h"

// The Stage UI thread is the sole producer. WinEvent destruction callbacks
// only invalidate an exact HWND. Emergency cleanup claims each operation at
// most once, without waiting on a mutex owned by a faulting thread.
namespace stage_ownership {
template<size_t Capacity>
class Journal {
    struct Slot {
        std::atomic<HWND> hwnd{};
        std::atomic<uint64_t> owner{}; // saved PID:TID at time of the operation
    };
    std::array<Slot, Capacity> slots{};

    static desktop_recovery::Window Read(const Slot& slot, HWND hwnd) noexcept {
        const uint64_t owner = slot.owner.load();
        if (!hwnd || slot.hwnd.load() != hwnd) return {};
        return {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)),
                static_cast<DWORD>(owner >> 32), static_cast<DWORD>(owner)};
    }
public:
    // Never modify a window that cannot be recorded for rollback.
    bool Track(activation_policy::WindowKey key) noexcept {
        if (!key) return false;
        const HWND hwnd = reinterpret_cast<HWND>(key.hwnd);
        Slot* available = nullptr;
        for (auto& slot : slots) {
            HWND current = slot.hwnd.load();
            if (!current && !available) available = &slot;
            if (current != hwnd) continue;
            const auto previous = Read(slot, hwnd);
            if (previous.pid == key.pid && previous.tid == key.tid) return true;
            if (!slot.hwnd.compare_exchange_strong(current, nullptr)) return false;
            available = &slot;
            break;
        }
        if (!available) {
            // The destroy event may have been missed during shell restart.
            // Reclaim only a demonstrably stale slot, never a live owner.
            for (auto& slot : slots) {
                HWND current = slot.hwnd.load();
                if (!current || (!Read(slot,current).Current() &&
                                 slot.hwnd.compare_exchange_strong(current,nullptr))) {
                    available = &slot;
                    break;
                }
            }
        }
        if (!available) return false;
        available->owner.store((uint64_t{key.pid} << 32) | key.tid);
        available->hwnd.store(hwnd);
        return true;
    }
    void Forget(HWND hwnd) noexcept {
        if (!hwnd) return;
        for (auto& slot : slots) {
            if (slot.hwnd.load() != hwnd) continue;
            slot.hwnd.compare_exchange_strong(hwnd, nullptr);
            return;
        }
    }
    bool Owns(HWND hwnd) const noexcept {
        if (!hwnd) return false;
        for (const auto& slot : slots) {
            if (slot.hwnd.load() == hwnd) return Read(slot, hwnd).Current() && slot.hwnd.load() == hwnd;
        }
        return false;
    }
    bool Take(HWND hwnd) noexcept {
        if (!hwnd) return false;
        for (auto& slot : slots) {
            if (slot.hwnd.load() != hwnd) continue;
            const auto key = Read(slot, hwnd);
            return slot.hwnd.compare_exchange_strong(hwnd, nullptr) && key.Current();
        }
        return false;
    }
    template<typename F>
    void TakeAll(F&& fn) noexcept {
        for (auto& slot : slots) {
            HWND hwnd = slot.hwnd.load();
            if (!hwnd) continue;
            const auto key = Read(slot, hwnd);
            if (slot.hwnd.compare_exchange_strong(hwnd, nullptr) && key.Current()) fn(hwnd);
        }
    }
    template<typename F>
    void CopyTo(F&& fn) const {
        for (const auto& slot : slots) {
            const HWND h = slot.hwnd.load();
            if (!h) continue;
            const auto key = Read(slot, h);
            if (key.Current() && slot.hwnd.load() == h) fn(key);
        }
    }
};
}  // namespace stage_ownership
