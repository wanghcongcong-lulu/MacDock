#include "pch.h"

#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/AppResolver.h"
#include "shell/IconExtractor.h"
#include "ui/MacAppIcons.h"
#include "ui/NotificationCenterWindow.h"
#include "ui/NotificationLayout.h"
#include "ui/TextEditLogic.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

namespace {

constexpr wchar_t kNotifClass[] = L"MacDockNotificationCenter";
constexpr wchar_t kBannerClass[] = L"MacDockNotificationBanner";
constexpr float kPanelW = 352.0f;
constexpr float kPanelH = 640.0f;
constexpr float kShadowPad = 14.0f;
constexpr float kPanelSlideDip = 64.0f;
constexpr float kBannerW = 334.0f;
constexpr float kBannerH = 86.0f;
constexpr float kBannerPad = 12.0f;
constexpr float kBannerExitTrackDip = 260.0f;

constexpr UINT_PTR kTimerTick = 201;
constexpr UINT_PTR kTimerBannerAutoHide = 202;
constexpr UINT_PTR kTimerIdleGpuTrim = 203;
constexpr UINT kMsgNotifIconReady = WM_APP + 77;

D2D1_COLOR_F FallbackAccentForApp(const std::wstring& appName) {
    static constexpr D2D1_COLOR_F kPalette[] = {
        {0.04f, 0.52f, 1.00f, 0.96f},  // Apple Blue
        {0.19f, 0.82f, 0.35f, 0.96f},  // Apple Green
        {1.00f, 0.58f, 0.00f, 0.96f},  // Apple Orange
        {0.69f, 0.32f, 0.87f, 0.96f},  // Apple Purple
        {0.35f, 0.78f, 0.98f, 0.96f},  // Apple Teal
        {1.00f, 0.22f, 0.37f, 0.96f},  // Apple Pink
    };
    const std::wstring low = AppResolver::NormalizeLower(appName);
    if (low.find(L"微信") != std::wstring::npos || low.find(L"wechat") != std::wstring::npos) return kPalette[1];
    if (low.find(L"邮箱") != std::wstring::npos || low.find(L"mail") != std::wstring::npos) return kPalette[0];
    size_t h = std::hash<std::wstring>{}(low);
    return kPalette[h % std::size(kPalette)];
}

void DrawNotificationAppIcon(ID2D1DeviceContext* ctx, const IconBitmap& iconBmp, const std::wstring& appName,
                             const D2D1_RECT_F& rc, float radiusPx, bool dark, float s,
                             IDWriteTextFormat* badgeFmt) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, radiusPx, radiusPx);
    if (!iconBmp.Empty()) {
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::com_ptr<ID2D1Bitmap1> gpuBmp;
        if (SUCCEEDED(ctx->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(iconBmp.width),
                                                    static_cast<UINT32>(iconBmp.height)),
                                        iconBmp.bgra.data(), static_cast<UINT32>(iconBmp.width) * 4,
                                        props, gpuBmp.put())) &&
            gpuBmp) {
            // 柔和圆角底座 + 硬件圆角裁剪，保证透明边缘和异形应用图标在深浅玻璃上都清晰饱满
            winrt::com_ptr<ID2D1SolidColorBrush> plateB, rimB;
            ctx->CreateSolidColorBrush(
                dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f),
                plateB.put());
            ctx->CreateSolidColorBrush(
                dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f),
                rimB.put());
            if (plateB) ctx->FillRoundedRectangle(rr, plateB.get());

            winrt::com_ptr<ID2D1Factory> factory;
            ctx->GetFactory(factory.put());
            winrt::com_ptr<ID2D1RoundedRectangleGeometry> clipGeo;
            bool pushed = false;
            if (factory && SUCCEEDED(factory->CreateRoundedRectangleGeometry(rr, clipGeo.put())) && clipGeo) {
                ctx->PushLayer(D2D1::LayerParameters(rc, clipGeo.get()), nullptr);
                pushed = true;
            }
            const float pad = 1.5f * s;
            const D2D1_RECT_F dst{rc.left + pad, rc.top + pad, rc.right - pad, rc.bottom - pad};
            ctx->DrawBitmap(gpuBmp.get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            if (pushed) ctx->PopLayer();
            if (rimB) ctx->DrawRoundedRectangle(rr, rimB.get(), std::max(0.8f, 0.85f * s));
            return;
        }
    }

    // 优雅兜底：按应用名哈希呈现苹果系统色圆角徽章 + 首字母（不再硬编码千篇一律的蓝色铃铛）
    winrt::com_ptr<ID2D1SolidColorBrush> bgB, whiteB, rimB;
    ctx->CreateSolidColorBrush(FallbackAccentForApp(appName), bgB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), whiteB.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), rimB.put());
    if (bgB) ctx->FillRoundedRectangle(rr, bgB.get());
    if (rimB) ctx->DrawRoundedRectangle(rr, rimB.get(), std::max(0.8f, 0.85f * s));

    std::wstring glyph;
    for (wchar_t ch : appName) {
        if (ch != L' ' && ch != L'\t' && ch != L'[' && ch != L'【') {
            glyph.push_back(ch);
            break;
        }
    }
    if (glyph.empty()) glyph = L"通";
    if (badgeFmt && whiteB) {
        ctx->DrawTextW(glyph.c_str(), static_cast<UINT32>(glyph.size()), badgeFmt, rc, whiteB.get());
    }
}

std::wstring LookupAppPathsExe(const std::wstring& exeName) {
    if (exeName.empty()) return {};
    const std::wstring sub = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + exeName;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        if (RegGetValueW(root, sub.c_str(), nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &bytes) ==
                ERROR_SUCCESS &&
            buf[0] != L'\0') {
            std::wstring p = Str::ExpandEnv(buf);
            if (!p.empty() && p.front() == L'"' && p.back() == L'"' && p.size() >= 2) {
                p = p.substr(1, p.size() - 2);
            }
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        }
    }
    return {};
}

IconBitmap ExtractIconOffThread(const SystemNotificationItem& item) {
    constexpr int kIconPx = 96;
    if (item.preloadedIcon && !item.preloadedIcon->Empty()) {
        return *item.preloadedIcon;
    }
    if (!item.iconPath.empty() && GetFileAttributesW(item.iconPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        IconBitmap b = IconExtractor::ExtractFileImage(item.iconPath, kIconPx);
        if (!b.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(b)) return b;
    }
    if (!item.exePath.empty()) {
        const std::wstring exp = Str::ExpandEnv(item.exePath);
        if (GetFileAttributesW(exp.c_str()) != INVALID_FILE_ATTRIBUTES) {
            IconBitmap b = IconExtractor::Extract(exp, kIconPx);
            if (!b.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(b)) return b;
        }
    }
    if (!item.appId.empty()) {
        if (item.appId.find(L":\\") != std::wstring::npos &&
            GetFileAttributesW(item.appId.c_str()) != INVALID_FILE_ATTRIBUTES) {
            IconBitmap b = IconExtractor::Extract(item.appId, kIconPx);
            if (!b.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(b)) return b;
        }
        const std::wstring target =
            (item.appId.rfind(L"shell:AppsFolder\\", 0) == 0 || item.appId.rfind(L"shell:appsfolder\\", 0) == 0)
                ? item.appId
                : (L"shell:AppsFolder\\" + item.appId);
        IconBitmap b = IconExtractor::Extract(target, kIconPx);
        if (!b.Empty() && !IconExtractor::IsSuspiciousBlankWhiteIcon(b)) return b;
    }

    // 常见浏览器/办公/系统通知经 App Paths 或 MacAppIcons 补齐
    const std::wstring canon = AppResolver::CanonicalAppKey(!item.appId.empty() ? item.appId : item.appName);
    if (canon == L"chrome") {
        const std::wstring p = LookupAppPathsExe(L"chrome.exe");
        if (!p.empty()) return IconExtractor::Extract(p, kIconPx);
    } else if (canon == L"msedge") {
        const std::wstring p = LookupAppPathsExe(L"msedge.exe");
        if (!p.empty()) return IconExtractor::Extract(p, kIconPx);
    } else if (canon == L"firefox") {
        const std::wstring p = LookupAppPathsExe(L"firefox.exe");
        if (!p.empty()) return IconExtractor::Extract(p, kIconPx);
    } else if (canon == L"macdock") {
        wchar_t selfPath[MAX_PATH * 2]{};
        if (GetModuleFileNameW(nullptr, selfPath, ARRAYSIZE(selfPath)) > 0) {
            IconBitmap b = IconExtractor::Extract(selfPath, kIconPx);
            if (!b.Empty()) return b;
        }
    }
    {
        IconBitmap macBmp = MacAppIcons::TryRenderForTarget(item.appId, item.appName, kIconPx);
        if (!macBmp.Empty()) return macBmp;
    }
    if (item.targetHwnd != 0) {
        HWND th = reinterpret_cast<HWND>(item.targetHwnd);
        if (IsWindow(th)) {
            // 仅读取类图标（零跨进程 SendMessage，杜绝微信/CEF 阻塞）
            HICON hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(th, GCLP_HICON));
            if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(th, GCLP_HICONSM));
            if (hIcon) {
                IconBitmap b = IconExtractor::FromHIcon(hIcon, kIconPx);
                if (!b.Empty()) return b;
            }
        }
    }
    return {};
}

}  // namespace

NotificationCenterWindow::~NotificationCenterWindow() {
    if (m_iconState) m_iconState->shuttingDown.store(true);
    if (m_bannerHwnd) {
        KillTimer(m_bannerHwnd, kTimerBannerAutoHide);
        DestroyWindow(m_bannerHwnd);
        m_bannerHwnd = nullptr;
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerTick);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void NotificationCenterWindow::SetSilenceCallbacks(ToggleDndCallback onToggleDnd,
                                                   MuteAppCallback onMuteApp) {
    m_onToggleDnd = std::move(onToggleDnd);
    m_onMuteApp = std::move(onMuteApp);
}

void NotificationCenterWindow::SetPanelCallbacks(std::function<std::vector<WidgetConfig>()> getWidgets,
                                                 std::function<void(const std::vector<WidgetConfig>&)> setWidgets,
                                                 std::function<void()> openGallery) {
    m_getPanelWidgets = std::move(getWidgets);
    m_setPanelWidgets = std::move(setWidgets);
    m_onOpenWidgetGallery = std::move(openGallery);
    ReloadPanelWidgets();
}

void NotificationCenterWindow::SetSilenceState(bool dndEnabled, bool quietHoursActive) {
    const bool changed = (m_dndEnabled != dndEnabled || m_quietHoursActive != quietHoursActive);
    m_dndEnabled = dndEnabled;
    m_quietHoursActive = quietHoursActive;
    if (changed && m_visible && !m_panelClosing) {
        Redraw();
    }
}

void NotificationCenterWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                                          NotificationFeed& feed, NoteChangedCallback onNoteChanged,
                                          ItemActivateCallback onActivateItem, WakeCallback onWake,
                                          IconLookupCallback onLookupIcon) {
    m_host = &host;
    m_gfx = &gfx;
    m_feed = &feed;
    m_onNoteChanged = std::move(onNoteChanged);
    m_onActivateItem = std::move(onActivateItem);
    m_onWake = std::move(onWake);
    m_onLookupIcon = std::move(onLookupIcon);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &NotificationCenterWindow::WndProc;
    wc.lpszClassName = kNotifClass;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = &NotificationCenterWindow::BannerWndProc;
    wc.lpszClassName = kBannerClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kNotifClass,
                             L"MacDockNotificationCenter", WS_POPUP, 0, 0, 380, 670, nullptr, nullptr, hInst,
                             this);
    if (m_hwnd) {
        const BOOL enableBackdrop = TRUE;
        DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
        m_glass.Attach(m_hwnd, host, gfx, true);

        const auto& c = host.GetCompositor();
        m_cardsViewport = c.CreateContainerVisual();
        m_cardsViewport.RelativeSizeAdjustment({1.0f, 1.0f});
        m_cardsClip = c.CreateInsetClip();
        m_cardsViewport.Clip(m_cardsClip);
        m_cardsViewport.IsVisible(false);
        if (m_glass.CardVisual()) {
            m_glass.CardVisual().Children().InsertAtTop(m_cardsViewport);
        }
    }

    m_bannerHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kBannerClass,
        L"MacDockNotificationBanner", WS_POPUP, 0, 0, 360, 112, nullptr, nullptr, hInst, this);
    if (m_bannerHwnd) {
        // 彻底解绑通知横幅的 IME 上下文，确保横幅弹出时绝不干扰前台微信等应用的输入法候选框定位！
        ImmAssociateContext(m_bannerHwnd, nullptr);
        const BOOL enableBackdrop = TRUE;
        DwmSetWindowAttribute(m_bannerHwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop,
                              sizeof(enableBackdrop));
        m_bannerGlass.Attach(m_bannerHwnd, host, gfx, true);
    }
}

