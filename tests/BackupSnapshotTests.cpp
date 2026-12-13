#include "pch.h"
#include "app/BackupSnapshot.h"
#include "app/Config.h"
#include "core/StringUtil.h"
#include <iostream>

namespace fs = std::filesystem;
using namespace winrt::Windows::Data::Json;
namespace BS = BackupSnapshot;

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

struct TempDir {
    fs::path path = fs::temp_directory_path() / (L"MacDock-snapshot-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    TempDir() {
        CHECK(fs::create_directory(path));
        CHECK(SetEnvironmentVariableW(L"MACDOCK_DATA_DIR", path.c_str()));
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

void Write(const fs::path& path, const std::string& data) {
    std::ofstream stream(path, std::ios::binary);
    stream.exceptions(std::ios::failbit | std::ios::badbit);
    stream.write(data.data(), data.size());
    stream.close();
}

std::string Read(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    CHECK(stream.is_open());
    return {std::istreambuf_iterator<char>(stream), {}};
}

void TestSnapshot(const fs::path& dir) {
    const fs::path source = dir / L"source.json", selected = dir / L"selected.json";
    const fs::path live = DockConfig::ConfigPath();
    const fs::path rollback = live.wstring() + L".pre-restore.bak";
    const std::string remote = R"({"configVersion":11,"iconSize":72,"quickNote":"跨设备 note","pinned":[],
       "aiProviders":[{"id":"p","endpoint":"https://svc/Case","apiKey":"foreign-key"}],
       "emailAddress":"old@example.test","emailAuthCode":"foreign-legacy",
       "emailAccounts":[{"id":"a","address":"me@example.test","imapHost":"mail.example.test","imapPort":993,"authCode":"dpapi:foreign"}]})";
    const std::string local = R"({"configVersion":11,"iconSize":40,"pinned":[],
       "aiProviders":[{"id":"p","endpoint":"https://svc/Case","apiKey":"local-key"}],
       "emailAddress":"old@example.test","emailAuthCode":"local-legacy",
       "emailAccounts":[{"id":"a","address":"me@example.test","imapHost":"mail.example.test","imapPort":993,"authCode":"local-mail"}]})";
    Write(source, remote);
    Write(live, local);
    BS::Info metadata{L"设备 A", L"2026-12-13T09:00:00Z"}, inspected;
    std::string bytes, content, otherBytes, otherContent;
    std::wstring error;
    CHECK(BS::Export(source, metadata, bytes, content, error));
    for (const auto* secret : {"foreign-key", "foreign-legacy", "dpapi:foreign"}) {
        CHECK(bytes.find(secret) == std::string::npos && content.find(secret) == std::string::npos);
    }
    CHECK(BS::Export(source, {L"B", L"2026-12-14T00:00:00Z"}, otherBytes, otherContent, error));
    CHECK(otherContent == content && otherBytes != bytes);
    Write(selected, bytes);
    CHECK(BS::Inspect(selected, inspected, error));
    CHECK(inspected.device == metadata.device && inspected.time == metadata.time);
    CHECK(BS::InspectBytes(bytes, inspected, error));
    Write(selected, "changed after confirmation");
    CHECK(Read(live) == local && !fs::exists(rollback));

    DockConfig result;
    auto envelope = JsonObject::Parse(Str::FromUtf8(bytes));
    auto body = envelope.GetNamedObject(L"config");
    auto provider = body.GetNamedArray(L"aiProviders").GetObjectAt(0);
    auto account = body.GetNamedArray(L"emailAccounts").GetObjectAt(0);
    auto foreign = JsonValue::CreateStringValue(L"foreign-injected");
    provider.Insert(L"apiKey", foreign);
    body.Insert(L"emailAuthCode", foreign);
    account.Insert(L"authCode", foreign);
    CHECK(BS::RestoreBytes(Str::ToUtf8(envelope.Stringify()), result, error));
    CHECK(result.iconSize == 72 && result.quickNote == L"跨设备 note" && result.pinned.empty());
    CHECK(result.aiProviders.at(0).apiKey == L"local-key");
    CHECK(result.emailAuthCode == L"local-legacy" && result.emailAccounts.at(0).authCode == L"local-mail");
    CHECK(Read(live).find("local-key") == std::string::npos && Read(live).find("foreign-injected") == std::string::npos);
    CHECK(Read(rollback) == local);
    CHECK(DockConfig::LoadOrCreateDefault().emailAccounts.at(0).authCode == L"local-mail");
    CHECK(result.Save() && Read(rollback) == local);

    auto verifyNoTransfer = [&](const wchar_t* key, JsonObject object, const IJsonValue& changed, int expectedCleared) {
        const auto original = object.Lookup(key);
        object.Insert(key, changed);
        Write(live, local);
        Write(selected, Str::ToUtf8(envelope.Stringify()));
        CHECK(BS::Restore(selected, result, error));
        CHECK(result.aiProviders.at(0).apiKey == (expectedCleared == 0 ? L"" : L"local-key"));
        CHECK(result.emailAccounts.at(0).authCode == (expectedCleared == 1 ? L"" : L"local-mail"));
        CHECK(result.emailAuthCode == (expectedCleared == 2 ? L"" : L"local-legacy"));
        object.Insert(key, original);
    };
    verifyNoTransfer(L"endpoint", provider, JsonValue::CreateStringValue(L"https://svc/case"), 0);
    verifyNoTransfer(L"id", provider, JsonValue::CreateStringValue(L"other"), 0);
    verifyNoTransfer(L"address", account, JsonValue::CreateStringValue(L"other@example.test"), 1);
    verifyNoTransfer(L"imapHost", account, JsonValue::CreateStringValue(L"other.example.test"), 1);
    verifyNoTransfer(L"imapPort", account, JsonValue::CreateNumberValue(143), 1);
    verifyNoTransfer(L"emailAddress", body, JsonValue::CreateStringValue(L"new@example.test"), 2);

    Write(live, local);
    result.quickNote = L"sentinel";
    auto invalid = [&](const std::string& data) {
        CHECK(!BS::InspectBytes(data, inspected, error) && !error.empty());
        CHECK(!BS::RestoreBytes(data, result, error) && !error.empty());
        CHECK(Read(live) == local && result.quickNote == L"sentinel");
    };
    invalid("{}");
    invalid(bytes.substr(0, bytes.size() / 2));
    invalid(std::string(16 * 1024 * 1024, ' ') + bytes);
    auto invalidField = [&](JsonObject object, const wchar_t* key, const IJsonValue& value) {
        auto original = object.Lookup(key);
        object.Insert(key, value);
        invalid(Str::ToUtf8(envelope.Stringify()));
        object.Insert(key, original);
    };
    invalidField(envelope, L"version", JsonValue::CreateNumberValue(2));
    invalidField(envelope, L"config", JsonObject{});
    invalidField(body, L"configVersion", JsonValue::CreateNumberValue(999));
    invalidField(body, L"iconSize", foreign);
    invalidField(body, L"pinned", foreign);
    invalidField(account, L"imapPort", foreign);
    invalidField(account, L"imapPort", JsonValue::CreateNumberValue(65536));
    JsonArray brokenPins;
    brokenPins.Append(JsonObject{});
    invalidField(body, L"pinned", brokenPins);
    body.Insert(L"panelWidgetsVersion", JsonValue::CreateNumberValue(2));
    invalid(Str::ToUtf8(envelope.Stringify()));
    body.Remove(L"panelWidgetsVersion");
    invalid(bytes + "trailing data");
    invalid(bytes.substr(0, 1) + "\xff" + bytes.substr(1));

    fs::remove(rollback);
    CHECK(fs::create_directory(rollback));
    CHECK(!BS::RestoreBytes(bytes, result, error) && !error.empty());
    CHECK(Read(live) == local && result.quickNote == L"sentinel");
    fs::remove(rollback);
    winrt::handle held(CreateFileW(live.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    CHECK(held);
    CHECK(!BS::RestoreBytes(bytes, result, error) && !error.empty());
    CHECK(Read(live) == local && result.quickNote == L"sentinel");
}

// Preserved DPAPI ciphertext fields must never travel, in either direction.
void TestRawCiphertextNeverTravels(const fs::path& dir) {
    const fs::path source = dir / L"raw.json";
    const fs::path live = DockConfig::ConfigPath();
    Write(source, R"({"configVersion":11,"iconSize":60,"pinned":[],
       "aiProviders":[{"id":"p","endpoint":"https://svc","apiKey":"","apiKeyRawDpapi":"dpapi:raw-provider"}],
       "emailAccounts":[{"id":"a","address":"me@example.test","imapHost":"mail.example.test","imapPort":993,
                         "authCode":"","authCodeRawDpapi":"dpapi:raw-mail"}],
       "emailAuthCodeRawDpapi":"dpapi:raw-legacy"})");
    std::string bytes, content;
    std::wstring error;
    CHECK(BS::Export(source, {L"设备 C", L"2026-12-13T10:00:00Z"}, bytes, content, error));
    for (const auto* secret : {"raw-provider", "raw-mail", "raw-legacy"})
        CHECK(bytes.find(secret) == std::string::npos && content.find(secret) == std::string::npos);

    auto envelope = JsonObject::Parse(Str::FromUtf8(bytes));
    auto body = envelope.GetNamedObject(L"config");
    auto injected = JsonValue::CreateStringValue(L"dpapi:raw-injected");
    body.GetNamedArray(L"aiProviders").GetObjectAt(0).Insert(L"apiKeyRawDpapi", injected);
    body.GetNamedArray(L"emailAccounts").GetObjectAt(0).Insert(L"authCodeRawDpapi", injected);
    body.Insert(L"emailAuthCodeRawDpapi", injected);
    Write(live, R"({"configVersion":11,"iconSize":40,"pinned":[]})");
    DockConfig result;
    CHECK(BS::RestoreBytes(Str::ToUtf8(envelope.Stringify()), result, error));
    CHECK(Read(live).find("raw-injected") == std::string::npos);
    CHECK(result.aiProviders.at(0).apiKeyRawDpapi.empty() && result.emailAccounts.at(0).authCodeRawDpapi.empty());
    CHECK(result.emailAuthCodeRawDpapi.empty());
}

