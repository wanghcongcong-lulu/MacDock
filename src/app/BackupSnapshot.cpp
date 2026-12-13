#include "pch.h"
#include "app/BackupSnapshot.h"
#include "app/Config.h"
#include "core/StringUtil.h"

#include <map>
#include <tuple>

namespace BackupSnapshot {
namespace {
using namespace winrt::Windows::Data::Json;
constexpr wchar_t SnapshotType[] = L"MacDock.ConfigSnapshot";
struct Failure { const wchar_t* message; };

template<class F>
bool Run(std::wstring& error, F&& operation) noexcept {
    error.clear();
    const wchar_t* message = L"配置或快照格式无效。";
    try {
        operation();
        return true;
    } catch (const Failure& failure) {
        message = failure.message;
    } catch (...) {}
    try { error = message; } catch (...) {}
    return false;
}

std::string ReadFileBytes(const std::wstring& path) {
    HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) throw Failure{L"无法打开配置或快照文件。"};
    winrt::handle file(raw);
    LARGE_INTEGER size{};
    if (GetFileType(raw) != FILE_TYPE_DISK || !GetFileSizeEx(raw, &size) || size.QuadPart <= 0 ||
        size.QuadPart > static_cast<LONGLONG>(MaxSnapshotBytes)) throw Failure{L"文件为空、过大或不可读取。"};
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD count = 0;
    if (!ReadFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) || count != bytes.size())
        throw Failure{L"无法完整读取文件。"};
    return bytes;
}

JsonObject ParseObject(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > MaxSnapshotBytes) throw Failure{L"配置快照为空或过大。"};
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0))
        throw Failure{L"配置快照不是有效的 UTF-8 文本。"};
    // Bound nesting before passing an external document to the WinRT JSON parser.
    int depth = 0;
    bool quoted = false, escaped = false, finished = false;
    for (const char c : bytes) {
        if (c == '\0') throw Failure{L"配置快照包含无效字符。"};
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (finished) {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') throw Failure{L"配置快照末尾包含额外内容。"};
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') {
            if (++depth > 32) throw Failure{L"配置快照嵌套过深。"};
        } else if (c == '}' || c == ']') finished = --depth == 0;
    }
    return JsonObject::Parse(Str::FromUtf8(bytes));
}

void CheckMetadata(const Info& info) {
    for (const auto* text : {&info.device, &info.time}) {
        if (text->size() > 256 || Str::Trim(*text).empty() ||
            std::any_of(text->begin(), text->end(), [](wchar_t c) { return c < L' '; }))
            throw Failure{L"快照缺少有效的设备名称或时间。"};
    }
}

template<class F>
void EachObject(const JsonObject& root, const wchar_t* key, F&& fn) {
    if (root.HasKey(key)) {
        for (const auto& value : root.GetNamedArray(key)) fn(value.GetObject());
    }
}

int MailPort(const JsonObject& entry, bool legacy) {
    const auto* key = legacy ? L"emailImapPort" : L"imapPort";
    const double port = entry.HasKey(key) ? entry.GetNamedNumber(key) : 993;
    if (port < 1 || port > 65535 || port != std::floor(port)) throw Failure{L"无效的 IMAP 端口。"};
    return static_cast<int>(port);
}

void CheckConfig(const JsonObject& config) {
    const double version = config.GetNamedNumber(L"configVersion");
    if (version < 1 || version > DockConfig{}.configVersion || version != std::floor(version))
        throw Failure{L"不支持此配置版本。"};
    if (config.HasKey(L"panelWidgetsVersion") && config.GetNamedNumber(L"panelWidgetsVersion") != 1)
        throw Failure{L"不支持此组件布局版本。"};
    // Every native Save writes pinned, including an explicitly empty list.
    (void)config.GetNamedArray(L"pinned");
    for (const auto& field : config) {
        if (field.Value().ValueType() == JsonValueType::Array && field.Value().GetArray().Size() > 8192)
            throw Failure{L"配置列表过大。"};
    }
    (void)MailPort(config, true);
    EachObject(config, L"emailAccounts", [](const JsonObject& entry) { (void)MailPort(entry, false); });
}

void Remove(const JsonObject& obj, const wchar_t* key) {
    if (obj.HasKey(key)) obj.Remove(key);
}

void Scrub(const JsonObject& config) {
    Remove(config, L"emailAuthCode");
    Remove(config, L"emailAuthCodeRawDpapi");
    EachObject(config, L"aiProviders", [](const JsonObject& provider) {
        Remove(provider, L"apiKey");
        Remove(provider, L"apiKeyRawDpapi");
    });
    EachObject(config, L"emailAccounts", [](const JsonObject& account) {
        Remove(account, L"authCode");
        Remove(account, L"authCodeRawDpapi");
    });
}

