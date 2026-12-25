#include "pch.h"
#ifdef MACDOCK_INTERNAL_VERIFY
#include "core/FixtureBoundary.h"
#endif
#ifdef MACDOCK_TEST_SOURCE_ROOT
#include "core/OfflineTest.h"
#endif
#include "core/AtomicFile.h"

#include <wincrypt.h>

#include "app/Config.h"
#include "app/ConfigLock.h"
#include "app/ConfigFile.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "core/SpotlightCatalog.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "shell/HotkeyManager.h"
#include "ui/MenuBarClockLogic.h"

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;

namespace config_runtime {
// Only kept during the initial recovery. Parsing/normalization takes place
// without a file mutex. Before overwriting a damaged primary, make sure
// neither backup (including a previously missing backup) has changed.
struct Recovery {
    struct Source {
        std::wstring path;
        std::string bytes;
        bool present{};
    };
    std::array<Source,2> snapshots;
    JsonObject merged{nullptr};
    bool StillCurrent() const {
        for (const auto& source:snapshots) {
            std::string bytes;
            JsonObject ignored{nullptr};
            const auto status=config_file::Read(source.path,ignored,&bytes);
            using R=config_file::ReadResult;
            if (status==R::Unsupported || status==R::Unavailable ||
                source.present!=(status!=R::Missing) || bytes!=source.bytes) return false;
        }
        return true;
    }
    ~Recovery() {
        for (auto& source:snapshots)
            if(!source.bytes.empty()) SecureZeroMemory(source.bytes.data(),source.bytes.size());
    }
};

// Access to committed is serialized by config_lock::Lease. Use the exact
// bytes, never just file mtime (two atomic renames can have equal timestamps).
struct LoadAliases {
    // Bound only to the accepted load. Cleared on first successful save,
    // never serialized, and never applied to unrelated future path changes.
    std::unordered_map<std::wstring,std::wstring> repairedTargets;
    std::unordered_map<size_t,std::wstring> assignedIds;
};
struct Revision {
    LoadAliases aliases;
    bool present{};
    std::string committed;
    std::unique_ptr<Recovery> recovery;
    void Accept(bool exists, std::string bytes) noexcept {
        if (!committed.empty()) SecureZeroMemory(committed.data(), committed.size());
        recovery.reset();
        aliases.repairedTargets.clear();
        aliases.assignedIds.clear();
        present=exists;
        committed=std::move(bytes);
    }
    ~Revision() { if(!committed.empty()) SecureZeroMemory(committed.data(),committed.size()); }
};
struct IslandView {
    bool enabled{},autoLine{},autoCollapse{},wechat{};
    std::wstring style;
    explicit IslandView(const DockConfig& c)
        : enabled(c.dynamicIslandEnabled),autoLine(c.islandAutoLineMode),
          autoCollapse(c.islandAutoCollapse),wechat(c.islandWeChatAlert),style(c.islandStyle) {}
};
}  // namespace config_runtime

namespace {

constexpr std::wstring_view kDpapiPrefix = L"dpapi:";

std::wstring ProtectSecretForSave(const std::wstring& plain, const std::wstring& preservedRawDpapi) {
    if (plain.empty()) {
        if (!preservedRawDpapi.empty() && preservedRawDpapi.rfind(kDpapiPrefix, 0) == 0) {
            return DockConfig::ProtectSecret(preservedRawDpapi, true);
        }
        return {};
    }
    auto encrypted = DockConfig::ProtectSecret(plain, false);
    // 加密失败不能当作用户主动清空字段，否则会连同备份一起丢失。
    if (encrypted.empty()) throw winrt::hresult_error(E_FAIL);
    return encrypted;
}

std::wstring ReadStringOr(const JsonObject& obj, std::wstring_view key, const std::wstring& def) {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
        return std::wstring(val.GetString());
    }
    return def;
}

float ReadFloatOr(const JsonObject& obj, std::wstring_view key, float def, float lo, float hi) {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
        const double n = val.GetNumber();
        return std::isfinite(n) ? static_cast<float>(std::clamp<double>(n, lo, hi)) : def;
    }
    return def;
}

double ReadDoubleOr(const JsonObject& obj, std::wstring_view key, double def, double lo, double hi) {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
        const double n = val.GetNumber();
        return std::isfinite(n) ? std::clamp(n, lo, hi) : def;
    }
    return def;
}

int ReadIntOr(const JsonObject& obj, std::wstring_view key, int def) {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
        const double n = val.GetNumber();
        if (!std::isfinite(n) || n < INT_MIN || n > INT_MAX) return def;
        return static_cast<int>(std::lround(n));
    }
    return def;
}

bool ReadBoolOr(const JsonObject& obj, std::wstring_view key, bool def) {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Boolean) {
        return val.GetBoolean();
    }
    return def;
}

std::wstring ResolveDynamicIslandExeForConfig() {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return offline_test::configIslandFixture;
#else
    return Str::ResolveBundledPath(L"tools\\DynamicIsland\\MacDockIsland.exe");
#endif
}

void AppendIfValid(std::vector<DockItemConfig>& list, const std::wstring& name, const std::wstring& target,
                   const std::wstring& args = L"") {
    const std::wstring expanded = Str::ExpandEnv(target);
    const bool isProtocol = expanded.find(L':') != std::wstring::npos &&
                            (expanded.size() < 2 || expanded[1] != L':');
#ifdef MACDOCK_TEST_SOURCE_ROOT
    if (isProtocol || offline_test::BundledTarget(target)) {
#else
    if (isProtocol || GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
#endif
        list.push_back({name, target, args, L""});
    }
}

DockConfig CreateDefaultConfig() {
    DockConfig cfg;
    cfg.quickNote = std::wstring(L"欢迎使用 MacDock ") + kMacDockVersionStr +
        L"\n点这里写便签，按 Esc 完成编辑。\n右键程序坞打开偏好设置，按 Ctrl+F 查找选项。";
    cfg.widgets = DockConfig::DefaultWidgets();
    cfg.aiProviders = DockConfig::DefaultAiProviders();

    AppendIfValid(cfg.pinned, L"访达 (资源管理器)", L"%WINDIR%\\explorer.exe");
    AppendIfValid(cfg.pinned, L"Microsoft Edge",
                  L"%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe");
    AppendIfValid(cfg.pinned, L"Google Chrome",
                  L"%ProgramFiles%\\Google\\Chrome\\Application\\chrome.exe");
    AppendIfValid(cfg.pinned, L"终端", L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\wt.exe");
    AppendIfValid(cfg.pinned, L"备忘录 (记事本)", L"%WINDIR%\\System32\\notepad.exe");
    AppendIfValid(cfg.pinned, L"计算器", L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App");
    AppendIfValid(cfg.pinned, L"系统设置", L"ms-settings:");
    if (const std::wstring islandExe = ResolveDynamicIslandExeForConfig(); !islandExe.empty()) {
        AppendIfValid(cfg.pinned, L"灵动岛", islandExe);
    }

    if (cfg.pinned.empty()) {
        cfg.pinned.push_back({L"访达 (资源管理器)", L"%WINDIR%\\explorer.exe", L"", L""});
        cfg.pinned.push_back({L"备忘录 (记事本)", L"%WINDIR%\\System32\\notepad.exe", L"", L""});
    }
    DockConfig::ApplyMandatoryUpdateDefaults(cfg, false);
    cfg.lastAppliedAppVersion = kMacDockVersionStr;
    return cfg;
}

}  // namespace

// 使用当前 Windows 用户 DPAPI 加密敏感凭据（API Key / 邮箱授权码），杜绝 config.json 明文落盘（BUG-P0-15）
std::wstring DockConfig::ProtectSecret(const std::wstring& plain, bool preserveExistingDpapi) {
    if (plain.empty()) return {};
    if (preserveExistingDpapi && plain.rfind(kDpapiPrefix, 0) == 0) {
        return plain;
    }
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return offline_test::PutSynthetic(plain);
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    std::string utf8 = Str::ToUtf8(plain);
    if (utf8.empty()) return {};

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(utf8.data());
    inBlob.cbData = static_cast<DWORD>(utf8.size());
    DATA_BLOB outBlob{};
    const BOOL ok = CryptProtectData(&inBlob, L"MacDockSecret", nullptr, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN, &outBlob);
    SecureZeroMemory(utf8.data(), utf8.size());
    if (!ok) {
        LOG(L"ProtectSecret: CryptProtectData failed (err=%lu), refusing plaintext fallback.", GetLastError());
        return {};
    }

    DWORD b64Len = 0;
    std::wstring encoded;
    if (CryptBinaryToStringW(outBlob.pbData, outBlob.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                             nullptr, &b64Len) &&
        b64Len > 1) {
        encoded.resize(b64Len);
        if (CryptBinaryToStringW(outBlob.pbData, outBlob.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                                 encoded.data(), &b64Len)) {
            encoded.resize(b64Len);
            while (!encoded.empty() && encoded.back() == L'\0') encoded.pop_back();
        } else {
            LOG(L"ProtectSecret: CryptBinaryToStringW encode failed (err=%lu), refusing plaintext fallback.",
                GetLastError());
            encoded.clear();
        }
    } else {
        LOG(L"ProtectSecret: CryptBinaryToStringW sizing failed (err=%lu), refusing plaintext fallback.",
            GetLastError());
    }
    if (outBlob.pbData) {
        SecureZeroMemory(outBlob.pbData, outBlob.cbData);
        LocalFree(outBlob.pbData);
    }
    if (encoded.empty()) {
        return {};
    }
    return std::wstring(kDpapiPrefix) + encoded;
#endif
}

// 兼容读取 DPAPI 密文与历史明文凭据；解密失败时通过 outDecryptFailed 通知调用方保留原密文
std::wstring DockConfig::UnprotectSecret(const std::wstring& stored, bool* outDecryptFailed) {
    if (outDecryptFailed) *outDecryptFailed = false;
    if (stored.empty() || stored.rfind(kDpapiPrefix, 0) != 0) return stored;
#ifdef MACDOCK_TEST_SOURCE_ROOT
    return offline_test::TakeSynthetic(stored, outDecryptFailed);
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    if (outDecryptFailed) *outDecryptFailed=true;
    return {};
#else
    const std::wstring b64 = stored.substr(kDpapiPrefix.size());
    if (b64.empty()) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }

    DWORD binLen = 0;
    if (!CryptStringToBinaryW(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr,
                              &binLen, nullptr, nullptr) ||
        binLen == 0) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }
    std::vector<BYTE> bin(binLen);
    if (!CryptStringToBinaryW(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, bin.data(),
                              &binLen, nullptr, nullptr)) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }

    DATA_BLOB inBlob{binLen, bin.data()};
    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &outBlob)) {
        LOG(L"UnprotectSecret: CryptUnprotectData failed (err=%lu), preserving original ciphertext.",
            GetLastError());
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }
    std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    std::wstring plain = Str::FromUtf8(utf8);
    if (!utf8.empty()) SecureZeroMemory(utf8.data(), utf8.size());
    return plain;
#endif
}

std::vector<WidgetConfig> DockConfig::DefaultWidgets() {
    // 统一组件宽度 280 DIP + 16 DIP 间距 = 296 DIP 列步长，零重叠
    return {
        {L"clock_1", L"clock", L"medium", L"", 36.0f, 52.0f, true, false, L"", 0},
        {L"weather_1", L"weather", L"medium", L"", 332.0f, 52.0f, true, false, L"", 0},
        {L"ai_1", L"ai", L"medium", L"", 628.0f, 52.0f, true, false, L"", 0},
        {L"docs_1", L"docs", L"medium", L"", 924.0f, 52.0f, true, false, L"", 0},
        {L"clipboard_1", L"clipboard", L"medium", L"", 924.0f, 304.0f, false, false, L"", 0},
        {L"calendar_1", L"calendar", L"medium", L"", 36.0f, 202.0f, false, false, L"", 0},
        {L"sysmon_1", L"sysmon", L"medium", L"", 332.0f, 226.0f, true, false, L"", 0},
        {L"note_1", L"note", L"medium", L"", 36.0f, 432.0f, true, false, L"", 0},
        {L"battery_1", L"battery", L"medium", L"", 332.0f, 394.0f, false, false, L"", 0},
        {L"music_1", L"music", L"medium", L"", 628.0f, 252.0f, false, false, L"", 0},
        {L"pomodoro_1", L"pomodoro", L"medium", L"", 628.0f, 412.0f, false, false, L"", 0},
        {L"aviation_1", L"aviation", L"medium", L"", 628.0f, 52.0f, false, false, L"", 0},
    };
}

std::vector<AiQuotaProviderConfig> DockConfig::DefaultAiProviders() {
    return {
        {L"doubao", L"豆包", L"https://ark.cn-beijing.volces.com/api/v3", L"", 100.0, 0.0, L"¥", false},
        {L"chatgpt", L"ChatGPT", L"https://api.openai.com", L"", 20.0, 0.0, L"$", false},
        {L"deepseek", L"DeepSeek", L"https://api.deepseek.com", L"", 50.0, 0.0, L"¥", false},
        {L"workbuddy", L"WorkBuddy", L"", L"", 50.0, 0.0, L"$", false},
        {L"codex", L"CodeX", L"https://api.openai.com", L"", 50.0, 0.0, L"$", false},
        {L"claude", L"Claude", L"https://api.anthropic.com", L"", 25.0, 0.0, L"$", false},
        {L"gemini", L"Gemini", L"https://generativelanguage.googleapis.com", L"", 20.0, 0.0, L"$", false},
    };
}

std::wstring DockConfig::ConfigPath() {
    return Str::RoamingDataDir() + L"\\config.json";
}

