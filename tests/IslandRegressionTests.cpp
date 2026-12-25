// Isolation is deliberate: these tests must never register a real hotkey or install an input hook.
#include "pch.h"
#include "app/Config.h"
#include "core/MathEvalLogic.h"
#include "shell/FileSearchLogic.h"
#include "shell/IslandInbox.h"
#include "shell/DoubleCtrlFocus.h"
#include "shell/IslandIpc.h"
#include "shell/IslandActionTickets.h"
#include "shell/NotificationActivation.h"
#include "shell/NotificationToastAction.h"
#include "ui/NotificationPress.h"
#include "ui/QueryIme.h"
#include <winrt/Windows.Data.Json.h>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <thread>

namespace island_test {
int checks = 0, failures = 0;
void Require(bool pass, const char* expression, int line) {
    ++checks;
    if (!pass) {
        ++failures;
        std::printf("FAIL:%d %s\n", line, expression);
    }
}
#define REQUIRE(expr) ::island_test::Require(!!(expr), #expr, __LINE__)
struct Key {
    UINT mods, vk;
    bool operator==(const Key&) const = default;
};
std::map<int, Key> registered;
int rejected = 0, accepted = 0, released = 0;
Key busy{}, cannotRelease{};
int Find(Key key) {
    for (auto [id, chord] : registered) if (key == chord) return id;
    return 0;
}
BOOL WINAPI Register(HWND, int id, UINT mods, UINT vk) {
    const Key key{mods & ~static_cast<UINT>(MOD_NOREPEAT), vk};
    if (key == busy || Find(key) || registered.count(id)) {
        ++rejected;
        SetLastError(ERROR_HOTKEY_ALREADY_REGISTERED);
        return FALSE;
    }
    ++accepted;
    registered[id] = key;
    return TRUE;
}
BOOL WINAPI Unregister(HWND, int id) {
    const auto found = registered.find(id);
    if (found != registered.end() && found->second == cannotRelease) {
        SetLastError(ERROR_BUSY);
        return FALSE;
    }
    if (!registered.erase(id)) {
        SetLastError(ERROR_HOTKEY_NOT_REGISTERED);
        return FALSE;
    }
    ++released;
    return TRUE;
}
HHOOK WINAPI NoHooks(int, HOOKPROC, HINSTANCE, DWORD) {
    std::abort(); // Running even a transient hook in this test would be a failure.
}
UINT WINAPI NoInput(UINT, LPINPUT, int) { std::abort(); }
SHORT WINAPI NoKey(int) { std::abort(); }
BOOL WINAPI NoCursor(LPPOINT) { std::abort(); }
HWND WINAPI NoForeground() { std::abort(); }
} // namespace island_test

#define RegisterHotKey island_test::Register
#define UnregisterHotKey island_test::Unregister
#define SetWindowsHookExW island_test::NoHooks
#define SendInput island_test::NoInput
#define GetAsyncKeyState island_test::NoKey
#define GetCursorPos island_test::NoCursor
#define GetForegroundWindow island_test::NoForeground
#include "shell/HotkeyManager.cpp"
#undef GetForegroundWindow
#undef GetCursorPos
#undef GetAsyncKeyState
#undef SendInput
#undef SetWindowsHookExW
#undef UnregisterHotKey
#undef RegisterHotKey

