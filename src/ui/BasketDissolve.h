#pragma once

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ui/DesktopBoxLogic.h"
#include "ui/DesktopFileOps.h"

// #511. The worker owns only values, never a window, callback target, config or BoxInstance.
// Win32 file operations are confined to the two resolved roots. The caller consumes results
// only after publication, and commits only positively completed identities.
namespace basket {
using desktop_file_ops::JoinPathSafe;
using desktop_file_ops::ToExtendedWin32Path;
inline constexpr wchar_t kMarker[] = L".macdock_box";

namespace detail {
struct File {
    HANDLE value;
    explicit File(HANDLE h) : value(h) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    void Close() {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(std::exchange(value, INVALID_HANDLE_VALUE));
    }
    ~File() { Close(); }
};

struct Find {
    HANDLE value;
    ~Find() { if (value != INVALID_HANDLE_VALUE) FindClose(value); }
};

inline std::wstring MarkerPath(const std::wstring& dir) {
    return ToExtendedWin32Path(JoinPathSafe(dir, kMarker));
}

inline bool ReadOwner(HANDLE h, std::wstring& owner) {
    owner.clear();
    BY_HANDLE_FILE_INFORMATION info{};
    if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        info.nNumberOfLinks != 1 || info.nFileSizeHigh != 0 || info.nFileSizeLow > 4096) return false;
    char bytes[4096]{};
    DWORD count = 0;
    if (!ReadFile(h, bytes, sizeof(bytes), &count, nullptr) || count != info.nFileSizeLow) return false;
    const std::string tag(bytes, count);
    if (tag == "MacDockBox\n") return true; // pre-ID marker
    constexpr char prefix[] = "MacDockBox\nid=";
    if (!tag.starts_with(prefix) || tag.size() <= sizeof(prefix) || tag.back() != '\n') return false;
    const auto id = tag.substr(sizeof(prefix) - 1, tag.size() - sizeof(prefix));
    if (id.find_first_of("\r\n\0", 0, 3) != std::string::npos) return false;
    owner = Str::FromUtf8(id);
    return !owner.empty() && Str::ToUtf8(owner) == id;
}

inline bool Owned(HANDLE h, const std::wstring& id) {
    std::wstring owner;
    return ReadOwner(h, owner) && (owner.empty() || owner == id);
}

inline bool DeleteOnClose(HANDLE h) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
}

// Prepare both non-replacing renames before making any change. FileRenameInfo
// uses a byte length, not a character count; zero-initialization keeps ReplaceIfExists off.
struct Rename {
    DWORD bytes;
    std::unique_ptr<BYTE[]> data;
    explicit Rename(const std::wstring& path)
        : bytes(static_cast<DWORD>(sizeof(FILE_RENAME_INFO) + path.size() * sizeof(wchar_t))),
          data(std::make_unique<BYTE[]>(bytes)) {
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(data.get());
        info->FileNameLength = static_cast<DWORD>(path.size() * sizeof(wchar_t));
        std::copy(path.begin(), path.end(), info->FileName);
    }
    bool Apply(HANDLE file) const {
        return SetFileInformationByHandle(file, FileRenameInfo, data.get(), bytes) != FALSE;
    }
};