namespace {

std::wstring LocalConfigShadowBackupPath() {
    if (const std::wstring overrideDir = Str::EnvVar(L"MACDOCK_DATA_DIR"); !overrideDir.empty()) {
        return overrideDir + L"\\local_shadow\\config.backup.json";
    }
    return Str::LocalDataDir() + L"\\config.backup.json";
}

// A valid empty JSON object is not evidence of an intentional reset. In
// particular, do not migrate it as v9 and overwrite two recoverable snapshots.
// 兼容未设置 pinned 的旧配置与主动清空的列表，防止损坏的数组掩盖完好备份。
bool HasUsablePins(const JsonObject& root) {
    if (config_file::MetadataOnly(root)) return false;
    // v12 的保存器始终写出 pinned。只有旧版允许省略该字段，空数组仍表示主动清空。
    if (!root.HasKey(L"pinned")) return ReadIntOr(root, L"configVersion", 9) < 12;
    const auto value = root.Lookup(L"pinned");
    using Type = winrt::Windows::Data::Json::JsonValueType;
    if (value.ValueType() != Type::Array) return false;
    const auto pins = value.GetArray();
    if (pins.Size() == 0) return true;
    for (const auto& pin : pins)
        if (pin.ValueType() == Type::Object &&
            !Str::Trim(ReadStringOr(pin.GetObject(), L"target", L"")).empty()) return true;
    return false;
}

// A label is also the backing folder name. A generated default could detach a
// live box from its existing files. Consult both snapshots, never positional
// indices; conflicting labels cannot safely be disambiguated here.
struct BoxLabelIndex {
    std::unordered_map<std::wstring,std::wstring> labels;
    void Collect(const JsonObject& source) {
        if (!source.HasKey(L"desktopBoxes")) return;
        for (auto value:source.GetNamedArray(L"desktopBoxes")) {
            const auto row=value.GetObject();
            if (!row.HasKey(L"title")) continue;
            const auto id=ReadStringOr(row,L"id",L"");
            const auto title=ReadStringOr(row,L"title",L"");
            auto [it,added]=labels.try_emplace(id,title);
            if (!added && it->second!=title) it->second.clear();
        }
    }
    bool Complete(const JsonObject& obj) const {
        if (!obj.HasKey(L"desktopBoxes")) return true;
        // Preserve opaque disabled rows from future builds without assigning
        // a physical path. A live binding with no source is never inferred.
        const bool opaque=!ReadBoolOr(obj,L"desktopBoxesEnabled",false) &&
            config_file::IsNewer(ReadStringOr(obj,L"lastAppliedAppVersion",L""),kMacDockVersionStr);
        for (auto value:obj.GetNamedArray(L"desktopBoxes")) {
            auto row=value.GetObject();
            if (row.HasKey(L"title")) continue;
            const auto it=labels.find(ReadStringOr(row,L"id",L""));
            if (it==labels.end() && opaque) continue;
            if (it==labels.end() || it->second.empty()) return false;
            row.Insert(L"title",JsonValue::CreateStringValue(it->second));
        }
        return true;
    }
};

bool NeedsSnapshotRecovery(const JsonObject& obj) {
    return !HasUsablePins(obj) || !obj.HasKey(L"quickNote") ||
           !obj.HasKey(L"desktopBoxes") || !obj.HasKey(L"widgets") || config_file::MissingBoxLabel(obj);
}

// Merge newest to oldest. A present value, including [], false or "", wins.
// The normal writer omits a few optional keys on deletion; those must not be
// resurrected by a recovery of an unrelated field on a partially valid object.
void FillFromSnapshot(const JsonObject& newer,const JsonObject& older) {
    const bool shell=config_file::MetadataOnly(newer);
    const bool restorePins=!newer.HasKey(L"pinned") || !HasUsablePins(newer);
    // The two mutually exclusive maximize controls form a single preference.
    // If a partial but newer profile has either key, use its own defaults for
    // the missing side just as a normal load does. Otherwise an unrelated
    // recovery (e.g. missing widgets) can switch an older hide mode back on.
    const bool preserveHideChoice=newer.HasKey(L"hideOnMaximized") || newer.HasKey(L"dockHideOnMaximized");
    for (const auto& pair:older) {
        const auto key=pair.Key();
        if (preserveHideChoice && (key==L"hideOnMaximized" || key==L"dockHideOnMaximized")) continue;
        if (key==L"pinned") {
            if (restorePins && HasUsablePins(older)) newer.Insert(key,pair.Value());
            continue;
        }
        if (key==L"lastAppliedAppVersion" || key==L"onboardingSeenVersion") {
            if (!newer.HasKey(key) || config_file::IsNewer(ReadStringOr(older,key,L""),ReadStringOr(newer,key,L"")))
                newer.Insert(key,pair.Value());
            continue;
        }
        if (newer.HasKey(key)) continue;
        if (!shell && (key==L"downloadsStackPath" || key==L"downloadsStackName" ||
            key==L"moduleCustomIcons" || key==L"launchpadCustomApps" ||
            key==L"launchpadAppCategories" || key==L"launchpadUseCounts")) continue;
        newer.Insert(key,pair.Value());
    }
}

using ReadResult=config_file::ReadResult;
bool RefuseRead(ReadResult result) {
    return result==ReadResult::Unavailable || result==ReadResult::Unsupported;
}

void RememberLoad(DockConfig& cfg, bool present, std::string primary) {
    cfg.runtimeRevision=std::make_shared<config_runtime::Revision>();
    cfg.runtimeRevision->Accept(present,std::move(primary));
    cfg.runtimeIslandView=std::make_shared<config_runtime::IslandView>(cfg);
}

bool IsSharedKey(std::wstring_view key) {
    return key==L"dynamicIslandEnabled" || key==L"islandStyle" || key==L"islandAutoLineMode" ||
           key==L"islandAutoCollapse" || key==L"islandWeChatAlert";
}
bool OnlyIslandChanged(const JsonObject& previous,const JsonObject& disk) {
    for (const auto& pair:previous) {
        const auto key=pair.Key();
        if (!IsSharedKey(key) && (!disk.HasKey(key) || pair.Value().Stringify()!=disk.Lookup(key).Stringify()))
            return false;
    }
    for (const auto& pair:disk) {
        if (!IsSharedKey(pair.Key()) && !previous.HasKey(pair.Key())) return false;
    }
    return true;
}

// The config schema is not the release number: upgrading a 4.2.0 profile
// to 4.2.1 must retain opaque schema-12 fields before all mirrors refresh.
// Keep the separate forward-version guard and honor deliberate removals.
void PreserveProfileExtensions(const JsonObject& previous,const JsonObject& out,
                               const config_runtime::LoadAliases& aliases) {
    const auto stamp=ReadStringOr(previous,L"lastAppliedAppVersion",L"");
    const bool sameSchema=previous.GetNamedNumber(L"configVersion",0)==12;
    if (!sameSchema && !config_file::IsNewer(stamp,kMacDockVersionStr)) return;
    for (const auto& pair:previous) {
        const auto key=pair.Key();
        if (out.HasKey(key) || key==L"downloadsStackPath" || key==L"downloadsStackName" ||
            key==L"moduleCustomIcons" || key==L"launchpadCustomApps" || key==L"launchpadAppCategories" ||
            key==L"launchpadUseCounts" || key==L"onboardingSeenVersion" ||
            key==L"macWindowTrafficLights") continue;
        out.Insert(key,pair.Value());
    }
    using Type=winrt::Windows::Data::Json::JsonValueType;
    // Keep future modules strictly as serialized extensions. They must not
    // appear in the live renderer or trigger icon loads, but a Save() by a
    // client from this branch must not erase their reserved places either.
    const auto knownModule=[](std::wstring_view id) {
        return id==L"music" || id==L"iphone" || id==L"downloads" || id==L"tray" ||
               id==L"power" || id==L"clock" || id==L"trash";
    };
    if (previous.HasKey(L"rightModules") && previous.Lookup(L"rightModules").ValueType()==Type::Array &&
        out.HasKey(L"rightModules") && out.Lookup(L"rightModules").ValueType()==Type::Array) {
        const auto current=out.GetNamedArray(L"rightModules");
        JsonArray ordered;
        uint32_t next=0;
        bool extended=false;
        for (const auto& row:previous.GetNamedArray(L"rightModules")) {
            if (row.ValueType()==Type::Object || row.ValueType()==Type::Array) {
                // Opaque future descriptors stay in their original slots;
                // they are never admitted into the runtime module list.
                ordered.Append(row);
                extended=true;
                continue;
            }
            if (row.ValueType()!=Type::String) continue;
            const auto id=row.GetString();
            if (id.empty()) continue;
            if (!knownModule(id)) {
                ordered.Append(row);
                extended=true;
            } else if (next<current.Size()) ordered.Append(current.GetAt(next++));
        }
        if (extended) {
            while (next<current.Size()) ordered.Append(current.GetAt(next++));
            out.SetNamedValue(L"rightModules",ordered);
        }
    }
    if (previous.HasKey(L"moduleCustomIcons") && previous.Lookup(L"moduleCustomIcons").ValueType()==Type::Object) {
        auto icons=out.GetNamedObject(L"moduleCustomIcons",JsonObject{});
        for (const auto& pair:previous.GetNamedObject(L"moduleCustomIcons")) {
            if (!knownModule(pair.Key()) && !icons.HasKey(pair.Key())) icons.Insert(pair.Key(),pair.Value());
        }
        if (icons.Size()) out.SetNamedValue(L"moduleCustomIcons",icons);
    }
    for (auto list:{L"pinned",L"launchpadCustomApps",L"desktopBoxes",L"widgets",L"aiProviders",L"emailAccounts"}) {
        if (!previous.HasKey(list) || !out.HasKey(list) || previous.Lookup(list).ValueType()!=Type::Array ||
            out.Lookup(list).ValueType()!=Type::Array) continue;
        const std::wstring_view kind{list};
        const bool byTarget=kind==L"pinned" || kind==L"launchpadCustomApps";
        auto identity=[byTarget,kind,&aliases](const JsonObject& item,size_t oldRow) {
            auto result=ReadStringOr(item,byTarget?L"target":L"id",L"");
            if(oldRow!=SIZE_MAX && kind==L"pinned") {
                auto found=aliases.repairedTargets.find(result);
                if(found!=aliases.repairedTargets.end()) result=found->second;
            } else if (oldRow!=SIZE_MAX && kind==L"emailAccounts" && result.empty()) {
                auto found=aliases.assignedIds.find(oldRow);
                if(found!=aliases.assignedIds.end()) result=found->second;
            }
            if (result.empty() || result.find(L'\0')!=std::wstring::npos) return std::wstring{};
            auto append=[&](const wchar_t* name) {
                const auto part=ReadStringOr(item,name,L"");
                if (part.find(L'\0')!=std::wstring::npos) return false;
                result.push_back(L'\0');
                result.append(part);
                return true;
            };
            if (byTarget && !append(L"args")) return std::wstring{};
            // Never carry a service extension over to a different endpoint
            // or another mail account, even if an editor reuses its row id.
            if (kind==L"aiProviders" && !append(L"endpoint")) return std::wstring{};
            if (kind==L"emailAccounts") {
                if (!append(L"address") || !append(L"imapHost")) return std::wstring{};
                result.push_back(L'\0');
                result.append(std::to_wstring(ReadIntOr(item,L"imapPort",993)));
            }
            return result;
        };
        auto merge=[&](const JsonObject& prev,const JsonObject& item) {
            if (std::wstring_view(list)==L"desktopBoxes" && !prev.HasKey(L"title") &&
                ReadStringOr(item,L"title",L"")==L"工作收纳框" && !ReadBoolOr(out,L"desktopBoxesEnabled",false))
                item.Remove(L"title");
            for (const auto& extra:prev) {
                const auto key=extra.Key();
                if (std::wstring_view(list)==L"desktopBoxes" && key==L"macDockStorageRenameV1" &&
                    ReadStringOr(prev,L"macDockStorageRenameV1",L"").starts_with(L"R1:")) continue;
                if (!item.HasKey(key) && key!=L"customIcon" && key!=L"args" && key!=L"transparent" &&
                    key!=L"stackId" && key!=L"stackOrder" && key!=L"monitorId") item.Insert(key,extra.Value());
            }
        };
        // Match duplicate command lines before falling back to a unique
        // rename/icon edit. Old ordinal order alone would swap extensions
        // on reorder or move a removed pin's data to the next pin.
        struct Rows {
            std::vector<JsonObject> before,after;
        };
        std::unordered_map<std::wstring,Rows> groups;
        size_t row=0;
        for(auto value:previous.GetNamedArray(list)) {
            auto index=row++;
            if(value.ValueType()!=Type::Object) continue;
            auto item=value.GetObject();
            auto key=identity(item,index);
            if(!key.empty()) groups[key].before.push_back(item);
        }
        for(auto value:out.GetNamedArray(list)) {
            if(value.ValueType()!=Type::Object) continue;
            auto item=value.GetObject();
            auto found=groups.find(identity(item,SIZE_MAX));
            if(found!=groups.end()) found->second.after.push_back(item);
        }
        for(auto& [_,rows]:groups) {
            if(rows.after.empty()) continue;
            if(rows.before.size()==1 && rows.after.size()==1) {
                merge(rows.before.front(),rows.after.front());
                continue;
            }
            if(!byTarget) continue; // conflicting service IDs are not unique
            auto label=[](const JsonObject& item) {
                auto name=ReadStringOr(item,L"name",ReadStringOr(item,L"target",L""));
                auto icon=ReadStringOr(item,L"customIcon",L"");
                return std::to_wstring(name.size())+L":"+name+icon;
            };
            std::unordered_map<std::wstring,std::vector<JsonObject>> labels;
            for(auto i=rows.before.rbegin();i!=rows.before.rend();++i) labels[label(*i)].push_back(*i);
            size_t pairs=0;
            JsonObject unpaired{nullptr};
            for(const auto& item:rows.after) {
                auto match=labels.find(label(item));
                if(match==labels.end() || match->second.empty()) {unpaired=item;continue;}
                merge(match->second.back(),item);
                match->second.pop_back();
                ++pairs;
            }
            if (pairs && unpaired && rows.before.size()==pairs+1 && rows.after.size()==pairs+1) {
                for(const auto& entry:labels) if(entry.second.size()==1) merge(entry.second.back(),unpaired);
            } else if (unpaired && rows.before.size()!=rows.after.size()) {
                // Deletion plus icon edit: an unambiguous display name can
                // still identify the sole matching command.
                if(rows.after.size()!=pairs+1) continue;
                const auto name=ReadStringOr(unpaired,L"name",L"");
                JsonObject one{nullptr};size_t count=0;
                if(!name.empty()) for(auto& entry:labels) for(const auto& old:entry.second)
                    if(ReadStringOr(old,L"name",L"")==name) {one=old;++count;}
                if(count==1) merge(one,unpaired);
            }
        }
    }
}

bool PrepareCommit(const DockConfig& cfg,const std::wstring& path,const JsonObject& root,DWORD& error,
                   config_file::Observation& watch) {
    const auto& revision=cfg.runtimeRevision;
    const auto& current=watch.bytes;
    JsonObject disk{nullptr};
    const auto result=watch.Capture(path,disk);
    if (RefuseRead(result)) {
        error=result==ReadResult::Unsupported?ERROR_REVISION_MISMATCH:ERROR_READ_FAULT;
        return false;
    }
    error=ERROR_REVISION_MISMATCH;
    if (result==ReadResult::Complete) {
        // Incoming UI copies may outlive an upgrade of the user profile.
        // Even with a matching disk revision, never roll a newer stamp back.
        for(auto key:{L"lastAppliedAppVersion",L"onboardingSeenVersion"}) {
            const auto stored=ReadStringOr(disk,key,L"");
            if(config_file::IsNewer(stored,kMacDockVersionStr) &&
               config_file::IsNewer(stored,ReadStringOr(root,key,L""))) return false;
        }
    }
    if (!revision) {
        // A detached defaults/export snapshot has no read provenance.
        // In particular, it must never downgrade a newer maintenance line.
        if(result!=ReadResult::Complete) return true;
        return !config_file::IsNewer(ReadStringOr(disk,L"lastAppliedAppVersion",L""),kMacDockVersionStr) &&
               !config_file::IsNewer(ReadStringOr(disk,L"onboardingSeenVersion",L""),kMacDockVersionStr);
    }
    if (revision->present!=(result!=ReadResult::Missing)) return false;
    if (const auto& recovery=revision->recovery) {
        if (revision->committed!=current || !recovery->StillCurrent()) return false;
        if (recovery->merged) PreserveProfileExtensions(recovery->merged,root,revision->aliases);
        return true;
    }
    const bool changed=revision->committed!=current;
    JsonObject prior{nullptr};
    if (changed && (result!=ReadResult::Complete ||
        config_file::Parse(revision->committed,prior)!=ReadResult::Complete ||
        !OnlyIslandChanged(prior,disk))) return false;
    if (result!=ReadResult::Complete) return true; // unchanged missing/corrupt primary, checked backup
    PreserveProfileExtensions(disk,root,revision->aliases);
    if (!cfg.runtimeIslandView) return true;
    // A queued host save must not roll back an edit which arrived over the
    // island's independent fallback. Merge only those explicitly shared keys.
    const auto& seen=*cfg.runtimeIslandView;
    // SyncIslandConfigFromDisk updates only this five-field view. An edit
    // against the now-visible value may reverse it without treating unrelated
    // fields or an unrelated host revision as acknowledged.
    const auto merge=[&](const wchar_t* key,bool edited,const JsonValue& observed) {
        if (!disk.HasKey(key)) return true;
        const auto diskValue=disk.Lookup(key), newValue=root.Lookup(key);
        if (diskValue.ValueType()!=newValue.ValueType()) return !changed;
        if (diskValue.ValueType()==winrt::Windows::Data::Json::JsonValueType::String &&
            diskValue.GetString()!=L"capsule" && diskValue.GetString()!=L"notch") return !changed;
        if (!edited) root.Insert(key,diskValue);
        else if (changed && (!prior.HasKey(key) || prior.Lookup(key).Stringify()!=diskValue.Stringify()) &&
                 observed.Stringify()!=diskValue.Stringify() &&
                 newValue.Stringify()!=diskValue.Stringify()) return false;
        return true;
    };
    return merge(L"dynamicIslandEnabled",seen.enabled!=cfg.dynamicIslandEnabled,
                 JsonValue::CreateBooleanValue(seen.enabled)) &&
           merge(L"islandStyle",seen.style!=cfg.islandStyle,
                 JsonValue::CreateStringValue(seen.style)) &&
           merge(L"islandAutoLineMode",seen.autoLine!=cfg.islandAutoLineMode,
                 JsonValue::CreateBooleanValue(seen.autoLine)) &&
           merge(L"islandAutoCollapse",seen.autoCollapse!=cfg.islandAutoCollapse,
                 JsonValue::CreateBooleanValue(seen.autoCollapse)) &&
           merge(L"islandWeChatAlert",seen.wechat!=cfg.islandWeChatAlert,
                 JsonValue::CreateBooleanValue(seen.wechat));
}

}  // namespace

std::wstring DockConfig::ShadowBackupPath() {
    return LocalConfigShadowBackupPath();
}

void DockConfig::ApplyMandatoryUpdateDefaults(DockConfig& cfg, bool migrateLegacyPrimaryMonitor) {
    // 仅在全新创建配置（首次安装或重置默认）时应用推荐开箱布局预设：
    // 1) 启用顶部 Finder 菜单栏并预留工作区（同步去重关闭底栏重复时钟与托盘）
    // 2) 程序坞预留工作区且全屏自动隐藏
    // 3) 已有老用户配置升级时绝不调用本函数，100% 保留个人布局与隐藏偏好！
    cfg.menuBarEnabled = true;
    cfg.menuBarAutoHide = false;
    cfg.menuBarReserveTop = true;
    cfg.dockReserveWorkArea = true;
    cfg.smartHide = false;
    cfg.alwaysAutoHide = false;
    cfg.hideOnMaximized = false;
    cfg.dockHideOnMaximized = false;
    cfg.hideOnFullscreen = true;
    cfg.showDockClock = false;
    cfg.showDockTray = false;
    if (migrateLegacyPrimaryMonitor && cfg.dockMonitorMode == L"primary") {
        cfg.dockMonitorMode = L"all";
    }
}

DockConfig DockConfig::Defaults() {
    return CreateDefaultConfig();
}

DockConfig DockConfig::ResetToDefault() {
    DockConfig cfg = CreateDefaultConfig();
    if (!cfg.Save()) {
        LOG(L"DockConfig::ResetToDefault: Save() failed while overwriting config and backups.");
    }
    return cfg;
}

