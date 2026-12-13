#include "pch.h"
#include "app/OneDriveConfigBackup.h"
#include "app/Config.h"
#include "core/StringUtil.h"
#include <iostream>

namespace fs = std::filesystem;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
static std::string ReadAll(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static void Check(bool condition, const char* why) {
    if (!condition)
        throw std::runtime_error(why);
}
static bool WaitFor(auto predicate) {
    for (int i = 0; i < 120; ++i) {
        if (predicate())
            return true;
        Sleep(100);
    }
    return false;
}
int main() {
    winrt::init_apartment();
    {
        const auto shown = OneDriveConfigBackup::DisplayTime(L"2026-12-13T09:00:00Z");
        if (shown.find(L'T') != std::wstring::npos || shown.find(L'Z') != std::wstring::npos ||
            OneDriveConfigBackup::DisplayTime(L"not a time") != L"not a time") {
            std::cerr << "DisplayTime must show local time and pass unknown text through\n";
            return 1;
        }
    }
    auto dir = fs::temp_directory_path() / (L"MacDock-backup-test-" + std::to_wstring(GetCurrentProcessId()) +
                                            L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directory(dir);
    try {
        auto root = dir / L"模拟 OneDrive";
        fs::create_directory(root);
        auto local = dir / L"user";
        fs::create_directory(local);
        SetEnvironmentVariableW(L"MACDOCK_DATA_DIR", local.c_str());
        auto cfg = DockConfig::LoadOrCreateDefault();
        fs::path target;
        {
            OneDriveConfigBackup backup;
            backup.Start();
            Check(!backup.GetState().enabled, "must default off");
            std::wstring err;
            Check(!backup.Configure(true, (dir / L"missing").wstring(), err), "must not create a fake root");
            Check(backup.Configure(true, root.wstring(), err), "enable failed");
            Check(WaitFor([&] {
                      auto entries = OneDriveConfigBackup::List(root.wstring(), err);
                      if (entries.empty())
                          return false;
                      target = entries[0].path;
                      return true;
                  }),
                  "initial snapshot missing");
            cfg.quickNote = L"latest note";
            Check(cfg.Save(), "save");
            Check(WaitFor([&] {
                      std::ifstream f(target, std::ios::binary);
                      std::string s{std::istreambuf_iterator<char>(f), {}};
                      return s.find("latest note") != std::string::npos;
                  }),
                  "disk changes not captured");
            auto stamp = fs::last_write_time(target);
            Check(backup.Configure(false, root.wstring(), err), "disable");
            cfg.quickNote = L"after disable";
            Check(cfg.Save(), "save");
            Sleep(2800);
            Check(stamp == fs::last_write_time(target), "wrote after disable");
        }
        {
            OneDriveConfigBackup backup;
            backup.Start();
            Check(!backup.GetState().enabled && backup.GetState().root == root.wstring(),
                  "lost local preferences");
        }
        auto second = dir / L"other device";
        fs::create_directory(second);
        SetEnvironmentVariableW(L"MACDOCK_DATA_DIR", second.c_str());
        (void)DockConfig::LoadOrCreateDefault();
        {
            OneDriveConfigBackup backup;
            backup.Start();
            std::wstring err;
            Check(backup.Configure(true, root.wstring(), err), "other device enable");
            Check(WaitFor([&] { return OneDriveConfigBackup::List(root.wstring(), err).size() == 2; }),
                  "overwrote other device");
        }
        auto third = dir / L"third device";
        auto root3 = dir / L"OneDrive 3";
        fs::create_directory(third);
        fs::create_directory(root3);
        SetEnvironmentVariableW(L"MACDOCK_DATA_DIR", third.c_str());
        auto cfg3 = DockConfig::LoadOrCreateDefault();
        {
            OneDriveConfigBackup backup;
            backup.Start();
            std::wstring err;
            Check(backup.Configure(true, root3.wstring(), err), "third device enable");
            fs::path snap;
            Check(WaitFor([&] {
                      auto entries = OneDriveConfigBackup::List(root3.wstring(), err);
                      if (entries.empty())
                          return false;
                      snap = entries[0].path;
                      return true;
                  }),
                  "third initial snapshot missing");

            // Dynamic Island edits config.json directly instead of calling DockConfig::Save().
            const fs::path live = DockConfig::ConfigPath();
            auto j = JsonObject::Parse(Str::FromUtf8(ReadAll(live)));
            j.Insert(L"quickNote", JsonValue::CreateStringValue(L"island write"));
            const fs::path tmp = live.wstring() + L".island.tmp";
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                const auto bytes = Str::ToUtf8(j.Stringify());
                f.write(bytes.data(), bytes.size());
            }
            Check(MoveFileExW(tmp.c_str(), live.c_str(), MOVEFILE_REPLACE_EXISTING) != 0, "island replace");
            Check(WaitFor([&] { return ReadAll(snap).find("island write") != std::string::npos; }),
                  "direct config writes not captured");

            // A burst of saves inside the debounce window publishes only the final state.
            cfg3 = DockConfig::LoadOrCreateDefault();
            bool sawIntermediate = false;
            for (int i = 0; i < 5; ++i) {
                cfg3.quickNote = L"burst-" + std::to_wstring(i);
                Check(cfg3.Save(), "burst save");
                for (int k = 0; k < 3; ++k) {
                    Sleep(100);
                    const auto s = ReadAll(snap);
                    for (int m = 0; m < 4; ++m)
                        sawIntermediate |= s.find("burst-" + std::to_string(m)) != std::string::npos;
                }
            }
            Check(WaitFor([&] {
                      const auto s = ReadAll(snap);
                      for (int m = 0; m < 4; ++m)
                          sawIntermediate |= s.find("burst-" + std::to_string(m)) != std::string::npos;
                      return s.find("burst-4") != std::string::npos;
                  }),
                  "final burst state not published");
            Check(!sawIntermediate, "published an intermediate burst state");

            // A failed replace keeps the previous snapshot and leaves no temp files behind.
            const auto before = ReadAll(snap);
            Check(SetFileAttributesW(snap.c_str(), FILE_ATTRIBUTE_READONLY) != 0, "mark read-only");
            cfg3.quickNote = L"blocked write";
            Check(cfg3.Save(), "save while snapshot locked");
            Check(WaitFor([&] { return backup.GetState().status.find(L"失败") != std::wstring::npos; }),
                  "replace failure not reported");
            Check(ReadAll(snap) == before, "previous snapshot damaged by failed replace");
            SetFileAttributesW(snap.c_str(), FILE_ATTRIBUTE_NORMAL);
            for (const auto& item : fs::directory_iterator(snap.parent_path()))
                Check(item.path().extension() != L".tmp", "temp file left behind");
            Check(WaitFor([&] { return ReadAll(snap).find("blocked write") != std::string::npos; }),
                  "did not retry after failure");

            // A removed OneDrive root is never recreated, and local saving keeps working.
            fs::remove_all(root3);
            cfg3.quickNote = L"offline save";
            Check(cfg3.Save(), "local save must not depend on OneDrive");
            Check(WaitFor([&] { return backup.GetState().status.find(L"不可用") != std::wstring::npos; }),
                  "missing root not reported");
            Sleep(1000);
            Check(!fs::exists(root3), "recreated a removed OneDrive root");
            Check(DockConfig::LoadOrCreateDefault().quickNote == L"offline save", "local save lost");
        }
        fs::remove_all(dir);
        std::cout << "OneDrive backup integration OK\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        fs::remove_all(dir);
        return 1;
    }
}