// Restoring twice must not lose the configuration the device had before any restore.
void TestFirstRollbackSurvivesRepeatedRestore(const fs::path& dir) {
    const fs::path source = dir / L"history.json";
    const fs::path live = DockConfig::ConfigPath();
    const fs::path rollback = live.wstring() + L".pre-restore.bak";
    const fs::path first = live.wstring() + L".pre-restore.first.bak";
    std::error_code ec;
    fs::remove(rollback, ec);
    fs::remove(first, ec);
    Write(source, R"({"configVersion":11,"iconSize":64,"pinned":[]})");
    std::string bytes, content;
    std::wstring error;
    CHECK(BS::Export(source, {L"设备 D", L"2026-12-13T11:00:00Z"}, bytes, content, error));
    const std::string original = R"({"configVersion":11,"iconSize":40,"quickNote":"original","pinned":[]})";
    Write(live, original);
    DockConfig result;
    CHECK(BS::RestoreBytes(bytes, result, error));
    CHECK(Read(first) == original && Read(rollback) == original);
    const auto afterFirstRestore = Read(live);
    CHECK(BS::RestoreBytes(bytes, result, error));
    CHECK(Read(first) == original && Read(rollback) == afterFirstRestore);
}

// A hand-edited local config that the app still loads leniently must not block export or restore.
void TestLenientLocalConfig(const fs::path& dir) {
    const fs::path source = dir / L"lenient.json";
    const fs::path live = DockConfig::ConfigPath();
    // No "pinned", wrong-typed iconSize and IMAP port: normal loading falls back to defaults for these.
    const std::string handEdited = R"({"configVersion":11,"iconSize":"big","quickNote":"手改",
       "aiProviders":[{"id":"p","endpoint":"https://svc","apiKey":"local-key"}],
       "emailAccounts":[{"id":"a","address":"me@example.test","imapHost":"mail.example.test","imapPort":"x","authCode":"local-mail"}]})";
    Write(source, handEdited);
    std::string bytes, content;
    std::wstring error;
    BS::Info info;
    CHECK(BS::Export(source, {L"设备 E", L"2026-12-13T12:00:00Z"}, bytes, content, error));
    CHECK(BS::InspectBytes(bytes, info, error));
    for (const auto* secret : {"local-key", "local-mail"})
        CHECK(bytes.find(secret) == std::string::npos && content.find(secret) == std::string::npos);
    Write(live, handEdited);
    DockConfig result;
    CHECK(BS::RestoreBytes(bytes, result, error));
    CHECK(result.quickNote == L"手改" && result.aiProviders.at(0).apiKey == L"local-key");
}