DockConfig DockConfig::LoadOrCreateDefault() {
    const std::wstring path = ConfigPath();
    const std::wstring bakPath = path + L".bak";
    const std::wstring shadowPath = LocalConfigShadowBackupPath();

    JsonObject root{nullptr};
    bool loadedFromBackup = false;
    std::unique_ptr<config_runtime::Recovery> recovery;
    // 读取受阻不等于文件不存在。暂缓载入，避免默认值或较旧快照覆盖未读到的配置。
    auto blocked = [] {
        DockConfig cfg;
        cfg.runtimeConfigUnavailable = true;
        return cfg;
    };
    std::optional<config_lock::Lease> leaseOpt;
    leaseOpt.emplace();
    for (int retry = 0; !(*leaseOpt) && retry < 10 && leaseOpt->Error() == ERROR_SUCCESS; ++retry) {
        Sleep(25);
        leaseOpt.emplace();
    }
    if (!(*leaseOpt)) return blocked();
    auto& lease = *leaseOpt;
    std::string primaryBytes;
    const auto primaryStatus = config_file::Read(path,root,&primaryBytes);
    if (RefuseRead(primaryStatus)) return blocked();
    const bool primaryParsed = primaryStatus == ReadResult::Complete;
    if (primaryParsed && (!config_file::UsablePersonalFields(root) || !config_file::UniqueBoxIds(root))) return blocked();
    if (!primaryParsed || NeedsSnapshotRecovery(root)) {
        JsonObject recovered{nullptr};
        BoxLabelIndex boxLabels;
        const JsonObject original = root;
        // 其中一份备份可能长期被占用。优先读取更新的有效快照，时间相同仍以 .bak 为先。
        WIN32_FILE_ATTRIBUTE_DATA local{}, shadow{};
        const bool preferShadow = GetFileAttributesExW(shadowPath.c_str(), GetFileExInfoStandard, &shadow) &&
            (!GetFileAttributesExW(bakPath.c_str(), GetFileExInfoStandard, &local) ||
             CompareFileTime(&shadow.ftLastWriteTime, &local.ftLastWriteTime) > 0);
        recovery=std::make_unique<config_runtime::Recovery>();
        recovery->snapshots[0].path=preferShadow ? shadowPath : bakPath;
        recovery->snapshots[1].path=preferShadow ? bakPath : shadowPath;
        bool backupPresent=false;
        for (auto& source:recovery->snapshots) {
            JsonObject candidate{nullptr};
            const auto result=config_file::Read(source.path,candidate,&source.bytes);
            if(RefuseRead(result)) return blocked();
            source.present=result!=ReadResult::Missing;
            backupPresent=backupPresent || source.present;
            if (result!=ReadResult::Complete || config_file::MetadataOnly(candidate) ||
                !config_file::UsablePersonalFields(candidate)) continue;
            if (!config_file::UniqueBoxIds(candidate)) return blocked();
            boxLabels.Collect(candidate);
            if (!recovered) recovered=candidate;
            else if (NeedsSnapshotRecovery(recovered)) FillFromSnapshot(recovered,candidate);
        }
        // An unreadable pin list does not invalidate an independently valid
        // collection of boxes, notes or widgets in another snapshot.
        if (recovered && (HasUsablePins(recovered) || recovered.HasKey(L"desktopBoxes") ||
                          recovered.HasKey(L"quickNote") || recovered.HasKey(L"widgets"))) {
            if (primaryParsed) FillFromSnapshot(original,recovered);
            root=primaryParsed?original:recovered;
            if (root.HasKey(L"pinned") && !HasUsablePins(root)) root.Remove(L"pinned");
            loadedFromBackup=true;
            LOG(L"Recovered DockConfig from backup snapshot.");
            recovery->merged=root;
        } else if (primaryParsed) {
            if (config_file::MetadataOnly(original)) return blocked();
            root = original;
            if (root.HasKey(L"pinned") && !HasUsablePins(root)) root.Remove(L"pinned");
        } else {
            // A damaged profile with no usable backup is not a clean install.
            if (primaryStatus!=ReadResult::Missing || backupPresent) return blocked();
            DockConfig cfg = CreateDefaultConfig();
            cfg.onboardingSeenVersion.clear();
            cfg.runtimeStartupOnboardingMode = 1;  // 全新下载安装：触发一次新用户交互引导
            RememberLoad(cfg,false,{});
            cfg.runtimeRevision->recovery=std::move(recovery);
            lease.Release();
            if(!cfg.Save()) return blocked();
            return cfg;
        }
        if (!boxLabels.Complete(root)) return blocked();
    }

    lease.Release();
    DockConfig cfg;
    config_runtime::LoadAliases aliases;
    const int fileVer = static_cast<int>(ReadFloatOr(root, L"configVersion", 9.0f, 1.0f, 100.0f));
    cfg.configVersion = 12;

    cfg.iconSize = ReadFloatOr(root, L"iconSize", cfg.iconSize, 28.0f, 96.0f);
    cfg.magnification = ReadFloatOr(root, L"magnification", cfg.magnification, 1.0f, 2.5f);
    cfg.sigmaIcons = ReadFloatOr(root, L"sigmaIcons", cfg.sigmaIcons, 0.8f, 3.0f);
    cfg.iconSpacing = ReadFloatOr(root, L"iconSpacing", cfg.iconSpacing, 2.0f, 24.0f);
    cfg.paddingX = ReadFloatOr(root, L"paddingX", cfg.paddingX, 4.0f, 32.0f);
    cfg.paddingY = ReadFloatOr(root, L"paddingY", cfg.paddingY, 4.0f, 24.0f);
    cfg.bottomMargin = ReadFloatOr(root, L"bottomMargin", cfg.bottomMargin, 0.0f, 64.0f);
    cfg.cornerRadius = ReadFloatOr(root, L"cornerRadius", cfg.cornerRadius, 4.0f, 36.0f);
    cfg.blurRadius = ReadFloatOr(root, L"blurRadius", cfg.blurRadius, 6.0f, 48.0f);
    cfg.glassOpacity = ReadFloatOr(root, L"glassOpacity", cfg.glassOpacity, 0.00f, 0.92f);
    cfg.springResponse = ReadFloatOr(root, L"springResponse", cfg.springResponse, 0.06f, 0.60f);
    cfg.springDamping = ReadFloatOr(root, L"springDamping", cfg.springDamping, 0.40f, 1.30f);
    cfg.separatorWidth = ReadFloatOr(root, L"separatorWidth", cfg.separatorWidth, 8.0f, 28.0f);
    cfg.tooltipDelayMs = ReadFloatOr(root, L"tooltipDelayMs", cfg.tooltipDelayMs, 0.0f, 800.0f);
    cfg.hideRevealDelayMs = ReadFloatOr(root, L"hideRevealDelayMs", cfg.hideRevealDelayMs, 0.0f, 1000.0f);

    cfg.dockGlassEnabled = ReadBoolOr(root, L"dockGlassEnabled", true);
    cfg.dockTheme = ReadStringOr(root, L"dockTheme", cfg.dockTheme);
    if (cfg.dockTheme != L"sequoia_glass" && cfg.dockTheme != L"lume_liquid" &&
        cfg.dockTheme != L"obsidian_noir" && cfg.dockTheme != L"pearl_frost" &&
        cfg.dockTheme != L"aurora_neon" && cfg.dockTheme != L"minimal_float") {
        cfg.dockTheme = L"lume_liquid";
    }
    cfg.dockTintStyle = ReadStringOr(root, L"dockTintStyle", L"ice_crystal");
    if (cfg.dockTintStyle != L"ice_crystal" && cfg.dockTintStyle != L"auto" &&
        cfg.dockTintStyle != L"frost_white" && cfg.dockTintStyle != L"ocean_cyan" &&
        cfg.dockTintStyle != L"rose_quartz" && cfg.dockTintStyle != L"obsidian_dark") {
        cfg.dockTintStyle = L"ice_crystal";
    }
    cfg.indicatorStyle = ReadStringOr(root, L"indicatorStyle", cfg.indicatorStyle);
    if (cfg.indicatorStyle != L"dot" && cfg.indicatorStyle != L"pill" && cfg.indicatorStyle != L"none") {
        cfg.indicatorStyle = L"dot";
    }
    cfg.useMacSystemIcons = ReadBoolOr(root, L"useMacSystemIcons", cfg.useMacSystemIcons);

    cfg.dockPosition = ReadStringOr(root, L"dockPosition", cfg.dockPosition);
    if (cfg.dockPosition != L"bottom" && cfg.dockPosition != L"top" &&
        cfg.dockPosition != L"left" && cfg.dockPosition != L"right") {
        cfg.dockPosition = L"bottom";
    }
    cfg.followMouseMonitor = ReadBoolOr(root, L"followMouseMonitor", cfg.followMouseMonitor);
    if (root.HasKey(L"dockMonitorMode")) {
        cfg.dockMonitorMode = multi_monitor_logic::NormalizeDockMonitorMode(
            ReadStringOr(root, L"dockMonitorMode", L"all"), false);
    } else {
        cfg.dockMonitorMode =
            multi_monitor_logic::NormalizeDockMonitorMode(L"", cfg.followMouseMonitor);
    }
    cfg.dockPerMonitorApps = ReadBoolOr(root, L"dockPerMonitorApps", false);
    cfg.followMouseMonitor = false;
    cfg.taskbarMode = ReadStringOr(root, L"taskbarMode", cfg.taskbarMode);
    if (cfg.taskbarMode != L"keep" && cfg.taskbarMode != L"hide" && cfg.taskbarMode != L"appbar") {
        cfg.taskbarMode = L"hide";
    }
    cfg.dockReserveWorkArea = ReadBoolOr(root, L"dockReserveWorkArea", true);

    cfg.showLaunchpadIcon = ReadBoolOr(root, L"showLaunchpadIcon", cfg.showLaunchpadIcon);
    cfg.showDockMusic = ReadBoolOr(root, L"showDockMusic", cfg.showDockMusic);
    cfg.preferredMusicApp = ReadStringOr(root, L"preferredMusicApp", L"");
    cfg.preferredMusicAppName = ReadStringOr(root, L"preferredMusicAppName", L"");

    cfg.musicSkin = ReadStringOr(root, L"musicSkin", L"frosted_glass");
    if (cfg.musicSkin != L"frosted_glass" && cfg.musicSkin != L"obsidian" &&
        cfg.musicSkin != L"album_tint" && cfg.musicSkin != L"aurora" &&
        cfg.musicSkin != L"minimal_icon") {
        cfg.musicSkin = L"frosted_glass";
    }
    cfg.musicAccent = ReadStringOr(root, L"musicAccent", L"cyan");
    if (cfg.musicAccent != L"cyan" && cfg.musicAccent != L"emerald" && cfg.musicAccent != L"pink" &&
        cfg.musicAccent != L"gold" && cfg.musicAccent != L"white") {
        cfg.musicAccent = L"cyan";
    }
    cfg.musicSizeMode = ReadStringOr(root, L"musicSizeMode", L"standard");
    if (cfg.musicSizeMode != L"compact" && cfg.musicSizeMode != L"standard" && cfg.musicSizeMode != L"wide") {
        cfg.musicSizeMode = L"standard";
    }
    cfg.musicShowLyrics = ReadBoolOr(root, L"musicShowLyrics", true);
    cfg.musicShowEqualizer = ReadBoolOr(root, L"musicShowEqualizer", true);

    cfg.showDockIPhoneMirror = ReadBoolOr(root, L"showDockIPhoneMirror", cfg.showDockIPhoneMirror);
    cfg.showDockTray = ReadBoolOr(root, L"showDockTray", cfg.showDockTray);
    cfg.showDockPower = ReadBoolOr(root, L"showDockPower", cfg.showDockPower);
    cfg.showDockClock = ReadBoolOr(root, L"showDockClock", cfg.showDockClock);
    cfg.showRecycleBin = ReadBoolOr(root, L"showRecycleBin", cfg.showRecycleBin);
    cfg.showDownloadsStack = ReadBoolOr(root, L"showDownloadsStack", cfg.showDownloadsStack);
    cfg.downloadsStackPath = ReadStringOr(root, L"downloadsStackPath", L"");
    cfg.downloadsStackName = ReadStringOr(root, L"downloadsStackName", L"");
    if (root.HasKey(L"rightModules")) {
        const auto val = root.Lookup(L"rightModules");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            std::vector<std::wstring> parsed;
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring id(elem.GetString());
                if ((id == L"music" || id == L"iphone" || id == L"downloads" || id == L"tray" ||
                     id == L"power" || id == L"clock" || id == L"trash") &&
                    std::find(parsed.begin(), parsed.end(), id) == parsed.end()) {
                    parsed.push_back(id);
                }
            }
            for (const wchar_t* defId : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
                if (std::find(parsed.begin(), parsed.end(), defId) == parsed.end()) {
                    parsed.push_back(defId);
                }
            }
            if (!parsed.empty()) cfg.rightModules = std::move(parsed);
        }
    }
    if (root.HasKey(L"moduleCustomIcons")) {
        const auto val = root.Lookup(L"moduleCustomIcons");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Object) {
            const JsonObject obj = val.GetObject();
            for (const wchar_t* id : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
                const std::wstring pathStr = ReadStringOr(obj, id, L"");
                if (!pathStr.empty()) cfg.moduleCustomIcons[id] = pathStr;
            }
        }
    }
    cfg.showRunningUnpinned =
        (fileVer < 9) ? true : ReadBoolOr(root, L"showRunningUnpinned", true);
    cfg.enableIconReflections = ReadBoolOr(root, L"enableIconReflections", cfg.enableIconReflections);
    cfg.enableBounce = ReadBoolOr(root, L"enableBounce", cfg.enableBounce);
    // v10 起默认恢复来消息轻巧跳动提醒（配合右上角持久数字角标），同时允许用户在偏好设置随时开关
    cfg.attentionBounce = (fileVer < 10) ? true : ReadBoolOr(root, L"attentionBounce", true);
    cfg.enableTooltip = ReadBoolOr(root, L"enableTooltip", cfg.enableTooltip);
    cfg.enableWindowPreview = ReadBoolOr(root, L"enableWindowPreview", cfg.enableWindowPreview);
    cfg.enableMinimizeAnim = ReadBoolOr(root, L"enableMinimizeAnim", cfg.enableMinimizeAnim);
    cfg.enableRestoreAnim = ReadBoolOr(root, L"enableRestoreAnim", cfg.enableRestoreAnim);
    // v11 起默认开启「将窗口最小化到应用程序图标」，彻底消除最小化后程序坞重复图标
    cfg.minimizeToAppIcon = (fileVer < 11) ? true : ReadBoolOr(root, L"minimizeToAppIcon", true);
    cfg.genieDurationSec = ReadFloatOr(root, L"genieDurationSec", cfg.genieDurationSec, 0.20f, 1.20f);
    cfg.smartHide = ReadBoolOr(root, L"smartHide", cfg.smartHide);
    cfg.alwaysAutoHide = ReadBoolOr(root, L"alwaysAutoHide", false);
    cfg.hideOnMaximized = ReadBoolOr(root, L"hideOnMaximized", false);
    cfg.dockHideOnMaximized = ReadBoolOr(root, L"dockHideOnMaximized", false);
    if (cfg.dockHideOnMaximized && cfg.hideOnMaximized) {
        cfg.hideOnMaximized = false;
    }
    if (fileVer < 5 && cfg.dockReserveWorkArea) {
        cfg.smartHide = false;
    }
    cfg.hideOnFullscreen = ReadBoolOr(root, L"hideOnFullscreen", cfg.hideOnFullscreen);

    // ---- 独立子进程版灵动岛与 7 大 AI / 多邮箱 / 微信后台提醒 ----
    cfg.dynamicIslandEnabled = ReadBoolOr(root, L"dynamicIslandEnabled", cfg.dynamicIslandEnabled);
    cfg.islandStyle = ReadStringOr(root, L"islandStyle", cfg.islandStyle);
    if (cfg.islandStyle != L"capsule" && cfg.islandStyle != L"notch") {
        cfg.islandStyle = L"capsule";
    }
    cfg.islandNotifications = ReadBoolOr(root, L"islandNotifications", cfg.islandNotifications);
    cfg.islandAutoCollapse = ReadBoolOr(root, L"islandAutoCollapse", cfg.islandAutoCollapse);
    cfg.islandAutoLineMode = ReadBoolOr(root, L"islandAutoLineMode", cfg.islandAutoLineMode);
    cfg.islandIdleCollapseSec = ReadFloatOr(root, L"islandIdleCollapseSec", 5.0f, 2.0f, 30.0f);
    cfg.islandWeChatAlert = ReadBoolOr(root, L"islandWeChatAlert", cfg.islandWeChatAlert);
    cfg.aiLowQuotaWarnPct = ReadFloatOr(root, L"aiLowQuotaWarnPct", 15.0f, 3.0f, 50.0f);

    if (root.HasKey(L"aiProviders")) {
        const auto val = root.Lookup(L"aiProviders");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject o = elem.GetObject();
                AiQuotaProviderConfig p;
                p.id = ReadStringOr(o, L"id", L"custom");
                p.name = ReadStringOr(o, L"name", p.id);
                if (p.id == L"doubao" && p.name == L"豆包 Doubao") p.name = L"豆包";
                if (p.id == L"chatgpt" && p.name == L"ChatGPT / OpenAI") p.name = L"ChatGPT";
                if (p.id == L"deepseek" && p.name == L"DeepSeek 深度求索") p.name = L"DeepSeek";
                p.endpoint = ReadStringOr(o, L"endpoint", L"");
                {
                    const std::wstring rawKey = ReadStringOr(o, L"apiKey", L"");
                    bool decryptFailed = false;
                    p.apiKey = UnprotectSecret(rawKey, &decryptFailed);
                    if (decryptFailed) p.apiKeyRawDpapi = rawKey;
                }
                p.totalQuota = ReadDoubleOr(o, L"totalQuota", 100.0, 0.0, 10000000.0);
                p.usedQuota = ReadDoubleOr(o, L"usedQuota", 0.0, 0.0, 10000000.0);
                p.unit = ReadStringOr(o, L"unit", L"$");
                p.enabled = ReadBoolOr(o, L"enabled", false);
                cfg.aiProviders.push_back(std::move(p));
            }
        }
    }
    if (cfg.aiProviders.empty()) {
        cfg.aiProviders = DefaultAiProviders();
    } else {
        for (const auto& defP : DefaultAiProviders()) {
            bool found = false;
            for (const auto& cur : cfg.aiProviders) {
                if (cur.id == defP.id) {
                    found = true;
                    break;
                }
            }
            if (!found) cfg.aiProviders.push_back(defP);
        }
    }

    cfg.emailEnabled = ReadBoolOr(root, L"emailEnabled", false);
    cfg.emailAddress = ReadStringOr(root, L"emailAddress", L"");
    cfg.emailImapHost = ReadStringOr(root, L"emailImapHost", L"");
    cfg.emailImapPort = static_cast<int>(ReadFloatOr(root, L"emailImapPort", 993.0f, 1.0f, 65535.0f));
    {
        const std::wstring rawLegacyAuth = ReadStringOr(root, L"emailAuthCode", L"");
        bool decryptFailed = false;
        cfg.emailAuthCode = UnprotectSecret(rawLegacyAuth, &decryptFailed);
        if (decryptFailed) cfg.emailAuthCodeRawDpapi = rawLegacyAuth;
    }

    if (root.HasKey(L"emailAccounts")) {
        size_t row=0;
        const auto val = root.Lookup(L"emailAccounts");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                const auto index=row++;
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject o = elem.GetObject();
                EmailAccountConfig acc;
                acc.id = ReadStringOr(o, L"id", L"");
                acc.address = ReadStringOr(o, L"address", L"");
                acc.imapHost = ReadStringOr(o, L"imapHost", L"");
                acc.imapPort = static_cast<int>(ReadFloatOr(o, L"imapPort", 993.0f, 1.0f, 65535.0f));
                {
                    const std::wstring rawAuth = ReadStringOr(o, L"authCode", L"");
                    bool decryptFailed = false;
                    acc.authCode = UnprotectSecret(rawAuth, &decryptFailed);
                    if (decryptFailed) acc.authCodeRawDpapi = rawAuth;
                }
                acc.enabled = ReadBoolOr(o, L"enabled", true);
                acc.confirmed = ReadBoolOr(o, L"confirmed", true);
                if (!acc.address.empty()) {
                    if (acc.id.empty()) {
                        acc.id = L"mail_" + std::to_wstring(cfg.emailAccounts.size() + 1);
                        aliases.assignedIds.emplace(index,acc.id);
                    }
                    cfg.emailAccounts.push_back(std::move(acc));
                }
            }
        }
    }
    // 无缝迁移旧版单邮箱配置到多邮箱列表
    if (cfg.emailAccounts.empty() && !cfg.emailAddress.empty() &&
        (!cfg.emailAuthCode.empty() || !cfg.emailAuthCodeRawDpapi.empty())) {
        EmailAccountConfig migrated;
        migrated.id = L"mail_1";
        migrated.address = cfg.emailAddress;
        migrated.imapHost = cfg.emailImapHost;
        migrated.imapPort = cfg.emailImapPort;
        migrated.authCode = cfg.emailAuthCode;
        migrated.authCodeRawDpapi = cfg.emailAuthCodeRawDpapi;
        migrated.enabled = true;
        migrated.confirmed = true;
        cfg.emailAccounts.push_back(std::move(migrated));
    }
    // 无有效已绑定邮箱账号时，自动归零 emailEnabled，防止空账号残留标记
    if (cfg.emailEnabled && cfg.emailAccounts.empty() &&
        (cfg.emailAddress.empty() || (cfg.emailAuthCode.empty() && cfg.emailAuthCodeRawDpapi.empty()))) {
        cfg.emailEnabled = false;
    }

    // ---- 台前调度（静默忽略已下线的旧版 macWindowTrafficLights 字段）----
    cfg.stageManagerEnabled = ReadBoolOr(root, L"stageManagerEnabled", cfg.stageManagerEnabled);
    cfg.stageManagerAutoHide = ReadBoolOr(root, L"stageManagerAutoHide", cfg.stageManagerAutoHide);
    cfg.stageManagerMaxGroups =
        static_cast<int>(ReadFloatOr(root, L"stageManagerMaxGroups", 5.0f, 3.0f, 7.0f));
    cfg.replaceAltTabWithStage =
        (fileVer < 11) ? false : ReadBoolOr(root, L"replaceAltTabWithStage", cfg.replaceAltTabWithStage);
    cfg.stageSwitcherHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"stageSwitcherHotkey", cfg.stageSwitcherHotkey), L"alt+tab");

    // ---- Finder 菜单栏（支持全透明 / 自动跟色 / 自动隐藏 / 尺寸缩放 / 上左右贴边）与通知 ----
    cfg.menuBarEnabled = ReadBoolOr(root, L"menuBarEnabled", cfg.menuBarEnabled);
    cfg.menuBarAutoHide = ReadBoolOr(root, L"menuBarAutoHide", false);
    cfg.menuBarReserveTop = ReadBoolOr(root, L"menuBarReserveTop", true);
    cfg.menuBarStyle = ReadStringOr(root, L"menuBarStyle", L"adaptive");
    if (cfg.menuBarStyle != L"adaptive" && cfg.menuBarStyle != L"transparent" &&
        cfg.menuBarStyle != L"glass") {
        cfg.menuBarStyle = L"adaptive";
    }
    cfg.menuBarOpacity = ReadFloatOr(root, L"menuBarOpacity", 0.16f, 0.00f, 0.85f);
    cfg.menuBarBlurRadius = ReadFloatOr(root, L"menuBarBlurRadius", 24.0f, 0.0f, 48.0f);
    cfg.menuBarTextColorMode = ReadStringOr(root, L"menuBarTextColorMode", L"auto");
    if (cfg.menuBarTextColorMode != L"auto" && cfg.menuBarTextColorMode != L"dark" &&
        cfg.menuBarTextColorMode != L"light" && cfg.menuBarTextColorMode != L"custom") {
        cfg.menuBarTextColorMode = L"auto";
    }
    cfg.menuBarCustomTextColor = ReadStringOr(root, L"menuBarCustomTextColor", L"#1D1D1F");
    if (cfg.menuBarCustomTextColor.size() != 7 || cfg.menuBarCustomTextColor[0] != L'#') {
        cfg.menuBarCustomTextColor = L"#1D1D1F";
    }
    // v12 一次性迁移：将菜单栏与通知中的 Finder 栏与胶囊描边对比度默认调至 0%（新下载与老用户升级均默认 0%，迁移后用户可自由调节）
    cfg.menuBarBorderOpacity =
        (fileVer < 12) ? 0.0f : ReadFloatOr(root, L"menuBarBorderOpacity", 0.0f, 0.0f, 1.0f);
    cfg.menuBarScale = ReadFloatOr(root, L"menuBarScale", 1.0f, 0.80f, 1.45f);
    cfg.menuBarPosition = ReadStringOr(root, L"menuBarPosition", L"top");
    if (cfg.menuBarPosition != L"top" && cfg.menuBarPosition != L"left" && cfg.menuBarPosition != L"right") {
        cfg.menuBarPosition = L"top";
    }
    cfg.menuBarTrayCollapsed = ReadBoolOr(root, L"menuBarTrayCollapsed", cfg.menuBarTrayCollapsed);
    if (root.HasKey(L"pinnedTrayApps")) {
        const auto val = root.Lookup(L"pinnedTrayApps");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() && std::find(cfg.pinnedTrayApps.begin(), cfg.pinnedTrayApps.end(), s) ==
                                      cfg.pinnedTrayApps.end()) {
                    cfg.pinnedTrayApps.push_back(s);
                }
            }
        }
    }
    cfg.pinnedTrayApps.reserve(16);
    if (root.HasKey(L"menuBarHiddenItems")) {
        const auto val = root.Lookup(L"menuBarHiddenItems");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() && std::find(cfg.menuBarHiddenItems.begin(), cfg.menuBarHiddenItems.end(), s) ==
                                      cfg.menuBarHiddenItems.end()) {
                    cfg.menuBarHiddenItems.push_back(s);
                }
            }
        }
    }
    cfg.menuBarClockDateStyle = menu_clock::NormalizeDateStyle(
        ReadStringOr(root, L"menuBarClockDateStyle", L"month_day_cn"));
    cfg.menuBarClockWeekdayStyle = menu_clock::NormalizeWeekdayStyle(
        ReadStringOr(root, L"menuBarClockWeekdayStyle", L"zhou"));
    cfg.menuBarClockUse24Hour = ReadBoolOr(root, L"menuBarClockUse24Hour", true);
    cfg.menuBarClockAmPmStyle = menu_clock::NormalizeAmPmStyle(
        ReadStringOr(root, L"menuBarClockAmPmStyle", L"cn"));
    cfg.menuBarClockShowSeconds = ReadBoolOr(root, L"menuBarClockShowSeconds", false);
    cfg.menuBarClockCustomFormat = menu_clock::SanitizeCustomClockFormat(
        ReadStringOr(root, L"menuBarClockCustomFormat", L""));
    cfg.showNotificationBanners = ReadBoolOr(root, L"showNotificationBanners", cfg.showNotificationBanners);
    cfg.suppressNativeToast = ReadBoolOr(root, L"suppressNativeToast", cfg.suppressNativeToast);
    cfg.relocateThirdPartyPopups = ReadBoolOr(root, L"relocateThirdPartyPopups", true);
    cfg.notificationDndEnabled = ReadBoolOr(root, L"notificationDndEnabled", false);
    cfg.notificationQuietHoursEnabled = ReadBoolOr(root, L"notificationQuietHoursEnabled", false);
    cfg.notificationQuietStartMin =
        std::clamp(ReadIntOr(root, L"notificationQuietStartMin", 22 * 60), 0, 1439);
    cfg.notificationQuietEndMin =
        std::clamp(ReadIntOr(root, L"notificationQuietEndMin", 8 * 60), 0, 1439);
    if (root.HasKey(L"notificationMutedApps")) {
        const auto val = root.Lookup(L"notificationMutedApps");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                std::wstring s = Str::Trim(std::wstring(elem.GetString()));
                if (s.empty()) continue;
                const std::wstring low = Str::ToLower(s);
                bool dup = false;
                for (const auto& ex : cfg.notificationMutedApps) {
                    if (Str::ToLower(ex) == low) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) cfg.notificationMutedApps.push_back(std::move(s));
            }
        }
    }
    cfg.gameModeAutoDetect = ReadBoolOr(root, L"gameModeAutoDetect", true);
    if (root.HasKey(L"gameModeApps")) {
        const auto val = root.Lookup(L"gameModeApps");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                std::wstring s = Str::Trim(std::wstring(elem.GetString()));
                if (s.empty()) continue;
                const std::wstring low = Str::ToLower(s);
                bool dup = false;
                for (const auto& ex : cfg.gameModeApps) {
                    if (Str::ToLower(ex) == low) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) cfg.gameModeApps.push_back(std::move(s));
            }
        }
    }

    // ---- 壁纸引擎 ----
    cfg.wallpaperMode = ReadStringOr(root, L"wallpaperMode", L"off");
    if (cfg.wallpaperMode != L"off" && cfg.wallpaperMode != L"fixed" && cfg.wallpaperMode != L"rotate") {
        cfg.wallpaperMode = L"off";
    }
    cfg.wallpaperIndex = static_cast<int>(ReadFloatOr(root, L"wallpaperIndex", 0.0f, 0.0f, 999.0f));
    cfg.fixedWallpaperPath = ReadStringOr(root, L"fixedWallpaperPath", L"");
    cfg.wallpaperRotateMinutes =
        static_cast<int>(ReadFloatOr(root, L"wallpaperRotateMinutes", 30.0f, 1.0f, 10080.0f));
    cfg.customWallpaperDir = ReadStringOr(root, L"customWallpaperDir", L"");
    cfg.wallpaperRotateSelectionCustom = ReadBoolOr(root, L"wallpaperRotateSelectionCustom", false);
    if (root.HasKey(L"wallpaperRotateSelectedIds")) {
        const auto val = root.Lookup(L"wallpaperRotateSelectedIds");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() &&
                    std::find(cfg.wallpaperRotateSelectedIds.begin(), cfg.wallpaperRotateSelectedIds.end(), s) ==
                        cfg.wallpaperRotateSelectedIds.end()) {
                    cfg.wallpaperRotateSelectedIds.push_back(s);
                }
            }
        }
    }

    // ---- 三生态手机镜像（iPhone + 安卓 + 鸿蒙 HarmonyOS 手机镜像）----
    cfg.phoneMirrorTab = ReadStringOr(root, L"phoneMirrorTab", L"iphone");
    if (cfg.phoneMirrorTab != L"iphone" && cfg.phoneMirrorTab != L"android" &&
        cfg.phoneMirrorTab != L"harmony") {
        cfg.phoneMirrorTab = L"iphone";
    }
    cfg.iphoneMirrorName = ReadStringOr(root, L"iphoneMirrorName", L"MacDock AirPlay");
    if (cfg.iphoneMirrorName.empty()) cfg.iphoneMirrorName = L"MacDock AirPlay";
    cfg.iphoneMirrorMode = ReadStringOr(root, L"iphoneMirrorMode", L"quality");
    if (cfg.iphoneMirrorMode != L"quality" && cfg.iphoneMirrorMode != L"balanced" &&
        cfg.iphoneMirrorMode != L"performance") {
        cfg.iphoneMirrorMode = L"quality";
    }
    cfg.iphoneMirrorAutoCrop = ReadBoolOr(root, L"iphoneMirrorAutoCrop", false);
    cfg.iphoneMirrorAutoFold = ReadBoolOr(root, L"iphoneMirrorAutoFold", true);
    cfg.androidMirrorMode = ReadStringOr(root, L"androidMirrorMode", L"quality");
    if (cfg.androidMirrorMode != L"quality" && cfg.androidMirrorMode != L"balanced" &&
        cfg.androidMirrorMode != L"performance") {
        cfg.androidMirrorMode = L"quality";
    }
    cfg.androidKeyboardMode = ReadStringOr(root, L"androidKeyboardMode", L"uhid");
    if (cfg.androidKeyboardMode != L"uhid" && cfg.androidKeyboardMode != L"sdk") {
        cfg.androidKeyboardMode = L"uhid";
    }
    cfg.androidWirelessAddr = ReadStringOr(root, L"androidWirelessAddr", L"");
    cfg.androidTurnScreenOff = ReadBoolOr(root, L"androidTurnScreenOff", false);
    cfg.androidStayOnTop = ReadBoolOr(root, L"androidStayOnTop", false);

    cfg.harmonyMirrorMode = ReadStringOr(root, L"harmonyMirrorMode", L"quality");
    if (cfg.harmonyMirrorMode != L"quality" && cfg.harmonyMirrorMode != L"balanced" &&
        cfg.harmonyMirrorMode != L"performance") {
        cfg.harmonyMirrorMode = L"quality";
    }
    cfg.harmonyWirelessAddr = ReadStringOr(root, L"harmonyWirelessAddr", L"");
    cfg.harmonyTurnScreenOff = ReadBoolOr(root, L"harmonyTurnScreenOff", false);
    cfg.harmonyStayOnTop = ReadBoolOr(root, L"harmonyStayOnTop", false);
    cfg.hideDesktopIcons = ReadBoolOr(root, L"hideDesktopIcons", false);

    // ---- 小组件（含透明显示、AI 用量小组件）与桌面文件夹收纳框 ----
    cfg.desktopWidgetsEnabled = ReadBoolOr(root, L"desktopWidgetsEnabled", cfg.desktopWidgetsEnabled);
    cfg.widgetTransparent = ReadBoolOr(root, L"widgetTransparent", false);
    cfg.widgetOpacity = ReadFloatOr(root, L"widgetOpacity", 0.36f, 0.00f, 0.85f);
    cfg.desktopBoxesEnabled = ReadBoolOr(root, L"desktopBoxesEnabled", false);
    cfg.weatherCity = ReadStringOr(root, L"weatherCity", L"");
    cfg.quickNote = ReadStringOr(root, L"quickNote", CreateDefaultConfig().quickNote);
    cfg.docWidgetFolderPath = ReadStringOr(root, L"docWidgetFolderPath", L"");

    if (root.HasKey(L"desktopBoxes")) {
        const auto val = root.Lookup(L"desktopBoxes");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject b = elem.GetObject();
                DesktopBoxConfig bc;
                bc.id = ReadStringOr(b, L"id", L"");
                bc.title = ReadStringOr(b, L"title", L"工作收纳框");
                if (auto pending = ReadStringOr(b, L"macDockStorageRenameV1", L""); pending.starts_with(L"R1:"))
                    bc.pendingStorageRename = std::move(pending);
                bc.accent = ReadStringOr(b, L"accent", L"auto");
                bc.monitorId = ReadStringOr(b, L"monitorId", L"");
                bc.x = ReadFloatOr(b, L"x", 76.0f, -32768.0f, 32768.0f);
                bc.y = ReadFloatOr(b, L"y", 68.0f, -32768.0f, 32768.0f);
                bc.width = ReadFloatOr(b, L"width", 280.0f, 180.0f, 1200.0f);
                bc.height = ReadFloatOr(b, L"height", 236.0f, 116.0f, 960.0f);
                bc.collapsed = ReadBoolOr(b, L"collapsed", false);
                bc.enabled = ReadBoolOr(b, L"enabled", true);
                bc.sortMode = std::clamp(
                    static_cast<int>(ReadFloatOr(b, L"sortMode", 0.0f, 0.0f, 3.0f)), 0, 3);
                if (!bc.id.empty() && !bc.title.empty()) cfg.desktopBoxes.push_back(std::move(bc));
            }
        }
    }

    if (root.HasKey(L"widgets")) {
        const auto val = root.Lookup(L"widgets");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject w = elem.GetObject();
                WidgetConfig wc;
                wc.id = ReadStringOr(w, L"id", L"");
                wc.type = ReadStringOr(w, L"type", L"clock");
                wc.size = ReadStringOr(w, L"size", L"medium");
                if (wc.size != L"small" && wc.size != L"medium" && wc.size != L"large") {
                    wc.size = L"medium";
                }
                wc.monitorId = ReadStringOr(w, L"monitorId", L"");
                wc.x = ReadFloatOr(w, L"x", 40.0f, -32768.0f, 32768.0f);
                wc.y = ReadFloatOr(w, L"y", 56.0f, -32768.0f, 32768.0f);
                wc.enabled = ReadBoolOr(w, L"enabled", true);
                wc.transparent = ReadBoolOr(w, L"transparent", false);
                wc.stackId = ReadStringOr(w, L"stackId", L"");
                wc.stackOrder = static_cast<int>(ReadFloatOr(w, L"stackOrder", 0.0f, 0.0f, 99.0f));
                if (!wc.id.empty()) cfg.widgets.push_back(std::move(wc));
            }
        }
    }
    if (cfg.widgets.empty()) {
        cfg.widgets = DefaultWidgets();
    } else {
        for (const auto& defW : DefaultWidgets()) {
            bool hasType = false;
            for (const auto& cur : cfg.widgets) {
                if (cur.type == defW.type) {
                    hasType = true;
                    break;
                }
            }
            if (!hasType) {
                WidgetConfig extra = defW;
                extra.enabled = false;
                cfg.widgets.push_back(std::move(extra));
            }
        }
    }

    // ---- 启动台（iOS 26 透明液态玻璃框 / 双栏 / 分类 / 自定义移除图标）、苹果字体引擎、快捷键与官网版本推送 ----
    cfg.launchpadWindowed = ReadBoolOr(root, L"launchpadWindowed", true);
    cfg.launchpadDualPane = ReadBoolOr(root, L"launchpadDualPane", false);
    cfg.launchpadHideAppNames = ReadBoolOr(root, L"launchpadHideAppNames", false);
    cfg.launchpadGlassStyle = ReadStringOr(root, L"launchpadGlassStyle", L"ios26_clear");
    if (cfg.launchpadGlassStyle != L"ios26_clear" && cfg.launchpadGlassStyle != L"zero_pure" &&
        cfg.launchpadGlassStyle != L"aurora_prism" && cfg.launchpadGlassStyle != L"frosted_silk" &&
        cfg.launchpadGlassStyle != L"sync_dock") {
        cfg.launchpadGlassStyle = L"ios26_clear";
    }
    cfg.launchpadGlassOpacity = ReadFloatOr(root, L"launchpadGlassOpacity", 0.22f, 0.00f, 0.92f);
    cfg.launchpadBlurRadius = ReadFloatOr(root, L"launchpadBlurRadius", 15.0f, 0.0f, 44.0f);
    cfg.launchpadWidthDip = ReadFloatOr(root, L"launchpadWidthDip", 1080.0f, 760.0f, 1680.0f);
    cfg.launchpadHeightDip = ReadFloatOr(root, L"launchpadHeightDip", 684.0f, 480.0f, 1080.0f);
    if (root.HasKey(L"launchpadCustomApps")) {
        const auto val = root.Lookup(L"launchpadCustomApps");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject item = elem.GetObject();
                const std::wstring target = ReadStringOr(item, L"target", L"");
                if (Str::Trim(target).empty()) continue;
                DockItemConfig entry;
                entry.name = ReadStringOr(item, L"name", target);
                entry.target = target;
                entry.args = ReadStringOr(item, L"args", L"");
                entry.customIcon = ReadStringOr(item, L"customIcon", L"");
                cfg.launchpadCustomApps.push_back(std::move(entry));
            }
        }
    }
    if (root.HasKey(L"launchpadHiddenApps")) {
        const auto val = root.Lookup(L"launchpadHiddenApps");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty()) cfg.launchpadHiddenApps.push_back(s);
            }
        }
    }
    if (root.HasKey(L"launchpadAppCategories")) {
        const auto val = root.Lookup(L"launchpadAppCategories");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Object) {
            for (const auto& kv : val.GetObject()) {
                if (kv.Value().ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                    cfg.launchpadAppCategories[std::wstring(kv.Key())] =
                        std::wstring(kv.Value().GetString());
                }
            }
        }
    }
    if (root.HasKey(L"launchpadUseCounts")) {
        const auto val = root.Lookup(L"launchpadUseCounts");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Object) {
            for (const auto& kv : val.GetObject()) {
                if (kv.Value().ValueType() == winrt::Windows::Data::Json::JsonValueType::Number) {
                    const double n=kv.Value().GetNumber();
                    cfg.launchpadUseCounts[std::wstring(kv.Key())] =
                        std::isfinite(n) && n>0 && n<=INT_MAX ? static_cast<int>(n) : 0;
                }
            }
        }
    }
    cfg.useAppleFont = ReadBoolOr(root, L"useAppleFont", true);
    cfg.syncSystemAppleFont = ReadBoolOr(root, L"syncSystemAppleFont", false);
    // v11 一次性无侵入迁移：默认关闭全部全局快捷键与底层键鼠钩子，彻底释放被占用的系统热键；
    // 迁移保存至 configVersion=11 后，若用户在设置页主动重新开启或自定义任意热键，后续版本将永久尊重用户选择！
    if (fileVer < 11) {
        cfg.enableGlobalHotkeys = false;
        cfg.enableWinDigitHotkeys = false;
        cfg.enableMouseSideSnap = false;
        cfg.enableSnapHotkeys = false;
    } else {
        cfg.enableGlobalHotkeys = ReadBoolOr(root, L"enableGlobalHotkeys", false);
        cfg.enableWinDigitHotkeys = ReadBoolOr(root, L"enableWinDigitHotkeys", false);
        cfg.enableMouseSideSnap = ReadBoolOr(root, L"enableMouseSideSnap", false);
        cfg.enableSnapHotkeys = ReadBoolOr(root, L"enableSnapHotkeys", false);
    }
    cfg.enableDoubleCtrlSearch = ReadBoolOr(root, L"enableDoubleCtrlSearch", cfg.enableDoubleCtrlSearch);
    {
        const std::wstring rawQsHk = ReadStringOr(root, L"quickSearchHotkey", L"double_ctrl");
        std::wstring lowQs;
        for (wchar_t ch : rawQsHk) {
            if (!iswspace(ch)) lowQs.push_back(static_cast<wchar_t>(towlower(ch)));
        }
        if (lowQs.empty() || lowQs == L"double_ctrl") {
            cfg.quickSearchHotkey = L"double_ctrl";
        } else if (hotkey_logic::IsShortcutDisabled(lowQs)) {
            cfg.quickSearchHotkey = L"off";
        } else {
            cfg.quickSearchHotkey = hotkey_logic::NormalizeShortcutString(rawQsHk, L"double_ctrl");
        }
    }
    cfg.launchpadHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"launchpadHotkey", cfg.launchpadHotkey), L"off");
    cfg.spotlightHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"spotlightHotkey", cfg.spotlightHotkey), L"off");
    cfg.missionControlHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"missionControlHotkey", cfg.missionControlHotkey), L"off");
    cfg.stageManagerHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"stageManagerHotkey", cfg.stageManagerHotkey), L"off");
    cfg.controlCenterHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"controlCenterHotkey", cfg.controlCenterHotkey), L"off");
    cfg.notificationCenterHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"notificationCenterHotkey", cfg.notificationCenterHotkey), L"off");
    cfg.toggleTaskbarHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"toggleTaskbarHotkey", cfg.toggleTaskbarHotkey), L"off");
    cfg.enableHotCorners = ReadBoolOr(root, L"enableHotCorners", cfg.enableHotCorners);

    cfg.launchAtLoginConfigured = ReadBoolOr(root, L"launchAtLoginConfigured", false);
    cfg.launchAtLogin = ReadBoolOr(root, L"launchAtLogin", true);
    cfg.autoCheckUpdates = ReadBoolOr(root, L"autoCheckUpdates", true);
    cfg.ignoredUpdateVersion = ReadStringOr(root, L"ignoredUpdateVersion", L"");
    cfg.lastAppliedAppVersion = ReadStringOr(root, L"lastAppliedAppVersion", L"");
    cfg.onboardingSeenVersion = ReadStringOr(root, L"onboardingSeenVersion", L"");

    // Item 20：新下载或版本升级时仅触发一次非阻塞操作演示引导（仅在用户点击 Skip / 完成后写入 onboardingSeenVersion）
    const bool newerApp = config_file::IsNewer(cfg.lastAppliedAppVersion,kMacDockVersionStr);
    const bool newerOnboarding = config_file::IsNewer(cfg.onboardingSeenVersion,kMacDockVersionStr);
    if (!newerApp && !newerOnboarding && cfg.onboardingSeenVersion != kMacDockVersionStr) {
        cfg.runtimeStartupOnboardingMode = cfg.lastAppliedAppVersion.empty() ? 1 : 2;
    } else {
        cfg.runtimeStartupOnboardingMode = 0;
    }

    // v4.0.3 P0：覆盖升级绝不覆写老用户已有布局与隐藏偏好，仅向前更新版本号戳！
    const bool versionStampChanged = !newerApp && cfg.lastAppliedAppVersion != kMacDockVersionStr;
    if (versionStampChanged) {
        if (config_file::IsNewer(L"4.3.1",cfg.lastAppliedAppVersion)) {
            spotlight_catalog::MigratePreferences(cfg,[](const std::wstring& raw) {
                auto path=Str::ExpandEnv(raw);
                if (!path.empty()) CharLowerBuffW(path.data(),static_cast<DWORD>(path.size()));
                return path;
            });
        }
        cfg.lastAppliedAppVersion = kMacDockVersionStr;
    }

    const bool hasPinnedKey = root.HasKey(L"pinned");
    if (hasPinnedKey) {
        const auto val = root.Lookup(L"pinned");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::Object) continue;
                const JsonObject item = elem.GetObject();
                const std::wstring target = ReadStringOr(item, L"target", L"");
                if (Str::Trim(target).empty()) continue;
                DockItemConfig entry;
                entry.name = ReadStringOr(item, L"name", target);
                entry.target = target;
                entry.args = ReadStringOr(item, L"args", L"");
                entry.customIcon = ReadStringOr(item, L"customIcon", L"");
                cfg.pinned.push_back(std::move(entry));
            }
        }
    } else {
        cfg.pinned = CreateDefaultConfig().pinned;
    }

    // Only an explicit built-in marker or an unavailable *bundled*
    // component can be relocated. Substrings, unavailable volumes, denied
    // access, independent tools and existing copies keep their own target.
    bool healedBundledPath=false;
    const auto islandExePath=ResolveDynamicIslandExeForConfig();
    const auto attrs=islandExePath.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(islandExePath.c_str());
    if (!newerApp && attrs!=INVALID_FILE_ATTRIBUTES && !(attrs&FILE_ATTRIBUTE_DIRECTORY)) {
        for (auto& pin:cfg.pinned) {
            if(pin.target==islandExePath || pin.target.find(L'\0')!=std::wstring::npos) continue;
            if(pin.target!=L"builtin:dynamic_island") {
                auto lowerTarget=Str::ToLower(pin.target);
                std::replace(lowerTarget.begin(),lowerTarget.end(),L'/',L'\\');
                if (!lowerTarget.ends_with(L"\\tools\\dynamicisland\\macdockisland.exe") ||
                    lowerTarget.size()<3 || lowerTarget[1]!=L':' || lowerTarget[2]!=L'\\' ||
                    lowerTarget.find(L"\\..\\")!=std::wstring::npos) continue;
                if (GetFileAttributesW(pin.target.c_str())!=INVALID_FILE_ATTRIBUTES) continue;
                const DWORD reason=GetLastError();
                if (reason!=ERROR_FILE_NOT_FOUND && reason!=ERROR_PATH_NOT_FOUND) continue;
                // A detached drive is not a moved installation.
#ifdef MACDOCK_TEST_SOURCE_ROOT
                if (!lowerTarget.starts_with(Str::ToLower(Str::EnvVar(L"MACDOCK_DATA_DIR"))+L"\\")) continue;
#else
                if (GetFileAttributesW(lowerTarget.substr(0,3).c_str())==INVALID_FILE_ATTRIBUTES) continue;
#endif
            }
            aliases.repairedTargets.emplace(pin.target,islandExePath);
            pin.target=islandExePath;
            healedBundledPath=true;
        }
    }

    RememberLoad(cfg,primaryStatus!=ReadResult::Missing,std::move(primaryBytes));
    cfg.runtimeRevision->aliases=std::move(aliases);
    if (loadedFromBackup) cfg.runtimeRevision->recovery=std::move(recovery);
    if (loadedFromBackup || (!newerApp && (healedBundledPath || fileVer < 12 || versionStampChanged))) {
        if (!cfg.Save()) return blocked();
    }
    return cfg;
}

