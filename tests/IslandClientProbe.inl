// Included only in an internal build. Never call the shipping Initialize(),
// create system hooks, load/save a profile, discover running apps or start
// background workers. The only output is numeric diagnostics on the parent pipe.
#ifndef MACDOCK_INTERNAL_VERIFY
#error This fixture must not be compiled in ordinary builds.
#endif

namespace island_fixture {
void Emit(const char* format, ...) {
    char line[512]{};
    va_list args;
    va_start(args, format);
    const int length = _vsnprintf_s(line, sizeof(line) - 2, _TRUNCATE, format, args);
    va_end(args);
    if (length <= 0) return;
    line[length] = '\n';
    DWORD sent = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, static_cast<DWORD>(length + 1), &sent, nullptr);
}
std::wstring Environment(const wchar_t* name) {
    wchar_t text[1024]{};
    const DWORD count = GetEnvironmentVariableW(name, text, ARRAYSIZE(text));
    return count && count < ARRAYSIZE(text) ? std::wstring(text, count) : std::wstring{};
}
bool Private(HDESK desktop, const std::wstring& name) {
    DWORD size = 0;
    BOOL input = TRUE;
    wchar_t actual[64]{};
    return desktop && GetUserObjectInformationW(desktop, UOI_NAME, actual, sizeof(actual), &size) &&
           name == actual && GetUserObjectInformationW(desktop, UOI_IO, &input, sizeof(input), &size) && !input;
}
void Sample(const char* phase, int cycles) {
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    DWORD handles = 0;
    const auto process = GetCurrentProcess();
    const bool ok = GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) &&
                    GetProcessHandleCount(process, &handles);
    FILETIME created{}, ended{}, kernel{}, user{};
    static const auto epoch = GetTickCount64();
    const auto ticks = [](FILETIME t) {
        return (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    };
    const bool cpu = GetProcessTimes(process, &created, &ended, &kernel, &user) != FALSE;
    Emit("sample phase=%s cycles=%d ok=%d private=%llu working=%llu handles=%lu gdi=%lu user=%lu ms=%llu cpu100ns=%llu",
        phase, cycles, static_cast<int>(ok && cpu), static_cast<unsigned long long>(memory.PrivateUsage),
        static_cast<unsigned long long>(memory.WorkingSetSize), handles,
        GetGuiResources(process, GR_GDIOBJECTS), GetGuiResources(process, GR_USEROBJECTS),
         static_cast<unsigned long long>(GetTickCount64() - epoch), ticks(kernel) + ticks(user));
}
}  // namespace island_fixture

#define ISLAND_PROBE_REQUIRE(expr) do { if (!(expr)) { \
    island_fixture::Emit("check_failed line=%d error=%lu", __LINE__, GetLastError()); return false; \
} } while (false)

struct IslandOfflineProbe {
    IslandProbeState state;
    StandaloneIslandApp app;
    uint64_t sequence = 0;
    int blocked = 0, buttons = 0, drops = 0, bodies = 0;
    int inboxRounds = 0, wheels = 0;
    IslandOfflineProbe() { app.m_probe = &state; }

