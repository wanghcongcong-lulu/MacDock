#include "pch.h"

#include "core/Log.h"
#include "shell/DesktopRecovery.h"

#include <dbt.h>
#include <roapi.h>
#include <utility>

#include "app/Config.h"
#include "core/MathUtil.h"
#include "core/PerfState.h"
#include "core/StringUtil.h"
#include "render/CompositionHost.h"
#include "render/FontManager.h"
#include "render/GraphicsDevice.h"
#include "render/LiquidGlass.h"
#include "shell/AppResolver.h"
#include "shell/ImeHelper.h"
#include "shell/IslandIpc.h"
#include "shell/Launcher.h"
#include "shell/SystemControl.h"
#include "shell/TaskbarController.h"
#include "shell/WorkAreaLogic.h"
#include "ui/ContextMenuWindow.h"
#include "ui/LaunchpadLogic.h"
#include "ui/MacIcons.h"
#include "ui/MenuBarWindow.h"

#ifndef DWMWA_USE_HOSTBACKDROPBRUSH
#define DWMWA_USE_HOSTBACKDROPBRUSH 17
#endif

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

namespace {

constexpr wchar_t kMenuBarClass[] = L"MacDockMenuBar";
constexpr float kBaseBarHeightDip = 28.0f;
constexpr float kBaseVerticalWidthDip = 38.0f;
constexpr UINT_PTR kTimerClock = 101;
constexpr UINT_PTR kTimerAutoHide = 102;
constexpr UINT_PTR kTimerTrayBlink = 103;
constexpr UINT_PTR kTimerIme = 104;
constexpr UINT_PTR kTimerNetSpeed = 105;
constexpr UINT_PTR kTimerClockSeconds = 106;
constexpr UINT_PTR kTimerNativeTrayMenu = 107;
constexpr UINT_PTR kTimerAfterTrayMenu = 108;
constexpr UINT_PTR kTimerImeRefresh = 109;
constexpr UINT_PTR kTimerTrayClick = 110;
constexpr UINT kTopAppBarCallbackMsg = WM_APP + 31;
constexpr UINT kBgAppsReadyMsg = WM_APP + 32;
constexpr UINT kExternalDrivesReadyMsg = WM_APP + 33;
constexpr UINT kAdaptiveColorReadyMsg = WM_APP + 34;
constexpr UINT kNetworkReadyMsg = WM_APP + 35;

bool SampleHorizontalStripColor(int leftPx, int sampleYPx, int widthPx, uint8_t& outR, uint8_t& outG,
                                uint8_t& outB) {
    if (widthPx <= 48) return false;
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    constexpr int kSamplesPerZone = 8;
    constexpr int kZones = 3;
    constexpr int kTotalSamples = kSamplesPerZone * kZones;
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kSamplesPerZone;
    bmi.bmiHeader.biHeight = -1;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t* pixels = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
    bool ok = false;
    if (memDc && dib && pixels) {
        HGDIOBJ old = SelectObject(memDc, dib);
        SetStretchBltMode(memDc, COLORONCOLOR);
        struct SamplePx {
            uint8_t r, g, b;
            int lum;
        } arr[kTotalSamples]{};
        int collected = 0;
        const int zoneStarts[kZones] = {widthPx * 6 / 100, widthPx * 28 / 100, widthPx * 66 / 100};
        const int zoneWidths[kZones] = {std::max(12, widthPx * 20 / 100), std::max(12, widthPx * 11 / 100),
                                        std::max(12, widthPx * 26 / 100)};
        for (int z = 0; z < kZones; ++z) {
            if (StretchBlt(memDc, 0, 0, kSamplesPerZone, 1, screenDc, leftPx + zoneStarts[z], sampleYPx,
                           zoneWidths[z], 1, SRCCOPY)) {
                for (int i = 0; i < kSamplesPerZone; ++i) {
                    const uint32_t p = pixels[i];
                    const uint8_t b = static_cast<uint8_t>(p & 0xFFu);
                    const uint8_t g = static_cast<uint8_t>((p >> 8) & 0xFFu);
                    const uint8_t r = static_cast<uint8_t>((p >> 16) & 0xFFu);
                    arr[collected++] = {r, g, b,
                                        static_cast<int>(r) * 2 + static_cast<int>(g) * 5 + static_cast<int>(b)};
                }
            }
        }
        if (collected >= 6) {
            std::sort(arr, arr + collected,
                      [](const SamplePx& a, const SamplePx& b) { return a.lum < b.lum; });
            const int trim = collected / 5;
            int sumR = 0, sumG = 0, sumB = 0, kept = 0;
            for (int i = trim; i < collected - trim; ++i) {
                sumR += arr[i].r;
                sumG += arr[i].g;
                sumB += arr[i].b;
                ++kept;
            }
            if (kept > 0) {
                outR = static_cast<uint8_t>(sumR / kept);
                outG = static_cast<uint8_t>(sumG / kept);
                outB = static_cast<uint8_t>(sumB / kept);
                ok = true;
            }
        }
        SelectObject(memDc, old);
    }
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool SampleVerticalStripColor(int sampleXPx, int topPx, int heightPx, uint8_t& outR, uint8_t& outG,
                              uint8_t& outB) {
    if (heightPx <= 48) return false;
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    constexpr int kSamples = 16;
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = 1;
    bmi.bmiHeader.biHeight = -kSamples;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t* pixels = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
    bool ok = false;
    if (memDc && dib && pixels) {
        HGDIOBJ old = SelectObject(memDc, dib);
        SetStretchBltMode(memDc, COLORONCOLOR);
        if (StretchBlt(memDc, 0, 0, 1, kSamples, screenDc, sampleXPx, topPx + heightPx / 10, 1,
                       heightPx * 8 / 10, SRCCOPY)) {
            int sumR = 0, sumG = 0, sumB = 0;
            for (int i = 0; i < kSamples; ++i) {
                const uint32_t p = pixels[i];
                sumB += static_cast<int>(p & 0xFFu);
                sumG += static_cast<int>((p >> 8) & 0xFFu);
                sumR += static_cast<int>((p >> 16) & 0xFFu);
            }
            outR = static_cast<uint8_t>(sumR / kSamples);
            outG = static_cast<uint8_t>(sumG / kSamples);
            outB = static_cast<uint8_t>(sumB / kSamples);
            ok = true;
        }
        SelectObject(memDc, old);
    }
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool FindTopMaximizedAppSampleY(HMONITOR mon, const MONITORINFO& mi, int barHeightPx, float dpiScale,
                                int& outSampleYPx) {
    const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    for (HWND h = GetTopWindow(nullptr); h != nullptr; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            continue;
        }
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0) continue;

        wchar_t cls[96]{};
        if (!GetClassNameW(h, cls, ARRAYSIZE(cls))) continue;
        if (wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 || wcscmp(cls, L"#32768") == 0 ||
            wcscmp(cls, L"tooltips_class32") == 0 || wcscmp(cls, L"SysShadow") == 0 ||
            workarea_logic::IsScreenshotWindowClass(cls)) {
            continue;
        }
        if (MonitorFromWindow(h, MONITOR_DEFAULTTONULL) != mon) continue;

        RECT wr{};
        if (!GetWindowRect(h, &wr)) continue;
        const int w = wr.right - wr.left;
        const int hPx = wr.bottom - wr.top;
        if (w < monW * 72 / 100 || hPx < 220) {
            if (wr.top <= mi.rcWork.top + 28 && w > 200) return false;
            continue;
        }
        const bool touchesTop = IsZoomed(h) || (wr.top <= mi.rcWork.top + 12);
        if (touchesTop) {
            const int headerTop = std::max<int>(wr.top, mi.rcMonitor.top + barHeightPx);
            outSampleYPx = std::clamp<int>(
                headerTop + static_cast<int>(std::lround(6.0f * dpiScale)),
                static_cast<int>(mi.rcMonitor.top) + barHeightPx + 2,
                static_cast<int>(mi.rcMonitor.bottom) - 10);
            return true;
        }
        return false;
    }
    return false;
}

std::wstring FormatMacClock(const menu_clock::MenuBarClockOptions& opt, bool compactVertical = false) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return menu_clock::FormatMenuBarClock(st, opt, compactVertical);
}

std::wstring NormalizeBarPos(const std::wstring& pos) {
    if (pos == L"left" || pos == L"right") return pos;
    return L"top";
}

bool TryParseHexRgbColor(const std::wstring& hex, D2D1_COLOR_F& outCol, float& outLum) {
    if (hex.size() != 7 || hex[0] != L'#') return false;
    auto hexNib = [](wchar_t ch) -> int {
        if (ch >= L'0' && ch <= L'9') return ch - L'0';
        if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
        if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
        return -1;
    };
    int vals[6]{};
    for (int i = 0; i < 6; ++i) {
        vals[i] = hexNib(hex[i + 1]);
        if (vals[i] < 0) return false;
    }
    const float r = static_cast<float>((vals[0] << 4) | vals[1]) / 255.0f;
    const float g = static_cast<float>((vals[2] << 4) | vals[3]) / 255.0f;
    const float b = static_cast<float>((vals[4] << 4) | vals[5]) / 255.0f;
    outCol = D2D1::ColorF(r, g, b, 0.98f);
    outLum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    return true;
}

}  // namespace

MenuBarWindow::~MenuBarWindow() {
    Shutdown();
}

void MenuBarWindow::Shutdown() {
    m_enabled = false;
    m_trayLifetime->store(false);
    CancelImeRefresh();
    CancelTrayMenuRequest();
    m_trayPress.Cancel();
    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->Hide();
    if (m_hwnd) KillTimer(m_hwnd, kTimerAfterTrayMenu);
    m_asyncNetwork.Stop();
    m_asyncDrives.Stop();
    if (m_asyncColorGen) m_asyncColorGen->fetch_add(1, std::memory_order_acq_rel);
    m_adaptiveColorRetryPending = false;
    UnregisterTopAppBar();
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerClock);
        KillTimer(m_hwnd, kTimerClockSeconds);
        KillTimer(m_hwnd, kTimerAutoHide);
        KillTimer(m_hwnd, kTimerTrayBlink);
        KillTimer(m_hwnd, kTimerIme);
        KillTimer(m_hwnd, kTimerNetSpeed);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void MenuBarWindow::Initialize(HINSTANCE hInst, CompositionHost& host, GraphicsDevice& gfx,
                               ContextMenuWindow& contextMenu, Callbacks callbacks) {
    m_trayLifetime->store(false);
    m_trayLifetime = std::make_shared<std::atomic<bool>>(true);
    m_asyncBgBusy = std::make_shared<std::atomic<bool>>(false);
    m_asyncBgPending = std::make_shared<std::vector<BackgroundTrayApp>>();
    m_gfx = &gfx;
    m_contextMenu = &contextMenu;
    m_callbacks = std::move(callbacks);
    m_userProfile = UserProfile::LoadCurrentUser();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = &MenuBarWindow::WndProc;
    wc.lpszClassName = kMenuBarClass;
    RegisterClassExW(&wc);

    m_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kMenuBarClass, L"MacDockMenuBar", WS_POPUP, 0, 0, 1280, 28, nullptr, nullptr, hInst, this);
    if (!m_hwnd) return;
    m_asyncNetwork = {};
    m_asyncDrives = {};
    m_lastNetworkRequestMs = 0;
    // 解绑菜单栏 IME 上下文，避免菜单栏重绘/悬停干扰前台应用输入法候选窗定位
    ImmAssociateContext(m_hwnd, nullptr);

    const BOOL enableBackdrop = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enableBackdrop, sizeof(enableBackdrop));
    m_glass.Attach(m_hwnd, host, gfx, true);
}

