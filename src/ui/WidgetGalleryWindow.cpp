#include "pch.h"

#include "core/MathUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "ui/WidgetGalleryWindow.h"

#include <algorithm>
#include <cwctype>

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kGalleryClass[] = L"MacDockWidgetGallery";
constexpr float kW = 560.0f;
constexpr float kShadowPad = 16.0f;
constexpr float kMargin = 20.0f;
constexpr float kSearchTop = 64.0f;
constexpr float kSearchH = 36.0f;
constexpr float kDestTop = 108.0f;
constexpr float kDestH = 28.0f;
constexpr float kListTop = 172.0f;
constexpr float kRowH = 86.0f;
constexpr float kRowGap = 8.0f;
constexpr UINT_PTR kTimerCaret = 211;
static_assert(kW == gallery_layout::kWidthDip && kMargin == gallery_layout::kMarginDip &&
              kListTop == gallery_layout::kListTopDip && kRowH == gallery_layout::kRowHDip &&
              kRowGap == gallery_layout::kRowGapDip,
              "gallery drawing and hit testing must share one geometry");

std::wstring Lower(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back(static_cast<wchar_t>(std::towlower(c)));
    return out;
}

bool ContainsCI(std::wstring_view hay, std::wstring_view needle) {
    if (needle.empty()) return true;
    return Lower(hay).find(Lower(needle)) != std::wstring::npos;
}

std::wstring FirstGlyph(const std::wstring& name) {
    for (wchar_t ch : name) {
        if (ch != L' ' && ch != L'\t') return std::wstring(1, ch);
    }
    return L"组";
}

}  // namespace

WidgetGalleryWindow::~WidgetGalleryWindow() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerCaret);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void WidgetGalleryWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                     Callbacks callbacks) {
    m_callbacks = std::move(callbacks);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &WidgetGalleryWindow::WndProc;
    wc.lpszClassName = kGalleryClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kGalleryClass,
                             L"MacDockWidgetGallery", WS_POPUP, 0, 0, static_cast<int>(kW), 660, nullptr, nullptr,
                             hInst, this);
    if (!m_hwnd) return;
    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void WidgetGalleryWindow::ReleaseSurfaces() {
    m_titleFmt = nullptr;
    m_nameFmt = nullptr;
    m_smallFmt = nullptr;
    m_smallLeadFmt = nullptr;
    m_btnFmt = nullptr;
    m_iconFmt = nullptr;
    m_glass.ReleaseSurfaces();
}

void WidgetGalleryWindow::Show(bool defaultDesktop, HMONITOR monitor, float dpiScale, const Theme& theme) {
    if (!m_hwnd) return;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_destDesktop = defaultDesktop;
    m_query.clear();
    m_imeComp.clear();
    m_lastAdded.clear();
    m_searchFocus = false;
    m_caretOn = true;
    m_scrollDip = 0.0f;
    m_hoverAdd = -1;
    m_mouseTracking = false;

    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }
    const float workHDip = static_cast<float>(mi.rcWork.bottom - mi.rcWork.top) / m_dpiScale;
    m_winH = std::clamp(workHDip - 48.0f, 420.0f, 640.0f);

    m_glass.ConfigureCard(kW, m_winH, kShadowPad, 20.0f, m_dpiScale, m_theme, 28.0f,
                          m_theme.dark ? 0.78f : 0.90f);
    m_titleFmt = m_glass.CreateTextFormat(22.0f, DWRITE_FONT_WEIGHT_LIGHT, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_nameFmt =
        m_glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_smallFmt = m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_smallLeadFmt =
        m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_btnFmt =
        m_glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_iconFmt = m_glass.CreateTextFormat(18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    if (m_iconFmt) m_iconFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    DiscoverProviders();
    RebuildEntries();
    Redraw();

    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(std::lround(m_glass.ShadowPadPx()));
    int left = static_cast<int>((mi.rcWork.left + mi.rcWork.right) / 2) - winW / 2;
    int top = static_cast<int>((mi.rcWork.top + mi.rcWork.bottom) / 2) - winH / 2;
    const int minLeft = static_cast<int>(mi.rcWork.left) + 8 - padPx;
    const int minTop = static_cast<int>(mi.rcWork.top) + 8 - padPx;
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcWork.right) - winW + padPx - 8);
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcWork.bottom) - winH + padPx - 8);
    left = std::clamp(left, minLeft, maxLeft);
    top = std::clamp(top, minTop, maxTop);

    SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_SHOWWINDOW);
    m_visible = true;
    SetForegroundWindow(m_hwnd);
    SetFocus(m_hwnd);
    SetTimer(m_hwnd, kTimerCaret, 520, nullptr);
}

