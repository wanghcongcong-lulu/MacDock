#pragma once

#include <cstddef>
#include <string>

struct DockConfig;

namespace BackupSnapshot {
struct Info {
    std::wstring device, time;
};

inline constexpr std::size_t MaxSnapshotBytes = 8 * 1024 * 1024;

bool Export(const std::wstring& configPath, const Info& info, std::string& snapshot,
            std::string& portableContent, std::wstring& error) noexcept;
bool Inspect(const std::wstring& snapshotPath, Info& info, std::wstring& error) noexcept;
bool Restore(const std::wstring& snapshotPath, DockConfig& result, std::wstring& error) noexcept;
// Keep the selected bytes between confirmation and commit, even if the synced file changes.
bool InspectBytes(const std::string& bytes, Info& info, std::wstring& error) noexcept;
bool RestoreBytes(const std::string& bytes, DockConfig& result, std::wstring& error) noexcept;
}