void NotificationCenterWindow::WakeAnimLoop() {
    if (m_onWake) m_onWake();
}

void NotificationCenterWindow::InvalidateGpuResources() {
    ClearCardSlotVisuals();
    m_glass.ReleaseSurfaces();
    m_bannerGlass.ReleaseSurfaces();
    m_panelConfigured = false;
    m_bannerConfigured = false;
    m_panelFormatsDpi = 0.0f;
    m_bannerFormatsDpi = 0.0f;
    // 面板组件实例绑定旧设备：销毁并清空去重键，下次 SyncCardSlots -> ConfigurePanelHost 必然重建。
    if (m_widgetHost.release) m_widgetHost.release();
    m_panelHostTypes.clear();
    m_panelHostDims.clear();
    m_panelHostDpi = 0.0f;
}

bool NotificationCenterWindow::IsAnimating() const {
    if (m_bannerVisible && (m_bannerPhase == BannerAnimPhase::Entering || m_bannerPhase == BannerAnimPhase::ExitingLeft)) {
        return true;
    }
    if (m_panelAnimating || m_panelClosing || m_scrollingAnim) return true;
    for (const auto& sl : m_cardSlots) {
        if (sl.dismissing) return true;
        if (std::fabs(sl.yDip.value - sl.yDip.target) > 0.25f || std::fabs(sl.yDip.velocity) > 0.5f) {
            return true;
        }
    }
    return false;
}

