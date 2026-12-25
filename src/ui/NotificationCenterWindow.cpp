#include "pch.h"
#include "ui/PanelFit.h"
#include "app/DesignTokens.h"
#include "shell/ClipboardIO.h"

#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/AppResolver.h"
#include "shell/IconExtractor.h"
#include "shell/Launcher.h"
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

int DaysInMonth(int y, int m) {
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int d = kDays[std::clamp(m - 1, 0, 11)];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) d = 29;
    return d;
}

int FirstWeekdayOfMonth(int y, int m) {
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + 1) % 7;
}

void DrawRingGauge(ID2D1DeviceContext* ctx, float cx, float cy, float radius, float stroke, float pct,
                   ID2D1SolidColorBrush* trackBrush, ID2D1SolidColorBrush* fillBrush) {
    ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), trackBrush, stroke);
    const int segs = 36;
    const float clamped = mathx::Clamp(pct / 100.0f, 0.0f, 1.0f);
    const int activeSegs = static_cast<int>(std::lround(segs * clamped));
    for (int i = 0; i < activeSegs; ++i) {
        const float a0 = -mathx::kPi * 0.5f + (2.0f * mathx::kPi * static_cast<float>(i)) / segs;
        const float a1 = -mathx::kPi * 0.5f + (2.0f * mathx::kPi * static_cast<float>(i + 1)) / segs;
        ctx->DrawLine(D2D1::Point2F(cx + std::cos(a0) * radius, cy + std::sin(a0) * radius),
                      D2D1::Point2F(cx + std::cos(a1) * radius, cy + std::sin(a1) * radius), fillBrush,
                      stroke);
    }
}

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
        if (activation_policy::Same(item.targetProof, Launcher::CurrentWindowKey(th))) {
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

void NotificationCenterWindow::SetSilenceState(bool dndEnabled, bool quietHoursActive) {
    const bool changed = (m_dndEnabled != dndEnabled || m_quietHoursActive != quietHoursActive);
    m_dndEnabled = dndEnabled;
    m_quietHoursActive = quietHoursActive;
    if (m_dndEnabled || m_quietHoursActive) {
        ClearPendingBanners();
    }
    if (changed && m_visible && !m_panelClosing) {
        Redraw();
    }
}

void NotificationCenterWindow::ClearPendingBanners() {
    m_bannerQueue.clear();
    HideBannerImmediate();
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
}

bool NotificationCenterWindow::IsAnimating() const {
    if (m_bannerVisible && (m_bannerPhase == BannerAnimPhase::Entering || m_bannerPhase == BannerAnimPhase::ExitingLeft)) {
        return true;
    }
    if (!m_visible) return false;
    if (m_panelAnimating || m_panelClosing) return true;
    if (m_activeTab == 0 && !m_hasDetail) {
        if (m_scrollingAnim && !m_cardSlots.empty()) return true;
        for (const auto& sl : m_cardSlots) {
            if (sl.dismissing) return true;
            if (std::fabs(sl.yDip.value - sl.yDip.target) > 0.25f || std::fabs(sl.yDip.velocity) > 0.5f) {
                return true;
            }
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
    if (m_bannerTitleFmt && std::fabs(m_bannerFormatsDpi - m_bannerScale) < 0.01f) return;
    m_bannerTitleFmt =
        m_bannerGlass.CreateTextFormat(12.6f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bannerBodyFmt =
        m_bannerGlass.CreateTextFormat(11.4f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    m_bannerBadgeFmt =
        m_bannerGlass.CreateTextFormat(16.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    if (m_bannerBadgeFmt) m_bannerBadgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    m_bannerFormatsDpi = m_bannerScale;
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
            if (!SameNotificationOrigin(h, cur)) continue;
            if (SameNotificationRecord(h, cur) ||
                (!IsConfigSaveReceipt(h) && !IsConfigSaveReceipt(cur) &&
                 cur.title == h.title && cur.body == h.body && cur.appName == h.appName &&
                 cur.timeText == h.timeText)) {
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

namespace {
template <class Slots>
bool ConfigReceiptCardsChanged(const Slots& slots, const std::vector<SystemNotificationItem>& rows) {
    for (const auto& slot : slots) {
        if (slot.dismissing || !IsConfigSaveReceipt(slot.item)) continue;
        const auto row=std::find_if(rows.begin(),rows.end(),
            [&slot](const auto& item) { return SameNotificationRecord(item, slot.item) && IsConfigSaveReceipt(item); });
        if (row!=rows.end() && row->title!=slot.item.title) return true;
    }
    return false;
}
} // namespace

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

void NotificationCenterWindow::SyncCardSlots(bool snapPositions) {
    if (!m_host || !m_cardsViewport) return;
    const auto& c = m_host->GetCompositor();
    const float cardWDip = kPanelW - 28.0f;
    // 左侧为 36px 应用图标预留空间，正文右留 14px，确保 DirectWrite 精确测高不截断不重叠
    const float bodyMaxWDip = cardWDip - 70.0f;

    // 保留正在滑出动画中的卡片，复用已有未清除卡片的 Surface 和弹簧状态（零重复测高与重绘！）
    std::unordered_map<uint64_t, CardVisualSlot> prevAlive;
    std::vector<CardVisualSlot> dismissingKeep;
    prevAlive.reserve(m_cardSlots.size());
    for (auto& sl : m_cardSlots) {
        if (sl.dismissing) {
            dismissingKeep.push_back(std::move(sl));
        } else {
            prevAlive.emplace(NotificationCardId(sl.item), std::move(sl));
        }
    }
    m_cardSlots.clear();

    std::vector<notif_layout::CardMeasureInput> inputs;
    inputs.reserve(m_items.size());
    std::vector<CardVisualSlot> nextAlive;
    nextAlive.reserve(m_items.size());

    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto& it = m_items[i];
        CardVisualSlot slot;
        const auto cardKey = NotificationCardId(it);
        auto found = prevAlive.find(cardKey);
        if (found != prevAlive.end() && SameNotificationRecord(found->second.item, it)) {
            slot = std::move(found->second);
            prevAlive.erase(found);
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
            slot.id = cardKey;
            slot.item = it;
            slot.cleanBody = notif_layout::NormalizePreviewBody(it.body, false);
            slot.rawMeasuredBodyHeightDip =
                slot.cleanBody.empty() ? 0.0f : MeasureBodyHeightDip(slot.cleanBody, bodyMaxWDip);
            slot.surfaceDirty = true;
        }
        inputs.push_back({cardKey, i, !slot.cleanBody.empty(), slot.rawMeasuredBodyHeightDip});
        nextAlive.push_back(std::move(slot));
    }

    const auto layout =
        notif_layout::ComputeListLayout(inputs, 14.0f, cardWDip, 136.0f, m_panelHDip - 14.0f, m_scrollSpring.target);
    m_maxScrollDip = layout.maxScrollDip;
    if (snapPositions) {
        m_scrollSpring.Snap(layout.clampedScrollDip);
    } else {
        m_scrollSpring.target = layout.clampedScrollDip;
    }

    m_cardsViewport.Children().RemoveAll();
    const float s = m_dpiScale;
    const int targetSurfWPx = std::max(1, static_cast<int>(std::lround(cardWDip * s)));

    for (size_t i = 0; i < nextAlive.size() && i < layout.cards.size(); ++i) {
        auto& sl = nextAlive[i];
        const auto& box = layout.cards[i];
        sl.bodyTopOffsetDip = box.bodyTopOffsetDip;
        sl.layoutBodyHeightDip = box.bodyHeightDip;
        sl.cardHeightDip = box.hDip;
        const float targetY = box.yDip + layout.clampedScrollDip;  // 绝对列表坐标（渲染时统一减 m_scrollSpring.value）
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

    const bool showCards = (m_activeTab == 0 && !m_hasDetail && !m_cardSlots.empty());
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
        sc.a *= 0.76f;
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
    });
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
        if (sl.dismissing) {
            const float activeSec = std::max(0.0f, sl.dismissElapsedSec - sl.dismissDelaySec);
            const float t = mathx::Clamp(activeSec / 0.21f, 0.0f, 1.0f);
            const float inv = 1.0f - t;
            const float easeOutCubic = 1.0f - inv * inv * inv;
            shiftXDip = -360.0f * easeOutCubic;
            alpha = 1.0f - easeOutCubic;
        }
        const float yDip = sl.yDip.value - scrollDip;
        const bool inView = (yDip + sl.cardHeightDip >= 116.0f && yDip <= m_panelHDip + 20.0f);
        sl.visual.IsVisible(inView || sl.dismissing);
        if (inView || sl.dismissing) {
            sl.visual.CenterPoint({static_cast<float>(sl.surfWPx) * 0.5f,
                                   static_cast<float>(sl.surfHPx) * 0.5f, 0.0f});
            sl.visual.Scale({1.0f, 1.0f, 1.0f});
            sl.visual.Offset({std::round(padPx + (14.0f + shiftXDip) * s), std::round(padPx + yDip * s), 0.0f});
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
    ClearPendingBanners();

    m_note = quickNote;
    m_noteEdit.ResetToEnd(m_note.size());
    m_noteEdit.scrollY = 0.0f;
    m_followNoteCaret = false;
    m_widgetScrollDip = 0.0f;
    m_theme = theme;
    m_editingNote = false;
    m_hasDetail = false;
    m_panelClosing = false;
    m_panelCloseSec = 0.0f;
    m_panelPointerOver = false;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    m_calYear = st.wYear;
    m_calMonth = st.wMonth;
    m_metrics = m_metricsSampler.SampleMetrics(true);
    RefreshNotifications(true);

    LayoutPanel(monitor,dpiScale,true);
    SetForegroundWindow(m_hwnd);
    SetTimer(m_hwnd,kTimerTick,1500,nullptr);
    WakeAnimLoop();
}

void NotificationCenterWindow::LayoutPanel(HMONITOR monitor,float dpiScale,bool opening) {
    if (m_layoutPanelBusy) return;
    m_layoutPanelBusy=true;
    m_panelPress.Cancel();
    const auto mon=monitor ? monitor : MonitorFromWindow(m_hwnd,MONITOR_DEFAULTTONEAREST);
    const auto area=panel_fit::Monitor(mon).rcWork;
    // Prefer a shorter scrollable list to shrinking text and the note editor.
    m_dpiScale=panel_fit::Scale(area,panel_fit::Dpi(mon,dpiScale),{kPanelW,380,kShadowPad});
    m_panelHDip=std::clamp((area.bottom-area.top-2)/m_dpiScale-2*kShadowPad,380.f,kPanelH);
    m_glass.ConfigureCard(kPanelW,m_panelHDip,kShadowPad,17,m_dpiScale,m_theme,30,
                          LiquidGlass::ContentTint(m_theme.dark));
    m_panelConfigured = true;
    EnsurePanelFormats();

    const float padPx = m_glass.ShadowPadPx();
    if (m_cardsClip) {
        m_cardsClip.LeftInset(padPx + 12.0f * m_dpiScale);
        m_cardsClip.TopInset(padPx + 132.0f * m_dpiScale);
        m_cardsClip.RightInset(padPx + 12.0f * m_dpiScale);
        m_cardsClip.BottomInset(padPx + 14.0f * m_dpiScale);
    }

    const int width=m_glass.WindowWidthPx(),height=m_glass.WindowHeightPx();
    const auto pos=panel_fit::Place(area,width,height,area.right-width,area.top);
    SyncCardSlots(true);
    if (m_editingNote) m_followNoteCaret=true;
    Redraw();
    m_panelAnimating=opening && !mac_hig::a11y::ReducedMotion();
    m_panelSlide.Snap(m_panelAnimating ? 0.f : 1.f);
    m_panelSlide.target=1.f;
    m_glass.SetCardTransform(m_panelAnimating ? kPanelSlideDip*m_dpiScale : 0.f,0,1,m_panelAnimating ? 0.f : 1.f);
    m_visible=true;
    SetWindowPos(m_hwnd,HWND_TOPMOST,pos.x,pos.y,width,height,opening ? SWP_SHOWWINDOW : SWP_NOACTIVATE);
    m_layoutPanelBusy=false;
}

void NotificationCenterWindow::FinishHideImmediate() {
    m_panelPress.Cancel();
    m_visible = false;
    m_panelClosing = false;
    m_panelAnimating = false;
    m_panelPointerOver = false;
    m_scrollingAnim = false;
    m_editingNote = false;
    m_hasDetail = false;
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
    m_panelPress.Cancel();
    if (!m_visible) return;
    if (!animate || !m_hwnd || mac_hig::a11y::ReducedMotion()) {
        FinishHideImmediate();
        return;
    }
    if (m_panelClosing) return;
    m_panelClosing = true;
    m_panelAnimating = true;
    m_panelCloseSec = 0.0f;
    m_editingNote = false;
    KillTimer(m_hwnd, kTimerTick);
    WakeAnimLoop();
}

void NotificationCenterWindow::SyncQuickNote(const std::wstring& quickNote) {
    m_note = quickNote;
    m_noteEdit.ResetToEnd(m_note.size());
    m_noteEdit.imeComp.clear();
    if (m_visible && m_activeTab == 1) Redraw();
}

void NotificationCenterWindow::ShowBanner(const SystemNotificationItem& item, HMONITOR monitor, float dpiScale,
                                          const Theme& theme) {
    if (!m_bannerHwnd || (m_visible && !m_panelClosing) || m_dndEnabled || m_quietHoursActive) return;
    // UX-20：连续弹出多条实时横幅时自动排队（上限 4 条），避免后一条瞬间冲掉用户正在看的前一条通知
    if (m_bannerVisible) {
        if (item.id && IsConfigSaveReceipt(item)) {
            if (m_bannerItem.id==item.id && IsConfigSaveReceipt(m_bannerItem)) {
                if (m_bannerItem.title!=item.title) ShowBannerInternal(item,monitor,dpiScale,theme);
                return;
            }
            for (auto& pending : m_bannerQueue) {
                if (pending.item.id==item.id && IsConfigSaveReceipt(pending.item)) {
                    pending={item,monitor,dpiScale,theme};
                    return;
                }
            }
        }
        const bool wx = item.appId == L"wechat" || item.appName == L"微信";
        const auto upgrades = [&](const SystemNotificationItem& old) {
            if (item.previewUnavailable || item.body.empty() || !SameNotificationOrigin(item, old)) return false;
            return (item.id && old.id == item.id && old.body.empty()) ||
                   (wx && old.previewUnavailable && old.appId == L"wechat");
        };
        m_bannerQueue.erase(std::remove_if(m_bannerQueue.begin(), m_bannerQueue.end(),
            [&](const PendingBanner& pending) { return upgrades(pending.item); }), m_bannerQueue.end());
        if (upgrades(m_bannerItem)) {
            ShowBannerInternal(item, monitor, dpiScale, theme);
            return;
        }
        if (SameNotificationOrigin(m_bannerItem, item) && m_bannerItem.id == item.id &&
            m_bannerItem.title == item.title && m_bannerItem.body == item.body) {
            return;
        }
        for (const auto& q : m_bannerQueue) {
            if (SameNotificationOrigin(q.item, item) && q.item.id == item.id &&
                q.item.title == item.title && q.item.body == item.body) return;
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

    m_bannerPress.Cancel();
    m_bannerItem = item;
    m_bannerTheme = theme;
    m_bannerHoverClose = false;
    m_bannerPointerOver = false;

    LayoutBanner(monitor,dpiScale,true);
    SetTimer(m_bannerHwnd,kTimerBannerAutoHide,5200,nullptr);
    if (m_hwnd) KillTimer(m_hwnd,kTimerIdleGpuTrim);
    m_bannerVisible=true;
    WakeAnimLoop();
}

void NotificationCenterWindow::LayoutBanner(HMONITOR monitor,float dpiScale,bool opening) {
    if (m_layoutBannerBusy) return;
    m_layoutBannerBusy=true;
    m_bannerPress.Cancel();
    const auto mon=monitor ? monitor : MonitorFromWindow(m_bannerHwnd,MONITOR_DEFAULTTONEAREST);
    const auto area=panel_fit::Monitor(mon).rcWork;
    m_bannerScale=panel_fit::Scale(area,panel_fit::Dpi(mon,dpiScale),{kBannerW,kBannerH,kBannerPad});
    m_bannerGlass.ConfigureCard(kBannerW,kBannerH,kBannerPad,17,m_bannerScale,m_bannerTheme,30,
                                LiquidGlass::ContentTint(m_bannerTheme.dark));
    m_bannerConfigured=true;
    EnsureBannerFormats();
    const int width=m_bannerGlass.WindowWidthPx(),height=m_bannerGlass.WindowHeightPx();
    const auto pos=panel_fit::Place(area,width,height,area.right-width,area.top);
    m_bannerTargetLeftPx=pos.x;
    m_bannerTargetTopPx=pos.y;
    const bool animate=opening && !mac_hig::a11y::ReducedMotion();
    m_bannerPhase=animate ? BannerAnimPhase::Entering : BannerAnimPhase::Idle;
    m_bannerExitSec=0;
    m_bannerSlide.Snap(animate ? 0.f : 1.f);
    m_bannerSlide.target=1.f;
    RedrawBanner();
    m_bannerGlass.SetCardTransform(animate ? 210.f*m_bannerScale : 0.f,0,1,animate ? 0.f : 1.f);
    SetWindowPos(m_bannerHwnd,HWND_TOPMOST,pos.x,pos.y,width,height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    m_layoutBannerBusy=false;
}

void NotificationCenterWindow::HideBannerImmediate() {
    m_bannerPress.Cancel();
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
    m_bannerPress.Cancel();
    if (!m_bannerVisible) return;
    if (!animate || !m_bannerHwnd) {
        HideBannerImmediate();
        return;
    }
    if (m_bannerPhase == BannerAnimPhase::ExitingLeft) return;
    m_bannerPointerOver = false;
    m_bannerPhase = BannerAnimPhase::ExitingLeft;
    m_bannerExitSec = mac_hig::a11y::ReducedMotion() ? 0.22f : 0.0f;
    KillTimer(m_bannerHwnd, kTimerBannerAutoHide);

    // 一次性左扩滑出轨道 + 加 WS_EX_TRANSPARENT 穿透点击，随后整个 240Hz 左滑清除 0 次 SetWindowPos！
    const int trackPx = static_cast<int>(std::lround(kBannerExitTrackDip * m_bannerScale));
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
            const float dxPx = 210.0f * (1.0f - m_bannerSlide.value) * m_bannerScale;
            m_bannerGlass.SetCardTransform(dxPx, 0.0f, 1.0f, v);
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
                const float trackPx = std::round(kBannerExitTrackDip * m_bannerScale);
                const float curX = trackPx * (1.0f - ease);
                m_bannerGlass.SetCardTransform(curX, 0.0f, 1.0f, 1.0f - ease);
                active = true;
            }
        }
    }

    // 2. 通知中心面板弹出/收起 240Hz 零重绘动画（1:1 原生缩放保持字体全程锐利）
    if (m_visible && m_hwnd) {
        if (m_panelClosing) {
            m_panelCloseSec += clampedDt;
            const float t = mathx::Clamp(m_panelCloseSec / 0.16f, 0.0f, 1.0f);
            if (t >= 1.0f) {
                FinishHideImmediate();
                return active;
            }
            const float ease = t * t * (3.0f - 2.0f * t);
            m_glass.SetCardTransform(kPanelSlideDip * ease * m_dpiScale, 0.0f, 1.0f, 1.0f - ease);
            active = true;
        } else if (m_panelAnimating) {
            const SpringParams sp = SpringParams::FromResponse(0.20f, 0.88f);
            const bool moving = m_panelSlide.Step(clampedDt, sp, 0.0008f);
            const float v = mathx::Clamp(m_panelSlide.value, 0.0f, 1.0f);
            m_glass.SetCardTransform(kPanelSlideDip * (1.0f - m_panelSlide.value) * m_dpiScale, 0.0f,
                                     1.0f, v);
            if (!moving) {
                m_panelAnimating = false;
                m_glass.SetCardTransform(0.0f, 0.0f, 1.0f, 1.0f);
            } else {
                active = true;
            }
        }

        // 3. 通知中心独立卡片 240Hz 零重绘动画（滚轮惯性 + 单条/瀑布流左滑清除 + 剩余卡片丝滑上移补位）
        if (m_activeTab == 0 && !m_hasDetail && !m_cardSlots.empty()) {
            bool cardsMoving = false;
            if (m_scrollingAnim) {
                const SpringParams scrSp = SpringParams::FromResponse(0.14f, 0.92f);
                const bool sMov = m_scrollSpring.Step(clampedDt, scrSp, 0.25f);
                if (!sMov) {
                    m_scrollSpring.Snap(m_scrollSpring.target);
                    m_scrollingAnim = false;
                } else {
                    cardsMoving = true;
                }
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
                    cardsMoving = true;
                } else {
                    if (it->yDip.Step(clampedDt, ySp, 0.20f)) {
                        cardsMoving = true;
                    }
                }
                ++it;
            }

            if (cardsMoving || removedAny) {
                ApplyCardSlotTransforms();
                if (removedAny && m_cardSlots.empty()) {
                    if (m_cardsViewport) m_cardsViewport.IsVisible(false);
                    Redraw();  // 仅在最后一张彻底滑出变空时画 1 次空态提示
                }
            }
            active |= cardsMoving;
        }
    }

    return active;
}

void NotificationCenterWindow::RedrawBanner() {
    const float s = m_bannerScale;
    const float wPx = m_bannerGlass.CardWidthPx();
    const float hPx = m_bannerGlass.CardHeightPx();
    const float rPx = std::round(17.f * s);

    IconBitmap appIcon;
    ResolveNotificationIcon(m_bannerItem, appIcon);

    m_bannerGlass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_bannerTheme.dark, s);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, closeBg;
        ctx->CreateSolidColorBrush(m_bannerTheme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_bannerTheme.tooltipText.ToD2D();
        sc.a *= 0.68f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(
            m_bannerTheme.dark ? D2D1::ColorF(1, 1, 1, 0.22f) : D2D1::ColorF(0, 0, 0, 0.14f), closeBg.put());

        // 左侧 40×40 DIP 真实圆角应用图标（0 阻塞两级提取，替代旧版硬编码蓝色铃铛）
        const D2D1_RECT_F iconRc = D2D1::RectF(14.0f * s, 21.0f * s, 54.0f * s, 61.0f * s);
        DrawNotificationAppIcon(ctx, appIcon, m_bannerItem.appName, iconRc, 10.5f * s, m_bannerTheme.dark, s,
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
    const float rPx = std::round(17.0f * s);

    SYSTEMTIME now{};
    GetLocalTime(&now);
    static const wchar_t* kDays[] = {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"};

    const bool showCardsLayer = (m_activeTab == 0 && !m_hasDetail && !m_cardSlots.empty());
    if (m_cardsViewport) {
        m_cardsViewport.IsVisible(showCardsLayer);
    }

    IconBitmap detailIcon;
    if (m_activeTab == 0 && m_hasDetail) {
        ResolveNotificationIcon(m_detailItem, detailIcon);
    }

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        winrt::com_ptr<ID2D1SolidColorBrush> textB, subB, accentB, redB,
            greenB, whiteB, trackB;
        ctx->CreateSolidColorBrush(m_theme.tooltipText.ToD2D(), textB.put());
        D2D1_COLOR_F sc = m_theme.tooltipText.ToD2D();
        sc.a *= 0.76f;
        ctx->CreateSolidColorBrush(sc, subB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.94f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.95f), redB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.94f), greenB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), whiteB.put());
        ctx->CreateSolidColorBrush(
            m_theme.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.12f), trackB.put());

        LiquidGlass::DrawGlassShell(ctx, D2D1::RectF(0.0f, 0.0f, wPx, hPx), rPx, m_theme.dark, s);

        // 1. 顶部实时时间与日期
        wchar_t timeBuf[32]{};
        swprintf_s(timeBuf, L"%02u:%02u", now.wHour, now.wMinute);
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
        ctx->FillRoundedRectangle(D2D1::RoundedRect(btnClear,12*s,12*s),trackB.get());
        if (m_centerFmt) {
            const wchar_t* clrTxt = L"全部清除";
            ctx->DrawTextW(clrTxt, static_cast<UINT32>(wcslen(clrTxt)), m_centerFmt.get(), btnClear,
                           m_items.empty() ? subB.get() : textB.get());
        }
        const D2D1_RECT_F btnRef = D2D1::RectF(202.0f * s, 20.0f * s, 246.0f * s, 44.0f * s);
        ctx->FillRoundedRectangle(D2D1::RoundedRect(btnRef,12*s,12*s),trackB.get());
        if (m_centerFmt) {
            ctx->DrawTextW(L"刷新", 2, m_centerFmt.get(), btnRef, textB.get());
        }
        // 右上角第二行：「免打扰模式 / 静默时段中」一键开关胶囊（macOS 专注模式靛紫色）
        const bool silenceActive = m_dndEnabled || m_quietHoursActive;
        const D2D1_RECT_F btnDnd = D2D1::RectF(202.0f * s, 50.0f * s, (kPanelW - 22.0f) * s, 74.0f * s);
        LiquidGlass::DrawGlassPill(ctx, btnDnd, 12.0f * s, false, silenceActive,
                                   D2D1::ColorF(94 / 255.0f, 92 / 255.0f, 230 / 255.0f, 0.95f), m_theme.dark, s);
        if (m_centerFmt) {
            const wchar_t* dndTxt = m_dndEnabled ? L"免打扰已开" : (m_quietHoursActive ? L"静默时段中" : L"免打扰模式");
            ctx->DrawTextW(dndTxt, static_cast<UINT32>(wcslen(dndTxt)), m_centerFmt.get(), btnDnd,
                           silenceActive ? whiteB.get() : textB.get());
        }

        // 2. 分段切换栏：「通知中心 (N)」 | 「小组件与便签」
        const float halfW = (kPanelW - 34.0f) * 0.5f;
        const D2D1_RECT_F seg0 = D2D1::RectF(17.0f * s, 95.0f * s, (17.0f + halfW) * s, 121.0f * s);
        const D2D1_RECT_F seg1 =
            D2D1::RectF((17.0f + halfW) * s, 95.0f * s, (kPanelW - 17.0f) * s, 121.0f * s);
        const auto switchTrack=D2D1::RoundedRect({15*s,93*s,(kPanelW-15)*s,123*s},15*s,15*s);
        ctx->FillRoundedRectangle(switchTrack,trackB.get());
        const auto selected=D2D1::RoundedRect(m_activeTab==0 ? seg0 : seg1,13*s,13*s);
        ctx->FillRoundedRectangle(selected,m_theme.dark ? trackB.get() : whiteB.get());
        ctx->DrawRoundedRectangle(selected,trackB.get(),std::max(1.f,s));
        if (m_centerFmt) {
            const std::wstring tab0 = L"通知中心 (" + std::to_wstring(m_items.size()) + L")";
            const wchar_t* tab1 = L"小组件与便签";
            ctx->DrawTextW(tab0.c_str(), static_cast<UINT32>(tab0.size()), m_centerFmt.get(), seg0,
                           m_activeTab == 0 ? textB.get() : subB.get());
            ctx->DrawTextW(tab1, static_cast<UINT32>(wcslen(tab1)), m_centerFmt.get(), seg1,
                           m_activeTab == 1 ? textB.get() : subB.get());
        }

        if (m_activeTab == 0) {
            if (m_hasDetail) {
                const D2D1_RECT_F backBtn = D2D1::RectF(14.0f * s, 134.0f * s, 108.0f * s, 162.0f * s);
                LiquidGlass::DrawGlassPill(ctx, backBtn, 14 * s, false, false, {}, m_theme.dark, s);
                if (m_centerFmt) {
                    const wchar_t* bk = L"← 返回列表";
                    ctx->DrawTextW(bk, static_cast<UINT32>(wcslen(bk)), m_centerFmt.get(), backBtn, textB.get());
                }
                const D2D1_RECT_F jumpBtn =
                    D2D1::RectF(114.0f * s, 134.0f * s, (kPanelW - 116.0f) * s, 162.0f * s);
                LiquidGlass::DrawGlassPill(ctx, jumpBtn, 14 * s, false, true, accentB->GetColor(), m_theme.dark, s);
                if (m_centerFmt) {
                    const wchar_t* jp = L"定位对应窗口 ↗";
                    ctx->DrawTextW(jp, static_cast<UINT32>(wcslen(jp)), m_centerFmt.get(), jumpBtn, whiteB.get());
                }
                const D2D1_RECT_F delBtn =
                    D2D1::RectF((kPanelW - 110.0f) * s, 134.0f * s, (kPanelW - 14.0f) * s, 162.0f * s);
                LiquidGlass::DrawGlassPill(ctx, delBtn, 14 * s, false, true, redB->GetColor(), m_theme.dark, s);
                if (m_centerFmt) {
                    const wchar_t* dl = L"清除此通知";
                    ctx->DrawTextW(dl, static_cast<UINT32>(wcslen(dl)), m_centerFmt.get(), delBtn, whiteB.get());
                }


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
                    const float bodyTopDip = 250.0f;
                    const float bodyBotDip = m_panelHDip - 24.0f;
                    const float viewHDip = std::max(40.0f, bodyBotDip - bodyTopDip);
                    const float bodyWDip = kPanelW - 56.0f;
                    float totalBodyDip = viewHDip;
                    winrt::com_ptr<IDWriteTextLayout> detLayout;
                    if (m_gfx && m_gfx->DWriteFactory() &&
                        SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                            body.c_str(), static_cast<UINT32>(body.size()), m_bodyFmt.get(),
                            bodyWDip * s, 16000.0f * s, detLayout.put())) &&
                        detLayout) {
                        detLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                        detLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(detLayout->GetMetrics(&tm))) {
                            totalBodyDip = tm.height / s + 6.0f;
                        }
                    }
                    m_detailMaxScrollDip = std::max(0.0f, totalBodyDip - viewHDip);
                    m_detailScrollDip = mathx::Clamp(m_detailScrollDip, 0.0f, m_detailMaxScrollDip);

                    const D2D1_RECT_F clipRc =
                        D2D1::RectF(24.0f * s, bodyTopDip * s, (kPanelW - 22.0f) * s, bodyBotDip * s);
                    ctx->PushAxisAlignedClip(clipRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    if (detLayout) {
                        ctx->DrawTextLayout(D2D1::Point2F(26.0f * s, (bodyTopDip - m_detailScrollDip) * s),
                                            detLayout.get(), textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    } else {
                        ctx->DrawTextW(body.c_str(), static_cast<UINT32>(body.size()), m_bodyFmt.get(),
                                       D2D1::RectF(26.0f * s, (bodyTopDip - m_detailScrollDip) * s,
                                                   (kPanelW - 26.0f) * s,
                                                   (bodyTopDip - m_detailScrollDip + totalBodyDip) * s),
                                       textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                    ctx->PopAxisAlignedClip();
                    if (m_detailMaxScrollDip > 1.0f) {
                        const float thumbH = std::max(24.0f, viewHDip * (viewHDip / std::max(viewHDip + 1.0f, totalBodyDip)));
                        const float thumbY = bodyTopDip + (viewHDip - thumbH) * (m_detailScrollDip / m_detailMaxScrollDip);
                        ctx->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF((kPanelW - 22.0f) * s, thumbY * s,
                                                          (kPanelW - 18.0f) * s, (thumbY + thumbH) * s),
                                              2.0f * s, 2.0f * s),
                            subB.get());
                    }
                }
            } else if (m_cardSlots.empty()) {
                m_maxScrollDip = 0.0f;
                m_scrollSpring.Snap(0.0f);
                if (m_centerFmt) {
                    const wchar_t* e1 =
                        (m_dndEnabled || m_quietHoursActive) ? L"已开启通知免打扰 / 静默时段" : L"暂无未读系统通知";
                    ctx->DrawTextW(e1, static_cast<UINT32>(wcslen(e1)), m_centerFmt.get(),
                                   D2D1::RectF(24.0f * s, 198.0f * s, (kPanelW - 24.0f) * s, 224.0f * s),
                                   textB.get());
                }
                if (m_smallFmt) {
                    const wchar_t* e2 =
                        (m_dndEnabled || m_quietHoursActive)
                            ? L"免打扰期间已暂停右上角横幅与图标弹跳提醒\n点击上方「免打扰」按钮可随时恢复，或在设置中调整静默时段与黑名单"
                            : L"MacDock 会实时接管并展示 Windows 系统通知\n悬停通知卡片可点击「静默应用」，或在偏好设置中管理黑名单与静默时段";
                    ctx->DrawTextW(e2, static_cast<UINT32>(wcslen(e2)), m_smallFmt.get(),
                                   D2D1::RectF(28.0f * s, 230.0f * s, (kPanelW - 28.0f) * s, 290.0f * s),
                                   subB.get());
                }
            }
            // 有通知卡片时全部交由独立 GPU 卡片层 m_cardsViewport 渲染，本外壳层 0 卡片重绘！
        } else {
            // 便签保持可见。小屏时只滚动上方的月历和仪表，绘制和命中共用同一偏移。
            const float noteTop = notif_layout::NoteCardTop(m_panelHDip);
            const float widgetBottom = noteTop - 5.0f;
            D2D1_MATRIX_3X2_F savedTransform{};
            ctx->GetTransform(&savedTransform);
            ctx->PushAxisAlignedClip(D2D1::RectF(14.0f * s, 132.0f * s, (kPanelW - 14.0f) * s, widgetBottom * s),
                                     D2D1_ANTIALIAS_MODE_ALIASED);
            auto widgetTransform = savedTransform;
            widgetTransform._32 -= m_widgetScrollDip * s;
            ctx->SetTransform(widgetTransform);
            wchar_t ymBuf[32]{};
            swprintf_s(ymBuf, L"%d年 %d月", m_calYear, m_calMonth);
            if (m_titleFmt) {
                ctx->DrawTextW(ymBuf, static_cast<UINT32>(wcslen(ymBuf)), m_titleFmt.get(),
                               D2D1::RectF(26.0f * s, 144.0f * s, 210.0f * s, 166.0f * s), textB.get());
            }
            if (m_centerFmt) {
                ctx->DrawTextW(L"<", 1, m_centerFmt.get(),
                               D2D1::RectF(272.0f * s, 142.0f * s, 298.0f * s, 166.0f * s), textB.get());
                ctx->DrawTextW(L">", 1, m_centerFmt.get(),
                               D2D1::RectF(302.0f * s, 142.0f * s, 328.0f * s, 166.0f * s), textB.get());
            }
            static const wchar_t* kWk[] = {L"日", L"一", L"二", L"三", L"四", L"五", L"六"};
            const float colW = (kPanelW - 44.0f) / 7.0f;
            for (int c = 0; c < 7; ++c) {
                if (m_smallFmt) {
                    ctx->DrawTextW(kWk[c], 1, m_smallFmt.get(),
                                   D2D1::RectF((22.0f + c * colW) * s, 170.0f * s,
                                               (22.0f + (c + 1) * colW) * s, 188.0f * s),
                                   subB.get());
                }
            }
            const int firstWd = FirstWeekdayOfMonth(m_calYear, m_calMonth);
            const int days = DaysInMonth(m_calYear, m_calMonth);
            for (int d = 1; d <= days; ++d) {
                const int cell = firstWd + (d - 1);
                const int r = cell / 7;
                const int c = cell % 7;
                const float x0 = (22.0f + c * colW) * s;
                const float y0 = (190.0f + r * 24.0f) * s;
                const bool isToday = (m_calYear == now.wYear && m_calMonth == now.wMonth && d == now.wDay);
                if (isToday) {
                    ctx->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F(x0 + colW * 0.5f * s, y0 + 11.0f * s), 10.5f * s,
                                      10.5f * s),
                        redB.get());
                }
                if (m_centerFmt) {
                    const std::wstring ds = std::to_wstring(d);
                    ctx->DrawTextW(ds.c_str(), static_cast<UINT32>(ds.size()), m_centerFmt.get(),
                                   D2D1::RectF(x0, y0, x0 + colW * s, y0 + 22.0f * s),
                                   isToday ? whiteB.get() : textB.get());
                }
            }

            auto divider = [&](float y) {
                const float py = std::round(y * s) + 0.5f;
                ctx->DrawLine({26 * s, py}, {(kPanelW - 26) * s, py}, trackB.get(), 1.0f);
            };
            divider(345);
            winrt::com_ptr<ID2D1SolidColorBrush> gpuRingB;
            ctx->CreateSolidColorBrush(D2D1::ColorF(0.69f, 0.36f, 0.98f, 0.96f), gpuRingB.put());
            DrawRingGauge(ctx, 68.0f * s, 400.0f * s, 25.0f * s, 5.0f * s, m_metrics.cpuPercent, trackB.get(),
                          accentB.get());
            DrawRingGauge(ctx, 176.0f * s, 400.0f * s, 25.0f * s, 5.0f * s, m_metrics.ramPercent, trackB.get(),
                          greenB.get());
            DrawRingGauge(ctx, 284.0f * s, 400.0f * s, 25.0f * s, 5.0f * s, m_metrics.gpuPercent, trackB.get(),
                          gpuRingB ? gpuRingB.get() : accentB.get());
            wchar_t cpuBuf[32]{}, ramBuf[32]{}, gpuBuf[32]{}, ramSub[48]{};
            swprintf_s(cpuBuf, L"%.0f%%", m_metrics.cpuPercent);
            swprintf_s(ramBuf, L"%.0f%%", m_metrics.ramPercent);
            swprintf_s(gpuBuf, L"%.0f%%", m_metrics.gpuPercent);
            swprintf_s(ramSub, L"内存 %.0f/%.0fG", m_metrics.ramUsedGb, m_metrics.ramTotalGb);
            if (m_centerFmt) {
                ctx->DrawTextW(cpuBuf, static_cast<UINT32>(wcslen(cpuBuf)), m_centerFmt.get(),
                               D2D1::RectF(36.0f * s, 388.0f * s, 100.0f * s, 412.0f * s), textB.get());
                ctx->DrawTextW(ramBuf, static_cast<UINT32>(wcslen(ramBuf)), m_centerFmt.get(),
                               D2D1::RectF(144.0f * s, 388.0f * s, 208.0f * s, 412.0f * s), textB.get());
                ctx->DrawTextW(gpuBuf, static_cast<UINT32>(wcslen(gpuBuf)), m_centerFmt.get(),
                               D2D1::RectF(252.0f * s, 388.0f * s, 316.0f * s, 412.0f * s), textB.get());
            }
            if (m_smallFmt) {
                const wchar_t* cpuLbl = L"CPU";
                const wchar_t* gpuLbl = (m_metrics.hasDgpu && m_metrics.dgpuSleeping) ? L"GPU 省电" : L"GPU 显卡";
                ctx->DrawTextW(cpuLbl, static_cast<UINT32>(wcslen(cpuLbl)), m_smallFmt.get(),
                               D2D1::RectF(20.0f * s, 436.0f * s, 116.0f * s, 454.0f * s), subB.get());
                ctx->DrawTextW(ramSub, static_cast<UINT32>(wcslen(ramSub)), m_smallFmt.get(),
                               D2D1::RectF(120.0f * s, 436.0f * s, 232.0f * s, 454.0f * s), subB.get());
                ctx->DrawTextW(gpuLbl, static_cast<UINT32>(wcslen(gpuLbl)), m_smallFmt.get(),
                               D2D1::RectF(236.0f * s, 436.0f * s, 332.0f * s, 454.0f * s), subB.get());
            }

            ctx->SetTransform(savedTransform);
            ctx->PopAxisAlignedClip();
            if (noteTop < 472.0f) {
                const float view = widgetBottom - 132.0f;
                const float thumb = view * view / 335.0f;
                const float top = 132.0f + view * m_widgetScrollDip / 335.0f;
                ctx->FillRectangle(D2D1::RectF((kPanelW - 17.0f) * s, top * s,
                                                (kPanelW - 14.0f) * s, (top + thumb) * s), subB.get());
            }
            {
                const D2D1_RECT_F noteCard =
                    D2D1::RectF(14.0f * s, noteTop * s, (kPanelW - 14.0f) * s, (m_panelHDip - 14.0f) * s);
                if (!m_editingNote) divider(widgetBottom);
                if (m_editingNote) {
                    ctx->DrawRoundedRectangle(D2D1::RoundedRect(noteCard, 12.0f * s, 12.0f * s), accentB.get(),
                                              1.5f * s);
                }
                if (m_titleFmt) {
                    const wchar_t* nt =
                        m_editingNote ? L"快捷便签（正在编辑，按 Esc 完成）" : L"快捷便签（点击编辑）";
                    ctx->DrawTextW(nt, static_cast<UINT32>(wcslen(nt)), m_titleFmt.get(),
                                   D2D1::RectF(26.0f * s, (noteTop + 8.0f) * s, (kPanelW - 26.0f) * s, (noteTop + 30.0f) * s),
                                   textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                if (m_bodyFmt && m_gfx && m_gfx->DWriteFactory()) {
                    const auto noteRc = D2D1::RectF(26.0f * s, (noteTop + 34.0f) * s,
                                                     (kPanelW - 26.0f) * s, (m_panelHDip - 22.0f) * s);
                    m_noteEdit.Clamp(m_note.size());
                    m_noteCaret = text_edit::DrawEditableText(
                        ctx, m_gfx->DWriteFactory(), m_bodyFmt.get(), noteRc, m_note, L"点击输入便签",
                        m_noteEdit, m_editingNote, true, true, m_theme.dark, s, textB.get(), subB.get(),
                        nullptr, m_editingNote && m_followNoteCaret);
                }
            }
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
        case WM_SETTINGCHANGE:
            if(wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            if (m_bannerVisible && m_bannerPhase!=BannerAnimPhase::ExitingLeft && IsWindowVisible(hwnd)) {
                const auto mon=msg==WM_DPICHANGED && lParam ?
                    MonitorFromRect(reinterpret_cast<const RECT*>(lParam),MONITOR_DEFAULTTONEAREST) :
                    MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
                LayoutBanner(mon,m_bannerScale,false);
            }
            return 0;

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
            const float padDip = m_bannerGlass.ShadowPadPx() / m_bannerScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_bannerScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_bannerScale - padDip;
            const bool hc = (lx >= kBannerW - 30.0f && lx <= kBannerW - 6.0f && ly >= 6.0f && ly <= 30.0f);
            if (hc != m_bannerHoverClose) {
                m_bannerHoverClose = hc;
                RedrawBanner();
            }
            return 0;
        }

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
        case WM_KILLFOCUS:
            m_bannerPress.Cancel();
            break;

        case WM_MOUSELEAVE:
            m_bannerPress.Cancel();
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

        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP: {
            using notification_click::Part;
            const notification_click::PointerEvent press(m_bannerPress, msg == WM_LBUTTONDOWN);
            if (!m_bannerVisible || m_bannerPhase == BannerAnimPhase::ExitingLeft) return 0;
            const float padDip = m_bannerGlass.ShadowPadPx() / m_bannerScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_bannerScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_bannerScale - padDip;
            const bool hc = (lx >= kBannerW - 30.0f && lx <= kBannerW - 6.0f && ly >= 6.0f && ly <= 30.0f);
            if (lx < 0 || lx > kBannerW || ly < 0 || ly > kBannerH ||
                !press.Click(hc ? Part::BannerClose : Part::Banner, m_bannerItem)) return 0;
            const SystemNotificationItem clicked = m_bannerItem;
            HideBanner(true);
            if (!hc && m_onActivateItem) m_onActivateItem(clicked);
            return 0;
        }

        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            const notification_click::PointerEvent press(m_bannerPress, msg == WM_RBUTTONDOWN);
            if (!m_bannerVisible || m_bannerPhase == BannerAnimPhase::ExitingLeft ||
                !press.Click(notification_click::Part::BannerMenu, m_bannerItem)) return 0;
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
            } else if (m_activeTab == 0) {
                for (auto& sl : m_cardSlots) {
                    if (!sl.dismissing) RedrawSingleCardSlot(sl);
                }
            }
        }
        return 0;
    }

    switch (msg) {
        case WM_SETTINGCHANGE:
            if(wParam!=SPI_SETWORKAREA) break;
            [[fallthrough]];
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            if (m_visible && !m_panelClosing && IsWindowVisible(hwnd)) {
                const auto mon=msg==WM_DPICHANGED && lParam ?
                    MonitorFromRect(reinterpret_cast<const RECT*>(lParam),MONITOR_DEFAULTTONEAREST) :
                    MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
                LayoutPanel(mon,m_dpiScale,false);
            }
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && !m_contextMenuOpen) Hide(true);
            return 0;

        case WM_TIMER:
            if (wParam == kTimerIdleGpuTrim) {
                KillTimer(hwnd, kTimerIdleGpuTrim);
                if (!m_visible && !m_bannerVisible && m_bannerPhase == BannerAnimPhase::None) {
                    // Item 19：Win10 跳过空闲态卸载 HostBackdrop Surface，避免反复触发 WCA 重建引发卡死
                    static const bool isWin11 = []() {
                        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
                        RTL_OSVERSIONINFOW rovi{};
                        rovi.dwOSVersionInfoSize = sizeof(rovi);
                        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
                            if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
                                if (fn(&rovi) == 0) return rovi.dwBuildNumber >= 22000;
                            }
                        }
                        return true;
                    }();
                    if (isWin11) {
                        InvalidateGpuResources();
                    }
                }
                return 0;
            }
            if (wParam == kTimerTick && m_visible && !m_panelClosing) {
                // 240Hz 卡片清除/补位动画进行中不打断帧率，等动画静止再刷新秒钟和列表
                if (IsAnimating()) return 0;
                m_metrics = m_metricsSampler.SampleMetrics(true);
                if (m_activeTab == 0 && !m_hasDetail) {
                    const size_t prevCnt = m_items.size();
                    const uint64_t prevHeadId = m_items.empty() ? 0 : m_items.front().id;
                    RefreshNotifications(false);
                    const uint64_t nextHeadId = m_items.empty() ? 0 : m_items.front().id;
                    if (m_items.size() != prevCnt || nextHeadId != prevHeadId ||
                        ConfigReceiptCardsChanged(m_cardSlots,m_items)) {
                        SyncCardSlots(false);
                        WakeAnimLoop();
                    }
                }
                Redraw();
            }
            return 0;

        case WM_MOUSEWHEEL:
            m_panelPress.Cancel();
            if (m_activeTab == 1) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd, &pt);
                const float y = (static_cast<float>(pt.y) - m_glass.ShadowPadPx()) / m_dpiScale;
                const float top = notif_layout::NoteCardTop(m_panelHDip);
                const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) * 0.35f;
                if (y >= top) {
                    m_followNoteCaret = false;
                    m_noteEdit.scrollY = std::clamp(m_noteEdit.scrollY - delta * m_dpiScale,
                                                   0.0f, m_noteCaret.maxScrollY);
                } else if (y >= 132.0f) {
                    m_widgetScrollDip = std::clamp(m_widgetScrollDip - delta, 0.0f, 472.0f - top);
                }
                Redraw();
                return 0;
            }
            if (m_activeTab == 0 && m_hasDetail && m_detailMaxScrollDip > 0.5f) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                m_detailScrollDip = mathx::Clamp(m_detailScrollDip - static_cast<float>(delta) * 0.42f, 0.0f,
                                                 m_detailMaxScrollDip);
                Redraw();
                return 0;
            }
            if (m_activeTab == 0 && !m_hasDetail && !m_cardSlots.empty()) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                m_scrollSpring.target = mathx::Clamp(m_scrollSpring.target - (delta > 0 ? 54.0f : -54.0f), 0.0f,
                                                     std::max(0.0f, m_maxScrollDip));
                m_scrollingAnim = true;
                WakeAnimLoop();
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!m_panelPointerOver) {
                m_panelPointerOver = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
            if (m_activeTab == 0 && !m_hasDetail) {
                const float cardW = kPanelW - 28.0f;
                const float scrollDip = m_scrollSpring.value;
                for (auto& sl : m_cardSlots) {
                    if (sl.dismissing) continue;
                    const float topY = sl.yDip.value - scrollDip;
                    const bool insideClip = (ly >= 132.0f && ly <= m_panelHDip - 14.0f);
                    const bool hov = insideClip && (lx >= 14.0f && lx <= 14.0f + cardW && ly >= topY &&
                                                    ly <= topY + sl.cardHeightDip);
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
            }
            return 0;
        }

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
        case WM_KILLFOCUS:
            m_panelPress.Cancel();
            break;

        case WM_MOUSELEAVE:
            m_panelPress.Cancel();
            m_panelPointerOver = false;
            if (m_activeTab == 0 && !m_hasDetail) {
                for (auto& sl : m_cardSlots) {
                    if (!sl.dismissing && (sl.hovered || sl.hoverClose || sl.hoverMute)) {
                        sl.hovered = false;
                        sl.hoverClose = false;
                        sl.hoverMute = false;
                        RedrawSingleCardSlot(sl);
                    }
                }
            }
            return 0;

        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            const notification_click::PointerEvent press(m_panelPress, msg == WM_RBUTTONDOWN);
            if (IsVisible() && m_activeTab == 0 && !m_hasDetail) {
                const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
                const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
                const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;
                if (ly >= 132.0f && ly <= m_panelHDip - 14.0f) {
                    const float cardW = kPanelW - 28.0f;
                    const float scrollDip = m_scrollSpring.value;
                    for (auto& sl : m_cardSlots) {
                        if (sl.dismissing) continue;
                        const float topY = sl.yDip.value - scrollDip;
                        if (lx < 14.0f || lx > 14.0f + cardW || ly < topY || ly > topY + sl.cardHeightDip) continue;
                        if (!press.Click(notification_click::Part::CardMenu, sl.item)) return 0;
                        const SystemNotificationItem target = sl.item;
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
                            const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                                            pt.x, pt.y, 0, hwnd, nullptr);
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
                                if (m_feed) m_feed->Dismiss(target);
                                RefreshNotifications(false);
                                SyncCardSlots(false);
                                Redraw();
                                WakeAnimLoop();
                            }
                        }
                        return 0;
                    }
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP: {
            using notification_click::Part;
            const notification_click::PointerEvent press(m_panelPress, msg == WM_LBUTTONDOWN);
            if (!IsVisible()) return 0;
            const float padDip = m_glass.ShadowPadPx() / m_dpiScale;
            const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale - padDip;
            const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale - padDip;

            // 全部清除按钮（240Hz 纯 GPU 瀑布流交错左滑清除，0 次 D2D 重绘！）
            if (lx >= 252.0f && lx <= kPanelW - 22.0f && ly >= 20.0f && ly <= 44.0f) {
                if (m_items.empty() || !press.Click(Part::ClearAll)) return 0;
                if (m_feed) m_feed->ClearAll();
                m_items.clear();
                m_hasDetail = false;
                if (!m_cardSlots.empty() && m_activeTab == 0) {
                    int visRank = 0;
                    for (auto& sl : m_cardSlots) {
                        if (!sl.dismissing) {
                            sl.dismissing = true;
                            sl.dismissElapsedSec = 0.0f;
                            sl.dismissDelaySec = std::min(0.14f, visRank * 0.022f);
                            ++visRank;
                        }
                    }
                    Redraw();  // 仅更新顶部「通知中心 (0)」计数与全部清除按钮色
                    WakeAnimLoop();
                } else {
                    ClearCardSlotVisuals();
                    m_scrollSpring.Snap(0.0f);
                    Redraw();
                }
                return 0;
            }
            // 刷新按钮
            if (lx >= 202.0f && lx <= 246.0f && ly >= 20.0f && ly <= 44.0f) {
                if (!press.Click(Part::Refresh)) return 0;
                RefreshNotifications(true);
                SyncCardSlots(false);
                Redraw();
                WakeAnimLoop();
                return 0;
            }
            // 一键免打扰开关
            if (lx >= 202.0f && lx <= kPanelW - 22.0f && ly >= 50.0f && ly <= 74.0f) {
                if (!press.Click(Part::ToggleDnd)) return 0;
                if (m_onToggleDnd) m_onToggleDnd();
                Redraw();
                return 0;
            }
            // 分段切换
            if (ly >= 92.0f && ly <= 124.0f && lx >= 14.0f && lx <= kPanelW - 14.0f) {
                if (!press.Click(lx < kPanelW * 0.5f ? Part::NotificationsTab : Part::WidgetsTab)) return 0;
                m_activeTab = (lx < kPanelW * 0.5f) ? 0 : 1;
                m_editingNote = false;
                m_hasDetail = false;
                if (m_activeTab == 0) SyncCardSlots(true);
                Redraw();
                return 0;
            }

            if (m_activeTab == 0) {
                if (m_hasDetail) {
                    if (lx >= 14.0f && lx <= 108.0f && ly >= 134.0f && ly <= 162.0f) {
                        if (!press.Click(Part::DetailBack, m_detailItem)) return 0;
                        m_hasDetail = false;
                        SyncCardSlots(true);
                        Redraw();
                        return 0;
                    }
                    if (lx >= 114.0f && lx <= kPanelW - 116.0f && ly >= 134.0f && ly <= 162.0f) {
                        if (!press.Click(Part::DetailOpen, m_detailItem)) return 0;
                        const SystemNotificationItem target = m_detailItem;
                        Hide(false);
                        if (m_onActivateItem) m_onActivateItem(target);
                        return 0;
                    }
                    if (lx >= kPanelW - 110.0f && lx <= kPanelW - 14.0f && ly >= 134.0f && ly <= 162.0f) {
                        if (!press.Click(Part::DetailClear, m_detailItem)) return 0;
                        if (m_feed) m_feed->Dismiss(m_detailItem);
                        m_hasDetail = false;
                        RefreshNotifications(false);
                        SyncCardSlots(true);
                        Redraw();
                        return 0;
                    }
                    if (!m_detailItem.appName.empty() && lx >= kPanelW - 106.0f && lx <= kPanelW - 24.0f &&
                        ly >= 182.0f && ly <= 206.0f) {
                        if (!press.Click(Part::DetailMute, m_detailItem)) return 0;
                        const std::wstring appToMute = m_detailItem.appName;
                        m_hasDetail = false;
                        if (m_onMuteApp) m_onMuteApp(appToMute);
                        RefreshNotifications(false);
                        SyncCardSlots(true);
                        Redraw();
                        return 0;
                    }
                } else if (ly >= 132.0f && ly <= m_panelHDip - 14.0f) {
                    const float cardW = kPanelW - 28.0f;
                    const float scrollDip = m_scrollSpring.value;
                    for (auto& sl : m_cardSlots) {
                        if (sl.dismissing) continue;
                        const float topY = sl.yDip.value - scrollDip;
                        if (lx < 14.0f || lx > 14.0f + cardW || ly < topY || ly > topY + sl.cardHeightDip) continue;

                        const bool hitMute = sl.hovered && !sl.item.appName.empty() &&
                                             (lx >= 14.0f + cardW - 94.0f && lx <= 14.0f + cardW - 32.0f &&
                                              ly >= topY + 8.0f && ly <= topY + 26.0f);
                        if (hitMute) {
                            if (!press.Click(Part::CardMute, sl.item)) return 0;
                            const std::wstring appToMute = sl.item.appName;
                            if (m_onMuteApp) m_onMuteApp(appToMute);
                            RefreshNotifications(false);
                            SyncCardSlots(false);
                            Redraw();
                            WakeAnimLoop();
                            return 0;
                        }

                        const bool hitClose = (lx >= 14.0f + cardW - 28.0f && lx <= 14.0f + cardW - 8.0f &&
                                               ly >= topY + 8.0f && ly <= topY + 28.0f);
                        if (hitClose) {
                            // 单条 240Hz 纯 GPU 左滑清除 + 其余卡片丝滑弹簧上移补位（支持连续狂点并发清除！）
                            if (!press.Click(Part::CardClose, sl.item)) return 0;
                            const auto dismissed = sl.item;
                            sl.dismissing = true;
                            sl.dismissElapsedSec = 0.0f;
                            sl.dismissDelaySec = 0.0f;
                            m_items.erase(std::remove_if(m_items.begin(), m_items.end(),
                                                         [&dismissed](const SystemNotificationItem& it) {
                                                             return SameNotificationRecord(it, dismissed);
                                                         }),
                                          m_items.end());
                            if (m_feed) m_feed->Dismiss(dismissed);
                            SyncCardSlots(false);
                            Redraw();  // 仅更新顶部未读计数，卡片全部保留各自 GPU 表面平滑滑出与上移
                            WakeAnimLoop();
                            return 0;
                        }
                        if (!press.Click(Part::Card, sl.item)) return 0;
                        const SystemNotificationItem chosen = sl.item;
                        // UX-20：按 DirectWrite 实测正文高度是否超出 3 行裁剪高度精准判定长通知（不依赖易误判中英文的字符数 54）
                        const bool bodyOverflow = (sl.rawMeasuredBodyHeightDip > sl.layoutBodyHeightDip + 2.0f) ||
                                                  (chosen.body.find(L'\n') != std::wstring::npos &&
                                                   sl.rawMeasuredBodyHeightDip > notif_layout::kSingleLineBodyDip * 2.2f);
                        if (bodyOverflow) {
                            m_detailItem = chosen;
                            m_detailScrollDip = 0.0f;
                            m_detailMaxScrollDip = 0.0f;
                            m_hasDetail = true;
                            Redraw();
                            return 0;
                        }
                        Hide(false);
                        if (m_onActivateItem) m_onActivateItem(chosen);
                        return 0;
                    }
                }
                return 0;
            }

            // Tab 1：月历翻页 & 便签编辑（年份安全夹紧在 [1900, 2100]）
            const float noteTop = notif_layout::NoteCardTop(m_panelHDip);
            const float calendarY = ly + m_widgetScrollDip;
            const bool headerHit = ly >= 132.0f && ly < noteTop - 5.0f &&
                                   calendarY >= 138.0f && calendarY <= 170.0f;
            if (headerHit && lx >= 270.0f && lx <= 300.0f) {
                if (!press.Click(Part::PreviousMonth)) return 0;
                if (m_calYear > 1900 || m_calMonth > 1) {
                    if (--m_calMonth < 1) {
                        m_calMonth = 12;
                        --m_calYear;
                    }
                    if (m_calYear < 1900) {
                        m_calYear = 1900;
                        m_calMonth = 1;
                    }
                    Redraw();
                }
                return 0;
            }
            if (headerHit && lx >= 301.0f && lx <= 332.0f) {
                if (!press.Click(Part::NextMonth)) return 0;
                if (m_calYear < 2100 || m_calMonth < 12) {
                    if (++m_calMonth > 12) {
                        m_calMonth = 1;
                        ++m_calYear;
                    }
                    if (m_calYear > 2100) {
                        m_calYear = 2100;
                        m_calMonth = 12;
                    }
                    Redraw();
                }
                return 0;
            }
            if (!press.Click(Part::Widget)) return 0;
            m_editingNote = (lx >= 14.0f && lx <= kPanelW - 14.0f && ly >= noteTop &&
                             ly <= m_panelHDip - 14.0f);
            if (m_editingNote) {
                m_followNoteCaret = true;
                const float bodyTop = noteTop + 34.0f;
                if (m_gfx && m_gfx->DWriteFactory() && m_bodyFmt && ly >= bodyTop) {
                    const size_t index = text_edit::HitTestCaretIndex(
                        m_gfx->DWriteFactory(), m_bodyFmt.get(), m_note, (kPanelW - 52.0f) * m_dpiScale,
                        (m_panelHDip - 22.0f - bodyTop) * m_dpiScale, (lx - 26.0f) * m_dpiScale,
                        (ly - bodyTop) * m_dpiScale + m_noteEdit.scrollY, true);
                    m_noteEdit.ResetToEnd(index);
                } else {
                    m_noteEdit.ResetToEnd(m_note.size());
                }
            }
            Redraw();
            return 0;
        }

        case WM_IME_STARTCOMPOSITION:
            if (m_editingNote) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    COMPOSITIONFORM cf{};
                    cf.dwStyle = CFS_POINT;
                    const float top = notif_layout::NoteCardTop(m_panelHDip) + 34.0f;
                    cf.ptCurrentPos = {static_cast<LONG>((kShadowPad + 26.0f) * m_dpiScale + m_noteCaret.caretRelX),
                                       static_cast<LONG>((kShadowPad + top) * m_dpiScale + m_noteCaret.caretRelY)};
                    ImmSetCompositionWindow(himc, &cf);
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;

        case WM_IME_COMPOSITION:
            if (m_activeTab == 1 && m_editingNote) {
                m_followNoteCaret = true;
                if (HIMC himc = ImmGetContext(hwnd)) {
                    if ((lParam & GCS_COMPSTR) != 0) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (bytes > 0) {
                            std::wstring comp(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_COMPSTR, comp.data(), static_cast<DWORD>(bytes));
                            m_noteEdit.imeComp = std::move(comp);
                        } else {
                            m_noteEdit.imeComp.clear();
                        }
                        Redraw();
                    }
                    if ((lParam & GCS_RESULTSTR) != 0) {
                        const LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                        m_noteEdit.imeComp.clear();
                        if (bytes > 0) {
                            std::wstring res(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
                            ImmGetCompositionStringW(himc, GCS_RESULTSTR, res.data(), static_cast<DWORD>(bytes));
                            if (text_edit::InsertText(m_note, m_noteEdit, res, 4096)) {
                                if (m_onNoteChanged) m_onNoteChanged(m_note);
                                Redraw();
                            }
                        }
                        ImmReleaseContext(hwnd, himc);
                        return 0;
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;

        case WM_IME_ENDCOMPOSITION:
            if (!m_noteEdit.imeComp.empty()) {
                m_noteEdit.imeComp.clear();
                Redraw();
            }
            break;

        case WM_CHAR:
            if (m_activeTab == 1 && m_editingNote) {
                m_followNoteCaret = true;
                const wchar_t ch = static_cast<wchar_t>(wParam);
                bool changed = false;
                if (ch == L'\r') {
                    m_noteEdit.imeComp.clear();
                    changed = text_edit::InsertText(m_note, m_noteEdit, L"\n", 4096);
                } else if (ch == L'\b') {
                    m_noteEdit.imeComp.clear();
                    changed = text_edit::Backspace(m_note, m_noteEdit);
                } else if (ch >= 0x20 && ch != 127) {
                    m_noteEdit.imeComp.clear();
                    changed = text_edit::InsertChar(m_note, m_noteEdit, ch, 4096);
                }
                if (changed) {
                    if (m_onNoteChanged) m_onNoteChanged(m_note);
                    Redraw();
                }
                return 0;
            }
            break;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (m_editingNote) {
                    m_editingNote = false;
                    m_noteEdit.imeComp.clear();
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
            if (m_activeTab == 1 && m_editingNote) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                m_followNoteCaret = true;
                if (ctrl && (wParam == 'C' || wParam == 'X') && m_noteEdit.HasSelection()) {
                    const auto selected = text_edit::GetSelectedText(m_note, m_noteEdit);
                    if (selected.empty() || !clipboard_io::WriteText(hwnd, selected)) {
                        MessageBeep(MB_ICONWARNING);
                        return 0;
                    }
                    if (wParam == 'X' && text_edit::DeleteSelection(m_note, m_noteEdit)) {
                        if (m_onNoteChanged) m_onNoteChanged(m_note);
                        Redraw();
                    }
                    return 0;
                }
                if (ctrl && wParam == 'V') {
                    const auto clip = clipboard_io::ReadText(hwnd, 4096, clipboard_io::TextMode::NoteWithTabs);
                    if (text_edit::InsertText(m_note, m_noteEdit, clip, 4096)) {
                        m_noteEdit.imeComp.clear();
                        if (m_onNoteChanged) m_onNoteChanged(m_note);
                        Redraw();
                    }
                    return 0;
                }
                if (ctrl && wParam == 'A') {
                    text_edit::SelectAll(m_note, m_noteEdit);
                    Redraw();
                    return 0;
                }
                if ((wParam == VK_UP || wParam == VK_DOWN) && m_bodyFmt && m_gfx) {
                    text_edit::MoveVertical(m_gfx->DWriteFactory(), m_bodyFmt.get(), m_note, m_noteEdit,
                                            (kPanelW - 52.0f) * m_dpiScale, wParam == VK_UP ? -1 : 1, shift);
                    Redraw();
                    return 0;
                }
                if (wParam == VK_LEFT) {
                    text_edit::MoveLeft(m_note, m_noteEdit, shift);
                    Redraw();
                    return 0;
                }
                if (wParam == VK_RIGHT) {
                    text_edit::MoveRight(m_note, m_noteEdit, shift);
                    Redraw();
                    return 0;
                }
                if (wParam == VK_HOME) {
                    text_edit::MoveHome(m_note, m_noteEdit, shift);
                    Redraw();
                    return 0;
                }
                if (wParam == VK_END) {
                    text_edit::MoveEnd(m_note, m_noteEdit, shift);
                    Redraw();
                    return 0;
                }
                if (wParam == VK_DELETE) {
                    if (text_edit::DeleteForward(m_note, m_noteEdit)) {
                        if (m_onNoteChanged) m_onNoteChanged(m_note);
                        Redraw();
                    }
                    return 0;
                }
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
