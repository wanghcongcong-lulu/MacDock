#pragma once
#include <windows.h>
#include "core/AtomicFile.h"
#include <unordered_set>
#include <winrt/Windows.Data.Json.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

// One reader for the host and the stand-alone island. A readable prefix
// (even if it parses as a JSON object) is not a complete configuration.
namespace config_file {
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValueType;
enum class ReadResult { Missing, Unavailable, Malformed, Unsupported, Complete };

inline bool IsNewer(std::wstring_view actual, std::wstring_view running) noexcept {
    auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    auto component = [&](std::wstring_view& text) {
        unsigned n = 0;
        while (!text.empty() && digit(text.front())) {
            n = std::min(10000000u, 10u*n + static_cast<unsigned>(text.front()-L'0'));
            text.remove_prefix(1);
        }
        if (!text.empty() && text.front() == L'.') text.remove_prefix(1);
        else text = {};
        return n;
    };
    if(!actual.empty() && (actual.front()==L'v' || actual.front()==L'V')) actual.remove_prefix(1);
    if(!running.empty() && (running.front()==L'v' || running.front()==L'V')) running.remove_prefix(1);
    while(!actual.empty() || !running.empty()) {
        const auto provided=component(actual), available=component(running);
        if(provided!=available) return provided>available;
    }
    return false;
}

inline ReadResult Parse(std::string_view raw, JsonObject& out) {
    out = nullptr;
    if (raw.substr(0,3) == "\xEF\xBB\xBF") raw.remove_prefix(3);
    if (raw.empty()) return ReadResult::Malformed;
    if (raw.size() > static_cast<size_t>(INT_MAX) || raw.find('\0') != std::string_view::npos)
        return ReadResult::Unavailable;
    const int bytes=static_cast<int>(raw.size());
    const int len=MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), bytes, nullptr, 0);
    if (len<=0) return ReadResult::Unavailable;
    std::wstring text(static_cast<size_t>(len),L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), bytes, text.data(),len)!=len)
        return ReadResult::Unavailable;
    if (!JsonObject::TryParse(text,out) || !out) return ReadResult::Malformed;
    if (out.HasKey(L"configVersion")) {
        const auto schema=out.Lookup(L"configVersion");
        if (schema.ValueType()!=JsonValueType::Number) return ReadResult::Unsupported;
        const double version=schema.GetNumber();
        // Check range before the conversion; reject NaN, fractions and sentinels.
        if (!(version>=1 && version<=12) || static_cast<int>(version)!=version)
            return ReadResult::Unsupported;
    }
    return ReadResult::Complete;
}

inline ReadResult ReadBytes(const std::wstring& path,std::string& raw,size_t limit) {
    raw.clear();
    {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return ReadResult::Missing;
            return ReadResult::Unavailable;
        }
        const std::unique_ptr<void, decltype(&CloseHandle)> close(file,&CloseHandle);
        LARGE_INTEGER expected{},actual{};
        if (!GetFileSizeEx(file,&expected) || expected.QuadPart < 0 || expected.QuadPart > INT_MAX ||
            static_cast<uint64_t>(expected.QuadPart)>limit)
            return ReadResult::Unavailable;
        char chunk[16384];
        for (;;) {
            DWORD count{};
            if (!ReadFile(file,chunk,sizeof(chunk),&count,nullptr)) return ReadResult::Unavailable;
            if (!count) break;
            if (raw.size()+count>static_cast<size_t>(expected.QuadPart)) return ReadResult::Unavailable;
            raw.append(chunk,count);
        }
        if (!GetFileSizeEx(file,&actual) || actual.QuadPart!=expected.QuadPart ||
            raw.size()!=static_cast<size_t>(expected.QuadPart)) return ReadResult::Unavailable;
    }
    return ReadResult::Complete;
}

inline ReadResult Read(const std::wstring& path, JsonObject& object, std::string* captured=nullptr, size_t limit=INT_MAX) {
    object = nullptr;
    if(captured) captured->clear();
    std::string raw;
    const auto status=ReadBytes(path,raw,limit);
    if (status!=ReadResult::Complete) return status;
    const auto result=Parse(raw,object);
    if (captured) *captured=std::move(raw);
    return result;
}

// Saving is conditional on the exact bytes observed during preparation, even
// for the initial creation and backup mirrors. The last comparison is made
// *after* writing the temporary file. Non-cooperating writers can still race
// the final filesystem rename; this is not a cross-process compare-exchange.
struct Observation {
    std::string bytes;
    ReadResult status=ReadResult::Unavailable;
    const size_t maxBytes;
    explicit Observation(size_t limit=INT_MAX) : maxBytes(limit) {}
    Observation(const Observation&)=delete;
    Observation& operator=(const Observation&)=delete;
    ~Observation() { if (!bytes.empty()) SecureZeroMemory(bytes.data(),bytes.size()); }

    ReadResult Capture(const std::wstring& path,JsonObject& obj) {
        return status=Read(path,obj,&bytes,maxBytes);
    }