void MenuBarWindow::Configure(bool enabled, bool reserveTop, HMONITOR monitor, float dpiScale,
                              const Theme& theme, bool trayCollapsed,
                              const std::vector<std::wstring>& pinnedTrayApps, float opacity, bool autoHide,
                              const std::wstring& barStyle,
                              const std::vector<std::wstring>& hiddenSystemItems,
                              float sizeScale, const std::wstring& barPosition) {
    const std::wstring nextPos = NormalizeBarPos(barPosition);
    const bool posChanged = (nextPos != m_position);
    m_enabled = enabled;
    m_reserveTop = reserveTop;
    m_autoHide = autoHide;
    m_barStyle = (barStyle == L"transparent" || barStyle == L"glass") ? barStyle : L"adaptive";
    m_position = nextPos;
    m_sizeScale = mathx::Clamp(sizeScale, 0.80f, 1.45f);
    m_monitor = monitor ? monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    m_dpiScale = std::max(1.0f, dpiScale);
    m_theme = theme;
    m_effectiveDark = theme.dark;
    m_trayCollapsed = trayCollapsed;
    m_pinnedTrayApps = pinnedTrayApps;
    m_hiddenSystemItems.clear();
    for (const auto& k : hiddenSystemItems) {
        if (!k.empty()) m_hiddenSystemItems.insert(AppResolver::NormalizeLower(k));
    }
    m_barOpacity = mathx::Clamp(opacity, 0.0f, 0.90f);

    if (!m_hwnd) return;

    if (!m_enabled) {
        CancelImeRefresh();
        KillTimer(m_hwnd, kTimerClock);
        KillTimer(m_hwnd, kTimerClockSeconds);
        KillTimer(m_hwnd, kTimerAutoHide);
        KillTimer(m_hwnd, kTimerIme);
        KillTimer(m_hwnd, kTimerNetSpeed);
        KillTimer(m_hwnd, kTimerTrayBlink);
        UnregisterTopAppBar();
        ShowWindow(m_hwnd, SW_HIDE);
        return;
    }

    if (posChanged && m_appBarRegistered) {
        UnregisterTopAppBar();
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(m_monitor, &mi);
    m_monLeftPx = mi.rcMonitor.left;
    m_monTopPx = mi.rcMonitor.top;
    m_monRightPx = mi.rcMonitor.right;
    m_monBottomPx = mi.rcMonitor.bottom;

    if (IsVertical()) {
        const float barWidthDip = std::round(kBaseVerticalWidthDip * m_sizeScale);
        m_widthPx = std::max(30, static_cast<int>(std::lround(barWidthDip * m_dpiScale)));
        m_heightPx = std::max(320, m_monBottomPx - m_monTopPx);
        m_barLeftPx = (m_position == L"right") ? (m_monRightPx - m_widthPx) : m_monLeftPx;
        m_barTopPx = m_monTopPx;
    } else {
        const float barHeightDip = std::round(kBaseBarHeightDip * m_sizeScale);
        m_widthPx = std::max(320, m_monRightPx - m_monLeftPx);
        m_heightPx = std::max(22, static_cast<int>(std::lround(barHeightDip * m_dpiScale)));
        m_barLeftPx = m_monLeftPx;
        m_barTopPx = m_monTopPx;
    }
    m_widthDip = static_cast<float>(m_widthPx) / m_dpiScale;
    m_heightDip = static_cast<float>(m_heightPx) / m_dpiScale;

    m_avatarGpuBmp = nullptr;
    m_bgIconGpuCache.clear();
    m_glass.ConfigureMenuBar(m_widthPx, m_heightPx, m_dpiScale, m_theme, m_barOpacity);

    const float fs = m_sizeScale;
    m_boldFmt = m_glass.CreateTextFormat(12.5f * fs, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    // 顶部「窗口」「前往」菜单专用格式：采用与 macOS 原生菜单栏一致的 SemiBold 字重且关闭字符省略号，
    // 彻底消除 Microsoft YaHei UI 无 500 字重回落 400 导致的字体/粗细割裂与右端裁剪！
    m_menuItemFmt =
        m_glass.CreateTextFormat(12.5f * fs, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_regFmt = m_glass.CreateTextFormat(
        (IsVertical() ? 10.6f : 12.5f) * fs, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, true);
    m_batInsideFmt = m_glass.CreateTextFormat(
        9.2f * fs, DWRITE_FONT_WEIGHT_EXTRA_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_smallBadgeFmt = m_glass.CreateTextFormat(
        9.0f * fs, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    m_imeKeycapFmt = m_glass.CreateTextFormat(
        10.0f * fs, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false);
    // 顶栏流量/网速模块强制采用苹果级排版栈（SF Pro + 苹方）保证字重与等宽数字视觉统一
    m_netSpeedFmt = FontManager::CreateAppleTextFormat(
        m_gfx->DWriteFactory(), (IsVertical() ? 7.8f : 8.8f) * fs * m_dpiScale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        IsVertical() ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING, false);

    if (EffectiveAutoHide()) {
        UnregisterTopAppBar();
        m_autoHideRevealed = false;
        m_autoHideSlide = 1.0f;
        m_autoHideLeaveMs = 0;
        ShowWindow(m_hwnd, SW_HIDE);
        SetTimer(m_hwnd, kTimerAutoHide, 65, nullptr);
    } else {
        KillTimer(m_hwnd, kTimerAutoHide);
        m_autoHideRevealed = true;
        m_autoHideSlide = 0.0f;
        if (!m_fullscreenHidden) {
            SetWindowPos(m_hwnd, HWND_TOPMOST, m_barLeftPx, m_barTopPx, m_widthPx, m_heightPx,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (m_reserveTop) {
            if (!m_fullscreenHidden) {
                m_pendingAppBarReregister = false;
                m_lastAppBarRect = {};
                RegisterTopAppBar();
            } else {
                // BUG-1 修复：低分辨率独占全屏游戏退出切回桌面分辨率触发 WM_DISPLAYCHANGE 时，m_fullscreenHidden 仍为 true；
                // 严禁在此刻调用 UnregisterTopAppBar() 自毁 AppBar 注册态，改为标记待重注册，退出全屏瞬间立刻按新分辨率校准工作区！
                m_pendingAppBarReregister = true;
            }
        } else {
            m_pendingAppBarReregister = false;
            UnregisterTopAppBar();
        }
    }

    m_lastAppliedTint = {1, 2, 3, 4};
    m_lastAdaptiveSampleMs = 0;
    RefreshAdaptiveColor(false);
    m_bgRefreshCounter = 3;
    PollInputMethodFast();
    m_clockText.clear();
    RefreshStatus();
    // 顶部栏常规状态 3000ms 刷新；若开启秒数显示则由轻量级 250ms kTimerClockSeconds 独立更新文字（零网络/电量/托盘开销）
    SetTimer(m_hwnd, kTimerClock, 3000, nullptr);
    SyncClockSecondTimer();
    SetTimer(m_hwnd, kTimerIme, 480, nullptr);
    if (!IsSystemItemHidden(L"net_speed")) {
        SystemAudio::SampleNetworkSpeed();  // 预热基线，1 秒后即可呈现真实瞬时吞吐
        SetTimer(m_hwnd, kTimerNetSpeed, 1000, nullptr);
    } else {
        KillTimer(m_hwnd, kTimerNetSpeed);
    }
    RefreshExternalDrivesAsync();
    if (!m_flashingPinKeys.empty()) {
        SetTimer(m_hwnd, kTimerTrayBlink, 300, nullptr);
    }
}

void MenuBarWindow::SetScale(float sizeScale) {
    const float clamped = mathx::Clamp(sizeScale, 0.80f, 1.45f);
    if (std::fabs(clamped - m_sizeScale) < 0.005f) return;
    std::vector<std::wstring> hiddenVec(m_hiddenSystemItems.begin(), m_hiddenSystemItems.end());
    Configure(m_enabled, m_reserveTop, m_monitor, m_dpiScale, m_theme, m_trayCollapsed, m_pinnedTrayApps,
              m_barOpacity, m_autoHide, m_barStyle, hiddenVec, clamped, m_position);
}

void MenuBarWindow::SetPosition(const std::wstring& barPosition) {
    const std::wstring norm = NormalizeBarPos(barPosition);
    if (norm == m_position) return;
    std::vector<std::wstring> hiddenVec(m_hiddenSystemItems.begin(), m_hiddenSystemItems.end());
    Configure(m_enabled, m_reserveTop, m_monitor, m_dpiScale, m_theme, m_trayCollapsed, m_pinnedTrayApps,
              m_barOpacity, m_autoHide, m_barStyle, hiddenVec, m_sizeScale, norm);
}

void MenuBarWindow::SetCenterExclusion(float halfWidthDip) {
    const float clamped = std::max(0.0f, halfWidthDip);
    if (std::fabs(clamped - m_centerExclusionHalfDip) < 1.5f) return;
    m_centerExclusionHalfDip = clamped;
    if (m_enabled && !IsVertical()) {
        RebuildLayout();
        Redraw();
    }
}

void MenuBarWindow::TickAutoHide() {
    if (!m_enabled || !EffectiveAutoHide() || !m_hwnd || m_fullscreenHidden) return;

    POINT pt{};
    GetCursorPos(&pt);

    const ULONGLONG now = GetTickCount64();
    bool touchEdge = false;
    bool insideBar = false;
    if (m_position == L"left") {
        const bool onMonY = (pt.y >= m_monTopPx && pt.y < m_monBottomPx);
        touchEdge = onMonY && (pt.x >= m_monLeftPx - 3 && pt.x <= m_monLeftPx + 4);
        insideBar = onMonY && (pt.x >= m_monLeftPx - 3 && pt.x <= m_monLeftPx + m_widthPx + 8);
    } else if (m_position == L"right") {
        const bool onMonY = (pt.y >= m_monTopPx && pt.y < m_monBottomPx);
        touchEdge = onMonY && (pt.x >= m_monRightPx - 5 && pt.x <= m_monRightPx + 3);
        insideBar = onMonY && (pt.x >= m_monRightPx - m_widthPx - 8 && pt.x <= m_monRightPx + 3);
    } else {
        const bool onMonX = (pt.x >= m_monLeftPx && pt.x < m_monRightPx);
        // Item 17：最大化自动隐藏模式下，豁免右上角窗口三按钮区域（最小化/最大化/关闭，宽 165 DIP），绝不弹下遮挡！
        const int rightButtonsGuardPx = static_cast<int>(std::lround(165.0f * m_dpiScale));
        const bool inRightWindowButtonsZone =
            m_maximizedAutoHide && (pt.x >= m_monRightPx - rightButtonsGuardPx);
        const bool atTopEdge = onMonX && !inRightWindowButtonsZone &&
                               (pt.y >= m_monTopPx - 3 && pt.y <= m_monTopPx + 3);
        // 若刚因最大化进入自动隐藏时鼠标正停在顶部区域，必须先移出顶部（y > barH + 14）再回到顶边才允许唤出，根治点最大化瞬间反弹！
        if (m_waitCursorLeaveTopBeforeReveal) {
            if (!onMonX || pt.y > m_monTopPx + m_heightPx + 14) {
                m_waitCursorLeaveTopBeforeReveal = false;
            }
        }
        if (atTopEdge && !m_waitCursorLeaveTopBeforeReveal) {
            if (m_maximizedAutoHide && !m_autoHideRevealed) {
                if (m_topEdgeHoverSinceMs == 0) m_topEdgeHoverSinceMs = now;
                touchEdge = (now - m_topEdgeHoverSinceMs >= 130ULL);
            } else {
                touchEdge = true;
            }
        } else {
            m_topEdgeHoverSinceMs = 0;
        }
        // UX-04：!inRightWindowButtonsZone 仅用于未展开时的顶边防误唤出；
        // 一旦菜单栏已展开（m_autoHideRevealed），鼠标滑向最右侧点击时钟/控制中心时必须完整保持展开，
        // 严禁 360ms 自动缩回导致用户穿透误点底下最大化窗口右上角的「×」关闭按钮！
        insideBar = onMonX && (pt.y >= m_monTopPx - 3 && pt.y <= m_monTopPx + m_heightPx + 6);
    }
    const HWND nativeMenuHwnd = FindWindowW(L"#32768", nullptr);
    const HWND trayPopupHwnd = FindWindowW(L"MacDockTrayPopup", nullptr);
    const bool nativeTrayMenuOpen =
        (nativeMenuHwnd && IsWindowVisible(nativeMenuHwnd)) ||
        (trayPopupHwnd && IsWindowVisible(trayPopupHwnd)) ||
        TrayBridge::IsWithinUserTrayClickSuppressionWindow(1800);
    const bool popupOpen =
        (m_contextMenu && m_contextMenu->IsVisibleFor(ContextMenuSource::MenuBar)) || nativeTrayMenuOpen;

    if (touchEdge || (m_autoHideRevealed && (insideBar || popupOpen))) {
        m_autoHideRevealed = true;
        m_autoHideLeaveMs = 0;
    } else if (m_autoHideRevealed) {
        if (m_autoHideLeaveMs == 0) {
            m_autoHideLeaveMs = now;
        } else if (now - m_autoHideLeaveMs >= (m_maximizedAutoHide ? 360ULL : 650ULL)) {
            m_autoHideRevealed = false;
            m_hoverIndex = -1;
        }
    }

    const float targetSlide = m_autoHideRevealed ? 0.0f : 1.0f;
    if (std::fabs(m_autoHideSlide - targetSlide) > 0.01f) {
        const float step = m_autoHideRevealed ? 0.24f : 0.26f;
        if (m_autoHideSlide < targetSlide) m_autoHideSlide = std::min(targetSlide, m_autoHideSlide + step);
        else m_autoHideSlide = std::max(targetSlide, m_autoHideSlide - step);

        if (m_autoHideSlide >= 0.99f) {
            m_autoHideSlide = 1.0f;
            ShowWindow(m_hwnd, SW_HIDE);
            SetTimer(m_hwnd, kTimerAutoHide, 65, nullptr);
        } else {
            int xPos = m_barLeftPx;
            int yPos = m_barTopPx;
            if (m_position == L"left") {
                xPos = m_monLeftPx - static_cast<int>(std::lround(m_autoHideSlide * m_widthPx));
            } else if (m_position == L"right") {
                xPos = m_monRightPx - m_widthPx + static_cast<int>(std::lround(m_autoHideSlide * m_widthPx));
            } else {
                yPos = m_monTopPx - static_cast<int>(std::lround(m_autoHideSlide * m_heightPx));
            }
            SetWindowPos(m_hwnd, HWND_TOPMOST, xPos, yPos, m_widthPx, m_heightPx,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            SetTimer(m_hwnd, kTimerAutoHide, 16, nullptr);
        }
    } else {
        SetTimer(m_hwnd, kTimerAutoHide, 65, nullptr);
    }
}

void MenuBarWindow::SetOpacity(float opacity) {
    m_barOpacity = mathx::Clamp(opacity, 0.0f, 0.90f);
    if (!m_enabled || !m_hwnd) return;
    RefreshAdaptiveColor(true);
}

void MenuBarWindow::SetVisualPersonalization(float blurRadiusDip, const std::wstring& textColorMode,
                                             const std::wstring& customTextColorHex, float borderOpacity) {
    const float nextBlur = mathx::Clamp(blurRadiusDip, 0.0f, 60.0f);
    std::wstring nextMode = L"auto";
    if (textColorMode == L"dark" || textColorMode == L"light" || textColorMode == L"custom") {
        nextMode = textColorMode;
    }
    std::wstring nextHex = (customTextColorHex.size() == 7 && customTextColorHex[0] == L'#')
                               ? customTextColorHex
                               : L"#FFFFFF";
    const float nextBorder = mathx::Clamp(borderOpacity, 0.0f, 1.0f);

    const bool changed = (std::fabs(nextBlur - m_customBlurRadiusDip) > 0.05f) ||
                         (nextMode != m_textColorMode) ||
                         (nextHex != m_customTextColorHex) ||
                         (std::fabs(nextBorder - m_borderOpacity) > 0.004f);
    m_customBlurRadiusDip = nextBlur;
    m_textColorMode = std::move(nextMode);
    m_customTextColorHex = std::move(nextHex);
    m_borderOpacity = nextBorder;
    if (changed && m_enabled && m_hwnd) {
        m_lastAdaptiveSampleMs = 0;
        RefreshAdaptiveColor(true);
    }
}

void MenuBarWindow::SyncClockSecondTimer() {
    if (!m_hwnd) return;
    if (m_enabled && !IsVertical() && !IsSystemItemHidden(L"clock") &&
        menu_clock::NeedsFastSecondTimer(m_clockOptions)) {
        SetTimer(m_hwnd, kTimerClockSeconds, 250, nullptr);
    } else {
        KillTimer(m_hwnd, kTimerClockSeconds);
    }
}

void MenuBarWindow::RefreshClockOnlyFast() {
    if (!m_enabled || m_fullscreenHidden || IsSystemItemHidden(L"clock")) return;
    const std::wstring newClock = FormatMacClock(m_clockOptions, IsVertical());
    if (newClock == m_clockText) return;
    const bool lenChanged = (newClock.size() != m_clockText.size());
    m_clockText = newClock;
    if (lenChanged || m_items.empty()) {
        RebuildLayout();
    } else {
        bool updatedInPlace = false;
        for (auto& it : m_items) {
            if (it.id == BarItemId::Clock) {
                it.text = m_clockText;
                updatedInPlace = true;
                break;
            }
        }
        if (!updatedInPlace) RebuildLayout();
    }
    Redraw();
}

void MenuBarWindow::SetClockFormat(const menu_clock::MenuBarClockOptions& opt) {
    menu_clock::MenuBarClockOptions norm;
    norm.dateStyle = menu_clock::NormalizeDateStyle(opt.dateStyle);
    norm.weekdayStyle = menu_clock::NormalizeWeekdayStyle(opt.weekdayStyle);
    norm.use24Hour = opt.use24Hour;
    norm.amPmStyle = menu_clock::NormalizeAmPmStyle(opt.amPmStyle);
    norm.showSeconds = opt.showSeconds;
    norm.customFormat = menu_clock::SanitizeCustomClockFormat(opt.customFormat);
    if (norm == m_clockOptions) return;
    m_clockOptions = std::move(norm);
    SyncClockSecondTimer();
    if (m_enabled && m_hwnd) {
        m_clockText = FormatMacClock(m_clockOptions, IsVertical());
        RebuildLayout();
        Redraw();
    }
}

void MenuBarWindow::SetBarStyle(const std::wstring& barStyle) {
    const std::wstring norm = (barStyle == L"transparent" || barStyle == L"glass") ? barStyle : L"adaptive";
    if (m_barStyle == norm) return;
    m_barStyle = norm;
    if (!m_enabled || !m_hwnd) return;
    m_lastAdaptiveSampleMs = 0;
    RefreshAdaptiveColor(true);
}

void MenuBarWindow::SyncHiddenSystemItems(const std::vector<std::wstring>& hiddenSystemItems) {
    std::unordered_set<std::wstring> next;
    for (const auto& k : hiddenSystemItems) {
        if (!k.empty()) next.insert(AppResolver::NormalizeLower(k));
    }
    if (next == m_hiddenSystemItems) return;
    m_hiddenSystemItems = std::move(next);
    if (m_enabled && m_hwnd) {
        if (!IsSystemItemHidden(L"net_speed")) {
            SystemAudio::SampleNetworkSpeed();
            SetTimer(m_hwnd, kTimerNetSpeed, 1000, nullptr);
        } else {
            KillTimer(m_hwnd, kTimerNetSpeed);
        }
        SyncClockSecondTimer();
        RebuildLayout();
        Redraw();
    }
}

bool MenuBarWindow::IsSystemItemHidden(const wchar_t* key) const {
    if (!key || !key[0]) return false;
    return m_hiddenSystemItems.count(AppResolver::NormalizeLower(key)) > 0;
}

void MenuBarWindow::EnsureTopmostAboveNormalWindows() {
    if (!m_enabled || !m_hwnd || m_fullscreenHidden || EffectiveAutoHide() || m_tempPassThrough) return;
    const RECT barRc{m_barLeftPx, m_barTopPx, m_barLeftPx + m_widthPx, m_barTopPx + m_heightPx};
    bool needRaise = false;
    for (HWND prev = GetWindow(m_hwnd, GW_HWNDPREV); prev != nullptr; prev = GetWindow(prev, GW_HWNDPREV)) {
        if (!IsWindowVisible(prev) || IsIconic(prev)) continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(prev, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            continue;
        }
        const LONG_PTR ex = GetWindowLongPtrW(prev, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0) continue;

        wchar_t cls[96]{};
        if (!GetClassNameW(prev, cls, ARRAYSIZE(cls))) continue;
        // BUG-19B：遇到现代微信 4.x / QQ NT / Snipaste 2.x / PixPin / 系统截图遮罩窗时严禁反超抢置顶！
        if (workarea_logic::IsScreenshotWindowClass(cls) || workarea_logic::IsLiveScreenshotOverlayWindow(prev)) {
            return;
        }
        if (wcsncmp(cls, L"MacDock", 7) == 0 || wcscmp(cls, L"#32768") == 0 ||
            wcscmp(cls, L"tooltips_class32") == 0 || wcscmp(cls, L"SysShadow") == 0 ||
            wcscmp(cls, L"QWindowPopupSaveBits") == 0) {
            continue;
        }
        RECT wr{}, inter{};
        if (GetWindowRect(prev, &wr) && IntersectRect(&inter, &wr, &barRc) &&
            MonitorFromWindow(prev, MONITOR_DEFAULTTONULL) == m_monitor) {
            needRaise = true;
            break;
        }
    }
    if (needRaise) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        if (HWND hIsland = island_ipc::FindManagedIslandWindow();
            hIsland && IsWindowVisible(hIsland)) {
            SetWindowPos(hIsland, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
        if (m_contextMenu && m_contextMenu->IsVisible() && m_contextMenu->Hwnd()) {
            SetWindowPos(m_contextMenu->Hwnd(), HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
    }
}

void MenuBarWindow::ApplyAdaptiveVisualState(bool wantBlur, RgbaColor wantTint, bool wantDark, bool hideScrim,
                                             bool forceRedraw) {
    // Item 12：支持独立背景模糊半径（menuBarBlurRadius）与文字/边框对比度个性化
    // When the compositor cannot sample the wallpaper, pair the fallback
    // tint with the matching text colour. Respect the explicit clear mode.
    if ((!m_theme.transparency || !m_gfx || !m_gfx->CanSampleBackdrop()) &&
        (wantBlur || wantTint.a || !m_theme.transparency)) {
        wantDark=m_theme.dark;
        const uint8_t a=!m_theme.transparency ? 255 : static_cast<uint8_t>(std::clamp(100+wantTint.a/2,112,224));
        wantTint=wantDark ? RgbaColor{23,25,32,a} : RgbaColor{245,249,255,a};
        hideScrim=true;
        wantBlur=false;
    }
    const bool allowBlurByRadius = wantBlur && (m_customBlurRadiusDip > 0.5f);
    const bool tintChanged = forceRedraw ||
                             (allowBlurByRadius != m_lastAppliedBlur) ||
                             (wantTint.r != m_lastAppliedTint.r) ||
                             (wantTint.g != m_lastAppliedTint.g) ||
                             (wantTint.b != m_lastAppliedTint.b) ||
                             (wantTint.a != m_lastAppliedTint.a) ||
                             (std::fabs(m_barOpacity - m_lastAppliedOpacity) > 0.002f) ||
                             (std::fabs(m_customBlurRadiusDip - m_lastAppliedBlurSigma) > 0.1f) ||
                             (m_theme.transparency != m_lastAppliedTransparency);
    const bool fgChanged = (wantDark != m_effectiveDark) || (hideScrim != m_hideScrimAndSep);

    if (tintChanged) {
        m_lastAppliedBlur = allowBlurByRadius;
        m_lastAppliedTint = wantTint;
        m_lastAppliedOpacity = m_barOpacity;
        m_lastAppliedBlurSigma = m_customBlurRadiusDip;
        m_lastAppliedTransparency = m_theme.transparency;
        m_glass.SetMenuBarBackdropState(allowBlurByRadius, wantTint, m_barOpacity, m_customBlurRadiusDip);
    }
    m_effectiveDark = wantDark;
    m_hideScrimAndSep = hideScrim;

    if (forceRedraw || fgChanged || tintChanged) {
        Redraw();
    }
}

void MenuBarWindow::RefreshAdaptiveColor(bool forceRedraw) {
    if (!m_enabled || !m_hwnd || m_fullscreenHidden) return;
    HWND fg = GetForegroundWindow();
    if (fg && workarea_logic::IsLiveScreenshotOverlayWindow(fg)) return;

    const uint64_t nowMs = GetTickCount64();
    const uint64_t minSampleIntervalMs =
        (m_barStyle == L"transparent" || (m_barStyle == L"glass" && m_barOpacity >= 0.22f))
            ? 12000ULL
            : 4200ULL;
    if (!forceRedraw && fg == m_lastAdaptiveFgHwnd && m_lastAdaptiveSampleMs != 0 &&
        (nowMs - m_lastAdaptiveSampleMs) < minSampleIntervalMs) {
        return;
    }
    m_lastAdaptiveFgHwnd = fg;
    m_lastAdaptiveSampleMs = nowMs;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(m_monitor ? m_monitor : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) {
        return;
    }

    // 关键修复：仅在 0%（<= 0.002f）时作为完全无底模式，1%~90% 全程走同一条连续平滑 HostBackdrop 曲线！
    const bool pureTransRequested = (m_barStyle == L"transparent") ||
                                    (m_barStyle == L"glass" && m_barOpacity <= 0.002f);

    // 经典毛玻璃（>= 22% 浓度）无需任何屏幕读回，直接在 UI 线程零阻塞即时生效
    if (!pureTransRequested && m_barStyle != L"adaptive") {
        const float effAlpha = mathx::Clamp(m_barOpacity, 0.0f, 0.90f);
        const auto a = static_cast<uint8_t>(std::lround(effAlpha * 255.0f));
        const RgbaColor wantTint = m_theme.dark ? RgbaColor{22, 26, 36, a} : RgbaColor{250, 252, 255, a};
        if (effAlpha >= 0.22f) {
            m_asyncColorGen->fetch_add(1, std::memory_order_acq_rel);
            m_adaptiveColorRetryPending = false;
            ApplyAdaptiveVisualState(true, wantTint, m_theme.dark, false, forceRedraw);
            return;
        }
        // 低浓度毛玻璃拖动滑块时先即时刷新透明度（0ms 响应），后台线程随后补精确前景色反差
        if (forceRedraw) {
            ApplyAdaptiveVisualState(true, wantTint, m_effectiveDark, false, true);
        }
    } else if (pureTransRequested && forceRedraw) {
        ApplyAdaptiveVisualState(false, {0, 0, 0, 0}, m_effectiveDark, true, true);
    }

    // v4.0.3 P2 性能精修：彻底移除 UI 主线程同步 GetDC(nullptr)+StretchBlt 读回，
    // 统一在低优先级后台线程异步取样并通过 kAdaptiveColorReadyMsg 投递结果，消除 HDR/VRR/游戏切窗 GPU 冲刷毛刺！
    const bool isVertical = IsVertical();
    const bool hasMaxApp = (!pureTransRequested && m_barStyle == L"adaptive" && !isVertical);
    int maxWinSampleY = 0;
    const bool foundMaxApp =
        hasMaxApp && FindTopMaximizedAppSampleY(m_monitor, mi, m_heightPx, m_dpiScale, maxWinSampleY);

    const int edgeSampleX = (m_position == L"right") ? (m_barLeftPx - 3) : (m_barLeftPx + m_widthPx + 3);
    const int edgeSampleY = (!m_lastAppliedBlur && m_lastAppliedTint.a == 0)
                                ? (static_cast<int>(mi.rcMonitor.top) + 1)
                                : (static_cast<int>(mi.rcMonitor.top) + m_heightPx + 3);

    const uint64_t gen = m_asyncColorGen->fetch_add(1, std::memory_order_acq_rel) + 1;
    if (m_asyncColorBusy->exchange(true, std::memory_order_acq_rel)) {
        m_adaptiveColorRetryPending = true;
        return;
    }
    m_adaptiveColorRetryPending = false;

    const HWND targetHwnd = m_hwnd;
    const std::wstring barStyle = m_barStyle;
    const float barOpacity = m_barOpacity;
    const float customBlur = m_customBlurRadiusDip;
    const bool themeDark = m_theme.dark;
    const int monLeftPx = m_monLeftPx;
    const int monTopPx = m_monTopPx;
    const int widthPx = m_widthPx;
    const int heightPx = m_heightPx;

    auto mu = m_asyncColorMutex;
    auto pending = m_asyncColorPending;
    auto busy = m_asyncColorBusy;
    auto genAtom = m_asyncColorGen;

    std::thread([targetHwnd, mu, pending, busy, genAtom, gen, forceRedraw, pureTransRequested, barStyle, barOpacity,
                 customBlur, themeDark, isVertical, foundMaxApp, maxWinSampleY, edgeSampleX, edgeSampleY, monLeftPx,
                 monTopPx, widthPx, heightPx]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        AdaptiveSampleResult res{};
        res.gen = gen;
        res.forceRedraw = forceRedraw;
        res.wantDark = themeDark;

        auto sampleEdge = [&](uint8_t& sr, uint8_t& sg, uint8_t& sb) -> bool {
            if (isVertical) {
                return SampleVerticalStripColor(edgeSampleX, monTopPx, heightPx, sr, sg, sb);
            }
            return SampleHorizontalStripColor(monLeftPx, edgeSampleY, widthPx, sr, sg, sb);
        };

        if (pureTransRequested) {
            res.wantBlur = false;
            res.wantTint = {0, 0, 0, 0};
            res.hideScrim = true;
            uint8_t sr = 0, sg = 0, sb = 0;
            if (sampleEdge(sr, sg, sb)) {
                res.wantDark = launchpad_logic::ShouldUseWhiteMenuBarForeground(sr, sg, sb, true);
            }
            res.valid = true;
        } else if (barStyle == L"adaptive") {
            if (foundMaxApp) {
                uint8_t sr = 24, sg = 28, sb = 36;
                if (SampleHorizontalStripColor(monLeftPx, maxWinSampleY, widthPx, sr, sg, sb)) {
                    res.wantBlur = false;
                    res.wantTint = {sr, sg, sb, 248};
                    res.wantDark = launchpad_logic::ShouldUseWhiteMenuBarForeground(sr, sg, sb, false);
                    res.hideScrim = true;
                    res.valid = true;
                }
            }
            if (!res.valid) {
                // 模块5 #3：adaptive 桌面态尊重用户的模糊半径滑块（>0.5px 即开启通透液态背景模糊折射）
                res.wantBlur = (customBlur > 0.5f);
                res.wantTint = {0, 0, 0, 0};
                res.hideScrim = true;
                uint8_t sr = 0, sg = 0, sb = 0;
                if (sampleEdge(sr, sg, sb)) {
                    res.wantDark = launchpad_logic::ShouldUseWhiteMenuBarForeground(sr, sg, sb, true);
                }
                res.valid = true;
            }
        } else {
            res.wantBlur = true;
            const float effAlpha = mathx::Clamp(barOpacity, 0.0f, 0.90f);
            const auto a = static_cast<uint8_t>(std::lround(effAlpha * 255.0f));
            res.wantTint = themeDark ? RgbaColor{22, 26, 36, a} : RgbaColor{250, 252, 255, a};
            uint8_t sr = themeDark ? 40 : 236;
            uint8_t sg = themeDark ? 44 : 240;
            uint8_t sb = themeDark ? 52 : 246;
            sampleEdge(sr, sg, sb);
            uint8_t effR = sr, effG = sg, effB = sb;
            launchpad_logic::CompositeTintOverBackground(sr, sg, sb, res.wantTint.r, res.wantTint.g, res.wantTint.b,
                                                         effAlpha, effR, effG, effB);
            res.wantDark = launchpad_logic::ShouldUseWhiteMenuBarForeground(effR, effG, effB, true);
            res.hideScrim = false;
            res.valid = true;
        }

        if (gen == genAtom->load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(*mu);
            *pending = res;
        }
        busy->store(false, std::memory_order_release);
        if (targetHwnd && IsWindow(targetHwnd)) {
            PostMessageW(targetHwnd, kAdaptiveColorReadyMsg, 0, 0);
        }
    }).detach();
}

void MenuBarWindow::SetFullscreenHidden(bool hidden) {
    if (m_fullscreenHidden == hidden) return;
    m_fullscreenHidden = hidden;
    if (!m_enabled || !m_hwnd) return;
    // UX-03 & BUG-1：普通未切分辨率全屏进出仅隐藏/显示窗口不抖动工作区；
    // 但若在低分辨率独占全屏期间发生了 WM_DISPLAYCHANGE / Explorer 重置工作区导致边缘预留丢失或未注册，
    // 退出全屏瞬间必须立即调用 EnsureWorkAreaReserved() 自动补注册并恢复边缘工作区！
    if (hidden) {
        CancelImeRefresh();
        ShowWindow(m_hwnd, SW_HIDE);
    } else if (EffectiveAutoHide()) {
        m_pendingAppBarReregister = false;
        m_autoHideRevealed = false;
        m_autoHideSlide = 1.0f;
        ShowWindow(m_hwnd, SW_HIDE);
        SetTimer(m_hwnd, kTimerAutoHide, 65, nullptr);
    } else {
        const HWND zTarget = m_tempPassThrough ? HWND_NOTOPMOST : HWND_TOPMOST;
        SetWindowPos(m_hwnd, zTarget, m_barLeftPx, m_barTopPx, m_widthPx, m_heightPx,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | (m_tempPassThrough ? SWP_NOZORDER : 0));
        if (m_reserveTop) {
            if (m_pendingAppBarReregister || !m_appBarRegistered) {
                m_pendingAppBarReregister = false;
                m_lastAppBarRect = {};
            }
            EnsureWorkAreaReserved();
        }
        m_glass.ReapplyWindowBlurAccent();
        RefreshAdaptiveColor(true);
    }
}

void MenuBarWindow::HandleTaskbarCreated() {
    // Explorer's registration table belongs to its process, not to this HWND.
    ++m_appBarEpoch;
    m_appBarRetryCount = 0;
    m_appBarRegistered=false;
    m_lastAppBarRect={};
    m_lastAppBarCallbackMs=0;
    m_pendingAppBarReregister=m_enabled && m_reserveTop && !EffectiveAutoHide();
}

void MenuBarWindow::RetryPendingAppBar() {
    if (!m_hwnd || m_inAppBarUpdate || m_fullscreenHidden) return;
    if (!m_pendingAppBarRemoval && !m_pendingAppBarReregister && !m_appBarRegistered) return;
    const auto shell = AppBarExplorer::Current();
    if (!shell.Ready()) return;
    if (m_appBarRegistered && shell != m_registeredExplorer) HandleTaskbarCreated();
    if (!m_pendingAppBarRemoval && !m_pendingAppBarReregister) return;
    if (m_appBarRetryCount >= 3) return;
    ++m_appBarRetryCount;
    EnsureWorkAreaReserved();
}

void MenuBarWindow::EnsureWorkAreaReserved() {
    if (m_inAppBarUpdate || !m_hwnd) return;
    if (m_pendingAppBarRemoval) {
        UnregisterTopAppBar();
        if (m_pendingAppBarRemoval) return;
    }
    if (!IsOccupyingWorkArea()) return;
    if (m_pendingAppBarReregister) m_lastAppBarRect = {};
    RegisterTopAppBar();
}

void MenuBarWindow::SetTemporaryInputPassThrough(bool passThrough, HWND belowOverlayHwnd) {
    if (!m_hwnd || !IsWindow(m_hwnd)) {
        m_tempPassThrough = passThrough;
        return;
    }
    if (passThrough) {
        if (!m_tempPassThrough) {
            m_tempPassThrough = true;
            m_dropStaleUntilPress = true;
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            CancelTrayMenuRequest();
            m_bgDragDetached = false;
            m_hoverIndex = m_pressedBgItemIdx = m_pressedHitIndex = -1;
            m_pressedBgPinKey.clear();
            if (GetCapture() == m_hwnd) ReleaseCapture();
            if (!m_hwnd || !IsWindow(m_hwnd) || !m_tempPassThrough) return;
        }
        const LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) == 0) {
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT);
        }
        if (belowOverlayHwnd && IsWindow(belowOverlayHwnd)) {
            SetWindowPos(m_hwnd, belowOverlayHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            if (HWND hIsland = island_ipc::FindManagedIslandWindow();
                hIsland && IsWindowVisible(hIsland) && m_monitor &&
                MonitorFromWindow(hIsland, MONITOR_DEFAULTTONULL) == m_monitor) {
                SetWindowPos(hIsland, belowOverlayHwnd, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
            }
        }
    } else if (m_tempPassThrough) {
        m_tempPassThrough = false;
        const LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0) {
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex & ~WS_EX_TRANSPARENT);
        }
        if (m_enabled && !m_fullscreenHidden && !EffectiveAutoHide()) {
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            if (HWND hIsland = island_ipc::FindManagedIslandWindow();
                hIsland && IsWindowVisible(hIsland) && m_monitor &&
                MonitorFromWindow(hIsland, MONITOR_DEFAULTTONULL) == m_monitor) {
                SetWindowPos(hIsland, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
        }
    }
}

void MenuBarWindow::SetMaximizedAutoHide(bool active) {
    if (m_maximizedAutoHide == active) return;
    const bool prevEffective = EffectiveAutoHide();
    m_maximizedAutoHide = active;
    const bool nextEffective = EffectiveAutoHide();
    if (prevEffective == nextEffective || !m_enabled || !m_hwnd || m_fullscreenHidden) return;

    // UX-03：切换最大化窗口自动隐藏时仅滑出/滑入菜单栏窗口，绝不注销/重建 AppBar 抖动工作区导致桌面图标重排！
    if (nextEffective) {
        m_autoHideRevealed = false;
        m_autoHideLeaveMs = 0;
        m_topEdgeHoverSinceMs = 0;
        // Item 17：若进入最大化自动隐藏瞬间鼠标正在顶部区域（如刚点完窗口右上角最大化按钮），锁死唤出直到移出顶部，且立刻隐藏防遮挡三按钮！
        POINT curPt{};
        if (GetCursorPos(&curPt) && m_position == L"top" &&
            curPt.x >= m_monLeftPx && curPt.x < m_monRightPx &&
            curPt.y <= m_monTopPx + m_heightPx + 14) {
            m_waitCursorLeaveTopBeforeReveal = true;
            m_autoHideSlide = 1.0f;
            ShowWindow(m_hwnd, SW_HIDE);
            SetTimer(m_hwnd, kTimerAutoHide, 65, nullptr);
        } else {
            m_waitCursorLeaveTopBeforeReveal = false;
            SetTimer(m_hwnd, kTimerAutoHide, 16, nullptr);
        }
    } else {
        KillTimer(m_hwnd, kTimerAutoHide);
        m_autoHideRevealed = true;
        m_waitCursorLeaveTopBeforeReveal = false;
        m_topEdgeHoverSinceMs = 0;
        m_autoHideSlide = 0.0f;
        m_autoHideLeaveMs = 0;
        SetWindowPos(m_hwnd, HWND_TOPMOST, m_barLeftPx, m_barTopPx, m_widthPx, m_heightPx,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_glass.ReapplyWindowBlurAccent();
        RefreshAdaptiveColor(true);
    }
}

void MenuBarWindow::SyncTrayPreferences(bool trayCollapsed, const std::vector<std::wstring>& pinnedTrayApps) {
    m_trayCollapsed = trayCollapsed;
    m_pinnedTrayApps = pinnedTrayApps;
    if (m_enabled) {
        RebuildLayout();
        Redraw();
    }
}

bool MenuBarWindow::IsTrayAppPinned(const std::wstring& pinKey) const {
    if (pinKey.empty()) return false;
    return std::find(m_pinnedTrayApps.begin(), m_pinnedTrayApps.end(), pinKey) != m_pinnedTrayApps.end();
}

namespace {

std::vector<std::wstring> ResolveMatchingTrayPinKeys(const std::vector<BackgroundTrayApp>& bgApps,
                                                     const std::wstring& appName,
                                                     const std::wstring& appId,
                                                     const std::wstring& exeLower,
                                                     DWORD pid) {
    std::vector<std::wstring> out;
    auto addUnique = [&](const std::wstring& key) {
        if (key.empty()) return;
        if (std::find(out.begin(), out.end(), key) == out.end()) out.push_back(key);
    };

    const std::wstring nameLow = AppResolver::NormalizeLower(appName);
    const std::wstring idLow = AppResolver::NormalizeLower(appId);
    const std::wstring exeLow = AppResolver::NormalizeLower(exeLower);
    const std::wstring exeStemLow =
        exeLow.empty() ? L"" : AppResolver::NormalizeLower(std::filesystem::path(exeLow).stem().wstring());

    const bool isWeChatReq =
        (nameLow.find(L"微信") != std::wstring::npos || idLow.find(L"wechat") != std::wstring::npos ||
         idLow.find(L"weixin") != std::wstring::npos || exeStemLow == L"weixin" || exeStemLow == L"wechat");
    if (isWeChatReq) {
        if (pid != 0) {
            addUnique(L"weixin#" + std::to_wstring(pid));
        }
        addUnique(L"weixin");
    } else if (nameLow.find(L"抖音") != std::wstring::npos || idLow.find(L"douyin") != std::wstring::npos ||
               exeStemLow == L"douyin" || exeStemLow == L"douyin_tray") {
        addUnique(L"douyin");
    } else if (!exeStemLow.empty()) {
        addUnique(exeStemLow);
    }

    auto scanList = [&](const std::vector<BackgroundTrayApp>& list) {
        bool matchedExactPid = false;
        if (pid != 0) {
            for (const auto& bg : list) {
                if (!bg.pinKey.empty() &&
                    (bg.pid == pid || std::find(bg.pids.begin(), bg.pids.end(), pid) != bg.pids.end())) {
                    addUnique(bg.pinKey);
                    matchedExactPid = true;
                }
            }
        }
        if (matchedExactPid && isWeChatReq) return;
        for (const auto& bg : list) {
            if (bg.pinKey.empty()) continue;
            if (pid != 0 && (bg.pid == pid || std::find(bg.pids.begin(), bg.pids.end(), pid) != bg.pids.end())) {
                addUnique(bg.pinKey);
                continue;
            }
            const std::wstring bgExeLow = AppResolver::NormalizeLower(bg.exePath);
            const std::wstring bgNameLow = AppResolver::NormalizeLower(bg.name);
            // Item 10D 修复：禁止 2 字符短名（如 "qq"）做模糊子串匹配误伤 "qq音乐"/"qq浏览器"/"qq拼音"！
            const bool safeNameMatch =
                !nameLow.empty() && !bgNameLow.empty() &&
                (bgNameLow == nameLow ||
                 (bgNameLow.size() >= 3 && nameLow.size() >= 3 &&
                  (nameLow.find(bgNameLow) != std::wstring::npos ||
                   bgNameLow.find(nameLow) != std::wstring::npos)));
            if ((!exeLow.empty() && !bgExeLow.empty() && bgExeLow == exeLow) ||
                (!exeStemLow.empty() && bg.pinKey == exeStemLow) ||
                (!idLow.empty() && bg.pinKey == idLow) || safeNameMatch) {
                addUnique(bg.pinKey);
                continue;
            }
            const auto ident = AppResolver::ResolveConfigTarget(bg.exePath, bg.name);
            if ((!exeLow.empty() && AppResolver::Matches(ident, exeLow, L"", appName)) ||
                ((!appName.empty() || !appId.empty()) &&
                 AppResolver::MatchesNotificationApp(ident, appName, appId))) {
                addUnique(bg.pinKey);
            }
        }
    };

    scanList(bgApps);
    if (out.empty()) {
        scanList(TrayBridge::GetCachedBackgroundApps());
    }
    return out;
}

}  // namespace

void MenuBarWindow::TriggerTrayAppAttention(const std::wstring& appName, const std::wstring& appId,
                                            const std::wstring& exeLower, DWORD pid) {
    if (m_bgApps.empty()) {
        m_bgApps = TrayBridge::GetCachedBackgroundApps();
        m_trayMenuRequest.ObserveRows(m_bgApps);
    }
    const auto keys = ResolveMatchingTrayPinKeys(m_bgApps, appName, appId, exeLower, pid);
    if (keys.empty()) return;

    const uint64_t nowMs = GetTickCount64();
    bool added = false;
    for (const auto& k : keys) {
        if (m_flashingPinKeys.insert(k).second) {
            added = true;
        }
        // 连续收到新消息时必须刷新起始时间戳，避免长对话期间闪烁超时自动熄灭
        m_flashingSinceMs[k] = nowMs;
    }
    m_blinkPhaseOn = true;
    if (m_hwnd && m_enabled) {
        SetTimer(m_hwnd, kTimerTrayBlink, 300, nullptr);
        if (added) RebuildLayout();
        Redraw();
    }
}

void MenuBarWindow::ClearTrayAppAttention(const std::wstring& appName, const std::wstring& appId,
                                          const std::wstring& exeLower, DWORD pid) {
    if (m_flashingPinKeys.empty()) return;
    const auto keys = ResolveMatchingTrayPinKeys(m_bgApps, appName, appId, exeLower, pid);
    bool removed = false;
    for (const auto& k : keys) {
        m_flashingSinceMs.erase(k);
        if (m_flashingPinKeys.erase(k) > 0) removed = true;
    }
    if (removed && m_hwnd) {
        if (m_flashingPinKeys.empty()) {
            KillTimer(m_hwnd, kTimerTrayBlink);
            m_blinkPhaseOn = true;
        }
        if (m_enabled) {
            RebuildLayout();
            Redraw();
        }
    }
}

void MenuBarWindow::ClearTrayAppAttentionByPinKey(const std::wstring& pinKey) {
    m_flashingSinceMs.erase(pinKey);
    if (pinKey.empty() || m_flashingPinKeys.erase(pinKey) == 0) return;
    if (m_hwnd) {
        if (m_flashingPinKeys.empty()) {
            KillTimer(m_hwnd, kTimerTrayBlink);
            m_blinkPhaseOn = true;
        }
        if (m_enabled) {
            RebuildLayout();
            Redraw();
        }
    }
}

std::vector<std::pair<std::wstring, uint64_t>> MenuBarWindow::FlashingPinStates() const {
    std::vector<std::pair<std::wstring, uint64_t>> out;
    out.reserve(m_flashingPinKeys.size());
    const uint64_t fallbackNow = GetTickCount64();
    for (const auto& k : m_flashingPinKeys) {
        auto it = m_flashingSinceMs.find(k);
        out.emplace_back(k, it != m_flashingSinceMs.end() ? it->second : fallbackNow);
    }
    return out;
}

void MenuBarWindow::ApplyTheme(const Theme& theme) {
    m_theme = theme;
    if (!m_enabled || !m_hwnd) return;
    m_glass.ApplyTheme(theme, m_barOpacity);
    RefreshAdaptiveColor(true);
}

void MenuBarWindow::SetActiveAppName(const std::wstring& appName) {
    const std::wstring next = appName.empty() ? L"访达" : appName;
    const bool nameChanged = (next != m_activeAppName);
    m_activeAppName = next;
    if (m_enabled) {
        if (nameChanged) RebuildLayout();
        RefreshAdaptiveColor(nameChanged);
    }
}

void MenuBarWindow::RefreshNetworkAsync(bool force) {
    if (!m_hwnd) return;
    const auto now = GetTickCount64();
    if (!force && m_lastNetworkRequestMs && now - m_lastNetworkRequestMs < 2000) return;
    m_lastNetworkRequestMs = now;
    // Keep the window thread out of profile/WLAN/route calls, including cold start and wake.
    m_asyncNetwork.Request(force, [](bool fresh) {
        struct Apartment {
            HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
            ~Apartment() { if (SUCCEEDED(hr)) RoUninitialize(); }
        } apartment;
        return SystemAudio::QueryNetworkStatus(fresh);
    }, [target = m_hwnd] { PostMessageW(target, kNetworkReadyMsg, 0, 0); });
}

void MenuBarWindow::RefreshStatus(bool forceNetRefresh) {
    if (!m_enabled || m_fullscreenHidden) return;
    RefreshAdaptiveColor(false);
    const std::wstring newClock = FormatMacClock(m_clockOptions, IsVertical());
    RefreshNetworkAsync(forceNetRefresh);
    float newVol = m_volumeLevel;
    bool newMuted = m_volumeMuted;
    SystemAudio::GetVolume(newVol, newMuted);
    const BatteryInfo newBat = SystemAudio::QueryBattery();
    const size_t newUnread =
        m_callbacks.getUnreadNotificationCount ? m_callbacks.getUnreadNotificationCount() : 0;

    if (m_bgApps.empty()) {
        auto cached = TrayBridge::GetCachedBackgroundApps();
        if (!cached.empty()) {
            m_bgApps = std::move(cached);
            m_trayMenuRequest.ObserveRows(m_bgApps);
        }
    }
    // 每 3s 同步一次后台托盘图标；若刚发生过托盘点击/右键菜单交互则强制跳过 UIA 缓存，确保退出后迅速消失
    ++m_bgRefreshCounter;
    RefreshTrayAsync(TrayBridge::IsWithinUserTrayClickSuppressionWindow(6000));

    const bool changed = (newClock != m_clockText) ||
                         (std::fabs(newVol - m_volumeLevel) > 0.02f) || (newMuted != m_volumeMuted) ||
                         (newBat.hasBattery != m_battery.hasBattery) ||
                         (newBat.percent != m_battery.percent) || (newBat.charging != m_battery.charging) ||
                         (newBat.powerSaver != m_battery.powerSaver) ||
                         (newUnread != m_unreadNotifs);

    m_clockText = newClock;
    m_volumeLevel = newVol;
    m_volumeMuted = newMuted;
    m_battery = newBat;
    m_unreadNotifs = newUnread;

    if (m_enabled && (changed || m_items.empty())) {
        RebuildLayout();
        Redraw();
    }
}

void MenuBarWindow::SyncVolumeState(float level, bool muted) {
    auto waveTier = [](float v, bool m) -> int {
        if (m || v <= 0.005f) return 0;
        if (v < 0.34f) return 1;
        if (v < 0.67f) return 2;
        return 3;
    };
    const float clamped = mathx::Clamp(level, 0.0f, 1.0f);
    const int prevTier = waveTier(m_volumeLevel, m_volumeMuted);
    const int nextTier = waveTier(clamped, muted);
    const bool deltaSignificant = (std::fabs(clamped - m_volumeLevel) >= 0.06f) || (muted != m_volumeMuted);
    m_volumeLevel = clamped;
    m_volumeMuted = muted;
    if (m_enabled && !m_fullscreenHidden && (prevTier != nextTier || deltaSignificant)) {
        Redraw();
    }
}

void MenuBarWindow::RegisterTopAppBar() {
    m_pendingAppBarReregister = true;
    if (m_inAppBarUpdate) {
        ++m_appBarRevision;
        return;
    }
    if (!m_hwnd || !m_monitor || !IsOccupyingWorkArea()) return;
    if (m_pendingAppBarRemoval) {
        UnregisterTopAppBar();
        m_pendingAppBarReregister = true;
        if (m_pendingAppBarRemoval || !m_hwnd || !IsOccupyingWorkArea()) return;
    }
    const auto revision = ++m_appBarRevision;
    const auto shell = AppBarExplorer::Current();
    if (!shell.Ready()) return;
    if (m_registeredExplorer != shell || m_registeredOwner != m_hwnd) {
        m_appBarRegistered = false;
        m_registeredOwner = nullptr;
        m_lastAppBarRect = {};
    }
    const auto epoch = m_appBarEpoch;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(m_monitor,&mi)) return;

    m_inAppBarUpdate = true;
    const auto ready = [&] {
        return revision == m_appBarRevision && epoch == m_appBarEpoch &&
               m_hwnd && IsOccupyingWorkArea() && shell.Ready();
    };
    const auto update = [&]() -> bool {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = m_hwnd;
        abd.uCallbackMessage = kTopAppBarCallbackMsg;
        if (!ready()) return false;
        if (!m_appBarRegistered) {
            const bool added = SHAppBarMessage(ABM_NEW,&abd) != 0;
            if (added) {
                m_registeredExplorer = shell;
                m_registeredOwner = abd.hWnd;
                m_appBarRegistered = epoch == m_appBarEpoch;
            } else if (m_registeredOwner == abd.hWnd && shell == m_registeredExplorer && ready()) {
                // A delayed TaskbarCreated may arrive after a successful rebind.
                // Only withdraw our own previously confirmed registration once.
                m_registeredOwner = nullptr;
                if (!SHAppBarMessage(ABM_REMOVE,&abd))
                    LOG(L"MenuBarWindow: duplicate AppBar cleanup refused");
            }
            if (!added || !ready()) return false;
        }
        const UINT edge=Edge();
        const auto extent=[&] {
            if (edge==ABE_LEFT) abd.rc.right=abd.rc.left+m_widthPx;
            else if (edge==ABE_RIGHT) abd.rc.left=abd.rc.right-m_widthPx;
            else abd.rc.bottom=abd.rc.top+m_heightPx;
        };
        abd.uEdge=edge;
        abd.rc=mi.rcMonitor;
        extent();
        const RECT requested=abd.rc;
        const auto lost=[&](const RECT& work,const RECT& bar) {
            if (edge==ABE_LEFT) return work.left<bar.right;
            if (edge==ABE_RIGHT) return work.right>bar.left;
            return work.top<bar.bottom;
        };
        if (EqualRect(&requested,&m_lastAppBarRect) && !lost(mi.rcWork,requested)) return true;
        if (!SHAppBarMessage(ABM_QUERYPOS,&abd) || !ready()) return false;
        extent();
        if (!SHAppBarMessage(ABM_SETPOS,&abd) || !ready()) return false;
        m_lastAppBarRect = requested;
        MONITORINFO after{sizeof(after)};
        if (GetMonitorInfoW(m_monitor,&after) && (after.dwFlags&MONITORINFOF_PRIMARY) &&
            desktop_recovery::SameRect(after.rcMonitor,mi.rcMonitor) && lost(after.rcWork,abd.rc)) {
            RECT fixed=after.rcWork;
            LONG& limit=edge==ABE_LEFT ? fixed.left : edge==ABE_RIGHT ? fixed.right : fixed.top;
            const LONG previous=limit;
            limit=edge==ABE_LEFT ? abd.rc.right : edge==ABE_RIGHT ? abd.rc.left : abd.rc.bottom;
            if (desktop_recovery::SetPrimaryArea(fixed)) {
                if (!m_manualWorkAreaApplied || m_manualWorkAreaEdge!=edge || m_manualAfter!=previous ||
                    !desktop_recovery::SameRect(after.rcMonitor,m_manualMonitor)) m_manualBefore=previous;
                m_manualWorkAreaApplied=true;
                m_manualWorkAreaEdge=edge;
                m_manualMonitor=after.rcMonitor;
                m_manualAfter=limit;
                if (!ready()) return false;
                SendNotifyMessageW(HWND_BROADCAST,WM_SETTINGCHANGE,SPI_SETWORKAREA,0);
            } else {
                return false;
            }
        }
        if (!ready()) return false;
        TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
        return ready();
    };
    const bool committed = update();
    m_inAppBarUpdate = false;
    if (m_pendingAppBarRemoval) {
        const bool reapply = m_pendingAppBarReregister;
        UnregisterTopAppBar();
        if (reapply && ShouldOccupyWorkAreaWhenNotFullscreen()) m_pendingAppBarReregister = true;
    } else {
        m_pendingAppBarReregister = !committed && ShouldOccupyWorkAreaWhenNotFullscreen();
        if (committed) m_appBarRetryCount = 0;
        else m_lastAppBarRect = {};
    }
}

void MenuBarWindow::UnregisterTopAppBar() {
    ++m_appBarRevision;
    m_pendingAppBarReregister = false;
    if (m_inAppBarUpdate) {
        m_pendingAppBarRemoval = true;
        return;
    }
    m_pendingAppBarRemoval = false;
    if (!m_appBarRegistered && !m_manualWorkAreaApplied) return;
    m_inAppBarUpdate = true;
    if (m_appBarRegistered && m_registeredOwner) {
        const auto shell = AppBarExplorer::Current();
        if (m_registeredOwner != m_hwnd || (shell.hwnd && shell != m_registeredExplorer)) {
            m_registeredOwner = nullptr;
        } else if (shell.Ready()) {
            APPBARDATA abd{};
            abd.cbSize = sizeof(abd);
            abd.hWnd = m_registeredOwner;
            if (SHAppBarMessage(ABM_REMOVE,&abd)) m_registeredOwner = nullptr;
        }
    }
    m_appBarRegistered = m_appBarRegistered && m_registeredOwner != nullptr;
    m_lastAppBarRect = {};
    if (m_manualWorkAreaApplied) {
        MONITORINFO mi{};
        if (desktop_recovery::PrimaryInfo(mi)) {
            const auto owned=desktop_recovery::Snapshot().area;
            const auto edge=m_manualWorkAreaEdge;
            RECT restored=mi.rcWork;
            LONG& limit=edge==ABE_LEFT ? restored.left : edge==ABE_RIGHT ? restored.right : restored.top;
            if (owned.pending) {
                // Let a nested SPI update finish before checking its result.
            } else if (limit!=m_manualAfter || !desktop_recovery::SameRect(mi.rcMonitor,m_manualMonitor) ||
                !desktop_recovery::OwnsArea(owned,mi)) {
                // The shell, monitor layout or another appbar has taken over.
                m_manualWorkAreaApplied=false;
            } else {
                limit=m_manualBefore;
                if (desktop_recovery::SetPrimaryArea(restored)) {
                    m_manualWorkAreaApplied=false;
                    SendNotifyMessageW(HWND_BROADCAST,WM_SETTINGCHANGE,SPI_SETWORKAREA,0);
                }
            }
        }
    }
    m_pendingAppBarRemoval = m_appBarRegistered || m_manualWorkAreaApplied;
    m_inAppBarUpdate = false;
    if (!m_pendingAppBarRemoval) {
        m_appBarRetryCount = 0;
        if (m_monitor) TaskbarController::RefitMaximizedWindowsToWorkArea(m_monitor);
    }
}

void MenuBarWindow::RebuildLayout() {
    m_items.clear();
    const float sc = m_sizeScale;

    std::vector<int> pinnedIdx;
    std::vector<int> unpinnedIdx;
    for (size_t i = 0; i < m_bgApps.size(); ++i) {
        const bool isFlashing =
            !m_bgApps[i].pinKey.empty() && (m_flashingPinKeys.count(m_bgApps[i].pinKey) > 0);
        if (IsTrayAppPinned(m_bgApps[i].pinKey) || isFlashing) pinnedIdx.push_back(static_cast<int>(i));
        else unpinnedIdx.push_back(static_cast<int>(i));
    }

    if (IsVertical()) {
        // 竖向侧边栏布局（屏幕左侧 / 右侧自由停靠）：
        // 顶部放置账户头像、当前应用菜单、窗口菜单、前往菜单；底部向上依次排列时钟、控制中心、搜索、输入法、电池、音量、亮度、蓝牙、Wi-Fi 与后台托盘应用！
        const float itemW = std::max(24.0f, m_widthDip - 4.0f);
        const float itemX = (m_widthDip - itemW) * 0.5f;
        const float slotH = 28.0f * sc;
        const float gapY = 3.0f * sc;

        float y = 8.0f * sc;
        const std::wstring userLabel =
            m_userProfile.displayName.empty() ? L"Admin" : m_userProfile.displayName;
        m_items.push_back({BarItemId::Logo, -1, itemX, y, itemW, 30.0f * sc, userLabel});
        y += 30.0f * sc + gapY;

        m_items.push_back({BarItemId::ActiveApp, -1, itemX, y, itemW, slotH, L"访达"});
        y += slotH + gapY;

        m_items.push_back({BarItemId::WindowMenu, -1, itemX, y, itemW, slotH, L"窗口"});
        y += slotH + gapY;

        m_items.push_back({BarItemId::GoMenu, -1, itemX, y, itemW, slotH, L"前往"});
        y += slotH + 10.0f * sc;

        float by = m_heightDip - 8.0f * sc;
        auto pushBottom = [&](BarItemId id, int bgIdx, float hDip, const std::wstring& txt) -> bool {
            if (by - hDip < y + 8.0f * sc) return false;
            by -= hDip;
            m_items.push_back({id, bgIdx, itemX, by, itemW, hDip, txt});
            by -= gapY;
            return true;
        };

        if (!IsSystemItemHidden(L"clock")) {
            pushBottom(BarItemId::Clock, -1, 26.0f * sc, m_clockText);
        }
        if (!IsSystemItemHidden(L"control_center")) {
            pushBottom(BarItemId::ControlCenter, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"search")) {
            pushBottom(BarItemId::Search, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"ime")) {
            pushBottom(BarItemId::InputMethod, -1, slotH, m_imeGlyph);
        }
        if (m_battery.hasBattery && !IsSystemItemHidden(L"battery")) {
            pushBottom(BarItemId::Battery, -1, slotH, std::to_wstring(m_battery.percent));
        }
        if (!IsSystemItemHidden(L"volume")) {
            pushBottom(BarItemId::Volume, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"display")) {
            pushBottom(BarItemId::Display, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"bluetooth")) {
            pushBottom(BarItemId::Bluetooth, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"wifi")) {
            pushBottom(BarItemId::Wifi, -1, slotH, L"");
        }
        if (!IsSystemItemHidden(L"net_speed")) {
            pushBottom(BarItemId::NetSpeed, -1, 24.0f * sc, L"实时网速");
        }
        if (!m_externalDrives.empty() && !IsSystemItemHidden(L"external_drive")) {
            pushBottom(BarItemId::ExternalDrive, -1, slotH, L"外接存储设备");
        }
        if (!IsSystemItemHidden(L"tray_quick")) {
            pushBottom(BarItemId::TrayQuick, -1, slotH, L"更多后台应用");
        }

        const float bgSlotH = 25.0f * sc;
        for (int idx : pinnedIdx) {
            if (!pushBottom(BarItemId::BgApp, idx, bgSlotH, m_bgApps[idx].name)) break;
        }
        m_hiddenBgCount = 0;
        if (!unpinnedIdx.empty()) {
            pushBottom(BarItemId::BgCollapse, -1, 22.0f * sc,
                       m_trayCollapsed ? L"展开后台图标" : L"收缩后台图标");
            if (m_trayCollapsed) {
                m_hiddenBgCount = unpinnedIdx.size();
            } else {
                for (int idx : unpinnedIdx) {
                    if (!pushBottom(BarItemId::BgApp, idx, bgSlotH, m_bgApps[idx].name)) {
                        ++m_hiddenBgCount;
                    }
                }
            }
        }
        return;
    }

    auto measureTextDip = [&](const std::wstring& txt, IDWriteTextFormat* fmt) -> float {
        if (!m_gfx || !fmt || txt.empty()) return 40.0f * sc;
        winrt::com_ptr<IDWriteTextLayout> layout;
        if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                txt.c_str(), static_cast<UINT32>(txt.size()), fmt, 440.0f * m_dpiScale * sc,
                m_heightDip * m_dpiScale, layout.put())) &&
            layout) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            return tm.width / m_dpiScale;
        }
        return static_cast<float>(txt.size()) * 11.0f * sc;
    };

    const float barH = m_heightDip;
    const float centerLimitLeft =
        (m_centerExclusionHalfDip > 1.0f) ? (m_widthDip * 0.5f - m_centerExclusionHalfDip - 8.0f)
                                          : (m_widthDip * 0.52f);
    float x = std::round(8.0f * sc);
    const std::wstring userLabel =
        m_userProfile.displayName.empty() ? L"Admin" : m_userProfile.displayName;
    const float userW = std::ceil(mathx::Clamp(measureTextDip(userLabel, m_boldFmt.get()) + 34.0f * sc,
                                               74.0f * sc, 168.0f * sc));
    m_items.push_back({BarItemId::Logo, -1, x, 0.0f, userW, barH, userLabel});
    x += userW + std::round(2.0f * sc);

    // 动态实测「窗口」「前往」宽度并整数像素对齐，绝不硬编码过窄矩形导致「前往」右侧被裁切！
    IDWriteTextFormat* menuFmt = m_menuItemFmt ? m_menuItemFmt.get() : m_regFmt.get();
    const float winMenuW = std::ceil(std::max(50.0f * sc, measureTextDip(L"窗口", menuFmt) + 20.0f * sc));
    const float goMenuW = std::ceil(std::max(50.0f * sc, measureTextDip(L"前往", menuFmt) + 20.0f * sc));
    const float reserveMenusW = winMenuW + goMenuW + std::round(8.0f * sc);

    const float maxAppW = std::max(54.0f * sc, std::min(176.0f * sc, centerLimitLeft - x - reserveMenusW));
    const float appW = std::ceil(mathx::Clamp(measureTextDip(m_activeAppName, m_boldFmt.get()) + 20.0f * sc,
                                              54.0f * sc, maxAppW));
    m_items.push_back({BarItemId::ActiveApp, -1, x, 0.0f, appW, barH, m_activeAppName});
    x += appW + std::round(2.0f * sc);

    if (x + winMenuW <= centerLimitLeft) {
        m_items.push_back({BarItemId::WindowMenu, -1, x, 0.0f, winMenuW, barH, L"窗口"});
        x += winMenuW + std::round(2.0f * sc);
    }
    if (x + goMenuW <= centerLimitLeft) {
        m_items.push_back({BarItemId::GoMenu, -1, x, 0.0f, goMenuW, barH, L"前往"});
        x += goMenuW + std::round(2.0f * sc);
    }

    float rx = m_widthDip - std::round(8.0f * sc);
    const float minRightX =
        (m_centerExclusionHalfDip > 1.0f)
            ? std::max(x + std::round(6.0f * sc), m_widthDip * 0.5f + m_centerExclusionHalfDip + 8.0f)
            : (x + std::round(6.0f * sc));
    auto pushRight = [&](BarItemId id, int bgIdx, float wDip, const std::wstring& txt, float padAfter = 2.0f) {
        if (rx - wDip < minRightX) return;
        rx -= wDip;
        m_items.push_back({id, bgIdx, rx, 0.0f, wDip, barH, txt});
        rx -= padAfter * sc;
    };

    if (!IsSystemItemHidden(L"clock")) {
        const float clockW = mathx::Clamp(measureTextDip(m_clockText, m_regFmt.get()) + 22.0f * sc,
                                          52.0f * sc, 340.0f * sc);
        pushRight(BarItemId::Clock, -1, clockW, m_clockText);
    }
    if (!IsSystemItemHidden(L"control_center")) {
        pushRight(BarItemId::ControlCenter, -1, 28.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"search")) {
        pushRight(BarItemId::Search, -1, 26.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"ime")) {
        pushRight(BarItemId::InputMethod, -1, 26.0f * sc, m_imeGlyph);
    }
    if (m_battery.hasBattery && !IsSystemItemHidden(L"battery")) {
        pushRight(BarItemId::Battery, -1, 38.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"volume")) {
        pushRight(BarItemId::Volume, -1, 26.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"display")) {
        pushRight(BarItemId::Display, -1, 25.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"bluetooth")) {
        pushRight(BarItemId::Bluetooth, -1, 25.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"wifi")) {
        pushRight(BarItemId::Wifi, -1, 26.0f * sc, L"");
    }
    if (!IsSystemItemHidden(L"net_speed")) {
        pushRight(BarItemId::NetSpeed, -1, 66.0f * sc, L"实时网速", 3.0f);
    }
    if (!m_externalDrives.empty() && !IsSystemItemHidden(L"external_drive")) {
        pushRight(BarItemId::ExternalDrive, -1, 26.0f * sc, L"外接存储设备", 2.0f);
    }
    if (!IsSystemItemHidden(L"tray_quick")) {
        pushRight(BarItemId::TrayQuick, -1, 28.0f * sc, L"更多后台应用", 3.0f);
    }

    const float leftStopX =
        (m_centerExclusionHalfDip > 1.0f)
            ? std::max(x + 12.0f * sc, m_widthDip * 0.5f + m_centerExclusionHalfDip + 6.0f)
            : (x + 14.0f * sc);
    const float bgItemW = 22.5f * sc;
    const float bgPadDip = 1.5f;
    // 当中间存在灵动岛避让区时，左侧「前往」与灵动岛左缘之间的宽敞空闲区 [leftZoneMinX, leftZoneMaxX] 可无缝承接右侧放不下的后台应用图标！
    const float leftZoneMinX = x + 12.0f * sc;
    float leftZoneRx = (m_centerExclusionHalfDip > 1.0f) ? (centerLimitLeft - 4.0f * sc) : leftZoneMinX;
    auto pushLeftOverflow = [&](int bgIdx) -> bool {
        if (leftZoneRx - bgItemW < leftZoneMinX) return false;
        leftZoneRx -= bgItemW;
        m_items.push_back({BarItemId::BgApp, bgIdx, leftZoneRx, 0.0f, bgItemW, barH, m_bgApps[bgIdx].name});
        leftZoneRx -= bgPadDip * sc;
        return true;
    };

    m_hiddenBgCount = 0;
    for (int idx : pinnedIdx) {
        if (rx - bgItemW - 1.0f >= leftStopX + 26.0f * sc) {
            pushRight(BarItemId::BgApp, idx, bgItemW, m_bgApps[idx].name, bgPadDip);
        } else if (!pushLeftOverflow(idx)) {
            ++m_hiddenBgCount;
        }
    }

    if (!unpinnedIdx.empty()) {
        // 先预估展开态在右侧+左侧双可用区能否全部放下；若仍有超出图标，为折叠/更多按钮预留 "+N" 徽章宽度
        float probeRx = rx - (22.0f * sc + 4.5f * sc);
        float probeLeftRx = leftZoneRx;
        size_t overflowCount = m_hiddenBgCount;
        if (!m_trayCollapsed) {
            for (size_t k = 0; k < unpinnedIdx.size(); ++k) {
                if (probeRx - bgItemW >= leftStopX) {
                    probeRx -= (bgItemW + bgPadDip * sc);
                } else if (probeLeftRx - bgItemW >= leftZoneMinX) {
                    probeLeftRx -= (bgItemW + bgPadDip * sc);
                } else {
                    ++overflowCount;
                }
            }
        }
        const bool showBadge = m_trayCollapsed || (overflowCount > 0);
        const float chevW = (showBadge ? 34.0f : 20.0f) * sc;
        if (rx - chevW - 2.0f * sc >= leftStopX) {
            rx -= (chevW + 1.5f * sc);
            m_items.push_back({BarItemId::BgCollapse, -1, rx, 0.0f, chevW, barH,
                               m_trayCollapsed ? L"展开后台图标" : (overflowCount > 0 ? L"查看全部后台应用（右键可收起）" : L"收缩后台图标")});
            rx -= 2.5f * sc;
        }

        if (m_trayCollapsed) {
            m_hiddenBgCount += unpinnedIdx.size();
        } else {
            for (int idx : unpinnedIdx) {
                if (rx - bgItemW >= leftStopX) {
                    pushRight(BarItemId::BgApp, idx, bgItemW, m_bgApps[idx].name, bgPadDip);
                } else if (!pushLeftOverflow(idx)) {
                    ++m_hiddenBgCount;
                }
            }
        }
    }
}

void MenuBarWindow::Redraw() {
    const float d = m_dpiScale;
    const float s = m_dpiScale * m_sizeScale;
    const float wPx = static_cast<float>(m_widthPx);
    const float hPx = static_cast<float>(m_heightPx);
    const float line = std::max(1.0f, std::round(1.0f * d));
    const bool vertical = IsVertical();

    m_glass.DrawForeground([&](ID2D1DeviceContext* ctx) {
        ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        // Item 12：支持顶部 Finder 栏字体颜色模式（auto / dark / light / custom #RRGGBB）
        bool darkFg = m_effectiveDark;
        D2D1_COLOR_F fgTextCol = darkFg ? D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.98f)
                                        : D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.98f);
        if (m_textColorMode == L"dark") {
            darkFg = false;
            fgTextCol = D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.98f);
        } else if (m_textColorMode == L"light") {
            darkFg = true;
            fgTextCol = D2D1::ColorF(0.98f, 0.99f, 1.0f, 0.99f);
        } else if (m_textColorMode == L"custom") {
            D2D1_COLOR_F parsedCol{};
            float parsedLum = 1.0f;
            if (TryParseHexRgbColor(m_customTextColorHex, parsedCol, parsedLum)) {
                fgTextCol = parsedCol;
                darkFg = (parsedLum >= 0.48f);
            }
        }

        winrt::com_ptr<ID2D1SolidColorBrush> textB, textShadowB, dimB, hoverB, sepB, accentB, greenB, redB,
            amberB, ringB, batNumDarkB, batNumLightB;
        ctx->CreateSolidColorBrush(fgTextCol, textB.put());
        // Item 12：浅色壁纸深色字体下取消旧 +1px 乳白叠影，消除浅色壁纸文字发灰重影
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(0.0f, 0.0f, 0.0f, m_hideScrimAndSep ? 0.56f : 0.36f)
                   : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f),
            textShadowB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.58f) : D2D1::ColorF(0.05f, 0.07f, 0.12f, 0.54f), dimB.put());
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(0.06f, 0.09f, 0.16f, 0.11f), hoverB.put());

        const float sepAlpha =
            (m_barStyle == L"transparent" && m_borderOpacity <= 0.005f)
                ? 0.0f
                : mathx::Clamp(m_borderOpacity * 0.85f, 0.0f, 0.85f);
        ctx->CreateSolidColorBrush(
            darkFg ? D2D1::ColorF(1.0f, 1.0f, 1.0f, sepAlpha)
                   : D2D1::ColorF(0.06f, 0.09f, 0.16f, sepAlpha),
            sepB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.95f), accentB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(48 / 255.0f, 209 / 255.0f, 88 / 255.0f, 0.96f), greenB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 69 / 255.0f, 58 / 255.0f, 0.96f), redB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 204 / 255.0f, 0.0f, 0.98f), amberB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.45f), ringB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.08f, 0.10f, 0.98f), batNumDarkB.put());
        ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), batNumLightB.put());

        // 连续正比微渐晕：从 0% 起严格线性渐入，削减深色下多余黑渐晕避免把玻璃底托压黑
        if (!m_hideScrimAndSep && m_barOpacity > 0.003f) {
            const float topScrimA = mathx::Clamp(m_barOpacity * (darkFg ? 0.10f : 0.18f), 0.0f, darkFg ? 0.08f : 0.14f);
            const float btmScrimA = mathx::Clamp(m_barOpacity * 0.025f, 0.0f, 0.02f);
            const D2D1_GRADIENT_STOP scrimStops[2] = {
                {0.0f, darkFg ? D2D1::ColorF(0.04f, 0.05f, 0.08f, topScrimA)
                              : D2D1::ColorF(1.0f, 1.0f, 1.0f, topScrimA)},
                {1.0f, darkFg ? D2D1::ColorF(0.04f, 0.05f, 0.08f, btmScrimA)
                              : D2D1::ColorF(1.0f, 1.0f, 1.0f, btmScrimA)},
            };
            winrt::com_ptr<ID2D1GradientStopCollection> scCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> scGrad;
            const D2D1_POINT_2F pStart = (m_position == L"right") ? D2D1::Point2F(wPx, 0) : D2D1::Point2F(0, 0);
            const D2D1_POINT_2F pEnd = vertical
                                           ? ((m_position == L"right") ? D2D1::Point2F(0, 0) : D2D1::Point2F(wPx, 0))
                                           : D2D1::Point2F(0, hPx);
            if (SUCCEEDED(ctx->CreateGradientStopCollection(scrimStops, 2, scCol.put())) &&
                SUCCEEDED(ctx->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(pStart, pEnd), scCol.get(), scGrad.put()))) {
                ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, wPx, hPx), scGrad.get());
            }
        }
        // Item 12：独立可控的 Finder 栏边框对比度线（支持在自适应透明/浅色壁纸下清晰界定顶部栏边界）
        if (sepAlpha > 0.005f && sepB) {
            if (m_position == L"left") {
                ctx->DrawLine(D2D1::Point2F(wPx - line * 0.5f, 0.0f),
                              D2D1::Point2F(wPx - line * 0.5f, hPx), sepB.get(), line);
            } else if (m_position == L"right") {
                ctx->DrawLine(D2D1::Point2F(line * 0.5f, 0.0f),
                              D2D1::Point2F(line * 0.5f, hPx), sepB.get(), line);
            } else {
                ctx->DrawLine(D2D1::Point2F(0.0f, hPx - line * 0.5f),
                              D2D1::Point2F(wPx, hPx - line * 0.5f), sepB.get(), line);
            }
        }

        auto drawCrispText = [&](const std::wstring& txt, IDWriteTextFormat* fmt, D2D1_RECT_F rc,
                                 ID2D1Brush* fgBrush = nullptr) {
            if (!fmt || txt.empty()) return;
            const D2D1_RECT_F snapped{std::round(rc.left), std::round(rc.top), std::round(rc.right),
                                      std::round(rc.bottom)};
            if (darkFg) {
                const float shY = std::max(1.0f, std::round(0.9f * d));
                const D2D1_RECT_F shRc{snapped.left, snapped.top + shY, snapped.right, snapped.bottom + shY};
                ctx->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, shRc, textShadowB.get());
            }
            ctx->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, snapped,
                           fgBrush ? fgBrush : textB.get());
        };

        const int activePanelMode =
            m_callbacks.getActiveControlPanelMode ? m_callbacks.getActiveControlPanelMode() : -1;
        const bool notifOpen =
            m_callbacks.isNotificationCenterOpen && m_callbacks.isNotificationCenterOpen();
        const bool trayDrawerOpen =
            m_callbacks.isTrayDrawerOpen && m_callbacks.isTrayDrawerOpen();
        const bool menuOpen =
            (m_contextMenu && m_contextMenu->IsVisibleFor(ContextMenuSource::MenuBar));
        auto isItemSelected = [&](const BarHitItem& item) -> bool {
            if (menuOpen && m_openDropdownItem == item.id && item.id != BarItemId::None &&
                item.id != BarItemId::BgApp) {
                return true;
            }
            switch (item.id) {
                case BarItemId::ControlCenter: return activePanelMode == static_cast<int>(ControlPanelMode::Main);
                case BarItemId::Wifi: return activePanelMode == static_cast<int>(ControlPanelMode::Wifi);
                case BarItemId::Bluetooth: return activePanelMode == static_cast<int>(ControlPanelMode::Bluetooth);
                case BarItemId::Display: return activePanelMode == static_cast<int>(ControlPanelMode::Display);
                case BarItemId::Volume: return activePanelMode == static_cast<int>(ControlPanelMode::Sound);
                case BarItemId::Battery: return activePanelMode == static_cast<int>(ControlPanelMode::Battery);
                case BarItemId::NetSpeed: return activePanelMode == static_cast<int>(ControlPanelMode::NetSpeed);
                case BarItemId::Clock: return notifOpen;
                case BarItemId::TrayQuick: return trayDrawerOpen;
                default: return false;
            }
        };

        const auto bmpProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

        for (size_t i = 0; i < m_items.size(); ++i) {
            const auto& it = m_items[i];
            const float x0 = std::round(it.xDip * d);
            const float x1 = std::round((it.xDip + it.wDip) * d);
            const float y0 = std::round(it.yDip * d);
            const float y1 = std::round((it.yDip + it.hDip) * d);
            const float cx = (x0 + x1) * 0.5f;
            const float cy = (y0 + y1) * 0.5f;

            const bool hov = (static_cast<int>(i) == m_hoverIndex);
            const bool prs = (static_cast<int>(i) == m_pressedHitIndex);
            const bool sel = isItemSelected(it);
            if ((hov || prs || sel) && it.id != BarItemId::BgCollapse) {
                LiquidGlass::DrawGlassPill(
                    ctx, D2D1::RectF(x0 + 1.0f * d, y0 + 2.5f * d, x1 - 1.0f * d, y1 - 2.5f * d), 6.5f * d, hov,
                    sel, D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.36f), darkFg, d, prs, m_borderOpacity);
            }

            switch (it.id) {
                case BarItemId::Logo: {
                    const float avR = (vertical ? 9.5f : 8.5f) * s;
                    const float avCx = vertical ? cx : (x0 + 14.0f * s);
                    bool drewRealAvatar = false;
                    if (!m_userProfile.avatarBitmap.Empty()) {
                        if (!m_avatarGpuBmp) {
                            ctx->CreateBitmap(
                                D2D1::SizeU(static_cast<UINT32>(m_userProfile.avatarBitmap.width),
                                            static_cast<UINT32>(m_userProfile.avatarBitmap.height)),
                                m_userProfile.avatarBitmap.bgra.data(),
                                static_cast<UINT32>(m_userProfile.avatarBitmap.width) * 4, bmpProps,
                                m_avatarGpuBmp.put());
                        }
                        if (m_avatarGpuBmp) {
                            winrt::com_ptr<ID2D1BitmapBrush1> bb;
                            if (SUCCEEDED(ctx->CreateBitmapBrush(m_avatarGpuBmp.get(), bb.put())) && bb) {
                                const float dia = avR * 2.0f;
                                const float sx = dia / static_cast<float>(m_userProfile.avatarBitmap.width);
                                const float sy = dia / static_cast<float>(m_userProfile.avatarBitmap.height);
                                bb->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) *
                                                 D2D1::Matrix3x2F::Translation(avCx - avR, cy - avR));
                                bb->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(avCx, cy), avR, avR), bb.get());
                                ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(avCx, cy), avR, avR),
                                                 ringB.get(), 0.9f * d);
                                drewRealAvatar = true;
                            }
                        }
                    }
                    if (!drewRealAvatar) {
                        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(avCx, cy), avR, avR), accentB.get());
                    }
                    if (!vertical && m_boldFmt) {
                        drawCrispText(it.text, m_boldFmt.get(),
                                      D2D1::RectF(x0 + 25.0f * s, y0, x1 - 4.0f * s, y1));
                    }
                    break;
                }

                case BarItemId::ActiveApp:
                    if (vertical) {
                        if (m_smallBadgeFmt) {
                            drawCrispText(L"应用", m_smallBadgeFmt.get(), D2D1::RectF(x0, y0, x1, y1));
                        }
                    } else if (m_boldFmt) {
                        drawCrispText(it.text, m_boldFmt.get(),
                                      D2D1::RectF(x0 + 4.0f * s, y0, x1 - 4.0f * s, y1));
                    }
                    break;

                case BarItemId::WindowMenu:
                case BarItemId::GoMenu: {
                    IDWriteTextFormat* itemFmt =
                        vertical ? m_smallBadgeFmt.get() : (m_menuItemFmt ? m_menuItemFmt.get() : m_regFmt.get());
                    if (itemFmt) {
                        drawCrispText(it.text, itemFmt, D2D1::RectF(x0, y0, x1, y1));
                    }
                    break;
                }

                case BarItemId::BgApp: {
                    if (it.bgIndex >= 0 && static_cast<size_t>(it.bgIndex) < m_bgApps.size()) {
                        const auto& app = m_bgApps[it.bgIndex];
                        const bool isFlashing =
                            !app.pinKey.empty() && (m_flashingPinKeys.count(app.pinKey) > 0);
                        // 模块5 #3：按 (pinKey, exePath, iconRevision) 缓存深色图标检测结果，彻底消除每帧 Redraw() 对全部 96x96 托盘图标的 CPU 逐像素扫描！
                        bool isDarkColorIcon = false;
                        bool isLightColorIcon = false;
                        if (!app.colorIcon.Empty() &&
                            ((darkFg && !app.monoWhiteIcon.Empty()) || (!darkFg && !app.monoDarkIcon.Empty()))) {
                            const std::wstring lumKey =
                                app.pinKey + L"|" + app.exePath + L"|" + std::to_wstring(app.iconRevision) +
                                (darkFg ? L"|d" : L"|l");
                            auto itDark = m_bgIconDarkCache.find(lumKey);
                            if (itDark != m_bgIconDarkCache.end()) {
                                if (darkFg) isDarkColorIcon = itDark->second;
                                else isLightColorIcon = itDark->second;
                            } else {
                                double lumSum = 0.0;
                                size_t vis = 0;
                                const auto& bmp = app.colorIcon;
                                for (size_t px = 0; px + 3 < bmp.bgra.size(); px += 4) {
                                    const uint8_t a = bmp.bgra[px + 3];
                                    if (a < 40) continue;
                                    const double invA = 255.0 / static_cast<double>(a);
                                    const double b = std::min(255.0, bmp.bgra[px] * invA);
                                    const double g = std::min(255.0, bmp.bgra[px + 1] * invA);
                                    const double r = std::min(255.0, bmp.bgra[px + 2] * invA);
                                    lumSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
                                    ++vis;
                                }
                                const double avgLum = (vis > 8) ? (lumSum / static_cast<double>(vis)) : 128.0;
                                const bool hitExtreme = (vis > 8) && (darkFg ? (avgLum < 38.0) : (avgLum > 222.0));
                                m_bgIconDarkCache[lumKey] = hitExtreme;
                                if (darkFg) isDarkColorIcon = hitExtreme;
                                else isLightColorIcon = hitExtreme;
                            }
                        }
                        const bool forceMonoWhite = isDarkColorIcon;
                        const bool forceMonoDark = isLightColorIcon;
                        const wchar_t* icoVariant = L"|col";
                        const IconBitmap* icoPtr = nullptr;
                        if (forceMonoWhite) {
                            icoPtr = &app.monoWhiteIcon;
                            icoVariant = L"|mw";
                        } else if (forceMonoDark) {
                            icoPtr = &app.monoDarkIcon;
                            icoVariant = L"|md";
                        } else if (!app.colorIcon.Empty()) {
                            icoPtr = &app.colorIcon;
                            icoVariant = L"|col";
                        } else if (darkFg) {
                            icoPtr = &app.monoWhiteIcon;
                            icoVariant = L"|mw";
                        } else {
                            icoPtr = &app.monoDarkIcon;
                            icoVariant = L"|md";
                        }
                        const auto& ico = *icoPtr;
                        if (!ico.Empty()) {
                            const std::wstring cacheKey =
                                app.pinKey + L"|" + app.exePath + L"|" + std::to_wstring(app.iconRevision) +
                                icoVariant;
                            auto& cachedBmp = m_bgIconGpuCache[cacheKey];
                            if (!cachedBmp) {
                                ctx->CreateBitmap(
                                    D2D1::SizeU(static_cast<UINT32>(ico.width),
                                                static_cast<UINT32>(ico.height)),
                                    ico.bgra.data(), static_cast<UINT32>(ico.width) * 4, bmpProps,
                                    cachedBmp.put());
                            }
                            if (cachedBmp) {
                                if (isFlashing && m_blinkPhaseOn) {
                                    winrt::com_ptr<ID2D1SolidColorBrush> flashPillB, flashRimB;
                                    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.25f, 0.20f, 0.24f),
                                                               flashPillB.put());
                                    ctx->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.34f, 0.26f, 0.62f),
                                                               flashRimB.put());
                                    const D2D1_ROUNDED_RECT flashRR = D2D1::RoundedRect(
                                        D2D1::RectF(x0 + 1.5f * d, y0 + 2.5f * d, x1 - 1.5f * d, y1 - 2.5f * d),
                                        6.0f * d, 6.0f * d);
                                    ctx->FillRoundedRectangle(flashRR, flashPillB.get());
                                    ctx->DrawRoundedRectangle(flashRR, flashRimB.get(), 1.0f * d);
                                }

                                const float sz = (isFlashing && m_blinkPhaseOn) ? (17.6f * s) : (16.5f * s);
                                const float alpha = isFlashing ? (m_blinkPhaseOn ? 1.0f : 0.12f) : 1.0f;
                                const D2D1_RECT_F dst =
                                    D2D1::RectF(cx - sz * 0.5f, cy - sz * 0.5f, cx + sz * 0.5f, cy + sz * 0.5f);
                                ctx->DrawBitmap(cachedBmp.get(), &dst, alpha,
                                                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);

                                if (isFlashing && m_blinkPhaseOn) {
                                    const D2D1_POINT_2F dotPt = D2D1::Point2F(cx + 6.5f * s, cy - 5.8f * s);
                                    ctx->FillEllipse(D2D1::Ellipse(dotPt, 3.1f * s, 3.1f * s), redB.get());
                                    ctx->DrawEllipse(D2D1::Ellipse(dotPt, 3.1f * s, 3.1f * s),
                                                     batNumLightB.get(), 0.9f * d);
                                }
                            }
                        }
                    }
                    break;
                }

                case BarItemId::BgCollapse: {
                    const D2D1_RECT_F pillRc =
                        D2D1::RectF(x0 + 1.5f * d, y0 + 3.0f * d, x1 - 1.5f * d, y1 - 3.0f * d);
                    LiquidGlass::DrawGlassPill(ctx, pillRc, 6.0f * d, hov, m_trayCollapsed,
                                               D2D1::ColorF(10 / 255.0f, 132 / 255.0f, 1.0f, 0.36f), darkFg, d, prs,
                                               m_borderOpacity);
                    const float chv = 3.2f * s;
                    if (vertical) {
                        const float dir = m_trayCollapsed ? -1.0f : 1.0f;
                        ctx->DrawLine(D2D1::Point2F(cx - chv, cy - dir * chv * 0.5f),
                                      D2D1::Point2F(cx, cy + dir * chv * 0.5f), textB.get(), 1.5f * d);
                        ctx->DrawLine(D2D1::Point2F(cx, cy + dir * chv * 0.5f),
                                      D2D1::Point2F(cx + chv, cy - dir * chv * 0.5f), textB.get(), 1.5f * d);
                    } else {
                        const bool showOverflowBadge = (m_hiddenBgCount > 0);
                        const float ax = showOverflowBadge ? (x0 + 8.0f * s) : cx;
                        const float dir = m_trayCollapsed ? -1.0f : 1.0f;
                        ctx->DrawLine(D2D1::Point2F(ax - dir * chv * 0.5f, cy - chv),
                                      D2D1::Point2F(ax + dir * chv * 0.5f, cy), textB.get(), 1.5f * d);
                        ctx->DrawLine(D2D1::Point2F(ax + dir * chv * 0.5f, cy),
                                      D2D1::Point2F(ax - dir * chv * 0.5f, cy + chv), textB.get(), 1.5f * d);
                        if (showOverflowBadge && m_smallBadgeFmt) {
                            const std::wstring cnt =
                                m_trayCollapsed ? std::to_wstring(m_hiddenBgCount)
                                                : (L"+" + std::to_wstring(m_hiddenBgCount));
                            ctx->DrawTextW(cnt.c_str(), static_cast<UINT32>(cnt.size()), m_smallBadgeFmt.get(),
                                           D2D1::RectF(x0 + 12.0f * s, y0 + 3.0f * d, x1 - 2.0f * d, y1 - 3.0f * d),
                                           textB.get());
                        }
                    }
                    break;
                }

                case BarItemId::Clock:
                    if (m_regFmt) {
                        drawCrispText(it.text, m_regFmt.get(),
                                      D2D1::RectF(x0 + 1.0f * d, y0,
                                                  x1 - (!vertical && m_unreadNotifs > 0 ? 10.0f * s : 1.0f * d), y1));
                    }
                    if (m_unreadNotifs > 0) {
                        const D2D1_POINT_2F dotPt =
                            vertical ? D2D1::Point2F(x1 - 4.5f * d, y0 + 5.0f * d)
                                     : D2D1::Point2F(x1 - 6.0f * s, cy);
                        ctx->FillEllipse(D2D1::Ellipse(dotPt, 3.0f * s, 3.0f * s), redB.get());
                    }
                    break;

                case BarItemId::TrayQuick: {
                    const float sq = 4.0f * s;
                    const float g = 1.6f * s;
                    const float bx = cx - sq - g * 0.5f;
                    const float by = cy - sq - g * 0.5f;
                    for (int r = 0; r < 2; ++r) {
                        for (int c = 0; c < 2; ++c) {
                            const float rx = bx + c * (sq + g);
                            const float ry = by + r * (sq + g);
                            ctx->FillRoundedRectangle(
                                D2D1::RoundedRect(D2D1::RectF(rx, ry, rx + sq, ry + sq), 1.2f * s, 1.2f * s),
                                textB.get());
                        }
                    }
                    break;
                }

                case BarItemId::ExternalDrive: {
                    MacIcons::DrawExternalDrive(ctx, cx, cy, 14.5f * s, textB.get(),
                                                darkFg ? batNumDarkB.get() : batNumLightB.get());
                    if (m_externalDrives.size() > 1 && m_smallBadgeFmt) {
                        const std::wstring cntStr = std::to_wstring(m_externalDrives.size());
                        const D2D1_RECT_F badgeRc =
                            D2D1::RectF(cx + 3.5f * s, cy - 9.2f * s, cx + 12.0f * s, cy - 1.2f * s);
                        ctx->FillRoundedRectangle(D2D1::RoundedRect(badgeRc, 3.6f * s, 3.6f * s), greenB.get());
                        ctx->DrawTextW(cntStr.c_str(), static_cast<UINT32>(cntStr.size()), m_smallBadgeFmt.get(),
                                       badgeRc, batNumLightB.get());
                    }
                    break;
                }

                case BarItemId::NetSpeed: {
                    // v4.0.0：强制苹果排版栈 + 等宽数字 tnum + 上下行统一高对比前景色（告别上传行发灰割裂）
                    IDWriteTextFormat* spdFmt = m_netSpeedFmt ? m_netSpeedFmt.get() : m_smallBadgeFmt.get();
                    if (spdFmt) {
                        const float padX = vertical ? 1.0f * d : 3.5f * s;
                        const std::wstring upStr = L"↑ " + m_netSpeedUpText;
                        const std::wstring dnStr = L"↓ " + m_netSpeedDownText;
                        const float midY = (y0 + y1) * 0.5f;
                        const D2D1_RECT_F upRc =
                            D2D1::RectF(x0 + padX, y0 + 1.5f * s, x1 - padX, midY + 0.5f * s);
                        const D2D1_RECT_F dnRc =
                            D2D1::RectF(x0 + padX, midY - 0.5f * s, x1 - padX, y1 - 1.5f * s);
                        auto drawTabularLine = [&](const std::wstring& txt, const D2D1_RECT_F& rc) {
                            winrt::com_ptr<IDWriteTextLayout> lay;
                            if (m_gfx && m_gfx->DWriteFactory() &&
                                SUCCEEDED(m_gfx->DWriteFactory()->CreateTextLayout(
                                    txt.c_str(), static_cast<UINT32>(txt.size()), spdFmt,
                                    std::max(1.0f, rc.right - rc.left), std::max(1.0f, rc.bottom - rc.top),
                                    lay.put())) &&
                                lay) {
                                winrt::com_ptr<IDWriteTypography> typo;
                                if (SUCCEEDED(m_gfx->DWriteFactory()->CreateTypography(typo.put())) && typo) {
                                    DWRITE_FONT_FEATURE feat{DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1};
                                    typo->AddFontFeature(feat);
                                    DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(txt.size())};
                                    lay->SetTypography(typo.get(), range);
                                }
                                ctx->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), lay.get(), textB.get(),
                                                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
                            } else {
                                drawCrispText(txt, spdFmt, rc, textB.get());
                            }
                        };
                        drawTabularLine(upStr, upRc);
                        drawTabularLine(dnStr, dnRc);
                    }
                    break;
                }

                case BarItemId::Wifi: {
                    const auto icon = network_route::BarIcon(m_netStatus);
                    if (icon.kind == NetworkIconKind::WiredNetwork) {
                        // Keep the R3 globe glyph for Ethernet / generic non-WLAN links.
                        MacIcons::DrawEthernetNetwork(ctx, cx, cy, 15.0f * s, textB.get(), dimB.get(),
                                                      icon.disconnected);
                    } else {
                        MacIcons::DrawWifi(ctx, cx, cy, 15.0f * s, textB.get(), dimB.get(), icon.bars,
                                           icon.disconnected);
                    }
                    break;
                }

                case BarItemId::Bluetooth:
                    MacIcons::DrawBluetooth(ctx, cx, cy, 14.5f * s, textB.get(), false);
                    break;

                case BarItemId::Display:
                    MacIcons::DrawSun(ctx, cx, cy, 14.5f * s, textB.get());
                    break;

                case BarItemId::Volume:
                    MacIcons::DrawSpeaker(ctx, cx, cy, 15.0f * s, textB.get(), dimB.get(), m_volumeLevel,
                                          m_volumeMuted);
                    break;

                case BarItemId::Battery: {
                    // 保持电量数字内嵌于电池图标内的经典布局，并通过左右双裁剪区高对比着色根治白底白字吞数字问题；
                    // 开启省电模式时电池填充色同步切换为 macOS 标志性琥珀黄（黄底深字高对比）！
                    const float bw = (vertical ? 23.0f : 27.0f) * s;
                    const float bh = 13.5f * s;
                    const float bx = cx - bw * 0.5f - 1.0f * s;
                    const float by = cy - bh * 0.5f;
                    ctx->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bw, by + bh), 3.4f * s, 3.4f * s),
                        dimB.get(), 1.15f * d);
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(bx + bw + 1.0f * s, cy - 2.6f * s, bx + bw + 2.8f * s,
                                                      cy + 2.6f * s),
                                          1.0f * s, 1.0f * s),
                        dimB.get());

                    const float fillMaxW = bw - 3.0f * s;
                    const float fillW = std::max(2.0f * s, fillMaxW * (m_battery.percent / 100.0f));
                    ID2D1SolidColorBrush* barColor =
                        m_battery.powerSaver
                            ? amberB.get()
                            : (m_battery.charging ? greenB.get()
                                                  : (m_battery.percent <= 20 ? redB.get() : textB.get()));
                    ctx->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(bx + 1.5f * s, by + 1.5f * s, bx + 1.5f * s + fillW,
                                                      by + bh - 1.5f * s),
                                          2.2f * s, 2.2f * s),
                        barColor);

                    if (m_batInsideFmt) {
                        const std::wstring shortPct = std::to_wstring(m_battery.percent);
                        const D2D1_RECT_F txtRc = D2D1::RectF(bx, by - 0.5f * s, bx + bw, by + bh);
                        const float splitX = bx + 1.5f * s + fillW;
                        // 左侧已填充电量区用反色（省电黄底用深字，充电绿/低电红底用白字，浅底用深字），右侧未填充区用正常前景色！
                        ID2D1SolidColorBrush* onFillB =
                            m_battery.powerSaver
                                ? batNumDarkB.get()
                                : ((m_battery.charging || m_battery.percent <= 20)
                                       ? batNumLightB.get()
                                       : (darkFg ? batNumDarkB.get() : batNumLightB.get()));
                        ctx->PushAxisAlignedClip(D2D1::RectF(bx, by, splitX, by + bh), D2D1_ANTIALIAS_MODE_ALIASED);
                        ctx->DrawTextW(shortPct.c_str(), static_cast<UINT32>(shortPct.size()),
                                       m_batInsideFmt.get(), txtRc, onFillB);
                        ctx->PopAxisAlignedClip();
                        ctx->PushAxisAlignedClip(D2D1::RectF(splitX, by, bx + bw, by + bh), D2D1_ANTIALIAS_MODE_ALIASED);
                        ctx->DrawTextW(shortPct.c_str(), static_cast<UINT32>(shortPct.size()),
                                       m_batInsideFmt.get(), txtRc, textB.get());
                        ctx->PopAxisAlignedClip();
                    }
                    break;
                }

                case BarItemId::Search:
                    MacIcons::DrawSearch(ctx, cx, cy, 14.5f * s, textB.get());
                    break;

                case BarItemId::InputMethod: {
                    const float kw = 17.6f * s;
                    const float kh = 14.4f * s;
                    const float kx = cx - kw * 0.5f;
                    const float ky = cy - kh * 0.5f;
                    const D2D1_ROUNDED_RECT keyRR =
                        D2D1::RoundedRect(D2D1::RectF(kx, ky, kx + kw, ky + kh), 3.6f * s, 3.6f * s);
                    const std::wstring& glyph = it.text.empty() ? m_imeGlyph : it.text;
                    IDWriteTextFormat* fmt = m_imeKeycapFmt ? m_imeKeycapFmt.get() : m_smallBadgeFmt.get();

                    if (m_imeNativeMode) {
                        ctx->FillRoundedRectangle(keyRR, textB.get());
                        if (fmt) {
                            ID2D1SolidColorBrush* knockB = darkFg ? batNumDarkB.get() : batNumLightB.get();
                            ctx->DrawTextW(glyph.c_str(), static_cast<UINT32>(glyph.size()), fmt,
                                           D2D1::RectF(kx, ky - 0.6f * s, kx + kw, ky + kh), knockB);
                        }
                    } else {
                        ctx->DrawRoundedRectangle(keyRR, textB.get(), 1.25f * d);
                        if (fmt) {
                            const float textOffsetY = m_imeCapsLock ? -1.4f * s : -0.5f * s;
                            ctx->DrawTextW(glyph.c_str(), static_cast<UINT32>(glyph.size()), fmt,
                                           D2D1::RectF(kx, ky + textOffsetY, kx + kw, ky + kh + textOffsetY),
                                           textB.get());
                        }
                        if (m_imeCapsLock) {
                            ctx->DrawLine(D2D1::Point2F(cx - 3.6f * s, ky + kh - 2.3f * s),
                                          D2D1::Point2F(cx + 3.6f * s, ky + kh - 2.3f * s), textB.get(),
                                          1.2f * d);
                        }
                    }
                    break;
                }

                case BarItemId::ControlCenter:
                    MacIcons::DrawControlCenter(ctx, cx, cy, 16.5f * s, textB.get(), dimB.get());
                    break;

                default:
                    break;
            }
        }
    });
}