void WidgetGalleryWindow::Hide() {
    if (!m_visible && !m_hwnd) return;
    m_visible = false;
    m_searchFocus = false;
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerCaret);
        ShowWindow(m_hwnd, SW_HIDE);
    }
}

widget_gallery::WidgetSize WidgetGalleryWindow::SelectedSize(const widget_gallery::WidgetDescriptor& d) const {
    auto it = m_selected.find(std::wstring(d.typeId));
    if (it != m_selected.end() && widget_gallery::Supports(d, it->second)) return it->second;
    if (widget_gallery::Supports(d, widget_gallery::Medium)) return widget_gallery::Medium;
    return d.sizes.empty() ? widget_gallery::Small : d.sizes.front();
}

void WidgetGalleryWindow::DiscoverProviders() {
    m_providerItems.clear();
    m_providerAppNames.clear();
    if (m_providerStore) {
        const auto manifests = m_providerStore->Scan();  // 打开图库时后台发现新包，坏包已被隔离
        for (const auto& m : manifests) {
            m_providerAppNames[m.providerId] = m.appName;
            for (const auto& pw : m.widgets) {
                if (m_providerItems.size() >= 256) break;
                OwnedProvider item;
                item.providerId = m.providerId;
                item.appName = m.appName;
                item.typeId = pw.id;
                item.name = pw.name;
                item.sizes = pw.sizes;
                m_providerItems.push_back(std::move(item));
            }
        }
        // 此处之后再建立 string_view，vector 不再扩容
        for (auto& item : m_providerItems) {
            item.desc = {item.providerId, item.typeId, item.name, item.sizes};
        }
    }
}

std::vector<const widget_gallery::WidgetDescriptor*> WidgetGalleryWindow::Filtered() const {
    std::vector<const widget_gallery::WidgetDescriptor*> out;
    for (const auto& d : widget_gallery::Builtins()) {
        if (!m_query.empty() && !ContainsCI(d.name, m_query) && !ContainsCI(d.typeId, m_query) &&
            !ContainsCI(d.providerId, m_query)) {
            continue;
        }
        out.push_back(&d);
    }
    for (const auto& item : m_providerItems) {
        if (!m_query.empty() && !ContainsCI(item.name, m_query) && !ContainsCI(item.typeId, m_query) &&
            !ContainsCI(item.providerId, m_query) && !ContainsCI(item.appName, m_query)) {
            continue;
        }
        out.push_back(&item.desc);
    }
    return out;
}

void WidgetGalleryWindow::RebuildEntries() {
    m_entries.clear();
    const auto list = Filtered();
    std::vector<size_t> chipCounts;
    chipCounts.reserve(list.size());
    for (const auto* d : list) chipCounts.push_back(d->sizes.size());
    m_rows = gallery_layout::Rows(chipCounts);
    for (size_t i = 0; i < list.size(); ++i) {
        const auto* d = list[i];
        const auto& r = m_rows[i];
        Entry e;
        e.desc = d;
        e.row = {r.row.l, r.row.t, r.row.r, r.row.b};
        for (const auto& c : r.chips) e.chips.push_back({c.l, c.t, c.r, c.b});
        for (widget_gallery::WidgetSize sz : d->sizes) e.chipSizes.push_back(sz);
        e.add = {r.add.l, r.add.t, r.add.r, r.add.b};
        m_entries.push_back(std::move(e));
    }
    m_contentHDip = gallery_layout::ContentH(m_rows);
    const float listH = std::max(1.0f, (m_winH - 88.0f) - kListTop);
    m_scrollDip = std::clamp(m_scrollDip, 0.0f, std::max(0.0f, m_contentHDip - listH));
}

