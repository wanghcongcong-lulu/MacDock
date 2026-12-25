#pragma once

#ifndef MACDOCK_TEST_SOURCE_ROOT
#error This header is for isolated tests only.
#endif

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

// Only in the unit-test target. Keep the real picker, cache, decoding, layout
// and persistence logic, but never cross a process/user boundary to exercise it.
namespace offline_test {
// Nonempty only during ConfigGuardTests in a fresh synthetic profile.
inline thread_local std::wstring configIslandFixture;
inline std::atomic<unsigned> applied{}, requested{}, thumbnailMisses{}, prunes{};
inline unsigned RotationCount() noexcept { return applied.load() + requested.load(); }

inline bool BundledTarget(std::wstring_view target) {
    // Deliberate deterministic defaults; no app discovery under a real profile.
    return target == LR"(%WINDIR%\explorer.exe)" || target == LR"(%WINDIR%\System32\notepad.exe)";
}

// In-memory tokens for synthetic round trips only. No account key, disk
// mapping, or cross-process decryptability. Never included in a client.
inline std::mutex secretLock;
inline std::unordered_map<std::wstring,std::wstring> syntheticSecrets;
inline std::wstring PutSynthetic(const std::wstring& value) {
    std::lock_guard<std::mutex> lk(secretLock);
    const auto key = L"dpapi:TEST_ONLY_" + std::to_wstring(syntheticSecrets.size());
    syntheticSecrets.emplace(key, value);
    return key;
}
inline std::wstring TakeSynthetic(const std::wstring& key, bool* failed) {
    std::lock_guard<std::mutex> lk(secretLock);
    const auto found = syntheticSecrets.find(key);
    if (failed) *failed = found == syntheticSecrets.end();
    return found == syntheticSecrets.end() ? std::wstring{} : found->second;
}
}  // namespace offline_test