bool DockConfig::Save() const {
    DWORD error{};
    return SaveWithStatus(error);
}

bool DockConfig::SaveWithStatus(unsigned long& error) const try {
    error=ERROR_INVALID_DATA;
    if (runtimeConfigUnavailable) return false;
    const std::wstring path = ConfigPath();
    const std::wstring dir = Str::ParentDirectory(path);
    if (!dir.empty()) SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);

    JsonObject root;
    root.Insert(L"configVersion", JsonValue::CreateNumberValue(12));
    root.Insert(L"iconSize", JsonValue::CreateNumberValue(iconSize));
    root.Insert(L"magnification", JsonValue::CreateNumberValue(magnification));
    root.Insert(L"sigmaIcons", JsonValue::CreateNumberValue(sigmaIcons));
    root.Insert(L"iconSpacing", JsonValue::CreateNumberValue(iconSpacing));
    root.Insert(L"paddingX", JsonValue::CreateNumberValue(paddingX));
    root.Insert(L"paddingY", JsonValue::CreateNumberValue(paddingY));
    root.Insert(L"bottomMargin", JsonValue::CreateNumberValue(bottomMargin));
    root.Insert(L"cornerRadius", JsonValue::CreateNumberValue(cornerRadius));
    root.Insert(L"blurRadius", JsonValue::CreateNumberValue(blurRadius));
    root.Insert(L"glassOpacity", JsonValue::CreateNumberValue(glassOpacity));
    root.Insert(L"springResponse", JsonValue::CreateNumberValue(springResponse));
    root.Insert(L"springDamping", JsonValue::CreateNumberValue(springDamping));
    root.Insert(L"separatorWidth", JsonValue::CreateNumberValue(separatorWidth));
    root.Insert(L"tooltipDelayMs", JsonValue::CreateNumberValue(tooltipDelayMs));
    root.Insert(L"hideRevealDelayMs", JsonValue::CreateNumberValue(hideRevealDelayMs));

    root.Insert(L"dockGlassEnabled", JsonValue::CreateBooleanValue(dockGlassEnabled));
    root.Insert(L"dockTheme", JsonValue::CreateStringValue(dockTheme));
    root.Insert(L"dockTintStyle", JsonValue::CreateStringValue(dockTintStyle));
    root.Insert(L"indicatorStyle", JsonValue::CreateStringValue(indicatorStyle));
    root.Insert(L"useMacSystemIcons", JsonValue::CreateBooleanValue(useMacSystemIcons));

    root.Insert(L"dockPosition", JsonValue::CreateStringValue(dockPosition));
    root.Insert(L"dockMonitorMode", JsonValue::CreateStringValue(
        multi_monitor_logic::NormalizeDockMonitorMode(dockMonitorMode, followMouseMonitor)));
    root.Insert(L"dockPerMonitorApps", JsonValue::CreateBooleanValue(dockPerMonitorApps));
    root.Insert(L"followMouseMonitor", JsonValue::CreateBooleanValue(false));
    root.Insert(L"taskbarMode", JsonValue::CreateStringValue(taskbarMode));
    root.Insert(L"dockReserveWorkArea", JsonValue::CreateBooleanValue(dockReserveWorkArea));

    root.Insert(L"showLaunchpadIcon", JsonValue::CreateBooleanValue(showLaunchpadIcon));
    root.Insert(L"showDockMusic", JsonValue::CreateBooleanValue(showDockMusic));
    root.Insert(L"preferredMusicApp", JsonValue::CreateStringValue(preferredMusicApp));
    root.Insert(L"preferredMusicAppName", JsonValue::CreateStringValue(preferredMusicAppName));
    root.Insert(L"musicSkin", JsonValue::CreateStringValue(musicSkin));
    root.Insert(L"musicAccent", JsonValue::CreateStringValue(musicAccent));
    root.Insert(L"musicSizeMode", JsonValue::CreateStringValue(musicSizeMode));
    root.Insert(L"musicShowLyrics", JsonValue::CreateBooleanValue(musicShowLyrics));
    root.Insert(L"musicShowEqualizer", JsonValue::CreateBooleanValue(musicShowEqualizer));

    root.Insert(L"showDockIPhoneMirror", JsonValue::CreateBooleanValue(showDockIPhoneMirror));
    root.Insert(L"showDockTray", JsonValue::CreateBooleanValue(showDockTray));
    root.Insert(L"showDockPower", JsonValue::CreateBooleanValue(showDockPower));
    root.Insert(L"showDockClock", JsonValue::CreateBooleanValue(showDockClock));
    root.Insert(L"showRecycleBin", JsonValue::CreateBooleanValue(showRecycleBin));
    root.Insert(L"showDownloadsStack", JsonValue::CreateBooleanValue(showDownloadsStack));
    if (!downloadsStackPath.empty()) {
        root.Insert(L"downloadsStackPath", JsonValue::CreateStringValue(downloadsStackPath));
    }
    if (!downloadsStackName.empty()) {
        root.Insert(L"downloadsStackName", JsonValue::CreateStringValue(downloadsStackName));
    }
    {
        JsonArray rmArr;
        for (const auto& id : rightModules) {
            rmArr.Append(JsonValue::CreateStringValue(id));
        }
        root.Insert(L"rightModules", rmArr);
    }
    if (!moduleCustomIcons.empty()) {
        JsonObject icoObj;
        for (const auto& kv : moduleCustomIcons) {
            if (!kv.second.empty()) icoObj.Insert(kv.first, JsonValue::CreateStringValue(kv.second));
        }
        root.Insert(L"moduleCustomIcons", icoObj);
    }
    root.Insert(L"showRunningUnpinned", JsonValue::CreateBooleanValue(showRunningUnpinned));
    root.Insert(L"enableIconReflections", JsonValue::CreateBooleanValue(enableIconReflections));
    root.Insert(L"enableBounce", JsonValue::CreateBooleanValue(enableBounce));
    root.Insert(L"attentionBounce", JsonValue::CreateBooleanValue(attentionBounce));
    root.Insert(L"enableTooltip", JsonValue::CreateBooleanValue(enableTooltip));
    root.Insert(L"enableWindowPreview", JsonValue::CreateBooleanValue(enableWindowPreview));
    root.Insert(L"enableMinimizeAnim", JsonValue::CreateBooleanValue(enableMinimizeAnim));
    root.Insert(L"enableRestoreAnim", JsonValue::CreateBooleanValue(enableRestoreAnim));
    root.Insert(L"minimizeToAppIcon", JsonValue::CreateBooleanValue(minimizeToAppIcon));
    root.Insert(L"genieDurationSec", JsonValue::CreateNumberValue(genieDurationSec));
    root.Insert(L"smartHide", JsonValue::CreateBooleanValue(smartHide));
    root.Insert(L"alwaysAutoHide", JsonValue::CreateBooleanValue(alwaysAutoHide));
    root.Insert(L"hideOnMaximized", JsonValue::CreateBooleanValue(hideOnMaximized));
    root.Insert(L"dockHideOnMaximized", JsonValue::CreateBooleanValue(dockHideOnMaximized));
    root.Insert(L"hideOnFullscreen", JsonValue::CreateBooleanValue(hideOnFullscreen));

    root.Insert(L"dynamicIslandEnabled", JsonValue::CreateBooleanValue(dynamicIslandEnabled));
    root.Insert(L"islandStyle", JsonValue::CreateStringValue(islandStyle));
    root.Insert(L"islandNotifications", JsonValue::CreateBooleanValue(islandNotifications));
    root.Insert(L"islandAutoCollapse", JsonValue::CreateBooleanValue(islandAutoCollapse));
    root.Insert(L"islandAutoLineMode", JsonValue::CreateBooleanValue(islandAutoLineMode));
    root.Insert(L"islandIdleCollapseSec", JsonValue::CreateNumberValue(islandIdleCollapseSec));
    root.Insert(L"islandWeChatAlert", JsonValue::CreateBooleanValue(islandWeChatAlert));
    root.Insert(L"aiLowQuotaWarnPct", JsonValue::CreateNumberValue(aiLowQuotaWarnPct));
    {
        JsonArray aiArr;
        for (const auto& p : aiProviders) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(p.id));
            o.Insert(L"name", JsonValue::CreateStringValue(p.name));
            o.Insert(L"endpoint", JsonValue::CreateStringValue(p.endpoint));
            o.Insert(L"apiKey", JsonValue::CreateStringValue(ProtectSecretForSave(p.apiKey, p.apiKeyRawDpapi)));
            o.Insert(L"totalQuota", JsonValue::CreateNumberValue(p.totalQuota));
            o.Insert(L"usedQuota", JsonValue::CreateNumberValue(p.usedQuota));
            o.Insert(L"unit", JsonValue::CreateStringValue(p.unit));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(p.enabled));
            aiArr.Append(o);
        }
        root.Insert(L"aiProviders", aiArr);
    }

    root.Insert(L"emailEnabled", JsonValue::CreateBooleanValue(emailEnabled));
    {
        JsonArray emArr;
        for (const auto& acc : emailAccounts) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(acc.id));
            o.Insert(L"address", JsonValue::CreateStringValue(acc.address));
            o.Insert(L"imapHost", JsonValue::CreateStringValue(acc.imapHost));
            o.Insert(L"imapPort", JsonValue::CreateNumberValue(acc.imapPort));
            o.Insert(L"authCode",
                     JsonValue::CreateStringValue(ProtectSecretForSave(acc.authCode, acc.authCodeRawDpapi)));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(acc.enabled));
            o.Insert(L"confirmed", JsonValue::CreateBooleanValue(acc.confirmed));
            emArr.Append(o);
        }
        root.Insert(L"emailAccounts", emArr);
    }
    root.Insert(L"emailAddress", JsonValue::CreateStringValue(emailAddress));
    root.Insert(L"emailImapHost", JsonValue::CreateStringValue(emailImapHost));
    root.Insert(L"emailImapPort", JsonValue::CreateNumberValue(emailImapPort));
    root.Insert(L"emailAuthCode",
                JsonValue::CreateStringValue(ProtectSecretForSave(emailAuthCode, emailAuthCodeRawDpapi)));

    root.Insert(L"stageManagerEnabled", JsonValue::CreateBooleanValue(stageManagerEnabled));
    root.Insert(L"stageManagerAutoHide", JsonValue::CreateBooleanValue(stageManagerAutoHide));
    root.Insert(L"stageManagerMaxGroups", JsonValue::CreateNumberValue(stageManagerMaxGroups));
    root.Insert(L"replaceAltTabWithStage", JsonValue::CreateBooleanValue(replaceAltTabWithStage));
    root.Insert(L"stageSwitcherHotkey", JsonValue::CreateStringValue(stageSwitcherHotkey));

    root.Insert(L"menuBarEnabled", JsonValue::CreateBooleanValue(menuBarEnabled));
    root.Insert(L"menuBarAutoHide", JsonValue::CreateBooleanValue(menuBarAutoHide));
    root.Insert(L"menuBarReserveTop", JsonValue::CreateBooleanValue(menuBarReserveTop));
    root.Insert(L"menuBarStyle", JsonValue::CreateStringValue(menuBarStyle));
    root.Insert(L"menuBarOpacity", JsonValue::CreateNumberValue(menuBarOpacity));
    root.Insert(L"menuBarBlurRadius", JsonValue::CreateNumberValue(menuBarBlurRadius));
    root.Insert(L"menuBarTextColorMode", JsonValue::CreateStringValue(menuBarTextColorMode));
    root.Insert(L"menuBarCustomTextColor", JsonValue::CreateStringValue(menuBarCustomTextColor));
    root.Insert(L"menuBarBorderOpacity", JsonValue::CreateNumberValue(menuBarBorderOpacity));
    root.Insert(L"menuBarScale", JsonValue::CreateNumberValue(menuBarScale));
    root.Insert(L"menuBarPosition", JsonValue::CreateStringValue(menuBarPosition));
    root.Insert(L"menuBarTrayCollapsed", JsonValue::CreateBooleanValue(menuBarTrayCollapsed));
    {
        JsonArray ptArr;
        for (const auto& p : pinnedTrayApps) {
            if (!p.empty()) ptArr.Append(JsonValue::CreateStringValue(p));
        }
        root.Insert(L"pinnedTrayApps", ptArr);
    }
    {
        JsonArray mhArr;
        for (const auto& k : menuBarHiddenItems) {
            if (!k.empty()) mhArr.Append(JsonValue::CreateStringValue(k));
        }
        root.Insert(L"menuBarHiddenItems", mhArr);
    }
    root.Insert(L"menuBarClockDateStyle", JsonValue::CreateStringValue(menuBarClockDateStyle));
    root.Insert(L"menuBarClockWeekdayStyle", JsonValue::CreateStringValue(menuBarClockWeekdayStyle));
    root.Insert(L"menuBarClockUse24Hour", JsonValue::CreateBooleanValue(menuBarClockUse24Hour));
    root.Insert(L"menuBarClockAmPmStyle", JsonValue::CreateStringValue(menuBarClockAmPmStyle));
    root.Insert(L"menuBarClockShowSeconds", JsonValue::CreateBooleanValue(menuBarClockShowSeconds));
    root.Insert(L"menuBarClockCustomFormat", JsonValue::CreateStringValue(menuBarClockCustomFormat));
    root.Insert(L"showNotificationBanners", JsonValue::CreateBooleanValue(showNotificationBanners));
    root.Insert(L"suppressNativeToast", JsonValue::CreateBooleanValue(suppressNativeToast));
    root.Insert(L"relocateThirdPartyPopups", JsonValue::CreateBooleanValue(relocateThirdPartyPopups));
    root.Insert(L"notificationDndEnabled", JsonValue::CreateBooleanValue(notificationDndEnabled));
    root.Insert(L"notificationQuietHoursEnabled",
                JsonValue::CreateBooleanValue(notificationQuietHoursEnabled));
    root.Insert(L"notificationQuietStartMin",
                JsonValue::CreateNumberValue(std::clamp(notificationQuietStartMin, 0, 1439)));
    root.Insert(L"notificationQuietEndMin",
                JsonValue::CreateNumberValue(std::clamp(notificationQuietEndMin, 0, 1439)));
    {
        JsonArray nmArr;
        for (const auto& m : notificationMutedApps) {
            if (!m.empty()) nmArr.Append(JsonValue::CreateStringValue(m));
        }
        root.Insert(L"notificationMutedApps", nmArr);
    }
    root.Insert(L"gameModeAutoDetect", JsonValue::CreateBooleanValue(gameModeAutoDetect));
    {
        JsonArray gmArr;
        for (const auto& g : gameModeApps) {
            if (!g.empty()) gmArr.Append(JsonValue::CreateStringValue(g));
        }
        root.Insert(L"gameModeApps", gmArr);
    }

    root.Insert(L"wallpaperMode", JsonValue::CreateStringValue(wallpaperMode));
    root.Insert(L"wallpaperIndex", JsonValue::CreateNumberValue(wallpaperIndex));
    root.Insert(L"fixedWallpaperPath", JsonValue::CreateStringValue(fixedWallpaperPath));
    root.Insert(L"wallpaperRotateMinutes", JsonValue::CreateNumberValue(wallpaperRotateMinutes));
    root.Insert(L"customWallpaperDir", JsonValue::CreateStringValue(customWallpaperDir));
    root.Insert(L"wallpaperRotateSelectionCustom", JsonValue::CreateBooleanValue(wallpaperRotateSelectionCustom));
    {
        JsonArray wrArr;
        for (const auto& wid : wallpaperRotateSelectedIds) {
            if (!wid.empty()) wrArr.Append(JsonValue::CreateStringValue(wid));
        }
        root.Insert(L"wallpaperRotateSelectedIds", wrArr);
    }

    root.Insert(L"phoneMirrorTab", JsonValue::CreateStringValue(phoneMirrorTab));
    root.Insert(L"iphoneMirrorName", JsonValue::CreateStringValue(iphoneMirrorName));
    root.Insert(L"iphoneMirrorMode", JsonValue::CreateStringValue(iphoneMirrorMode));
    root.Insert(L"iphoneMirrorAutoCrop", JsonValue::CreateBooleanValue(iphoneMirrorAutoCrop));
    root.Insert(L"iphoneMirrorAutoFold", JsonValue::CreateBooleanValue(iphoneMirrorAutoFold));
    root.Insert(L"androidMirrorMode", JsonValue::CreateStringValue(androidMirrorMode));
    root.Insert(L"androidKeyboardMode", JsonValue::CreateStringValue(androidKeyboardMode));
    root.Insert(L"androidWirelessAddr", JsonValue::CreateStringValue(androidWirelessAddr));
    root.Insert(L"androidTurnScreenOff", JsonValue::CreateBooleanValue(androidTurnScreenOff));
    root.Insert(L"androidStayOnTop", JsonValue::CreateBooleanValue(androidStayOnTop));
    root.Insert(L"harmonyMirrorMode", JsonValue::CreateStringValue(harmonyMirrorMode));
    root.Insert(L"harmonyWirelessAddr", JsonValue::CreateStringValue(harmonyWirelessAddr));
    root.Insert(L"harmonyTurnScreenOff", JsonValue::CreateBooleanValue(harmonyTurnScreenOff));
    root.Insert(L"harmonyStayOnTop", JsonValue::CreateBooleanValue(harmonyStayOnTop));
    root.Insert(L"hideDesktopIcons", JsonValue::CreateBooleanValue(hideDesktopIcons));

    root.Insert(L"desktopWidgetsEnabled", JsonValue::CreateBooleanValue(desktopWidgetsEnabled));
    root.Insert(L"widgetTransparent", JsonValue::CreateBooleanValue(widgetTransparent));
    root.Insert(L"widgetOpacity", JsonValue::CreateNumberValue(widgetOpacity));
    root.Insert(L"desktopBoxesEnabled", JsonValue::CreateBooleanValue(desktopBoxesEnabled));
    {
        JsonArray bArr;
        for (const auto& b : desktopBoxes) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(b.id));
            o.Insert(L"title", JsonValue::CreateStringValue(b.title));
            if (!b.pendingStorageRename.empty())
                o.Insert(L"macDockStorageRenameV1", JsonValue::CreateStringValue(b.pendingStorageRename));
            o.Insert(L"accent", JsonValue::CreateStringValue(b.accent));
            if (!b.monitorId.empty()) {
                o.Insert(L"monitorId", JsonValue::CreateStringValue(b.monitorId));
            }
            o.Insert(L"x", JsonValue::CreateNumberValue(b.x));
            o.Insert(L"y", JsonValue::CreateNumberValue(b.y));
            o.Insert(L"width", JsonValue::CreateNumberValue(b.width));
            o.Insert(L"height", JsonValue::CreateNumberValue(b.height));
            o.Insert(L"collapsed", JsonValue::CreateBooleanValue(b.collapsed));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(b.enabled));
            o.Insert(L"sortMode", JsonValue::CreateNumberValue(std::clamp(b.sortMode, 0, 3)));
            bArr.Append(o);
        }
        root.Insert(L"desktopBoxes", bArr);
    }
    root.Insert(L"weatherCity", JsonValue::CreateStringValue(weatherCity));
    root.Insert(L"quickNote", JsonValue::CreateStringValue(quickNote));
    root.Insert(L"docWidgetFolderPath", JsonValue::CreateStringValue(docWidgetFolderPath));

    JsonArray wArr;
    for (const auto& w : widgets) {
        JsonObject o;
        o.Insert(L"id", JsonValue::CreateStringValue(w.id));
        o.Insert(L"type", JsonValue::CreateStringValue(w.type));
        o.Insert(L"size", JsonValue::CreateStringValue(
                              (w.size == L"small" || w.size == L"large") ? w.size : std::wstring(L"medium")));
        if (!w.monitorId.empty()) {
            o.Insert(L"monitorId", JsonValue::CreateStringValue(w.monitorId));
        }
        o.Insert(L"x", JsonValue::CreateNumberValue(w.x));
        o.Insert(L"y", JsonValue::CreateNumberValue(w.y));
        o.Insert(L"enabled", JsonValue::CreateBooleanValue(w.enabled));
        if (w.transparent) {
            o.Insert(L"transparent", JsonValue::CreateBooleanValue(true));
        }
        if (!w.stackId.empty()) {
            o.Insert(L"stackId", JsonValue::CreateStringValue(w.stackId));
            o.Insert(L"stackOrder", JsonValue::CreateNumberValue(w.stackOrder));
        }
        wArr.Append(o);
    }
    root.Insert(L"widgets", wArr);

    root.Insert(L"launchpadWindowed", JsonValue::CreateBooleanValue(launchpadWindowed));
    root.Insert(L"launchpadDualPane", JsonValue::CreateBooleanValue(launchpadDualPane));
    root.Insert(L"launchpadHideAppNames", JsonValue::CreateBooleanValue(launchpadHideAppNames));
    root.Insert(L"launchpadGlassStyle", JsonValue::CreateStringValue(launchpadGlassStyle));
    root.Insert(L"launchpadGlassOpacity", JsonValue::CreateNumberValue(launchpadGlassOpacity));
    root.Insert(L"launchpadBlurRadius", JsonValue::CreateNumberValue(launchpadBlurRadius));
    root.Insert(L"launchpadWidthDip", JsonValue::CreateNumberValue(launchpadWidthDip));
    root.Insert(L"launchpadHeightDip", JsonValue::CreateNumberValue(launchpadHeightDip));
    if (!launchpadCustomApps.empty()) {
        JsonArray lpArr;
        for (const auto& ca : launchpadCustomApps) {
            if (ca.target.empty()) continue;
            JsonObject item;
            item.Insert(L"name", JsonValue::CreateStringValue(ca.name));
            item.Insert(L"target", JsonValue::CreateStringValue(ca.target));
            if (!ca.args.empty()) item.Insert(L"args", JsonValue::CreateStringValue(ca.args));
            if (!ca.customIcon.empty()) item.Insert(L"customIcon", JsonValue::CreateStringValue(ca.customIcon));
            lpArr.Append(item);
        }
        root.Insert(L"launchpadCustomApps", lpArr);
    }
    {
        JsonArray hidArr;
        for (const auto& h : launchpadHiddenApps) {
            if (!h.empty()) hidArr.Append(JsonValue::CreateStringValue(h));
        }
        root.Insert(L"launchpadHiddenApps", hidArr);
    }
    if (!launchpadAppCategories.empty()) {
        JsonObject catObj;
        for (const auto& kv : launchpadAppCategories) {
            if (!kv.first.empty() && !kv.second.empty()) {
                catObj.Insert(kv.first, JsonValue::CreateStringValue(kv.second));
            }
        }
        root.Insert(L"launchpadAppCategories", catObj);
    }
    if (!launchpadUseCounts.empty()) {
        JsonObject cntObj;
        for (const auto& kv : launchpadUseCounts) {
            if (!kv.first.empty() && kv.second > 0) {
                cntObj.Insert(kv.first, JsonValue::CreateNumberValue(kv.second));
            }
        }
        root.Insert(L"launchpadUseCounts", cntObj);
    }
    root.Insert(L"useAppleFont", JsonValue::CreateBooleanValue(useAppleFont));
    root.Insert(L"syncSystemAppleFont", JsonValue::CreateBooleanValue(syncSystemAppleFont));
    root.Insert(L"enableGlobalHotkeys", JsonValue::CreateBooleanValue(enableGlobalHotkeys));
    root.Insert(L"enableWinDigitHotkeys", JsonValue::CreateBooleanValue(enableWinDigitHotkeys));
    root.Insert(L"enableMouseSideSnap", JsonValue::CreateBooleanValue(enableMouseSideSnap));
    root.Insert(L"enableSnapHotkeys", JsonValue::CreateBooleanValue(enableSnapHotkeys));
    root.Insert(L"enableDoubleCtrlSearch", JsonValue::CreateBooleanValue(enableDoubleCtrlSearch));
    root.Insert(L"quickSearchHotkey", JsonValue::CreateStringValue(quickSearchHotkey));
    root.Insert(L"launchpadHotkey", JsonValue::CreateStringValue(launchpadHotkey));
    root.Insert(L"spotlightHotkey", JsonValue::CreateStringValue(spotlightHotkey));
    root.Insert(L"missionControlHotkey", JsonValue::CreateStringValue(missionControlHotkey));
    root.Insert(L"stageManagerHotkey", JsonValue::CreateStringValue(stageManagerHotkey));
    root.Insert(L"controlCenterHotkey", JsonValue::CreateStringValue(controlCenterHotkey));
    root.Insert(L"notificationCenterHotkey", JsonValue::CreateStringValue(notificationCenterHotkey));
    root.Insert(L"toggleTaskbarHotkey", JsonValue::CreateStringValue(toggleTaskbarHotkey));
    root.Insert(L"enableHotCorners", JsonValue::CreateBooleanValue(enableHotCorners));

    root.Insert(L"launchAtLogin", JsonValue::CreateBooleanValue(launchAtLogin));
    root.Insert(L"launchAtLoginConfigured", JsonValue::CreateBooleanValue(launchAtLoginConfigured));
    root.Insert(L"autoCheckUpdates", JsonValue::CreateBooleanValue(autoCheckUpdates));
    root.Insert(L"ignoredUpdateVersion", JsonValue::CreateStringValue(ignoredUpdateVersion));
    root.Insert(L"lastAppliedAppVersion",
                JsonValue::CreateStringValue(lastAppliedAppVersion.empty() ? std::wstring(kMacDockVersionStr)
                                                                           : lastAppliedAppVersion));
    if (!onboardingSeenVersion.empty()) {
        root.Insert(L"onboardingSeenVersion", JsonValue::CreateStringValue(onboardingSeenVersion));
    }

    JsonArray arr;
    for (const auto& p : pinned) {
        JsonObject item;
        item.Insert(L"name", JsonValue::CreateStringValue(p.name));
        item.Insert(L"target", JsonValue::CreateStringValue(p.target));
        if (!p.args.empty()) item.Insert(L"args", JsonValue::CreateStringValue(p.args));
        if (!p.customIcon.empty()) item.Insert(L"customIcon", JsonValue::CreateStringValue(p.customIcon));
        arr.Append(item);
    }
    root.Insert(L"pinned", arr);

    config_lock::Lease lease;
    if (!lease) {
        error=lease.Error();
        return false;
    }
    if (!config_file::UniqueBoxIds(root)) return false;
    config_file::Observation mainCopy;
    if (!PrepareCommit(*this,path,root,error,mainCopy)) return false;
    error=ERROR_INVALID_DATA;
    std::string utf8 = Str::ToUtf8(root.Stringify());
    if (utf8.size() < 16) return false;
    // Allocate bookkeeping before the atomic commit. A backup failure must
    // never turn a committed primary into an apparent failure.
    config_runtime::IslandView accepted(*this);
    const auto shadowPath = LocalConfigShadowBackupPath();
    const auto shadowDir = Str::ParentDirectory(shadowPath);
    const auto backupPath = path + L".bak";
    if (!mainCopy.Commit(path,utf8,[&] {
            return !runtimeRevision || !runtimeRevision->recovery || runtimeRevision->recovery->StillCurrent();
        })) {
        error=GetLastError();
        LOG(L"DockConfig: could not replace config.json (err=%lu).",error);
        return false;
    }
    if (runtimeIslandView) *runtimeIslandView=std::move(accepted);
    if (runtimeRevision) runtimeRevision->Accept(true,std::move(utf8));
    const auto& committed=runtimeRevision ? runtimeRevision->committed : utf8;
    error=ERROR_SUCCESS;
    try {
        config_file::Observation backupWatch;
        if (!config_file::CanRefreshBackup(backupPath,root,backupWatch)) {
            LOG(L"DockConfig: preserved unavailable or newer local backup.");
        } else if (!backupWatch.Commit(backupPath,committed)) {
            LOG(L"DockConfig: could not refresh local backup (err=%lu).", GetLastError());
        }
        SHCreateDirectoryExW(nullptr,shadowDir.c_str(),nullptr);
        config_file::Observation shadowWatch;
        if (!config_file::CanRefreshBackup(shadowPath,root,shadowWatch)) {
            LOG(L"DockConfig: preserved unavailable or newer shadow backup.");
        } else if (!shadowWatch.Commit(shadowPath,committed)) {
            LOG(L"DockConfig: could not refresh shadow backup (err=%lu).", GetLastError());
        }
    } catch (...) {
        LOG(L"DockConfig: primary saved but backup refresh failed.");
    }
    return true;
} catch (...) {
    LOG(L"DockConfig: failed to serialize or save settings.");
    return false;
}