void NotificationCenterWindow::EnsurePanelFormats() {
    if (m_bigClockFmt && std::fabs(m_panelFormatsDpi - m_dpiScale) < 0.01f) return;
    m_bigClockFmt =
        m_glass.CreateTextFormat(28.0f, DWRITE_FONT_WEIGHT_LIGHT, DWRITE_TEXT_ALIGNMENT_LEADING, false);
    m_titleFmt = m_glass.CreateTextFormat(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bodyFmt = m_glass.CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    if (m_bodyFmt) {
        m_bodyFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        m_bodyFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    m_centerFmt = m_glass.CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_smallFmt = m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_smallLeadFmt =
        m_glass.CreateTextFormat(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_badgeFmt = m_glass.CreateTextFormat(15.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    if (m_badgeFmt) m_badgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    m_panelFormatsDpi = m_dpiScale;
}

void NotificationCenterWindow::EnsureBannerFormats() {
    if (m_bannerTitleFmt && std::fabs(m_bannerFormatsDpi - m_dpiScale) < 0.01f) return;
    m_bannerTitleFmt =
        m_bannerGlass.CreateTextFormat(12.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bannerBodyFmt =
        m_bannerGlass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bannerBadgeFmt =
        m_bannerGlass.CreateTextFormat(16.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    if (m_bannerBadgeFmt) m_bannerBadgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    m_bannerFormatsDpi = m_dpiScale;
}

std::wstring NotificationCenterWindow::BuildIconCacheKey(const SystemNotificationItem& item) const {
    const std::wstring canon = AppResolver::CanonicalAppKey(
        !item.appId.empty() ? item.appId : (!item.exePath.empty() ? item.exePath : item.appName));
    if (!canon.empty()) return L"canon:" + canon;
    if (!item.iconPath.empty()) return L"ico:" + AppResolver::NormalizeLower(item.iconPath);
    if (!item.exePath.empty()) return L"exe:" + AppResolver::NormalizeLower(item.exePath);
    if (!item.appId.empty()) return L"aid:" + AppResolver::NormalizeLower(item.appId);
    return L"name:" + AppResolver::NormalizeLower(item.appName);
}

bool NotificationCenterWindow::ResolveNotificationIcon(const SystemNotificationItem& item, IconBitmap& outBmp) {
    if (item.preloadedIcon && !item.preloadedIcon->Empty()) {
        outBmp = *item.preloadedIcon;
        return true;
    }
    if (!m_iconState) return false;
    const std::wstring key = BuildIconCacheKey(item);
    {
        std::lock_guard<std::mutex> lk(m_iconState->iconMutex);
        auto it = m_iconState->iconCache.find(key);
        if (it != m_iconState->iconCache.end()) {
            if (!it->second.Empty()) {
                outBmp = it->second;
                return true;
            }
            return false;
        }
    }
    // L0：0 阻塞纯内存查找（Dock 槽位 + 后台托盘缓存 + Mac 系统内置图标）
    if (m_onLookupIcon) {
        IconBitmap fastBmp = m_onLookupIcon(item);
        if (!fastBmp.Empty()) {
            {
                std::lock_guard<std::mutex> lk(m_iconState->iconMutex);
                m_iconState->iconCache[key] = fastBmp;
            }
            outBmp = std::move(fastBmp);
            return true;
        }
    }
    RequestAsyncIconExtract(key, item);
    return false;
}

void NotificationCenterWindow::RequestAsyncIconExtract(const std::wstring& cacheKey,
                                                       const SystemNotificationItem& item) {
    auto state = m_iconState;
    if (!state || state->shuttingDown.load()) return;
    {
        std::lock_guard<std::mutex> lk(state->iconMutex);
        if (state->iconCache.count(cacheKey) > 0 || !state->iconPendingKeys.insert(cacheKey).second) {
            return;
        }
    }
    SystemNotificationItem copy = item;
    HWND panelHwnd = m_hwnd;
    HWND bannerHwnd = m_bannerHwnd;
    std::thread([state = std::move(state), cacheKey, copy = std::move(copy), panelHwnd, bannerHwnd]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        struct ComInitGuard {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            ~ComInitGuard() {
                if (SUCCEEDED(hr)) CoUninitialize();
            }
        } comGuard;
        IconBitmap bmp = ExtractIconOffThread(copy);
        if (!state->shuttingDown.load()) {
            {
                std::lock_guard<std::mutex> lk(state->iconMutex);
                state->iconCache[cacheKey] = bmp;
                state->iconPendingKeys.erase(cacheKey);
            }
            if (!bmp.Empty() && !state->shuttingDown.load()) {
                if (bannerHwnd && IsWindow(bannerHwnd)) PostMessageW(bannerHwnd, kMsgNotifIconReady, 0, 0);
                if (panelHwnd && IsWindow(panelHwnd)) PostMessageW(panelHwnd, kMsgNotifIconReady, 0, 0);
            }
        }
    }).detach();
}

void NotificationCenterWindow::RefreshNotifications(bool triggerAsyncFetch) {
    if (!m_feed) return;
    if (triggerAsyncFetch) {
        m_feed->RequestRefresh();
    }
    std::vector<SystemNotificationItem> fresh = m_feed->Items();
    const auto hist = m_feed->HistoryItems();
    for (const auto& h : hist) {
        bool exists = false;
        for (auto& cur : fresh) {
            if ((h.id != 0 && cur.id == h.id) ||
                (cur.title == h.title && cur.body == h.body && cur.appName == h.appName &&
                 cur.timeText == h.timeText)) {
                if (cur.targetHwnd == 0 && h.targetHwnd != 0) cur.targetHwnd = h.targetHwnd;
                if (cur.exePath.empty() && !h.exePath.empty()) cur.exePath = h.exePath;
                if (cur.iconPath.empty() && !h.iconPath.empty()) cur.iconPath = h.iconPath;
                if (h.arrivalFileTime > cur.arrivalFileTime) cur.arrivalFileTime = h.arrivalFileTime;
                exists = true;
                break;
            }
        }
        if (!exists) {
            fresh.push_back(h);
        }
    }
    // Item 2：全部合并去重后严格按到达时间降序排序（最新消息永远置顶），最后再截断上限 50 条
    notif_layout::SortNotificationsNewestFirst(fresh);
    if (fresh.size() > 50) {
        fresh.resize(50);
    }
    m_items = std::move(fresh);
}

float NotificationCenterWindow::MeasureBodyHeightDip(const std::wstring& body, float maxWidthDip) const {
    if (body.empty()) return 0.0f;
    if (m_gfx && m_gfx->DWriteFactory() && m_bodyFmt) {
        winrt::com_ptr<IDWriteTextLayout> layout;
        if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                body.c_str(), static_cast<UINT32>(body.size()), m_bodyFmt.get(),
                std::max(40.0f, maxWidthDip) * m_dpiScale, 400.0f * m_dpiScale, layout.put())) &&
            layout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                return tm.height / m_dpiScale;
            }
        }
    }
    const int estLines = std::max(1, static_cast<int>((body.size() + 18) / 19));
    return static_cast<float>(estLines) * notif_layout::kSingleLineBodyDip;
}

void NotificationCenterWindow::ClearCardSlotVisuals() {
    if (m_cardsViewport) {
        m_cardsViewport.Children().RemoveAll();
        m_cardsViewport.IsVisible(false);
    }
    m_cardSlots.clear();
}

void NotificationCenterWindow::ReloadPanelWidgets() {
    m_panelWidgets = m_getPanelWidgets ? m_getPanelWidgets() : std::vector<WidgetConfig>{};
    m_panelSizes.clear();
    m_panelSizes.reserve(m_panelWidgets.size());
    for (const auto& w : m_panelWidgets) {
        widget_gallery::WidgetSize sz = widget_gallery::Small;
        // 面板只排标准规格；缺失/非法尺寸按小号放置，不把桌面旧原生尺寸混入网格。
        if (!widget_gallery::ParseSizeToken(w.size, &sz)) sz = widget_gallery::Small;
        m_panelSizes.push_back(sz);
    }
    m_panelHostTypes.clear();
    m_panelHostDims.clear();
    m_panelHostDpi = 0.0f;
}

void NotificationCenterWindow::SyncPanelWidgets() {
    ReloadPanelWidgets();
    if (m_visible && !m_panelClosing) {
        SyncCardSlots(false);
        Redraw();
        WakeAnimLoop();
    }
}

void NotificationCenterWindow::ConfigurePanelHost() {
    if (!m_widgetHost.configure) return;
    std::vector<std::wstring> types;
    types.reserve(m_panelWidgets.size());
    for (const auto& w : m_panelWidgets) types.push_back(w.type);
    std::vector<std::pair<float, float>> dims;
    dims.reserve(m_panelLayout.widgets.size());
    for (const auto& r : m_panelLayout.widgets) dims.emplace_back(r.r - r.l, r.b - r.t);
    if (types == m_panelHostTypes && dims == m_panelHostDims && std::fabs(m_panelHostDpi - m_dpiScale) < 0.01f) {
        return;
    }
    m_panelHostTypes = std::move(types);
    m_panelHostDims = std::move(dims);
    m_panelHostDpi = m_dpiScale;
    m_widgetHost.configure(m_panelWidgets, m_panelHostDims, m_dpiScale, [this](size_t) {
        if (m_visible && !m_panelClosing) {
            Redraw();
            WakeAnimLoop();
        }
    });
}

void NotificationCenterWindow::CommitPanelWidgets() {
    if (m_setPanelWidgets) m_setPanelWidgets(m_panelWidgets);
    SyncCardSlots(false);  // 先按新组件列表重算尺寸，ConfigurePanelHost 由 Sync 统一完成
    Redraw();
    WakeAnimLoop();
}

// 键盘选择/移动/改尺寸后把目标组件滚入视口（与滚轮同一条滚动弹簧）。
void NotificationCenterWindow::RevealPanelWidget(int index) {
    const float target = panel_layout::RevealScroll(m_panelLayout, index, m_scrollSpring.target);
    m_maxScrollDip = m_panelLayout.maxScroll;
    if (std::fabs(target - m_scrollSpring.target) > 0.5f) {
        m_scrollSpring.target = target;
        m_scrollingAnim = true;
    }
    Redraw();
    WakeAnimLoop();
}

int NotificationCenterWindow::WidgetIndexAt(float x, float y) const {
    const auto hit = panel_layout::HitTest(m_panelLayout, x, y, m_scrollSpring.value);
    return (hit.kind == panel_layout::HitWidget || hit.kind == panel_layout::HitWidgetRemove) ? hit.index : -1;
}

void NotificationCenterWindow::FinishWidgetDrag() {
    if (m_dragWidget >= 0 && m_dragMoved && m_dropWidget >= 0 && m_dropWidget != m_dragWidget &&
        m_dragWidget < static_cast<int>(m_panelWidgets.size()) &&
        m_dropWidget < static_cast<int>(m_panelWidgets.size())) {
        WidgetConfig moved = std::move(m_panelWidgets[m_dragWidget]);
        m_panelWidgets.erase(m_panelWidgets.begin() + m_dragWidget);
        m_panelWidgets.insert(m_panelWidgets.begin() + m_dropWidget, std::move(moved));
        m_panelSizes.clear();
        for (const auto& w : m_panelWidgets) {
            widget_gallery::WidgetSize sz = widget_gallery::Small;
            if (!widget_gallery::ParseSizeToken(w.size, &sz)) sz = widget_gallery::Small;
            m_panelSizes.push_back(sz);
        }
        CommitPanelWidgets();
    }
    m_dragWidget = -1;
    m_dropWidget = -1;
    m_dragMoved = false;
}

void NotificationCenterWindow::SyncCardSlots(bool snapPositions, int anchorItem) {
    if (!m_host || !m_cardsViewport) return;
    const auto& c = m_host->GetCompositor();
    const float cardWDip = kPanelW - 28.0f;
    // 左侧为 36px 应用图标预留空间，正文右留 14px，确保 DirectWrite 精确测高不截断不重叠
    const float bodyMaxWDip = cardWDip - 70.0f;

    const panel_layout::Layout oldLayout = m_panelLayout;
    const std::vector<panel_layout::Group> oldGroups = m_groups;
    const std::vector<panel_layout::Row> oldRows = m_rows;

    // 按应用分组：同应用多条收起为「最新一条 + 条数」，点组头展开。
    std::vector<std::wstring> appNames;
    appNames.reserve(m_items.size());
    for (const auto& it : m_items) appNames.push_back(it.appName);
    m_groups = panel_layout::GroupByApp(appNames);
    m_rows = panel_layout::BuildRows(m_groups, m_expandedApps);

    // 保留正在滑出动画中的卡片，复用已有未清除卡片的 Surface 和弹簧状态（零重复测高与重绘！）
    std::unordered_map<uint64_t, CardVisualSlot> prevAlive;
    std::vector<CardVisualSlot> dismissingKeep;
    prevAlive.reserve(m_cardSlots.size());
    for (auto& sl : m_cardSlots) {
        if (sl.dismissing) {
            dismissingKeep.push_back(std::move(sl));
        } else {
            prevAlive.emplace(sl.id, std::move(sl));
        }
    }
    m_cardSlots.clear();

    std::vector<CardVisualSlot> nextAlive;
    std::vector<int> slotRow;
    std::vector<float> itemCardH(m_items.size(), 0.0f);
    nextAlive.reserve(m_rows.size());
    slotRow.reserve(m_rows.size());

    for (int r = 0; r < static_cast<int>(m_rows.size()); ++r) {
        const auto& row = m_rows[r];
        if (row.header || row.item < 0 || row.item >= static_cast<int>(m_items.size())) continue;
        const auto& it = m_items[row.item];
        CardVisualSlot slot;
        auto found = prevAlive.find(it.id);
        if (found != prevAlive.end()) {
            slot = std::move(found->second);
            const bool contentChanged = (slot.item.title != it.title || slot.item.body != it.body ||
                                         slot.item.timeText != it.timeText || slot.item.appName != it.appName ||
                                         (!slot.item.preloadedIcon && it.preloadedIcon));
            slot.item = it;
            if (contentChanged) {
                slot.cleanBody = notif_layout::NormalizePreviewBody(it.body, false);
                slot.rawMeasuredBodyHeightDip =
                    slot.cleanBody.empty() ? 0.0f : MeasureBodyHeightDip(slot.cleanBody, bodyMaxWDip);
                slot.surfaceDirty = true;
            }
        } else {
            slot.id = it.id;
            slot.item = it;
            slot.cleanBody = notif_layout::NormalizePreviewBody(it.body, false);
            slot.rawMeasuredBodyHeightDip =
                slot.cleanBody.empty() ? 0.0f : MeasureBodyHeightDip(slot.cleanBody, bodyMaxWDip);
            slot.surfaceDirty = true;
        }
        slot.itemIndex = row.item;
        slot.stackCount = row.stackCount;
        slot.layoutBodyHeightDip =
            notif_layout::ComputeCardBodyHeightDip(!slot.cleanBody.empty(), slot.rawMeasuredBodyHeightDip);
        slot.bodyTopOffsetDip = notif_layout::kHeaderAndTitleDip;
        slot.cardHeightDip =
            notif_layout::ComputeCardTotalHeightDip(!slot.cleanBody.empty(), slot.rawMeasuredBodyHeightDip);
        itemCardH[row.item] = slot.cardHeightDip;
        nextAlive.push_back(std::move(slot));
        slotRow.push_back(r);
    }

    const std::vector<float> rowHeights = panel_layout::RowHeights(m_rows, itemCardH);
    panel_layout::Layout layout =
        panel_layout::Compute(kPanelW, m_panelHDip, rowHeights, m_panelSizes, m_editingWidgets);

    int beforeAnchorRow = -1;
    int afterAnchorRow = -1;
    if (anchorItem >= 0) {
        beforeAnchorRow = panel_layout::RowOfItem(oldGroups, oldRows, anchorItem);
        afterAnchorRow = panel_layout::RowOfItem(m_groups, m_rows, anchorItem);
    }
    float scroll = m_scrollSpring.value;
    if (anchorItem >= 0) {
        scroll = panel_layout::AnchorScroll(oldLayout, beforeAnchorRow, layout, afterAnchorRow, scroll);
    } else {
        scroll = panel_layout::ClampScroll(layout, scroll);
    }
    m_panelLayout = layout;
    m_maxScrollDip = layout.maxScroll;
    if (snapPositions) {
        m_scrollSpring.Snap(scroll);
    } else {
        m_scrollSpring.target = scroll;
        if (std::fabs(m_scrollSpring.value - m_scrollSpring.target) > 0.5f) m_scrollingAnim = true;
    }

    m_cardsViewport.Children().RemoveAll();
    const float s = m_dpiScale;
    const int targetSurfWPx = std::max(1, static_cast<int>(std::lround(cardWDip * s)));
    const float padPx = m_glass.ShadowPadPx();
    if (m_cardsClip) {
        m_cardsClip.LeftInset(padPx + 12.0f * s);
        m_cardsClip.TopInset(padPx + m_panelLayout.viewportTop * s);
        m_cardsClip.RightInset(padPx + 12.0f * s);
        m_cardsClip.BottomInset(padPx + (m_panelHDip - m_panelLayout.viewportBottom) * s);
    }

    for (size_t i = 0; i < nextAlive.size() && i < slotRow.size(); ++i) {
        auto& sl = nextAlive[i];
        const int row = slotRow[i];
        const bool rowValid = row >= 0 && row < static_cast<int>(m_panelLayout.rowY.size());
        const float targetY = rowValid ? m_panelLayout.rowY[row] : 0.0f;
        if (snapPositions || !sl.yInitialized) {
            sl.yDip.Snap(targetY);
            sl.yInitialized = true;
        } else {
            sl.yDip.target = targetY;
        }

        const int targetSurfHPx = std::max(1, static_cast<int>(std::lround(sl.cardHeightDip * s)));
        if (!sl.visual) {
            sl.visual = c.CreateSpriteVisual();
        }
        if (!sl.surface || sl.surfWPx != targetSurfWPx || sl.surfHPx != targetSurfHPx) {
            sl.surface = m_host->CreateDrawingSurface(targetSurfWPx, targetSurfHPx);
            auto brush = c.CreateSurfaceBrush(sl.surface);
            brush.Stretch(wuc::CompositionStretch::Fill);
            sl.visual.Brush(brush);
            sl.surfWPx = targetSurfWPx;
            sl.surfHPx = targetSurfHPx;
            sl.surfaceDirty = true;
        }
        sl.visual.Size({static_cast<float>(sl.surfWPx), static_cast<float>(sl.surfHPx)});
        if (sl.surfaceDirty) {
            RedrawSingleCardSlot(sl);
        }
        m_cardsViewport.Children().InsertAtTop(sl.visual);
        m_cardSlots.push_back(std::move(sl));
    }

    // 把仍在左滑清除动画中的卡片继续保留在最顶层渲染，直到滑出完成后自动回收
    for (auto& dsl : dismissingKeep) {
        if (dsl.visual) {
            m_cardsViewport.Children().InsertAtTop(dsl.visual);
            m_cardSlots.push_back(std::move(dsl));
        }
    }

    ConfigurePanelHost();
    const bool showCards = (!m_hasDetail && !m_cardSlots.empty());
    m_cardsViewport.IsVisible(showCards);
    if (showCards) {
        ApplyCardSlotTransforms();
    }
}

void NotificationCenterWindow::RedrawSingleCardSlot(CardVisualSlot& slot) {
    if (!m_host || !slot.surface) return;
    slot.surfaceDirty = false;
    const float s = m_dpiScale;
    const float wDip = kPanelW - 28.0f;
    const float hDip = slot.cardHeightDip;
    const float wPx = static_cast<float>(slot.surfWPx);
    const float hPx = static_cast<float>(slot.surfHPx);

    IconBitmap appIcon;
    ResolveNotificationIcon(slot.item, appIcon);

    m_host->Draw(slot.surface, slot.surfWPx, slot.surfHPx, [&](ID2D1DeviceContext* ctx) {
        ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, redB, whiteB;
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.64f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), redB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), whiteB.put());

        const D2D1_RECT_F dr = D2D1::RectF(0.0f, 0.0f, wPx, hPx);
        LiquidGlass::DrawGlassCard(ctx, dr, 13.0f * s, slot.hovered && !slot.dismissing, m_theme.dark, s);

        // 左侧 36×36 DIP 真实圆角应用图标（0 阻塞两级提取）
        const D2D1_RECT_F iconRc = D2D1::RectF(12.0f * s, 12.0f * s, 48.0f * s, 48.0f * s);
        DrawNotificationAppIcon(ctx, appIcon, slot.item.appName, iconRc, 9.0f * s, m_theme.dark, s, m_badgeFmt.get());

        const float textLeft = 56.0f;
        const std::wstring appLbl = slot.item.appName.empty() ? L"系统通知" : slot.item.appName;
        const bool showMutePill = slot.hovered && !slot.dismissing && !slot.item.appName.empty();
        if (m_smallLeadFmt) {
            const float appRight = showMutePill ? (wDip - 98.0f) : (wDip - 86.0f);
            ctx->DrawTextW(appLbl.c_str(), static_cast<UINT32>(appLbl.size()), m_smallLeadFmt.get(),
                           D2D1::RectF(textLeft * s, 8.0f * s, appRight * s, 26.0f * s), subB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (showMutePill) {
            // 悬停卡片时在 × 左侧显示一键「静默应用」胶囊（点击直接加入黑名单，如坚果云等不再弹窗）
            const D2D1_RECT_F muteRc = D2D1::RectF((wDip - 94.0f) * s, 8.0f * s, (wDip - 32.0f) * s, 26.0f * s);
            LiquidGlass::DrawGlassPill(ctx, muteRc, 7.0f * s, slot.hoverMute, slot.hoverMute,
                                       D2D1::ColorF(94 / 255.0f, 92 / 255.0f, 230 / 255.0f, 0.94f), m_theme.dark, s);
            if (m_smallFmt) {
                const wchar_t* muteTxt = L"静默应用";
                ctx->DrawTextW(muteTxt, static_cast<UINT32>(wcslen(muteTxt)), m_smallFmt.get(), muteRc,
                               slot.hoverMute ? whiteB.get() : textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        } else if (m_smallFmt && !slot.item.timeText.empty()) {
            ctx->DrawTextW(slot.item.timeText.c_str(), static_cast<UINT32>(slot.item.timeText.size()),
                           m_smallFmt.get(),
                           D2D1::RectF((wDip - 86.0f) * s, 8.0f * s, (wDip - 30.0f) * s, 26.0f * s), subB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_titleFmt && !slot.item.title.empty()) {
            const std::wstring cleanTitle = notif_layout::NormalizePreviewBody(slot.item.title, true);
            ctx->DrawTextW(cleanTitle.c_str(), static_cast<UINT32>(cleanTitle.size()), m_titleFmt.get(),
                           D2D1::RectF(textLeft * s, 26.0f * s, (wDip - 14.0f) * s, 46.0f * s), textB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_bodyFmt && slot.layoutBodyHeightDip > 0.5f && !slot.cleanBody.empty()) {
            const D2D1_RECT_F bodyRc =
                D2D1::RectF(textLeft * s, slot.bodyTopOffsetDip * s, (wDip - 14.0f) * s,
                            std::min(hDip - 8.0f, slot.bodyTopOffsetDip + slot.layoutBodyHeightDip) * s);
            ctx->DrawTextW(slot.cleanBody.c_str(), static_cast<UINT32>(slot.cleanBody.size()), m_bodyFmt.get(),
                           bodyRc, subB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // 右上角单条清除按钮 ×
        const float cx = (wDip - 18.0f) * s;
        const float cy = 18.0f * s;
        if (slot.hovered && slot.hoverClose && !slot.dismissing) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.0f * s, 9.0f * s), redB.get());
        }
        const float d = 3.2f * s;
        ID2D1SolidColorBrush* xb = (slot.hovered && slot.hoverClose && !slot.dismissing) ? whiteB.get() : subB.get();
        ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), xb, 1.4f * s);
        ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), xb, 1.4f * s);

        // 收起堆叠的条数角标（同应用多条通知只展示最新一条）
        if (slot.stackCount > 1 && m_smallFmt) {
            const std::wstring cnt = L"×" + std::to_wstring(slot.stackCount);
            const D2D1_RECT_F badge = D2D1::RectF((wDip - 46.0f) * s, (hDip - 24.0f) * s,
                                                  (wDip - 12.0f) * s, (hDip - 8.0f) * s);
            LiquidGlass::DrawGlassPill(ctx, badge, 6.0f * s, false, false, m_theme.tooltipText.ToD2D(),
                                       m_theme.dark, s);
            ctx->DrawTextW(cnt.c_str(), static_cast<UINT32>(cnt.size()), m_smallFmt.get(), badge, subB.get());
        }
    });
}

