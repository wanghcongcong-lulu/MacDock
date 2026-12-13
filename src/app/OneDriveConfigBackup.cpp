#include "pch.h"
#include "app/OneDriveConfigBackup.h"
#include "app/BackupSnapshot.h"
#include "app/Config.h"
#include "core/StringUtil.h"
#include <chrono>
#include <roapi.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
namespace {
fs::path PrefPath() { return fs::path(Str::LocalDataDir()) / L"onedrive-backup.local.json"; }
fs::path BackupFolder(const std::wstring& root) { return fs::path(root) / L"MacDock" / L"Backups"; }
bool ValidId(const std::wstring& id) {
    if (id.size() != 38 || id.front() != L'{' || id.back() != L'}')
        return false;
    GUID parsed{};
    return SUCCEEDED(IIDFromString(id.c_str(), &parsed));
}
std::wstring NewId() {
    GUID id{};
    wchar_t buffer[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, buffer, 40))
        return {};
    return buffer;
}
std::wstring Timestamp() {
    SYSTEMTIME t{};
    GetSystemTime(&t);
    wchar_t out[32]{};
    swprintf_s(out, L"%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond);
    return out;
}
bool BoundedRead(const fs::path& file, size_t limit, std::string& out) {
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    if (!f)
        return false;
    const auto size = f.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(limit))
        return false;
    std::string buf(static_cast<size_t>(size), '\0');
    f.seekg(0);
    if (!f.read(buf.data(), size) || f.peek() != std::char_traits<char>::eof())
        return false;
    out = std::move(buf);
    return true;
}
// A failed replace must never truncate the last good snapshot.
struct PendingFile {
    fs::path path;
    ~PendingFile() {
        if (!path.empty())
            DeleteFileW(path.c_str());
    }
    bool Write(const fs::path& destination, const std::string& bytes) {
        auto id = NewId();
        if (id.empty())
            return false;
        path = destination.wstring() + L"." + id + L".tmp";
        if (bytes.size() > MAXDWORD)
            return false;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        DWORD written = 0;
        // Flush before the replace so a power loss cannot leave an empty snapshot.
        const bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                        written == bytes.size() && FlushFileBuffers(h);
        CloseHandle(h);
        return ok;
    }
    bool Publish(const fs::path& destination) {
        if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return false;
        path.clear();
        return true;
    }
};
}  // namespace

OneDriveConfigBackup::~OneDriveConfigBackup() {
    {
        std::lock_guard lk(m_mutex);
        m_stop = true;
    }
    m_changed.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}