// 脱敏导出可移植的主题外观与布局配置预设（严格剔除全部 DPAPI 凭据、邮箱、AI Key、本机应用路径与个人便签）
std::string DockConfig::ExportSanitizedJson() const {
    JsonObject root;
    root.Insert(L"presetSchemaVersion", JsonValue::CreateNumberValue(1));
    root.Insert(L"sanitized", JsonValue::CreateBooleanValue(true));
    root.Insert(L"exportedByAppVersion", JsonValue::CreateStringValue(kMacDockVersionStr));

    // 外观、液态玻璃与物理参数
    root.Insert(L"iconSize", JsonValue::CreateNumberValue(iconSize));
    root.Insert(L"magnification", JsonValue::CreateNumberValue(magnification));
    root.Insert(L"sigmaIcons", JsonValue::CreateNumberValue(sigmaIcons));
    root.Insert(L"iconSpacing", JsonValue::CreateNumberValue(iconSpacing));
    root.Insert(L"paddingX", JsonValue::CreateNumberValue(paddingX));
    root.Insert(L"paddingY", JsonValue::CreateNumberValue(paddingY));
    root.Insert(L"bottomMargin", JsonValue::CreateNumberValue(bottomMargin));
    root.Insert(L"cornerRadius", JsonValue::CreateNumberValue(cornerRadius));
    root.Insert(L"blurRadius", JsonValue::CreateNumberValue(blurRadius));
    root.Insert(L"glassOpacity", JsonValue::CreateNumberValue(glassOpacity));
    root.Insert(L"springResponse", JsonValue::CreateNumberValue(springResponse));
    root.Insert(L"springDamping", JsonValue::CreateNumberValue(springDamping));
    root.Insert(L"separatorWidth", JsonValue::CreateNumberValue(separatorWidth));
    root.Insert(L"tooltipDelayMs", JsonValue::CreateNumberValue(tooltipDelayMs));
    root.Insert(L"hideRevealDelayMs", JsonValue::CreateNumberValue(hideRevealDelayMs));
    root.Insert(L"dockGlassEnabled", JsonValue::CreateBooleanValue(dockGlassEnabled));
    root.Insert(L"dockTheme", JsonValue::CreateStringValue(dockTheme));
    root.Insert(L"dockTintStyle", JsonValue::CreateStringValue(dockTintStyle));
    root.Insert(L"indicatorStyle", JsonValue::CreateStringValue(indicatorStyle));
    root.Insert(L"useMacSystemIcons", JsonValue::CreateBooleanValue(useMacSystemIcons));
    root.Insert(L"enableIconReflections", JsonValue::CreateBooleanValue(enableIconReflections));
    root.Insert(L"useAppleFont", JsonValue::CreateBooleanValue(useAppleFont));

    // 程序坞停靠、隐藏与模块开关（不包含本机绝对路径或自定义图标路径）
    root.Insert(L"dockPosition", JsonValue::CreateStringValue(dockPosition));
    root.Insert(L"dockMonitorMode", JsonValue::CreateStringValue(
        multi_monitor_logic::NormalizeDockMonitorMode(dockMonitorMode, false)));
    root.Insert(L"dockPerMonitorApps", JsonValue::CreateBooleanValue(dockPerMonitorApps));
    root.Insert(L"taskbarMode", JsonValue::CreateStringValue(taskbarMode));
    root.Insert(L"dockReserveWorkArea", JsonValue::CreateBooleanValue(dockReserveWorkArea));
    root.Insert(L"smartHide", JsonValue::CreateBooleanValue(smartHide));
    root.Insert(L"alwaysAutoHide", JsonValue::CreateBooleanValue(alwaysAutoHide));
    root.Insert(L"hideOnMaximized", JsonValue::CreateBooleanValue(hideOnMaximized));
    root.Insert(L"dockHideOnMaximized", JsonValue::CreateBooleanValue(dockHideOnMaximized));
    root.Insert(L"hideOnFullscreen", JsonValue::CreateBooleanValue(hideOnFullscreen));

    root.Insert(L"showLaunchpadIcon", JsonValue::CreateBooleanValue(showLaunchpadIcon));
    root.Insert(L"showDockMusic", JsonValue::CreateBooleanValue(showDockMusic));
    root.Insert(L"musicSkin", JsonValue::CreateStringValue(musicSkin));
    root.Insert(L"musicAccent", JsonValue::CreateStringValue(musicAccent));
    root.Insert(L"musicSizeMode", JsonValue::CreateStringValue(musicSizeMode));
    root.Insert(L"musicShowLyrics", JsonValue::CreateBooleanValue(musicShowLyrics));
    root.Insert(L"musicShowEqualizer", JsonValue::CreateBooleanValue(musicShowEqualizer));
    root.Insert(L"showDockIPhoneMirror", JsonValue::CreateBooleanValue(showDockIPhoneMirror));
    root.Insert(L"showDockTray", JsonValue::CreateBooleanValue(showDockTray));
    root.Insert(L"showDockPower", JsonValue::CreateBooleanValue(showDockPower));
    root.Insert(L"showDockClock", JsonValue::CreateBooleanValue(showDockClock));
    root.Insert(L"showRecycleBin", JsonValue::CreateBooleanValue(showRecycleBin));
    root.Insert(L"showDownloadsStack", JsonValue::CreateBooleanValue(showDownloadsStack));
    {
        JsonArray rmArr;
        for (const auto& id : rightModules) {
            rmArr.Append(JsonValue::CreateStringValue(id));
        }
        root.Insert(L"rightModules", rmArr);
    }
    root.Insert(L"showRunningUnpinned", JsonValue::CreateBooleanValue(showRunningUnpinned));
    root.Insert(L"enableBounce", JsonValue::CreateBooleanValue(enableBounce));
    root.Insert(L"attentionBounce", JsonValue::CreateBooleanValue(attentionBounce));
    root.Insert(L"enableTooltip", JsonValue::CreateBooleanValue(enableTooltip));
    root.Insert(L"enableWindowPreview", JsonValue::CreateBooleanValue(enableWindowPreview));
    root.Insert(L"enableMinimizeAnim", JsonValue::CreateBooleanValue(enableMinimizeAnim));
    root.Insert(L"enableRestoreAnim", JsonValue::CreateBooleanValue(enableRestoreAnim));
    root.Insert(L"minimizeToAppIcon", JsonValue::CreateBooleanValue(minimizeToAppIcon));
    root.Insert(L"genieDurationSec", JsonValue::CreateNumberValue(genieDurationSec));

    // Finder 菜单栏与通知行为
    root.Insert(L"menuBarEnabled", JsonValue::CreateBooleanValue(menuBarEnabled));
    root.Insert(L"menuBarAutoHide", JsonValue::CreateBooleanValue(menuBarAutoHide));
    root.Insert(L"menuBarReserveTop", JsonValue::CreateBooleanValue(menuBarReserveTop));
    root.Insert(L"menuBarStyle", JsonValue::CreateStringValue(menuBarStyle));
    root.Insert(L"menuBarOpacity", JsonValue::CreateNumberValue(menuBarOpacity));
    root.Insert(L"menuBarBlurRadius", JsonValue::CreateNumberValue(menuBarBlurRadius));
    root.Insert(L"menuBarTextColorMode", JsonValue::CreateStringValue(menuBarTextColorMode));
    root.Insert(L"menuBarCustomTextColor", JsonValue::CreateStringValue(menuBarCustomTextColor));
    root.Insert(L"menuBarBorderOpacity", JsonValue::CreateNumberValue(menuBarBorderOpacity));
    root.Insert(L"menuBarScale", JsonValue::CreateNumberValue(menuBarScale));
    root.Insert(L"menuBarPosition", JsonValue::CreateStringValue(menuBarPosition));
    root.Insert(L"menuBarTrayCollapsed", JsonValue::CreateBooleanValue(menuBarTrayCollapsed));
    {
        JsonArray mhArr;
        for (const auto& k : menuBarHiddenItems) {
            if (!k.empty()) mhArr.Append(JsonValue::CreateStringValue(k));
        }
        root.Insert(L"menuBarHiddenItems", mhArr);
    }
    root.Insert(L"menuBarClockDateStyle", JsonValue::CreateStringValue(menuBarClockDateStyle));
    root.Insert(L"menuBarClockWeekdayStyle", JsonValue::CreateStringValue(menuBarClockWeekdayStyle));
    root.Insert(L"menuBarClockUse24Hour", JsonValue::CreateBooleanValue(menuBarClockUse24Hour));
    root.Insert(L"menuBarClockAmPmStyle", JsonValue::CreateStringValue(menuBarClockAmPmStyle));
    root.Insert(L"menuBarClockShowSeconds", JsonValue::CreateBooleanValue(menuBarClockShowSeconds));
    root.Insert(L"menuBarClockCustomFormat", JsonValue::CreateStringValue(menuBarClockCustomFormat));
    root.Insert(L"showNotificationBanners", JsonValue::CreateBooleanValue(showNotificationBanners));
    root.Insert(L"suppressNativeToast", JsonValue::CreateBooleanValue(suppressNativeToast));
    root.Insert(L"relocateThirdPartyPopups", JsonValue::CreateBooleanValue(relocateThirdPartyPopups));

    // 台前调度、桌面小组件风格与启动台外观
    root.Insert(L"stageManagerEnabled", JsonValue::CreateBooleanValue(stageManagerEnabled));
    root.Insert(L"stageManagerAutoHide", JsonValue::CreateBooleanValue(stageManagerAutoHide));
    root.Insert(L"stageManagerMaxGroups", JsonValue::CreateNumberValue(stageManagerMaxGroups));
    root.Insert(L"desktopWidgetsEnabled", JsonValue::CreateBooleanValue(desktopWidgetsEnabled));
    root.Insert(L"widgetTransparent", JsonValue::CreateBooleanValue(widgetTransparent));
    root.Insert(L"widgetOpacity", JsonValue::CreateNumberValue(widgetOpacity));
    root.Insert(L"launchpadWindowed", JsonValue::CreateBooleanValue(launchpadWindowed));
    root.Insert(L"launchpadDualPane", JsonValue::CreateBooleanValue(launchpadDualPane));
    root.Insert(L"launchpadHideAppNames", JsonValue::CreateBooleanValue(launchpadHideAppNames));
    root.Insert(L"launchpadGlassStyle", JsonValue::CreateStringValue(launchpadGlassStyle));
    root.Insert(L"launchpadGlassOpacity", JsonValue::CreateNumberValue(launchpadGlassOpacity));
    root.Insert(L"launchpadBlurRadius", JsonValue::CreateNumberValue(launchpadBlurRadius));

    return Str::ToUtf8(root.Stringify());
}