void NotificationCenterWindow::DrawPanelWidgets(ID2D1DeviceContext* ctx) {
    if (!ctx || m_panelWidgets.empty() || !m_widgetHost.draw) return;
    const float s = m_dpiScale;
    const float vp = m_panelLayout.viewportTop;
    const float vb = m_panelLayout.viewportBottom;
    const float scroll = m_scrollSpring.value;
    ctx->PushAxisAlignedClip(D2D1::RectF(14.0f * s, vp * s, (kPanelW - 14.0f) * s, vb * s),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (size_t i = 0; i < m_panelLayout.widgets.size() && i < m_panelWidgets.size(); ++i) {
        const auto& r = m_panelLayout.widgets[i];
        const float h = r.b - r.t;
        const float top = r.t - scroll;  // 相对视口顶部的内容坐标
        if (top + h < -4.0f || top > (vb - vp) + 4.0f) continue;
        const float wPx = (r.r - r.l) * s;
        const float hPx = h * s;
        ctx->SetTransform(D2D1::Matrix3x2F::Translation(r.l * s, (vp + top) * s));
        m_widgetHost.draw(i, ctx, wPx, hPx);
    }
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->PopAxisAlignedClip();
}

void NotificationCenterWindow::DrawPanelScaffold(ID2D1DeviceContext* ctx, ID2D1SolidColorBrush* textB,
                                                 ID2D1SolidColorBrush* subB, ID2D1SolidColorBrush* accentB,
                                                 ID2D1SolidColorBrush* redB) {
    if (!ctx) return;
    const float s = m_dpiScale;
    const float vp = m_panelLayout.viewportTop;
    const float vb = m_panelLayout.viewportBottom;
    const float scroll = m_scrollSpring.value;

    winrt::com_ptr<ID2D1SolidColorBrush> rowBg, whiteB;
    ctx->CreateSolidColorBrush(m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.075f) : D2D1::ColorF(0, 0, 0, 0.055f),
                               rowBg.put());
    ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), whiteB.put());

    ctx->PushAxisAlignedClip(D2D1::RectF(14.0f * s, vp * s, (kPanelW - 14.0f) * s, vb * s),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // 收起堆叠在最新卡片下方露出的层叠条 + 展开组的「应用名 · 收起」行
    for (int i = 0; i < static_cast<int>(m_rows.size()); ++i) {
        const auto& row = m_rows[i];
        const float top = vp + m_panelLayout.rowY[i] - scroll;
        const float h = m_panelLayout.rowH[i];
        if (top + h < vp - 2.0f || top > vb + 2.0f) continue;
        if (row.header) {
            const D2D1_RECT_F hr = D2D1::RectF(14.0f * s, (top + 2.0f) * s, (kPanelW - 14.0f) * s,
                                               (top + h - 4.0f) * s);
            if (rowBg) ctx->FillRoundedRectangle(D2D1::RoundedRect(hr, 8.0f * s, 8.0f * s), rowBg.get());
            const std::wstring app = (row.group >= 0 && row.group < static_cast<int>(m_groups.size()) &&
                                      !m_groups[row.group].app.empty())
                                         ? m_groups[row.group].app
                                         : L"系统通知";
            const int count = (row.group >= 0 && row.group < static_cast<int>(m_groups.size()))
                                  ? static_cast<int>(m_groups[row.group].items.size())
                                  : 0;
            const std::wstring label = app + L" · " + std::to_wstring(count) + L" 条";
            if (m_smallLeadFmt) {
                ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_smallLeadFmt.get(),
                               D2D1::RectF(24.0f * s, (top + 4.0f) * s, (kPanelW - 70.0f) * s,
                                           (top + h - 4.0f) * s),
                               textB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const wchar_t* collapse = L"收起";
                ctx->DrawTextW(collapse, 2, m_smallFmt.get(),
                               D2D1::RectF((kPanelW - 64.0f) * s, (top + 4.0f) * s, (kPanelW - 22.0f) * s,
                                           (top + h - 4.0f) * s),
                               subB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        } else if (row.stackCount > 1) {
            const float cardH = h - panel_layout::kStackPeekDip;
            const int layers = std::min(2, row.stackCount - 1);
            for (int k = 1; k <= layers; ++k) {
                const float inset = 7.0f * static_cast<float>(k);
                const D2D1_RECT_F pr = D2D1::RectF((14.0f + inset) * s, (top + cardH + (k - 1) * 4.0f) * s,
                                                   (kPanelW - 14.0f - inset) * s,
                                                   (top + cardH + (k - 1) * 4.0f + 4.0f) * s);
                if (rowBg) ctx->FillRoundedRectangle(D2D1::RoundedRect(pr, 2.0f * s, 2.0f * s), rowBg.get());
            }
        }
    }

    if (m_panelLayout.showEmptyHint) {
        const auto& r = m_panelLayout.emptyHint;
        const float top = vp + r.t - scroll;
        if (top + (r.b - r.t) >= vp && top <= vb && m_smallLeadFmt) {
            const wchar_t* hint = (m_dndEnabled || m_quietHoursActive) ? L"免打扰中 · 暂无未读通知"
                                                                       : L"暂无未读通知，下方可放置小组件";
            ctx->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), m_smallLeadFmt.get(),
                           D2D1::RectF(r.l * s, (top + 8.0f) * s, r.r * s, (top + 30.0f) * s), subB,
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    // 编辑态：选中描边、移除徽标与拖动落点高亮
    if (m_editingWidgets) {
        for (int i = 0; i < static_cast<int>(m_panelLayout.widgets.size()) &&
                        i < static_cast<int>(m_panelWidgets.size());
             ++i) {
            const auto& r = m_panelLayout.widgets[i];
            const float top = vp + r.t - scroll;
            const D2D1_RECT_F wr = D2D1::RectF(r.l * s, top * s, r.r * s, (top + r.b - r.t) * s);
            const bool target = (m_dragWidget >= 0 && m_dropWidget == i && m_dropWidget != m_dragWidget);
            const bool selected = (m_dragWidget == i && m_dragMoved);
            const bool focused = (m_keyFocus && m_dragWidget < 0 && m_hoverWidget == i);
            if (target || selected || focused) {
                ctx->DrawRoundedRectangle(D2D1::RoundedRect(wr, 13.0f * s, 13.0f * s), accentB,
                                          (target ? 2.4f : focused ? 2.0f : 1.4f) * s);
            }
            const float bx = r.l * s;
            const float by = top * s;
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), 9.0f * s, 9.0f * s), redB);
            const float d = 3.0f * s;
            ctx->DrawLine(D2D1::Point2F(bx - d, by - d), D2D1::Point2F(bx + d, by + d), whiteB.get(), 1.4f * s);
            ctx->DrawLine(D2D1::Point2F(bx + d, by - d), D2D1::Point2F(bx - d, by + d), whiteB.get(), 1.4f * s);
        }
    }
    ctx->PopAxisAlignedClip();

    // 固定底栏：右侧「编辑小组件 / 完成」，编辑态左侧「添加小组件」
    if (!m_hasDetail && m_centerFmt) {
        auto drawBtn = [&](const panel_layout::RectDip& r, const std::wstring& label, bool primary) {
            const D2D1_RECT_F br = D2D1::RectF(r.l * s, r.t * s, r.r * s, r.b * s);
            LiquidGlass::DrawGlassPill(ctx, br, 9.0f * s, false, primary,
                                       D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), m_theme.dark, s);
            ctx->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_centerFmt.get(), br,
                           primary ? whiteB.get() : textB);
        };
        drawBtn(m_panelLayout.editBtn, m_editingWidgets ? L"完成" : L"编辑小组件", m_editingWidgets);
        if (m_panelLayout.editing) drawBtn(m_panelLayout.addBtn, L"添加小组件", false);
    }
}

void NotificationCenterWindow::ApplyCardSlotTransforms() {
    if (!m_cardsViewport) return;
    const float s = m_dpiScale;
    const float padPx = m_glass.ShadowPadPx();
    const float scrollDip = m_scrollSpring.value;

    for (auto& sl : m_cardSlots) {
        if (!sl.visual) continue;
        float shiftXDip = 0.0f;
        float alpha = 1.0f;
        float sc = 1.0f;
        if (sl.dismissing) {
            const float activeSec = std::max(0.0f, sl.dismissElapsedSec - sl.dismissDelaySec);
            const float t = mathx::Clamp(activeSec / 0.21f, 0.0f, 1.0f);
            const float inv = 1.0f - t;
            const float easeOutCubic = 1.0f - inv * inv * inv;
            shiftXDip = -360.0f * easeOutCubic;
            alpha = 1.0f - easeOutCubic;
            sc = 1.0f - 0.04f * easeOutCubic;
        }
        const float screenTop = m_panelLayout.viewportTop + sl.yDip.value - scrollDip;
        const bool inView = (screenTop + sl.cardHeightDip >= m_panelLayout.viewportTop - 8.0f &&
                             screenTop <= m_panelLayout.viewportBottom + 8.0f);
        sl.visual.IsVisible(inView || sl.dismissing);
        if (inView || sl.dismissing) {
            sl.visual.CenterPoint({static_cast<float>(sl.surfWPx) * 0.5f,
                                   static_cast<float>(sl.surfHPx) * 0.5f, 0.0f});
            sl.visual.Scale({sc, sc, 1.0f});
            sl.visual.Offset({padPx + (14.0f + shiftXDip) * s, padPx + screenTop * s, 0.0f});
            sl.visual.Opacity(mathx::Clamp(alpha, 0.0f, 1.0f));
        }
    }
}

void NotificationCenterWindow::Toggle(const std::wstring& quickNote, HMONITOR monitor, float dpiScale,
                                      const Theme& theme) {
    if (m_visible && !m_panelClosing) {
        Hide(true);
        return;
    }
    Show(quickNote, monitor, dpiScale, theme);
}

void NotificationCenterWindow::Show(const std::wstring& quickNote, HMONITOR monitor, float dpiScale,
                                    const Theme& theme) {
    if (!m_hwnd) return;
    KillTimer(m_hwnd, kTimerIdleGpuTrim);
    HideBannerImmediate();

    (void)quickNote;  // 快捷便签作为 note 组件由桌面宿主共享，面板不再单独持有编辑副本
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_hasDetail = false;
    m_panelClosing = false;
    m_panelCloseSec = 0.0f;
    m_panelPointerOver = false;
    m_editingWidgets = false;
    m_keyFocus = false;
    m_hoverWidget = -1;
    m_dragWidget = -1;
    m_dropWidget = -1;
    m_dragMoved = false;
    RefreshNotifications(true);
    ReloadPanelWidgets();

    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        mi.rcWork = mi.rcMonitor;
    }

    const float monHDip = static_cast<float>(mi.rcMonitor.bottom - mi.rcMonitor.top) / m_dpiScale;
    m_panelHDip = std::clamp(monHDip - 64.0f, 320.0f, kPanelH);

    m_glass.ConfigureCard(kPanelW, m_panelHDip, kShadowPad, 22.0f, m_dpiScale, m_theme, 30.0f,
                          m_theme.dark ? 0.36f : 0.48f);
    m_panelConfigured = true;
    EnsurePanelFormats();

    const float padPx = m_glass.ShadowPadPx();

    // 严密夹紧在显示器边界以内（VIS-09）：安全保证 hi >= lo，防止超低分辨率下 std::clamp 断言/溢画
    const int minLeft = static_cast<int>(mi.rcMonitor.left);
    const int maxLeft = std::max(minLeft, static_cast<int>(mi.rcMonitor.right) - m_glass.WindowWidthPx());
    int left = static_cast<int>(mi.rcMonitor.right) - m_glass.WindowWidthPx() + static_cast<int>(padPx) -
               static_cast<int>(12.0f * m_dpiScale);
    left = std::clamp(left, minLeft, maxLeft);

    const int minTop = static_cast<int>(mi.rcMonitor.top);
    const int maxTop = std::max(minTop, static_cast<int>(mi.rcMonitor.bottom) - m_glass.WindowHeightPx());
    int top = static_cast<int>(mi.rcMonitor.top) + static_cast<int>(34.0f * m_dpiScale) - static_cast<int>(padPx);
    top = std::clamp(top, minTop, maxTop);

    SyncCardSlots(true);
    Redraw();

    // 240Hz 纯 GPU 硬件弹性弹入（0 次 SetWindowPos 移动）
    m_panelSlide.Snap(0.0f);
    m_panelSlide.target = 1.0f;
    m_panelAnimating = true;
    m_glass.SetCardTransform(kPanelSlideDip * m_dpiScale, 0.0f, 0.97f, 0.0f);

    m_visible = true;
    SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, m_glass.WindowWidthPx(), m_glass.WindowHeightPx(),
                 SWP_SHOWWINDOW);
    SetForegroundWindow(m_hwnd);
    SetTimer(m_hwnd, kTimerTick, 1500, nullptr);
    WakeAnimLoop();
}

