#pragma once

class RecycleBin {
public:
    RecycleBin() = default;
    RecycleBin(const RecycleBin&) = delete;
    RecycleBin& operator=(const RecycleBin&) = delete;
    ~RecycleBin();

    // One primary Dock per process. The render window must unregister before destruction.
    void Register(HWND hwnd, UINT notifyMsg, UINT readyMsg);
    void Unregister();
    void RetryUnavailable();
    void HandleNotify(WPARAM wParam, LPARAM lParam);
    bool ConsumeResult(WPARAM generation, bool& outHasItems);
    bool HasItems() const { return m_hasItems; }

private:
    ULONG_PTR m_generation = 0;
    bool m_hasItems = false;
};
