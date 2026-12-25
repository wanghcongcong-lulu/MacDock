// Internal candidate only. A real MacDock.exe entry path with the production
// renderer and DockWindow::Step, isolated from the interactive window desktop.
// No live configuration, Shell integration, OS hooks, external services or
// network. Stress mode exercises only a newly created, empty profile.
// All application targets, cursors and displayed items are synthetic.
#include "pch.h"
#include "core/FixtureBoundary.h"
#include "dock/DockWindow.h"
#include "app/ConfigFile.h"
#include "app/ConfigLock.h"
#include "OfflineFixture.h"
#include "render/LiquidGlass.h"
#include <filesystem>
#include "shell/ActivationClick.h"
#include "core/StringUtil.h"
#include <psapi.h>
#include <cstdio>
#include <cstdarg>

namespace {
HANDLE output = INVALID_HANDLE_VALUE;
void Emit(const char* format, ...) {
    char line[1024]{};
    va_list args;
    va_start(args, format);
    int n = _vsnprintf_s(line, sizeof(line) - 2, _TRUNCATE, format, args);
    va_end(args);
    if (n < 0) return;
    line[n++] = '\n';
    DWORD bytes{};
    WriteFile(output, line, static_cast<DWORD>(n), &bytes, nullptr);
}
bool PrivateDesktop(HDESK desktop) {
    BOOL input = TRUE;
    DWORD needed{};
    return desktop && GetUserObjectInformationW(desktop, UOI_IO, &input, sizeof(input), &needed) && !input;
}
bool NamedPrivateDesktop(HDESK desktop,const std::wstring& tag) {
    WCHAR name[96]{};
    DWORD bytes=0;
    return PrivateDesktop(desktop) && GetUserObjectInformationW(desktop,UOI_NAME,name,sizeof(name),&bytes) &&
           bytes<=sizeof(name) && tag==name;
}
struct NativeWindows {
    HWND render{}, input{}, target{};
    HINSTANCE registered{};
    unsigned lowerDown{}, lowerUp{};
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) {
            auto* self = reinterpret_cast<NativeWindows*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self && self->target == hwnd) {
                if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) ++self->lowerDown;
                else ++self->lowerUp;
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    bool Close() {
        bool ok=true;
        for(auto* w:{&input,&render,&target}) {
            if (!*w) continue;
            if (!DestroyWindow(*w)) ok=false;
            else *w=nullptr;
        }
        if (registered) {
            if (UnregisterClassW(L"MacDock.Internal.Verify",registered)) registered=nullptr;
            else ok=false;
        }
        return ok;
    }
    ~NativeWindows() { Close(); }
    void Init(HINSTANCE instance) {
        if (!PrivateDesktop(GetThreadDesktop(GetCurrentThreadId()))) winrt::throw_hresult(E_ACCESSDENIED);
        constexpr auto tools = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED;
        WNDCLASSEXW type{sizeof(type)};
        type.hInstance = instance;
        type.lpszClassName = L"MacDock.Internal.Verify";
        type.lpfnWndProc = Proc;
        if (!RegisterClassExW(&type)) winrt::throw_last_error();
        registered=instance;
        auto make = [&](DWORD ex, int x, int y, int width, int height) {
            auto w = CreateWindowExW(ex, type.lpszClassName, L"MD417", WS_POPUP,
                                     x,y,width,height,nullptr,nullptr,instance,nullptr);
            if (!w) winrt::throw_last_error();
            return w;
        };
        target = make(WS_EX_TOOLWINDOW, 10,10,240,120);
        render = make(tools | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT, 0,780,1920,300);
        input = make(tools,0,900,1920,180);
        if (!SetLayeredWindowAttributes(input, 0, 1, LWA_ALPHA)) winrt::throw_last_error();
        SetWindowLongPtrW(target, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        if (GetWindowLongPtrW(target, GWLP_USERDATA) != reinterpret_cast<LONG_PTR>(this))
            winrt::throw_hresult(E_FAIL);
        ShowWindow(target, SW_SHOWNOACTIVATE);
        SetActiveWindow(target);
        SetFocus(target); // thread-local target on this isolated desktop only
    }
};
ULONGLONG Ticks(FILETIME t) { return (static_cast<ULONGLONG>(t.dwHighDateTime)<<32) | t.dwLowDateTime; }
void Report(ULONGLONG ms, const char* phase, unsigned cycles, unsigned frames) {
    HANDLE self = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    DWORD handles{};
    FILETIME created{}, ended{}, kernel{}, user{};
    if (!GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) ||
        !GetProcessHandleCount(self,&handles) || !GetProcessTimes(self,&created,&ended,&kernel,&user)) {
        winrt::throw_last_error();
    }
    Emit("sample,%llu,%s,%u,%u,%llu,%llu,%lu,%lu,%lu,%llu", ms, phase, cycles, frames,
         static_cast<unsigned long long>(memory.PrivateUsage), static_cast<unsigned long long>(memory.WorkingSetSize),
         handles, GetGuiResources(self,GR_GDIOBJECTS), GetGuiResources(self,GR_USEROBJECTS),
         Ticks(kernel) + Ticks(user));
}
bool Pump() {
    MSG msg{};
    for (int n=0; n<100 && PeekMessageW(&msg,nullptr,0,0,PM_REMOVE); ++n) {
        if (msg.message == WM_QUIT) return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}
}  // namespace