void NotificationCenterWindow::FinishHideImmediate() {
    m_visible = false;
    m_panelClosing = false;
    m_panelAnimating = false;
    m_panelPointerOver = false;
    m_scrollingAnim = false;
    m_editingWidgets = false;
    m_keyFocus = false;
    m_hasDetail = false;
    if (m_widgetHost.release) m_widgetHost.release();
    m_panelHostTypes.clear();
    m_panelHostDims.clear();
    m_panelHostDpi = 0.0f;
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerTick);
        ShowWindow(m_hwnd, SW_HIDE);
        SetTimer(m_hwnd, kTimerIdleGpuTrim, 12000, nullptr);
    }
    m_glass.SetCardTransform(0.0f, 0.0f, 1.0f, 0.0f);
    // 常驻保留面板主 GPU Surface，下次弹开 <0.4ms 瞬出不重建！仅清理已滑出的临时卡片槽
    m_cardSlots.erase(
        std::remove_if(m_cardSlots.begin(), m_cardSlots.end(), [](const CardVisualSlot& s) { return s.dismissing; }),
        m_cardSlots.end());
}

void NotificationCenterWindow::Hide(bool animate) {
    if (!m_visible) return;
    if (!animate || !m_hwnd) {
        FinishHideImmediate();
        return;
    }
    if (m_panelClosing) return;
    m_panelClosing = true;
    m_panelAnimating = true;
    m_panelCloseSec = 0.0f;
    m_dragWidget = -1;
    m_dropWidget = -1;
    KillTimer(m_hwnd, kTimerTick);
    WakeAnimLoop();
}

void NotificationCenterWindow::SyncQuickNote(const std::wstring& quickNote) {
    (void)quickNote;  // 面板 note 组件直接读取桌面宿主的共享便签
    if (m_visible) Redraw();
}

void NotificationCenterWindow::ShowBanner(const SystemNotificationItem& item, HMONITOR monitor, float dpiScale,
                                          const Theme& theme) {
    if (!m_bannerHwnd || (m_visible && !m_panelClosing)) return;
    // UX-20：连续弹出多条实时横幅时自动排队（上限 4 条），避免后一条瞬间冲掉用户正在看的前一条通知
    if (m_bannerVisible) {
        if (m_bannerItem.id == item.id && m_bannerItem.title == item.title && m_bannerItem.body == item.body) {
            return;
        }
        for (const auto& q : m_bannerQueue) {
            if (q.item.id == item.id && q.item.title == item.title && q.item.body == item.body) return;
        }
        if (m_bannerQueue.size() >= 4) m_bannerQueue.pop_front();
        m_bannerQueue.push_back({item, monitor, dpiScale, theme});
        return;
    }
    ShowBannerInternal(item, monitor, dpiScale, theme);
}

void NotificationCenterWindow::ShowBannerInternal(const SystemNotificationItem& item, HMONITOR monitor, float dpiScale,
                                                  const Theme& theme) {
    if (!m_bannerHwnd || (m_visible && !m_panelClosing)) return;
    if (m_bannerExitExpanded) {
        LONG_PTR ex = GetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0) {
            SetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE, ex & ~WS_EX_TRANSPARENT);
        }
        m_bannerExitExpanded = false;
    }

    m_bannerItem = item;
    m_theme = theme;
    m_dpiScale = std::max(1.0f, dpiScale);
    m_bannerHoverClose = false;
    m_bannerPointerOver = false;

    m_bannerGlass.ConfigureCard(kBannerW, kBannerH, kBannerPad, 20.0f, m_dpiScale, m_theme, 30.0f,
                                m_theme.dark ? 0.40f : 0.54f);
    m_bannerConfigured = true;
    EnsureBannerFormats();

    HMONITOR mon = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcMonitor = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    const int padPx = static_cast<int>(m_bannerGlass.ShadowPadPx());
    m_bannerTargetLeftPx =
        mi.rcMonitor.right - m_bannerGlass.WindowWidthPx() + padPx - static_cast<int>(12.0f * m_dpiScale);
    m_bannerTargetTopPx = mi.rcMonitor.top + static_cast<int>(34.0f * m_dpiScale) - padPx;

    m_bannerPhase = BannerAnimPhase::Entering;
    m_bannerExitSec = 0.0f;
    m_bannerSlide.Snap(0.0f);
    m_bannerSlide.target = 1.0f;

    RedrawBanner();

    // 窗口一次性定位到目标位置（向右扩到屏幕最右缘），后续 240Hz 弹出全程 0 次 SetWindowPos、0 次重绘！
    const int winW = std::max(m_bannerGlass.WindowWidthPx(), static_cast<int>(mi.rcMonitor.right - m_bannerTargetLeftPx));
    m_bannerGlass.SetCardTransform(210.0f * m_dpiScale, 0.0f, 0.94f, 0.0f);
    SetWindowPos(m_bannerHwnd, HWND_TOPMOST, m_bannerTargetLeftPx, m_bannerTargetTopPx,
                 winW, m_bannerGlass.WindowHeightPx(),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    SetTimer(m_bannerHwnd, kTimerBannerAutoHide, 5200, nullptr);
    if (m_hwnd) KillTimer(m_hwnd, kTimerIdleGpuTrim);
    m_bannerVisible = true;
    WakeAnimLoop();
}

void NotificationCenterWindow::HideBannerImmediate() {
    if (!m_bannerVisible && m_bannerPhase == BannerAnimPhase::None) return;
    m_bannerVisible = false;
    m_bannerPointerOver = false;
    m_bannerPhase = BannerAnimPhase::None;
    m_bannerExitSec = 0.0f;
    if (m_bannerHwnd) {
        KillTimer(m_bannerHwnd, kTimerBannerAutoHide);
        if (m_bannerExitExpanded) {
            LONG_PTR ex = GetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) != 0) {
                SetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE, ex & ~WS_EX_TRANSPARENT);
            }
            m_bannerExitExpanded = false;
        }
        ShowWindow(m_bannerHwnd, SW_HIDE);
    }
    m_bannerGlass.SetCardTransform(0.0f, 0.0f, 1.0f, 0.0f);
    // 常驻保留横幅 GPU Surface（不调 ReleaseSurfaces），下条通知弹出首帧 0 掉帧！
}

void NotificationCenterWindow::HideBanner(bool animate) {
    if (!m_bannerVisible) return;
    if (!animate || !m_bannerHwnd) {
        HideBannerImmediate();
        return;
    }
    if (m_bannerPhase == BannerAnimPhase::ExitingLeft) return;
    m_bannerPointerOver = false;
    m_bannerPhase = BannerAnimPhase::ExitingLeft;
    m_bannerExitSec = 0.0f;
    KillTimer(m_bannerHwnd, kTimerBannerAutoHide);

    // 一次性左扩滑出轨道 + 加 WS_EX_TRANSPARENT 穿透点击，随后整个 240Hz 左滑清除 0 次 SetWindowPos！
    const int trackPx = static_cast<int>(std::lround(kBannerExitTrackDip * m_dpiScale));
    LONG_PTR ex = GetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TRANSPARENT) == 0) {
        SetWindowLongPtrW(m_bannerHwnd, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT);
    }
    m_bannerExitExpanded = true;
    m_bannerGlass.SetCardTransform(static_cast<float>(trackPx), 0.0f, 1.0f, 1.0f);
    SetWindowPos(m_bannerHwnd, nullptr, m_bannerTargetLeftPx - trackPx, m_bannerTargetTopPx,
                 m_bannerGlass.WindowWidthPx() + trackPx, m_bannerGlass.WindowHeightPx(),
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    WakeAnimLoop();
}

bool NotificationCenterWindow::Step(float dt) {
    const float clampedDt = mathx::Clamp(dt, 0.0005f, 0.033f);
    bool active = false;

    // 1. 右上角实时通知横幅 240Hz 零重绘动画
    if (m_bannerVisible && m_bannerHwnd) {
        if (m_bannerPhase == BannerAnimPhase::Entering) {
            const SpringParams sp = SpringParams::FromResponse(0.22f, 0.86f);
            const bool moving = m_bannerSlide.Step(clampedDt, sp, 0.0008f);
            const float v = mathx::Clamp(m_bannerSlide.value, 0.0f, 1.0f);
            const float dxPx = 210.0f * (1.0f - m_bannerSlide.value) * m_dpiScale;
            m_bannerGlass.SetCardTransform(dxPx, 0.0f, 0.94f + 0.06f * v, v);
            if (!moving) {
                m_bannerPhase = BannerAnimPhase::Idle;
                m_bannerGlass.SetCardTransform(0.0f, 0.0f, 1.0f, 1.0f);
            } else {
                active = true;
            }
        } else if (m_bannerPhase == BannerAnimPhase::ExitingLeft) {
            m_bannerExitSec += clampedDt;
            const float t = mathx::Clamp(m_bannerExitSec / 0.22f, 0.0f, 1.0f);
            if (t >= 1.0f) {
                HideBannerImmediate();
                if (!m_bannerQueue.empty() && !(m_visible && !m_panelClosing)) {
                    PendingBanner next = std::move(m_bannerQueue.front());
                    m_bannerQueue.pop_front();
                    ShowBannerInternal(next.item, next.monitor, next.dpiScale, next.theme);
                    active = true;
                }
            } else {
                const float inv = 1.0f - t;
                const float ease = 1.0f - inv * inv * inv;
                const float trackPx = std::round(kBannerExitTrackDip * m_dpiScale);
                const float curX = trackPx * (1.0f - ease);
                m_bannerGlass.SetCardTransform(curX, 0.0f, 1.0f - 0.045f * ease, 1.0f - ease);
                active = true;
            }
        }
    }

    // 2. 通知中心面板弹出/收起 240Hz 零重绘动画
    if (m_visible && m_hwnd) {
        if (m_panelClosing) {
            m_panelCloseSec += clampedDt;
            const float t = mathx::Clamp(m_panelCloseSec / 0.16f, 0.0f, 1.0f);
            if (t >= 1.0f) {
                FinishHideImmediate();
                return active;
            }
            const float ease = t * t * (3.0f - 2.0f * t);
            m_glass.SetCardTransform(kPanelSlideDip * ease * m_dpiScale, 0.0f, 1.0f - 0.03f * ease, 1.0f - ease);
            active = true;
        } else if (m_panelAnimating) {
            const SpringParams sp = SpringParams::FromResponse(0.20f, 0.88f);
            const bool moving = m_panelSlide.Step(clampedDt, sp, 0.0008f);
            const float v = mathx::Clamp(m_panelSlide.value, 0.0f, 1.0f);
            m_glass.SetCardTransform(kPanelSlideDip * (1.0f - m_panelSlide.value) * m_dpiScale, 0.0f,
                                     0.97f + 0.03f * v, v);
            if (!moving) {
                m_panelAnimating = false;
                m_glass.SetCardTransform(0.0f, 0.0f, 1.0f, 1.0f);
            } else {
                active = true;
            }
        }

        // 3. 统一面板滚动 + 通知卡片弹簧动画（组件随滚动重绘，通知卡片仅更新合成偏移）
        if (!m_hasDetail) {
            bool moving = false;
            bool scrollMoved = false;
            if (m_scrollingAnim) {
                const SpringParams scrSp = SpringParams::FromResponse(0.14f, 0.92f);
                const float prevScroll = m_scrollSpring.value;
                const bool sMov = m_scrollSpring.Step(clampedDt, scrSp, 0.25f);
                if (!sMov) {
                    m_scrollSpring.Snap(m_scrollSpring.target);
                    m_scrollingAnim = false;
                } else {
                    moving = true;
                }
                if (std::fabs(m_scrollSpring.value - prevScroll) > 0.5f) scrollMoved = true;
            }

            const SpringParams ySp = SpringParams::FromResponse(0.20f, 0.86f);
            bool removedAny = false;
            for (auto it = m_cardSlots.begin(); it != m_cardSlots.end();) {
                if (it->dismissing) {
                    it->dismissElapsedSec += clampedDt;
                    if (it->dismissElapsedSec >= it->dismissDelaySec + 0.21f) {
                        if (m_cardsViewport && it->visual) {
                            m_cardsViewport.Children().Remove(it->visual);
                        }
                        it = m_cardSlots.erase(it);
                        removedAny = true;
                        continue;
                    }
                    moving = true;
                } else {
                    if (it->yDip.Step(clampedDt, ySp, 0.20f)) {
                        moving = true;
                    }
                }
                ++it;
            }

            if (moving || removedAny || scrollMoved) {
                ApplyCardSlotTransforms();
                if (scrollMoved || removedAny) Redraw();  // 组件内容绘制在面板前景层，随滚动/空态重绘
                if (removedAny && m_cardSlots.empty()) {
                    if (m_cardsViewport) m_cardsViewport.IsVisible(false);
                }
            }
            active |= moving || scrollMoved;
        }
    }

    return active;
}