struct Document {
    Info info;
    JsonObject config;
};

Document Decode(const std::string& bytes) {
    const auto envelope = ParseObject(bytes);
    if (envelope.GetNamedString(L"type") != SnapshotType || envelope.GetNamedNumber(L"version") != 1)
        throw Failure{L"不是受支持的 MacDock 配置快照。"};
    Document doc{{std::wstring(envelope.GetNamedString(L"device")), std::wstring(envelope.GetNamedString(L"time"))},
                 envelope.GetNamedObject(L"config")};
    CheckMetadata(doc.info);
    CheckConfig(doc.config);
    Scrub(doc.config);
    return doc;
}

DockConfig ParseConfig(const JsonObject& config) {
    bool needsSave = false;
    return DockConfig::ParseJson(config, true, needsSave);
}

Info InspectDocument(const std::string& bytes) {
    auto doc = Decode(bytes);
    (void)ParseConfig(doc.config);
    return std::move(doc.info);
}

using Provider = std::pair<std::wstring, std::wstring>;
using Mailbox = std::tuple<std::wstring, std::wstring, int>;

// Compare the entire API endpoint verbatim, including the case-sensitive URL path.
Provider ProviderIdentity(const JsonObject& entry) {
    return {std::wstring(entry.GetNamedString(L"id", L"")), std::wstring(entry.GetNamedString(L"endpoint", L""))};
}

Mailbox MailIdentity(const JsonObject& entry, bool legacy) {
    const auto address = entry.GetNamedString(legacy ? L"emailAddress" : L"address", L"");
    const auto host = entry.GetNamedString(legacy ? L"emailImapHost" : L"imapHost", L"");
    // Empty host means the native client infers it from this exact address.
    return {std::wstring(address), std::wstring(host), MailPort(entry, legacy)};
}

template<class Key>
void Remember(std::map<Key, std::wstring>& entries, const Key& key, const JsonObject& obj, const wchar_t* field) {
    std::wstring value(obj.GetNamedString(field, L""));
    if (value.empty() || std::get<0>(key).empty()) return;
    const auto [it, inserted] = entries.emplace(key, value);
    if (!inserted && it->second != value) it->second.clear(); // ambiguous local account
}

template<class Key>
void Rebind(const std::map<Key, std::wstring>& entries, const Key& key, const JsonObject& obj, const wchar_t* field) {
    const auto it = entries.find(key);
    if (it == entries.end() || it->second.empty()) return;
    const std::wstring protectedValue = DockConfig::ProtectSecret(it->second, true);
    if (protectedValue.empty()) throw Failure{L"无法保护本机凭据。"};
    obj.Insert(field, JsonValue::CreateStringValue(protectedValue));
}

// The local file only lends its secrets: an entry that cannot be read (for example after a hand edit
// the app tolerates) keeps no secret instead of blocking the restore.
template<class F>
void EachLocalObject(const JsonObject& root, const wchar_t* key, F&& fn) noexcept {
    try {
        if (!root.HasKey(key) || root.Lookup(key).ValueType() != JsonValueType::Array) return;
        for (const auto& value : root.GetNamedArray(key)) {
            try {
                if (value.ValueType() == JsonValueType::Object) fn(value.GetObject());
            } catch (...) {}
        }
    } catch (...) {}
}

void MergeLocalCredentials(const JsonObject& local, const JsonObject& incoming) {
    std::map<Provider, std::wstring> providers;
    std::map<Mailbox, std::wstring> accounts;
    EachLocalObject(local, L"aiProviders", [&](const JsonObject& obj) {
        Remember(providers, ProviderIdentity(obj), obj, L"apiKey");
    });
    EachLocalObject(local, L"emailAccounts", [&](const JsonObject& obj) {
        Remember(accounts, MailIdentity(obj, false), obj, L"authCode");
    });
    std::map<Mailbox, std::wstring> legacy;
    try {
        Remember(legacy, MailIdentity(local, true), local, L"emailAuthCode");
    } catch (...) {}
    EachObject(incoming, L"aiProviders", [&](const JsonObject& obj) {
        Rebind(providers, ProviderIdentity(obj), obj, L"apiKey");
    });
    EachObject(incoming, L"emailAccounts", [&](const JsonObject& obj) {
        const auto key = MailIdentity(obj, false);
        Rebind(accounts.contains(key) ? accounts : legacy, key, obj, L"authCode");
    });
    const auto key = MailIdentity(incoming, true);
    Rebind(legacy.contains(key) ? legacy : accounts, key, incoming, L"emailAuthCode");
}

