#include "pch.h"
#include "shell/ActivationClick.h"
#include "shell/AppResolver.h"
#include "shell/ActivationPolicy.h"
#include "shell/ActivationTray.h"
#include "shell/ActivationClose.h"

#include <cstdio>

namespace {
int checks = 0;
int failures = 0;
void Check(bool condition, const char* scenario) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", scenario);
    }
}

void TestSlotClicks() {
    using namespace activation_click;
    DockConfig config;
    config.iconSize = 48.0f;
    config.iconSpacing = 8.0f;
    std::vector<DockSlotInput> slots(2);
    auto frame = DockLayout::Compute(slots, 512, 120, config);
    std::vector<uint64_t> ids{11, 22};
    const auto identityAt = [&](int index) -> uint64_t {
        return index >= 0 && static_cast<size_t>(index) < ids.size() ? ids[index] : 0;
    };
    const auto& b = frame.items.at(1);
    Check(Hit(frame, b.x + 1.0f, b.centerY) == 1, "counterexample: released on B");
    Check(Release(frame, 11, b.x + 1.0f, b.centerY, identityAt) == -1, "A down then B up in A tolerance");
    Check(Release(frame, 0, b.centerX, b.centerY, identityAt) == -1, "capture cancelled / orphan up");
    Check(Release(frame, 22, b.centerX, b.centerY, identityAt) == 1, "stable press");
    ids[1] = 33;
    Check(Release(frame, 22, b.centerX, b.centerY, identityAt) == -1, "replaced pointer/index");
    ids = {33, 11};
    Check(Release(frame, 11, b.centerX, b.centerY, identityAt) == 1, "identity moved with layout");
    ids.resize(1);
    Check(Release(frame, 11, b.centerX, b.centerY, identityAt) == -1, "id missing from source");
    Check(!Matches(0, 0) && !Matches(11, 33) && Matches(11, 11), "mirror stale source token");
    Check(Release(frame, 33, -1000, -1000, identityAt) == -1, "release outside");
    ids = {11, 22};
    slots[1].shiftX = -25.0f;
    frame = DockLayout::Compute(slots, 512, 120, config);
    const auto& crossing = frame.items.at(1);
    Check(Hit(frame, crossing.x + 1.0f, crossing.centerY) == 1, "painted B covers A while crossing");
    Check(Release(frame, 11, crossing.x + 1.0f, crossing.centerY, identityAt) == -1, "A covered by B");
    slots[1].shiftX = 0;
    slots[1].appearance = 0;
    frame = DockLayout::Compute(slots, 512, 120, config);
    const auto& hidden = frame.items.at(1);
    Check(Hit(frame, hidden.centerX, hidden.centerY) != 1, "collapsed icon cannot steal a click");

    slots.resize(5);
    slots[1].appearance = 1;
    slots[2].kind = DockSlotKind::Separator;
    slots[3].kind = DockSlotKind::Recent;
    slots[4].kind = DockSlotKind::Minimized;
    ids = {11, 22, 0, 44, 55};
    for (auto edge : {L"bottom", L"top", L"left", L"right"}) {
        config.dockPosition = edge;
        for (float scale : {1.0f, 1.45f, 1.85f}) {
            slots[1].scale = scale;
            slots[3].jumpOffset = scale * 4;
            frame = DockLayout::Compute(slots, 512, 512, config);
            for (float dpi : {1.0f, 1.25f, 1.5f, 1.75f, 2.0f}) {
                const auto dip = [dpi](float coordinate, int origin) {
                    const int pixel = origin + static_cast<int>(std::lround(coordinate * dpi));
                    return static_cast<float>(pixel - origin) / dpi;
                };
                for (int origin : {-3072, 0, 1920}) {
                    for (int i : {0, 1, 3, 4}) {
                        const auto& icon = frame.items.at(i);
                        const float x = dip(icon.centerX, origin);
                        const float y = dip(icon.centerY, -origin);
                        Check(Hit(frame, x, y) == i, "center hit in scaled and shifted screens");
                        Check(Release(frame, ids[i], x + 1, y - 1, identityAt) == i, "ordinary click jitter");
                        Check(Release(frame, 66, x, y, identityAt) == -1, "deleted id");
                    }
                    const auto& gap = frame.items[2];
                    Check(Hit(frame, gap.centerX, gap.centerY) != 2, "separator never launches");
                }
            }
        }
    }
}

