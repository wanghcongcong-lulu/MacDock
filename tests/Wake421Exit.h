#pragma once
// Same captured HWND, PID generation and worker as the tray code. The app's
// response to SC_CLOSE/WM_CLOSE is supplied by an isolated process model.
namespace exitFixture {
using namespace world;
enum class Outcome {
    Complete, NoSystemMenu, Hidden, Cancelled, PromptBefore, PromptAfter, Absent, OldLifetime,
    Ambiguous, FamilyOnly, Elevated, Reused, Denied, Hung, WrongPath, RefreshFails
};
Outcome caseId{};
unsigned observed{}, refreshed{};
struct Done {
    std::mutex mutex;
    std::condition_variable cv;
    bool complete=false;
};
DWORD waitForExit(HANDLE process,DWORD ms) {
    if (!ms) return world::wait(process,ms);
    ++observed;
    if (ms!=2500 || world::id(process)!=103 || !win(A).close) ++invalidCalls;
    if (caseId==Outcome::Hidden) win(A).visible=false;
    if (caseId==Outcome::PromptAfter) {win(A).enabled=false; win(modal).visible=true;}
    if (caseId==Outcome::Complete || caseId==Outcome::NoSystemMenu || caseId==Outcome::RefreshFails) {
        win(A).visible=false;
        std::erase_if(processes,[](const auto& processInfo){return processInfo.pid==103;});
        advance(130);
        return WAIT_OBJECT_0;
    }
    advance(ms);
    return WAIT_TIMEOUT;
}
}
namespace TrayBridge {
bool HasUniqueTrayMain(const BackgroundTrayApp&);
void QuitBackgroundApp(const BackgroundTrayApp&,std::function<void()>);
std::vector<BackgroundTrayApp> EnumerateBackgroundApps(size_t,bool) {
    ++exitFixture::refreshed;
    if (exitFixture::caseId==exitFixture::Outcome::RefreshFails) throw std::bad_alloc{};
    return {};
}
}
#undef WaitForSingleObject
#define WaitForSingleObject exitFixture::waitForExit
#include "Wake421Exit.inc"
namespace exitFixture {
bool runOne(Outcome response) {
    exchange421::prepare(qq,true);
    win(A).visible=true;
    caseId=response;
    observed=refreshed=0;
    cache[0].mainHwnd=A;
    cache[0].mainProof=Launcher::CurrentWindowKey(A);
    cache[0].pids.push_back(120);
    DWORD status=Launcher::kExitUnverified;
    bool submits=false;
#if WAKE421_ORIGINAL
    // New explicit outcomes did not exist in that build.
    constexpr DWORD prompt=0xe001000bu,resident=0xe001000cu,noWindow=0xe001000du;
#else
    constexpr DWORD prompt=Launcher::kExitPrompt,resident=Launcher::kExitResident,noWindow=Launcher::kExitNoWindow;
#endif
    switch (response) {
        case Outcome::Complete:
        case Outcome::RefreshFails: status=ERROR_SUCCESS; submits=true; break;
        case Outcome::NoSystemMenu: win(A).style=0; status=ERROR_SUCCESS; submits=true; break;
        case Outcome::Hidden: status=resident; submits=true; break;
        case Outcome::Cancelled: status=Launcher::kExitPending; submits=true; break;
        case Outcome::PromptBefore: win(A).enabled=false; win(modal).visible=true; status=prompt; break;
        case Outcome::PromptAfter: status=prompt; submits=true; break;
        case Outcome::Absent: cache[0].mainHwnd=nullptr; cache[0].mainProof={}; status=noWindow; break;
        case Outcome::OldLifetime: world::find(103)->birthday=845; break;
        case Outcome::Ambiguous: row(103,qq,L"qq#other",true); break;
        case Outcome::FamilyOnly:
            win(B).pid=120;
            cache[0].mainHwnd=B;
            cache[0].mainProof=Launcher::CurrentWindowKey(B);
            break;
        case Outcome::Elevated: win(A).elevated=true; break;
        case Outcome::Reused: swapWhileLookingUp=true; break;
        case Outcome::Denied: acceptClose=false; break;
        case Outcome::Hung: win(A).hung=true; break;
        case Outcome::WrongPath: world::find(103)->image=other; break;
    }
    auto done=std::make_shared<Done>();
    TrayBridge::QuitBackgroundApp(cache[0],[done] {
        std::lock_guard lock(done->mutex);
        done->complete=true;
        done->cv.notify_all();
    });
    std::unique_lock lock(done->mutex);
    done->cv.wait(lock,[&]{return done->complete;});
    const bool plausible = status==ERROR_SUCCESS ? errors.empty() && !world::find(103)
                                                  : errors==std::vector<DWORD>{status} && world::find(103);
    return plausible && refreshed==1 && win(A).close==int(submits) && observed==unsigned(submits) &&
           win(A).denied==int(response==Outcome::Denied) && !win(modal).close && !win(modal).focus &&
           !win(A).focus && !win(exchange421::callbackA).close && !sent && !shells && world::find(120);
}
void replay() {
    run("exit-only-main",false,[]{return runOne(Outcome::Complete);});
    run("exit-wm-close-only",false,[]{return runOne(Outcome::NoSystemMenu);});
    run("exit-to-tray-resident",false,[]{return runOne(Outcome::Hidden);});
    run("exit-cancelled-unchanged",false,[]{return runOne(Outcome::Cancelled);});
    run("exit-prompt-after",false,[]{return runOne(Outcome::PromptAfter);});
    run("exit-prompt-present",false,[]{return runOne(Outcome::PromptBefore);});
    run("exit-no-main",true,[]{return runOne(Outcome::Absent);});
    run("exit-reused-pid",true,[]{return runOne(Outcome::OldLifetime);});
    run("exit-two-accounts",true,[]{return runOne(Outcome::Ambiguous);});
    run("exit-sibling-only",true,[]{return runOne(Outcome::FamilyOnly);});
    run("exit-elevated",true,[]{return runOne(Outcome::Elevated);});
    run("exit-reused-window",true,[]{return runOne(Outcome::Reused);});
    run("exit-access-denied",true,[]{return runOne(Outcome::Denied);});
    run("exit-unresponsive",true,[]{return runOne(Outcome::Hung);});
    run("exit-other-installation",true,[]{return runOne(Outcome::WrongPath);});
    run("exit-refresh-failed",true,[]{return runOne(Outcome::RefreshFails);});
}
}