void NotificationCenterWindow::RedrawBanner() {
    const float s = m_dpiScale;
    const float wPx = m_bannerGlass.CardWidthPx();
    const float hPx = m_bannerGlass.CardHeightPx();
    const float rPx = std::round(20.0f * s);

    IconBitmap appIcon;
    ResolveNotificationIcon(m_bannerItem, appIcon);

    m_bannerGlass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, closeBg;
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.68f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.22f) : D2D1::ColorF(0, 0, 0, 0.14f), closeBg.put());

        // 左侧 40×40 DIP 真实圆角应用图标（0 阻塞两级提取，替代旧版硬编码蓝色铃铛）
        const D2D1_RECT_F iconRc = D2D1::RectF(14.0f * s, 21.0f * s, 54.0f * s, 61.0f * s);
        DrawNotificationAppIcon(ctx, appIcon, m_bannerItem.appName, iconRc, 10.5f * s, m_theme.dark, s,
                                m_bannerBadgeFmt.get());

        // 应用名 + 标题 + 正文（单行清洗并强制裁剪，杜绝长邮件换行越界）
        const std::wstring appHdr =
            (m_bannerItem.appName.empty() ? L"系统通知" : m_bannerItem.appName) + L" · 刚刚";
        if (m_bannerBodyFmt) {
            ctx->DrawTextW(appHdr.c_str(), static_cast<UINT32>(appHdr.size()), m_bannerBodyFmt.get(),
                           D2D1::RectF(64.0f * s, 12.0f * s, (kBannerW - 36.0f) * s, 29.0f * s), subB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        const std::wstring title =
            m_bannerItem.title.empty() ? L"新消息" : notif_layout::NormalizePreviewBody(m_bannerItem.title, true);
        if (m_bannerTitleFmt) {
            ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_bannerTitleFmt.get(),
                           D2D1::RectF(64.0f * s, 30.0f * s, (kBannerW - 22.0f) * s, 50.0f * s), textB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_bannerBodyFmt && !m_bannerItem.body.empty()) {
            const std::wstring cleanBody = notif_layout::NormalizePreviewBody(m_bannerItem.body, true);
            ctx->DrawTextW(cleanBody.c_str(), static_cast<UINT32>(cleanBody.size()),
                           m_bannerBodyFmt.get(),
                           D2D1::RectF(64.0f * s, 50.0f * s, (kBannerW - 18.0f) * s, 74.0f * s), subB.get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // 右上角关闭按钮 ×
        const float cx = (kBannerW - 18.0f) * s;
        const float cy = 18.0f * s;
        if (m_bannerHoverClose) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.0f * s, 9.0f * s), closeBg.get());
        }
        const float d = 3.5f * s;
        ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), subB.get(), 1.4f * s);
        ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), subB.get(), 1.4f * s);
    });
}

void NotificationCenterWindow::Redraw() {
    const float s = m_dpiScale;
    const float wPx = m_glass.CardWidthPx();
    const float hPx = m_glass.CardHeightPx();
    const float rPx = std::round(22.0f * s);

    SYSTEMTIME now{};
    GetLocalTime(&now);
    static const wchar_t* kDays[] = {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"};

    const bool showCardsLayer = (!m_hasDetail && !m_cardSlots.empty());
    if (m_cardsViewport) {
        m_cardsViewport.IsVisible(showCardsLayer);
    }

    IconBitmap detailIcon;
    if (m_hasDetail) {
        ResolveNotificationIcon(m_detailItem, detailIcon);
    }

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> outerB, innerB, cardBg, cardHover, textB, subB, accentB, redB,
            greenB, whiteB, trackB;
        ctx->CreateSolidColorBrush(m_theme.outerBorder.ToD2D(), outerB.put());
        ctx->CreateSolidColorBrush(m_theme.innerTop.ToD2D(), innerB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.08f) : D2D1::ColorF(0, 0, 0, 0.055f), cardBg.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.095f), cardHover.put());
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.64f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), redB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.94f), greenB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), whiteB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.12f), trackB.put());

        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        // 1. 顶部实时时间与日期头卡
        const D2D1_RECT_F hdrCard = D2D1::RectF(14.0f * s, 14.0f * s, (kPanelW - 14.0f) * s, 82.0f * s);
        LiquidGlass::DrawGlassCard(ctx, hdrCard, 13.0f * s, false, m_theme.dark, s);
        wchar_t timeBuf[32]{};
        swprintf_s(timeBuf, L"%02u:%02u:%02u", now.wHour, now.wMinute, now.wSecond);
        if (m_bigClockFmt) {
            ctx->DrawTextW(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), m_bigClockFmt.get(),
                           D2D1::RectF(24.0f * s, 18.0f * s, 190.0f * s, 54.0f * s), textB.get());
        }
        wchar_t dateBuf[64]{};
        swprintf_s(dateBuf, L"%u年%u月%u日 %s", now.wYear, now.wMonth, now.wDay,
                   kDays[std::clamp<int>(now.wDayOfWeek, 0, 6)]);
        if (m_smallLeadFmt) {
            ctx->DrawTextW(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), m_smallLeadFmt.get(),
                           D2D1::RectF(24.0f * s, 56.0f * s, 210.0f * s, 76.0f * s), subB.get());
        }

        // 右上角第一行：「刷新」与「全部清除」液态玻璃胶囊按钮
        const D2D1_RECT_F btnClear = D2D1::RectF(252.0f * s, 20.0f * s, (kPanelW - 22.0f) * s, 44.0f * s);
        LiquidGlass::DrawGlassPill(ctx, btnClear, 8.0f * s, false, !m_items.empty(),
                                   D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), m_theme.dark, s);
        if (m_centerFmt) {
            const wchar_t* clrTxt = L"全部清除";
            ctx->DrawTextW(clrTxt, static_cast<UINT32>(wcslen(clrTxt)), m_centerFmt.get(), btnClear,
                           m_items.empty() ? subB.get() : whiteB.get());
        }
        const D2D1_RECT_F btnRef = D2D1::RectF(202.0f * s, 20.0f * s, 246.0f * s, 44.0f * s);
        LiquidGlass::DrawGlassPill(ctx, btnRef, 8.0f * s, false, false,
                                   D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), m_theme.dark, s);
        if (m_centerFmt) {
            ctx->DrawTextW(L"刷新", 2, m_centerFmt.get(), btnRef, textB.get());
        }
        // 右上角第二行：「免打扰模式 / 静默时段中」一键开关胶囊（macOS 专注模式靛紫色）
        const bool silenceActive = m_dndEnabled || m_quietHoursActive;
        const D2D1_RECT_F btnDnd = D2D1::RectF(202.0f * s, 50.0f * s, (kPanelW - 22.0f) * s, 74.0f * s);
        LiquidGlass::DrawGlassPill(ctx, btnDnd, 8.0f * s, false, silenceActive,
                                   D2D1::ColorF(94 / 255.0f, 92 / 255.0f, 230 / 255.0f, 0.95f), m_theme.dark, s);
        if (m_centerFmt) {
            const wchar_t* dndTxt = m_dndEnabled ? L"免打扰已开" : (m_quietHoursActive ? L"静默时段中" : L"免打扰模式");
            ctx->DrawTextW(dndTxt, static_cast<UINT32>(wcslen(dndTxt)), m_centerFmt.get(), btnDnd,
                           silenceActive ? whiteB.get() : textB.get());
        }

        if (m_hasDetail) {
                const D2D1_RECT_F backBtn = D2D1::RectF(14.0f * s, 134.0f * s, 108.0f * s, 162.0f * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(backBtn, 8.0f * s, 8.0f * s), cardHover.get());
                if (m_centerFmt) {
                    const wchar_t* bk = L"← 返回列表";
                    ctx->DrawTextW(bk, static_cast<UINT32>(wcslen(bk)), m_centerFmt.get(), backBtn, textB.get());
                }
                const D2D1_RECT_F jumpBtn =
                    D2D1::RectF(114.0f * s, 134.0f * s, (kPanelW - 116.0f) * s, 162.0f * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(jumpBtn, 8.0f * s, 8.0f * s), accentB.get());
                if (m_centerFmt) {
                    const wchar_t* jp = L"定位对应窗口 ↗";
                    ctx->DrawTextW(jp, static_cast<UINT32>(wcslen(jp)), m_centerFmt.get(), jumpBtn, whiteB.get());
                }
                const D2D1_RECT_F delBtn =
                    D2D1::RectF((kPanelW - 110.0f) * s, 134.0f * s, (kPanelW - 14.0f) * s, 162.0f * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(delBtn, 8.0f * s, 8.0f * s), redB.get());
                if (m_centerFmt) {
                    const wchar_t* dl = L"清除此通知";
                    ctx->DrawTextW(dl, static_cast<UINT32>(wcslen(dl)), m_centerFmt.get(), delBtn, whiteB.get());
                }

                const D2D1_RECT_F detailCard =
                    D2D1::RectF(14.0f * s, 172.0f * s, (kPanelW - 14.0f) * s, (m_panelHDip - 16.0f) * s);
                ctx->FillRoundedRectangle(D2D1::RoundedRect(detailCard, 12.0f * s, 12.0f * s), cardBg.get());

                // 详情页顶部真实圆角应用图标 (28×28 DIP)
                const D2D1_RECT_F detIcoRc = D2D1::RectF(26.0f * s, 182.0f * s, 54.0f * s, 210.0f * s);
                DrawNotificationAppIcon(ctx, detailIcon, m_detailItem.appName, detIcoRc, 7.5f * s, m_theme.dark, s,
                                        m_badgeFmt.get());

                const std::wstring meta =
                    (m_detailItem.appName.empty() ? L"系统通知" : m_detailItem.appName) + L"  ·  " +
                    m_detailItem.timeText;
                if (m_smallLeadFmt) {
                    ctx->DrawTextW(meta.c_str(), static_cast<UINT32>(meta.size()), m_smallLeadFmt.get(),
                                   D2D1::RectF(62.0f * s, 186.0f * s, (kPanelW - 112.0f) * s, 206.0f * s),
                                   accentB.get());
                }
                if (!m_detailItem.appName.empty()) {
                    const D2D1_RECT_F detailMuteBtn =
                        D2D1::RectF((kPanelW - 106.0f) * s, 182.0f * s, (kPanelW - 24.0f) * s, 206.0f * s);
                    LiquidGlass::DrawGlassPill(ctx, detailMuteBtn, 7.0f * s, false, false,
                                               D2D1::ColorF(94 / 255.0f, 92 / 255.0f, 230 / 255.0f, 0.94f),
                                               m_theme.dark, s);
                    if (m_smallFmt) {
                        const wchar_t* dm = L"静默此应用";
                        ctx->DrawTextW(dm, static_cast<UINT32>(wcslen(dm)), m_smallFmt.get(), detailMuteBtn,
                                       textB.get());
                    }
                }
                if (m_titleFmt) {
                    ctx->DrawTextW(m_detailItem.title.c_str(), static_cast<UINT32>(m_detailItem.title.size()),
                                   m_titleFmt.get(),
                                   D2D1::RectF(26.0f * s, 218.0f * s, (kPanelW - 26.0f) * s, 244.0f * s),
                                   textB.get());
                }
                if (m_bodyFmt) {
                    const std::wstring body =
                        m_detailItem.body.empty() ? L"（该通知无附加正文）" : m_detailItem.body;
                    ctx->DrawTextW(body.c_str(), static_cast<UINT32>(body.size()), m_bodyFmt.get(),
                                   D2D1::RectF(26.0f * s, 250.0f * s, (kPanelW - 26.0f) * s,
                                               (m_panelHDip - 28.0f) * s),
                                   textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
        } else {
            DrawPanelWidgets(ctx);
            DrawPanelScaffold(ctx, textB.get(), subB.get(), accentB.get(), redB.get());
        }
    });
}

