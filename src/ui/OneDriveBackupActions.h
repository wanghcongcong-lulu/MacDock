#pragma once
#include "app/OneDriveConfigBackup.h"
#include <atomic>
#include <functional>
#include <memory>

// Window-thread controller. Background reads may hydrate OneDrive placeholders;
// only the explicitly confirmed bytes are handed to the local restore operation.
class OneDriveBackupActions {
   public:
    static constexpr UINT ReadyMessage = WM_APP + 113;
    ~OneDriveBackupActions();
    void Start(HWND target);
    void Configure(HWND owner, bool changeFolder);
    void Browse(HWND owner);
    void OnReady(HWND owner, const std::function<void(const std::string&)>& restore);
    OneDriveConfigBackup::State State() const { return m_backup.GetState(); }

   private:
    struct Result {
        std::vector<OneDriveConfigBackup::Entry> entries;
        OneDriveConfigBackup::Entry selected;
        std::string bytes;
        std::wstring error;
    };
    // Shared with a detached reader so shutdown never waits on a slow OneDrive read.
    struct Pending {
        std::atomic<bool> done{false};
        Result result;
    };
    void ReadAsync(std::function<void(Result&)> job);
    HWND Owner(HWND owner) const;
    OneDriveConfigBackup m_backup;
    HWND m_target = nullptr;
    std::shared_ptr<Pending> m_pending;
};