// Restore writes this build's own format; keys only the other device knows are not carried over.
void TestRestoreWritesNativeFormat(const fs::path& dir) {
    const fs::path source = dir / L"native.json";
    const fs::path live = DockConfig::ConfigPath();
    Write(source, R"({"configVersion":11,"iconSize":70,"pinned":[],"futureOnlySetting":"x"})");
    std::string bytes, content;
    std::wstring error;
    CHECK(BS::Export(source, {L"设备 F", L"2026-12-13T13:00:00Z"}, bytes, content, error));
    CHECK(content.find("futureOnlySetting") == std::string::npos);
    auto envelope = JsonObject::Parse(Str::FromUtf8(bytes));
    envelope.GetNamedObject(L"config").Insert(L"futureOnlySetting", JsonValue::CreateStringValue(L"x"));
    Write(live, R"({"configVersion":11,"iconSize":40,"pinned":[]})");
    DockConfig result;
    CHECK(BS::RestoreBytes(Str::ToUtf8(envelope.Stringify()), result, error));
    const auto written = JsonObject::Parse(Str::FromUtf8(Read(live)));
    CHECK(!written.HasKey(L"futureOnlySetting"));
    CHECK(written.GetNamedNumber(L"iconSize") == 70 && written.HasKey(L"magnification"));
}