void TestAppIdentity() {
    ResolvedAppIdentity settings;
    settings.canonicalKey = L"windows_settings";
    settings.displayName = L"Settings";
    settings.exeNameLower = L"systemsettings.exe";
    Check(!AppResolver::MatchesNotificationApp(settings, L"AutoPlay", L"Windows.SystemToast.AutoPlay"),
          "AutoPlay must not be classified as Settings");
    Check(AppResolver::MatchesNotificationApp(settings, L"Windows Update", L"Windows.SystemToast.WindowsUpdate"),
          "Windows Update mapping retained");
    Check(AppResolver::MatchesNotificationApp(settings, L"Security", L"Windows.SystemToast.SecurityAndMaintenance"),
          "SecurityAndMaintenance mapping retained");
    ResolvedAppIdentity mail;
    mail.aumidLower = L"microsoft.windowscommunicationsapps_sample!mail";
    mail.canonicalKey = AppResolver::CanonicalAppKey(mail.aumidLower);
    mail.targetPath = L"shell:AppsFolder\\" + mail.aumidLower;
    const std::wstring calendar = L"microsoft.windowscommunicationsapps_sample!calendar";
    Check(mail.canonicalKey == L"mail", "R3 maps multiple package entries to the same family");
    Check(AppResolver::Matches(mail, L"", mail.aumidLower), "exact package entry");
    Check(!AppResolver::Matches(mail, L"", calendar), "different app in same package");
    Check(!AppResolver::Matches(mail, L"", L"microsoft.windowscommunicationsapps_other!mail"),
          "different package with same family alias");

    ResolvedAppIdentity pin;
    pin.displayName = L"Workbench";
    pin.exePathLower = LR"(d:\one\workbench.exe)";
    pin.exeNameLower = L"workbench.exe";
    pin.targetPath = pin.exePathLower;
    Check(AppResolver::MatchesTrayApp(pin, pin.exePathLower, L"Workbench", L"workbench"),
          "exact tray target");
    Check(!AppResolver::MatchesTrayApp(pin, LR"(d:\two\other.exe)", L"Workbench", L"other"),
          "same label not enough for a different executable");
    Check(!AppResolver::MatchesTrayApp(pin, LR"(d:\two\workbench.exe)", L"Workbench", L"workbench"),
          "same filename different installations");
    pin.aumidLower = L"workbench.shared";
    Check(!AppResolver::Matches(pin, LR"(d:\two\workbench.exe)", L"workbench.shared"),
          "desktop app ID cannot override two installations");
    pin.exePathLower = LR"(d:\one\chrome.exe)";
    pin.exeNameLower = L"chrome.exe";
    pin.targetPath = pin.exePathLower;
    pin.aumidLower = L"chrome.userdata.default";
    pin.canonicalKey = AppResolver::CanonicalAppKey(pin.exePathLower);
    Check(AppResolver::Matches(pin, pin.exePathLower, L"chrome.userdata.profile1"),
          "same browser, different desktop profile");
    Check(!AppResolver::Matches(pin, pin.exePathLower, L"chrome._crx_abcdefghij123456"),
          "do not activate a PWA for its browser");
    Check(!AppResolver::Matches(pin, LR"(d:\one\msedge.exe)", L"msedge.userdata.default"),
          "Chrome and Edge remain distinct");
    Check(!AppResolver::Matches(pin, LR"(d:\two\editor.exe)", L"", L"Chrome"),
          "unrelated executable with a browser title");
}

