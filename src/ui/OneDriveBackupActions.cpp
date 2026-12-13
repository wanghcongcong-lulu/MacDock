#include "pch.h"
#include "ui/OneDriveBackupActions.h"
#include <roapi.h>

namespace {
constexpr auto Title = L"OneDrive 配置备份";
UINT Pick(HWND owner, const std::vector<std::wstring>& labels) {
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return 0;
    UINT id = 0;
    for (auto text : labels) {
        // Escape menu accelerators and keep metadata on one line.
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == L'&')
                text.insert(i++, 1, L'&');
            else if (text[i] < 32)
                text[i] = L' ';
        }
        AppendMenuW(menu, MF_STRING, ++id, text.c_str());
    }
    POINT p{};
    GetCursorPos(&p);
    // A popup only dismisses correctly when its owner is the foreground window.
    SetForegroundWindow(owner);
    UINT picked =
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, owner, nullptr);
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(menu);
    return picked;
}
std::wstring SelectRoot(HWND owner, bool alwaysChoose) {
    auto roots = OneDriveConfigBackup::DiscoverRoots();
    if (!alwaysChoose && roots.size() == 1)
        return roots.front();
    if (!roots.empty()) {
        auto labels = roots;
        labels.emplace_back(L"选择其他已同步的 OneDrive 文件夹…");
        auto choice = Pick(owner, labels);
        if (!choice)
            return {};
        if (choice <= roots.size())
            return roots[choice - 1];
    }
    winrt::com_ptr<IFileOpenDialog> picker;
    if (FAILED(
            CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(picker.put()))))
        return {};
    FILEOPENDIALOGOPTIONS flags{};
    picker->GetOptions(&flags);
    picker->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT);
    picker->SetTitle(L"选择 OneDrive 客户端已同步的根文件夹");
    if (FAILED(picker->Show(owner)))
        return {};
    winrt::com_ptr<IShellItem> item;
    PWSTR raw = nullptr;
    if (FAILED(picker->GetResult(item.put())) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)))
        return {};
    std::wstring result(raw);
    CoTaskMemFree(raw);
    return result;
}
}  // namespace

// The reader is detached; it owns its share of the result and posts to a window
// that may already be gone, which PostMessageW tolerates.
OneDriveBackupActions::~OneDriveBackupActions() = default;
void OneDriveBackupActions::Start(HWND target) {
    m_target = target;
    m_backup.Start();
}
HWND OneDriveBackupActions::Owner(HWND owner) const {
    return (owner && IsWindow(owner)) ? owner : m_target;
}
void OneDriveBackupActions::Configure(HWND owner, bool changeFolder) {
    owner = Owner(owner);
    auto state = State();
    auto root = state.root;
    bool enable = changeFolder ? state.enabled : !state.enabled;
    if (changeFolder || (enable && root.empty())) {
        root = SelectRoot(owner, changeFolder);
        if (root.empty())
            return;
    }
    if (enable) {
        auto text = L"将自动备份到：\n" + root +
                    L"\\MacDock\\Backups\n\n包含固定应用、布局、账号设置及便笺，不含 API "
                    L"Key、邮箱授权码或外部文件。是否启用？";
        if (MessageBoxW(owner, text.c_str(), Title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES)
            return;
    }
    std::wstring error;
    if (!m_backup.Configure(enable, root, error))
        MessageBoxW(owner, error.c_str(), Title, MB_OK | MB_ICONWARNING);
}
void OneDriveBackupActions::ReadAsync(std::function<void(Result&)> job) {
    auto pending = std::make_shared<Pending>();
    m_pending = pending;
    const auto target = m_target;
    std::thread([pending, target, job = std::move(job)] {
        const HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        try {
            if (SUCCEEDED(hr))
                job(pending->result);
            else
                pending->result.error = L"无法初始化备份读取线程。";
        } catch (...) {
            pending->result.error = L"读取备份失败，请检查 OneDrive 连接。";
        }
        if (SUCCEEDED(hr))
            RoUninitialize();
        pending->done.store(true, std::memory_order_release);
        PostMessageW(target, ReadyMessage, 0, 0);
    }).detach();
}
void OneDriveBackupActions::Browse(HWND owner) {
    owner = Owner(owner);
    if (m_pending) {
        MessageBoxW(owner, L"正在读取 OneDrive 备份，请稍候。", Title, MB_OK);
        return;
    }
    auto root = State().root;
    if (root.empty())
        root = SelectRoot(owner, false);
    if (root.empty())
        return;
    ReadAsync([root](Result& r) { r.entries = OneDriveConfigBackup::List(root, r.error); });
}
void OneDriveBackupActions::OnReady(HWND owner, const std::function<void(const std::string&)>& restore) {
    if (!m_pending || !m_pending->done.load(std::memory_order_acquire))
        return;
    auto result = std::move(m_pending->result);
    m_pending.reset();
    // The settings window may have closed while the read was running.
    owner = Owner(owner);
    if (!result.error.empty())
        MessageBoxW(owner, result.error.c_str(), Title, MB_OK | MB_ICONWARNING);
    else if (!result.entries.empty()) {
        std::vector<std::wstring> labels;
        for (auto& e : result.entries) labels.push_back(e.device + L"   " + OneDriveConfigBackup::DisplayTime(e.time));
        const auto choice = Pick(owner, labels);
        if (choice && choice <= result.entries.size()) {
            auto selected = result.entries[choice - 1];
            ReadAsync([selected](Result& r) {
                r.selected = selected;
                OneDriveConfigBackup::ReadSelection(selected, r.bytes, r.error);
            });
        }
    } else if (!result.bytes.empty()) {
        auto text = L"恢复来自「" + result.selected.device + L"」的备份？\n备份时间：" +
                    OneDriveConfigBackup::DisplayTime(result.selected.time) +
                    L"\n\n此操作将替换本机设置并立即生效。当前配置会先保存在本机；其他电脑上的应用、壁纸和图标"
                    L"路径可能需要重选。仅恢复你信任的设备备份。";
        if (MessageBoxW(owner, text.c_str(), Title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES)
            restore(result.bytes);
    }
}
