#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <array>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>

#include "app/ConfigFile.h"
#include "core/AtomicFile.h"
#include "shell/ClipboardLogic.h"

// Private file-format and write-safety policy. This header does not access the
// system clipboard, enumerate its formats, or register any listeners.
namespace clipboard_history {
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;
using Digest = std::array<unsigned char, 32>;

inline bool Fingerprint(std::string_view bytes, Digest& result) {
    if (bytes.empty() || bytes.size() > MAXDWORD) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    const auto status = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                                   static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    return status >= 0;
}

// Unsupported or incomplete records can still be displayed when readable, but
// a lossy rewrite or an orphan scan based on such a list is never safe.
inline bool CanRoundTrip(const JsonObject& obj) {
    if (!obj || obj.Size() != 1 || !obj.HasKey(L"items")) return false;
    const auto values = obj.Lookup(L"items");
    if (values.ValueType() != JsonValueType::Array) return false;
    std::unordered_set<std::wstring> ids;
    for (const auto& entry : values.GetArray()) {
        if (entry.ValueType() != JsonValueType::Object) return false;
        const auto item = entry.GetObject();
        if (!item.HasKey(L"id") || item.Lookup(L"id").ValueType() != JsonValueType::String) return false;
        const std::wstring id(item.Lookup(L"id").GetString());
        if (id.empty() || !ids.insert(id).second) return false;
        for (const auto& field : item) {
            const auto key = field.Key();
            const auto value = field.Value();
            const auto kind = value.ValueType();
            if (key == L"id" || key == L"text" || key == L"imageCachePath" || key == L"title" ||
                key == L"subtitle" || key == L"signature") {
                if (kind != JsonValueType::String) return false;
            } else if (key == L"category") {
                if (kind != JsonValueType::String ||
                    clipboard_logic::ParseCategoryKey(std::wstring(value.GetString())) ==
                        clipboard_logic::ClipboardCategory::All) return false;
            } else if (key == L"pinned") {
                if (kind != JsonValueType::Boolean) return false;
            } else if (key == L"timestampMs" || key == L"originalFileCount") {
                if (kind != JsonValueType::Number) return false;
                const auto number = value.GetNumber();
                if (!(number >= 0 && number == std::floor(number)) ||
                    (key == L"timestampMs" ? number >= 253402300800000.0 : number > UINT_MAX)) return false;
            } else if (key == L"filePaths") {
                if (kind != JsonValueType::Array) return false;
                for (const auto& path : value.GetArray())
                    if (path.ValueType() != JsonValueType::String) return false;
            } else {
                return false;
            }
        }
    }
    return true;
}

inline bool SafeDirectory(const std::wstring& dir) {
    const auto attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        const auto err = GetLastError();
        return err == ERROR_PATH_NOT_FOUND || err == ERROR_FILE_NOT_FOUND;
    }
    return (attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

inline bool IsCacheName(std::wstring_view name) {
    if (!name.starts_with(L"clip_") || !name.ends_with(L".png")) return false;
    name.remove_prefix(5);
    name.remove_suffix(4);
    auto number = [&]() {
        const auto index = name.find_first_not_of(L"0123456789");
        if (index == 0 || name.empty()) return false;
        name.remove_prefix(index == std::wstring_view::npos ? name.size() : index);
        return true;
    };
    if (!number() || !name.starts_with(L'_')) return false;
    name.remove_prefix(1);
    if (!number() || !name.starts_with(L'x')) return false;
    name.remove_prefix(1);
    return number() && name.empty();
}

inline bool OwnedImage(const std::wstring& full, const std::wstring& dir) {
    const auto path = std::filesystem::path(full);
    return full.find(L'\0') == std::wstring::npos && IsCacheName(path.filename().wstring()) &&
           _wcsicmp(path.parent_path().c_str(), dir.c_str()) == 0;
}

// Older releases can have non-numeric cache names. Only a validated history
// row that explicitly owns an image can authorize retiring one of those paths.
// Directory sweeps and new files still require the exact generated pattern.
inline bool IndexedImage(const std::wstring& full, const std::wstring& dir) {
    if (full.find(L'\0') != std::wstring::npos) return false;
    const auto path = std::filesystem::path(full);
    const auto name = path.filename().wstring();
    return _wcsicmp(path.parent_path().c_str(), dir.c_str()) == 0 &&
           name.starts_with(L"clip_") && name.ends_with(L".png") && name.size() > 9 &&
           name.find_first_of(L":/\\") == std::wstring::npos;
}

inline bool ReserveImage(const std::wstring& full, const std::wstring& dir) {
    if (!SafeDirectory(dir) || !OwnedImage(full, dir)) return false;
    const HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    return CloseHandle(h) != FALSE;
}

inline std::wstring ImageKey(const std::wstring& value) {
    auto text = std::filesystem::path(value).lexically_normal().wstring();
    if (text.starts_with(L"\\\\?\\") && text.size() >= 7 && text[5] == L':') text.erase(0, 4);
    return clipboard_logic::ToLowerCopy(text);
}

inline bool References(const clipboard_logic::ClipboardItem& item, const std::wstring& key) {
    if (!item.imageCachePath.empty() && ImageKey(item.imageCachePath) == key) return true;
    return std::any_of(item.filePaths.begin(), item.filePaths.end(),
                       [&](const auto& path) { return !path.empty() && ImageKey(path) == key; });
}

struct Lease {
    bool writable = false;
    bool missing = false;
    bool uncommittedImage = false; // sole I/O worker: at most one file awaiting its index commit
    Digest expected{};

    bool Current(const std::wstring& path) const noexcept try {
        if (!writable || !SafeDirectory(std::filesystem::path(path).parent_path().wstring())) return false;
        const DWORD attr = GetFileAttributesW(path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            return false;
        JsonObject object{nullptr};
        std::string raw;
        const auto result = config_file::Read(path, object, &raw);
        if (missing) return result == config_file::ReadResult::Missing;
        Digest observed{};
        return result == config_file::ReadResult::Complete && Fingerprint(raw, observed) && observed == expected;
    } catch (...) {
        return false; // no positive proof of a matching predecessor
    }

    bool MayStageImage(const std::wstring& path) const noexcept {
        return !uncommittedImage && Current(path);
    }

    bool Commit(const std::wstring& path, std::string_view bytes) {
        Digest next{};
        if (!writable || !Fingerprint(bytes, next)) return false;
        if (!atomic_file::WriteIf(path, bytes, [this, &path]() noexcept {
                if (Current(path)) return true;
                SetLastError(ERROR_REVISION_MISMATCH);
                return false;
            }, !missing)) return false;
        expected = next;
        missing = false;
        uncommittedImage = false;
        return true;
    }
};
}  // namespace clipboard_history