    bool Setup(HINSTANCE instance) {
        app.m_hInst = instance;
        app.m_useAppleFont = false;
        // Leave WIC null so the production fallback draws a glyph instead of
        // loading an application icon. No shell item or process enumeration.
        D2D1_FACTORY_OPTIONS options{};
        ISLAND_PROBE_REQUIRE(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory), &options, reinterpret_cast<void**>(app.m_d2dFactory.put()))));
        ISLAND_PROBE_REQUIRE(SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(app.m_dwrite.put()))));
        app.RebuildTextFormats();
        ISLAND_PROBE_REQUIRE(app.m_fmtTab && app.m_fmtSub && !app.m_wic);
        WNDCLASSEXW type{sizeof(type)};
        type.hInstance = instance;
        type.lpfnWndProc = &StandaloneIslandApp::WndProc;
        type.lpszClassName = L"MacDock.Internal.Island.Verify";
        ISLAND_PROBE_REQUIRE(RegisterClassExW(&type));
        app.m_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            type.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, instance, &app);
        ISLAND_PROBE_REQUIRE(app.m_hwnd && !IsWindowVisible(app.m_hwnd));
        app.m_widthSpr.Snap(216.0f);
        app.m_heightSpr.Snap(36.0f);
        app.m_winXSpr.Snap(100.0f);
        app.m_winYSpr.Snap(10.0f);
        return true;
    }

    void Message(UINT message, LPARAM point = 0, int wheelDelta = 0) {
        if (GetWindowThreadProcessId(app.m_hwnd, nullptr) != GetCurrentThreadId()) {
            state.unexpected = true;
            return;
        }
        state.injecting = true;
        const WPARAM value = message == WM_MOUSEWHEEL ? MAKEWPARAM(0, static_cast<WORD>(wheelDelta))
                                                       : (message == WM_LBUTTONDOWN ? MK_LBUTTON : 0);
        SendMessageW(app.m_hwnd, message, value, point);
        state.injecting = false;
    }

    void Event(const wchar_t* key, const wchar_t* source, const wchar_t* ticket) {
        app.m_pipeActions.Event(island_ipc::BuildLiveEventFrame(++sequence, L"message",
            key, L"合成提醒", source, L"演示", L"这是一条离线合成消息", 0, ticket));
        Message(kMsgHostPipeEvent);
    }

    bool Settle() {
        const int before = state.presented;
        app.UpdateTargetDimensions();
        app.m_widthSpr.Snap(app.m_widthSpr.target);
        app.m_heightSpr.Snap(app.m_heightSpr.target);
        app.m_expandSpr.Snap(app.m_expandSpr.target);
        app.m_dropletSpr.Snap(app.m_dropletSpr.target);
        app.m_lineSpr.Snap(app.m_lineSpr.target);
        app.RenderAndPresent();
        GdiFlush();
        return state.presented == before + 1 && !state.unexpected &&
               app.m_dibPixels && app.m_dibW == static_cast<int>(std::ceil(kCanvasWidthDip * app.m_dpiScale)) &&
               app.m_dibH == static_cast<int>(std::ceil(kCanvasHeightDip * app.m_dpiScale));
    }

    LPARAM Center(D2D1_RECT_F rect) const {
        const int x = static_cast<int>(std::lround((rect.left + rect.right) * app.m_dpiScale * 0.5f));
        const int y = static_cast<int>(std::lround((rect.top + rect.bottom) * app.m_dpiScale * 0.5f));
        if (x <= 0 || y <= 0 || x >= app.m_dibW || y >= app.m_dibH || !app.m_dibPixels ||
            !(app.m_dibPixels[y * app.m_dibW + x] >> 24)) return 0;
        return MAKELPARAM(x, y);
    }
    LPARAM ViewButton() const {
        for (const auto& button : app.m_hitBtns) {
            if (button.id == 501) return Center(button.rc);
        }
        return 0;
    }
    void Click(LPARAM point) { Message(WM_LBUTTONDOWN, point); Message(WM_LBUTTONUP, point); }

    bool VerifyInbox(const wchar_t* source) {
        const int requests = state.requests;
        ISLAND_PROBE_REQUIRE(app.m_inbox.Count() == 0);
        std::wstring keys[10], titles[10], receipts[10];
        for (int n = 1; n <= 9; ++n) {
            const auto number = std::to_wstring(n);
            keys[n] = L"fixture.source." + number;
            titles[n] = L"合成提醒" + number;
            receipts[n] = L"receipt-" + number;
            app.m_pipeActions.Event(island_ipc::BuildLiveEventFrame(++sequence, L"message", keys[n],
                titles[n], source, L"演示", L"离线滚动验证", 0, receipts[n]));
            Message(kMsgHostPipeEvent);
            ISLAND_PROBE_REQUIRE(app.m_inbox.Count() == static_cast<size_t>(std::min(n, 8)));
        }
        ISLAND_PROBE_REQUIRE(Settle() && !app.m_expanded && !app.m_hoverConfirmed &&
                             app.m_msgDropletPending.load() && app.m_inbox.Top().key == keys[9]);
        int index = 0;
        for (int delta : {-WHEEL_DELTA, WHEEL_DELTA}) {
            for (int step = 0; step < 8; ++step) {
                const int previous = state.presented;
                Message(WM_MOUSEWHEEL, 0, delta);
                index = (index + (delta < 0 ? 1 : 7)) % 8;
                const int n = 9 - index;
                ISLAND_PROBE_REQUIRE(!state.unexpected && state.presented == previous + 1 &&
                    app.m_inbox.Count() == 8 && app.m_inbox.Top().key == keys[n] &&
                    app.m_inbox.Top().ticket == receipts[n] && app.m_msgDropletAppKey == keys[n] &&
                    app.m_hudAppKey == keys[n] && app.m_hudText.starts_with(titles[n]));
                ++wheels;
            }
        }
        for (int n = 2; n <= 9; ++n) app.m_pipeActions.Clear(keys[n]);
        Message(kMsgHostPipeEvent);
        ISLAND_PROBE_REQUIRE(app.m_inbox.Count() == 0 && !app.m_msgDropletPending.load() &&
                             state.requests == requests && !state.unexpected);
        ++inboxRounds;
        return true;
    }

    bool Cycle(int round) {
        namespace na = notification_activation;
        constexpr wchar_t sketch[] = L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App";
        constexpr wchar_t play[] = L"Windows.SystemToast.AutoPlay";
        constexpr float scales[] = {1.0f, 1.25f, 1.5f, 2.0f};
        app.m_dpiScale = scales[round % 4];
        app.m_notchStyle = (round & 4) != 0;
        app.m_pointerInside = (round & 1) != 0;
        const int before = state.requests;
        ISLAND_PROBE_REQUIRE(app.m_inbox.Count() == 0);
        app.m_wechatAlertEnabled.store(false);
        Event(L"disabled", sketch, L"ignored");
        app.m_wechatAlertEnabled.store(true);
        app.m_fullscreenHidden.store(true);
        Event(L"fullscreen", sketch, L"ignored");
        app.m_fullscreenHidden.store(false);
        ISLAND_PROBE_REQUIRE(app.m_inbox.Count() == 0);

        // A completed older event may share a UI batch with its replacement.
        app.m_pipeActions.Clear(L"fixture.capture");
        Event(L"fixture.capture", sketch, L"receipt-A");
        ISLAND_PROBE_REQUIRE(Settle() && app.m_inbox.Count() == 1);
        const auto first = ViewButton();
        ISLAND_PROBE_REQUIRE(first != 0);
        Message(WM_LBUTTONDOWN, first);
        Event(L"windows_autoplay", play, L"receipt-B");
        ISLAND_PROBE_REQUIRE(Settle() && app.m_inbox.Count() == 2);
        Message(WM_LBUTTONUP, first);
        ISLAND_PROBE_REQUIRE(state.requests == before && app.m_inbox.Count() == 2);
        ++blocked;
        const auto drop = Center(app.m_dropletRcDip);
        ISLAND_PROBE_REQUIRE(drop != 0);
        Message(WM_LBUTTONDOWN, drop);
        Message(WM_CANCELMODE);
        Message(WM_LBUTTONUP, drop);
        ISLAND_PROBE_REQUIRE(state.requests == before && app.m_inbox.Count() == 2);
        ++blocked;
        Click(drop);
        ISLAND_PROBE_REQUIRE(state.requests == before + 1 && state.key == L"windows_autoplay" &&
            state.route == na::Route::Direct && state.source.kind == na::Kind::Protocol &&
            state.source.value == L"ms-settings:autoplay" && state.ticket == L"receipt-B");
        ++drops;
        ISLAND_PROBE_REQUIRE(Settle() && app.m_inbox.Count() == 1);
        const auto button = ViewButton();
        ISLAND_PROBE_REQUIRE(button != 0);
        Click(button);
        ISLAND_PROBE_REQUIRE(state.requests == before + 2 && state.key == L"fixture.capture" &&
            state.route == na::Route::Direct && state.source.kind == na::Kind::Package &&
            state.source.value == sketch && state.ticket == L"receipt-A");
        ++buttons;
        Message(WM_LBUTTONUP, button);
        ISLAND_PROBE_REQUIRE(state.requests == before + 2 && app.m_inbox.Count() == 0);
        ++blocked;
        Event(L"fixture.desktop", L"Z:\\fixture\\Desk.exe", L"receipt-C");
        ISLAND_PROBE_REQUIRE(Settle());
        const auto body = Center(app.m_pillRcDip);
        ISLAND_PROBE_REQUIRE(body != 0);
        Click(body);
        ISLAND_PROBE_REQUIRE(state.requests == before + 3 && state.key == L"fixture.desktop" &&
            state.route == na::Route::Relay && state.source.kind == na::Kind::Executable &&
            state.ticket == L"receipt-C" && app.m_inbox.Count() == 0 && !state.unexpected);
        ++bodies;
        return VerifyInbox(sketch);
    }

    bool VerifyCanvasRecovery(const std::wstring& tag) {
        const int count = state.presented;
        const auto before = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        for (int n = 0; n < 100; ++n) {
            ISLAND_PROBE_REQUIRE(island_fixture::Private(GetThreadDesktop(GetCurrentThreadId()), tag));
            app.ReleaseDib();
            app.m_alertPress.Present(app.m_alertPress.BeginFrame(), true);
            app.m_alertPress.Down();
            state.failCanvasBind = true;
            app.RenderAndPresent();
            state.failCanvasBind = false;
            ISLAND_PROBE_REQUIRE(!app.m_dcTarget && !app.m_memDc && !app.m_dib &&
                !app.m_oldBmp && !app.m_dibPixels && !app.m_alertPress.Matches());
            app.EnsureFixedCanvasDib();
            ISLAND_PROBE_REQUIRE(app.m_dcTarget && app.m_memDc && app.m_dib &&
                app.m_dibPixels && app.m_oldBmp && app.m_oldBmp != HGDI_ERROR);
        }
        app.ReleaseDib();
        const auto after = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        island_fixture::Emit("canvas injected_bind_failures=100 recovered=100 gdi_before=%lu gdi_after=%lu", before, after);
        return state.presented == count && !state.unexpected && after <= before + 2;
    }


    bool VerifyPanelTransition() {
        // Use the same canvas and mouse messages as the shipping client. The
        // fixture permits only the three in-memory focus actions, never a file
        // or media operation, while the expanded panel is under test.
        auto findButton = [&](int id) -> D2D1_RECT_F {
            for (const auto& b : app.m_hitBtns) if (b.id == id) return b.rc;
            return {};
        };
        auto press = [&](int from, int to) {
            const auto src = Center(findButton(from)), dst = Center(findButton(to));
            if (!src || !dst) return false;
            Message(WM_LBUTTONDOWN, src);
            Message(WM_LBUTTONUP, dst);
            return !state.unexpected && !state.captured;
        };
        const auto before = app.m_focus.durationMs;
        state.focusFixture=true;
        const bool crossed = press(201, 202) && app.m_focus.running && app.m_focus.durationMs==before;
        if (!crossed) {
            app.HandleButtonClick(202);
            ISLAND_PROBE_REQUIRE(app.HandleMessage(app.m_hwnd,island_ipc::kStartFocus,42,0)==1 && Settle());
        }
        const auto start = Center(findButton(201));
        ISLAND_PROBE_REQUIRE(start);
        Message(WM_LBUTTONDOWN,start);
        Message(WM_LBUTTONUP,MAKELPARAM(1,1));
        const bool outside = app.m_focus.running && app.m_expanded;
        if (!app.m_expanded) { app.m_expanded=true; ISLAND_PROBE_REQUIRE(Settle()); }
        Message(WM_LBUTTONDOWN,start);
        Message(WM_CANCELMODE);
        Message(WM_LBUTTONUP,start);
        const bool cancelled=app.m_focus.running && app.m_focus.durationMs==before && !state.captured;
        const bool pause=press(201,201) && !app.m_focus.running && app.m_focus.active;
        const auto left=app.m_focus.durationMs;
        const bool resume=press(201,201) && app.m_focus.running && left>0 && left<=before &&
                          app.m_focus.durationMs==left;
        int frames=0, overlaps=0, outsideFrame=0, transformed=0;
        const auto initialScale=app.m_dpiScale;
        for (float scale : {1.0f,1.25f,1.5f,2.0f}) {
            app.m_dpiScale=scale;
            for (int j=0; j<=28; ++j) {
                const float t=0.44f+0.02f*j;
                app.m_widthSpr.Snap(238.0f+190.0f*t);
                app.m_heightSpr.Snap(34.0f+142.0f*t);
                app.m_expandSpr.Snap(t);
                const auto count=state.presented;
                app.RenderAndPresent();
                GdiFlush();
                ISLAND_PROBE_REQUIRE(state.presented==count+1 && !state.unexpected);
                const auto a=findButton(201), tab=findButton(11);
                ISLAND_PROBE_REQUIRE(a.left<a.right && tab.left<tab.right);
                if (a.bottom>tab.top-1.0f) ++overlaps;
                auto& p=app.m_pillRcDip;
                for(const auto& b:app.m_hitBtns) {
                    if (b.rc.left<p.left || b.rc.top<p.top || b.rc.right>p.right || b.rc.bottom>p.bottom ||
                        !Center(b.rc)) ++outsideFrame;
                }
                if (j==0) {
                    ISLAND_PROBE_REQUIRE(app.PressTarget((a.left+a.right)*0.5f, (a.top+a.bottom)*0.5f)==app.kOutside);
                }
                if (j==10 && press(201,201) && !app.m_focus.running && press(201,201) && app.m_focus.running)
                    ++transformed;
                ++frames;
            }
        }
        state.focusFixture=false;
        app.m_dpiScale=initialScale;
        ISLAND_PROBE_REQUIRE(Settle());
        // Exercise the actual hit map of all tabs, including a shelf with
        // long names and a fourth item that can replace a row while pressed.
        app.m_shelvedFiles={L"Z:\\fixture\\很长的文件名-报告-2026-12-24-修订-审核-样本-请勿遮挡按钮.docx",
                            L"Z:\\fixture\\分镜.png",L"Z:\\fixture\\记录.txt",L"Z:\\fixture\\对照.csv"};
        int panelFrames=0, collisions=0;
        for (const auto tab : {IslandTab::Media, IslandTab::Shelf, IslandTab::Pomodoro, IslandTab::System}) {
            app.m_activeTab=tab;
            for (float dpi : {1.0f,1.25f,1.5f,2.0f}) {
                app.m_dpiScale=dpi;
                for (int i=0; i<=28; ++i) {
                    const float t=1.0f-0.02f*i;
                    app.m_widthSpr.Snap(184.0f+244.0f*t);
                    app.m_heightSpr.Snap(34.0f+142.0f*t);
                    app.m_expandSpr.Snap(t);
                    const int presented=state.presented;
                    app.RenderAndPresent();
                    GdiFlush();
                    ISLAND_PROBE_REQUIRE(presented+1==state.presented && !state.unexpected);
                    const auto& controls=app.m_hitBtns;
                    ISLAND_PROBE_REQUIRE(controls.size()>=10);
                    for (size_t k=0;k<controls.size();++k) {
                        const auto& r=controls[k].rc;
                        for (size_t j=k+1;j<controls.size();++j) {
                            const auto& z=controls[j].rc;
                            if (std::min(r.right,z.right)>std::max(r.left,z.left) &&
                                std::min(r.bottom,z.bottom)>std::max(r.top,z.top)) ++collisions;
                        }
                        ISLAND_PROBE_REQUIRE(Center(r)!=0);
                    }
                    ++panelFrames;
                }
            }
        }
        app.m_dpiScale=initialScale;
        app.m_activeTab=IslandTab::Shelf;
        ISLAND_PROBE_REQUIRE(Settle());
        auto hold=[&](int id){
            const auto pt=Center(findButton(id));
            Message(WM_LBUTTONDOWN,pt);
            return pt && state.captured;
        };
        auto works=[&](int id){
            const auto rect=findButton(id);
            return app.PressStillValid((rect.left+rect.right)*0.5f,(rect.top+rect.bottom)*0.5f);
        };
        ISLAND_PROBE_REQUIRE(hold(410) && works(410));
        Message(WM_MOUSEWHEEL,0,-WHEEL_DELTA);
        ISLAND_PROBE_REQUIRE(app.m_shelfScrollOffset==1 && !works(410));
        Message(WM_CANCELMODE);
        ISLAND_PROBE_REQUIRE(hold(401) && !works(402) && works(401));
        Message(WM_CANCELMODE);
        ISLAND_PROBE_REQUIRE(hold(402) && works(402));
        app.m_shelvedFiles.push_back(L"Z:\\fixture\\new.txt");
        ISLAND_PROBE_REQUIRE(!works(402));
        Message(WM_CANCELMODE);
        const bool singleLine=app.m_fmtTab->GetWordWrapping()==DWRITE_WORD_WRAPPING_NO_WRAP;
        island_fixture::Emit("all_tabs frames=%d collisions=%d shelf_stale_cancel=3 nowrap=%d",panelFrames,collisions,singleLine);
        ISLAND_PROBE_REQUIRE(panelFrames==464 && !collisions && singleLine);
        app.m_shelvedFiles.clear();
        app.m_shelfScrollOffset=0;
        app.m_activeTab=IslandTab::Pomodoro;
        ISLAND_PROBE_REQUIRE(Settle());
        island_fixture::Emit("panel frames=%d overlap=%d outside=%d cross_cancel=%d outside_cancel=%d capture_cancel=%d pause=%d resume=%d scaled_clicks=%d",
            frames,overlaps,outsideFrame,crossed,outside,cancelled,pause,resume,transformed);
        ISLAND_PROBE_REQUIRE(crossed && outside && cancelled && pause && resume && transformed==4);
        ISLAND_PROBE_REQUIRE(frames==116 && !overlaps && !outsideFrame);
        return true;
    }

    bool Run(HINSTANCE instance, const std::wstring& tag, int rounds) {
        ISLAND_PROBE_REQUIRE(Setup(instance));
        ISLAND_PROBE_REQUIRE(app.HandleMessage(app.m_hwnd,island_ipc::kStartFocus,181,0)==0);
        ISLAND_PROBE_REQUIRE(app.HandleMessage(app.m_hwnd,island_ipc::kStartFocus,42,0)==1);
        ISLAND_PROBE_REQUIRE(app.m_focus.running && app.m_focus.durationMs==42*60000ULL && Settle());
        ISLAND_PROBE_REQUIRE(VerifyPanelTransition());
        for (int id:{201,202,203}) {
            bool visible=false;
            for (const auto& button:app.m_hitBtns)
                if (button.id==id && Center(button.rc)) visible=true;
            ISLAND_PROBE_REQUIRE(visible);
        }
        app.HandleButtonClick(201);
        ISLAND_PROBE_REQUIRE(!app.m_focus.running && app.m_focus.active);
        const auto paused=app.m_focus.durationMs;
        ISLAND_PROBE_REQUIRE(app.HandleMessage(app.m_hwnd,island_ipc::kStartFocus,25,0)==2);
        app.HandleButtonClick(203);
        ISLAND_PROBE_REQUIRE(app.m_focus.durationMs==paused+60000ULL);
        ISLAND_PROBE_REQUIRE(app.m_focus.RemainingMs(GetTickCount64()+1000)==paused+60000ULL);
        app.HandleButtonClick(201);
        ISLAND_PROBE_REQUIRE(app.m_focus.running && app.m_focus.durationMs==paused+60000ULL);
        app.HandleButtonClick(202);
        ISLAND_PROBE_REQUIRE(!app.m_focus.active && app.m_focus.durationMs==25*60000ULL);
        app.m_expanded=false;
        app.m_activeTab=IslandTab::Media;
        app.m_expandGraceUntilMs=0;
        ISLAND_PROBE_REQUIRE(Settle());
        island_fixture::Emit("focus minutes=42 invalid=blocked duplicate=blocked buttons=3 pause=ok extend=ok resume=ok reset=ok");
        if (rounds >= 128) ISLAND_PROBE_REQUIRE(VerifyCanvasRecovery(tag));
        for (int n = 0; n < rounds; ++n) {
            ISLAND_PROBE_REQUIRE(island_fixture::Private(GetThreadDesktop(GetCurrentThreadId()), tag));
            ISLAND_PROBE_REQUIRE(Cycle(n) && !IsWindowVisible(app.m_hwnd));
            if (n == 7 || (n + 1) % 32 == 0) island_fixture::Sample("running", n + 1);
        }
        if (rounds == 1024) {
            // Measure post-burst idle with the final canvas still allocated.
            // The private window has no production hooks, timers or providers.
            for (int n = 0; n < 6; ++n) {
                Sleep(15000);
                ISLAND_PROBE_REQUIRE(island_fixture::Private(GetThreadDesktop(GetCurrentThreadId()), tag));
                ISLAND_PROBE_REQUIRE(!IsWindowVisible(app.m_hwnd) && !state.unexpected);
                island_fixture::Sample("idle", rounds);
            }
        }
        island_fixture::Emit("inbox rounds=%d sources=9 retained=8 wheel=%d", inboxRounds, wheels);
        island_fixture::Emit("result cycles=%d presentations=%d button=%d drop=%d hud=%d blocked=%d routes=%d",
            rounds, state.presented, buttons, drops, bodies, blocked, state.requests);
        return buttons == rounds && drops == rounds && bodies == rounds && blocked == rounds * 3 &&
               inboxRounds == rounds && wheels == rounds * 16;
    }
};
#undef ISLAND_PROBE_REQUIRE