LRESULT CALLBACK NotificationCenterWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    NotificationCenterWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<NotificationCenterWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<NotificationCenterWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK NotificationCenterWindow::BannerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    NotificationCenterWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<NotificationCenterWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<NotificationCenterWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleBannerMessage(hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT NotificationCenterWindow::HandleBannerMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgNotifIconReady) {
        if (m_bannerVisible && m_bannerPhase != BannerAnimPhase::ExitingLeft) {
            RedrawBanner();
        }
        return 0;
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_IME_SETCONTEXT:
            return 0;

        case WM_TIMER:
            if (wParam == kTimerBannerAutoHide) {
                if (!m_bannerPointerOver) HideBanner(true);
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!m_bannerPointerOver) {
                m_bannerPointerOver = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            const float padDip = m_bannerGlass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const bool hc = (lx >= kBannerW - 30.0f && lx <= kBannerW - 6.0f && ly >= 6.0f && ly <= 30.0f);
            if (hc != m_bannerHoverClose) {
                m_bannerHoverClose = hc;
                RedrawBanner();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            // 无论动画处于何阶段都必须无条件清零 m_bannerPointerOver，防止指针状态泄漏永久卡死后续横幅排队与自动隐藏！
            m_bannerPointerOver = false;
            if (m_bannerHoverClose) {
                m_bannerHoverClose = false;
                if (m_bannerVisible) RedrawBanner();
            }
            if (m_bannerVisible && m_bannerPhase == BannerAnimPhase::Idle) {
                SetTimer(hwnd, kTimerBannerAutoHide, 2200, nullptr);
            }
            return 0;

        case WM_LBUTTONUP: {
            const float padDip = m_bannerGlass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            const bool hc = (lx >= kBannerW - 30.0f && lx <= kBannerW - 6.0f && ly >= 6.0f && ly <= 30.0f);
            const SystemNotificationItem clicked = m_bannerItem;
            HideBanner(true);
            if (!hc && m_onActivateItem) m_onActivateItem(clicked);
            return 0;
        }

        case WM_RBUTTONUP: {
            KillTimer(hwnd, kTimerBannerAutoHide);
            const SystemNotificationItem target = m_bannerItem;
            HMENU menu = CreatePopupMenu();
            if (menu) {
                if (!target.appName.empty()) {
                    const std::wstring muteLbl = L"静默「" + target.appName + L"」的所有通知";
                    AppendMenuW(menu, MF_STRING, 101, muteLbl.c_str());
                }
                AppendMenuW(menu, MF_STRING, 102, m_dndEnabled ? L"关闭免打扰模式" : L"开启免打扰模式");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 103, L"关闭此条横幅");
                POINT pt{};
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y,
                                                0, hwnd, nullptr);
                DestroyMenu(menu);
                if (cmd == 101 && !target.appName.empty()) {
                    HideBanner(true);
                    if (m_onMuteApp) m_onMuteApp(target.appName);
                } else if (cmd == 102) {
                    HideBanner(true);
                    if (m_onToggleDnd) m_onToggleDnd();
                } else if (cmd == 103) {
                    HideBanner(true);
                } else if (m_bannerVisible) {
                    SetTimer(hwnd, kTimerBannerAutoHide, 2800, nullptr);
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT NotificationCenterWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == kMsgNotifIconReady) {
        if (m_visible && !m_panelClosing) {
            if (m_hasDetail) {
                Redraw();
            } else {
                for (auto& sl : m_cardSlots) {
                    if (!sl.dismissing) RedrawSingleCardSlot(sl);
                }
            }
        }
        return 0;
    }

    auto panelPoint = [&](float& lx, float& ly) {
        const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
        lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
        ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
    };

    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && !m_contextMenuOpen) Hide(true);
            return 0;

        case WM_TIMER:
            if (wParam == kTimerIdleGpuTrim) {
                KillTimer(hwnd, kTimerIdleGpuTrim);
                if (!m_visible && !m_bannerVisible && m_bannerPhase == BannerAnimPhase::None) {
                    InvalidateGpuResources();
                }
                return 0;
            }
            if (wParam == kTimerTick && m_visible && !m_panelClosing) {
                // 240Hz 卡片清除/补位动画进行中不打断帧率，等动画静止再刷新秒钟和列表
                if (IsAnimating()) return 0;
                if (!m_hasDetail) {
                    RefreshNotifications(false);
                    std::wstring sig;
                    sig.reserve(m_items.size() * 32);
                    for (const auto& it : m_items) {
                        sig += std::to_wstring(it.id);
                        sig.push_back(L'|');
                        sig += it.appName;
                        sig.push_back(L'|');
                        sig += it.title;
                        sig.push_back(L'|');
                        sig += it.timeText;
                        sig.push_back(L'|');
                        sig += it.body;
                        sig.push_back(L'\n');
                    }
                    if (sig != m_itemsSig) {
                        m_itemsSig = std::move(sig);
                        SyncCardSlots(false);
                    }
                }
                if (m_widgetHost.tick) m_widgetHost.tick();
                Redraw();
            }
            return 0;

        case WM_MOUSEWHEEL: {
            if (!m_hasDetail) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                // 滚动范围由整个面板内容决定（通知行 + 组件网格），不是单个通知组（集成边界①）。
                m_scrollSpring.target =
                    mathx::Clamp(m_scrollSpring.target - (delta > 0 ? 54.0f : -54.0f), 0.0f,
                                 std::max(0.0f, m_panelLayout.maxScroll));
                m_maxScrollDip = m_panelLayout.maxScroll;
                m_scrollingAnim = true;
                WakeAnimLoop();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            float lx = 0.0f, ly = 0.0f;
            panelPoint(lx, ly);
            if (!m_hasDetail && m_editingWidgets) {
                const auto hit = panel_layout::HitTest(m_panelLayout, lx, ly, m_scrollSpring.value);
                if (hit.kind == panel_layout::HitWidget) {
                    m_dragWidget = hit.index;
                    m_dropWidget = hit.index;
                    m_dragMoved = false;
                    m_dragStartX = lx;
                    m_dragStartY = ly;
                    SetCapture(hwnd);
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!m_panelPointerOver) {
                m_panelPointerOver = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            float lx = 0.0f, ly = 0.0f;
            panelPoint(lx, ly);
            m_panelMouseX = lx;
            m_panelMouseY = ly;

            if (m_dragWidget >= 0 && m_editingWidgets) {
                if (!m_dragMoved && (std::fabs(lx - m_dragStartX) > 5.0f || std::fabs(ly - m_dragStartY) > 5.0f)) {
                    m_dragMoved = true;
                }
                if (m_dragMoved) {
                    const float contentY = ly - m_panelLayout.viewportTop + m_scrollSpring.value;
                    const int drop = panel_layout::DropIndex(m_panelLayout, lx, contentY);
                    if (drop != m_dropWidget) {
                        m_dropWidget = drop;
                        Redraw();
                    }
                }
                return 0;
            }

            if (!m_hasDetail) {
                const auto hit = panel_layout::HitTest(m_panelLayout, lx, ly, m_scrollSpring.value);
                const bool overRow = hit.kind == panel_layout::HitRow && hit.index >= 0 &&
                                     hit.index < static_cast<int>(m_rows.size()) && !m_rows[hit.index].header;
                const int hoveredItem = overRow ? m_rows[hit.index].item : -1;
                const float cardW = kPanelW - 28.0f;
                const float scrollDip = m_scrollSpring.value;
                for (auto& sl : m_cardSlots) {
                    if (sl.dismissing) continue;
                    const float topY = m_panelLayout.viewportTop + sl.yDip.value - scrollDip;
                    const bool hov = (sl.itemIndex == hoveredItem);
                    const bool hcl = hov && (lx >= 14.0f + cardW - 28.0f && lx <= 14.0f + cardW - 8.0f &&
                                             ly >= topY + 8.0f && ly <= topY + 28.0f);
                    const bool hmu = hov && !sl.item.appName.empty() &&
                                     (lx >= 14.0f + cardW - 94.0f && lx <= 14.0f + cardW - 32.0f &&
                                      ly >= topY + 8.0f && ly <= topY + 26.0f);
                    if (hov != sl.hovered || hcl != sl.hoverClose || hmu != sl.hoverMute) {
                        sl.hovered = hov;
                        sl.hoverClose = hcl;
                        sl.hoverMute = hmu;
                        // 仅重绘状态改变的那 1 张独立小卡片 Surface（绝不重绘整张面板！）
                        RedrawSingleCardSlot(sl);
                    }
                }
                const int wh = (hit.kind == panel_layout::HitWidget || hit.kind == panel_layout::HitWidgetRemove)
                                   ? hit.index
                                   : -1;
                if (wh != m_hoverWidget) {
                    m_hoverWidget = wh;
                    m_keyFocus = false;
                    if (m_editingWidgets) Redraw();
                }
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            m_panelPointerOver = false;
            if (!m_keyFocus) m_hoverWidget = -1;
            if (!m_hasDetail) {
                for (auto& sl : m_cardSlots) {
                    if (!sl.dismissing && (sl.hovered || sl.hoverClose || sl.hoverMute)) {
                        sl.hovered = false;
                        sl.hoverClose = false;
                        sl.hoverMute = false;
                        RedrawSingleCardSlot(sl);
                    }
                }
                if (m_editingWidgets) Redraw();
            }
            return 0;

        case WM_RBUTTONUP: {
            float lx = 0.0f, ly = 0.0f;
            panelPoint(lx, ly);
            if (m_hasDetail) return 0;
            const auto hit = panel_layout::HitTest(m_panelLayout, lx, ly, m_scrollSpring.value);
            if (m_editingWidgets && (hit.kind == panel_layout::HitWidget ||
                                     hit.kind == panel_layout::HitWidgetRemove) &&
                hit.index >= 0 && hit.index < static_cast<int>(m_panelWidgets.size())) {
                const int idx = hit.index;
                const WidgetConfig& wc = m_panelWidgets[idx];
                const widget_gallery::WidgetDescriptor* desc = widget_gallery::FindBuiltin(wc.type);
                std::vector<widget_gallery::WidgetSize> supported;
                if (m_widgetHost.sizes) {
                    supported = m_widgetHost.sizes(wc);
                } else if (desc) {
                    supported = desc->sizes;
                }
                HMENU menu = CreatePopupMenu();
                if (!menu) return 0;
                UINT cmdId = 301;
                {
                    for (widget_gallery::WidgetSize sz : supported) {
                        const std::wstring token(widget_gallery::SizeToken(sz));
                        const wchar_t* label = (sz == widget_gallery::Small) ? L"小号 (1×1)"
                                              : (sz == widget_gallery::Medium) ? L"中号 (2×1)"
                                                                               : L"大号 (2×2)";
                        UINT flags = MF_STRING;
                        if (wc.size == token) flags |= MF_CHECKED;
                        AppendMenuW(menu, flags, cmdId, label);
                        ++cmdId;
                    }
                }
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 310, L"移除此小组件");
                POINT pt{};
                GetCursorPos(&pt);
                m_contextMenuOpen = true;
                const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0,
                                                hwnd, nullptr);
                m_contextMenuOpen = false;
                DestroyMenu(menu);
                if (cmd >= 301 && cmd < 310) {
                    const size_t sizeIdx = cmd - 301;
                    if (sizeIdx < supported.size()) {
                        m_panelWidgets[idx].size = std::wstring(widget_gallery::SizeToken(supported[sizeIdx]));
                        CommitPanelWidgets();
                    }
                } else if (cmd == 310) {
                    m_panelWidgets.erase(m_panelWidgets.begin() + idx);
                    m_panelSizes.erase(m_panelSizes.begin() + idx);
                    m_hoverWidget = -1;
                    CommitPanelWidgets();
                }
                return 0;
            }

            if (hit.kind == panel_layout::HitRow && hit.index >= 0 &&
                hit.index < static_cast<int>(m_rows.size()) && !m_rows[hit.index].header) {
                const int item = m_rows[hit.index].item;
                if (item < 0 || item >= static_cast<int>(m_items.size())) return 0;
                const SystemNotificationItem target = m_items[item];
                HMENU menu = CreatePopupMenu();
                if (menu) {
                    AppendMenuW(menu, MF_STRING, 201, L"定位并打开窗口");
                    if (!target.appName.empty()) {
                        const std::wstring muteLbl = L"静默「" + target.appName + L"」的所有通知";
                        AppendMenuW(menu, MF_STRING, 202, muteLbl.c_str());
                    }
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, 203, L"清除此条通知");
                    POINT pt{};
                    GetCursorPos(&pt);
                    m_contextMenuOpen = true;
                    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y,
                                                    0, hwnd, nullptr);
                    m_contextMenuOpen = false;
                    DestroyMenu(menu);
                    if (cmd == 201) {
                        Hide(false);
                        if (m_onActivateItem) m_onActivateItem(target);
                    } else if (cmd == 202 && !target.appName.empty()) {
                        if (m_onMuteApp) m_onMuteApp(target.appName);
                        RefreshNotifications(false);
                        SyncCardSlots(false);
                        Redraw();
                        WakeAnimLoop();
                    } else if (cmd == 203) {
                        if (m_feed) m_feed->Dismiss(target.id);
                        RefreshNotifications(false);
                        SyncCardSlots(false);
                        Redraw();
                        WakeAnimLoop();
                    }
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (m_dragWidget >= 0) {
                if (GetCapture() == hwnd) ReleaseCapture();
                FinishWidgetDrag();
                return 0;
            }

            float lx = 0.0f, ly = 0.0f;
            panelPoint(lx, ly);

            // 全部清除按钮（240Hz 纯 GPU 瀑布流交错左滑清除，0 次 D2D 重绘！）
            if (lx >= 252.0f && lx <= kPanelW - 22.0f && ly >= 20.0f && ly <= 44.0f) {
                if (m_feed) m_feed->ClearAll();
                m_items.clear();
                m_itemsSig.clear();
                m_hasDetail = false;
                if (!m_cardSlots.empty()) {
                    int visRank = 0;
                    for (auto& sl : m_cardSlots) {
                        if (!sl.dismissing) {
                            sl.dismissing = true;
                            sl.dismissElapsedSec = 0.0f;
                            sl.dismissDelaySec = std::min(0.14f, visRank * 0.022f);
                            ++visRank;
                        }
                    }
                    RefreshNotifications(false);
                    SyncCardSlots(false);
                    Redraw();  // 仅更新顶部未读计数与全部清除按钮色
                    WakeAnimLoop();
                } else {
                    ClearCardSlotVisuals();
                    m_scrollSpring.Snap(0.0f);
                    SyncCardSlots(true);
                    Redraw();
                }
                return 0;
            }
            // 刷新按钮
            if (lx >= 202.0f && lx <= 246.0f && ly >= 20.0f && ly <= 44.0f) {
                RefreshNotifications(true);
                SyncCardSlots(false);
                Redraw();
                WakeAnimLoop();
                return 0;
            }
            // 一键免打扰开关
            if (lx >= 202.0f && lx <= kPanelW - 22.0f && ly >= 50.0f && ly <= 74.0f) {
                if (m_onToggleDnd) m_onToggleDnd();
                Redraw();
                return 0;
            }

            if (m_hasDetail) {
                if (lx >= 14.0f && lx <= 108.0f && ly >= 134.0f && ly <= 162.0f) {
                    m_hasDetail = false;
                    SyncCardSlots(true);
                    Redraw();
                    return 0;
                }
                if (lx >= 114.0f && lx <= kPanelW - 116.0f && ly >= 134.0f && ly <= 162.0f) {
                    const SystemNotificationItem target = m_detailItem;
                    Hide(false);
                    if (m_onActivateItem) m_onActivateItem(target);
                    return 0;
                }
                if (lx >= kPanelW - 110.0f && lx <= kPanelW - 14.0f && ly >= 134.0f && ly <= 162.0f) {
                    if (m_feed) m_feed->Dismiss(m_detailItem.id);
                    m_hasDetail = false;
                    RefreshNotifications(false);
                    SyncCardSlots(true);
                    Redraw();
                    return 0;
                }
                if (!m_detailItem.appName.empty() && lx >= kPanelW - 106.0f && lx <= kPanelW - 24.0f &&
                    ly >= 182.0f && ly <= 206.0f) {
                    const std::wstring appToMute = m_detailItem.appName;
                    m_hasDetail = false;
                    if (m_onMuteApp) m_onMuteApp(appToMute);
                    RefreshNotifications(false);
                    SyncCardSlots(true);
                    Redraw();
                    return 0;
                }
                return 0;
            }

            const auto hit = panel_layout::HitTest(m_panelLayout, lx, ly, m_scrollSpring.value);
            switch (hit.kind) {
                case panel_layout::HitEdit:
                    m_editingWidgets = !m_editingWidgets;
                    m_hoverWidget = -1;
                    m_dragWidget = -1;
                    m_dropWidget = -1;
                    SyncCardSlots(true);
                    Redraw();
                    return 0;
                case panel_layout::HitAdd:
                    if (m_onOpenWidgetGallery) m_onOpenWidgetGallery();
                    return 0;
                case panel_layout::HitWidgetRemove:
                    if (hit.index >= 0 && hit.index < static_cast<int>(m_panelWidgets.size())) {
                        m_panelWidgets.erase(m_panelWidgets.begin() + hit.index);
                        m_panelSizes.erase(m_panelSizes.begin() + hit.index);
                        m_hoverWidget = -1;
                        CommitPanelWidgets();
                    }
                    return 0;
                case panel_layout::HitWidget:
                    if (!m_editingWidgets && m_widgetHost.click && hit.index >= 0) {
                        m_widgetHost.click(static_cast<size_t>(hit.index), hit.localX, hit.localY);
                    }
                    return 0;
                case panel_layout::HitRow: {
                    if (hit.index < 0 || hit.index >= static_cast<int>(m_rows.size())) return 0;
                    const auto row = m_rows[hit.index];
                    if (row.header) {
                        if (row.group >= 0 && row.group < static_cast<int>(m_groups.size())) {
                            const std::wstring app = m_groups[row.group].app;
                            auto it = std::find(m_expandedApps.begin(), m_expandedApps.end(), app);
                            int anchor = m_groups[row.group].items.empty() ? -1 : m_groups[row.group].items.front();
                            if (it != m_expandedApps.end()) {
                                m_expandedApps.erase(it);
                            } else {
                                m_expandedApps.push_back(app);
                            }
                            SyncCardSlots(false, anchor);
                            Redraw();
                            WakeAnimLoop();
                        }
                        return 0;
                    }
                    const int item = row.item;
                    if (item < 0 || item >= static_cast<int>(m_items.size())) return 0;
                    if (row.stackCount > 1) {
                        int anchor = item;
                        if (row.group >= 0 && row.group < static_cast<int>(m_groups.size()) &&
                            !m_groups[row.group].items.empty()) {
                            anchor = m_groups[row.group].items.front();
                        }
                        m_expandedApps.push_back(m_items[item].appName);
                        SyncCardSlots(false, anchor);
                        Redraw();
                        WakeAnimLoop();
                        return 0;
                    }

                    const float cardW = kPanelW - 28.0f;
                    const bool hitMute = !m_items[item].appName.empty() &&
                                         (hit.localX >= cardW - 94.0f && hit.localX <= cardW - 32.0f &&
                                          hit.localY >= 8.0f && hit.localY <= 26.0f);
                    if (hitMute) {
                        const std::wstring appToMute = m_items[item].appName;
                        if (m_onMuteApp) m_onMuteApp(appToMute);
                        RefreshNotifications(false);
                        SyncCardSlots(false);
                        Redraw();
                        WakeAnimLoop();
                        return 0;
                    }
                    const bool hitClose = (hit.localX >= cardW - 28.0f && hit.localX <= cardW - 8.0f &&
                                           hit.localY >= 8.0f && hit.localY <= 28.0f);
                    if (hitClose) {
                        // 单条 240Hz 纯 GPU 左滑清除 + 其余卡片丝滑弹簧上移补位（支持连续狂点并发清除！）
                        const uint64_t dismissId = m_items[item].id;
                        for (auto& sl : m_cardSlots) {
                            if (!sl.dismissing && sl.itemIndex == item) {
                                sl.dismissing = true;
                                sl.dismissElapsedSec = 0.0f;
                                sl.dismissDelaySec = 0.0f;
                            }
                        }
                        m_items.erase(m_items.begin() + item);
                        m_itemsSig.clear();
                        if (m_feed) m_feed->Dismiss(dismissId);
                        SyncCardSlots(false);
                        Redraw();  // 仅更新顶部未读计数，卡片全部保留各自 GPU 表面平滑滑出与上移
                        WakeAnimLoop();
                        return 0;
                    }
                    const SystemNotificationItem chosen = m_items[item];
                    // UX-20：长正文或带截断通知点击直接进入详情页阅读全文（含「返回列表 / 定位对应窗口 / 清除此通知」），
                    // 激活原本不可达的详情页视图；短通知仍一键直达原应用！
                    if (chosen.body.size() > 54 || chosen.body.find(L'\n') != std::wstring::npos) {
                        m_detailItem = chosen;
                        m_hasDetail = true;
                        Redraw();
                        return 0;
                    }
                    Hide(false);
                    if (m_onActivateItem) m_onActivateItem(chosen);
                    return 0;
                }
                default:
                    break;
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE) {
                if (m_dragWidget >= 0) {
                    if (GetCapture() == hwnd) ReleaseCapture();
                    m_dragWidget = -1;
                    m_dropWidget = -1;
                    m_dragMoved = false;
                    Redraw();
                } else if (m_editingWidgets) {
                    m_editingWidgets = false;
                    m_keyFocus = false;
                    m_hoverWidget = -1;
                    SyncCardSlots(true);
                    Redraw();
                } else if (m_hasDetail) {
                    m_hasDetail = false;
                    SyncCardSlots(true);
                    Redraw();
                } else {
                    Hide(true);
                }
                return 0;
            }
            // 编辑态键盘：方向键选择，Ctrl+方向键移动，Enter/空格切换到下一个支持的尺寸，Delete 移除。
            if (m_editingWidgets && m_dragWidget < 0 && !m_panelWidgets.empty() && !m_hasDetail) {
                const int count = static_cast<int>(m_panelWidgets.size());
                const int sel = (m_hoverWidget >= 0 && m_hoverWidget < count) ? m_hoverWidget : -1;
                int dir = -1;
                switch (wParam) {
                    case VK_LEFT: dir = panel_layout::DirLeft; break;
                    case VK_RIGHT: dir = panel_layout::DirRight; break;
                    case VK_UP: dir = panel_layout::DirUp; break;
                    case VK_DOWN: dir = panel_layout::DirDown; break;
                    default: break;
                }
                if (dir >= 0) {
                    const auto d = static_cast<panel_layout::Dir>(dir);
                    const bool move = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    if (move && sel >= 0) {
                        const int to = panel_layout::Neighbor(m_panelLayout, sel, d);
                        if (to >= 0 && static_cast<size_t>(sel) < m_panelSizes.size() &&
                            static_cast<size_t>(to) < m_panelSizes.size() &&
                            panel_layout::MoveElement(m_panelWidgets, sel, to)) {
                            panel_layout::MoveElement(m_panelSizes, sel, to);
                            m_hoverWidget = to;
                            m_keyFocus = true;
                            CommitPanelWidgets();
                            RevealPanelWidget(to);
                        }
                    } else {
                        const int next = panel_layout::Neighbor(m_panelLayout, sel, d);
                        if (next >= 0) {
                            m_hoverWidget = next;
                            m_keyFocus = true;
                            RevealPanelWidget(next);
                        }
                    }
                    return 0;
                }
                if ((wParam == VK_RETURN || wParam == VK_SPACE) && sel >= 0) {
                    const WidgetConfig& wc = m_panelWidgets[sel];
                    std::vector<widget_gallery::WidgetSize> supported;
                    if (m_widgetHost.sizes) {
                        supported = m_widgetHost.sizes(wc);
                    } else if (const auto* desc = widget_gallery::FindBuiltin(wc.type)) {
                        supported = desc->sizes;
                    }
                    widget_gallery::WidgetSize cur = widget_gallery::Small;
                    if (!widget_gallery::ParseSizeToken(wc.size, &cur)) cur = widget_gallery::Small;
                    const widget_gallery::WidgetSize next = widget_gallery::NextSize(supported, cur);
                    const std::wstring token(widget_gallery::SizeToken(next));
                    if (token != wc.size) {
                        m_keyFocus = true;
                        m_panelWidgets[sel].size = token;
                        if (static_cast<size_t>(sel) < m_panelSizes.size()) m_panelSizes[sel] = next;
                        CommitPanelWidgets();
                        RevealPanelWidget(sel);
                    }
                    return 0;
                }
            }
            if (m_editingWidgets && m_hoverWidget >= 0 && m_hoverWidget < static_cast<int>(m_panelWidgets.size()) &&
                (wParam == VK_DELETE || wParam == VK_BACK)) {
                const int removed = m_hoverWidget;
                m_panelWidgets.erase(m_panelWidgets.begin() + removed);
                if (static_cast<size_t>(removed) < m_panelSizes.size()) m_panelSizes.erase(m_panelSizes.begin() + removed);
                // 键盘删除后焦点落到原位置的下一张（或新的最后一张），便于连续操作；鼠标删除不保留焦点。
                const int remaining = static_cast<int>(m_panelWidgets.size());
                m_hoverWidget = (m_keyFocus && remaining > 0) ? std::min(removed, remaining - 1) : -1;
                if (m_hoverWidget < 0) m_keyFocus = false;
                CommitPanelWidgets();
                return 0;
            }
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