MenuBarWindow::BarBinding MenuBarWindow::BindBar(int hit) const {
    BarBinding key{};
    key.monitor = m_monitor; key.position = m_position;
    key.left = m_barLeftPx; key.top = m_barTopPx;
    key.width = m_widthPx; key.height = m_heightPx; key.dpi = m_dpiScale;
    // The blank-area context menu also requires its own matching press.
    if (hit < 0 || static_cast<size_t>(hit) >= m_items.size()) return key;
    const auto& item = m_items[hit];
    key.slot = hit; key.id = item.id;
    key.x = item.xDip; key.y = item.yDip; key.w = item.wDip; key.h = item.hDip;
    if (item.id == BarItemId::ActiveApp) key.app = item.text;
    if (item.id == BarItemId::BgCollapse) key.toggle = m_trayCollapsed;
    if (item.id == BarItemId::InputMethod) key.toggle = m_imeNativeMode;
    return key;
}

int MenuBarWindow::HitTest(float dipX, float dipY) const {
    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto& it = m_items[i];
        if (dipX >= it.xDip && dipX <= it.xDip + it.wDip &&
            dipY >= it.yDip && dipY <= it.yDip + it.hDip) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void MenuBarWindow::ShowLogoMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    // 保留 7 项免确认直达设计，并将「退出 MacDock」移至中间常规区（中性色）、重启/关机独立隔离于底端，防手滑误关机
    std::vector<ContextMenuItem> menu = {
        {1, L"关于 MacDock", true, false, false, false},
        {2, L"偏好设置", true, false, false, false},
        ContextMenuItem::Separator(),
        {4, L"任务管理器", true, false, false, false},
        {5, L"资源管理器", true, false, false, false},
        {8, L"退出 MacDock", true, false, false, false},
        ContextMenuItem::Separator(),
        {11, L"重启", true, false, true, false},
        {12, L"关机", true, false, true, false},
    };
    m_openDropdownItem = BarItemId::Logo;
    Redraw();
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this](int id) {
        m_openDropdownItem = BarItemId::None;
        Redraw();
        switch (id) {
            case 1: {
                const std::wstring cap = std::wstring(L"关于 MacDock v") + kMacDockVersionW;
                const std::wstring body =
                    std::wstring(L"MacDock v") + kMacDockVersionW +
                    L" 内部测试候选 — 原生 C++20 桌面工具\n爱运动的Cc\n\n"
                    L"程序坞、菜单栏、台前调度和灵动岛\n"
                    L"快搜支持文件、剪贴板、计算和单位换算。\n"
                    L"打开偏好设置，按 Ctrl+F 可快速查找选项。";
                MessageBoxW(nullptr, body.c_str(), cap.c_str(),
                            MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
                break;
            }
            case 2:
                if (m_callbacks.onOpenPreferences) m_callbacks.onOpenPreferences();
                break;
            case 4:
                Launcher::Launch(L"%WINDIR%\\System32\\Taskmgr.exe");
                break;
            case 5:
                Launcher::Launch(L"shell:MyComputerFolder");
                break;
            case 11: {
                std::wstring err;
                if (!SystemAudio::RestartSystem(&err)) {
                    const std::wstring msg = L"重启失败（请检查权限或组策略）：\n" + err;
                    MessageBoxW(nullptr, msg.c_str(), L"MacDock 电源控制失败",
                                MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
                }
                break;
            }
            case 12: {
                std::wstring err;
                if (!SystemAudio::ShutdownSystem(&err)) {
                    const std::wstring msg = L"关机失败（请检查权限或组策略）：\n" + err;
                    MessageBoxW(nullptr, msg.c_str(), L"MacDock 电源控制失败",
                                MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
                }
                break;
            }
            case 8:
                if (m_callbacks.onQuit) m_callbacks.onQuit();
                break;
        }
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::ShowAppMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    HWND fg = m_callbacks.getForegroundWindow ? m_callbacks.getForegroundWindow() : nullptr;
    const auto fgProof = Launcher::CurrentWindowKey(fg);
    const bool hasFg = (fgProof && IsWindow(fg) && !IsIconic(fg));
    const bool isMax = hasFg && (IsZoomed(fg) != FALSE);
    HWND restorable = m_callbacks.getRestorableWindow ? m_callbacks.getRestorableWindow() : nullptr;
    const auto restoreProof = Launcher::CurrentWindowKey(restorable);
    const bool hasRestorable = (restoreProof && IsWindow(restorable) && IsIconic(restorable));
    std::vector<ContextMenuItem> menu = {
        {5, L"恢复已最小化窗口", hasRestorable, false, false, false},
        {1, L"最小化当前窗口", hasFg, false, false, false},
        {4, isMax ? L"向下还原当前窗口" : L"最大化当前窗口", hasFg, false, false, false},
        {2, L"关闭当前窗口", hasFg, false, true, false},
        ContextMenuItem::Separator(),
        {3, L"MacDock 偏好设置…", true, false, false, false},
    };
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale,
                        [this, fg, restorable, fgProof, restoreProof, isMax](int id) {
        const bool sameForegroundTarget = activation_policy::Same(fgProof, Launcher::CurrentWindowKey(fg));
        if (id == 5 && activation_policy::Same(restoreProof, Launcher::CurrentWindowKey(restorable))) {
            if (m_callbacks.onRestoreWindow) m_callbacks.onRestoreWindow(restorable);
            else Launcher::ActivateWindow(restorable);
        } else if (id == 1 && sameForegroundTarget) {
            if (m_callbacks.onMinimizeWindow) m_callbacks.onMinimizeWindow(fg);
            else Launcher::MinimizeWindow(fg);
        } else if (id == 4 && sameForegroundTarget) {
            if (isMax) {
                ShowWindowAsync(fg, SW_RESTORE);
                Launcher::ActivateWindow(fg);
            } else {
                Launcher::ActivateWindow(fg, nullptr, true);
            }
        } else if (id == 2 && sameForegroundTarget) {
            Launcher::CloseWindowGracefully(fg);
        } else if (id == 3 && m_callbacks.onOpenPreferences) {
            m_callbacks.onOpenPreferences();
        }
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::ShowWindowMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    HWND fg = m_callbacks.getForegroundWindow ? m_callbacks.getForegroundWindow() : nullptr;
    const auto fgProof = Launcher::CurrentWindowKey(fg);
    const bool hasFg = (fgProof && IsWindow(fg) && !IsIconic(fg));
    HWND restorable = m_callbacks.getRestorableWindow ? m_callbacks.getRestorableWindow() : nullptr;
    const auto restoreProof = Launcher::CurrentWindowKey(restorable);
    const bool hasRestorable = (restoreProof && IsWindow(restorable) && IsIconic(restorable));
    const bool stageOn = m_callbacks.isStageManagerEnabled && m_callbacks.isStageManagerEnabled();
    const bool boxesOn = m_callbacks.isDesktopBoxesEnabled && m_callbacks.isDesktopBoxesEnabled();
    std::vector<ContextMenuItem> menu = {
        {9, L"恢复已最小化窗口", hasRestorable, false, false, false},
        {1, L"窗口居中", hasFg, false, false, false},
        {2, L"贴靠左半屏", hasFg, false, false, false},
        {3, L"贴靠右半屏", hasFg, false, false, false},
        {4, L"最大化", hasFg, false, false, false},
        {5, L"最小化", hasFg, false, false, false},
        {10, L"关闭当前窗口", hasFg, false, true, false},
        ContextMenuItem::Separator(),
        {8, L"桌面文件夹收纳框", true, boxesOn, false, false},
        {6, L"台前调度 (Stage Manager)", true, stageOn, false, false},
        {7, L"调度中心 (Mission Control)", true, false, false, false},
    };
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale,
                        [this, fg, restorable, fgProof, restoreProof](int id) {
        const bool sameForegroundTarget = activation_policy::Same(fgProof, Launcher::CurrentWindowKey(fg));
        if (id == 9 && activation_policy::Same(restoreProof, Launcher::CurrentWindowKey(restorable))) {
            if (m_callbacks.onRestoreWindow) m_callbacks.onRestoreWindow(restorable);
            else Launcher::ActivateWindow(restorable);
        }
        else if (id == 1 && sameForegroundTarget) Launcher::TileWindow(fg, 0);
        else if (id == 2 && sameForegroundTarget) Launcher::TileWindow(fg, 1);
        else if (id == 3 && sameForegroundTarget) Launcher::TileWindow(fg, 2);
        else if (id == 4 && sameForegroundTarget) Launcher::TileWindow(fg, 3);
        else if (id == 5 && sameForegroundTarget) {
            if (m_callbacks.onMinimizeWindow) m_callbacks.onMinimizeWindow(fg);
            else Launcher::MinimizeWindow(fg);
        }
        else if (id == 10 && sameForegroundTarget) Launcher::CloseWindowGracefully(fg);
        else if (id == 6 && m_callbacks.onToggleStageManager) m_callbacks.onToggleStageManager();
        else if (id == 7 && m_callbacks.onToggleMissionControl) m_callbacks.onToggleMissionControl();
        else if (id == 8 && m_callbacks.onToggleDesktopBoxes) m_callbacks.onToggleDesktopBoxes();
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::ShowGoMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    std::vector<ContextMenuItem> menu = {
        {1, L"启动台 (Launchpad)", true, false, false, false},
        {11, L"Spotlight 聚焦搜索 (Alt+Q)", true, false, false, false},
        ContextMenuItem::Separator(),
        {2, L"桌面", true, false, false, false},
        {3, L"文档", true, false, false, false},
        {4, L"下载", true, false, false, false},
        {5, L"访达 (此电脑)", true, false, false, false},
        {6, L"废纸篓 (回收站)", true, false, false, false},
    };
    const auto drivesSnap = m_externalDrives;
    if (!drivesSnap.empty()) {
        menu.push_back(ContextMenuItem::Separator());
        for (size_t i = 0; i < drivesSnap.size() && i < 8; ++i) {
            const auto& drv = drivesSnap[i];
            std::wstring label = L"💾 " + drv.volumeLabel + L" (" + std::wstring(1, drv.driveLetter) + L":) · 剩余 " +
                                 SystemAudio::FormatStorageSizeCompact(drv.freeBytes);
            menu.push_back({100 + static_cast<int>(i), label, true, false, false, false});
            menu.push_back({200 + static_cast<int>(i),
                            L"⏏ 安全弹出 " + drv.volumeLabel + L" (" + std::wstring(1, drv.driveLetter) + L":)",
                            true, false, true, false});
        }
    }
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this, drivesSnap](int id) {
        if (id >= 100 && id < 100 + static_cast<int>(drivesSnap.size())) {
            Launcher::Launch(drivesSnap[id - 100].rootPath);
            return;
        }
        if (id >= 200 && id < 200 + static_cast<int>(drivesSnap.size())) {
            const auto& drv = drivesSnap[id - 200];
            EjectExternalDriveAsync(drv.driveLetter, drv.volumeLabel);
            return;
        }
        switch (id) {
            case 1:
                if (m_callbacks.onToggleLaunchpad) m_callbacks.onToggleLaunchpad();
                break;
            case 11:
                if (m_callbacks.onToggleSpotlight) m_callbacks.onToggleSpotlight();
                break;
            case 2:
                Launcher::Launch(Str::KnownFolder(FOLDERID_Desktop));
                break;
            case 3:
                Launcher::Launch(Str::KnownFolder(FOLDERID_Documents));
                break;
            case 4:
                Launcher::Launch(Str::KnownFolder(FOLDERID_Downloads));
                break;
            case 5:
                Launcher::Launch(L"shell:MyComputerFolder");
                break;
            case 6:
                Launcher::Launch(L"shell:RecycleBinFolder");
                break;
        }
    }, ContextMenuSource::MenuBar);
}

static void RequestDriveSnapshot(const DeviceRefreshQueue<std::vector<ExternalDriveInfo>>& queue, HWND target) {
    if (!target) return;
    queue.Request(true, [](bool) {
        return SystemAudio::EnumerateExternalDrives();
    }, [target] { PostMessageW(target, kExternalDrivesReadyMsg, 0, 0); });
}

void MenuBarWindow::RefreshExternalDrivesAsync() {
    RequestDriveSnapshot(m_asyncDrives, m_hwnd);
}

void MenuBarWindow::EjectExternalDriveAsync(wchar_t driveLetter, const std::wstring& label) {
    std::thread([targetHwnd = m_hwnd, queue = m_asyncDrives, driveLetter, label]() {
        std::wstring err;
        const bool ok = SystemAudio::EjectExternalDrive(driveLetter, &err);
        RequestDriveSnapshot(queue, targetHwnd);
        if (!ok) {
            const std::wstring msg = L"无法安全弹出 " + label + L" (" + std::wstring(1, driveLetter) + L":)\n" +
                                     (err.empty() ? L"请确认没有文件正在使用该设备。" : err);
            MessageBoxW(nullptr, msg.c_str(), L"MacDock · 安全弹出存储设备",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
    }).detach();
}

void MenuBarWindow::ShowExternalDriveMenu(int screenX, int screenY, bool includeManage) {
    if (!m_contextMenu) return;
    const auto drivesSnap = m_externalDrives;
    std::vector<ContextMenuItem> menu;
    if (drivesSnap.empty()) {
        menu.push_back({1, L"当前未检测到已接入的外接存储设备", false, false, false, false});
    } else {
        for (size_t i = 0; i < drivesSnap.size() && i < 10; ++i) {
            const auto& d = drivesSnap[i];
            const std::wstring cap =
                SystemAudio::FormatStorageSizeCompact(d.freeBytes) + L" 可用 / " +
                SystemAudio::FormatStorageSizeCompact(d.totalBytes);
            menu.push_back({100 + static_cast<int>(i),
                            L"📂 打开 " + d.volumeLabel + L" (" + std::wstring(1, d.driveLetter) + L":) · " + cap,
                            true, false, false, false});
            menu.push_back({200 + static_cast<int>(i),
                            L"⏏ 安全弹出 " + d.volumeLabel + L" (" + std::wstring(1, d.driveLetter) + L":)",
                            true, false, true, false});
            if (i + 1 < drivesSnap.size()) {
                menu.push_back(ContextMenuItem::Separator());
            }
        }
        if (drivesSnap.size() > 1) {
            menu.push_back(ContextMenuItem::Separator());
            menu.push_back({300, L"⏏ 安全弹出全部外接存储设备", true, false, true, false});
        }
    }
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({301, L"刷新外接存储设备列表", true, false, false, false});
    if (includeManage) {
        menu.push_back({302, L"在 Finder 栏中隐藏「外接存储图标」", true, false, false, false});
    }

    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale,
                        [this, drivesSnap, live = m_trayLifetime](int id) {
        if (!live->load()) return;
        if (id >= 100 && id < 100 + static_cast<int>(drivesSnap.size())) {
            Launcher::Launch(drivesSnap[id - 100].rootPath);
        } else if (id >= 200 && id < 200 + static_cast<int>(drivesSnap.size())) {
            const auto& d = drivesSnap[id - 200];
            EjectExternalDriveAsync(d.driveLetter, d.volumeLabel);
        } else if (id == 300) {
            // 按物理磁盘号去重后串行弹出全部，完成后刷新外接盘图标状态（通过 UI 线程 RefreshExternalDrivesAsync）
            HWND selfHwnd = m_hwnd;
            auto alive = m_trayLifetime;
            std::thread([selfHwnd, alive]() {
                std::wstring err;
                SystemAudio::EjectAllExternalDrives(&err);
                if (alive->load() && selfHwnd && IsWindow(selfHwnd)) {
                    PostMessageW(selfHwnd, kExternalDrivesReadyMsg, 1, 0);
                }
            }).detach();
        } else if (id == 301) {
            RefreshExternalDrivesAsync();
        } else if (id == 302) {
            if (m_callbacks.onToggleSystemItem) m_callbacks.onToggleSystemItem(L"external_drive");
        }
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::PollNetworkSpeedFast() {
    if (!m_enabled || m_fullscreenHidden || IsSystemItemHidden(L"net_speed")) return;
    const auto sp = SystemAudio::SampleNetworkSpeed();
    if (!sp.valid) return;
    const std::wstring nextUp = SystemAudio::FormatNetworkSpeedCompact(sp.uploadBytesPerSec);
    const std::wstring nextDn = SystemAudio::FormatNetworkSpeedCompact(sp.downloadBytesPerSec);
    if (nextUp != m_netSpeedUpText || nextDn != m_netSpeedDownText) {
        m_netSpeedUpText = nextUp;
        m_netSpeedDownText = nextDn;
        Redraw();
    }
}

void MenuBarWindow::RequestImeRefresh() {
    // Keep the existing prompt repaint, but own it on this window. Bursts
    // replace one request and a failed arm falls back to the periodic poll.
    if (!m_hwnd || !m_enabled || m_fullscreenHidden || !m_trayLifetime->load()) return;
    CancelImeRefresh();
    constexpr UINT settleMs = 45;
    m_imeRefreshAt = GetTickCount64() + settleMs;
    if (!SetTimer(m_hwnd, kTimerImeRefresh, settleMs, nullptr)) m_imeRefreshAt = 0;
}

void MenuBarWindow::CancelImeRefresh() {
    if (std::exchange(m_imeRefreshAt, 0) && m_hwnd) KillTimer(m_hwnd, kTimerImeRefresh);
}

void MenuBarWindow::PollInputMethodFast() {
    if (!m_enabled || m_fullscreenHidden || IsSystemItemHidden(L"ime")) return;
    const auto snap = ime_helper::QueryLiveImeStatus(m_lastImeUserHwnd, m_imeNativeMode);
    const bool visualChanged = (snap.glyph != m_imeGlyph) || (snap.isNativeMode != m_imeNativeMode) ||
                               (snap.capsLock != m_imeCapsLock);
    m_imeGlyph = snap.glyph;
    m_imeNativeMode = snap.isNativeMode;
    m_imeCapsLock = snap.capsLock;
    m_imeHkl = snap.hkl;
    m_imeDescription = snap.description;

    if (visualChanged) {
        for (auto& it : m_items) {
            if (it.id == BarItemId::InputMethod) {
                it.text = m_imeGlyph;
            }
        }
        Redraw();
    }
}

void MenuBarWindow::ShowInputMethodMenu(int screenX, int screenY) {
    if (!m_contextMenu) return;
    PollInputMethodFast();
    const auto layouts = ime_helper::EnumerateInstalledInputLayouts();

    std::vector<ContextMenuItem> menu;
    menu.push_back({100, L"当前输入源：" + m_imeDescription, false, false, false, false});
    menu.push_back({1, m_imeNativeMode ? L"切换为英文输入模式 [A] (Shift)" : L"切换为中文输入模式 [中] (Shift)",
                    true, false, false, false});

    if (!layouts.empty()) {
        menu.push_back(ContextMenuItem::Separator());
        for (size_t i = 0; i < layouts.size() && i < 8; ++i) {
            const bool active = (layouts[i].hkl == m_imeHkl);
            menu.push_back({200 + static_cast<int>(i), L"键盘布局：" + layouts[i].displayName, true, active, false,
                            false});
        }
    }

    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({2, L"打开 Windows 语言与输入法设置…", true, false, false, false});
    menu.push_back({3, L"在 Finder 栏中隐藏「输入法图标」", true, false, false, false});

    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this, layouts](int id) {
        if (id == 1) {
            ime_helper::ToggleLiveImeMode(m_lastImeUserHwnd, m_imeNativeMode);
            PollInputMethodFast();
        } else if (id == 2) {
            Launcher::Launch(L"ms-settings:typing");
        } else if (id == 3) {
            if (m_callbacks.onToggleSystemItem) m_callbacks.onToggleSystemItem(L"ime");
        } else if (id >= 200 && static_cast<size_t>(id - 200) < layouts.size()) {
            ime_helper::ActivateInputLayoutOnWindow(m_lastImeUserHwnd, layouts[id - 200].hkl);
            PollInputMethodFast();
        }
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::ShowSystemItemManageMenu(int screenX, int screenY, const wchar_t* focusKey,
                                             const wchar_t* focusTitle) {
    if (!m_contextMenu) return;
    struct SysIconDef {
        int id;
        const wchar_t* key;
        const wchar_t* label;
    };
    static constexpr SysIconDef kDefs[] = {
        {10, L"wifi", L"Wi-Fi 网络状态"},
        {11, L"bluetooth", L"蓝牙开关"},
        {12, L"display", L"显示器亮度"},
        {13, L"volume", L"音量与静音"},
        {14, L"battery", L"电池与续航百分比"},
        {15, L"ime", L"输入法中/英状态图标 ([中] / [A])"},
        {16, L"search", L"Spotlight 聚焦搜索"},
        {17, L"tray_quick", L"更多后台应用托盘按钮"},
        {18, L"control_center", L"控制中心开关"},
        {19, L"clock", L"日期、星期与时间（点击打开通知中心）"},
        {20, L"net_speed", L"实时上传/下载网速"},
        {21, L"external_drive", L"外接存储 / U 盘安全弹出"},
    };
    std::vector<ContextMenuItem> menu;
    if (focusKey && focusKey[0] && focusTitle && focusTitle[0]) {
        menu.push_back({1, std::wstring(L"在 Finder 栏中隐藏「") + focusTitle + L"」", true, false, false, false});
        menu.push_back(ContextMenuItem::Separator());
    }
    for (const auto& d : kDefs) {
        const bool visible = !IsSystemItemHidden(d.key);
        menu.push_back({d.id, std::wstring(L"显示「") + d.label + L"」", true, visible, false, false});
    }
    menu.push_back(ContextMenuItem::Separator());
    menu.push_back({99, L"恢复显示全部默认 Finder 系统图标", true, false, false, false});
    std::vector<AudioOutputDevice> audioDevs;
    // Item 14：为顶部状态栏各类系统图标补齐原生 Windows 系统右键上下文操作（网络/蓝牙/显示/声音/电池/网速/时间）
    std::vector<ContextMenuItem> sysPrefix;
    if (focusKey && _wcsicmp(focusKey, L"volume") == 0) {
        audioDevs = SystemAudio::EnumerateOutputDevices();
        sysPrefix.push_back({2, m_volumeMuted ? L"取消系统静音" : L"快速静音系统音频", true, m_volumeMuted, false,
                             false});
        if (!audioDevs.empty()) {
            sysPrefix.push_back(ContextMenuItem::Separator());
            for (size_t i = 0; i < audioDevs.size() && i < 12; ++i) {
                const wchar_t* prefix = (audioDevs[i].deviceKind == 1)
                                            ? L"🎧 "
                                            : (audioDevs[i].deviceKind == 2 ? L"🖥 " : L"🔊 ");
                sysPrefix.push_back({100 + static_cast<int>(i), std::wstring(prefix) + audioDevs[i].name, true,
                                     audioDevs[i].isDefault, false, false});
            }
        }
        sysPrefix.push_back(ContextMenuItem::Separator());
        sysPrefix.push_back({301, L"打开 Windows 声音设置", true, false, false, false});
        sysPrefix.push_back({302, L"打开应用音量合成器", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"wifi") == 0) {
        sysPrefix.push_back({310, L"打开 Windows 网络和 Internet 设置", true, false, false, false});
        sysPrefix.push_back({311, L"打开网络连接适配器面板 (ncpa.cpl)", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"bluetooth") == 0) {
        sysPrefix.push_back({320, L"打开 Windows 蓝牙和其他设备设置", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"display") == 0) {
        sysPrefix.push_back({330, L"打开 Windows 显示设置", true, false, false, false});
        sysPrefix.push_back({331, L"打开 Windows 夜间模式设置", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"battery") == 0) {
        sysPrefix.push_back({340, m_battery.powerSaver ? L"关闭省电模式" : L"开启省电模式", true,
                             m_battery.powerSaver, false, false});
        sysPrefix.push_back({341, L"打开 Windows 电源和电池设置", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"net_speed") == 0) {
        sysPrefix.push_back({350, L"打开 Windows 资源监视器 (resmon)", true, false, false, false});
        sysPrefix.push_back({351, L"查看 Windows 数据使用量统计", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"clock") == 0) {
        sysPrefix.push_back({362, L"自定义日期与时间显示格式…", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
        sysPrefix.push_back({360, L"调整 Windows 日期和时间", true, false, false, false});
        sysPrefix.push_back({361, L"Windows 通知与专注设置", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    } else if (focusKey && _wcsicmp(focusKey, L"tray_quick") == 0) {
        sysPrefix.push_back({3, L"切换隐藏 / 恢复 Windows 原生任务栏", true, false, false, false});
        sysPrefix.push_back(ContextMenuItem::Separator());
    }
    if (!sysPrefix.empty()) {
        menu.insert(menu.begin(), sysPrefix.begin(), sysPrefix.end());
    }

    const std::wstring focusKeyStr = focusKey ? focusKey : L"";
    m_contextMenu->Show(screenX, screenY, menu, m_theme, m_dpiScale, [this, focusKeyStr, audioDevs](int id) {
        if (id >= 100 && id < 100 + static_cast<int>(audioDevs.size())) {
            SystemAudio::SetDefaultOutputDevice(audioDevs[id - 100].id);
            RefreshStatus();
        } else if (id == 1 && !focusKeyStr.empty()) {
            if (m_callbacks.onToggleSystemItem) m_callbacks.onToggleSystemItem(focusKeyStr);
        } else if (id == 2) {
            const bool nextMuted = !m_volumeMuted;
            SystemAudio::SetMute(nextMuted);
            SyncVolumeState(m_volumeLevel, nextMuted);
        } else if (id == 3) {
            if (m_callbacks.onToggleNativeTaskbar) m_callbacks.onToggleNativeTaskbar();
        } else if (id == 301) {
            Launcher::Launch(L"ms-settings:sound");
        } else if (id == 302) {
            Launcher::Launch(L"ms-settings:apps-volume");
        } else if (id == 310) {
            Launcher::Launch(L"ms-settings:network-status");
        } else if (id == 311) {
            Launcher::Launch(L"ncpa.cpl");
        } else if (id == 320) {
            Launcher::Launch(L"ms-settings:bluetooth");
        } else if (id == 330) {
            Launcher::Launch(L"ms-settings:display");
        } else if (id == 331) {
            Launcher::Launch(L"ms-settings:nightlight");
        } else if (id == 340) {
            SystemAudio::SetPowerSaverEnabled(!m_battery.powerSaver);
            RefreshStatus();
        } else if (id == 341) {
            Launcher::Launch(L"ms-settings:powersleep");
        } else if (id == 350) {
            Launcher::Launch(L"%WINDIR%\\System32\\resmon.exe");
        } else if (id == 351) {
            Launcher::Launch(L"ms-settings:datausage");
        } else if (id == 360) {
            Launcher::Launch(L"ms-settings:dateandtime");
        } else if (id == 361) {
            Launcher::Launch(L"ms-settings:notifications");
        } else if (id == 362) {
            if (m_callbacks.onOpenPreferencesTab) m_callbacks.onOpenPreferencesTab(2);
            else if (m_callbacks.onOpenPreferences) m_callbacks.onOpenPreferences();
        } else if (id >= 10 && id <= 21) {
            if (m_callbacks.onToggleSystemItem) m_callbacks.onToggleSystemItem(kDefs[id - 10].key);
        } else if (id == 99) {
            if (m_callbacks.onResetSystemItems) m_callbacks.onResetSystemItems();
        }
    }, ContextMenuSource::MenuBar);
}

void MenuBarWindow::CancelTrayMenuRequest() {
    m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
    m_trayMenuRequest.Cancel();
    if (m_hwnd) KillTimer(m_hwnd, kTimerNativeTrayMenu);
}

void MenuBarWindow::RefreshTrayAsync(bool forceRefresh) {
    bool expected = false;
    auto busy = m_asyncBgBusy;
    if (!busy->compare_exchange_strong(expected, true)) return;
    try {
        const auto notify = TrayBridge::RefreshSignal(m_hwnd, kBgAppsReadyMsg, 0, m_trayLifetime);
        std::thread([mtx = m_asyncBgMutex, dest = m_asyncBgPending, busy, notify, forceRefresh] {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            bool updated = false;
            try {
                auto fresh = TrayBridge::EnumerateBackgroundApps(96, forceRefresh);
                std::lock_guard lock(*mtx);
                *dest = std::move(fresh);
                updated = true;
            } catch (...) {
                LOG(L"Tray bar refresh failed; retaining the previous list");
            }
            if (SUCCEEDED(hr)) CoUninitialize();
            busy->store(false);
            if (updated) notify();
        }).detach();
    } catch (...) {
        busy->store(false);
        LOG(L"Tray bar refresh could not start");
    }
}

void MenuBarWindow::ScheduleTrayRefresh() {
    if (!m_hwnd) return;
    // 阶梯式极速复查（120/280/550/1000/1600ms），兼顾秒退应用瞬间消失与慢退 Chromium/Electron 收尾，结束后零额外开销
    m_trayRefreshStage = 1;
    if (!SetTimer(m_hwnd, kTimerAfterTrayMenu, 120, nullptr)) RefreshTrayAsync(true);
}

void MenuBarWindow::ShowTrayFallback(const BackgroundTrayApp& bgCopy, int anchorX, int anchorY) {
    if (!m_enabled || m_fullscreenHidden || !m_contextMenu || m_contextMenu->IsVisible()) return;
    const auto notify = TrayBridge::RefreshSignal(m_hwnd, kBgAppsReadyMsg, 1, m_trayLifetime);
    const bool pinnedNow = IsTrayAppPinned(bgCopy.pinKey);
    std::vector<ContextMenuItem> fbItems;
    fbItems.push_back({1, L"打开 " + (bgCopy.name.empty() ? L"应用窗口" : bgCopy.name), true,
                       false, false, false});
    if (!bgCopy.exePath.empty()) {
        fbItems.push_back({2, L"打开程序所在文件夹", true, false, false, false});
    }
    if (!bgCopy.pinKey.empty()) {
        fbItems.push_back({3, pinnedNow ? L"取消固定到顶部菜单栏" : L"固定到顶部菜单栏", true,
                           pinnedNow, false, false});
    }
    fbItems.push_back(ContextMenuItem::Separator());
    fbItems.push_back({4, L"退出 " + (bgCopy.name.empty() ? L"此应用" : bgCopy.name), true,
                       false, true, false});
    m_contextMenu->Show(
        anchorX, anchorY, fbItems, m_theme, m_dpiScale,
        [this, bgCopy, notify, live = m_trayLifetime](int cmdId) {
            if (!live->load()) return;
            if (cmdId == 1) {
                if (!m_callbacks.onTryRestoreBackgroundApp ||
                    !m_callbacks.onTryRestoreBackgroundApp(bgCopy)) {
                    TrayBridge::ActivateOrLaunchBackgroundApp(bgCopy);
                }
            } else if (cmdId == 2 && !bgCopy.exePath.empty()) {
                Launcher::OpenFileLocation(bgCopy.exePath);
            } else if (cmdId == 3 && !bgCopy.pinKey.empty()) {
                if (m_callbacks.onTogglePinTrayApp) m_callbacks.onTogglePinTrayApp(bgCopy.pinKey);
            } else if (cmdId == 4) {
                TrayBridge::QuitBackgroundApp(bgCopy, notify);
            }
        },
        ContextMenuSource::MenuBar);
}

void MenuBarWindow::HandleItemClick(const BarHitItem& item, bool rightClick) {
    int anchorX = 0;
    int anchorY = 0;
    const int padPx = static_cast<int>(std::lround(4.0f * m_dpiScale));
    if (m_position == L"left") {
        anchorX = m_barLeftPx + m_widthPx + padPx;
        anchorY = m_barTopPx + static_cast<int>(std::lround((item.yDip + item.hDip * 0.5f) * m_dpiScale));
    } else if (m_position == L"right") {
        anchorX = m_barLeftPx - padPx;
        anchorY = m_barTopPx + static_cast<int>(std::lround((item.yDip + item.hDip * 0.5f) * m_dpiScale));
    } else {
        anchorX = m_barLeftPx + static_cast<int>(std::lround((item.xDip + item.wDip * 0.5f) * m_dpiScale));
        anchorY = m_barTopPx + m_heightPx + padPx;
    }

    switch (item.id) {
        case BarItemId::Logo:
            TrayBridge::DismissActiveNativeTrayPopup();
            ShowLogoMenu(anchorX, anchorY);
            break;
        case BarItemId::ActiveApp:
            TrayBridge::DismissActiveNativeTrayPopup();
            m_openDropdownItem = BarItemId::ActiveApp;
            ShowAppMenu(anchorX, anchorY);
            break;
        case BarItemId::WindowMenu:
            TrayBridge::DismissActiveNativeTrayPopup();
            m_openDropdownItem = BarItemId::WindowMenu;
            ShowWindowMenu(anchorX, anchorY);
            break;
        case BarItemId::GoMenu:
            TrayBridge::DismissActiveNativeTrayPopup();
            m_openDropdownItem = BarItemId::GoMenu;
            ShowGoMenu(anchorX, anchorY);
            break;
        case BarItemId::BgApp:
            if (item.bgIndex >= 0 && static_cast<size_t>(item.bgIndex) < m_bgApps.size()) {
                auto bgCopy = m_bgApps[item.bgIndex];
                bgCopy.origin = BackgroundTrayApp::Origin::Bar;
                TrayBridge::RecordUserTrayInteraction();
                ClearTrayAppAttentionByPinKey(bgCopy.pinKey);
                if (rightClick) {
                    if (m_trayMenuRequest.ForSameTarget(bgCopy)) break;
                    CancelTrayMenuRequest();
                    if (m_contextMenu && m_contextMenu->IsVisible()) m_contextMenu->Hide();
                    if (!m_enabled || m_fullscreenHidden) break;
                    if (!SetTimer(m_hwnd, kTimerNativeTrayMenu, 32, nullptr) ||
                        !m_trayMenuRequest.Start(m_hwnd, bgCopy, anchorX, anchorY)) {
                        CancelTrayMenuRequest();
                        ShowTrayFallback(bgCopy, anchorX, anchorY);
                        ScheduleTrayRefresh();
                    }
                    break;
                } else {
                    TrayBridge::DismissActiveNativeTrayPopup();
                    // Item 10（顶部 Finder 应用开合切换）：
                    // 1) 若最小化在程序坞中则走神奇沙漏恢复；
                    // 2) 若当前已处于前台可见态，再次点击直接收起最小化；若未打开或在后台则安全唤醒至前台！
                    const auto tap = m_trayClicks.Press(m_hwnd, kTimerTrayClick, bgCopy, m_pressStartPt);
                    if (tap == TrayBridge::TrayClicks::Result::Pending ||
                        tap == TrayBridge::TrayClicks::Result::Ignore) break;
                    bgCopy.trayInputAt = m_trayClicks.InputAt();
                    if (!m_callbacks.onTryRestoreBackgroundApp || !m_callbacks.onTryRestoreBackgroundApp(bgCopy)) {
                        TrayBridge::ToggleBackgroundApp(bgCopy, tap == TrayBridge::TrayClicks::Result::Double
                            ? TrayBridge::TrayGesture::Double : TrayBridge::TrayGesture::Single);
                    }
                }
            }
            break;
        case BarItemId::BgCollapse:
            if (!rightClick && !m_trayCollapsed && m_hiddenBgCount > 0 && m_callbacks.onOpenTrayDrawer) {
                m_callbacks.onOpenTrayDrawer(anchorX, anchorY);
                break;
            }
            m_trayCollapsed = !m_trayCollapsed;
            if (m_callbacks.onSetTrayCollapsed) m_callbacks.onSetTrayCollapsed(m_trayCollapsed);
            RebuildLayout();
            Redraw();
            break;
        case BarItemId::TrayQuick:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"tray_quick", L"更多后台应用按钮");
            } else if (m_callbacks.onOpenTrayDrawer) {
                m_callbacks.onOpenTrayDrawer(anchorX, anchorY);
            }
            break;
        case BarItemId::ExternalDrive:
            ShowExternalDriveMenu(anchorX, anchorY, rightClick);
            break;
        case BarItemId::NetSpeed:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"net_speed", L"实时网速");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::NetSpeed, anchorX, anchorY);
            }
            break;
        case BarItemId::Wifi:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"wifi", L"Wi-Fi");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Wifi, anchorX, anchorY);
            }
            break;
        case BarItemId::Bluetooth:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"bluetooth", L"蓝牙");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Bluetooth, anchorX, anchorY);
            }
            break;
        case BarItemId::Display:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"display", L"显示器亮度");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Display, anchorX, anchorY);
            }
            break;
        case BarItemId::Volume:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"volume", L"音量与静音");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Sound, anchorX, anchorY);
            }
            break;
        case BarItemId::Battery:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"battery", L"电池电量");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Battery, anchorX, anchorY);
            }
            break;
        case BarItemId::Search:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"search", L"Spotlight 搜索");
            } else if (m_callbacks.onToggleSpotlight) {
                m_callbacks.onToggleSpotlight();
            } else if (m_callbacks.onToggleLaunchpad) {
                m_callbacks.onToggleLaunchpad();
            }
            break;
        case BarItemId::InputMethod:
            TrayBridge::DismissActiveNativeTrayPopup();
            if (rightClick) {
                ShowInputMethodMenu(anchorX, anchorY);
            } else {
                const auto live = m_trayLifetime;
                ime_helper::ToggleLiveImeMode(m_lastImeUserHwnd, m_imeNativeMode);
                if (live->load()) RequestImeRefresh();
            }
            break;
        case BarItemId::ControlCenter:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"control_center", L"控制中心");
            } else if (m_callbacks.onOpenControlPanel) {
                m_callbacks.onOpenControlPanel(ControlPanelMode::Main, anchorX, anchorY);
            }
            break;
        case BarItemId::Clock:
            if (rightClick) {
                ShowSystemItemManageMenu(anchorX, anchorY, L"clock", L"日期与时间");
            } else if (m_callbacks.onToggleNotificationCenter) {
                m_callbacks.onToggleNotificationCenter();
            }
            break;
        default:
            break;
    }
}