bool DockConfig::ExportSanitizedToFile(const std::wstring& filePath, std::wstring& outError) const {
    outError.clear();
    if (filePath.empty()) {
        outError = L"导出文件路径为空";
        return false;
    }
    const std::string json = ExportSanitizedJson();
    if (json.size() < 16) {
        outError = L"序列化配置预设失败";
        return false;
    }
    const std::wstring parentDir = Str::ParentDirectory(filePath);
    if (!parentDir.empty()) {
        SHCreateDirectoryExW(nullptr, parentDir.c_str(), nullptr);
    }
    if (!atomic_file::Write(filePath, json)) {
        outError = L"无法写入预设，请检查文件是否被占用、目录权限和磁盘空间。原文件未被覆盖。";
        return false;
    }
    return true;
}

bool DockConfig::ImportSanitizedJson(const std::string& utf8Json, DockConfig& ioTarget, std::wstring& outError,
                                     PresetImportStats* stats) {
    if (stats) *stats = {};
    outError.clear();
    std::string raw = utf8Json;
    if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
        static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    if (raw.size() < 2) {
        outError = L"配置文件内容为空或格式不正确";
        return false;
    }

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(raw), root) || root == nullptr) {
        outError = L"JSON 解析失败，请确认导入的是有效的 MacDock 预设文件";
        return false;
    }

    // 只有通过对应字段校验的值才计入预设。元数据不算设置，同值仍是有效输入。
    PresetImportStats result;
    result.ignored = root.Size();
    for (auto key : {L"presetSchemaVersion", L"sanitized", L"exportedByAppVersion"}) {
        if (root.HasKey(key)) --result.ignored;
    }
    auto accept = [&](auto& field, auto value) {
        ++result.accepted;
        --result.ignored;
        if (field != value) ++result.changed;
        field = std::move(value);
    };
    using JsonType = winrt::Windows::Data::Json::JsonValueType;
    auto hasType = [&](std::wstring_view key, JsonType type) {
        return root.HasKey(key) && root.Lookup(key).ValueType() == type;
    };
    auto readFlag = [&](std::wstring_view key, bool& field) {
        if (hasType(key, JsonType::Boolean)) accept(field, root.Lookup(key).GetBoolean());
    };
    auto readNumber = [&](std::wstring_view key, float& field, float lo, float hi) {
        if (!hasType(key, JsonType::Number)) return;
        const double n = root.Lookup(key).GetNumber();
        if (std::isfinite(n)) accept(field, static_cast<float>(std::clamp<double>(n, lo, hi)));
    };

    // 事务式合并：仅更新可移植视觉与布局字段，100% 保留用户本机固定栏、凭据、邮箱、AI Key、便签与游戏名单
    DockConfig next = ioTarget;
    readNumber(L"iconSize", next.iconSize, 28.0f, 96.0f);
    readNumber(L"magnification", next.magnification, 1.0f, 2.5f);
    readNumber(L"sigmaIcons", next.sigmaIcons, 0.8f, 3.0f);
    readNumber(L"iconSpacing", next.iconSpacing, 2.0f, 24.0f);
    readNumber(L"paddingX", next.paddingX, 4.0f, 32.0f);
    readNumber(L"paddingY", next.paddingY, 4.0f, 24.0f);
    readNumber(L"bottomMargin", next.bottomMargin, 0.0f, 64.0f);
    readNumber(L"cornerRadius", next.cornerRadius, 4.0f, 36.0f);
    readNumber(L"blurRadius", next.blurRadius, 6.0f, 48.0f);
    readNumber(L"glassOpacity", next.glassOpacity, 0.00f, 0.92f);
    readNumber(L"springResponse", next.springResponse, 0.06f, 0.60f);
    readNumber(L"springDamping", next.springDamping, 0.40f, 1.30f);
    readNumber(L"separatorWidth", next.separatorWidth, 8.0f, 28.0f);
    readNumber(L"tooltipDelayMs", next.tooltipDelayMs, 0.0f, 800.0f);
    readNumber(L"hideRevealDelayMs", next.hideRevealDelayMs, 0.0f, 1000.0f);

    readFlag(L"dockGlassEnabled", next.dockGlassEnabled);
    if (root.HasKey(L"dockTheme")) {
        const std::wstring theme = ReadStringOr(root, L"dockTheme", L"");
        if (theme == L"sequoia_glass" || theme == L"lume_liquid" || theme == L"obsidian_noir" ||
            theme == L"pearl_frost" || theme == L"aurora_neon" || theme == L"minimal_float") {
            accept(next.dockTheme, theme);
        }
    }
    if (root.HasKey(L"dockTintStyle")) {
        const std::wstring tint = ReadStringOr(root, L"dockTintStyle", L"");
        if (tint == L"ice_crystal" || tint == L"auto" || tint == L"frost_white" ||
            tint == L"ocean_cyan" || tint == L"rose_quartz" || tint == L"obsidian_dark") {
            accept(next.dockTintStyle, tint);
        }
    }
    if (root.HasKey(L"indicatorStyle")) {
        const std::wstring ind = ReadStringOr(root, L"indicatorStyle", L"");
        if (ind == L"dot" || ind == L"pill" || ind == L"none") accept(next.indicatorStyle, ind);
    }
    readFlag(L"useMacSystemIcons", next.useMacSystemIcons);
    readFlag(L"enableIconReflections", next.enableIconReflections);
    readFlag(L"useAppleFont", next.useAppleFont);

    if (root.HasKey(L"dockPosition")) {
        const std::wstring pos = ReadStringOr(root, L"dockPosition", L"");
        if (pos == L"bottom" || pos == L"top" || pos == L"left" || pos == L"right") accept(next.dockPosition, pos);
    }
    if (root.HasKey(L"dockMonitorMode")) {
        const auto mode = ReadStringOr(root, L"dockMonitorMode", L"");
        if (multi_monitor_logic::NormalizeDockMonitorMode(mode, false) == mode) accept(next.dockMonitorMode, mode);
    }
    readFlag(L"dockPerMonitorApps", next.dockPerMonitorApps);
    if (root.HasKey(L"taskbarMode")) {
        const std::wstring tb = ReadStringOr(root, L"taskbarMode", L"");
        if (tb == L"keep" || tb == L"hide" || tb == L"appbar") accept(next.taskbarMode, tb);
    }
    readFlag(L"dockReserveWorkArea", next.dockReserveWorkArea);
    readFlag(L"smartHide", next.smartHide);
    readFlag(L"alwaysAutoHide", next.alwaysAutoHide);
    const auto changedBeforeHide = result.changed;
    readFlag(L"hideOnMaximized", next.hideOnMaximized);
    readFlag(L"dockHideOnMaximized", next.dockHideOnMaximized);
    if (result.changed != changedBeforeHide && next.dockHideOnMaximized && next.hideOnMaximized) {
        // A partial preset can explicitly select either side of the pair.
        // Do not let an omitted / invalid field overrule that selection.
        // Keep the normal load rule (Dock wins) for two explicit true flags.
        if (hasType(L"hideOnMaximized",JsonType::Boolean) &&
            !hasType(L"dockHideOnMaximized",JsonType::Boolean))
            next.dockHideOnMaximized = false;
        else
            next.hideOnMaximized = false;
        result.changed = changedBeforeHide + (next.hideOnMaximized != ioTarget.hideOnMaximized) +
                         (next.dockHideOnMaximized != ioTarget.dockHideOnMaximized);
    }
    readFlag(L"hideOnFullscreen", next.hideOnFullscreen);

    readFlag(L"showLaunchpadIcon", next.showLaunchpadIcon);
    readFlag(L"showDockMusic", next.showDockMusic);
    if (root.HasKey(L"musicSkin")) {
        const std::wstring ms = ReadStringOr(root, L"musicSkin", L"");
        if (ms == L"frosted_glass" || ms == L"obsidian" || ms == L"album_tint" ||
            ms == L"aurora" || ms == L"minimal_icon") {
            accept(next.musicSkin, ms);
        }
    }
    if (root.HasKey(L"musicAccent")) {
        const std::wstring ma = ReadStringOr(root, L"musicAccent", L"");
        if (ma == L"cyan" || ma == L"emerald" || ma == L"pink" || ma == L"gold" || ma == L"white") {
            accept(next.musicAccent, ma);
        }
    }
    if (root.HasKey(L"musicSizeMode")) {
        const std::wstring msz = ReadStringOr(root, L"musicSizeMode", L"");
        if (msz == L"compact" || msz == L"standard" || msz == L"wide") accept(next.musicSizeMode, msz);
    }
    readFlag(L"musicShowLyrics", next.musicShowLyrics);
    readFlag(L"musicShowEqualizer", next.musicShowEqualizer);
    readFlag(L"showDockIPhoneMirror", next.showDockIPhoneMirror);
    readFlag(L"showDockTray", next.showDockTray);
    readFlag(L"showDockPower", next.showDockPower);
    readFlag(L"showDockClock", next.showDockClock);
    readFlag(L"showRecycleBin", next.showRecycleBin);
    readFlag(L"showDownloadsStack", next.showDownloadsStack);
    if (root.HasKey(L"rightModules")) {
        const auto val = root.Lookup(L"rightModules");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            std::vector<std::wstring> parsed;
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() != winrt::Windows::Data::Json::JsonValueType::String) continue;
                const std::wstring id(elem.GetString());
                if ((id == L"music" || id == L"iphone" || id == L"downloads" || id == L"tray" ||
                     id == L"power" || id == L"clock" || id == L"trash") &&
                    std::find(parsed.begin(), parsed.end(), id) == parsed.end()) {
                    parsed.push_back(id);
                }
            }
            if (!parsed.empty() || val.GetArray().Size() == 0) {
                for (const auto* defId : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
                    if (std::find(parsed.begin(), parsed.end(), defId) == parsed.end()) parsed.push_back(defId);
                }
                accept(next.rightModules, std::move(parsed));
            }
        }
    }
    readFlag(L"showRunningUnpinned", next.showRunningUnpinned);
    readFlag(L"enableBounce", next.enableBounce);
    readFlag(L"attentionBounce", next.attentionBounce);
    readFlag(L"enableTooltip", next.enableTooltip);
    readFlag(L"enableWindowPreview", next.enableWindowPreview);
    readFlag(L"enableMinimizeAnim", next.enableMinimizeAnim);
    readFlag(L"enableRestoreAnim", next.enableRestoreAnim);
    readFlag(L"minimizeToAppIcon", next.minimizeToAppIcon);
    readNumber(L"genieDurationSec", next.genieDurationSec, 0.20f, 1.20f);

    readFlag(L"menuBarEnabled", next.menuBarEnabled);
    readFlag(L"menuBarAutoHide", next.menuBarAutoHide);
    readFlag(L"menuBarReserveTop", next.menuBarReserveTop);
    if (root.HasKey(L"menuBarStyle")) {
        const std::wstring st = ReadStringOr(root, L"menuBarStyle", L"");
        if (st == L"adaptive" || st == L"transparent" || st == L"glass") accept(next.menuBarStyle, st);
    }
    readNumber(L"menuBarOpacity", next.menuBarOpacity, 0.00f, 0.85f);
    readNumber(L"menuBarBlurRadius", next.menuBarBlurRadius, 0.0f, 48.0f);
    if (root.HasKey(L"menuBarTextColorMode")) {
        const std::wstring tm = ReadStringOr(root, L"menuBarTextColorMode", L"");
        if (tm == L"auto" || tm == L"dark" || tm == L"light" || tm == L"custom") {
            accept(next.menuBarTextColorMode, tm);
        }
    }
    if (root.HasKey(L"menuBarCustomTextColor")) {
        const std::wstring tc = ReadStringOr(root, L"menuBarCustomTextColor", L"");
        if (tc.size() == 7 && tc[0] == L'#' && tc.find_first_not_of(L"0123456789ABCDEFabcdef", 1) == std::wstring::npos)
            accept(next.menuBarCustomTextColor, tc);
    }
    readNumber(L"menuBarBorderOpacity", next.menuBarBorderOpacity, 0.0f, 1.0f);
    readNumber(L"menuBarScale", next.menuBarScale, 0.80f, 1.45f);
    if (root.HasKey(L"menuBarPosition")) {
        const std::wstring mp = ReadStringOr(root, L"menuBarPosition", L"");
        if (mp == L"top" || mp == L"left" || mp == L"right") accept(next.menuBarPosition, mp);
    }
    readFlag(L"menuBarTrayCollapsed", next.menuBarTrayCollapsed);
    if (root.HasKey(L"menuBarHiddenItems")) {
        const auto val = root.Lookup(L"menuBarHiddenItems");
        if (val.ValueType() == winrt::Windows::Data::Json::JsonValueType::Array) {
            std::vector<std::wstring> hidden;
            for (const auto& elem : val.GetArray()) {
                if (elem.ValueType() == winrt::Windows::Data::Json::JsonValueType::String) {
                    const std::wstring k(elem.GetString());
                    if (!k.empty() && k.size() <= 32) hidden.push_back(k);
                }
            }
            if (!hidden.empty() || val.GetArray().Size() == 0) accept(next.menuBarHiddenItems, std::move(hidden));
        }
    }
    if (hasType(L"menuBarClockDateStyle", JsonType::String)) {
        const auto value = ReadStringOr(root, L"menuBarClockDateStyle", L"");
        if (menu_clock::NormalizeDateStyle(value) == value) accept(next.menuBarClockDateStyle, value);
    }
    if (hasType(L"menuBarClockWeekdayStyle", JsonType::String)) {
        const auto value = ReadStringOr(root, L"menuBarClockWeekdayStyle", L"");
        if (menu_clock::NormalizeWeekdayStyle(value) == value) accept(next.menuBarClockWeekdayStyle, value);
    }
    readFlag(L"menuBarClockUse24Hour", next.menuBarClockUse24Hour);
    if (hasType(L"menuBarClockAmPmStyle", JsonType::String)) {
        const auto value = ReadStringOr(root, L"menuBarClockAmPmStyle", L"");
        if (menu_clock::NormalizeAmPmStyle(value) == value) accept(next.menuBarClockAmPmStyle, value);
    }
    readFlag(L"menuBarClockShowSeconds", next.menuBarClockShowSeconds);
    if (hasType(L"menuBarClockCustomFormat", JsonType::String)) {
        const auto value = ReadStringOr(root, L"menuBarClockCustomFormat", L"");
        accept(next.menuBarClockCustomFormat, menu_clock::SanitizeCustomClockFormat(value));
    }
    readFlag(L"showNotificationBanners", next.showNotificationBanners);
    readFlag(L"suppressNativeToast", next.suppressNativeToast);
    readFlag(L"relocateThirdPartyPopups", next.relocateThirdPartyPopups);

    readFlag(L"stageManagerEnabled", next.stageManagerEnabled);
    readFlag(L"stageManagerAutoHide", next.stageManagerAutoHide);
    if (hasType(L"stageManagerMaxGroups", JsonType::Number)) {
        const double n = root.Lookup(L"stageManagerMaxGroups").GetNumber();
        if (std::isfinite(n) && n >= INT_MIN && n <= INT_MAX)
            accept(next.stageManagerMaxGroups, std::clamp(static_cast<int>(std::lround(n)), 3, 7));
    }
    readFlag(L"desktopWidgetsEnabled", next.desktopWidgetsEnabled);
    readFlag(L"widgetTransparent", next.widgetTransparent);
    readNumber(L"widgetOpacity", next.widgetOpacity, 0.00f, 0.85f);
    readFlag(L"launchpadWindowed", next.launchpadWindowed);
    readFlag(L"launchpadDualPane", next.launchpadDualPane);
    readFlag(L"launchpadHideAppNames", next.launchpadHideAppNames);
    if (root.HasKey(L"launchpadGlassStyle")) {
        const std::wstring gs = ReadStringOr(root, L"launchpadGlassStyle", L"");
        if (gs == L"ios26_clear" || gs == L"zero_pure" || gs == L"aurora_prism" ||
            gs == L"frosted_silk" || gs == L"sync_dock") {
            accept(next.launchpadGlassStyle, gs);
        }
    }
    readNumber(L"launchpadGlassOpacity", next.launchpadGlassOpacity, 0.00f, 0.92f);
    readNumber(L"launchpadBlurRadius", next.launchpadBlurRadius, 0.0f, 44.0f);

    if (stats) *stats = result;
    if (!result.accepted) {
        outError = L"没有可用的主题或布局设置，请检查字段名称、类型和取值。";
        return false;
    }
    ioTarget = std::move(next);
    return true;
}

bool DockConfig::ImportSanitizedFromFile(const std::wstring& filePath, DockConfig& ioTarget, std::wstring& outError,
                                     PresetImportStats* stats) {
    if (stats) *stats = {};
    outError.clear();
    if (filePath.empty()) {
        outError = L"导入文件路径为空";
        return false;
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(std::filesystem::path(filePath), ec);
    if (ec || sz == 0 || sz > 4ULL * 1024 * 1024) {
        outError = L"预设文件不存在、为空或体积超出安全限制（4 MB）";
        return false;
    }
    std::ifstream ifs(std::filesystem::path(filePath), std::ios::binary);
    if (!ifs.is_open()) {
        outError = L"无法打开所选预设文件";
        return false;
    }
    std::string raw(static_cast<size_t>(sz), '\0');
    if (!ifs.read(raw.data(), static_cast<std::streamsize>(sz)) ||
        ifs.peek() != std::char_traits<char>::eof() || ifs.bad()) {
        outError = L"预设文件读取失败或内容已变化，请重新选择文件";
        return false;
    }
    return ImportSanitizedJson(raw, ioTarget, outError, stats);
}