namespace island_test {
void ReproRegistration() {
    const Key launch{MOD_CONTROL | MOD_ALT, 'L'};
    const Key alt{MOD_CONTROL | MOD_SHIFT, VK_F8};
    const Key stage{MOD_ALT, 'Q'};
    const Key search{MOD_ALT, VK_SPACE};
    HotkeyManager manager;
    int fired = 0;
    manager.Initialize(reinterpret_cast<HWND>(1), [&](HotkeyAction) { ++fired; });
    REQUIRE(registered.empty());
    manager.SetHotkeysEnabled(true);
    const int old = Find(launch);
    REQUIRE(old != 0);
    const int before = accepted;
    busy = alt;
    manager.ConfigureLaunchpadHotkey(L"ctrl+shift+f8");
    REQUIRE(rejected == 1);
    REQUIRE(Find(launch) == old);
    REQUIRE(accepted == before);
    busy = {};
    manager.SetGameModeSuspended(true);
    REQUIRE(registered.empty());
    REQUIRE(!manager.HandleHotkeyMessage(old));
    REQUIRE(fired == 0);
    manager.SetGameModeSuspended(false);
    REQUIRE(Find(launch) != 0 && Find(alt) == 0);
    manager.SetHotkeysEnabled(false);
    manager.ConfigureStageSwitcher(true, L"alt+q");
    REQUIRE(Find(stage) != 0);
    manager.ConfigureQuickSearchHotkey(true, L"alt+space");
    REQUIRE(Find(search) != 0);
    REQUIRE(Find(stage) != 0);
    manager.ConfigureStageSwitcher(true, L"alt+q");
    manager.ConfigureStageSwitcher(true, L"alt+q");
    REQUIRE(manager.RegisteredHotkeyCount() == static_cast<int>(registered.size()));
    const int qs = Find(search);
    manager.DisableAll();
    REQUIRE(registered.empty());
    REQUIRE(!manager.HandleHotkeyMessage(qs));
    REQUIRE(fired == 0);
}
LPARAM Message(Key key) { return MAKELPARAM(key.mods, key.vk); }
void ChangeAndRestart() {
    const Key launch{MOD_CONTROL | MOD_ALT, 'L'}, alt{MOD_CONTROL | MOD_SHIFT, VK_F8};
    const Key quick{MOD_ALT, VK_SPACE}, spot{MOD_CONTROL | MOD_ALT, 'F'};
    DockConfig live, disk;
    int saves = 0, fired = 0;
    HotkeyAction last{};
    const auto save = [&](const DockConfig& proposal) { disk = proposal; ++saves; return true; };
    const auto fail = [](const DockConfig&) { return false; };
    auto callback = [&](HotkeyAction act) { ++fired; last = act; };
    {
        HotkeyManager manager;
        manager.Initialize(reinterpret_cast<HWND>(1), callback);
        manager.ConfigureBindings(live);
        REQUIRE(registered.empty() && !manager.HasActiveLowLevelHooks());
        live.enableGlobalHotkeys = true;
        live.enableDoubleCtrlSearch = true;
        live.quickSearchHotkey = L"alt+space";
        manager.ConfigureBindings(live);
        REQUIRE(registered.size() == 8);
        const int stableSpot = Find(spot), stableQuick = Find(quick), original = Find(launch);
        REQUIRE(stableSpot && stableQuick && original);
        DockConfig edit = live;
        edit.launchpadHotkey = L"ctrl+shift+f8";
        busy = alt;
        REQUIRE(!manager.CommitSettings(live, edit, save).empty());
        REQUIRE(live.launchpadHotkey == L"ctrl+alt+l" && !saves && Find(launch) == original);
        busy = {};
        REQUIRE(!manager.CommitSettings(live, edit, fail).empty());
        REQUIRE(live.launchpadHotkey == L"ctrl+alt+l" && !saves && Find(launch) == original && !Find(alt));
        edit.launchpadHotkey = live.quickSearchHotkey;
        REQUIRE(!manager.CommitSettings(live, edit, save).empty());
        edit.launchpadHotkey = live.spotlightHotkey;
        REQUIRE(!manager.CommitSettings(live, edit, save).empty());
        edit.launchpadHotkey = L"ctrl+alt+left";
        edit.enableSnapHotkeys = true;
        REQUIRE(!manager.CommitSettings(live, edit, save).empty());
        REQUIRE(saves == 0 && Find(launch) == original && registered.size() == 8);
        for (int i = 0; i < 101; ++i) {
            const bool forward = i % 2 == 0;
            const Key old = forward ? launch : alt, next = forward ? alt : launch;
            int stale = Find(old);
            edit = live;
            edit.launchpadHotkey = forward ? L"ctrl+shift+f8" : L"ctrl+alt+l";
            edit.quickNote = L"obsolete snapshot";
            REQUIRE(manager.CommitSettings(live, edit, save).empty());
            REQUIRE(saves == i + 1 && disk.launchpadHotkey == edit.launchpadHotkey);
            REQUIRE(live.quickNote != edit.quickNote && disk.quickNote == live.quickNote);
            manager.ConfigureBindings(live);
            REQUIRE(registered.size() == 8 && !Find(old) && Find(next));
            REQUIRE(Find(spot) == stableSpot && Find(quick) == stableQuick);
            REQUIRE(!manager.HandleHotkeyMessage(stale, Message(old)));
            REQUIRE(!manager.HandleHotkeyMessage(Find(next), Message(old)));
            REQUIRE(!manager.HandleHotkeyMessage(Find(next), 0));
            REQUIRE(manager.HandleHotkeyMessage(Find(next), Message(next)) && last == HotkeyAction::Launchpad);
            REQUIRE(manager.HandleHotkeyMessage(stableQuick, Message(quick)) && last == HotkeyAction::QuickSearch);
            REQUIRE(manager.HandleHotkeyMessage(stableSpot, Message(spot)) && last == HotkeyAction::Spotlight);
            REQUIRE(fired == (i + 1) * 3);
        }
        manager.DisableAll();
        REQUIRE(registered.empty());
    }
    {
        HotkeyManager restarted;
        restarted.Initialize(reinterpret_cast<HWND>(2), callback);
        restarted.ConfigureBindings(disk);
        REQUIRE(Find(alt) && !Find(launch) && registered.size() == 8);
        REQUIRE(restarted.HandleHotkeyMessage(Find(alt), Message(alt)) && last == HotkeyAction::Launchpad);
        for (int i = 0; i < 100; ++i) {
            int stale = Find(alt);
            restarted.SetGameModeSuspended(true);
            REQUIRE(registered.empty() && !restarted.HandleHotkeyMessage(stale, Message(alt)));
            restarted.SetGameModeSuspended(false);
            REQUIRE(Find(alt) && !Find(launch) && registered.size() == 8);
            REQUIRE(!restarted.HandleHotkeyMessage(stale, Message(alt)));
        }
        DockConfig edit = live;
        edit.enableGlobalHotkeys = false;
        REQUIRE(restarted.CommitSettings(live, edit, save).empty());
        REQUIRE(registered.size() == 1 && Find(quick));
        edit.enableGlobalHotkeys = true;
        busy = alt;
        REQUIRE(!restarted.CommitSettings(live, edit, save).empty());
        REQUIRE(!live.enableGlobalHotkeys && !disk.enableGlobalHotkeys && registered.size() == 1 && Find(quick));
        restarted.ConfigureBindings(edit);  // Startup: one occupied binding must not suppress all other keys.
        REQUIRE(!restarted.RegistrationWarning().empty() && registered.size() == 7 && !Find(alt));
        busy = {};
        restarted.ConfigureBindings(edit);
        REQUIRE(restarted.RegistrationWarning().empty() && registered.size() == 8 && Find(alt));
    }
}

void RegistrationFailures() {
    const Key launch{MOD_CONTROL | MOD_ALT, 'L'};
    const Key replacement{MOD_CONTROL | MOD_SHIFT, VK_F8};
    int writes = 0, hits = 0;
    HotkeyManager manager;
    manager.Initialize(reinterpret_cast<HWND>(3), [&](HotkeyAction) { ++hits; });
    DockConfig live;
    live.enableGlobalHotkeys = true;
    busy = launch;
    manager.ConfigureBindings(live);
    REQUIRE(!manager.RegistrationWarning().empty() && !Find(launch));
    auto save = [&](const DockConfig&) { ++writes; return true; };
    auto edit = live;
    // Re-recording a previously occupied key isn't proof that registration succeeded.
    REQUIRE(!manager.CommitSettings(live, edit, save).empty());
    REQUIRE(!writes && !Find(launch));
    edit.spotlightHotkey = L"ctrl+shift+f9";
    REQUIRE(manager.CommitSettings(live, edit, save).empty());
    REQUIRE(Find({MOD_CONTROL | MOD_SHIFT, VK_F9}) != 0 && !Find(launch));
    busy = {};
    manager.ConfigureBindings(live);
    const int old = Find(launch);
    REQUIRE(old && manager.RegistrationWarning().empty());

    edit = live;
    edit.launchpadHotkey = L"ctrl+shift+f8";
    cannotRelease = replacement;
    REQUIRE(!manager.CommitSettings(live, edit, [](const DockConfig&) { return false; }).empty());
    REQUIRE(Find(launch) == old && Find(replacement) && !manager.RegistrationWarning().empty());
    REQUIRE(!manager.HandleHotkeyMessage(Find(replacement), Message(replacement)));
    REQUIRE(manager.HandleHotkeyMessage(old, Message(launch)) && hits == 1);
    cannotRelease = {};
    manager.ConfigureBindings(live);
    REQUIRE(!Find(replacement) && Find(launch) == old && manager.RegistrationWarning().empty());

    cannotRelease = launch;
    REQUIRE(manager.CommitSettings(live, edit, save).empty());
    REQUIRE(!manager.RegistrationWarning().empty() && Find(launch) == old && Find(replacement));
    REQUIRE(!manager.HandleHotkeyMessage(old, Message(launch)));
    REQUIRE(manager.HandleHotkeyMessage(Find(replacement), Message(replacement)) && hits == 2);
    cannotRelease = {};
    manager.ConfigureBindings(live);
    REQUIRE(!Find(launch) && manager.RegistrationWarning().empty());
    edit = live;
    edit.launchpadHotkey = L"ctrl+alt+l";
    bool failure = false;
    try {
        failure = !manager.CommitSettings(live, edit, [](const DockConfig&) -> bool {
            throw std::runtime_error("simulated configuration writer failure");
        }).empty();
    } catch (...) {
        REQUIRE(false);
    }
    REQUIRE(failure && !Find(launch) && Find(replacement));
    REQUIRE(live.launchpadHotkey == L"ctrl+shift+f8");
    manager.DisableAll();
    REQUIRE(registered.empty() && !manager.RegisteredHotkeyCount());
}

void SearchAndInbox() {
    using Detector = file_search_logic::DoubleCtrlDetector;
    using E = Detector::Event;
    Detector detector;
    for (int round = 1; round <= 100; ++round) {
        const auto start = 2000ULL * round;
        REQUIRE(!detector.Process(E::CtrlDown, start));
        REQUIRE(!detector.Process(E::CtrlUp, start + 1));
        REQUIRE(!detector.Process(E::CtrlDown, start + 2));
        REQUIRE(detector.Process(E::CtrlUp, start + 3));
        REQUIRE(!detector.Process(E::CtrlDown, start + 500));
        REQUIRE(!detector.Process(E::OtherKey, start + 501)); // IME or simultaneous key.
        REQUIRE(!detector.Process(E::CtrlUp, start + 502));
        REQUIRE(!detector.Process(E::CtrlDown, start + 503));
        REQUIRE(!detector.Process(E::CtrlUp, start + 504));
        detector.Reset();
        REQUIRE(math_eval::EvaluateExpression(L"100+10%").copyValue == L"110");
        REQUIRE(math_eval::EvaluateExpression(L"100%+3").copyValue == L"4");
        REQUIRE(math_eval::EvaluateExpression(L"5%2").copyValue == L"1");
        island_inbox::Inbox inbox;
        for (int n = 1; n <= 9; ++n) {
            std::wstring k = std::to_wstring(n);
            REQUIRE(inbox.Push({k, L"synthetic", L"", k, 0, start, true}));
            REQUIRE(inbox.Count() == static_cast<size_t>(std::min(n, 8)));
        }
        for (int n = 0; n < 32; ++n) {
            REQUIRE(inbox.Top().key == std::to_wstring(9 - (n % 8)));
            REQUIRE(inbox.Rotate(true) && inbox.Count() == 8);
        }
        for (int n = 0; n < 32; ++n) {
            REQUIRE(inbox.Rotate(false) && inbox.Count() == 8);
            REQUIRE(inbox.Top().key == std::to_wstring(2 + (n % 8)));
        }
        REQUIRE(!inbox.Push({L"stale", L"late", L"", L"", 0, start - 1, false}));
        REQUIRE(inbox.Count() == 8 && inbox.Top().key == L"9");
    }
}
namespace focus_test {
std::mutex gate;
std::condition_variable cv;
bool entered = false, release = false;
std::atomic_int calls{0};
double_ctrl_focus::Outcome Blocking() {
    ++calls;
    std::unique_lock lock(gate);
    entered = true;
    cv.notify_all();
    if (!cv.wait_for(lock, std::chrono::seconds(5), [] { return release; })) return {};
    return {true, true, false};
}
double_ctrl_focus::Outcome Fresh() {
    ++calls;
    return {true, false, true};
}
}  // namespace focus_test

void FocusProbeRegression() {
    using double_ctrl_focus::Probe;
    using namespace focus_test;
    REQUIRE(!Probe::Try(Fresh, 0).completed && calls == 0);
    double_ctrl_focus::Outcome answer;
    std::thread request([&] { answer = Probe::Try(Blocking, 5000); });
    {
        std::unique_lock lock(gate);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(3), [] { return entered; }));
    }
    if (Probe::Busy()) {
        for (int n = 0; n < 100; ++n) REQUIRE(!Probe::Try(Fresh, 1000).completed && calls == 1);
    } else {
        REQUIRE(false);
    }
    {
        std::lock_guard lock(gate);
        release = true;
    }
    cv.notify_all();
    request.join();
    REQUIRE(answer.completed && answer.editable && !Probe::Busy());
    const auto next = Probe::Try(Fresh, 3000);
    REQUIRE(next.completed && !next.editable && next.knownNonEditable && calls == 2);
}
void SearchIme() {
    using namespace query_ime;
    constexpr LPARAM candidates=ISC_SHOWUICANDIDATEWINDOW|0x0e;
    REQUIRE(InlineContext(ISC_SHOWUICOMPOSITIONWINDOW|candidates)==candidates);
    REQUIRE(InlineContext(candidates)==candidates);
    REQUIRE(InlineContext(0)==0);
    REQUIRE(InlineContext(ISC_SHOWUIGUIDELINE|ISC_SHOWUICOMPOSITIONWINDOW)==ISC_SHOWUIGUIDELINE);
    for (auto mode : {Mode::Direct, Mode::DefaultChars}) {
        text_edit::TextEditState edit;
        std::wstring query = L"A-old-B";
        edit.anchor = 2;
        edit.caret = 5;
        std::wstring committed = L"\u4e2d";
        std::wstring preview = L"zhong";
        auto read = [&](DWORD field, void* destination, DWORD capacity) {
            const auto& value = field == GCS_RESULTSTR ? committed : preview;
            const auto bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
            if (destination && capacity >= bytes) std::memcpy(destination, value.data(), bytes);
            return static_cast<LONG>(bytes);
        };
        auto c = Apply(query, edit, 64, GCS_COMPSTR, mode, read);
        REQUIRE(!c.committed && c.redraw && c.handled == (mode == Mode::Direct));
        REQUIRE(query == L"A-old-B" && edit.HasSelection() && edit.imeComp == preview);
        REQUIRE(OwnsKey(edit, VK_RETURN) && OwnsKey(edit, VK_ESCAPE) && OwnsKey(edit, VK_BACK));
        REQUIRE(OwnsKey(edit, VK_UP) && OwnsKey(edit, VK_NEXT) && !OwnsKey(edit, 'M'));
        preview = L"wen";
        c = Apply(query, edit, 64, GCS_COMPSTR | GCS_RESULTSTR, mode, read);
        REQUIRE(c.committed && c.handled && c.redraw);
        REQUIRE(query == L"A-\u4e2d-B" && edit.caret == 3 && !edit.HasSelection() && edit.imeComp == preview);
        committed = L"\u6587";
        c = Apply(query, edit, 64, GCS_RESULTSTR, mode, read);
        if (mode == Mode::DefaultChars) {
            REQUIRE(!c.handled && !c.committed);
            REQUIRE(text_edit::InsertChar(query, edit, committed.front(), 64));
        } else {
            REQUIRE(c.handled && c.committed);
        }
        REQUIRE(query == L"A-\u4e2d\u6587-B" && edit.imeComp.empty() && !OwnsKey(edit, VK_RETURN));
        edit.imeComp = L"staged";
        const auto before = query;
        for (LONG size : {-1L, 1L, 65538L}) {
            c = Apply(query, edit, 64, GCS_COMPSTR | GCS_RESULTSTR, mode,
                      [=](DWORD, void*, DWORD) { return size; });
            REQUIRE(!c.handled && !c.committed && query == before && edit.imeComp == L"staged");
        }
        c = Apply(query, edit, 64, GCS_COMPSTR | GCS_RESULTSTR, mode,
                  [](DWORD, void* b, DWORD) { return b ? -1L : 4L; });
        REQUIRE(!c.handled && !c.committed && query == before);
        preview = L"new";
        committed = std::wstring{0xd83d, 0xde03};
        c = Apply(query, edit, query.size() + 1, GCS_COMPSTR | GCS_RESULTSTR, mode, read);
        REQUIRE(c.handled && !c.committed && edit.imeComp == preview && query == before);
        preview.clear();
        c = Apply(query, edit, 64, GCS_COMPSTR, mode, read);
        REQUIRE(edit.imeComp.empty() && !OwnsKey(edit, VK_ESCAPE));
    }
}
void NotificationGestures() {
    using namespace notification_click;
    Press press;
    SystemNotificationItem first;
    first.id = 123;
    first.appId = L"synthetic";
    first.targetHwnd = 4321;
    first.targetProof = {4321, 88, 9, 17};
    first.launchUri = L"ms-settings:autoplay";
    first.declaredLaunch = true;
    for (const auto part : {Part::Banner, Part::BannerClose, Part::BannerMenu, Part::Card, Part::CardClose,
                            Part::CardMute, Part::CardMenu, Part::DetailOpen, Part::DetailClear, Part::DetailMute}) {
        REQUIRE(!PointerEvent(press, true).Click(part, first));
        REQUIRE(PointerEvent(press, false).Click(part, first));
        REQUIRE(!PointerEvent(press, false).Click(part, first));
        REQUIRE(!PointerEvent(press, true).Click(part, first));
        press.Cancel();
        REQUIRE(!PointerEvent(press, false).Click(part, first));
        REQUIRE(!PointerEvent(press, true).Click(part, first));
        REQUIRE(!PointerEvent(press, false).Click(Part::ClearAll));
        REQUIRE(!PointerEvent(press, false).Click(part, first));
        for (int change = 0; change < 13; ++change) {
            auto other = first;
            switch (change) {
                case 0: other.id++; break;
                case 1: other.winrtId++; break;
                case 2: other.appId += L"2"; break;
                case 3: other.targetHwnd++; break;
                case 4: other.launchUri.clear(); break;
                case 5: other.declaredLaunch = false; break;
                case 6: other.arrivalFileTime++; break;
                case 7: other.title = L"new"; break;
                case 8: other.body = L"new"; break;
                case 9: other.exePath = L"Z:\\fixture\\test.exe"; break;
                case 10: ++other.targetProof.epoch; break;
                case 11: ++other.targetProof.pid; break;
                case 12: ++other.targetProof.tid; break;
            }
            REQUIRE(!PointerEvent(press, true).Click(part, first));
            REQUIRE(!PointerEvent(press, false).Click(part, other));
        }
    }
    REQUIRE(!PointerEvent(press, true).Click(Part::ClearAll));
    REQUIRE(PointerEvent(press, false).Click(Part::ClearAll));
    REQUIRE(!PointerEvent(press, true).Click(Part::Card, first));
    (void)PointerEvent(press, false);  // released on blank space
    REQUIRE(!PointerEvent(press, false).Click(Part::Card, first));
}
void FullscreenRecovery() {
    island_ipc::HostFullscreen mode;
    for (int cycle = 0; cycle < 100; ++cycle) {
        const auto old = mode.Stamp();
        REQUIRE(old != 0 && old != 1 && !mode.Active());
        REQUIRE(mode.Apply(true, old, true) && mode.Active());
        mode.Disconnected();
        REQUIRE(!mode.Active());
        REQUIRE(!mode.Apply(true, old, false) && !mode.Active());
        REQUIRE(!mode.Apply(true, 1, false) && !mode.Active());
        REQUIRE(!mode.Apply(true, old, true) && !mode.Active());
        REQUIRE(mode.Apply(true, mode.Stamp(), true) && mode.Active());
        REQUIRE(!mode.Apply(false, old, true) && mode.Active());
        REQUIRE(mode.Apply(false, 0, true) && !mode.Active());
        REQUIRE(mode.Apply(true, 1, true) && mode.Active());
        REQUIRE(mode.Apply(false, mode.Stamp(), true) && !mode.Active());
    }
}
void PendingNotifications() {
    island_inbox::PendingFrames pending;
    for (int round = 0; round < 100; ++round) {
        pending.Event("A1");
        pending.Clear(L"A");
        pending.Event("A2");
        pending.Event("B1");
        pending.Clear(L"B");
        pending.Event("");
        pending.Clear(L"");
        const auto batch = pending.Take();
        REQUIRE(batch.size() == 5);
        if (batch.size() == 5) {
            REQUIRE(batch[0].event == "A1");
            REQUIRE(batch[1].cleared == L"A");
            REQUIRE(batch[2].event == "A2");
            REQUIRE(batch[3].event == "B1");
            REQUIRE(batch[4].cleared == L"B");
        }
        REQUIRE(pending.Take().empty());
    }
    for (int i = 0; i < 1000; ++i) pending.Event(std::to_string(i));
    const auto burst = pending.Take();
    REQUIRE(burst.size() == 96 && burst.front().event == "904" && burst.back().event == "999");
}
namespace na = notification_activation;
struct FakeOpener {
    int packages = 0, files = 0, ids = 0, protocols = 0;
    bool available = true;
    bool Package(const std::wstring&) { ++packages; return available; }
    bool Executable(const std::wstring&) { ++files; return available; }
    bool RegisteredId(const std::wstring&) { ++ids; return available; }
    bool Protocol(const std::wstring&) { ++protocols; return available; }
};
void NotificationTargets() {
    using na::Kind;
    using na::Route;
    using na::Source;
    const std::wstring sketch = L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App";
    const std::wstring calc = L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App";
    const std::wstring desktop = LR"(D:\应用 程序\示例.exe)";
    REQUIRE(Source(sketch).kind == Kind::Package);
    REQUIRE(Source(L"shell:AppsFolder\\" + sketch).value == sketch);
    REQUIRE(Source(calc).kind == Kind::Package);
    REQUIRE(Source(desktop).kind == Kind::Executable);
    REQUIRE(Source(L"Contoso.Desktop.Reader").kind == Kind::RegisteredId);
    REQUIRE(Source(L"Windows.SystemToast.WindowsUpdate").value == L"ms-settings:windowsupdate");
    REQUIRE(Source(L"Windows.SystemToast.AutoPlay").value == L"ms-settings:autoplay");
    REQUIRE(Source(L"Windows.SystemToast.SecurityAndMaintenance").value == L"windowsdefender:");
    REQUIRE(Source(L"ms-settings:bluetooth").kind == Kind::Protocol);
    REQUIRE(na::SourceHint(sketch, desktop) == sketch);
    REQUIRE(na::SourceHint(L"Other.App", desktop) == desktop);
    REQUIRE(na::SourceHint(L"Windows.SystemToast.AutoPlay", desktop) == L"Windows.SystemToast.AutoPlay");
    REQUIRE(na::ChooseRoute(L"snippingtool", Source(sketch), false) == Route::Direct);
    REQUIRE(na::ChooseRoute(L"snippingtool", Source(sketch), true) == Route::Direct);
    REQUIRE(na::ChooseRoute(L"wechat", Source(sketch), false) == Route::Direct);
    REQUIRE(na::ChooseRoute(L"qq", Source(desktop), false) == Route::Relay);
    REQUIRE(na::ChooseRoute(L"wechat", Source(desktop), false) == Route::Messenger);
    REQUIRE(na::ChooseRoute(L"qq", Source(desktop), true) == Route::Messenger);
    REQUIRE(na::ChooseRoute(L"macdock_bug", Source(L""), false) == Route::Relay);
    REQUIRE(na::ChooseRoute(L"missing", Source(L""), false) == Route::Direct);
    for (const wchar_t* bad : {L"", L"   ", L"broken!App", L"Contoso_abc!", L"!App", L"Contoso_abc!!App",
                              L"Contoso_abc!A|B", L"app.exe", L"app.exe -args", L"file:///missing.exe",
                              L"shell:Downloads", L"shell:AppsFolder\\..\\Other", L"ms-unknown:command",
                              L"ms-settings:foo?arguments", L"https://example.invalid/page", L"../tool.exe",
                              LR"(D:\bad.exe /x)", LR"(D:\a\..\b.exe)", LR"(\\server\test.exe)",
                              LR"(D:\a.exe:other.exe)", LR"(D:\a.exe|more.exe)", LR"(D:\run.cmd)"}) {
        REQUIRE(Source(bad).kind == Kind::Unavailable);
    }
    auto invalid = desktop; invalid.push_back(0); invalid += desktop;
    REQUIRE(Source(invalid).kind == Kind::Unavailable);
    island_ipc::ActionTickets tickets;
    using Tickets = island_ipc::ActionTickets;
    std::wstring receivedKey, receivedHint;
    const auto take = [&](const std::wstring& payload, uint64_t now) {
        return tickets.Take(payload, now, receivedKey, receivedHint);
    };
    const std::wstring id = L"qq", similar = L"qqmusic";
    for (uint64_t i = 1; i <= 100; ++i) {
        const auto now = i * (Tickets::kLifetimeMs + 1);
        const auto expired = tickets.Issue(id, desktop, now);
        REQUIRE(!expired.empty() && !take(expired, now + Tickets::kLifetimeMs));
        const auto first = tickets.Issue(id, desktop, now);
        const auto current = tickets.Issue(id, desktop, now + 1);
        REQUIRE(!first.empty() && !current.empty() && first != current);
        REQUIRE(!take(first, now + 1) && !take(similar + L"|" + desktop, now + 1));
        REQUIRE(!take(current, now)); // timestamp rolls back; discard the stale request
        const auto valid = tickets.Issue(id, desktop, now + 1);
        REQUIRE(!take(id + L"|" + desktop + L".other", now + 2));
        REQUIRE(!take(id + L"|" + desktop + L"|", now + 2));
        REQUIRE(take(valid, now + Tickets::kLifetimeMs) && receivedKey == id && receivedHint == desktop);
        REQUIRE(!take(valid, now + Tickets::kLifetimeMs) && !take(id + L"|" + desktop, now + Tickets::kLifetimeMs));
        const auto legacy = tickets.Issue(id, desktop, now + 1);
        REQUIRE(take(id + L"|" + desktop, now + 2) && receivedKey == id && receivedHint == desktop);
        REQUIRE(!take(legacy, now + 3));
        const auto cleared = tickets.Issue(similar, desktop, now + 1);
        tickets.Forget(similar);
        REQUIRE(!take(cleared, now + 2));
        const auto receipt = tickets.Issue(id, desktop, now + 1);
        using winrt::Windows::Data::Json::JsonObject;
        const auto raw = island_ipc::BuildLiveEventFrame(i, L"im", id, L"demo", desktop, L"", L"", 0, receipt);
        auto evt = JsonObject::Parse(winrt::to_hstring(raw));
        const auto action = island_ipc::BuildConfigSetStrFrame(L"wakeTrayApp", std::wstring(evt.GetNamedString(L"ticket")));
        const auto reply = JsonObject::Parse(winrt::to_hstring(action));
        REQUIRE(action.find(".exe") == std::string::npos);
        REQUIRE(take(std::wstring(reply.GetNamedString(L"v")), now + 2));
        REQUIRE(receivedKey == id && receivedHint == desktop);
        const auto unchanged = island_ipc::BuildLiveEventFrame(i, L"im", id, L"demo", desktop, L"", L"", 0);
        REQUIRE(!JsonObject::Parse(winrt::to_hstring(unchanged)).HasKey(L"ticket"));
    }
    const auto evicted = tickets.Issue(id, desktop, 1000);
    for (int i = 0; i < 33; ++i) tickets.Issue(std::to_wstring(i), desktop, 1000);
    REQUIRE(!take(evicted, 1001));
    island_inbox::Inbox repeated;
    REQUIRE(repeated.Push({L"qq",L"QQ",desktop,L"same",0,1000,true,L"first"}));
    REQUIRE(!repeated.Push({L"qq",L"QQ",desktop,L"same",0,1001,true,L"fresh"}));
    REQUIRE(repeated.Count() == 1 && repeated.Top().ticket == L"fresh");
    for (uint64_t cycle = 1; cycle <= 100; ++cycle) {
        island_inbox::Inbox swapTarget;
        const std::wstring second = LR"(D:\fixture\other\example.exe)";
        const auto now = cycle * 10000;
        const auto firstTicket = tickets.Issue(id, desktop, now);
        REQUIRE(swapTarget.Push({id, L"Fixture", desktop, L"detailed", 0, now, true, firstTicket}));
        const auto refreshed = tickets.Issue(id, desktop, now + 1);
        REQUIRE(!swapTarget.Push({id, L"Fixture", desktop, L"brief", 0, now + 1, false, refreshed}));
        REQUIRE(swapTarget.Top().text == L"detailed" && swapTarget.Top().ticket == refreshed);
        REQUIRE(!swapTarget.Push({id, L"Fixture", second, L"unbound", 0, now + 2, false}));
        REQUIRE(swapTarget.Top().exe == desktop && swapTarget.Top().ticket == refreshed);
        const auto replaced = tickets.Issue(id, second, now + 3);
        REQUIRE(swapTarget.Push({id, L"Fixture", second, L"second", 0, now + 3, false, replaced}));
        REQUIRE(swapTarget.Count() == 1 && swapTarget.Top().exe == second && swapTarget.Top().ticket == replaced);
        REQUIRE(!take(firstTicket, now + 4) && !take(refreshed, now + 4));
        REQUIRE(take(swapTarget.Top().ticket, now + 4) && receivedKey == id && receivedHint == second);
        REQUIRE(!take(replaced, now + 4));
    }
    na::AlertPress press;
    for (int i = 0; i < 100; ++i) {
        press.Present(press.BeginFrame(), true);
        press.Down();
        REQUIRE(press.Matches());
        press.Changed(); // new alert, removal or wheel selection
        REQUIRE(!press.Matches());
        press.Present(press.BeginFrame(), true);
        REQUIRE(!press.Matches());
        auto before = press.BeginFrame();
        press.Changed();
        press.Present(before, true);
        press.Down();
        REQUIRE(!press.Matches());
        press.Present(press.BeginFrame(), false);
        press.Down();
        REQUIRE(!press.Matches());
    }
    FakeOpener fake;
    REQUIRE(!na::Dispatch(Source(L"unknown"), fake));
    REQUIRE(na::Dispatch(Source(desktop), fake));
    REQUIRE(na::Dispatch(Source(L"Contoso.Desktop.Reader"), fake));
    REQUIRE(na::Dispatch(Source(L"ms-settings:windowsupdate"), fake));
    fake.available = false;
    REQUIRE(!na::Dispatch(Source(desktop), fake));
    const int previousFiles = fake.files;
    const auto uri = L"https://example.invalid/not-an-action";
    for (int i = 1; i <= 100; ++i) {
        const auto& appIdentity = i % 2 == 0 ? calc : sketch;
        auto raw = island_ipc::BuildLiveEventFrame(i, L"im", L"synthetic", L"测试", na::SourceHint(appIdentity, desktop),
                                                    L"提示", uri, 0);
        const auto json = winrt::Windows::Data::Json::JsonObject::Parse(winrt::to_hstring(raw));
        const auto target = Source(std::wstring(json.GetNamedString(L"exePath")));
        REQUIRE(target.kind == Kind::Package && target.value == appIdentity);
        REQUIRE(na::ChooseRoute(L"synthetic", target, false) == Route::Direct);
        fake.available = i % 3 != 0;
        REQUIRE(na::Dispatch(target, fake) == fake.available);
        REQUIRE(fake.files == previousFiles && fake.ids == 1 && fake.protocols == 1 && fake.packages == i);
    }
    REQUIRE(na::DeclaredToastUri(L"<toast><text>https://example.invalid/a</text></toast>").empty());
    REQUIRE(na::DeclaredToastUri(L"<toast launch='https://example.invalid/a&amp;b'/>") ==
            L"https://example.invalid/a&b");
    REQUIRE(na::DeclaredToastUri(L"<toast launch='ms-settings:windowsupdate'/>") == L"ms-settings:windowsupdate");
    REQUIRE(na::DeclaredToastUri(L"<toast launch='open https://example.invalid/a'/>").empty());
    REQUIRE(na::DeclaredToastUri(L"<toast launch='file:///D:/test.exe'/>").empty());
    REQUIRE(na::DeclaredToastUri(L"<toast><actions><action activationType='protocol' "
                                  L"arguments='ms-settings:windowsupdate'/></actions></toast>").empty());
    REQUIRE(na::DeclaredToastUri(L"<toast launch='ms-settings:windowsupdate'>").empty());
    REQUIRE(!na::SameNotification(13, sketch, 14, sketch));
    REQUIRE(!na::SameNotification(13, sketch, 13, calc));
    REQUIRE(!na::SameNotification(0, sketch, 0, sketch));
    REQUIRE(!na::SameNotification(13, L"", 13, L""));
    REQUIRE(na::SameNotification(13, sketch, 13, sketch));
    REQUIRE(na::SameNotification(13, L"Test", 13, L"test"));
}
} // namespace island_test

int main() {
    using namespace island_test;
    ReproRegistration();
    ChangeAndRestart();
    RegistrationFailures();
    SearchAndInbox();
    PendingNotifications();
    FullscreenRecovery();
    NotificationGestures();
    SearchIme();
    FocusProbeRegression();
    winrt::init_apartment();
    NotificationTargets();
    winrt::uninit_apartment();
    REQUIRE(registered.empty());
    REQUIRE(accepted == released);
    std::printf("IslandRegressionTests checks=%d failures=%d registered=%d released=%d busy=%d\n",
                checks, failures, accepted, released, rejected);
    return failures == 0 ? 0 : 1;
}