void TestWindowReceipts() {
    using namespace activation_policy;
    const WindowKey target{123, 10, 11, 1};
    const WindowKey sibling{457, 10, 11, 1};
    const WindowKey popup{911, 10, 15, 8};
    const WindowKey other{345, 70, 71, 1};
    Check(!Same({}, {}), "missing references must not match");
    Check(Same(target, target), "live window");
    Check(!Same(target, {123, 20, 11, 1}), "reused HWND with another PID");
    Check(!Same(target, {123, 10, 15, 1}), "reused HWND with another TID");
    Check(!Same(target, {123, 10, 11, 2}), "destroyed and recreated in same thread");
    Check(OwnsFocus(target, target, {}), "exact foreground match");
    Check(OwnsFocus(target, popup, target), "actual owned modal dialog");
    Check(!OwnsFocus(sibling, popup, target), "same process sibling is not the owner");
    Check(!OwnsFocus(target, other, target), "cross-process owner not proof of activation");
    Check(!OwnsFocus(target, {}, {}), "desktop transition is not proof of activation");
    const Intent intent{20, 33, true, other};
    Check(Fresh(intent, 20, 33, true), "matching input and request");
    Check(!Fresh(intent, 19, 33, true), "newer operation");
    Check(!Fresh(intent, 20, 34, true), "intervening user input");
    Check(!Fresh(intent, 20, 33, false), "cannot read new input");
    Check(!Fresh({20, 33, false, other}, 20, 33, true), "cannot read original input");
    Check(Observe(true, true, false, true, true) == Receipt::Confirmed, "foreground confirmed");
    Check(Observe(false, true, false, true, true) == Receipt::Superseded, "old callback cancelled");
    Check(Observe(true, false, false, true, true) == Receipt::Failed, "missing or replaced window");
    Check(Observe(true, true, true, true, false) == Receipt::Waiting, "restoring not yet success");
    Check(Observe(true, true, true, true, true) == Receipt::Failed, "still minimized at deadline");
    Check(Observe(true, true, false, false, false) == Receipt::Waiting, "request not a receipt");
    Check(Observe(true, true, false, false, true) == Receipt::Failed, "wrong actual foreground");
    Check(!WatchNewWindow(false, false, false, true), "document cannot target first unrelated new window");
    Check(WatchNewWindow(false, true, false, true), "identified folder relocation");
    Check(WatchNewWindow(true, false, false, true), "identified cross-monitor launch");
    Check(WatchNewWindow(true, false, true, false), "browser launch even on primary monitor");
    Check(!WatchNewWindow(false, false, true, false), "unidentified browser launch");
    Check(!WatchNewWindow(true, false, false, false), "do not scan for unneeded single-monitor launch");
    Check(!CanCollapse(target, other, {}, false), "unrelated fullscreen window never minimized");
    Check(!CanCollapse(target, target, {}, true), "already iconic, do not minimize again");
    Check(CanCollapse(target, target, {}, false), "intentional second click retained");
    Check(CanCollapse(target, popup, target, false), "intentional owner click retained");
}

// These are inert labels and synthetic absolute paths. They never discover
// installed programs, open documents, or launch a client. A cold start and
// an already-running target have different success criteria.
void TestDesktopAppContracts() {
    using namespace activation_tray;
    struct Contract {
        const wchar_t* image;
        bool chat;
        bool allowKnownLive;
    };
    constexpr Contract samples[] = {
        {L"qq.exe", true, false},       {L"tim.exe", true, false},
        {L"wechat.exe", true, false},   {L"weixin.exe", true, false},
        {L"telegram.exe", true, false}, {L"discord.exe", true, false},
        {L"leigod.exe", false, false},  {L"arke.exe", false, false},
        {L"client.exe", false, false},  {L"lark.exe", false, true}
    };
    for (const auto& sample : samples) {
        const std::wstring image(sample.image);
        Check(IsChatImage(image) == sample.chat, "family depends on the image, not the display alias");
        const bool one = KnownSingleInstance(image);
        Check(one == sample.allowKnownLive, "a familiar label alone is not single-instance evidence");
        Check(CanRelaunch(false, false, false, one), "exact idle entry not blocked");
        Check(CanRelaunch(false, true, false, one) == one, "do not cold-launch an active multi-instance app");
        Check(!CanRelaunch(false, true, true, one), "uncertain live identity");
        Check(!CanRelaunch(true, false, false, one), "do not synthesize an account entry");
        Check(!CanRelaunch(true, true, false, one), "preserve specific account while active");
        for (int i = 0; i < 100; ++i) {
            const auto group = std::to_wstring(i) + L"/";
            const auto root = L"X:/Fixture/A/" + group;
            const auto original = root + image;
            Check(CompatibleImage(original, L"x:/fixture/a/" + group + L"./" + image),
                  "normal mixed-case path and current directory component");
            Check(!CompatibleImage(original, L"X:/Fixture/B/" + group + image),
                  "two different installs with the same filename");
            Check(!CompatibleImage(original, root + L"Portable/" + image),
                  "nested stand-alone installation is not the selected target");
        }
    }
}

