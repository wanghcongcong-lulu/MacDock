#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/Theme.h"
#include "render/GlassSurfaceWindow.h"
#include "widgets/GalleryLayout.h"
#include "widgets/ProviderStore.h"
#include "widgets/WidgetGallery.h"

class CompositionHost;
class GraphicsDevice;

// 小组件中心（图库）：按应用/组件名搜索、预览可用尺寸，添加到通知中心或桌面。
// 只登记组件定义，不伪造已放置的活组件；添加动作交给宿主写回配置。
class WidgetGalleryWindow {
public:
    struct Callbacks {
        std::function<void(const widget_gallery::WidgetDescriptor&, widget_gallery::WidgetSize, bool toDesktop)> onAdd;
        std::function<bool()> desktopWidgetsEnabled;
    };

    WidgetGalleryWindow() = default;
    WidgetGalleryWindow(const WidgetGalleryWindow&) = delete;
    WidgetGalleryWindow& operator=(const WidgetGalleryWindow&) = delete;
    ~WidgetGalleryWindow();

    void Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx, Callbacks callbacks);
    void SetProviderStore(widget_providers::ProviderStore* store) { m_providerStore = store; }
    // defaultDesktop：入口决定默认目的地；通知中心内的「添加小组件」为 false，桌面菜单为 true。
    void Show(bool defaultDesktop, HMONITOR monitor, float dpiScale, const Theme& theme);
    void Hide();
    bool IsVisible() const { return m_visible; }
    void ReleaseSurfaces();

private:
    struct RectF {
        float x = 0.0f, y = 0.0f, x1 = 0.0f, y1 = 0.0f;  // left/top/right/bottom
        bool Contains(float px, float py) const {
            return px >= x && px <= x1 && py >= y && py <= y1;
        }
    };

    // 第三方条目持有字符串，WidgetDescriptor 的 string_view 在其后的稳定存储上建立。
    struct OwnedProvider {
        std::wstring providerId;
        std::wstring appName;
        std::wstring typeId;
        std::wstring name;
        std::vector<widget_gallery::WidgetSize> sizes;
        widget_gallery::WidgetDescriptor desc;
    };

    struct Entry {
        const widget_gallery::WidgetDescriptor* desc = nullptr;
        RectF row;
        std::vector<RectF> chips;
        std::vector<widget_gallery::WidgetSize> chipSizes;
        RectF add;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void Redraw();
    void RebuildEntries();
    void DiscoverProviders();
    std::vector<const widget_gallery::WidgetDescriptor*> Filtered() const;
    widget_gallery::WidgetSize SelectedSize(const widget_gallery::WidgetDescriptor& d) const;
    gallery_layout::Hit HitAt(float x, float y) const;
    void UpdateImePosition(HWND hwnd);

    HWND m_hwnd = nullptr;
    GlassSurfaceWindow m_glass;
    Callbacks m_callbacks;
    Theme m_theme{};
    float m_dpiScale = 1.0f;
    float m_winH = 640.0f;
    bool m_visible = false;
    bool m_destDesktop = false;
    bool m_searchFocus = false;
    bool m_caretOn = true;
    std::wstring m_query;
    std::wstring m_imeComp;
    std::wstring m_lastAdded;
    float m_scrollDip = 0.0f;
    float m_contentHDip = 0.0f;
    int m_hoverAdd = -1;
    bool m_mouseTracking = false;
    std::unordered_map<std::wstring, widget_gallery::WidgetSize> m_selected;
    std::vector<Entry> m_entries;
    std::vector<gallery_layout::Row> m_rows;
    widget_providers::ProviderStore* m_providerStore = nullptr;
    std::vector<OwnedProvider> m_providerItems;
    std::unordered_map<std::wstring, std::wstring> m_providerAppNames;

    winrt::com_ptr<IDWriteTextFormat> m_titleFmt;
    winrt::com_ptr<IDWriteTextFormat> m_nameFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallFmt;
    winrt::com_ptr<IDWriteTextFormat> m_smallLeadFmt;
    winrt::com_ptr<IDWriteTextFormat> m_btnFmt;
    winrt::com_ptr<IDWriteTextFormat> m_iconFmt;
};