struct MacDockOfflineProbe {
    DockWindow& dock;
    NativeWindows& native;
    unsigned frames{}, cycles{}, hits{}, focusOK{}, orderOK{}, hideOK{}, settleOK{};
    uint64_t maxStepUs{}, totalStepUs{};
    ULONGLONG start{};
    LARGE_INTEGER frequency{};
    void CheckInert() const {
        if (!dock.m_internalProbe || !dock.m_mediaSession.IsOffline() ||
            !dock.m_notificationFeed.IsOffline() || MediaSession::DefaultStarts() ||
            NotificationFeed::DefaultStarts()) winrt::throw_hresult(E_ACCESSDENIED);
        Emit("offline_preconstructed=1 media_inert=1 feed_inert=1 input=synthetic");
    }
    void Setup(HINSTANCE h) {
        dock.m_hInst = h;
        dock.m_inputHwnd = native.input;
        dock.m_renderHwnd = native.render;
        dock.m_monitor = MonitorFromPoint(POINT{0,0}, MONITOR_DEFAULTTOPRIMARY);
        dock.m_config.dockPosition = L"bottom";
        dock.m_config.taskbarMode = L"keep";
        dock.m_config.dockReserveWorkArea = false;
        dock.m_config.enableWindowPreview = false;
        dock.m_config.enableTooltip = false;
        dock.m_config.useAppleFont = false;
        dock.m_config.syncSystemAppleFont = false;
        dock.m_config.hideRevealDelayMs = 0;
        dock.m_theme = Theme::Dark(true);
        Emit("phase=graphics");
        dock.m_gfx.Create();
        Emit("phase=composition");
        dock.m_comp.Initialize(native.render,dock.m_gfx);
        const auto& c = dock.m_comp.GetCompositor();
        dock.m_dockStage = c.CreateContainerVisual();
        dock.m_plate.Initialize(dock.m_comp);
        dock.m_reflectionsLayer = c.CreateContainerVisual();
        dock.m_reflectionClipGeo = c.CreateRoundedRectangleGeometry();
        dock.m_reflectionsLayer.Clip(c.CreateGeometricClip(dock.m_reflectionClipGeo));
        dock.m_itemsLayer = c.CreateContainerVisual();
        dock.m_dragLayer = c.CreateContainerVisual();
        const auto theme = dock.m_theme.ResolveDockStyle(dock.m_config.dockTheme,
                                dock.m_config.dockTintStyle,dock.m_config.glassOpacity);
        dock.m_effects.Initialize(dock.m_comp,2.0f,theme);
        dock.m_effects.SetIndicatorStyle(dock.m_config.indicatorStyle);
        dock.m_tooltip.Initialize(dock.m_comp,dock.m_gfx,dock.m_plate.HostBackdrop(),
                                  dock.m_plate.BackdropSupported(), &dock.m_theme);
        dock.m_dockStage.Children().InsertAtTop(dock.m_plate.Root());
        dock.m_dockStage.Children().InsertAtTop(dock.m_reflectionsLayer);
        dock.m_dockStage.Children().InsertAtTop(dock.m_itemsLayer);
        dock.m_dockStage.Children().InsertAtTop(dock.m_dragLayer);
        dock.m_comp.Root().Children().InsertAtTop(dock.m_dockStage);
        dock.m_comp.Root().Children().InsertAtTop(dock.m_effects.Root());
        dock.m_comp.Root().Children().InsertAtTop(dock.m_tooltip.Root());
        Emit("phase=surfaces");
        for (int i=0;i<8;++i) {
            DockItemConfig cfg;
            cfg.name = L"sample" + std::to_wstring(i);
            IconBitmap icon;
            icon.width = icon.height = 64;
            icon.bgra.resize(64 * 64 * 4);
            for (size_t n=0;n<icon.bgra.size(); n+=4) {
                icon.bgra[n] = static_cast<uint8_t>(30+i*24);
                icon.bgra[n+1] = 155;
                icon.bgra[n+2] = 224;
                icon.bgra[n+3] = 255;
            }
            dock.m_items.push_back(dock.CreateIconEntry(DockSlotKind::Stack, cfg, std::move(icon)));
        }
        dock.ReconcileVisualTree();
        QueryPerformanceFrequency(&frequency);
        Resize(1.0f);
        ShowWindow(native.render, SW_SHOWNOACTIVATE);
        ShowWindow(native.input, SW_SHOWNOACTIVATE);
        Frame();
        Emit("phase=first_frame windows=3 native_items=%zu inactive_desktop=%d",
             dock.m_layout.items.size(), PrivateDesktop(GetThreadDesktop(GetCurrentThreadId())));
    }
    void Resize(float scale, int screenW = 1920, int screenH = 1080) {
        dock.m_dpiScale = scale;
        dock.m_windowHeightPx = static_cast<int>(std::lround(220.f*scale));
        dock.m_windowWidthPx = screenW;
        dock.m_windowLeftPx = 0;
        dock.m_windowTopPx = screenH - dock.m_windowHeightPx;
        dock.m_containerDipH = 220.f;
        dock.m_containerDipW = static_cast<float>(screenW) / scale;
        dock.m_monitorLeftPx = dock.m_monitorTopPx = 0;
        dock.m_monitorRightPx = screenW;
        dock.m_monitorBottomPx = screenH;
        dock.RebuildPlate();
        dock.m_dockForceLayoutPass = true;
        dock.m_lastInputRectPx = {};
        if (!SetWindowPos(native.render, HWND_TOPMOST,0,dock.m_windowTopPx,screenW,dock.m_windowHeightPx,
                          SWP_NOACTIVATE)) winrt::throw_last_error();
    }
    bool Frame() {
        if (!Pump() || dock.m_comp.DeviceLost()) winrt::throw_hresult(E_FAIL);
        LARGE_INTEGER a{}, b{};
        QueryPerformanceCounter(&a);
        const bool active = dock.Step(1.f/60.f);
        QueryPerformanceCounter(&b);
        const auto us = static_cast<uint64_t>((b.QuadPart-a.QuadPart)*1000000/frequency.QuadPart);
        maxStepUs = std::max(maxStepUs,us);
        totalStepUs += us;
        ++frames;
        return active;
    }
    POINT Center(size_t index) {
        if (index >= dock.m_layout.items.size()) winrt::throw_hresult(E_BOUNDS);
        const auto& l = dock.m_layout.items[index];
        return POINT{dock.m_windowLeftPx + static_cast<LONG>(std::lround(l.centerX*dock.m_dpiScale)),
                     dock.m_windowTopPx + static_cast<LONG>(std::lround(l.centerY*dock.m_dpiScale))};
    }
    void SendPoint(UINT msg, POINT p) {
        dock.m_probeCursor = p;
        if (msg == WM_LBUTTONDOWN) dock.m_probeButtonDown = true;
        else if (msg == WM_LBUTTONUP) dock.m_probeButtonDown = false;
        if (!ScreenToClient(native.input, &p)) winrt::throw_last_error();
        // Direct call into our own production handler. No simulated system input.
        dock.HandleInputMessage(native.input, msg, msg == WM_MOUSEMOVE ? 0x7E57 : 0,
                                MAKELPARAM(static_cast<short>(p.x),static_cast<short>(p.y)));
    }
    bool Settle() {
        for (int i=0;i<160;++i) if (!Frame()) return true;
        return false;
    }
    void Cycle() {
        if (!PrivateDesktop(GetThreadDesktop(GetCurrentThreadId()))) winrt::throw_hresult(E_ACCESSDENIED);
        const float scale = 1.f + (cycles%5u)*0.25f;
        Resize(scale);
        dock.m_probeCursor = {10,50};
        dock.m_pointerInside = false;
        dock.m_occludedHide = false;
        dock.m_revealState = {};
        const bool idle = Settle();
        const auto slot = static_cast<size_t>(cycles%7u);
        SendPoint(WM_MOUSEMOVE, Center(slot));
        for (int n=0;n<9;++n) Frame();
        const auto target = Center(slot);
        RECT r{};
        const bool inRect = GetWindowRect(native.input,&r) && PtInRect(&r,target);
        const bool actualHit =
            dock.HandleInputMessage(native.input,WM_NCHITTEST,0,MAKELPARAM(target.x,target.y)) == HTCLIENT;
        dock.m_probeLastHit = 0;
        const uint64_t id = dock.m_items.at(slot)->activationId;
        SendPoint(WM_LBUTTONDOWN, target);
        SendPoint(WM_LBUTTONUP, target);
        const bool matched = id && dock.m_probeLastHit == id;
        dock.m_probeLastHit = 0;
        SendPoint(WM_LBUTTONDOWN, target);
        SendPoint(WM_LBUTTONUP, Center(slot + 1));
        if (matched && !dock.m_probeLastHit && inRect && actualHit) ++hits;
        else if (cycles < 5) Emit("bad_hit: frame=%u slot=%zu matched=%d cross=%llu rect=%d hit=%d", frames,
                slot,matched,static_cast<unsigned long long>(dock.m_probeLastHit),inRect,actualHit);
        dock.HandleInputMessage(native.input, WM_MOUSELEAVE, 0, 0);
        dock.m_probeCursor = {10,50};
        dock.m_occludedHide = true;
        dock.m_dockForceLayoutPass = true;
        const auto asleep = Settle() && dock.m_hideProgress.value >= .98f;
        dock.m_probeCursor = {960,1079};
        dock.m_pointerInside = true;
        dock.m_revealState.revealPending = true;
        for (int i=0;i<45;++i) Frame();
        if (asleep && dock.m_revealState.revealActive && dock.m_hideProgress.value < .02f) ++hideOK;
        dock.m_occludedHide = false;
        dock.m_revealState = {};
        dock.m_pointerInside = false;
        dock.m_probeCursor = {10,50};
        if (Settle() && idle) ++settleOK;
        if (GetActiveWindow() == native.target && GetFocus() == native.target) ++focusOK;
        if ((GetWindowLongPtrW(native.render,GWL_EXSTYLE) & WS_EX_TOPMOST) &&
            (GetWindowLongPtrW(native.input,GWL_EXSTYLE) & WS_EX_TOPMOST) &&
            !(GetWindowLongPtrW(native.target,GWL_EXSTYLE) & WS_EX_TOPMOST) &&
            IsWindowVisible(native.render) && IsWindowVisible(native.input)) ++orderOK;
        ++cycles;
    }
    // Synthetic routing between our own three HWNDs only. Read actual visual
    // transforms instead of reusing the hit-box calculation as its oracle.
    bool Verify421Input(unsigned count) {
        const auto saved = dock.m_config;
        RECT savedTarget{};
        if (!PrivateDesktop(GetThreadDesktop(GetCurrentThreadId())) ||
            !GetWindowRect(native.target, &savedTarget)) return false;
        dock.m_config.dockPosition = L"bottom";
        dock.m_config.iconSize = 64;
        dock.m_config.paddingY = 7;
        dock.m_config.bottomMargin = 10;
        if (!dock.AllowsDiagnosticMutation(native.input) || dock.AllowsDiagnosticMutation(native.target))
            return false;
        dock.m_config.hideOnFullscreen = true;
        dock.m_config.smartHide = true;
        dock.m_config.hideRevealDelayMs = 550;
        dock.m_config.alwaysAutoHide = false;
        dock.m_config.hideOnMaximized = false;
        dock.m_config.dockHideOnMaximized = false;
        constexpr size_t slot = 3;
        const auto id = dock.m_items.at(slot)->activationId;
        const auto point = [&](float fraction) {
            const auto stage = dock.m_dockStage.Offset();
            const auto icon = dock.m_items.at(slot)->visual;
            const auto at = icon.Offset();
            const auto size = icon.Size();
            return POINT{dock.m_windowLeftPx + std::lround(stage.x + at.x + size.x * .5f),
                         dock.m_windowTopPx + std::lround(stage.y + at.y + size.y * fraction)};
        };
        bool passed = true;
        for (const unsigned dpi : {106u, 168u}) {
            const int screenW = dpi == 106 ? 1920 : 3840;
            const int screenH = dpi == 106 ? 1080 : 2160;
            if (!SetWindowPos(native.target, HWND_BOTTOM, 0, 0, screenW, screenH, SWP_NOACTIVATE)) return false;
            Resize(dpi / 96.f, screenW, screenH);
            unsigned pair{}, desktop{}, restore{}, alt{}, preference{};
            unsigned departed{}, dwell{}, menu{}, menuCanceled{}, series{};
            const auto above = [](HWND a, HWND b) {
                for (unsigned i = 0; i < 128 && b; ++i) {
                    b = GetWindow(b, GW_HWNDPREV);
                    if (a == b) return true;
                }
                return false;
            };
            unsigned plain{}, bounce{}, tail{}, hidden{}, edge{}, repair{}, stale{}, game{}, focus{};
            unsigned leaks{}, blocks{}, wrong{}, duplicate{};
            const auto route = [&](POINT pt, bool shouldHit, bool reorder = false, bool context = false,
                                   bool duplicateUp = false) {
                if (!PrivateDesktop(GetThreadDesktop(GetCurrentThreadId())) ||
                    GetWindowThreadProcessId(native.target, nullptr) != GetCurrentThreadId() ||
                    GetWindowThreadProcessId(native.input, nullptr) != GetCurrentThreadId()) return false;
                RECT rc{}, lower{};
                if (!GetWindowRect(native.target, &lower) || !PtInRect(&lower, pt) ||
                    !GetWindowRect(native.input, &rc)) return false;
                HRGN rgn = CreateRectRgn(0,0,0,0);
                if (!rgn) return false;
                const int kind = GetWindowRgn(native.input, rgn);
                const bool inShape = kind == ERROR ? !dock.m_inputSurface.regionInstalled :
                                     PtInRegion(rgn, pt.x - rc.left, pt.y - rc.top) != FALSE;
                DeleteObject(rgn);
                if (kind == ERROR && dock.m_inputSurface.regionInstalled) return false;
                BYTE alpha = 0;
                DWORD flags = 0;
                if (!GetLayeredWindowAttributes(native.input, nullptr, &alpha, &flags) ||
                    alpha != 1 || !(flags & LWA_ALPHA)) return false;
                const auto ex = GetWindowLongPtrW(native.input, GWL_EXSTYLE);
                const bool takes = IsWindowVisible(native.input) && !IsIconic(native.input) &&
                    above(native.input, native.target) &&
                    (ex & WS_EX_TOPMOST) && !(ex & WS_EX_TRANSPARENT) && PtInRect(&rc, pt) && inShape &&
                    dock.HandleInputMessage(native.input, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y)) == HTCLIENT;
                const unsigned before = native.lowerDown, up = native.lowerUp;
                dock.m_probeLastHit = 0;
                dock.m_probeClickCount = dock.m_probeMenuCount = 0;
                dock.m_probeMenuHit = 0;
                const UINT downMsg = context ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
                const UINT upMsg = context ? WM_RBUTTONUP : WM_LBUTTONUP;
                if (takes) {
                    SendPoint(downMsg, pt);
                    if (reorder) std::swap(dock.m_items.at(slot), dock.m_items.at(slot + 1));
                    SendPoint(upMsg, pt);
                    if (duplicateUp) SendPoint(upMsg, pt);
                    if (reorder) std::swap(dock.m_items.at(slot), dock.m_items.at(slot + 1));
                } else {
                    // No system mouse injection. A miss is delivered only to
                    // the isolated counter window behind the synthetic Dock.
                    if (!ScreenToClient(native.target, &pt)) return false;
                    SendMessageW(native.target, downMsg, context ? MK_RBUTTON : MK_LBUTTON, MAKELPARAM(pt.x, pt.y));
                    SendMessageW(native.target, upMsg, 0, MAKELPARAM(pt.x, pt.y));
                }
                const auto want = shouldHit && !reorder ? id : 0;
                const unsigned expectedLower = shouldHit ? 0u : 1u;
                if (shouldHit && native.lowerDown != before) ++leaks;
                if (!shouldHit && takes) ++blocks;
                const auto target = context ? dock.m_probeMenuHit : dock.m_probeLastHit;
                const unsigned events = context ? dock.m_probeMenuCount : dock.m_probeClickCount;
                const unsigned other = context ? dock.m_probeClickCount : dock.m_probeMenuCount;
                if ((target && target != want) || other) ++wrong;
                if (events + other > 1) ++duplicate;
                return takes == shouldHit && native.lowerDown == before + expectedLower &&
                    native.lowerUp == up + expectedLower && target == want && !other &&
                    events == (want ? 1u : 0u) && GetCapture() != native.input &&
                    (!shouldHit || (IsWindowVisible(native.render) && !IsIconic(native.render) &&
                                    above(native.render, native.target) &&
                                    dock_display::PairedZ(native.input, native.render) && dock.m_dockStage.IsVisible()));
            };
            for (unsigned i = 0; i < count; ++i) {
                const auto quiet = [&] {
                    dock.m_probeCursor = {10, 50};
                    dock.m_pointerInside = false;
                    dock.m_revealState = {};
                    dock.m_dockForceLayoutPass = true;
                };
                // Only the status inputs are simulated. Keep shell, game,
                // display and taskbar discovery out of this private desktop.
                const auto patrol = [&](bool maxed, bool occluded, bool full, bool gaming) {
                    dock.m_gameModeActive = gaming;
                    const bool hide = dock_hide_logic::ShouldHideDockForState(
                        dock.m_config.alwaysAutoHide, dock.m_config.hideOnFullscreen,
                        dock_hide_logic::EffectiveDockHideOnMaximized(
                            dock.m_config.hideOnMaximized, dock.m_config.dockHideOnMaximized),
                        dock.m_config.smartHide, gaming, full || gaming, maxed, occluded);
                    const auto& l = dock.m_layout;
                    const RECT visual{std::lround(l.plateX * dock.m_dpiScale),
                        screenH - std::lround(88.f * dock.m_dpiScale),
                        std::lround((l.plateX + l.plateWidth) * dock.m_dpiScale), screenH};
                    dock.ApplyDockHideState(hide, full || gaming, visual);
                };
                const auto setState = [&](bool maxed, bool occluded, bool full = false, bool gaming = false) {
                    dock.m_probeCursor = {10, 50};
                    dock.m_pointerInside = false;
                    dock.m_dockForceLayoutPass = true;
                    patrol(maxed, occluded, full, gaming);
                };
                setState(false, false);
                dock.m_hideProgress.Snap(0);
                if (!Settle()) return false;
                const auto center = point(.5f);
                if (route(center, true)) ++plain;
                if (route(center, true, true)) ++stale;
                // Force render > lower > input without changing either HWND's
                // geometry or TOPMOST bit, then require a single correct hit.
                constexpr UINT zOnly = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE;
                if (!SetWindowPos(native.target, HWND_TOPMOST, 0, 0, 0, 0, zOnly) ||
                    !SetWindowPos(native.render, HWND_TOPMOST, 0, 0, 0, 0, zOnly) ||
                    !SetWindowPos(native.target, native.render, 0, 0, 0, 0, zOnly) ||
                    !SetWindowPos(native.input, native.target, 0, 0, 0, 0, zOnly) ||
                    !above(native.render, native.target) || !above(native.target, native.input)) return false;
                dock.SyncInputWindowBounds(dock.m_layout);
                if (route(center, true)) ++pair;
                if (!SetWindowPos(native.target, HWND_NOTOPMOST, 0, 0, 0, 0, zOnly)) return false;
                // Inject a lone input rectangle drift plus an independently
                // hidden visual host. No taskbar or shell messages are sent.
                if (!SetWindowPos(native.input, nullptr, screenW/2 - 10, screenH - 3, 20, 3, SWP_NOZORDER | SWP_NOACTIVATE))
                    return false;
                ShowWindow(native.render, SW_HIDE);
                dock.SyncInputWindowBounds(dock.m_layout);
                if (route(center, true)) ++repair;
                quiet();
                auto& entry = *dock.m_items.at(slot);
                entry.bouncesRemaining = 1;
                entry.bounceElapsed = .2604f - 1.f/60.f;
                Frame();
                if (route(point(.12f), true) && dock.m_inputSurface.regionInstalled) ++bounce;
                quiet();
                entry.bouncesRemaining = 0;
                entry.bounceElapsed = -1;
                entry.scale.Snap(2.4f);
                setState(true, true);
                dock.m_hideProgress.Snap(.81f);
                Frame();
                if (route(point(.10f), true)) ++tail;
                quiet();
                if (!Settle()) return false;
                RECT strip{};
                if (GetWindowRect(native.input, &strip) && strip.bottom - strip.top <= (dpi == 106 ? 3 : 5) &&
                    !dock.m_dockStage.IsVisible() && route(center, false)) ++hidden;
                setState(false, false);  // desktop
                if (Settle() && !dock.m_occludedHide && route(point(.5f), true)) ++desktop;
                setState(true, true);    // restore maximized, still smart-hide only
                if (Settle() && dock.m_occludedHide && !dock.m_dockStage.IsVisible() && route(center, false)) ++restore;
                dock.m_probeCursor = {screenW/2, screenH - 1};
                dock.WakeDockAtEdge(&dock.m_probeCursor);
                Frame();
                dock.m_probeCursor = center;
                if (Settle() && !dock.m_revealState.revealActive && !dock.m_revealState.revealPending &&
                    !dock.m_dockStage.IsVisible() && route(center, false)) ++departed;
                // Contact outside the icon row lasts longer than two patrols.
                dock.m_probeCursor = {12, screenH - 1};
                for (int k = 0; k < 72; ++k) {
                    if (k % 4 == 0) dock.WakeDockAtEdge(&dock.m_probeCursor);
                    if (k % 13 == 0) patrol(true, true, false, false);
                    Frame();
                }
                if (dock.m_revealState.revealActive && dock.m_hideProgress.value < .02f) ++dwell;
                if (Settle() && dock.m_revealState.revealActive && route(point(.5f), true)) ++edge;
                if (route(point(.5f), true, false, true, true)) ++menu;
                if (route(point(.5f), true, true, true)) ++menuCanceled;
                if (route(point(.5f), true, false, false, true) &&
                    route(point(.5f), true, false, false, true)) ++series;
                setState(false, true, true, true);
                Frame();
                if (!IsWindowVisible(native.input) && route(center, false)) ++game;
                setState(true, false);  // Alt+Tab to an unoccluded maximized window
                if (Settle() && !dock.m_occludedHide && route(point(.5f), true)) ++alt;
                if (!dock.m_config.hideOnMaximized && !dock.m_config.dockHideOnMaximized &&
                    dock.m_config.smartHide) ++preference;
                if (GetActiveWindow() == native.target && GetFocus() == native.target) ++focus;
            }
            Emit("dock421 dpi=%u n=%u plain=%u bounce=%u tail=%u hidden=%u edge=%u repair=%u stale=%u game=%u focus=%u leaks=%u blocks=%u wrong=%u duplicates=%u",
                 dpi,count,plain,bounce,tail,hidden,edge,repair,stale,game,focus,leaks,blocks,wrong,duplicate);
            Emit("dock421_state dpi=%u screen=%dx%d n=%u pair=%u desktop=%u restore=%u alt=%u preference=%u",
                 dpi,screenW,screenH,count,pair,desktop,restore,alt,preference);
            Emit("dock421_actions dpi=%u n=%u departed=%u dwell=%u menu=%u canceled=%u series=%u",
                 dpi,count,departed,dwell,menu,menuCanceled,series);
            passed = passed && departed == count && dwell == count && menu == count &&
                menuCanceled == count && series == count && pair == count && desktop == count &&
                restore == count && alt == count &&
                preference == count && plain == count && bounce == count && tail == count && hidden == count &&
                edge == count && repair == count && stale == count && game == count && focus == count &&
                !leaks && !blocks && !wrong && !duplicate;
        }
        if (!SetWindowPos(native.target, nullptr, savedTarget.left, savedTarget.top,
                          savedTarget.right-savedTarget.left, savedTarget.bottom-savedTarget.top,
                          SWP_NOZORDER | SWP_NOACTIVATE)) return false;
        dock.m_config = saved;
        dock.ResetInteractionAfterTransition();
        dock.m_occludedHide = false;
        dock.m_probeCursor = {10, 50};
        Resize(1.f);
        return Settle() && passed;
    }
    bool VerifyEdges() {
        int rejected = 0, accepted = 0;
        dock.m_occludedHide = true;
        dock.m_pointerInside = false;
        dock.m_probeCursor = {240, 100};
        dock.m_dockForceLayoutPass = true;
        Settle();
        auto guard = [&](POINT origin, POINT current, bool allow) {
            dock.m_revealState = {};
            dock.m_pointerInside = false;
            dock.m_probeCursor = current;
            dock.HandleInputMessage(native.input,TaskbarController::EdgeGuardHoverMessage(),
                                    static_cast<WPARAM>(origin.x), static_cast<LPARAM>(origin.y));
            if (allow && dock.m_revealState.revealPending) ++accepted;
            if (!allow && !dock.m_revealState.revealPending) ++rejected;
        };
        constexpr POINT home{960,1079};
        guard({-1,1079}, home,false);
        guard({960,1080}, home,false);
        guard(home,{960,720},false);
        guard({960,720},home,false);
        dock.m_screenshotPassThroughActive = true;
        guard(home,home,false);
        dock.m_screenshotPassThroughActive = false;
        dock.m_gameModeActive = true;
        guard(home,home,false);
        dock.m_gameModeActive = false;
        guard(home,home,true);
        for (int i=0;i<50;++i) Frame();
        // Entering a game with the pointer over the plate must not trigger
        // the normal enter-while-retracting reveal heuristic.
        dock.m_pointerInside = false;
        dock.m_revealState = {};
        dock.m_gameModeActive = true;
        dock.m_fullscreenActive = true;
        dock.m_dockForceLayoutPass = true;
        dock.m_probeCursor = Center(3);
        const bool hidden = Settle() && !dock.m_revealState.revealActive &&
                            dock.m_hideProgress.value > .98f && !IsWindowVisible(native.input);
        dock.m_gameModeActive = false;
        dock.m_fullscreenActive = false;
        dock.m_occludedHide = false;
        dock.m_dockForceLayoutPass = true;
        dock.m_revealState = {};
        dock.m_pointerInside = false;
        dock.m_probeCursor = {50,20};
        const bool shown = Settle() && dock.m_hideProgress.value < .02f && IsWindowVisible(native.input);
        Emit("edge accepted=%d/1 stale_reject=%d/6 game_hidden=%d recovered=%d",accepted,rejected,hidden,shown);
        return accepted == 1 && rejected == 6 && hidden && shown;
    }
    bool VerifyTransitions() {
        dock.m_shellCallbacksReady = true;
        const bool query = dock.HandleRenderMessage(native.render, WM_QUERYENDSESSION, 0, 0) != 0;
        const bool cancel = dock.HandleRenderMessage(native.render, WM_ENDSESSION, FALSE, 0) == 0 &&
                            dock.m_shellCallbacksReady;
        int poll = 0, reset = 0, blocked = 0, hot = 0;
        for (int i=0; i<100; ++i) {
            const auto p = Center(i % 8);
            dock.m_probeLastHit = 0;
            SendPoint(WM_LBUTTONDOWN, p);
            dock.m_occludedHide = true;
            dock.m_revealState = {};
            dock.RefreshEdgePolling();
            const bool armed = dock.m_edgePollArmed;
            dock.ResetInteractionAfterTransition();
            if (armed && !dock.m_edgePollArmed) ++poll;
            dock.m_occludedHide = false;
            SendPoint(WM_LBUTTONUP, p);
            if (!dock.m_probeLastHit && dock.m_pressedIndex < 0 && !dock.m_pressedId &&
                !dock.m_middlePressedId && GetCapture() != native.input) ++reset;
            switch (i%4) {
                case 0: dock.m_gameModeActive = true; break;
                case 1: dock.m_screenshotPassThroughActive = true; break;
                case 2: dock.m_sessionLocked = true; break;
                case 3: dock.m_systemSleeping = true; break;
            }
            dock.m_probeLastHit = 0;
            if (dock.HandleInputMessage(native.input, WM_NCHITTEST, 0, MAKELPARAM(p.x,p.y)) == HTTRANSPARENT)
                ++hot;
            SendPoint(WM_LBUTTONDOWN, p);
            SendPoint(WM_LBUTTONUP, p);
            if (!dock.m_probeLastHit) ++blocked;
            dock.m_gameModeActive = false;
            dock.m_screenshotPassThroughActive = false;
            dock.m_sessionLocked = false;
            dock.m_systemSleeping = false;
            dock.ResetInteractionAfterTransition();
        }
        dock.m_shellCallbacksReady = false;
        dock.m_probeCursor = {10,20};
        Settle();
        // A different topmost utility has been explicitly raised. An ordinary
        // geometry change (not an edge wake) must not promote our hit surface.
        const auto above = [](HWND x, HWND y) {
            for (int i=0; i<128 && y; ++i) {
                y = GetWindow(y,GW_HWNDPREV);
                if (y == x) return true;
            }
            return false;
        };
        constexpr UINT keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (!SetWindowPos(native.target,HWND_TOPMOST,0,0,0,0,keep)) winrt::throw_last_error();
        const bool initial = above(native.target,native.input);
        auto alternate = dock.m_layout;
        alternate.interactiveLeft += 7.f;
        alternate.interactiveRight += 7.f;
        dock.SyncInputWindowBounds(alternate);
        const bool yield = above(native.target,native.input);
        if (!SetWindowPos(native.target,HWND_NOTOPMOST,0,0,0,0,keep)) winrt::throw_last_error();
        dock.SyncInputWindowBounds(dock.m_layout);
        Emit("transitions query=%d cancel=%d timers=%d/100 reset=%d/100 blocked=%d/100 transparent=%d/100 overlay=%d/%d",
             query,cancel,poll,reset,blocked,hot,yield,initial);
        return query && cancel && poll == 100 && reset == 100 && blocked == 100 && hot == 100 && initial && yield;
    }
    bool VerifyMatrix(unsigned count) {
        const wchar_t* names[] = {L"bottom",L"top",L"left",L"right"};
        unsigned clicked = 0, canceled = 0, contained = 0, idle = 0, focus = 0, stable = 0;
        for (unsigned i=0; i<count; ++i) {
            if (!PrivateDesktop(GetThreadDesktop(GetCurrentThreadId()))) winrt::throw_hresult(E_ACCESSDENIED);
            const auto side = (i/5u)%4u;
            const bool vertical = side >= 2;
            const float scale = 1.f + (i%5u)*.25f;
            const int left = i/20u%3u == 1 ? -3072 : 0;
            const int top = i/20u%3u == 2 ? -1920 : 0;
            dock.ResetInteractionAfterTransition();
            dock.m_config.dockPosition = names[side];
            dock.m_dpiScale = scale;
            dock.m_windowWidthPx = vertical ? int(220*scale) : 3072;
            dock.m_windowHeightPx = vertical ? 1920 : int(220*scale);
            dock.m_windowLeftPx = left + (side == 3 ? 3072 - dock.m_windowWidthPx : 0);
            dock.m_windowTopPx = top + (side == 0 ? 1920 - dock.m_windowHeightPx : 0);
            dock.m_containerDipW = dock.m_windowWidthPx/scale;
            dock.m_containerDipH = dock.m_windowHeightPx/scale;
            dock.m_monitorLeftPx = left;
            dock.m_monitorRightPx = left+3072;
            dock.m_monitorTopPx = top;
            dock.m_monitorBottomPx = top+1920;
            dock.m_probeCursor = {left+1536,top+960};
            if (!SetWindowPos(native.render, nullptr, dock.m_windowLeftPx, dock.m_windowTopPx,
                              dock.m_windowWidthPx, dock.m_windowHeightPx, SWP_NOACTIVATE | SWP_NOZORDER))
                winrt::throw_last_error();
            dock.RebuildPlate();
            dock.m_dockForceLayoutPass = true;
            if (Settle()) ++idle;
            const unsigned slot = i%8;
            SendPoint(WM_MOUSEMOVE, Center(slot));
            for (int f=0; f<8; ++f) Frame();
            const auto target = Center(slot);
            RECT actual{};
            const bool within = GetWindowRect(native.input,&actual) && PtInRect(&actual,target) &&
                dock.HandleInputMessage(native.input, WM_NCHITTEST, 0, MAKELPARAM(target.x,target.y)) == HTCLIENT;
            if (within) ++contained;
            dock.m_probeLastHit = 0;
            const auto originalId = dock.m_items.at(slot)->activationId;
            SendPoint(WM_LBUTTONDOWN,target);
            SendPoint(WM_LBUTTONUP,target);
            const bool matched = originalId && dock.m_probeLastHit == originalId;
            if (matched) ++clicked;
            dock.m_probeLastHit = 0;
            SendPoint(WM_LBUTTONDOWN,target);
            const auto other = (slot+1u)%8u;
            std::swap(dock.m_items.at(slot), dock.m_items.at(other));
            SendPoint(WM_LBUTTONUP,target);
            std::swap(dock.m_items.at(slot), dock.m_items.at(other));
            if (!dock.m_probeLastHit) ++canceled;
            dock.m_probeLastHit = 0;
            SendPoint(WM_LBUTTONDOWN,target);
            Frame();
            Frame();
            SendPoint(WM_LBUTTONUP,Center(slot));
            if (dock.m_probeLastHit == originalId) ++stable;
            if (GetActiveWindow() == native.target && GetFocus() == native.target) ++focus;
            if ((!within || !matched || dock.m_probeLastHit != originalId) && i<40)
                Emit("matrix_bad index=%u side=%u dpi=%u pt=%ld,%ld rect=%ld,%ld,%ld,%ld within=%d clicked=%d",
                     i,side,static_cast<unsigned>(96*scale),target.x,target.y,
                     actual.left,actual.top,actual.right,actual.bottom,within,matched);
        }
        dock.ResetInteractionAfterTransition();
        dock.m_config.dockPosition = L"bottom";
        dock.m_probeCursor = {10,50};
        Resize(1.f);
        const bool reset = Settle();
        Emit("matrix n=%u hit=%u stale_cancel=%u bounds=%u animated=%u focus=%u idle=%u reset=%d",
             count,clicked,canceled,contained,stable,focus,idle,reset);
        return clicked == count && canceled == count && contained == count && stable == count &&
               focus == count && idle == count && reset;
    }
    bool VerifyCancelledService() {
        namespace fs=std::filesystem;
        using winrt::Windows::Data::Json::JsonObject;
        const auto data=fs::path(Str::EnvVar(L"MACDOCK_DATA_DIR"));
        const auto path=DockConfig::ConfigPath();
        if (fs::path(path)!=data/L"config.json" ||
            fs::path(DockConfig::ShadowBackupPath())!=data/L"local_shadow"/L"config.backup.json" ||
            !fs::is_empty(data) || !fs::create_directory(data/L"local_shadow")) return false;
        dock.m_shellCallbacksReady=true;
        DockConfig synthetic;
        synthetic.lastAppliedAppVersion=kMacDockVersionStr;
        synthetic.onboardingSeenVersion=kMacDockVersionStr;
        synthetic.pinned={{L"Fixture",L"synthetic-not-launched.exe",L"",L""}};
        std::thread::id worker;
        unsigned verified=0;
        for (unsigned pass=0;pass<=100;++pass) {
            if (pass && (!dock.HandleRenderMessage(native.render,WM_QUERYENDSESSION,0,0) ||
                dock.HandleRenderMessage(native.render,WM_ENDSESSION,FALSE,0)!=0 ||
                !dock.m_shellCallbacksReady || dock.m_saveStop)) return false;
            synthetic.quickNote=L"fixture-"+std::to_wstring(pass);
            dock.EnqueueConfigSave(synthetic);
            const auto deadline=GetTickCount64()+3000;
            for (;;) {
                {
                    std::unique_lock guard(dock.m_saveMutex);
                    if (!dock.m_saveThread.joinable()) return false;
                    if (!pass) worker=dock.m_saveThread.get_id();
                    if (worker!=dock.m_saveThread.get_id()) return false;
                    if (!dock.m_saveInFlight && !dock.m_pendingSaveConfig) break;
                }
                if (GetTickCount64()>deadline || !Pump()) return false;
                const auto wait=MsgWaitForMultipleObjectsEx(0,nullptr,5,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
                if (wait==WAIT_FAILED) return false;
            }
            std::string committed;
            for (const auto& copy:{path,path+L".bak",DockConfig::ShadowBackupPath()}) {
                std::string bytes;
                JsonObject parsed{nullptr};
                if (config_file::Read(copy,parsed,&bytes)!=config_file::ReadResult::Complete ||
                    std::wstring(parsed.GetNamedString(L"quickNote"))!=synthetic.quickNote ||
                    (!committed.empty() && committed!=bytes)) return false;
                if (committed.empty()) committed=std::move(bytes);
            }
            if (pass) ++verified;
        }
        // Hold this fixture's own named mutex so neither writer can commit.
        // A refused synchronous edit must not consume the queued note. The
        // actual shutdown then drains that ticket; verify all three copies.
        synthetic.quickNote=L"fixture-pending";
        {
            const auto fixtureTag=Str::EnvVar(L"MACDOCK_INSTANCE_TAG");
            if (config_lock::Name()!=L"Local\\MacDockConfigFixture_"+fixtureTag) return false;
            config_lock::Lease held;
            if (!held) return false;
            dock.EnqueueConfigSave(synthetic);
            auto refused=synthetic;
            refused.quickNote=L"fixture-declined";
            if (dock.SaveConfigSync(refused)) return false;
        }
        dock.ShutdownConfigSaveThread();
        for (const auto& copy:{path,path+L".bak",DockConfig::ShadowBackupPath()}) {
            JsonObject parsed{nullptr};
            if (config_file::Read(copy,parsed)!=config_file::ReadResult::Complete ||
                std::wstring(parsed.GetNamedString(L"quickNote"))!=synthetic.quickNote) return false;
        }
        Emit("contended_sync declined=1 pending_note=1 shutdown_drained=1 copies=3");
        dock.m_shellCallbacksReady=false;
        const bool stopped=!dock.m_saveThread.joinable() && !dock.m_saveInFlight &&
                           !dock.m_pendingSaveConfig && dock.m_saveStop;
        Emit("cancel_service saves=%u/100 copies=3 same_worker=1 stopped=%d",verified,stopped);
        return verified==100 && stopped;
    }
    bool Run(bool soak, bool stress, bool endurance) {
        // Both timed profiles use the same native surfaces and offline
        // providers. Durations are fixed here, not supplied by the caller.
        const ULONGLONG warm = endurance ? 600000ULL : 120000ULL;
        const ULONGLONG rest = endurance ? 6000000ULL : 1680000ULL;
        const ULONGLONG duration = endurance ? 7200000ULL : 1860000ULL;
        constexpr ULONGLONG period = 10000ULL;
        const auto expected = static_cast<unsigned>((rest - warm) / period);
        start = GetTickCount64();
        const bool edgesOK = VerifyEdges();
        const bool transitionsOK = VerifyTransitions();
        const bool matrixOK = soak || VerifyMatrix(stress ? 120u : 20u);
        const bool dock421OK = soak || Verify421Input(stress ? 100u : 1u);
        Report(0,"start",cycles,frames);
        if (!soak) {
            for (unsigned n=0;n<(stress ? 120u : 5u);++n) Cycle();
        } else {
            // Normal: 2 + 26 + 3 min. Endurance: 10 + 90 + 20 min.
            Emit("profile warm_ms=%llu rest_at_ms=%llu duration_ms=%llu cycles=%u",
                warm, rest, duration, expected);
            auto nextSample = start+5000ULL;
            auto nextCycle = start + warm;
            for (;;) {
                if (!Pump()) return false;
                const auto now = GetTickCount64();
                const auto elapsed = now-start;
                if (elapsed >= duration) break;
                // A sleeping or stalled host must not simulate missed work
                // by rapidly replaying many samples on wake.
                if (now > nextSample + 10000ULL) {
                    Emit("incomplete sampling_gap_ms=%llu", now - nextSample + 5000ULL);
                    return false;
                }
                if (now >= nextSample) {
                    Report(elapsed,elapsed < warm ? "warm" : elapsed < rest ? "exercise" : "rest",cycles,frames);
                    nextSample += 5000ULL;
                }
                if (now >= nextCycle && elapsed < rest) {
                    Cycle();
                    nextCycle += period;
                    continue;
                }
                const auto next = std::min(nextSample, nextCycle < start + rest ? nextCycle : nextSample);
                const auto wait = static_cast<DWORD>(std::min<ULONGLONG>(1000,next > now ? next-now : 0));
                if (MsgWaitForMultipleObjectsEx(0,nullptr,wait,QS_ALLINPUT,MWMO_INPUTAVAILABLE) == WAIT_FAILED)
                    winrt::throw_last_error();
            }
        }
        if (stress && !VerifyCancelledService()) return false;
        Report(GetTickCount64()-start,"end",cycles,frames);
        Emit("result cycles=%u frames=%u hits=%u focus=%u zorder=%u reveal=%u idle=%u step_total_us=%llu max_step_us=%llu",
             cycles,frames,hits,focusOK,orderOK,hideOK,settleOK,totalStepUs,maxStepUs);
        return edgesOK && transitionsOK && matrixOK && dock421OK && cycles == (soak ? expected : stress ? 120u : 5u) && cycles == hits && cycles == focusOK &&
               cycles == orderOK && cycles == hideOK && cycles == settleOK && !dock.m_comp.DeviceLost();
    }
};