void TestTrayIdentity() {
    using namespace activation_tray;
    const std::wstring app = LR"(d:\games\example\client.exe)";
    Check(CompatibleImage(app, app), "same exact tray executable");
    Check(!CompatibleImage(app, LR"(d:\tools\other\client.exe)"), "same name in another folder");
    Check(!CompatibleImage(app, LR"(d:\games\example\updater.exe)"), "sibling helper not proof");
    Check(!CompatibleImage(app, L""), "unknown process path");
    Check(CompatibleImage(LR"(d:\qq\qqsclauncher.exe)", LR"(d:\qq\qq.exe)"), "QQ launcher alias");
    Check(CompatibleImage(LR"(d:\wx\weixin.exe)", LR"(d:\wx\wechat.exe)"), "WeChat alias");
    Check(!CompatibleImage(LR"(d:\wx\weixin.exe)", LR"(d:\wx\wechatappex.exe)"), "not WeChat main");
    Check(CompatibleImage(LR"(d:\steam\steam.exe)", LR"(d:\steam\bin\steamwebhelper.exe)"),
          "Steam helper alias");
    Check(CompatibleImage(LR"(C:\Program Files (x86)\Steam\steam.exe)",
                          LR"(C:\Program Files (x86)\Steam\bin\cef\cef.win64\steamwebhelper.exe)"),
          "Steam cef.win64 helper alias");
    Check(!CompatibleImage(LR"(d:\steam\steam.exe)", LR"(d:\notsteam\steamwebhelper.exe)"),
          "same helper name outside Steam install");
    Check(CompatibleImage(LR"(C:\Program Files (x86)\ByteDance\douyin\douyin.exe)",
                          LR"(C:\Program Files (x86)\ByteDance\douyin\8.8.1\tray\douyin_tray.exe)"),
          "Douyin versioned tray companion");
    Check(!CompatibleImage(LR"(C:\Program Files (x86)\ByteDance\douyin\douyin.exe)",
                           LR"(D:\Other\douyin_tray.exe)"),
          "same douyin tray name outside install");
    Check(CanRelaunch(false, false, false, false), "old cached PID alone cannot block relaunch");
    Check(!CanRelaunch(false, false, true, false), "unknown live state must not relaunch");
    Check(!CanRelaunch(true, false, false, false), "multi-account no blind relaunch");
    Check(!CanRelaunch(false, true, false, false), "ordinary live process not duplicated");
    Check(CanRelaunch(false, true, false, true), "known single-instance relaunch");
    Check(KnownSingleInstance(L"feishu.exe"), "Feishu single-instance");
    Check(KnownSingleInstance(L"cloudmusic.exe"), "music single-instance");
    Check(KnownSingleInstance(L"douyin.exe"), "Douyin single-instance");
    Check(KnownSingleInstance(L"steam.exe"), "Steam single-instance");
    Check(KnownSingleInstance(L"baidunetdisk.exe"), "Baidu Netdisk single-instance");
    Check(KnownSingleInstance(L"qqpctray.exe"), "Tencent PC Manager single-instance");
    Check(IsSecurityTrayLauncher(L"qqpctray.exe"), "Tencent PC Manager security launcher");
    Check(IsSecurityTrayLauncher(L"360tray.exe"), "360 tray security launcher");
    Check(!IsSecurityTrayLauncher(L"weixin.exe"), "WeChat is not security launcher");
    Check(!KnownSingleInstance(L"example.exe"), "unknown process is not single-instance");
    Check(!KnownSingleInstance(L"weixin.exe"), "WeChat multi-account");
    Check(!KnownSingleInstance(L"leigod.exe"), "no unsupported accelerator single-instance assumption");
    Check(LabelScore(L"Example", L"example", L"") == 1, "case-insensitive exact label");
    Check(LabelScore(L"Example: ready", L"Example", L"Example: ready") == 2, "exact tooltip");
    Check(LabelScore(L"Example Admin", L"Example", L"") == 0, "no partial matches");
    Check(LabelScore(L"", L"", L"") == 0, "empty tray label");
    Check(!AllowedSurface(false, L"Appid:foo", L"SystemTrayIcon"), "taskbar app button refused");
    Check(!AllowedSurface(false, L"", L"Button"), "unknown taskbar button refused");
    Check(AllowedSurface(false, L"SystemTrayIcon", L"Button"), "verified notification tray button");
    Check(AllowedSurface(true, L"", L"Button"), "verified overflow child");
    Selection pick;
    Check(pick.Consider(1, false), "first candidate");
    Check(!pick.Consider(1, true) && pick.Unique(), "same element deduplicated");
    Check(!pick.Consider(1, false) && !pick.Unique(), "ambiguous labels not actionable");
    Check(pick.Consider(2, false) && pick.Unique(), "stronger exact tooltip resolves name tie");
    Check(!pick.Consider(1, false) && pick.Unique(), "weaker label cannot steal");
    Check(!pick.Consider(2, false) && !pick.Unique(), "two identical tips cancel");
}
void TestExitSelection() {
    using namespace activation_close;
    const activation_policy::WindowKey source{99, 20, 21, 2};
    const Target item{source, LR"(D:\ClientA\client.exe)"};
    auto inspect = [&](activation_policy::WindowKey live, const std::wstring& path, bool restricted = false) {
        return Decide(item, live, path, L"ClientClass", 77, restricted);
    };
    Check(inspect(source, LR"(d:\clienta\CLIENT.EXE)") == Action::ExplicitForce,
          "explicit user command, current window and exact file");
    Check(inspect(source, LR"(d:\clientb\client.exe)") == Action::Refuse, "same filename, different file");
    Check(inspect(source, L"client.exe") == Action::Refuse, "no bare executable");
    Check(inspect(source, L"") == Action::Refuse, "missing image");
    Check(inspect(source, item.expectedImage, true) == Action::Refuse, "integrity restrictions");
    Check(inspect({99,20,21,3}, item.expectedImage) == Action::Refuse, "window incarnation");
    Check(inspect({99,20,47,2}, item.expectedImage) == Action::Refuse, "thread changed");
    Check(inspect({99,22,21,2}, item.expectedImage) == Action::Refuse, "process changed");
    Check(inspect({98,20,21,2}, item.expectedImage) == Action::Refuse, "sibling HWND");
    Check(Decide(item,source,item.expectedImage,L"ClientClass",20,false)==Action::Refuse, "Dock itself");
    Check(Decide(item,source,LR"(c:\windows\explorer.exe)",L"CabinetWClass",77,false)==Action::CloseWindowOnly,
          "folder host");
    Check(Decide(item,source,LR"(c:\windows\explorer.exe)",L"Shell_TrayWnd",77,false)==Action::Refuse,
          "desktop host");
    Check(Decide(item,source,LR"(c:\windows\system32\ApplicationFrameHost.exe)",L"ApplicationFrameWindow",77,false)
              ==Action::CloseWindowOnly, "UWP frame");
    const std::wstring shared=LR"(c:\tools\python.exe)";
    Check(Decide({source,shared},source,shared,L"Terminal",77,false)==Action::CloseWindowOnly,
          "shared host");
    const std::wstring reserved=LR"(c:\windows\system32\svchost.exe)";
    Check(Decide({source,reserved},source,reserved,L"X",77,false)==Action::Refuse,
          "reserved host");
    Check(!ExactImage(L"d:\\client.exe", L"client.exe"), "proof requires a full path");
    Check(ExactImage(LR"(d:\A\test.exe)",LR"(\\?\D:\A\TEST.EXE)"), "extended Windows filename");
}
}  // namespace

int main() {
    TestSlotClicks();
    TestAppIdentity();
    TestWindowReceipts();
    TestTrayIdentity();
    TestDesktopAppContracts();
    TestExitSelection();
    std::printf("Activation checks: %d / %d passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