    template<class Validate>
    bool Commit(const std::wstring& path,std::string_view data,Validate validate) const {
        if (data.size()>maxBytes || status==ReadResult::Unavailable || status==ReadResult::Unsupported) {
            SetLastError(ERROR_READ_FAULT);
            return false;
        }
        return atomic_file::WriteIf(path,data,[&]() noexcept {
            try {
                JsonObject actual{nullptr};
                Observation disk(maxBytes);
                if (validate() && disk.Capture(path,actual)==status && disk.bytes==bytes) return true;
                SetLastError(ERROR_REVISION_MISMATCH);
            } catch (...) {
                SetLastError(ERROR_READ_FAULT);
            }
            return false;
        },status!=ReadResult::Missing);
    }

    bool Commit(const std::wstring& path,std::string_view data) const {
        return Commit(path,data,[] { return true; });
    }
};

// Never route actions to the first of several boxes with one logical id.
inline bool UniqueBoxIds(const JsonObject& obj) {
    if (!obj.HasKey(L"desktopBoxes")) return true;
    if (obj.Lookup(L"desktopBoxes").ValueType()!=JsonValueType::Array) return false;
    std::unordered_set<std::wstring> seen;
    for (const auto& row:obj.GetNamedArray(L"desktopBoxes")) {
        if (row.ValueType()!=JsonValueType::Object) return false;
        const auto box=row.GetObject();
        if (!box.HasKey(L"id") || box.Lookup(L"id").ValueType()!=JsonValueType::String) return false;
        const std::wstring id(box.GetNamedString(L"id"));
        if (id.empty() || !seen.insert(id).second) return false;
    }
    return true;
}

// A parsed JSON object is not necessarily a usable snapshot. Version stamps
// alone do not constitute user settings. An unreadable list is not a clear.
inline bool MetadataOnly(const JsonObject& obj) {
    for (const auto& pair:obj) {
        const auto key=pair.Key();
        if (key!=L"configVersion" && key!=L"lastAppliedAppVersion" &&
            key!=L"onboardingSeenVersion") return false;
    }
    return true;
}

inline bool UsablePersonalFields(const JsonObject& obj) {
    for (auto key:{L"quickNote",L"lastAppliedAppVersion",L"onboardingSeenVersion"})
        if (obj.HasKey(key) && obj.Lookup(key).ValueType()!=JsonValueType::String) return false;
    for (auto key:{L"desktopBoxes", L"widgets"}) {
        if (!obj.HasKey(key)) continue;
        const auto value=obj.Lookup(key);
        if (value.ValueType()!=JsonValueType::Array) return false;
        for (const auto& row:value.GetArray()) {
            if (row.ValueType()!=JsonValueType::Object) return false;
            const auto item=row.GetObject();
            const auto text=[&](const wchar_t* field) {
                return item.HasKey(field) && item.Lookup(field).ValueType()==JsonValueType::String &&
                       !item.Lookup(field).GetString().empty();
            };
            if (!text(L"id") || (std::wstring_view(key)==L"desktopBoxes" &&
                item.HasKey(L"title") && !text(L"title"))) return false;
        }
    }
    return true;
}

inline bool MissingBoxLabel(const JsonObject& obj) {
    if (obj.HasKey(L"desktopBoxes"))
        for (auto value:obj.GetNamedArray(L"desktopBoxes"))
            if (!value.GetObject().HasKey(L"title")) return true;
    return false;
}

// The auxiliary editor must not turn a truncated primary into two "good"
// copies. Only the host knows how to recover or migrate malformed pin lists.
inline bool CanEditIslandSettings(const JsonObject& obj) {
    if (MetadataOnly(obj) || !UsablePersonalFields(obj) || !UniqueBoxIds(obj) || MissingBoxLabel(obj)) return false;
    if (!obj.HasKey(L"pinned")) return obj.GetNamedNumber(L"configVersion",9)<12;
    const auto value=obj.Lookup(L"pinned");
    if (value.ValueType()!=JsonValueType::Array) return false;
    for (const auto& row:value.GetArray()) {
        if (row.ValueType()!=JsonValueType::Object) return false;
        const auto pin=row.GetObject();
        if (!pin.HasKey(L"target") || pin.Lookup(L"target").ValueType()!=JsonValueType::String ||
            std::wstring_view(pin.Lookup(L"target").GetString()).find_first_not_of(L" \t\r\n")==std::wstring_view::npos)
            return false;
    }
    return true;
}

// A mirror is not a second primary transaction. Never replace a backup
// written by a later build, an unsupported schema, or a partly readable file.
// An unrelated failure to refresh a mirror must not roll back a valid commit.
inline bool CanRefreshBackup(const std::wstring& path, const JsonObject& next, Observation& watch) {
    JsonObject previous{nullptr};
    switch (watch.Capture(path,previous)) {
    case ReadResult::Missing:
    case ReadResult::Malformed: return true;
    case ReadResult::Complete: break;
    default: return false;
    }
    if (!UsablePersonalFields(previous) || !UniqueBoxIds(previous)) return false;
    for (const auto* key:{L"pinned",L"desktopBoxes",L"quickNote",L"widgets"})
        if (previous.HasKey(key) && !next.HasKey(key)) return false;
    for (const auto* key : {L"lastAppliedAppVersion", L"onboardingSeenVersion"}) {
        if (!previous.HasKey(key)) continue;
        if (previous.Lookup(key).ValueType()!=JsonValueType::String) return false;
        const auto stored=previous.Lookup(key).GetString();
        const auto incoming=next.GetNamedString(key,next.GetNamedString(L"lastAppliedAppVersion",L""));
        if (IsNewer(stored,incoming)) return false;
    }
    return true;
}
}  // namespace config_file
