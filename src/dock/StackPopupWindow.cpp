#include "pch.h"

#include <queue>
#include <thread>
#include <unordered_map>

#include "core/MathUtil.h"
#include "dock/StackPopupWindow.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/Launcher.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kStackClass[] = L"MacDockStackPopup";
constexpr float kShadowPad = 14.0f;
constexpr float kPad = 14.0f;
constexpr float kCellW = 86.0f;
constexpr float kCellH = 84.0f;
constexpr float kGap = 8.0f;
constexpr float kHeaderH = 30.0f;
constexpr float kFooterH = 32.0f;
constexpr UINT_PTR kTimerStackOutsideGuard = 621;
constexpr UINT kMsgStackEntriesLoaded = WM_APP + 622;
constexpr size_t kStackMaxItems = 16;

std::unordered_map<HWND, bool> g_stackOutsideGuardPrevDown;

struct HeapEntry {
    uint64_t mtime = 0;
    std::wstring name;
    std::wstring fullPath;
};

struct HeapMinCompare {
    bool operator()(const HeapEntry& a, const HeapEntry& b) const { return a.mtime > b.mtime; }
};

}  // namespace

StackPopupWindow::~StackPopupWindow() {
    if (m_asyncState) {
        m_asyncState->destroyed.store(true, std::memory_order_release);
        m_asyncState->activeGen.fetch_add(1, std::memory_order_acq_rel);
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerStackOutsideGuard);
        g_stackOutsideGuardPrevDown.erase(m_hwnd);
        DestroyWindow(m_hwnd);
    }
}

void StackPopupWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx) {
    m_gfx = &gfx;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &StackPopupWindow::WndProc;
    wc.lpszClassName = kStackClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kStackClass,
                             L"MacDockStack", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, hInst, this);
    if (!m_hwnd) winrt::throw_last_error();

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void StackPopupWindow::StartAsyncFolderLoad(const std::wstring& folderPath, int iconPx) {
    if (!m_asyncState) m_asyncState = std::make_shared<AsyncState>();
    const uint64_t gen = m_asyncState->activeGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_loading = true;
    const HWND targetHwnd = m_hwnd;
    auto state = m_asyncState;

    // P0-9：改用 FindFirstFileExW(FIND_FIRST_EX_LARGE_FETCH) 全目录小顶堆取最新 16 项，彻底消除 64 文件截断、
    // directory_iterator 异常崩溃与 UI 线程同步提取 16 个 Shell 图标导致的 0.5-5s 卡死！
    std::thread([state, targetHwnd, gen, folderPath, iconPx]() {
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::vector<FileItem> loaded;
        try {
            if (!folderPath.empty()) {
                std::wstring base = folderPath;
                while (base.size() > 3 && (base.back() == L'\\' || base.back() == L'/')) {
                    base.pop_back();
                }
                const std::wstring pattern = (base.back() == L'\\') ? (base + L"*") : (base + L"\\*");
                WIN32_FIND_DATAW fd{};
                HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (hFind != INVALID_HANDLE_VALUE) {
                    std::priority_queue<HeapEntry, std::vector<HeapEntry>, HeapMinCompare> topHeap;
                    do {
                        if (state->destroyed.load(std::memory_order_acquire) ||
                            state->activeGen.load(std::memory_order_acquire) != gen) {
                            break;
                        }
                        const wchar_t* name = fd.cFileName;
                        if (!name || name[0] == L'\0' || name[0] == L'.') continue;
                        if (_wcsicmp(name, L"desktop.ini") == 0) continue;
                        const uint64_t mt =
                            (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
                        if (topHeap.size() < kStackMaxItems || mt > topHeap.top().mtime) {
                            std::wstring full = (base.back() == L'\\') ? (base + name) : (base + L"\\" + name);
                            topHeap.push({mt, name, std::move(full)});
                            if (topHeap.size() > kStackMaxItems) topHeap.pop();
                        }
                    } while (FindNextFileW(hFind, &fd));
                    FindClose(hFind);

                    std::vector<HeapEntry> sorted;
                    sorted.reserve(topHeap.size());
                    while (!topHeap.empty()) {
                        sorted.push_back(std::move(const_cast<HeapEntry&>(topHeap.top())));
                        topHeap.pop();
                    }
                    std::reverse(sorted.begin(), sorted.end());

                    loaded.reserve(sorted.size());
                    const int clampedPx = std::clamp(iconPx, 64, 128);
                    for (auto& r : sorted) {
                        if (state->destroyed.load(std::memory_order_acquire) ||
                            state->activeGen.load(std::memory_order_acquire) != gen) {
                            break;
                        }
                        FileItem item;
                        item.name = std::move(r.name);
                        item.fullPath = std::move(r.fullPath);
                        item.icon = IconExtractor::Extract(item.fullPath, clampedPx);
                        loaded.push_back(std::move(item));
                    }
                }
            }
        } catch (...) {
        }
        if (SUCCEEDED(coHr)) CoUninitialize();

        if (!state->destroyed.load(std::memory_order_acquire) &&
            state->activeGen.load(std::memory_order_acquire) == gen) {
            {
                std::lock_guard<std::mutex> lk(state->mu);
                state->latest.gen = gen;
                state->latest.items = std::move(loaded);
                state->hasResult = true;
            }
            if (targetHwnd && IsWindow(targetHwnd)) {
                PostMessageW(targetHwnd, kMsgStackEntriesLoaded, static_cast<WPARAM>(gen), 0);
            }
        }
    }).detach();
}

void StackPopupWindow::LayoutAndResizeForEntries(bool showAndActivate) {
    const size_t n = m_entries.size();
    const int cols = (n == 0) ? 3 : static_cast<int>(std::min<size_t>(4, std::max<size_t>(2, n)));
    const int rows = (n == 0) ? 1 : static_cast<int>((n + cols - 1) / cols);

    for (size_t i = 0; i < n; ++i) {
        const int r = static_cast<int>(i) / cols;
        const int c = static_cast<int>(i) % cols;
        m_entries[i].xDip = kPad + static_cast<float>(c) * (kCellW + kGap);
        m_entries[i].yDip = kPad + kHeaderH + static_cast<float>(r) * (kCellH + kGap);
        m_entries[i].wDip = kCellW;
        m_entries[i].hDip = kCellH;
    }

    const float gridW = static_cast<float>(cols) * kCellW + static_cast<float>(cols - 1) * kGap;
    const float gridH = static_cast<float>(rows) * kCellH + static_cast<float>(rows - 1) * kGap;
    const float panelW = std::max(260.0f, gridW + kPad * 2.0f);
    m_footerTopDip = kPad + kHeaderH + gridH + 10.0f;
    const float panelH = m_footerTopDip + kFooterH + 8.0f;

    m_glass.ConfigureCard(panelW, panelH, kShadowPad, 20.0f, m_dpiScale, m_theme, 30.0f,
                          m_theme.dark ? 0.36f : 0.48f, true);
    m_titleFmt = m_glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_itemFmt = m_glass.CreateTextFormat(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, true);

    const int winW = m_glass.WindowWidthPx();
    const int winH = m_glass.WindowHeightPx();
    const int padPx = static_cast<int>(m_glass.ShadowPadPx());

    HMONITOR mon = MonitorFromPoint(POINT{m_anchorScreenX, m_anchorScreenY}, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const int margin = static_cast<int>(8.0f * m_dpiScale);
    const int gapPx = static_cast<int>(6.0f * m_dpiScale);
    int left = m_anchorScreenX - winW / 2;
    int top = m_anchorScreenY - static_cast<int>(m_glass.CardHeightPx() + padPx) - gapPx;
    if (m_sideMode == 2) {  // Left dock -> pop to right
        left = m_anchorScreenX + gapPx - padPx;
        top = m_anchorScreenY - winH / 2;
    } else if (m_sideMode == 3) {  // Right dock -> pop to left
        left = m_anchorScreenX - static_cast<int>(m_glass.CardWidthPx()) - padPx - gapPx;
        top = m_anchorScreenY - winH / 2;
    } else if (m_sideMode == 1 || top + padPx < mi.rcMonitor.top + margin) {
        top = m_anchorScreenY + gapPx - padPx;
    }
    const int minLeft = static_cast<int>(mi.rcMonitor.left + margin - padPx);
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcMonitor.right - margin - m_glass.CardWidthPx() - padPx));
    const int minTop = static_cast<int>(mi.rcMonitor.top + margin - padPx);
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcMonitor.bottom - margin - m_glass.CardHeightPx() - padPx));
    left = std::clamp(left, minLeft, maxLeft);
    top = std::clamp(top, minTop, maxTop);

    Redraw();
    if (showAndActivate) {
        m_visible = true;
        g_stackOutsideGuardPrevDown[m_hwnd] = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                              ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        if (m_glass.Root()) {
            m_glass.Root().Opacity(0.0f);
        }
        SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_SHOWWINDOW);
        SetForegroundWindow(m_hwnd);
        if (m_visible) {
            if (m_glass.Root()) {
                m_glass.Root().Opacity(1.0f);
            }
            SetTimer(m_hwnd, kTimerStackOutsideGuard, 80, nullptr);
        }
    } else if (m_visible) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, winW, winH, SWP_NOACTIVATE);
    }
}

