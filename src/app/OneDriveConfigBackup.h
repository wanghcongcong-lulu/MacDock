#pragma once
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Owns only this device's snapshot. OneDrive itself performs cloud transfers.
class OneDriveConfigBackup {
   public:
    struct State {
        bool enabled = false;
        std::wstring root, status;
    };
    struct Entry {
        std::filesystem::path path;
        std::wstring device, time;
    };
    ~OneDriveConfigBackup();
    void Start();
    State GetState() const;
    bool Configure(bool enabled, const std::wstring& root, std::wstring& error);
    static std::vector<std::wstring> DiscoverRoots();
    // Potentially hydrates Files On-Demand placeholders; call off the UI thread.
    static std::vector<Entry> List(const std::wstring& root, std::wstring& error);
    static bool ReadSelection(const Entry& entry, std::string& bytes, std::wstring& error);
    // Snapshots store UTC ("YYYY-MM-DDTHH:MM:SSZ"); this formats it in local time for display.
    static std::wstring DisplayTime(const std::wstring& utc);

   private:
    void Run();
    // Held across the OneDrive replace so Configure(false) waits out an in-flight publish.
    // GetState never takes it, so a slow sync folder cannot stall the UI thread.
    // Lock order: m_publishMutex, then m_mutex.
    std::mutex m_publishMutex;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    State m_state;
    std::wstring m_deviceId;
    unsigned long long m_revision = 0;
    bool m_stop = false;
    std::thread m_thread;
};