void OneDriveConfigBackup::Start() {
    std::lock_guard lk(m_mutex);
    if (m_thread.joinable())
        return;
    try {
        std::string raw;
        if (BoundedRead(PrefPath(), 128 * 1024, raw)) {
            auto j = JsonObject::Parse(Str::FromUtf8(raw));
            auto id = std::wstring(j.GetNamedString(L"deviceId"));
            auto root = std::wstring(j.GetNamedString(L"root"));
            if (ValidId(id) && fs::path(root).is_absolute()) {
                m_deviceId = id;
                m_state.root = root;
                m_state.enabled = j.GetNamedBoolean(L"enabled", false);
            }
        }
    } catch (...) {
        m_state = {};
    }
    m_thread = std::thread([this] { Run(); });
}
OneDriveConfigBackup::State OneDriveConfigBackup::GetState() const {
    std::lock_guard lk(m_mutex);
    return m_state;
}
bool OneDriveConfigBackup::Configure(bool enabled, const std::wstring& root, std::wstring& error) {
    try {
        std::error_code ec;
        if (enabled && (!fs::path(root).is_absolute() || !fs::is_directory(root, ec))) {
            error = L"所选 OneDrive 文件夹不存在。";
            return false;
        }
        std::lock_guard publish(m_publishMutex);
        std::lock_guard lk(m_mutex);
        auto id = m_deviceId.empty() ? NewId() : m_deviceId;
        auto path = PrefPath();
        fs::create_directories(path.parent_path());
        JsonObject j;
        j.Insert(L"deviceId", JsonValue::CreateStringValue(id));
        j.Insert(L"root", JsonValue::CreateStringValue(root));
        j.Insert(L"enabled", JsonValue::CreateBooleanValue(enabled));
        PendingFile file;
        if (id.empty() || !file.Write(path, Str::ToUtf8(j.Stringify())) || !file.Publish(path))
            throw std::runtime_error("preferences");
        m_deviceId = id;
        m_state = {enabled, root, enabled ? L"等待写入…" : L"自动备份已关闭"};
        ++m_revision;
        m_changed.notify_all();
        return true;
    } catch (...) {
        error = L"未能保存本机备份设置，请检查目录权限。";
        return false;
    }
}
std::vector<std::wstring> OneDriveConfigBackup::DiscoverRoots() {
    std::vector<std::wstring> result;
    auto add = [&](const std::wstring& s) {
        std::error_code ec;
        if (!fs::path(s).is_absolute() || !fs::is_directory(s, ec))
            return;
        if (std::none_of(result.begin(), result.end(),
                         [&](const auto& v) { return _wcsicmp(v.c_str(), s.c_str()) == 0; }))
            result.push_back(s);
    };
    for (auto var : {L"OneDriveConsumer", L"OneDriveCommercial", L"OneDrive"}) add(Str::EnvVar(var));
    HKEY accounts{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\OneDrive\\Accounts", 0, KEY_READ, &accounts) ==
        ERROR_SUCCESS) {
        for (DWORD i = 0;; ++i) {
            wchar_t name[256]{};
            DWORD len = 256;
            if (RegEnumKeyExW(accounts, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            wchar_t folder[32768]{};
            DWORD bytes = sizeof(folder);
            if (RegGetValueW(accounts, name, L"UserFolder", RRF_RT_REG_SZ, nullptr, folder, &bytes) ==
                ERROR_SUCCESS)
                add(folder);
        }
        RegCloseKey(accounts);
    }
    return result;
}

void OneDriveConfigBackup::Run() {
    using Clock = std::chrono::steady_clock;
    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) {
        std::lock_guard lk(m_mutex);
        m_state.status = L"无法启动后台备份线程";
        return;
    }
    std::wstring computer;
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD n = ARRAYSIZE(name);
    computer = GetComputerNameW(name, &n) ? name : L"Windows";
    const auto config = DockConfig::ConfigPath();
    unsigned long long seen = ~0ULL;
    std::optional<fs::file_time_type> lastStamp;
    std::string lastContent;
    // Debounce restarts on every change but never postpones a backup beyond 30s.
    std::optional<Clock::time_point> firstChange;
    auto due = Clock::time_point::max();
    std::unique_lock lk(m_mutex);
    while (!m_stop) {
        if (!m_state.enabled) {
            m_changed.wait(lk, [&] { return m_stop || m_state.enabled; });
            continue;
        }
        auto rev = m_revision;
        auto root = m_state.root;
        auto id = m_deviceId;
        lk.unlock();
        std::wstring message;
        bool updated = false;
        try {
            auto now = Clock::now();
            std::error_code ec;
            auto stamp = fs::last_write_time(config, ec);
            if (seen != rev) {
                seen = rev;
                lastContent.clear();
                lastStamp.reset();
                firstChange.reset();
                due = now;
            }
            if (!ec && lastStamp && stamp != *lastStamp) {
                if (!firstChange)
                    firstChange = now;
                due = (std::min)(now + 2s, *firstChange + 30s);
            }
            if (!ec)
                lastStamp = stamp;
            if (now >= due) {
                firstChange.reset();
                auto dir = BackupFolder(root);
                auto target = dir / (id + L".json");
                std::string bytes, portable;
                BackupSnapshot::Info info{computer, Timestamp()};
                if (!fs::is_directory(root))
                    message = L"OneDrive 文件夹不可用，将自动重试";
                else if (!BackupSnapshot::Export(config, info, bytes, portable, message)) {
                    if (message.empty())
                        message = L"读取本机配置失败";
                } else if (portable != lastContent || !fs::is_regular_file(target)) {
                    // Do not recreate a removed OneDrive root.
                    fs::create_directory(dir.parent_path());
                    fs::create_directory(dir);
                    PendingFile tmp;
                    if (!tmp.Write(target, bytes))
                        message = L"无法写入 OneDrive 备份，请检查磁盘空间和权限";
                    else {
                        std::lock_guard publish(m_publishMutex);
                        bool current = false;
                        {
                            std::lock_guard guard(m_mutex);
                            current = !m_stop && rev == m_revision && m_state.enabled;
                        }
                        if (current) {
                            if (tmp.Publish(target)) {
                                lastContent = std::move(portable);
                                updated = true;
                                message = L"最近写入：" + DisplayTime(info.time);
                            } else
                                message = L"替换 OneDrive 备份失败，将自动重试";
                        }
                    }
                }
                due = (message.empty() || updated) ? Clock::time_point::max() : now + 10s;
            }
        } catch (...) {
            message = L"备份目录不可用，将自动重试";
            due = Clock::now() + 10s;
        }
        lk.lock();
        if (rev == m_revision && !message.empty())
            m_state.status = std::move(message);
        m_changed.wait_for(lk, 500ms, [&] { return m_stop || rev != m_revision; });
    }
    lk.unlock();
    RoUninitialize();
}
std::vector<OneDriveConfigBackup::Entry> OneDriveConfigBackup::List(const std::wstring& root,
                                                                    std::wstring& error) {
    std::vector<Entry> entries;
    error.clear();
    bool invalid = false;
    try {
        auto folder = BackupFolder(root);
        if (!fs::is_directory(folder)) {
            error = L"此 OneDrive 文件夹中没有 MacDock 备份。";
            return entries;
        }
        for (const auto& item : fs::directory_iterator(folder)) {
            const auto& p = item.path();
            if (p.extension() != L".json" || !ValidId(p.stem().wstring()))
                continue;
            BackupSnapshot::Info info;
            std::wstring why;
            if (BackupSnapshot::Inspect(p.wstring(), info, why))
                entries.push_back({p, info.device, info.time});
            else
                invalid = true;
        }
        std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a.time > b.time; });
        if (entries.empty())
            error = invalid ? L"未找到可读取的有效备份。请确认文件已下载且版本兼容。"
                            : L"此目录还没有 MacDock 备份。";
    } catch (...) {
        error = L"无法读取备份目录，请检查 OneDrive 的连接或下载状态。";
    }
    return entries;
}
bool OneDriveConfigBackup::ReadSelection(const Entry& entry, std::string& bytes, std::wstring& error) {
    BackupSnapshot::Info info;
    if (!BoundedRead(entry.path, BackupSnapshot::MaxSnapshotBytes, bytes) ||
        !BackupSnapshot::InspectBytes(bytes, info, error)) {
        if (error.empty())
            error = L"读取备份失败，请先在 OneDrive 中下载文件。";
        return false;
    }
    if (info.device != entry.device || info.time != entry.time) {
        error = L"备份已更新，请重新选择。";
        return false;
    }
    return true;
}
std::wstring OneDriveConfigBackup::DisplayTime(const std::wstring& utc) {
    SYSTEMTIME u{}, local{};
    wchar_t z = 0;
    if (swscanf_s(utc.c_str(), L"%4hu-%2hu-%2huT%2hu:%2hu:%2hu%c", &u.wYear, &u.wMonth, &u.wDay, &u.wHour,
                  &u.wMinute, &u.wSecond, &z, 1) != 7 ||
        z != L'Z' || !SystemTimeToTzSpecificLocalTime(nullptr, &u, &local))
        return utc;
    wchar_t out[32]{};
    swprintf_s(out, L"%04u-%02u-%02u %02u:%02u:%02u", local.wYear, local.wMonth, local.wDay, local.wHour,
               local.wMinute, local.wSecond);
    return out;
}