void StackPopupWindow::Show(const std::wstring& folderPath, const std::wstring& title, int anchorScreenX,
                            int anchorScreenY, const Theme& theme, float dpiScale, int sideMode) {
    if (!m_hwnd) return;
    m_folderPath = folderPath;
    m_title = title;
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_anchorScreenX = anchorScreenX;
    m_anchorScreenY = anchorScreenY;
    m_sideMode = sideMode;
    m_hoverIndex = -1;
    m_hoverFooter = false;
    m_entries.clear();

    const int iconPx = static_cast<int>(std::ceil(44.0f * m_dpiScale));
    StartAsyncFolderLoad(folderPath, iconPx);
    LayoutAndResizeForEntries(true);
}

void StackPopupWindow::Hide() {
    if (!m_visible) return;
    m_visible = false;
    m_loading = false;
    if (m_asyncState) {
        m_asyncState->activeGen.fetch_add(1, std::memory_order_acq_rel);
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerStackOutsideGuard);
        g_stackOutsideGuardPrevDown.erase(m_hwnd);
    }
    m_entries.clear();
    ShowWindow(m_hwnd, SW_HIDE);
    m_glass.ReleaseSurfaces();
}

void StackPopupWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float line = std::max(1.0f, std::round(1.0f * s));
    const float rPx = std::round(20.0f * s);
    const bool dark = m_theme.dark;

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        auto makeBrush = [&](D2D1_COLOR_F col) {
            winrt::com_ptr<ID2D1SolidColorBrush> br;
            if (FAILED(ctx->CreateSolidColorBrush(col, br.put()))) {
                br = nullptr;
            }
            return br;
        };

        auto outerBr = makeBrush(m_theme.outerBorder.ToD2D());
        auto innerBr = makeBrush(m_theme.innerTop.ToD2D());
        auto sepBr = makeBrush(m_theme.separator.ToD2D());
        auto textBr = makeBrush(m_theme.tooltipText.ToD2D());
        auto subBr = makeBrush(dark ? D2D1::ColorF(1, 1, 1, 0.55f) : D2D1::ColorF(0, 0, 0, 0.55f));
        auto hoverBr = makeBrush(dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.08f));
        auto accentBr = makeBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.88f));
        auto whiteBr = makeBrush(D2D1::ColorF(1, 1, 1, 1));
        if (!outerBr || !innerBr || !sepBr || !textBr || !subBr || !hoverBr || !accentBr || !whiteBr) {
            return;
        }

        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, dark, s);

        if (m_titleFmt) {
            ctx->DrawTextW(m_title.c_str(), static_cast<UINT32>(m_title.size()), m_titleFmt.get(),
                           D2D1::RectF(kPad * s, 8.0f * s, wPx - kPad * s, (8.0f + kHeaderH) * s),
                           textBr.get());
        }

        if (m_entries.empty() && m_itemFmt) {
            const wchar_t* emptyLabel = m_loading ? L"正在加载最新文件..." : L"文件夹为空";
            ctx->DrawTextW(emptyLabel, static_cast<UINT32>(wcslen(emptyLabel)), m_itemFmt.get(),
                           D2D1::RectF(kPad * s, (kPad + kHeaderH) * s, wPx - kPad * s, m_footerTopDip * s),
                           subBr.get());
        } else {
            const auto bmpProps = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

            for (size_t i = 0; i < m_entries.size(); ++i) {
                auto& e = m_entries[i];
                const bool hovered = (static_cast<int>(i) == m_hoverIndex);
                if (hovered) {
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(e.xDip * s, e.yDip * s, (e.xDip + e.wDip) * s,
                                                      (e.yDip + e.hDip) * s),
                                          8.0f * s, 8.0f * s),
                        hoverBr.get());
                }

                if (!e.icon.Empty()) {
                    if (!e.gpuIcon) {
                        ctx->CreateBitmap(
                            D2D1::SizeU(static_cast<UINT32>(e.icon.width), static_cast<UINT32>(e.icon.height)),
                            e.icon.bgra.data(), static_cast<UINT32>(e.icon.width) * 4, bmpProps, e.gpuIcon.put());
                    }
                    if (e.gpuIcon) {
                        const float iconSz = 44.0f * s;
                        const float ix = (e.xDip + (e.wDip - 44.0f) * 0.5f) * s;
                        const float iy = (e.yDip + 8.0f) * s;
                        const D2D1_RECT_F dst{ix, iy, ix + iconSz, iy + iconSz};
                        ctx->DrawBitmap(e.gpuIcon.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    }
                }

                if (m_itemFmt) {
                    ctx->DrawTextW(e.name.c_str(), static_cast<UINT32>(e.name.size()), m_itemFmt.get(),
                                   D2D1::RectF((e.xDip + 4.0f) * s, (e.yDip + 56.0f) * s,
                                               (e.xDip + e.wDip - 4.0f) * s, (e.yDip + e.hDip - 2.0f) * s),
                                   textBr.get());
                }
            }
        }

        // 底部「在资源管理器中打开」栏
        const float lineY = std::round(m_footerTopDip * s) + 0.5f;
        ctx->DrawLine(D2D1::Point2F(kPad * s, lineY), D2D1::Point2F(wPx - kPad * s, lineY), sepBr.get(), line);

        const D2D1_RECT_F footRect{kPad * s, (m_footerTopDip + 4.0f) * s, wPx - kPad * s,
                                   (m_footerTopDip + kFooterH) * s};
        if (m_hoverFooter) {
            LiquidGlass::DrawVibrantSelectionRow(ctx, footRect, 8.0f * s, false, s);
        }
        if (m_itemFmt) {
            ctx->DrawTextW(L"在资源管理器中打开 ↗", 11, m_itemFmt.get(), footRect,
                           m_hoverFooter ? whiteBr.get() : textBr.get());
        }
    });
}