// No caller-supplied file or command, and no fallback to ordinary startup on failure.
int MacDockVerifyOffline(HINSTANCE instance) try {
    output = GetStdHandle(STD_OUTPUT_HANDLE);
    const std::wstring tag = Str::EnvVar(L"MACDOCK_INSTANCE_TAG");
    const std::wstring mode = Str::EnvVar(L"MACDOCK_VERIFY_MODE");
    if (!output || GetFileType(output) != FILE_TYPE_PIPE || tag.size() != 38 ||
        tag.substr(0,6) != L"MD417_" || tag.find_first_not_of(L"0123456789abcdef",6) != tag.npos ||
        Str::EnvVar(L"MACDOCK_ISOLATED_FIXTURE") != L"1" ||
        !offline_fixture::Valid(tag) || Str::EnvVar(L"MACDOCK_DISABLE_WATCHDOG") != L"1" ||
        (mode != L"smoke" && mode != L"stress" && mode != L"soak" && mode != L"endurance")) return ERROR_INVALID_PARAMETER;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (!fixture_boundary::IsSealed()) return ERROR_ACCESS_DENIED;
    Emit("MacDock.Isolated.Client/3");
    Emit("MacDock.Offline.Seal/1");
    Emit("MacDock.Offline.Binary/1");
    HDESK parent = GetThreadDesktop(GetCurrentThreadId());
    SetLastError(ERROR_SUCCESS);
    HDESK desktop = CreateDesktopW(tag.c_str(),nullptr,nullptr,0,
        DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_ENUMERATE,
        nullptr);
    const auto error = GetLastError();
    if (!parent || !desktop || error==ERROR_ALREADY_EXISTS || !NamedPrivateDesktop(desktop,tag)) {
        Emit("reject isolation create=%lu",error);
        if (desktop) CloseDesktop(desktop);
        return ERROR_ACCESS_DENIED;
    }
    int result=1;
    try {
        // A compositor can keep dispatcher windows alive until thread exit.
        // Run the verifier on its own UI thread so the bootstrap thread never
        // changes desktops and can close the handle after the dispatcher exits.
        std::thread ui([&] {
            bool started=false;
            try {
                if (!SetThreadDesktop(desktop) || !NamedPrivateDesktop(GetThreadDesktop(GetCurrentThreadId()),tag))
                    winrt::throw_hresult(E_ACCESSDENIED);
                winrt::init_apartment(winrt::apartment_type::single_threaded);
                started=true;
                NativeWindows native;
                native.Init(instance);
                {
                    auto client=std::make_unique<DockWindow>(DockWindow::OfflineClientTag{});
                    MacDockOfflineProbe probe{*client,native};
                    probe.CheckInert();
                    probe.Setup(instance);
                    if (probe.Run(mode == L"soak" || mode == L"endurance", mode == L"stress", mode == L"endurance")) result=0;
                    probe.CheckInert();
                Emit("glass_active lens=%d gradients=%zu",
                     LiquidGlass::lens::State().owner ? 1:0,
                     LiquidGlass::detail::LinearBrushCache().entries.size());
                    Emit("phase=teardown");
                }
                const auto& lens=LiquidGlass::lens::State();
            const auto& brushes=LiquidGlass::detail::LinearBrushCache();
            bool clear=!lens.owner && !lens.solid && !brushes.owner && brushes.entries.empty();
            for (const auto& map:lens.maps) clear=clear && !map.bitmap;
            Emit("glass_released=%d",clear);
            if (!clear) result=7;
            if (!native.Close()) result=4;
                else Emit("native_closed=3 class_unregistered=1");
            } catch (const winrt::hresult_error& ex) {
                Emit("winrt_failure=0x%08X",static_cast<unsigned>(ex.code()));
                result=2;
            } catch (...) {
                Emit("client_failure");
                result=3;
            }
            if (started) {
                Emit("phase=winrt_close");
                winrt::uninit_apartment();
            }
            Emit("phase=thread_return");
        });
        ui.join();
        Emit("phase=thread_joined");
        Emit("service_defaults media=%u feed=%u", MediaSession::DefaultStarts(), NotificationFeed::DefaultStarts());
        if (MediaSession::DefaultStarts() || NotificationFeed::DefaultStarts()) result=8;
    } catch (...) {
        result=5;
    }
    const bool parentSame=parent==GetThreadDesktop(GetCurrentThreadId());
    const bool closed=CloseDesktop(desktop)!=FALSE;
    Emit("desktop_closed=%d parent_unchanged=%d err=%lu",closed,parentSame,closed?0UL:GetLastError());
    if (!closed || !parentSame) result=6;
    Report(0,"closed",0,0);
    Emit("external_provider_attempts=%u",fixture_boundary::Attempts());
    if (fixture_boundary::Attempts()) result=9;
    Emit("exit=%d",result);
    return result;
} catch (...) {
    return ERROR_INVALID_DATA;
}