gallery_layout::Hit WidgetGalleryWindow::HitAt(float x, float y) const {
    return gallery_layout::HitTest(m_rows, x, y, m_scrollDip, m_winH);
}

void WidgetGalleryWindow::Redraw() {
    if (!m_titleFmt) return;
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), std::round(20.0f * s), m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, cardBg, hoverBg, accentB, whiteB, warnB;
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.62f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.08f) : D2D1::ColorF(0, 0, 0, 0.055f), cardBg.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.10f), hoverBg.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), whiteB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 159 / 255.0f, 10 / 255.0f, 0.95f), warnB.put());

        // 标题与关闭
        if (m_titleFmt) {
            ctx->DrawTextW(L"小组件中心", 5, m_titleFmt.get(),
                           D2D1::RectF(20.0f * s, 16.0f * s, 300.0f * s, 52.0f * s), textB.get());
        }
        if (m_smallLeadFmt) {
            const wchar_t* sub = L"选择尺寸，添加到通知中心或桌面";
            ctx->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), m_smallLeadFmt.get(),
                           D2D1::RectF(20.0f * s, 46.0f * s, 360.0f * s, 62.0f * s), subB.get());
        }
        {
            const float cx = (kW - 28.0f) * s;
            const float cy = 28.0f * s;
            const float d = 4.2f * s;
            ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), subB.get(), 1.5f * s);
            ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), subB.get(), 1.5f * s);
        }

        // 搜索框
        const D2D1_RECT_F searchRc = D2D1::RectF(kMargin * s, kSearchTop * s, (kW - kMargin) * s,
                                                  (kSearchTop + kSearchH) * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(searchRc, 10.0f * s, 10.0f * s), cardBg.get());
        if (m_searchFocus) {
            ctx->DrawRoundedRectangle(D2D1::RoundedRect(searchRc, 10.0f * s, 10.0f * s), accentB.get(), 1.4f * s);
        }
        std::wstring shown = m_query;
        if (!m_imeComp.empty()) shown += m_imeComp;
        if (shown.empty() && !m_searchFocus) {
            const wchar_t* hint = L"搜索应用或组件名";
            if (m_smallLeadFmt) {
                ctx->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), m_smallLeadFmt.get(),
                               D2D1::RectF(32.0f * s, kSearchTop * s, (kW - 32.0f) * s,
                                           (kSearchTop + kSearchH) * s),
                               subB.get());
            }
        } else if (m_smallLeadFmt) {
            ctx->DrawTextW(shown.c_str(), static_cast<UINT32>(shown.size()), m_smallLeadFmt.get(),
                           D2D1::RectF(32.0f * s, kSearchTop * s, (kW - 32.0f) * s, (kSearchTop + kSearchH) * s),
                           textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (m_searchFocus && m_caretOn) {
                const float caretX = (32.0f + static_cast<float>(shown.size()) * 6.4f) * s;
                ctx->DrawLine(D2D1::Point2F(caretX, (kSearchTop + 9.0f) * s),
                              D2D1::Point2F(caretX, (kSearchTop + kSearchH - 9.0f) * s), accentB.get(), 1.2f * s);
            }
        }

        // 目的地
        if (m_smallLeadFmt) {
            const wchar_t* dest = L"添加到";
            ctx->DrawTextW(dest, 3, m_smallLeadFmt.get(),
                           D2D1::RectF(kMargin * s, (kDestTop + 4.0f) * s, 120.0f * s, (kDestTop + kDestH) * s),
                           subB.get());
        }
        auto drawDest = [&](float x0, float x1, bool desktop, const wchar_t* label) {
            const D2D1_RECT_F r = D2D1::RectF(x0 * s, kDestTop * s, x1 * s, (kDestTop + kDestH) * s);
            const bool active = (m_destDesktop == desktop);
            LiquidGlass::DrawGlassPill(ctx, r, 8.0f * s, false, active,
                                       D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), m_theme.dark, s);
            if (m_btnFmt) {
                ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_btnFmt.get(), r,
                               active ? whiteB.get() : textB.get());
            }
        };
        drawDest(kW - 236.0f, kW - 126.0f, false, L"通知中心");
        drawDest(kW - 122.0f, kW - 12.0f, true, L"桌面");

        const auto filtered = Filtered();
        if (m_smallFmt) {
            const std::wstring count = m_query.empty()
                                           ? (L"共 " + std::to_wstring(filtered.size()) + L" 个组件")
                                           : (L"“" + m_query + L"” 找到 " + std::to_wstring(filtered.size()) + L" 个");
            ctx->DrawTextW(count.c_str(), static_cast<UINT32>(count.size()), m_smallFmt.get(),
                           D2D1::RectF(kMargin * s, 144.0f * s, (kW - kMargin) * s, 164.0f * s), subB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        const float listBottom = m_winH - 88.0f;
        ctx->PushAxisAlignedClip(D2D1::RectF(kMargin * s, kListTop * s, (kW - kMargin) * s, listBottom * s),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
            const Entry& e = m_entries[i];
            const float top = kListTop + e.row.y - m_scrollDip;
            if (top + kRowH < kListTop - 2.0f || top > listBottom + 2.0f) continue;
            const D2D1_RECT_F rr =
                D2D1::RectF(kMargin * s, top * s, (kW - kMargin) * s, (top + kRowH) * s);
            ctx->FillRoundedRectangle(D2D1::RoundedRect(rr, 13.0f * s, 13.0f * s), cardBg.get());

            const D2D1_RECT_F iconRc = D2D1::RectF(34.0f * s, (top + 18.0f) * s, 78.0f * s, (top + 62.0f) * s);
            LiquidGlass::DrawGlassPill(ctx, iconRc, 10.0f * s, false, false,
                                       D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.9f), m_theme.dark, s);
            if (m_iconFmt) {
                const std::wstring glyph = FirstGlyph(std::wstring(e.desc->name));
                ctx->DrawTextW(glyph.c_str(), static_cast<UINT32>(glyph.size()), m_iconFmt.get(), iconRc,
                               whiteB.get());
            }
            if (m_nameFmt) {
                ctx->DrawTextW(e.desc->name.data(), static_cast<UINT32>(e.desc->name.size()), m_nameFmt.get(),
                               D2D1::RectF(90.0f * s, (top + 12.0f) * s, (kW - 170.0f) * s,
                                           (top + 34.0f) * s),
                               textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (m_smallFmt) {
                std::wstring provider;
                if (e.desc->providerId == L"macdock") {
                    provider = L"MacDock 内置";
                } else {
                    auto it = m_providerAppNames.find(std::wstring(e.desc->providerId));
                    provider = (it != m_providerAppNames.end() ? it->second
                                                               : std::wstring(e.desc->providerId)) +
                               L" · 第三方";
                }
                ctx->DrawTextW(provider.c_str(), static_cast<UINT32>(provider.size()), m_smallFmt.get(),
                               D2D1::RectF(90.0f * s, (top + 34.0f) * s, (kW - 170.0f) * s,
                                           (top + 52.0f) * s),
                               subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }

            const auto selected = SelectedSize(*e.desc);
            for (size_t k = 0; k < e.chips.size(); ++k) {
                const auto& cr = e.chips[k];
                const bool active = (e.chipSizes[k] == selected);
                const D2D1_RECT_F rc = D2D1::RectF(cr.x * s, (top + 56.0f) * s, cr.x1 * s, (top + 78.0f) * s);
                LiquidGlass::DrawGlassPill(ctx, rc, 7.0f * s, false, active,
                                           D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), m_theme.dark, s);
                if (m_smallFmt) {
                    const wchar_t* label = (e.chipSizes[k] == widget_gallery::Small) ? L"小 1×1"
                                            : (e.chipSizes[k] == widget_gallery::Medium) ? L"中 2×1"
                                                                                         : L"大 2×2";
                    ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_smallFmt.get(), rc,
                                   active ? whiteB.get() : textB.get());
                }
            }

            const D2D1_RECT_F addRc =
                D2D1::RectF(e.add.x * s, (top + 28.0f) * s, e.add.x1 * s, (top + 60.0f) * s);
            const bool hover = (m_hoverAdd == i);
            LiquidGlass::DrawGlassPill(ctx, addRc, 9.0f * s, false, hover,
                                       D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), m_theme.dark, s);
            if (m_btnFmt) {
                ctx->DrawTextW(L"添加", 2, m_btnFmt.get(), addRc, whiteB.get());
            }
        }
        if (m_entries.empty() && m_smallLeadFmt) {
            const wchar_t* empty = L"没有匹配的组件，试试清空搜索词";
            ctx->DrawTextW(empty, static_cast<UINT32>(wcslen(empty)), m_smallLeadFmt.get(),
                           D2D1::RectF(kMargin * s, (kListTop + 24.0f) * s, (kW - kMargin) * s,
                                       (kListTop + 52.0f) * s),
                           subB.get());
        }
        ctx->PopAxisAlignedClip();

        // 桌面宿主关闭时明确提示，不静默切换总开关
        const bool desktopOn = m_callbacks.desktopWidgetsEnabled ? m_callbacks.desktopWidgetsEnabled() : true;
        if (!desktopOn && m_destDesktop) {
            if (m_smallFmt) {
                const wchar_t* warn =
                    L"桌面小组件当前已关闭：添加会保存到配置，需在设置中开启桌面小组件后显示";
                ctx->DrawTextW(warn, static_cast<UINT32>(wcslen(warn)), m_smallFmt.get(),
                               D2D1::RectF(kMargin * s, (m_winH - 74.0f) * s, (kW - kMargin) * s,
                                           (m_winH - 56.0f) * s),
                               warnB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        if (m_smallFmt) {
            const std::wstring hint =
                m_lastAdded.empty() ? L"添加后可在通知中心「编辑小组件」中重排、改尺寸或移除"
                                    : (m_lastAdded + L"（可在通知中心「编辑小组件」中调整）");
            ctx->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), m_smallFmt.get(),
                           D2D1::RectF(kMargin * s, (m_winH - 36.0f) * s, (kW - kMargin) * s,
                                       (m_winH - 14.0f) * s),
                           subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    });
}

void WidgetGalleryWindow::UpdateImePosition(HWND hwnd) {
    if (HIMC himc = ImmGetContext(hwnd)) {
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = {static_cast<LONG>((kShadowPad + 32.0f) * m_dpiScale),
                           static_cast<LONG>((kShadowPad + kSearchTop + 22.0f) * m_dpiScale)};
        ImmSetCompositionWindow(himc, &cf);
        ImmReleaseContext(hwnd, himc);
    }
}

LRESULT CALLBACK WidgetGalleryWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WidgetGalleryWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WidgetGalleryWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WidgetGalleryWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WidgetGalleryWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto localPoint = [&](float& lx, float& ly) {
        const float pad = m_glass.ShadowPadPx() / m_dpiScale;
        lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - pad;
        ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - pad;
    };

    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case WM_TIMER:
            if (wParam == kTimerCaret) {
                m_caretOn = !m_caretOn;
                if (m_searchFocus) Redraw();
            }
            return 0;

        case WM_IME_STARTCOMPOSITION:
            if (m_searchFocus) UpdateImePosition(hwnd);
            break;

        case WM_IME_COMPOSITION:
            if (m_searchFocus) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    if ((lParam & GCS_COMPSTR) != 0) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (bytes > 0) {
                            std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                            m_imeComp = std::move(comp);
                        } else {
                            m_imeComp.clear();
                        }
                        Redraw();
                    }
                    if ((lParam & GCS_RESULTSTR) != 0) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                        m_imeComp.clear();
                        if (bytes > 0) {
                            std::wstring res(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_RESULTSTR, res.data(), static_cast<DWORD>(bytes));
                            if (m_query.size() + res.size() <= 64) m_query += res;
                            RebuildEntries();
                            Redraw();
                        }
                        ImmReleaseContext(hwnd, himc);
                        return 0;
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;

        case WM_IME_ENDCOMPOSITION:
            if (!m_imeComp.empty()) {
                m_imeComp.clear();
                Redraw();
            }
            break;

        case WM_CHAR: {
            if (!m_searchFocus) break;
            const wchar_t ch = static_cast<wchar_t>(wParam);
            if (ch == L'\b') {
                if (!m_query.empty()) {
                    m_query.pop_back();
                    RebuildEntries();
                    Redraw();
                }
                return 0;
            }
            if (ch == L'\r') {
                const auto list = Filtered();
                if (!list.empty() && m_callbacks.onAdd) {
                    const auto sz = SelectedSize(*list.front());
                    m_callbacks.onAdd(*list.front(), sz, m_destDesktop);
                    m_lastAdded = L"已添加「" + std::wstring(list.front()->name) + L"」";
                    Redraw();
                }
                return 0;
            }
            if (ch >= 0x20 && ch != 127 && m_query.size() < 64) {
                m_imeComp.clear();
                m_query.push_back(ch);
                RebuildEntries();
                Redraw();
                return 0;
            }
            break;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (!m_query.empty()) {
                    m_query.clear();
                    m_imeComp.clear();
                    RebuildEntries();
                    Redraw();
                } else {
                    Hide();
                }
                return 0;
            }
            break;

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const float listH = std::max(1.0f, (m_winH - 88.0f) - kListTop);
            const float maxScroll = std::max(0.0f, m_contentHDip - listH);
            m_scrollDip = mathx::Clamp(m_scrollDip - (delta > 0 ? 60.0f : -60.0f), 0.0f, maxScroll);
            Redraw();
            return 0;
        }

        case WM_LBUTTONDOWN: {
            float lx = 0.0f, ly = 0.0f;
            localPoint(lx, ly);
            if (lx >= kMargin && lx <= kW - kMargin && ly >= kSearchTop && ly <= kSearchTop + kSearchH) {
                m_searchFocus = true;
                m_caretOn = true;
                UpdateImePosition(hwnd);
                Redraw();
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!m_mouseTracking) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                if (TrackMouseEvent(&tme)) m_mouseTracking = true;
            }
            float lx = 0.0f, ly = 0.0f;
            localPoint(lx, ly);
            const auto hit = HitAt(lx, ly);
            const int hover = hit.kind == gallery_layout::HitKind::Add ? hit.entry : -1;
            if (hover != m_hoverAdd) {
                m_hoverAdd = hover;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            m_mouseTracking = false;
            if (m_hoverAdd != -1) {
                m_hoverAdd = -1;
                Redraw();
            }
            return 0;

        case WM_LBUTTONUP: {
            float lx = 0.0f, ly = 0.0f;
            localPoint(lx, ly);
            if (lx >= kW - 46.0f && lx <= kW - 14.0f && ly >= 14.0f && ly <= 44.0f) {
                Hide();
                return 0;
            }
            if (lx >= kMargin && lx <= kW - kMargin && ly >= kSearchTop && ly <= kSearchTop + kSearchH) {
                m_searchFocus = true;
                m_caretOn = true;
                UpdateImePosition(hwnd);
                Redraw();
                return 0;
            }
            if (lx >= kW - 236.0f && lx <= kW - 126.0f && ly >= kDestTop && ly <= kDestTop + kDestH) {
                m_destDesktop = false;
                Redraw();
                return 0;
            }
            if (lx >= kW - 122.0f && lx <= kW - 12.0f && ly >= kDestTop && ly <= kDestTop + kDestH) {
                m_destDesktop = true;
                Redraw();
                return 0;
            }
            const auto hit = HitAt(lx, ly);
            if (hit.entry >= 0 && hit.entry < static_cast<int>(m_entries.size())) {
                const Entry& e = m_entries[hit.entry];
                if (hit.kind == gallery_layout::HitKind::Chip && hit.chip >= 0 &&
                    hit.chip < static_cast<int>(e.chipSizes.size())) {
                    m_selected[std::wstring(e.desc->typeId)] = e.chipSizes[hit.chip];
                    Redraw();
                    return 0;
                }
                if (hit.kind == gallery_layout::HitKind::Add) {
                    if (m_callbacks.onAdd && e.desc) {
                        m_callbacks.onAdd(*e.desc, SelectedSize(*e.desc), m_destDesktop);
                        m_lastAdded = L"已添加「" + std::wstring(e.desc->name) + L"」";
                        Redraw();
                    }
                    return 0;
                }
            }
            m_searchFocus = false;
            Redraw();
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