// A snapshot from another install directory must point the Dynamic Island item at this install at once.
void TestRestoreHealsBundledIslandPath() {
    wchar_t exe[MAX_PATH * 2]{};
    CHECK(GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe)) > 0);
    const fs::path stubDir = fs::path(exe).parent_path() / L"tools" / L"DynamicIsland";
    const fs::path stub = stubDir / L"MacDockIsland.exe";
    const bool created = !fs::exists(stub);
    struct Cleanup {
        bool active;
        fs::path stub;
        ~Cleanup() {
            if (!active) return;
            std::error_code ec;
            fs::remove(stub, ec);
            fs::remove(stub.parent_path(), ec);
            fs::remove(stub.parent_path().parent_path(), ec);
        }
    } cleanup{created, stub};
    if (created) {
        fs::create_directories(stubDir);
        Write(stub, "stub");
    }
    const std::wstring expected = Str::ResolveBundledPath(L"tools\\DynamicIsland\\MacDockIsland.exe");
    CHECK(!expected.empty() && fs::equivalent(expected, stub));

    const fs::path live = DockConfig::ConfigPath();
    Write(live, R"({"configVersion":11,"iconSize":40,"pinned":[]})");
    std::string bytes, content;
    std::wstring error;
    CHECK(BS::Export(live, {L"设备 G", L"2026-12-13T14:00:00Z"}, bytes, content, error));
    auto envelope = JsonObject::Parse(Str::FromUtf8(bytes));
    JsonObject island;
    island.Insert(L"name", JsonValue::CreateStringValue(L"灵动岛"));
    island.Insert(L"target", JsonValue::CreateStringValue(L"Z:\\OtherInstall\\tools\\DynamicIsland\\MacDockIsland.exe"));
    JsonArray pins;
    pins.Append(island);
    envelope.GetNamedObject(L"config").Insert(L"pinned", pins);
    DockConfig result;
    CHECK(BS::RestoreBytes(Str::ToUtf8(envelope.Stringify()), result, error));
    CHECK(result.pinned.size() == 1 && result.pinned[0].target == expected);
    const auto written = JsonObject::Parse(Str::FromUtf8(Read(live)));
    CHECK(written.GetNamedArray(L"pinned").GetObjectAt(0).GetNamedString(L"target") == expected);
}
}

int main() {
    try {
        winrt::init_apartment();
        TempDir dir;
        TestSnapshot(dir.path);
        TestRawCiphertextNeverTravels(dir.path);
        TestFirstRollbackSurvivesRepeatedRestore(dir.path);
        int failed = 0;
        auto run = [&](const char* name, auto&& test) {
            try {
                test();
            } catch (const std::exception& e) {
                ++failed;
                std::cerr << name << ": " << e.what() << '\n';
            }
        };
        run("TestLenientLocalConfig", [&] { TestLenientLocalConfig(dir.path); });
        run("TestRestoreWritesNativeFormat", [&] { TestRestoreWritesNativeFormat(dir.path); });
        run("TestRestoreHealsBundledIslandPath", [] { TestRestoreHealsBundledIslandPath(); });
        if (failed) return 1;
        std::cout << "BackupSnapshotTests passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