void AtomicWrite(const std::wstring& path, const std::string& bytes, const wchar_t* failure) {
    GUID id{};
    winrt::check_hresult(CoCreateGuid(&id));
    wchar_t suffix[40];
    StringFromGUID2(id, suffix, ARRAYSIZE(suffix));
    const std::wstring temp = path + suffix + L".tmp";
    HANDLE raw = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) throw Failure{failure};
    struct Cleanup {
        const std::wstring& path;
        ~Cleanup() { DeleteFileW(path.c_str()); }
    } cleanup{temp};
    winrt::handle file(raw);
    DWORD count = 0;
    if (!WriteFile(raw, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) ||
        count != bytes.size() || !FlushFileBuffers(raw)) throw Failure{failure};
    file.close();
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) throw Failure{failure};
}

void Install(const std::string& bytes, DockConfig& result) {
    const auto doc = Decode(bytes);
    (void)ParseConfig(doc.config);
    const auto path = DockConfig::ConfigPath();
    if (!DockConfig::WithFileLock([&] {
        const std::string original = ReadFileBytes(path);
        JsonObject local{nullptr};
        try {
            local = ParseObject(original);
        } catch (...) {} // An unreadable local file lends no secrets; it is still kept as the rollback copy.
        if (local) MergeLocalCredentials(local, doc.config);
        auto parsed = ParseConfig(doc.config);
        parsed.HealBundledPaths();
        // Write this build's own format, so keys only the other device knows are not carried over.
        const auto installed = parsed.ToJsonUtf8();
        if (installed.size() < 16 || installed.size() > MaxSnapshotBytes) throw Failure{L"恢复后的配置无法编码或过大。"};
        // ".first" keeps the configuration from before any restore; it is never overwritten.
        const auto first = path + L".pre-restore.first.bak";
        if (GetFileAttributesW(first.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND)
            AtomicWrite(first, original, L"无法保存恢复前的本机备份。");
        AtomicWrite(path + L".pre-restore.bak", original, L"无法保存恢复前的本机备份。");
        AtomicWrite(path, installed, L"无法原子替换本机配置。");
        static_assert(std::is_nothrow_move_assignable_v<DockConfig>);
        result = std::move(parsed);
        return true;
    })) throw Failure{L"本机配置正在使用中。"};
}
}

bool Export(const std::wstring& path, const Info& info, std::string& snapshot,
            std::string& portableContent, std::wstring& error) noexcept {
    return Run(error, [&] {
        CheckMetadata(info);
        std::string original;
        if (!DockConfig::WithFileLock([&] { original = ReadFileBytes(path); return true; })) throw Failure{L"本机配置正在使用中。"};
        // Read the file the way the app loads it (tolerating hand edits), then publish this build's own
        // format: the snapshot holds exactly what this device runs with, and nothing it does not know.
        bool needsSave = false;
        const auto loaded = DockConfig::ParseJson(ParseObject(original), false, needsSave);
        const auto config = ParseObject(loaded.ToJsonUtf8());
        Scrub(config);
        CheckConfig(config);
        (void)ParseConfig(config);
        auto content = Str::ToUtf8(config.Stringify());
        JsonObject envelope;
        envelope.Insert(L"type", JsonValue::CreateStringValue(SnapshotType));
        envelope.Insert(L"version", JsonValue::CreateNumberValue(1));
        envelope.Insert(L"device", JsonValue::CreateStringValue(info.device));
        envelope.Insert(L"time", JsonValue::CreateStringValue(info.time));
        envelope.Insert(L"config", config);
        auto encoded = Str::ToUtf8(envelope.Stringify());
        if (content.empty() || encoded.empty() || encoded.size() > MaxSnapshotBytes) throw Failure{L"无法编码配置快照或快照过大。"};
        portableContent.swap(content);
        snapshot.swap(encoded);
    });
}

bool InspectBytes(const std::string& bytes, Info& info, std::wstring& error) noexcept {
    return Run(error, [&] { info = InspectDocument(bytes); });
}

bool Inspect(const std::wstring& path, Info& info, std::wstring& error) noexcept {
    return Run(error, [&] { info = InspectDocument(ReadFileBytes(path)); });
}

bool RestoreBytes(const std::string& bytes, DockConfig& result, std::wstring& error) noexcept {
    return Run(error, [&] { Install(bytes, result); });
}

bool Restore(const std::wstring& path, DockConfig& result, std::wstring& error) noexcept {
    return Run(error, [&] { Install(ReadFileBytes(path), result); });
}
}