// Some filesystems cannot unlink an open marker immediately. Keep that very
// handle, park it beside (not inside) the box, then remove only the verified
// directory. If a new marker wins the rollback race, keep both; never overwrite.
inline DWORD RetireByRename(HANDLE directory, HANDLE marker, const std::wstring& storage,
                            const std::wstring& dir) {
    BY_HANDLE_FILE_INFORMATION tag{};
    if (!GetFileInformationByHandle(marker, &tag)) return GetLastError();
    if ((tag.dwFileAttributes & FILE_ATTRIBUTE_READONLY) || tag.nNumberOfLinks != 1)
        return ERROR_ACCESS_DENIED;
    const File root(CreateFileW(ToExtendedWin32Path(storage).c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION parent{};
    if (root.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(root.value, &parent))
        return GetLastError();
    if (!(parent.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (parent.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        parent.dwVolumeSerialNumber != tag.dwVolumeSerialNumber) return ERROR_INVALID_NAME;
    const auto temporary = ToExtendedWin32Path(JoinPathSafe(storage,
        L".macdock_box.pending." + std::to_wstring(tag.nFileIndexHigh) + L"." + std::to_wstring(tag.nFileIndexLow)));
    const auto original = MarkerPath(dir);
    if (temporary.size() > 32767 || original.size() > 32767) return ERROR_FILENAME_EXCED_RANGE;
    const Rename park(temporary), restore(original);
    if (!park.Apply(marker)) return GetLastError();
    DWORD error;
    if (DeleteOnClose(directory)) {
        if (DeleteOnClose(marker)) return ERROR_SUCCESS;
        error = GetLastError();
        FILE_DISPOSITION_INFO keep{FALSE};
        if (!SetFileInformationByHandle(directory, FileDispositionInfo, &keep, sizeof(keep)))
            return GetLastError();
    } else {
        error = GetLastError();
    }
    return restore.Apply(marker) ? error : GetLastError();
}

inline bool Directory(const std::wstring& path, bool allowLinks = false) {
    if (path.empty() || !std::filesystem::path(path).is_absolute()) return false;
    const DWORD attrs = GetFileAttributesW(ToExtendedWin32Path(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
           (allowLinks || !(attrs & FILE_ATTRIBUTE_REPARSE_POINT));
}

inline bool EmptyDirectory(const std::wstring& path) {
    WIN32_FIND_DATAW fd{};
    const auto pattern = ToExtendedWin32Path(JoinPathSafe(path, L"*"));
    Find scan{FindFirstFileW(pattern.c_str(), &fd)};
    if (scan.value == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) return false;
    } while (FindNextFileW(scan.value, &fd));
    return GetLastError() == ERROR_NO_MORE_FILES;
}
} // namespace detail

inline bool ReadMarker(const std::wstring& dir, std::wstring& owner) {
    if (!detail::Directory(dir)) return false;
    detail::File h(CreateFileW(detail::MarkerPath(dir).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return detail::ReadOwner(h.value, owner);
}

// LOCAL-102. CREATE_ALWAYS on an unrecognised .macdock_box used to truncate unrelated data.
// Never truncate an existing path. Upgrade only an exact legacy signature, on the verified handle.
enum class MarkerMode { Normal, RestoreVerified };
inline bool EnsureMarker(const std::wstring& dir, const std::wstring& id = {},
                         MarkerMode mode = MarkerMode::Normal) {
    if (!detail::Directory(dir) || id.find_first_of(L"\r\n\0", 0, 3) != std::wstring::npos) return false;
    const std::string suffix = id.empty() ? "" : "id=" + Str::ToUtf8(id) + "\n";
    if (suffix.size() + 11 > 4096 || (!id.empty() && suffix.size() == 4)) return false;
    const auto path = detail::MarkerPath(dir);
    const bool existing = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    // A marker supplied during cleanup was never ours. In particular a legacy
    // signature arriving now must not be upgraded into a new ownership grant.
    if (existing && mode == MarkerMode::RestoreVerified) return false;
    if (!existing && mode == MarkerMode::Normal && !detail::EmptyDirectory(dir)) return false;
    if (existing) {
        std::wstring owner;
        if (!ReadMarker(dir, owner)) return false;
        if (id.empty() || !owner.empty()) return id.empty() || owner == id;
    }
    detail::File h(CreateFileW(path.c_str(), existing ? GENERIC_READ | FILE_WRITE_DATA : GENERIC_WRITE | DELETE,
                               0, nullptr, existing ? OPEN_EXISTING : CREATE_NEW,
                               FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (h.value == INVALID_HANDLE_VALUE) return false;
    std::wstring owner;
    if (existing && (!detail::ReadOwner(h.value, owner) || !owner.empty())) return false;
    // Only append after verifying the complete pre-ID marker on this exclusive
    // handle. A short/failed write must not leave an unreadable partial signature.
    FILE_END_OF_FILE_INFO original{};
    if (existing && !SetFilePointerEx(h.value, {}, &original.EndOfFile, FILE_END)) return false;
    const std::string tag = existing ? suffix : "MacDockBox\n" + suffix;
    DWORD written = 0;
    const BOOL ok = WriteFile(h.value, tag.data(), static_cast<DWORD>(tag.size()), &written, nullptr);
    if (ok && written == tag.size()) return true;
    const DWORD error = ok ? ERROR_WRITE_FAULT : GetLastError();
    if (existing) {
        if (!SetFileInformationByHandle(h.value, FileEndOfFileInfo, &original, sizeof(original))) return false;
    } else if (!detail::DeleteOnClose(h.value)) {
        return false;
    }
    SetLastError(error);
    return false;
}

inline bool RemoveMarker(const std::wstring& dir, const std::wstring& id) {
    if (!detail::Directory(dir)) return false;
    detail::File h(CreateFileW(detail::MarkerPath(dir).c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return detail::Owned(h.value, id) && detail::DeleteOnClose(h.value);
}

struct StorageIdentity {
    DWORD volume, indexHigh, indexLow;
    bool operator==(const StorageIdentity&) const = default;
};
inline StorageIdentity IdentityOf(const BY_HANDLE_FILE_INFORMATION& folder) {
    return {folder.dwVolumeSerialNumber, folder.nFileIndexHigh, folder.nFileIndexLow};
}

inline std::wstring RenameTicket(const std::wstring& next, StorageIdentity source) {
    return L"R1:" + std::to_wstring(source.volume) + L":" + std::to_wstring(source.indexHigh) +
           L":" + std::to_wstring(source.indexLow) + L":" + next;
}

struct RecoveredName { std::wstring title; StorageIdentity identity; };

// Only examine the two immediate children named in a pending transaction.
// Do not scan the user's storage or authorize a replacement folder by ID alone.
inline std::optional<RecoveredName> RecoverRename(const std::wstring& storage, const std::wstring& id,
                                                   const std::wstring& name, const std::wstring& ticket) {
    if (id.empty() || !ticket.starts_with(L"R1:") || !detail::Directory(storage)) return {};
    size_t start = 3;
    for (int part = 0; part < 3; ++part) {
        const auto end = ticket.find(L':', start);
        if (end == std::wstring::npos || end == start || end - start > 10) return {};
        for (auto i = start; i < end; ++i) if (ticket[i] < L'0' || ticket[i] > L'9') return {};
        start = end + 1;
    }
    const auto next = ticket.substr(start);
    if (next.empty() || name.empty() || next.size() > 255 || name.size() > 255 || name == next ||
        desktop_box_logic::SanitizeBoxFolderName(name) != name ||
        desktop_box_logic::SanitizeBoxFolderName(next) != next) return {};
    for (const auto* leaf : { &name, &next }) {
        const auto path = JoinPathSafe(storage, *leaf);
        const detail::File h(CreateFileW(ToExtendedWin32Path(path).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (h.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h.value, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const auto identity = IdentityOf(info);
        std::wstring owner;
        if (RenameTicket(next, identity) == ticket && ReadMarker(path, owner) && owner == id)
            return RecoveredName{ *leaf, identity };
    }
    return {};
}

enum class RenameOutcome { Kept, Saved, SavePending };

// The two names are immediate children of the same storage root. Rename the
// verified directory itself, never its children. In particular a sharing
// violation is not permission to split the contents into another directory.
template <typename Prepare, typename Commit>
RenameOutcome RenameOwned(const std::wstring& storage, const std::wstring& name,
                          const std::wstring& next, const std::wstring& id,
                          StorageIdentity expected, const Prepare& prepare, const Commit& commit) {
    constexpr auto kept = RenameOutcome::Kept;
    if (id.empty() || name.empty() || next.empty() || name == next || !detail::Directory(storage) ||
        desktop_box_logic::SanitizeBoxFolderName(name) != name ||
        desktop_box_logic::SanitizeBoxFolderName(next) != next) return kept;
    const auto current = JoinPathSafe(storage, name);
    const auto original = ToExtendedWin32Path(current);
    const auto destination = ToExtendedWin32Path(JoinPathSafe(storage, next));
    if (destination.size() > 32767 || original.size() > 32767) return kept;
    const auto open = [](const std::wstring& path, DWORD access) {
        return detail::File(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    };
    const auto directory = [](HANDLE file, BY_HANDLE_FILE_INFORMATION& info) {
        return file != INVALID_HANDLE_VALUE && GetFileInformationByHandle(file, &info) &&
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
    };
    BY_HANDLE_FILE_INFORMATION parent{}, child{};
    const auto root = open(ToExtendedWin32Path(storage), FILE_READ_ATTRIBUTES);
    if (!directory(root.value, parent) || parent.dwVolumeSerialNumber != expected.volume) return kept;
    const auto source = open(original, FILE_READ_ATTRIBUTES | DELETE);
    if (!directory(source.value, child) || IdentityOf(child) != expected) return kept;
    std::wstring owner;
    if (!ReadMarker(current, owner) || owner != id) return kept;
    // Prepare both directions before touching the directory. The original name
    // may be reclaimed while the settings transaction is pending: never replace it.
    const detail::Rename move(destination), rollback(original);
    if (!prepare(RenameTicket(next, expected)) || !move.Apply(source.value)) return kept;
    try {
        if (commit()) return RenameOutcome::Saved;
    } catch (...) {
        // A failed settings transaction must take the same rollback and
        // visible warning path as an explicit save rejection.
        return rollback.Apply(source.value) ? kept : RenameOutcome::SavePending;
    }
    return rollback.Apply(source.value) ? kept : RenameOutcome::SavePending;
}

struct Request {
    std::wstring id, title;
    std::optional<StorageIdentity> expectedStorage;
    // Detached legacy settings can still use an exact pre-ID marker. A loaded
    // instance must not take over an unbound directory through dissolve.
    bool requireBoundMarker = false;
};
// Commit against the current view, not the snapshot from submission. A new box,
// a renamed box and any unprocessed boxes must survive a delayed completion.
template <typename Box>
bool RemoveCompleted(std::vector<Box>& boxes, const std::vector<Request>& removed) {
    return std::erase_if(boxes, [&](const Box& box) {
        return std::any_of(removed.begin(), removed.end(), [&](const Request& item) {
            return !item.id.empty() && item.id == box.id && item.title == box.title;
        });
    }) != 0;
}

// LOCAL-103. A layout update reflects *loaded windows* only. Missing windows do not mean
// deletion. Preserve existing order, disambiguate legacy duplicate IDs by title, and only
// append an explicitly created box. Stale snapshots cannot add completed boxes back.
template <typename Box>
void MergeCurrent(std::vector<Box>& current, const std::vector<Box>& loaded, const std::wstring& addedId) {
    if (&current == &loaded) return;
    for (const auto& box : loaded) {
        if (box.id.empty()) continue;
        const auto sameId = [&](const auto& b) { return b.id == box.id; };
        const auto sameBox = [&](const auto& b) { return sameId(b) && b.title == box.title; };
        const auto count = std::count_if(current.begin(), current.end(), sameId);
        if (!count) {
            if (box.id == addedId) current.push_back(box);
        } else if (count == 1 && std::count_if(loaded.begin(), loaded.end(), sameId) == 1) {
            *std::find_if(current.begin(), current.end(), sameId) = box;
        } else if (std::count_if(current.begin(), current.end(), sameBox) == 1 &&
                   std::count_if(loaded.begin(), loaded.end(), sameBox) == 1) {
            *std::find_if(current.begin(), current.end(), sameBox) = box;
        }
    }
}

struct Roots { std::wstring storage, desktop; };
struct Result {
    size_t moved = 0;
    size_t failed = 0;
    DWORD error = ERROR_SUCCESS;
    bool removed = false;
    void Fail(DWORD cause) {
        ++failed;
        if (!error) error = cause ? cause : ERROR_GEN_FAILURE;
    }
};

// No shell overwrite UI or recursive deletion. A cross-volume folder receives a brand
// new directory, and the existing guarded walker keeps both ends on partial failure.
inline bool MoveNoReplace(const std::wstring& source, const std::wstring& destination) {
    const auto from = ToExtendedWin32Path(source);
    const auto to = ToExtendedWin32Path(destination);
    const DWORD attrs = GetFileAttributesW(from.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    const bool link = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const bool folder = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const DWORD flags = (link || folder) ? 0 : MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH;
    if (!MoveFileExW(from.c_str(), to.c_str(), flags)) {
        if (GetLastError() != ERROR_NOT_SAME_DEVICE || !folder || link) return false;
        if (desktop_file_ops::DirectoryTreeContainsReparsePoint(source) ||
            !desktop_file_ops::MoveDirectoryEntries(source, destination)) return false;
    }
    // MOVEFILE_COPY_ALLOWED can report success even if the source could not be removed.
    return GetFileAttributesW(from.c_str()) == INVALID_FILE_ATTRIBUTES &&
           GetLastError() == ERROR_FILE_NOT_FOUND && desktop_file_ops::PathExistsAny(destination);
}

inline std::wstring UniqueTarget(const std::wstring& desktop, const std::wstring& name) {
    const auto original = JoinPathSafe(desktop, name);
    const bool metadata = !_wcsicmp(name.c_str(), L"desktop.ini") || !_wcsicmp(name.c_str(), L"Thumbs.db");
    // Make room for the collision suffix even for 255-code-unit components. Preserve the
    // extension and don't cut a surrogate pair. An unrepresentable name fails without deletion.
    auto fit = [&](const std::wstring& path) {
        const auto start = path.find_last_of(L"\\/") + 1;
        if (path.size() <= start + 255) return path;
        const auto dot = name.find_last_of(L'.');
        const auto stem = (dot == std::wstring::npos || dot == 0) ? name.size() : dot;
        const auto excess = path.size() - start - 255;
        if (stem <= excess) return path;
        size_t keep = stem - excess;
        if (name[keep - 1] >= 0xd800 && name[keep - 1] <= 0xdbff) --keep;
        return keep ? path.substr(0, start + keep) + path.substr(start + stem) : path;
    };
    return fit(desktop_box_logic::ResolveUniqueDestPath(desktop, name, [&](const std::wstring& path) {
        return (metadata && path == original) || desktop_file_ops::PathExistsAny(fit(path));
    }));
}

// LOCAL-095. Resolving a redirected desktop can take arbitrarily long. At commit
// time check the storage, its marker and the selected file, not just their names.
// Keep the source handles until the non-replacing same-volume rename is complete.
template <class Stop>
std::wstring ReturnToDesktop(const std::wstring& path, const std::wstring& dir, const std::wstring& id,
                             StorageIdentity storage, StorageIdentity expectedItem,
                             const std::wstring& desktop, const Stop& stopping) {
    if (stopping() || path.empty() || id.empty() || !detail::Directory(dir) ||
        !detail::Directory(desktop, true) || desktop_file_ops::IsSameOrSubPath(dir, desktop) ||
        desktop_file_ops::IsSameOrSubPath(desktop, dir)) return {};
    const auto name = std::filesystem::path(path).filename().wstring();
    if (name.empty() || name == L"." || name == L".." || !_wcsicmp(name.c_str(), kMarker) ||
        name.find(L':') != std::wstring::npos || JoinPathSafe(dir, name) != path) return {};
    const auto from = ToExtendedWin32Path(path);
    detail::File folder(CreateFileW(ToExtendedWin32Path(dir).c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (folder.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(folder.value, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || IdentityOf(info) != storage) return {};
    detail::File marker(CreateFileW(detail::MarkerPath(dir).c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    std::wstring owner;
    if (!detail::ReadOwner(marker.value, owner) || owner != id || stopping()) return {};
    const auto target = UniqueTarget(desktop, name);
    if (target.empty() || stopping()) return {};
    const auto to = ToExtendedWin32Path(target);
    if (from.size() > 32767 || to.size() > 32767) return {};
    detail::File selected(CreateFileW(from.c_str(), FILE_READ_ATTRIBUTES | DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (selected.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(selected.value, &info) ||
        IdentityOf(info) != expectedItem || stopping()) return {};
    const detail::Rename move(to);
    if (move.Apply(selected.value)) return target;
    if (GetLastError() != ERROR_NOT_SAME_DEVICE || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        stopping()) return {};
    // Cross-volume fallback is not atomic. Never invoke Shell or merge existing
    // destinations, and retain any partial result for inspection on failure.
    selected.Close();
    if (MoveNoReplace(path, target)) return target;
    return {};
}

// LOCAL-210. COPY-only sources and Ctrl-drag must never enter the move path.
// Create new entries only. If a directory fails halfway, keep its contents; never
// try to clean up a tree whose children could have changed during the copy.
template <class Stop>
bool CopyNoReplace(const std::wstring& source, const std::wstring& destination,
                   const Stop& stopping, unsigned depth = 0) {
    if (stopping() || depth > 32 || desktop_file_ops::IsSameOrSubPath(source, destination)) return false;
    const auto from = ToExtendedWin32Path(source);
    const auto to = ToExtendedWin32Path(destination);
    const DWORD attrs = GetFileAttributesW(from.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return CopyFileExW(from.c_str(), to.c_str(), nullptr, nullptr, nullptr,
                           COPY_FILE_FAIL_IF_EXISTS | COPY_FILE_COPY_SYMLINK) != FALSE;

    if (!CreateDirectoryW(to.c_str(), nullptr)) return false;
    WIN32_FIND_DATAW fd{};
    detail::Find scan{FindFirstFileW(ToExtendedWin32Path(JoinPathSafe(source, L"*")).c_str(), &fd)};
    if (scan.value == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!CopyNoReplace(JoinPathSafe(source, fd.cFileName), JoinPathSafe(destination, fd.cFileName),
                           stopping, depth + 1)) return false;
    } while (FindNextFileW(scan.value, &fd));
    return GetLastError() == ERROR_NO_MORE_FILES;
}

template <class Stop>
size_t Import(const std::vector<std::wstring>& paths, const std::wstring& dir,
              const std::wstring& id, StorageIdentity expectedStorage, bool copy, const Stop& stopping) {
    if (stopping() || !detail::Directory(dir) || id.empty()) return 0;
    detail::File parent(CreateFileW(ToExtendedWin32Path(dir).c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (parent.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(parent.value, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || IdentityOf(info) != expectedStorage) return 0;
    detail::File marker(CreateFileW(detail::MarkerPath(dir).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    // An import is a live operation, not the initial migration of a legacy box.
    std::wstring owner;
    if (!detail::ReadOwner(marker.value, owner) || owner != id) return 0;

    size_t completed = 0;
    for (const auto& src : paths) {
        if (stopping()) break;
        const std::filesystem::path path(src);
        if (!path.is_absolute() || !path.has_filename() || path.lexically_normal() != path ||
            desktop_file_ops::IsSameOrSubPath(src, dir) || desktop_file_ops::IsSameOrSubPath(dir, src)) continue;
        const auto leaf = path.filename().wstring();
        if (leaf.find(L':') != std::wstring::npos) continue;
        const auto target = UniqueTarget(dir, leaf);
        if (copy ? CopyNoReplace(src, target, stopping) : MoveNoReplace(src, target)) ++completed;
    }
    return completed;
}

inline Result Dissolve(const Request& request, const Roots& roots, const std::atomic_bool& cancel) {
    Result out;
    auto fail = [&](DWORD code) { out.Fail(code); return out; };
    if (cancel.load()) return fail(ERROR_CANCELLED);
    // A live box with no verified directory cannot authorize moving what merely
    // happens to exist under its old name. Leave it available for a later retry.
    if (request.requireBoundMarker && !request.expectedStorage) return fail(ERROR_NOT_READY);
    if (request.id.empty() || request.title.empty() ||
        desktop_box_logic::SanitizeBoxFolderName(request.title) != request.title ||
        !detail::Directory(roots.storage) || !detail::Directory(roots.desktop, true))
        return fail(ERROR_INVALID_NAME);
    const auto dir = JoinPathSafe(roots.storage, request.title);
    if (!detail::Directory(dir) || desktop_file_ops::IsSameOrSubPath(dir, roots.desktop) ||
        desktop_file_ops::IsSameOrSubPath(roots.desktop, dir)) return fail(ERROR_INVALID_NAME);

    // Prevent replacement of the source directory while enumerating child paths. Do
    // not follow a directory that has become a link since the initial attribute check.
    const auto directoryPath = ToExtendedWin32Path(dir);
    const auto openSource = [&](DWORD access) {
        return CreateFileW(directoryPath.c_str(), FILE_LIST_DIRECTORY | access,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    };
    detail::File sourceDir(openSource(DELETE));
    const DWORD deleteError = sourceDir.value == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    // Keep the existing partial-progress contract for a folder held open by a
    // reader: move what we can, but retain the original marker for the retry.
    if (deleteError == ERROR_SHARING_VIOLATION) sourceDir.value = openSource(0);
    BY_HANDLE_FILE_INFORMATION folderInfo{};
    if (sourceDir.value == INVALID_HANDLE_VALUE ||
        !GetFileInformationByHandle(sourceDir.value, &folderInfo)) return fail(GetLastError());
    if (!(folderInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (folderInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return fail(ERROR_INVALID_NAME);
    if (request.expectedStorage && IdentityOf(folderInfo) != *request.expectedStorage)
        return fail(ERROR_REVISION_MISMATCH);

    // Pin the verified marker throughout the move; a different or unreadable owner is not ours.
    detail::File marker(CreateFileW(detail::MarkerPath(dir).c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    std::wstring owner;
    if (!detail::ReadOwner(marker.value, owner) ||
        (owner != request.id && (!owner.empty() || request.requireBoundMarker || request.expectedStorage)))
        return fail(ERROR_INVALID_DATA);
    {
        WIN32_FIND_DATAW fd{};
        const auto pattern = ToExtendedWin32Path(JoinPathSafe(dir, L"*"));
        detail::Find scan{FindFirstFileW(pattern.c_str(), &fd)};
        if (scan.value == INVALID_HANDLE_VALUE) return fail(GetLastError());
        do {
            if (cancel.load()) return fail(ERROR_CANCELLED);
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L".." || !_wcsicmp(name.c_str(), kMarker)) continue;
            // LOCAL-101. Preserve even hidden, system and metadata-named user files;
            // never let a moved desktop.ini take effect on the target desktop.
            const auto source = JoinPathSafe(dir, name);
            const auto target = UniqueTarget(roots.desktop, name);
            if (MoveNoReplace(source, target)) ++out.moved;
            else out.Fail(GetLastError());
        } while (FindNextFileW(scan.value, &fd));
        const DWORD error = GetLastError();
        if (error != ERROR_NO_MORE_FILES) out.Fail(error);
    }
    if (out.failed) return out;
    if (cancel.load()) return fail(ERROR_CANCELLED);
    if (deleteError) return fail(deleteError);
    // A shared reader (including a metadata-only handle) can defer an ordinary
    // delete until after recovery has failed. Use an immediate unlink if available.
    FILE_DISPOSITION_INFO_EX unlink{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
    if (!SetFileInformationByHandle(marker.value, FileDispositionInfoEx, &unlink, sizeof(unlink))) {
        const DWORD error = GetLastError();
        if (error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_PARAMETER && error != ERROR_INVALID_FUNCTION)
            return fail(error);
        const auto status = detail::RetireByRename(sourceDir.value, marker.value, roots.storage, dir);
        if (status != ERROR_SUCCESS) return fail(status);
        out.removed = true;
        return out;
    }
    marker.Close();
    // Never drop the verified, non-delete-shared directory handle before the
    // last mutation, including a failed removal's marker recovery.
    if (!detail::DeleteOnClose(sourceDir.value)) {
        const DWORD error = GetLastError();
        // New arrivals or open handles: keep the box and its identity for retry.
        EnsureMarker(dir, request.id, MarkerMode::RestoreVerified);
        return fail(error);
    }
    out.removed = true;
    return out;
}

struct Batch {
    std::vector<Request> targets;
    std::vector<Result> results;
    std::atomic_bool cancel{false}, ready{false};
};

// Start/Contains/Take/Cancel are UI-thread only. Publication is one-way and no completion
// message contains a bearer pointer or uses a potentially recycled HWND.
class Operation {
    using Resolve = std::function<Roots()>;
    using Notify = void (*)(const std::wstring&);
    struct Work {
        std::shared_ptr<Batch> batch;
        Resolve resolve;
        Notify notify;
    };
    std::shared_ptr<Batch> m_current;

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE instance, void* raw) noexcept {
        std::unique_ptr<Work> work(static_cast<Work*>(raw));
        auto& batch = *work->batch;
        CallbackMayRunLong(instance);
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            const auto roots = work->resolve();
            bool changed = false;
            for (size_t i = 0; i < batch.targets.size(); ++i) {
                auto& result = batch.results[i];
                try {
                    result = Dissolve(batch.targets[i], roots, batch.cancel);
                    changed |= result.removed || result.moved != 0;
                } catch (...) {
                    result.Fail(ERROR_UNHANDLED_EXCEPTION);
                }
            }
            if (changed && !batch.cancel.load() && work->notify) work->notify(roots.desktop);
        } catch (...) {
            for (auto& result : batch.results) {
                if (!result.removed && !result.failed) result.Fail(ERROR_UNHANDLED_EXCEPTION);
            }
        }
        if (SUCCEEDED(com)) CoUninitialize();
        batch.ready.store(true, std::memory_order_release);
    }
public:
    Operation() = default;
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;
    ~Operation() { Cancel(); }

    bool Busy() const { return m_current != nullptr; }
    bool Contains(const std::wstring& id) const {
        return Busy() && std::any_of(m_current->targets.begin(), m_current->targets.end(),
                                     [&](const Request& target) { return id == target.id; });
    }
    bool Start(std::vector<Request> requests, Resolve resolve, Notify notify = nullptr) {
        if (Busy() || requests.empty() || !resolve) return false;
        for (size_t i = 0; i < requests.size(); ++i) {
            for (size_t j = 0; j < i; ++j) {
                if (requests[i].id == requests[j].id ||
                    !_wcsicmp(requests[i].title.c_str(), requests[j].title.c_str())) return false;
            }
        }
        auto batch = std::make_shared<Batch>();
        batch->targets = std::move(requests);
        batch->results.resize(batch->targets.size());
        auto* work = new Work{batch, std::move(resolve), notify};
        if (!TrySubmitThreadpoolCallback(Run, work, nullptr)) {
            delete work;
            return false;
        }
        m_current = std::move(batch);
        return true;
    }
    bool Ready() const { return Busy() && m_current->ready.load(std::memory_order_acquire); }
    std::shared_ptr<const Batch> Take() { return Ready() ? std::exchange(m_current, nullptr) : nullptr; }
    std::shared_ptr<const Batch> Cancel() {
        if (Busy()) m_current->cancel.store(true);
        return std::exchange(m_current, nullptr);
    }
};
} // namespace basket
