#pragma once

#include <atomic>
#include <windows.h>

// Process-local, irreversible isolation of the opt-in test entry. It does not
// modify policies or the user session. No switch exists in ordinary builds.
namespace fixture_boundary {
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
inline std::atomic<unsigned> attempts{0};
inline std::atomic<bool> sealed{false};
inline void Seal() noexcept { sealed.store(true, std::memory_order_release); }
inline unsigned Attempts() noexcept { return attempts.load(std::memory_order_acquire); }
inline bool IsSealed() noexcept {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return true;
#else
    return sealed.load(std::memory_order_acquire) ||
           GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0) != 0;
#endif
}
inline bool BlockExternal() noexcept {
    if (!IsSealed()) return false;
    attempts.fetch_add(1, std::memory_order_relaxed);
    return true;
}
#else
inline constexpr bool BlockExternal() noexcept { return false; }
#endif
} // namespace fixture_boundary