LRESULT CALLBACK MenuBarWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MenuBarWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MenuBarWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MenuBarWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MenuBarWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_tempPassThrough) {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_CONTEXTMENU) return 0;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) m_dropStaleUntilPress = false;
    if (m_dropStaleUntilPress && (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP)) return 0;
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER:
            if (wParam == kTimerImeRefresh) {
                // KillTimer does not retract a message already queued.
                if (!m_imeRefreshAt || GetTickCount64() < m_imeRefreshAt) return 0;
                CancelImeRefresh();
                if (m_trayLifetime->load() && m_enabled && !m_fullscreenHidden &&
                    !perf_state::ShouldSkipBackgroundTick()) PollInputMethodFast();
                return 0;
            }
            if (wParam == kTimerNativeTrayMenu) {
                BackgroundTrayApp app;
                int x = 0, y = 0;
                const auto result = m_trayMenuRequest.Poll(m_bgApps, app, x, y);
                if (result == TrayBridge::NativeMenuRequest::Result::Waiting) return 0;
                KillTimer(hwnd, kTimerNativeTrayMenu);
                if (result == TrayBridge::NativeMenuRequest::Result::Fallback) ShowTrayFallback(app, x, y);
                if (result != TrayBridge::NativeMenuRequest::Result::Cancelled) ScheduleTrayRefresh();
                return 0;
            }
            if (wParam == kTimerTrayClick) {
                if (m_trayPress.armed && GetCapture() == hwnd) return 0;
                BackgroundTrayApp app;
                if (!m_enabled || m_fullscreenHidden || m_tempPassThrough) {
                    m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
                } else if (m_trayClicks.Poll(m_hwnd, kTimerTrayClick, m_bgApps, app)) {
                    app.origin = BackgroundTrayApp::Origin::Bar;
                    if (!m_callbacks.onTryRestoreBackgroundApp || !m_callbacks.onTryRestoreBackgroundApp(app))
                        TrayBridge::ToggleBackgroundApp(app);
                }
                return 0;
            }
            if (wParam == kTimerAfterTrayMenu) {
                KillTimer(hwnd, kTimerAfterTrayMenu);
                constexpr UINT kDelays[] = {0, 280, 550, 1000, 1600};
                if (m_trayRefreshStage >= 1 && m_trayRefreshStage < static_cast<int>(ARRAYSIZE(kDelays))) {
                    const UINT nextDelay = kDelays[m_trayRefreshStage++];
                    SetTimer(hwnd, kTimerAfterTrayMenu, nextDelay, nullptr);
                } else {
                    m_trayRefreshStage = 0;
                }
                RefreshTrayAsync(true);
                return 0;
            }
            if (wParam == kTimerClock) {
                if (!perf_state::ShouldSkipBackgroundTick()) {
                    RefreshStatus();
                }
            } else if (wParam == kTimerClockSeconds) {
                if (!perf_state::ShouldSkipBackgroundTick()) {
                    RefreshClockOnlyFast();
                }
            } else if (wParam == kTimerIme) {
                if (!perf_state::ShouldSkipBackgroundTick()) {
                    PollInputMethodFast();
                }
            } else if (wParam == kTimerNetSpeed) {
                if (!perf_state::ShouldSkipBackgroundTick()) {
                    PollNetworkSpeedFast();
                }
            } else if (wParam == kTimerAutoHide) {
                TickAutoHide();
            } else if (wParam == kTimerTrayBlink) {
                if (m_flashingPinKeys.empty()) {
                    KillTimer(hwnd, kTimerTrayBlink);
                    m_blinkPhaseOn = true;
                } else {
                    m_blinkPhaseOn = !m_blinkPhaseOn;
                    if (m_enabled && !m_fullscreenHidden) Redraw();
                }
            }
            return 0;

        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);

            if (m_pressedBgItemIdx >= 0) {
                POINT curPt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!(wParam & MK_LBUTTON) || GetCapture() != hwnd || !m_enabled ||
                    m_fullscreenHidden || !IsWindowVisible(hwnd) ||
                    m_barPress != BindBar(m_pressedBgItemIdx) || !ClientToScreen(hwnd, &curPt)) {
                    ++m_trayPressEpoch;
                    m_trayPress.Cancel();
                    m_pressedBgItemIdx = m_pressedHitIndex = -1;
                    m_pressedBgPinKey.clear();
                    if (GetCapture() == hwnd) ReleaseCapture();
                    return 0;
                }
                const float detachDistDip = IsVertical()
                    ? (std::fabs(static_cast<float>(curPt.x - m_pressStartPt.x)) / m_dpiScale)
                    : (static_cast<float>(curPt.y - m_pressStartPt.y) / m_dpiScale);
                const ULONGLONG holdMs = GetTickCount64() - m_pressStartMs;
                // UX-22：要求按住 >= 220ms 且明显拖出 > 44 DIP 才执行“拖出取消固定”，
                // 彻底杜绝点击顶栏图标后手顺势往下移 24px 就静默取消固定或误把整排未固定图标全折叠！
                if (holdMs >= 220ULL && detachDistDip > 44.0f && !m_bgDragDetached) {
                    const std::wstring pinKey = m_pressedBgPinKey;
                    const int row = m_pressedBgItemIdx;
                    const int appIndex = static_cast<size_t>(row) < m_items.size() ? m_items[row].bgIndex : -1;
                    if (GetCapture() == hwnd && !pinKey.empty() && IsTrayAppPinned(pinKey) &&
                        appIndex >= 0 && m_items[row].id == BarItemId::BgApp &&
                        static_cast<size_t>(appIndex) < m_bgApps.size() &&
                        m_trayPress.Matches(false, 1, &m_bgApps[appIndex])) {
                        const auto press = std::exchange(m_trayPress, {});
                        const auto binding = std::exchange(m_barPress, {});
                        const auto epoch = ++m_trayPressEpoch;
                        m_bgDragDetached = true;
                        m_pressedBgItemIdx = m_pressedHitIndex = -1;
                        m_pressedBgPinKey.clear();
                        m_releasingTrayCapture = true;
                        ReleaseCapture();
                        m_releasingTrayCapture = false;
                        if (epoch != m_trayPressEpoch || GetCapture() || !m_enabled ||
                            m_fullscreenHidden || !IsWindowVisible(hwnd) || m_tempPassThrough ||
                            binding != BindBar(row) || !IsTrayAppPinned(pinKey)) return 0;
                        const int live = m_items[row].bgIndex;
                        if (live < 0 || static_cast<size_t>(live) >= m_bgApps.size() ||
                            !press.Matches(false, 1, &m_bgApps[live])) return 0;
                        if (m_callbacks.onTogglePinTrayApp) m_callbacks.onTogglePinTrayApp(pinKey);
                        return 0;
                    }
                }
            }

            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            if (hit != m_hoverIndex) {
                m_hoverIndex = hit;
                Redraw();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (GetCapture() != hwnd) m_trayPress.Cancel();
            if (m_hoverIndex != -1 || m_pressedHitIndex != -1) {
                m_hoverIndex = -1;
                m_pressedHitIndex = -1;
                Redraw();
            }
            return 0;

        case WM_CANCELMODE:
        case WM_CAPTURECHANGED:
            if (msg == WM_CAPTURECHANGED && m_releasingTrayCapture) return 0;
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            CancelTrayMenuRequest();
            m_bgDragDetached = false;
            m_pressedBgItemIdx = -1;
            m_pressedHitIndex = -1;
            m_pressedBgPinKey.clear();
            Redraw();
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        case WM_RBUTTONDOWN: {
            if (!m_enabled || m_fullscreenHidden || !IsWindowVisible(hwnd)) {
                ++m_trayPressEpoch;
                m_trayPress.Cancel();
                return 0;
            }
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            ++m_trayPressEpoch;
            const bool tray = hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                              m_items[hit].id == BarItemId::BgApp;
            const int appIndex = tray ? m_items[hit].bgIndex : -1;
            const auto* picked = appIndex >= 0 && static_cast<size_t>(appIndex) < m_bgApps.size()
                                     ? &m_bgApps[appIndex] : nullptr;
            m_barPress = BindBar(hit);
            m_trayPress.Bind(msg == WM_RBUTTONDOWN, tray ? 1 : 2, picked);
            if (!picked || !m_trayMenuRequest.ForSameTarget(*picked)) CancelTrayMenuRequest();
            SetCapture(hwnd);
            if (hit != m_pressedHitIndex) {
                m_pressedHitIndex = hit;
                Redraw();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            m_trayClicks.CaptureDown();
            if (!m_enabled || m_fullscreenHidden || !IsWindowVisible(hwnd)) {
                ++m_trayPressEpoch;
                m_trayPress.Cancel();
                return 0;
            }
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            m_trayMenuRequest.Cancel();
            KillTimer(m_hwnd, kTimerNativeTrayMenu);
            ++m_trayPressEpoch;
            const bool tray = hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                              m_items[hit].id == BarItemId::BgApp;
            if (!tray) m_trayClicks.Cancel(m_hwnd, kTimerTrayClick);
            const int appIndex = tray ? m_items[hit].bgIndex : -1;
            const auto* picked = appIndex >= 0 && static_cast<size_t>(appIndex) < m_bgApps.size()
                                     ? &m_bgApps[appIndex] : nullptr;
            m_barPress = BindBar(hit);
            m_trayPress.Bind(msg == WM_RBUTTONDOWN, tray ? 1 : 2, picked);
            m_bgDragDetached = false;
            m_pressedBgItemIdx = -1;
            m_pressedBgPinKey.clear();
            m_suppressNextClickUp = false;

            // Item 10：点击已展开的顶部 Finder 下拉菜单按钮时立即将其收起（切换态，不在松开鼠标时重开）
            if (hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                m_contextMenu && m_contextMenu->IsVisibleFor(ContextMenuSource::MenuBar) &&
                m_openDropdownItem != BarItemId::None && m_items[hit].id == m_openDropdownItem) {
                m_contextMenu->Hide();
                m_openDropdownItem = BarItemId::None;
                m_suppressNextClickUp = true;
                m_pressedHitIndex = -1;
                Redraw();
                return 0;
            }
            if (!m_contextMenu || !m_contextMenu->IsVisibleFor(ContextMenuSource::MenuBar)) {
                m_openDropdownItem = BarItemId::None;
            }
            m_pressedHitIndex = hit;
            const auto pressEpoch = m_trayPressEpoch;
            Redraw();
            if (pressEpoch != m_trayPressEpoch) return 0;
            if (!m_trayPress.armed || m_barPress != BindBar(hit)) {
                m_trayPress.Cancel();
                return 0;
            }

            if (hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                m_items[hit].id == BarItemId::BgApp && m_items[hit].bgIndex >= 0 &&
                static_cast<size_t>(m_items[hit].bgIndex) < m_bgApps.size()) {
                const auto& selected = m_bgApps[m_items[hit].bgIndex];
                if (!m_trayPress.Matches(false, 1, &selected)) return 0;
                m_pressStartPt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (!ClientToScreen(hwnd, &m_pressStartPt)) {
                    m_trayPress.Cancel();
                    return 0;
                }
                m_pressedBgItemIdx = hit;
                m_pressedBgPinKey = selected.pinKey;
                m_pressStartMs = GetTickCount64();
                SetCapture(hwnd);
                if (pressEpoch != m_trayPressEpoch) return 0;
                if (GetCapture() != hwnd) {
                    m_trayPress.Cancel();
                    m_pressedBgItemIdx = -1;
                    m_pressedBgPinKey.clear();
                } else if (m_barPress == BindBar(hit) && appIndex >= 0 &&
                           static_cast<size_t>(appIndex) < m_bgApps.size()) {
                    m_trayClicks.ObserveDown(hwnd, kTimerTrayClick, m_trayPress, &m_bgApps[appIndex]);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP:
        case WM_RBUTTONUP: {
            const auto binding = std::exchange(m_barPress, {});
            const auto press = std::exchange(m_trayPress, {});
            const auto epoch = m_trayPressEpoch;
            const bool captured = GetCapture() == hwnd;
            const bool wasDetached = m_bgDragDetached;
            const bool suppressed = m_suppressNextClickUp;
            if (captured) {
                m_releasingTrayCapture = true;
                ReleaseCapture();
                m_releasingTrayCapture = false;
                if (epoch != m_trayPressEpoch) return 0;
            }
            m_suppressNextClickUp = false;
            m_bgDragDetached = false;
            m_pressedBgItemIdx = -1;
            m_pressedHitIndex = -1;
            m_pressedBgPinKey.clear();
            Redraw();
            // A capture release or redraw can reenter while the selection overlay opens.
            if (m_tempPassThrough || m_dropStaleUntilPress || epoch != m_trayPressEpoch) return 0;
            if ((wasDetached || suppressed) && msg == WM_LBUTTONUP) return 0;

            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
            const int hit = HitTest(dipX, dipY);
            const bool tray = hit >= 0 && static_cast<size_t>(hit) < m_items.size() &&
                              m_items[hit].id == BarItemId::BgApp;
            if (!press.armed || !m_enabled || m_fullscreenHidden || !IsWindowVisible(hwnd) ||
                epoch != m_trayPressEpoch || binding != BindBar(hit)) return 0;
            if (press.part == 1 || tray) {
                if (!tray || (!captured && msg == WM_LBUTTONUP)) return 0;
                const int app = m_items[hit].bgIndex;
                if (app < 0 || static_cast<size_t>(app) >= m_bgApps.size() ||
                    !press.Matches(msg == WM_RBUTTONUP, 1, &m_bgApps[app])) return 0;
            } else if (!press.Matches(msg == WM_RBUTTONUP, 2, nullptr)) {
                return 0;
            }
            if (hit >= 0 && static_cast<size_t>(hit) < m_items.size()) {
                const BarHitItem itemCopy = m_items[hit];
                HandleItemClick(itemCopy, msg == WM_RBUTTONUP);
            } else if (msg == WM_RBUTTONUP && m_contextMenu) {
                const int padPx = static_cast<int>(std::lround(4.0f * m_dpiScale));
                const int ax = (m_position == L"left")
                                   ? (m_barLeftPx + m_widthPx + padPx)
                                   : ((m_position == L"right") ? (m_barLeftPx - padPx)
                                                               : (m_barLeftPx + GET_X_LPARAM(lParam)));
                const int ay = IsVertical()
                                   ? (m_barTopPx + GET_Y_LPARAM(lParam))
                                   : (m_barTopPx + m_heightPx + padPx);
                const bool hideOnMax = m_callbacks.isHideOnMaximized && m_callbacks.isHideOnMaximized();
                const bool dockHideOnMax =
                    m_callbacks.isDockHideOnMaximized && m_callbacks.isDockHideOnMaximized();
                std::vector<ContextMenuItem> barMenu = {
                    {10, L"外观：智能跟随全屏/最大化页面顶色（桌面全透）", true, m_barStyle == L"adaptive", false,
                     false},
                    {11, L"外观：始终完全透明（无底条）", true, m_barStyle == L"transparent", false, false},
                    {12, L"外观：经典可调毛玻璃底条（1% 级丝滑调节）", true, m_barStyle == L"glass", false, false},
                    ContextMenuItem::Separator(),
                    {30, L"停靠位置：固定在屏幕顶部", true, m_position == L"top", false, false},
                    {31, L"停靠位置：固定在屏幕左侧", true, m_position == L"left", false, false},
                    {32, L"停靠位置：固定在屏幕右侧", true, m_position == L"right", false, false},
                    ContextMenuItem::Separator(),
                    {40, L"栏体大小：紧凑 (85%)", true, std::fabs(m_sizeScale - 0.85f) < 0.04f, false, false},
                    {41, L"栏体大小：标准 (100%)", true, std::fabs(m_sizeScale - 1.00f) < 0.04f, false, false},
                    {42, L"栏体大小：舒适 (115%)", true, std::fabs(m_sizeScale - 1.15f) < 0.04f, false, false},
                    {43, L"栏体大小：大号 (130%)", true, std::fabs(m_sizeScale - 1.30f) < 0.04f, false, false},
                    ContextMenuItem::Separator(),
                    {5, L"菜单栏自动隐藏（触边滑出）", true, m_autoHide, false, false},
                    {8, L"窗口最大化时仅隐藏 Dock（保留顶部菜单栏）", true, dockHideOnMax, false, false},
                    {7, L"窗口最大化时同时隐藏菜单栏与 Dock", true, hideOnMax, false, false},
                    {2, m_trayCollapsed ? L"展开后台应用托盘图标" : L"折叠后台应用托盘图标", true, false,
                     false, false},
                    {6, L"自定义隐藏 / 恢复系统状态图标…", true, false, false, false},
                    {1, L"关闭 Finder 菜单栏（可在 Dock 右键恢复）", true, false, false, false},
                    ContextMenuItem::Separator(),
                    {3, L"菜单栏详细外观、大小与透明度设置…", true, false, false, false},
                    {4, L"MacDock 偏好设置…", true, false, false, false},
                };
                m_contextMenu->Show(ax, ay, barMenu, m_theme, m_dpiScale,
                                    [this, ax, ay, hideOnMax, dockHideOnMax](int id) {
                    if (id == 10 || id == 11 || id == 12) {
                        const std::wstring st =
                            (id == 11) ? L"transparent" : (id == 12 ? L"glass" : L"adaptive");
                        SetBarStyle(st);
                        if (m_callbacks.onSetBarStyle) m_callbacks.onSetBarStyle(st);
                    } else if (id == 30 || id == 31 || id == 32) {
                        const std::wstring pos = (id == 31) ? L"left" : (id == 32 ? L"right" : L"top");
                        SetPosition(pos);
                        if (m_callbacks.onSetPosition) m_callbacks.onSetPosition(pos);
                    } else if (id >= 40 && id <= 43) {
                        static constexpr float kScales[] = {0.85f, 1.00f, 1.15f, 1.30f};
                        const float sc = kScales[id - 40];
                        SetScale(sc);
                        if (m_callbacks.onSetScale) m_callbacks.onSetScale(sc);
                    } else if (id == 5) {
                        if (m_callbacks.onSetAutoHide) m_callbacks.onSetAutoHide(!m_autoHide);
                    } else if (id == 8) {
                        if (m_callbacks.onSetDockHideOnMaximized) {
                            m_callbacks.onSetDockHideOnMaximized(!dockHideOnMax);
                        }
                    } else if (id == 7) {
                        if (m_callbacks.onSetHideOnMaximized) m_callbacks.onSetHideOnMaximized(!hideOnMax);
                    } else if (id == 6) {
                        ShowSystemItemManageMenu(ax, ay);
                    } else if (id == 1 && m_callbacks.onHideMenuBar) m_callbacks.onHideMenuBar();
                    else if (id == 2) {
                        m_trayCollapsed = !m_trayCollapsed;
                        if (m_callbacks.onSetTrayCollapsed) m_callbacks.onSetTrayCollapsed(m_trayCollapsed);
                        RebuildLayout();
                        Redraw();
                    } else if (id == 3) {
                        if (m_callbacks.onOpenPreferencesTab) m_callbacks.onOpenPreferencesTab(2);
                        else if (m_callbacks.onOpenPreferences) m_callbacks.onOpenPreferences();
                    } else if (id == 4 && m_callbacks.onOpenPreferences) {
                        m_callbacks.onOpenPreferences();
                    }
                }, ContextMenuSource::MenuBar);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            const int hit = HitTest(static_cast<float>(pt.x) / m_dpiScale,
                                    static_cast<float>(pt.y) / m_dpiScale);
            if (hit >= 0 && static_cast<size_t>(hit) < m_items.size()) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                if (m_items[hit].id == BarItemId::Volume) {
                    SystemAudio::AdjustVolume(delta > 0 ? 0.05f : -0.05f);
                    float vol = m_volumeLevel;
                    bool muted = m_volumeMuted;
                    if (SystemAudio::GetVolume(vol, muted)) {
                        SyncVolumeState(vol, muted);
                    }
                } else if (m_items[hit].id == BarItemId::Display) {
                    float bri = 0.8f;
                    if (SystemControl::QueryHardwareBrightness(m_monitor, bri)) {
                        SystemControl::SetHardwareBrightness(m_monitor, bri + (delta > 0 ? 0.05f : -0.05f));
                    }
                }
            }
            return 0;
        }

        case WM_SHOWWINDOW:
            if (!wParam) {
                CancelImeRefresh();
                ++m_trayPressEpoch;
                m_trayPress.Cancel();
                CancelTrayMenuRequest();
            }
            break;
        case WM_NCDESTROY:
            m_trayLifetime->store(false);
            CancelImeRefresh();
            m_trayPress.Cancel();
            CancelTrayMenuRequest();
            KillTimer(hwnd, kTimerAfterTrayMenu);
            m_asyncNetwork.Stop();
            m_asyncDrives.Stop();
            break;

        case WM_DEVICECHANGE:
            if (m_enabled && (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE ||
                              wParam == DBT_DEVNODES_CHANGED)) {
                RefreshExternalDrivesAsync();
            }
            return TRUE;

        case WM_DPICHANGED: {
            ++m_trayPressEpoch;
            m_trayPress.Cancel();
            CancelTrayMenuRequest();
            const float newDpi = std::max(1.0f, static_cast<float>(HIWORD(wParam)) / 96.0f);
            if (m_enabled && std::fabs(newDpi - m_dpiScale) > 0.01f) {
                std::vector<std::wstring> hiddenVec(m_hiddenSystemItems.begin(), m_hiddenSystemItems.end());
                Configure(m_enabled, m_reserveTop, m_monitor, newDpi, m_theme, m_trayCollapsed, m_pinnedTrayApps,
                          m_barOpacity, m_autoHide, m_barStyle, hiddenVec, m_sizeScale, m_position);
            }
            return 0;
        }

        case WM_DWMCOMPOSITIONCHANGED:
            if (m_enabled) {
                m_glass.ReapplyWindowBlurAccent();
                RefreshAdaptiveColor(true);
            }
            return 0;

        case WM_SETTINGCHANGE:
            if (m_enabled && workarea_logic::IsThemeSettingChange(wParam, lParam)) {
                m_glass.ReapplyWindowBlurAccent();
                RefreshAdaptiveColor(true);
            } else if (m_enabled && wParam == SPI_SETWORKAREA && m_reserveTop && !EffectiveAutoHide() &&
                       !m_fullscreenHidden) {
                const uint64_t nowMs = GetTickCount64();
                if (workarea_logic::ShouldProcessAppBarPosChanged(m_appBarRegistered, m_inAppBarUpdate,
                                                                   m_fullscreenHidden, nowMs,
                                                                   m_lastAppBarCallbackMs, 650)) {
                    m_lastAppBarCallbackMs = nowMs;
                    RegisterTopAppBar();
                }
            }
            return 0;

        default:
            if (msg == kAdaptiveColorReadyMsg) {
                AdaptiveSampleResult res{};
                {
                    std::lock_guard<std::mutex> lk(*m_asyncColorMutex);
                    res = *m_asyncColorPending;
                    m_asyncColorPending->valid = false;
                }
                if (m_enabled && !m_fullscreenHidden && res.valid &&
                    res.gen == m_asyncColorGen->load(std::memory_order_acquire)) {
                    ApplyAdaptiveVisualState(res.wantBlur, res.wantTint, res.wantDark, res.hideScrim, res.forceRedraw);
                }
                if (m_adaptiveColorRetryPending) {
                    m_adaptiveColorRetryPending = false;
                    m_lastAdaptiveSampleMs = 0;
                    RefreshAdaptiveColor(false);
                }
                return 0;
            }
            if (msg == kExternalDrivesReadyMsg) {
                if (wParam == 1) {
                    if (m_enabled && !m_fullscreenHidden && IsWindowVisible(hwnd)) {
                        RefreshExternalDrivesAsync();
                    }
                    return 0;
                }
                auto pending = m_asyncDrives.Take();
                if (!pending) return 0;
                auto& fresh = *pending;
                bool drvChanged = (fresh.size() != m_externalDrives.size());
                if (!drvChanged) {
                    for (size_t i = 0; i < fresh.size(); ++i) {
                        if (fresh[i].driveLetter != m_externalDrives[i].driveLetter ||
                            fresh[i].volumeLabel != m_externalDrives[i].volumeLabel ||
                            fresh[i].totalBytes != m_externalDrives[i].totalBytes) {
                            drvChanged = true;
                            break;
                        }
                    }
                }
                m_externalDrives = std::move(fresh);
                if (m_enabled && drvChanged) {
                    RebuildLayout();
                    Redraw();
                }
                return 0;
            }
            if (msg == kNetworkReadyMsg) {
                auto pending = m_asyncNetwork.Take();
                if (!pending) return 0;
                const auto old = network_route::BarIcon(m_netStatus);
                m_netStatus = std::move(*pending);
                const auto icon = network_route::BarIcon(m_netStatus);
                if (m_enabled && !m_fullscreenHidden &&
                    (icon.kind != old.kind || icon.disconnected != old.disconnected || icon.bars != old.bars)) {
                    Redraw();
                }
                return 0;
            }
            if (msg == kBgAppsReadyMsg) {
                if (!m_trayLifetime->load()) return 0;
                std::vector<BackgroundTrayApp> fresh;
                if (wParam == 1) {
                    // QuitBackgroundApp 已更新缓存快照（且先行剔除已退出槽位），直接零延迟上屏！
                    fresh = TrayBridge::GetCachedBackgroundApps();
                    ScheduleTrayRefresh();
                } else {
                    std::lock_guard<std::mutex> lk(*m_asyncBgMutex);
                    fresh = *m_asyncBgPending;
                }
                bool bgChanged = (fresh.size() != m_bgApps.size());
                if (!bgChanged) {
                    for (size_t i = 0; i < fresh.size(); ++i) {
                        if (fresh[i].pinKey != m_bgApps[i].pinKey ||
                            fresh[i].name != m_bgApps[i].name ||
                            fresh[i].exePath != m_bgApps[i].exePath ||
                            fresh[i].mainHwnd != m_bgApps[i].mainHwnd ||
                            fresh[i].iconRevision != m_bgApps[i].iconRevision ||
                            fresh[i].proxyActive != m_bgApps[i].proxyActive) {
                            bgChanged = true;
                            break;
                        }
                    }
                }
                m_bgApps = std::move(fresh);
                m_trayMenuRequest.ObserveRows(m_bgApps);
                if (m_enabled && bgChanged) {
                    // 增量修剪已失效图标纹理与深色检测缓存，严禁全表清空重传未变图标
                    std::unordered_set<std::wstring> activeBaseKeys;
                    activeBaseKeys.reserve(m_bgApps.size());
                    for (const auto& a : m_bgApps) {
                        activeBaseKeys.insert(a.pinKey + L"|" + a.exePath + L"|" + std::to_wstring(a.iconRevision));
                    }
                    for (auto it = m_bgIconGpuCache.begin(); it != m_bgIconGpuCache.end();) {
                        const size_t sep = it->first.rfind(L'|');
                        const std::wstring base = (sep != std::wstring::npos) ? it->first.substr(0, sep) : it->first;
                        if (activeBaseKeys.count(base) == 0) it = m_bgIconGpuCache.erase(it);
                        else ++it;
                    }
                    for (auto it = m_bgIconDarkCache.begin(); it != m_bgIconDarkCache.end();) {
                        if (activeBaseKeys.count(it->first) == 0) it = m_bgIconDarkCache.erase(it);
                        else ++it;
                    }
                    RebuildLayout();
                    Redraw();
                }
                return 0;
            }
            if (msg == kTopAppBarCallbackMsg && wParam == ABN_POSCHANGED) {
                const uint64_t nowMs = GetTickCount64();
                if (workarea_logic::ShouldProcessAppBarPosChanged(m_appBarRegistered, m_inAppBarUpdate,
                                                                   m_fullscreenHidden, nowMs,
                                                                   m_lastAppBarCallbackMs)) {
                    m_lastAppBarCallbackMs = nowMs;
                    RegisterTopAppBar();
                }
                return 0;
            }
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