int VerifyIslandOffline(HINSTANCE instance) {
    using namespace island_fixture;
    const auto tag = Environment(L"MACDOCK_INSTANCE_TAG");
    const auto mode = Environment(L"MACDOCK_VERIFY_MODE");
    const auto data = std::filesystem::path(Environment(L"MACDOCK_DATA_DIR"));
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_PIPE ||
        tag.size() != 38 || !tag.starts_with(L"MD417_") ||
        tag.find_first_not_of(L"0123456789abcdef", 6) != std::wstring::npos ||
        Environment(L"MACDOCK_ISOLATED_FIXTURE") != L"1" || Environment(L"MACDOCK_DISABLE_WATCHDOG") != L"1" ||
        !offline_fixture::Valid(tag) || !data.is_absolute() || data.filename() != L"data" || data.parent_path().filename() != tag ||
        (mode != L"smoke" && mode != L"stress" && mode != L"burn")) return ERROR_ACCESS_DENIED;

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (!fixture_boundary::IsSealed()) return ERROR_ACCESS_DENIED;
    Emit("MacDock.Isolated.Island/2");
    Emit("MacDock.Offline.Seal/1");
    Emit("MacDock.Offline.Binary/1");
    HDESK previous = GetThreadDesktop(GetCurrentThreadId());
    SetLastError(ERROR_SUCCESS);
    HDESK isolated = CreateDesktopW(tag.c_str(), nullptr, nullptr, 0, DESKTOP_READOBJECTS |
        DESKTOP_WRITEOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_ENUMERATE, nullptr);
    const auto creation = GetLastError();
    if (!previous || !isolated || creation == ERROR_ALREADY_EXISTS || !Private(isolated, tag) ||
        !SetThreadDesktop(isolated)) {
        Emit("desktop_setup_failed creation=%lu error=%lu", creation, GetLastError());
        if (isolated) CloseDesktop(isolated);
        return ERROR_ACCESS_DENIED;
    }
    int code = 1;
    bool initialized = false;
    try {
        if (!Private(GetThreadDesktop(GetCurrentThreadId()), tag)) winrt::throw_hresult(E_ACCESSDENIED);
        Emit("inactive_desktop=1 source=synthetic capture=stub activation=stub");
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        initialized = true;
        Sample("start", 0);
        {
            IslandOfflineProbe probe;
            if (probe.Run(instance, tag, mode == L"burn" ? 1024 : mode == L"stress" ? 128 : 8)) code = 0;
        }
        Sample("destroyed", 0);
    } catch (const winrt::hresult_error& error) {
        Emit("hresult=%08X", static_cast<unsigned>(error.code().value));
        code = 2;
    } catch (...) {
        Emit("exception=1");
        code = 3;
    }
    if (initialized) winrt::uninit_apartment();
    const bool restored = SetThreadDesktop(previous) &&
                          GetThreadDesktop(GetCurrentThreadId()) == previous;
    const bool closed = restored && CloseDesktop(isolated);
    Emit("desktop_restored=%d desktop_closed=%d external_provider_attempts=%u",
         restored, closed, fixture_boundary::Attempts());
    if (!restored || !closed || fixture_boundary::Attempts()) code = 4;
    Emit("exit=%d", code);
    return code;
}
