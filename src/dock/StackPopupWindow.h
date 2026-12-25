#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "shell/IconExtractor.h"

class CompositionHost;
class GraphicsDevice;

// macOS 文件夹堆栈网格弹出面板（如 Dock 右侧的「下载」文件夹堆栈）。
class StackPopupWindow {
public:
    StackPopupWindow() = default;
    StackPopupWindow(const StackPopupWindow&) = delete;
    StackPopupWindow& operator=(const StackPopupWindow&) = delete;
    ~StackPopupWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx);
    void Show(const std::wstring& folderPath, const std::wstring& title, int anchorScreenX,
              int anchorScreenY, const Theme& theme, float dpiScale, int sideMode = 0);
    void Hide();
    bool IsVisible() const { return m_visible; }

private:
    struct FileItem {
        std::wstring name;
        std::wstring fullPath;
        IconBitmap icon;
        winrt::com_ptr<ID2D1Bitmap1> gpuIcon;
        float xDip = 0.0f;
        float yDip = 0.0f;
        float wDip = 88.0f;
        float hDip = 88.0f;
    };

    struct AsyncLoadResult {
        uint64_t gen = 0;
        std::vector<FileItem> items;
    };

    struct AsyncState {
        std::mutex mu;
        std::atomic<uint64_t> activeGen{0};
        std::atomic<bool> destroyed{false};
        AsyncLoadResult latest;
        bool hasResult = false;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void StartAsyncFolderLoad(const std::wstring& folderPath, int iconPx);
    void LayoutAndResizeForEntries(bool showAndActivate);
    void Redraw();
    int HitTest(float lx, float ly, bool& outFooter) const;

    HWND m_hwnd = nullptr;
    GraphicsDevice* m_gfx = nullptr;
    GlassSurfaceWindow m_glass;
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    int m_anchorScreenX = 0;
    int m_anchorScreenY = 0;
    int m_sideMode = 0;
    bool m_visible = false;
    bool m_loading = false;
    std::wstring m_folderPath;
    std::wstring m_title;
    std::vector<FileItem> m_entries;
    int m_hoverIndex = -1;
    bool m_hoverFooter = false;
    float m_footerTopDip = 0.0f;
    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_itemFmt;
    std::shared_ptr<AsyncState> m_asyncState = std::make_shared<AsyncState>();
};
