// End-to-end offline model for a generic Dock pin. The application's real
// resolver, launch selection, family checks, receipt and tray worker bodies
// are compiled together. Only the OS, UIA provider and event pump are fakes.
#define WAKE421_BRIDGE 1
#include "Wake421Launch.cpp"

namespace exchange421 {
using namespace world;
const HWND callbackA=hwnd(6),callbackB=hwnd(7);
std::deque<std::pair<PTP_SIMPLE_CALLBACK,void*>> tasks;
unsigned down{}, terminal{}, grants{}, invoked{};
wstring label;
bool wrongLabel{};
bool rejectDown{}, rejectUp{}, provider{}, uncertainInvoke{}, pressAgain{};
DWORD revealDelay{}, expectedUid{};
void prepare(const wstring& image,bool cached=false) {
    begin(image);
    family(image);
    down=terminal=grants=invoked=0;
    label.clear(); wrongLabel=false;
    rejectDown=rejectUp=provider=uncertainInvoke=pressAgain=false;
    revealDelay=0;
    expectedUid=cached ? 25 : 1;
    for (const auto& h : {callbackA,callbackB}) {
        win(h).pid = h == callbackA ? win(A).pid : win(B).pid;
        win(h).tid = win(h).pid+50;
        win(h).name = L"Chrome_StatusTrayWindow";
        win(h).visible=false;
    }
    processes.push_back({104,5,other});
    if (cached) {
        row(103,image,image==qq?L"qq":L"arke");
        auto& slot = cache.back();
        setBirth(slot,3);
        slot.trayCallbackHwnd=callbackA;
        slot.callbackProof=Launcher::CurrentWindowKey(callbackA);
        slot.notifyUid=25;
    }
    if (!tasks.empty()) ++invalidCalls;
}
BOOL submit(PTP_SIMPLE_CALLBACK worker,void* data,PTP_CALLBACK_ENVIRON) {
    tasks.emplace_back(worker,data);
    return TRUE;
}
void drain() {
    while (!tasks.empty()) {
        auto item=tasks.front();
        tasks.pop_front();
        item.first(nullptr,item.second);
    }
}
HWND messages(HWND parent,HWND previous,LPCWSTR,LPCWSTR) {
    if (parent!=HWND_MESSAGE) {++invalidCalls;return nullptr;}
    if (!previous) return callbackB;
    return previous==callbackB?callbackA:nullptr;
}
BOOL allow(DWORD pid) {
    ++grants;
    const DWORD expectedPid=win(A).pid?win(A).pid:103;
    if (pid!=expectedPid) ++wrong;
    return pid==expectedPid;
}
void respond() {
    ++sent;
    if (!win(A).pid) win(A).pid = 103;
    if (pressAgain) {
        pressAgain=false;
        ++inputTime;
        (void)Launcher::Launch(qq);
    }
    if (withdraw) return;
    if (revealDelay) ready=DWORD(tick+revealDelay);
    else show();
}
BOOL protocol(HWND recipient,UINT msg,WPARAM wp,LPARAM lp) {
    if (recipient!=callbackA) {++wrong;return FALSE;}
    if (msg==0x8001 && lp==WM_LBUTTONDOWN) {
        ++down;
        if (rejectDown) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
        return TRUE;
    }
    if (msg==0x8001 && lp==WM_LBUTTONUP) {
        if (!down || wp!=expectedUid) ++invalidCalls;
    } else if (msg==0x8065 && LOWORD(lp)==NIN_SELECT) {
        if (HIWORD(lp)!=25) ++invalidCalls;
    } else {
        ++invalidCalls; return FALSE;
    }
    ++trays;
    ++terminal;
    if (rejectUp) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    respond();
    return TRUE;
}
bool dispatchPin(const wstring& image,const std::function<void()>& beforeWorker={}) {
    const bool scheduled=Launcher::Launch(image);
    if (beforeWorker) beforeWorker();
    drain();
    return scheduled;
}
bool correct() {
    return dispatched() && grants==1 && terminal==1 && trays==1 && !invoked && !shells;
}
}
namespace {
std::mutex g_bgSnapshotMutex;
auto& g_lastBgSnapshot=world::cache;
struct ScopedComInit { explicit ScopedComInit(DWORD) {} };
[[maybe_unused]] DWORD QueryProcessIntegrityLevel(HANDLE p) { return QueryTokenIntegrityLevel(p); }
bool IsSystemNoiseProcess(const std::wstring&) { return false; }
std::wstring ResolveLaunchableMainExe(const std::wstring& image) { return image; }
bool LaunchDeElevatedViaExplorerToken(const std::wstring&,const std::wstring& = {}) {
    ++test421::invalidCalls;
    return false;
}
bool InvokeKnownTrayObject(const BackgroundTrayApp& slot,bool context,
                           const std::function<bool()>& current,const std::function<bool()>& before) {
    using namespace exchange421;
    // The provider presents one button. It does not know which private process owns it.
    if (context || !provider || !current()) return false;
    if (!label.empty() && !activation_tray::LabelScore(label,slot.name,slot.tooltip)) return false;
    if (!before()) return false;
    ++invoked;
    if (wrongLabel) { ++wrong; return true; }
    if (slot.pid!=103) ++wrong;
    respond();
    return !uncertainInvoke;
}
LONG noPackage() { return ERROR_NOT_FOUND; }
}
#undef TrySubmitThreadpoolCallback
#define TrySubmitThreadpoolCallback exchange421::submit
#undef ShowWindowAsync
#define ShowWindowAsync(h,cmd) ((void)(cmd),test421::restore(h))
#undef PostMessageW
#define PostMessageW exchange421::protocol
#define IsWindow(h) ((h)!=nullptr&&test421::win(h).pid!=0)
#define AllowSetForegroundWindow exchange421::allow
#define FindWindowExW exchange421::messages
#define GetCursorPos(p) ((*(p)=POINT{420,110}),TRUE)
#define GetApplicationUserModelId(...) noPackage()
#include "Wake421Bridge.inc"
#include "Wake421Exit.h"
int main() {
    using namespace exchange421;
    run("pin-live-root-electron",false,[]{
        prepare(qq); noFocus=true;
        return dispatchPin(qq) && correct() && down==1 && win(A).focus==1;
    });
    run("pin-cache-electron",false,[]{
        prepare(qq,true);
        return dispatchPin(qq) && correct() && down==1 && !win(A).focus;
    });
    run("pin-chat-and-hidden-main",false,[]{
        prepare(qq,true);
        win(B).pid=120; win(B).visible=true; win(B).title=L"Child conversation";
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-chat-and-no-main",false,[]{
        prepare(qq);
        win(A).pid=0;
        win(B).pid=120; win(B).visible=true; win(B).title=L"Child conversation";
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-exact-callback-other-app",false,[]{
        prepare(qq,true);
        win(B).visible=true;
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-verified-child-callback",false,[]{
        prepare(qq,true);
        auto& slot=cache[0];
        win(A).pid=win(callbackA).pid=slot.pid=120;
        slot.pids={120};
        slot.callbackProof=Launcher::CurrentWindowKey(callbackA);
        setBirth(slot,120);
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-stale-refresh",true,[]{
        prepare(qq); row(104,qq); setBirth(cache.back(),104);
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-nonchat-one-callback",false,[]{
        prepare(arke,true); world::find(104)->image=arke;
        win(callbackB).name=L"NoNative";
        return dispatchPin(arke) && correct() && down==1;
    });
    run("pin-registered-uid-zero",false,[]{
        prepare(qq,true); cache[0].notifyUid=0; expectedUid=0;
#if !WAKE421_ORIGINAL
        cache[0].notifyUidKnown=true;
#endif
        return dispatchPin(qq) && correct() && down==1;
    });
    run("pin-cache-qt",false,[]{
        prepare(qq,true);
        win(callbackA).name=L"QSystemTrayIconSys";
        return dispatchPin(qq) && correct() && !down;
    });
    run("pin-cache-generic",false,[]{
        prepare(arke,true);
        return dispatchPin(arke) && correct() && down==1;
    });
    run("pin-generic-uia",false,[]{
        prepare(arke,true); win(callbackA).name=L"NoNative"; provider=true;
        return dispatchPin(arke) && dispatched() && !shells && !terminal && invoked==1;
    });
    run("pin-foreign-uia-label",true,[]{
        prepare(qq); win(callbackA).name=L"NoNative"; provider=true; label=L"TIM"; wrongLabel=true;
        Launcher::Launch(qq,L"",nullptr,L"TIM"); drain();
        return !sent && !shells && !terminal && !invoked && errors.size()==1 && !win(B).focus;
    });
    run("pin-fresh-uia-label",false,[]{
        prepare(qq); win(callbackA).name=L"NoNative"; provider=true; label=L"QQ";
        Launcher::Launch(qq,L"",nullptr,L"TIM"); drain();
        return dispatched() && !shells && !terminal && invoked==1;
    });
    run("pin-cached-uia-label",false,[]{
        prepare(qq,true); win(callbackA).name=L"NoNative"; provider=true; label=L"QQ";
        Launcher::Launch(qq,L"",nullptr,L"TIM"); drain();
        return dispatched() && !shells && !terminal && invoked==1;
    });
    run("pin-fresh-callback-label",false,[]{
        prepare(qq); provider=true; label=L"TIM"; wrongLabel=true;
        Launcher::Launch(qq,L"",nullptr,L"TIM"); drain();
        return correct() && down==1;
    });
    run("pin-named-host-callback",false,[]{
        const wstring image=LR"(X:\lab\A\app.exe)";
        prepare(image,true); provider=true; label=L"QQ"; wrongLabel=true; win(B).visible=true;
        Launcher::Launch(image,L"",nullptr,L"QQ"); drain();
        return correct() && down==1 && !win(B).focus;
    });
    run("pin-motion",false,[]{
        prepare(qq,true);
        return dispatchPin(qq,[]{++inputTime;}) && correct() && down==1;
    });
    run("pin-slow-700ms",false,[]{
        prepare(qq,true); revealDelay=700;
        return dispatchPin(qq) && correct() && down==1 && tick>=4700;
    });
    run("pin-repeat-in-flight",true,[]{
        prepare(qq,true); revealDelay=620; pressAgain=true;
        return dispatchPin(qq) && correct() && down==1 && tick>=4620;
    });
    run("pin-repeat-before-worker",true,[]{
        prepare(qq,true);
        const bool first=Launcher::Launch(qq);
        ++inputTime;
        const bool second=Launcher::Launch(qq);
        const auto schedules=tasks.size();
        drain();
        return first && second && schedules==1 && correct() && down==1;
    });
    run("pin-switch-during-lookup",true,[]{
        prepare(qq,true); switchOnEntry=true;
        dispatchPin(qq);
        return !sent && !down && !grants && !terminal && !shells && foreground==B && errors.empty();
    });
    run("pin-ui-no-window",true,[]{
        prepare(qq,true); withdraw=true;
        dispatchPin(qq);
#if WAKE421_ORIGINAL
        return errors.size()==1 && errors[0]!=Launcher::kTrayActionDenied && sent==1 && down==1;
#else
        return errors==std::vector<DWORD>{Launcher::kTrayRequestUnconfirmed} && sent==1 && down==1 &&
               terminal==1 && !shells && !invoked && foreground==initial;
#endif
    });
    run("pin-uncertain-uia",true,[]{
        prepare(arke,true); win(callbackA).name=L"NoNative";
        provider=uncertainInvoke=true; revealDelay=450;
        return dispatchPin(arke) && dispatched() && invoked==1 && !terminal && !shells;
    });
    run("pin-no-protocol",true,[]{
        prepare(qq); win(callbackA).name=L"NoNative";
        dispatchPin(qq);
        return !sent && !shells && !down && !terminal && !invoked && errors.size()==1 &&
               !win(A).restore && !win(A).focus;
    });
    run("pin-click-user-switched",true,[]{
        prepare(qq,true);
        dispatchPin(qq,[]{foreground=B;++inputTime;});
        return !sent && !shells && !down && !grants && errors.empty() && foreground==B;
    });
    run("pin-duplicate-callbacks",true,[]{
        prepare(qq); win(callbackB).pid=103;
        dispatchPin(qq);
        return !sent && !down && !grants && !invoked && !shells && errors.size()==1;
    });
    run("pin-restarted-account",true,[]{
        prepare(qq,true); cache[0].isMultiInstanceAccount=true;
        dispatchPin(qq,[]{world::find(103)->birthday=703;});
        return !sent && !down && !grants && !invoked && !shells && errors.size()==1;
    });
    run("pin-denied-down",true,[]{
        prepare(qq,true); rejectDown=true;
        dispatchPin(qq);
        return !sent && down==1 && !terminal && !invoked && !shells && errors==std::vector<DWORD>{0xE001000Eu};
    });
    run("pin-denied-up",true,[]{
        prepare(qq,true); rejectUp=true;
        dispatchPin(qq);
        return !sent && down==1 && terminal==1 && !invoked && !shells && errors==std::vector<DWORD>{0xE0010009u};
    });
    run("pin-stale-nonaccount",true,[]{
        prepare(qq,true); setBirth(cache[0],99); expectedUid=1; // the new process owns UID 1, not the expired UID 25
        return dispatchPin(qq) && dispatched() && down==1 && terminal==1 && !shells;
    });
    run("pin-process-admin",true,[]{
        prepare(qq); world::find(103)->elevated=true; provider=true; win(callbackA).name=L"NoNative";
        dispatchPin(qq);
        return !sent && !down && !grants && !invoked && !shells && errors.size()==1;
    });
    run("pin-callback-admin",true,[]{
        prepare(qq,true); win(callbackA).elevated=true;
        dispatchPin(qq);
        return !sent && !down && !grants && !terminal && !shells && errors==std::vector<DWORD>{0xE001000Eu};
    });
    run("pin-foreground-rejected",true,[]{
        prepare(qq,true); noFocus=true; acceptFocus=false;
        dispatchPin(qq); tick+=950;
        if (pending!=1 || !errors.empty()) return false;
        return !Launcher::PollActivationReceipt(true) && foreground==initial &&
               errors==std::vector<DWORD>{Launcher::kActivationDenied} && win(A).focus==1 && terminal==1;
    });
    exitFixture::replay();
    return finish();
}