int StackPopupWindow::HitTest(float lx, float ly, bool& outFooter) const {
    outFooter = (ly >= m_footerTopDip && ly <= m_footerTopDip + kFooterH && lx >= kPad &&
                 lx <= m_glass.CardWidthPx() / m_dpiScale - kPad);
    if (outFooter) return -1;

    for (size_t i = 0; i < m_entries.size(); ++i) {
        const auto& e = m_entries[i];
        if (lx >= e.xDip && lx <= e.xDip + e.wDip && ly >= e.yDip && ly <= e.yDip + e.hDip) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

LRESULT CALLBACK StackPopupWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StackPopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StackPopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StackPopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT StackPopupWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case kMsgStackEntriesLoaded: {
            if (!m_visible || !m_asyncState) return 0;
            const uint64_t expectedGen = m_asyncState->activeGen.load(std::memory_order_acquire);
            std::vector<FileItem> fresh;
            bool matched = false;
            {
                std::lock_guard<std::mutex> lk(m_asyncState->mu);
                if (m_asyncState->hasResult && m_asyncState->latest.gen == expectedGen) {
                    fresh = std::move(m_asyncState->latest.items);
                    m_asyncState->hasResult = false;
                    matched = true;
                }
            }
            if (matched) {
                m_loading = false;
                m_entries = std::move(fresh);
                m_hoverIndex = -1;
                LayoutAndResizeForEntries(false);
            }
            return 0;
        }

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) Hide();
            return 0;

        case WM_TIMER:
            if (wParam == kTimerStackOutsideGuard) {
                if (!m_visible) {
                    KillTimer(hwnd, kTimerStackOutsideGuard);
                    g_stackOutsideGuardPrevDown.erase(hwnd);
                    return 0;
                }
                const bool anyBtnDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                        ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
                bool& prevDown = g_stackOutsideGuardPrevDown[hwnd];
                const bool newlyPressed = anyBtnDown && !prevDown;
                prevDown = anyBtnDown;
                if (newlyPressed && GetForegroundWindow() != m_hwnd) {
                    POINT pt{};
                    RECT wr{};
                    if (GetCursorPos(&pt) && GetWindowRect(m_hwnd, &wr) && !PtInRect(&wr, pt)) {
                        Hide();
                    }
                }
            }
            return 0;

        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - kShadowPad;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - kShadowPad;
            bool footer = false;
            const int hit = HitTest(lx, ly, footer);
            if (hit != m_hoverIndex || footer != m_hoverFooter) {
                m_hoverIndex = hit;
                m_hoverFooter = footer;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (m_hoverIndex != -1 || m_hoverFooter) {
                m_hoverIndex = -1;
                m_hoverFooter = false;
                Redraw();
            }
            return 0;

        case WM_LBUTTONUP: {
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - kShadowPad;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - kShadowPad;
            bool footer = false;
            const int hit = HitTest(lx, ly, footer);
            const std::wstring folder = m_folderPath;
            std::wstring chosen;
            if (hit >= 0 && static_cast<size_t>(hit) < m_entries.size()) {
                chosen = m_entries[hit].fullPath;
            }
            Hide();
            if (footer) {
                Launcher::Launch(folder);
            } else if (!chosen.empty()) {
                Launcher::Launch(chosen);
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Hide();
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
