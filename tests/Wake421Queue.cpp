// Real QueueShellAction and std::thread. Only the COM boundary is gated.
// The main thread mutates the model while ALL workers are held at the gate;
// the completion notification is emitted at thread exit, after action teardown.
#include "Wake421Host.h"
namespace queueFixture {
using namespace test421;
std::mutex mutex;
std::condition_variable cv;
unsigned expected{}, arrived{}, complete{}, released{};
bool go{}, failInit{};
std::thread::id owner;
struct ExitMark {
    ~ExitMark() {
        std::unique_lock lock(mutex);
        ++complete;
        cv.notify_all();
    }
};
HRESULT init(void*,DWORD apartment) {
    thread_local ExitMark mark;
    (void)mark;
    std::unique_lock lock(mutex);
    if (std::this_thread::get_id() == owner || apartment != COINIT_APARTMENTTHREADED) ++invalidCalls;
    ++arrived;
    cv.notify_all();
    cv.wait(lock,[]{return go;});
    return failInit ? E_ACCESSDENIED : S_OK;
}
void release() {
    std::lock_guard lock(mutex);
    ++released;
}
void prepare() {
    std::lock_guard lock(mutex);
    go=failInit=false;
    expected=arrived=complete=released=0;
    owner=std::this_thread::get_id();
}
void ready() {
    std::unique_lock lock(mutex);
    ++expected;
    cv.wait(lock,[]{return arrived>=expected;});
}
bool finishWorkers() {
    std::unique_lock lock(mutex);
    go=true;
    cv.notify_all();
    cv.wait(lock,[]{return complete==arrived;});
    return complete==1 && expected==1 && released==unsigned(!failInit);
}
}
#define WAKE421_QUEUE 1
#include "Wake421Launch.cpp"

namespace queueFixture {
using namespace world;
enum class Fault { None, DoublePress, NewIntent, OwnerGone, UserSwitch, ProcessChanged, WrongInstall, Denied,
                   Delayed, NoWindow, FocusRejected, ComFailure, AccountAppeared, PointerMove };
bool test(Fault fault,bool cold=false,bool profile=false) {
    prepare();
    begin(cold ? arke : link);
    if (!cold) family();
    if (profile) { linkPath=qq; linkArgs=L"--profile=fake"; }
    if (!Launcher::Launch(world::expected) || trays) return false;
    ready();
    // The worker has started and returned control to the caller, but no
    // command may have reached the target until all proofs have been checked.
    if (sent || shells || !errors.empty()) ++invalidCalls;
    switch (fault) {
        case Fault::DoublePress:
            if (!Launcher::Launch(world::expected)) ++invalidCalls;
            break;
        case Fault::NewIntent: (void)Launcher::BeginIntent(); break;
        case Fault::OwnerGone: Launcher::SetActivationOwner(nullptr); break;
        case Fault::UserSwitch: foreground=B; ++inputTime; break;
        case Fault::ProcessChanged: find(103)->birthday=802; break;
        case Fault::WrongInstall: linkPath=LR"(X:\lab\B\QQScLauncher.exe)"; break;
        case Fault::Denied: decline=true; break;
        case Fault::Delayed: delay=true; break;
        case Fault::NoWindow: withdraw=true; break;
        case Fault::FocusRejected: acceptFocus=false; noFocus=true; break;
        case Fault::ComFailure: failInit=true; break;
        case Fault::AccountAppeared: row(103,qq,L"qq#fake",true); break;
        case Fault::PointerMove: ++inputTime; break;
        default: break;
    }
    if (!finishWorkers() || trays || wrong) return false;
    switch (fault) {
        case Fault::NewIntent:
        case Fault::OwnerGone:
        case Fault::UserSwitch:
            return !sent && !shells && errors.empty() && foreground==(fault==Fault::UserSwitch ? B : initial);
        case Fault::ProcessChanged:
        case Fault::AccountAppeared:
        case Fault::WrongInstall:
        case Fault::ComFailure: return refused();
        case Fault::Denied: return !sent && shells==1 && errors==std::vector<DWORD>{ERROR_ACCESS_DENIED};
        case Fault::NoWindow:
            return sent==1 && shells==1 && !win(A).visible && errors.size()==1 && foreground==initial;
        case Fault::FocusRejected:
            if (pending!=1 || !errors.empty() || !win(A).visible || foreground!=initial) return false;
            tick+=900;
            return !Launcher::PollActivationReceipt(true) && errors==std::vector<DWORD>{Launcher::kActivationDenied} &&
                   shells==1 && sent==1 && win(A).focus==1;
        default: return dispatched() && shells==1 &&
                 (fault!=Fault::Delayed || (tick>=4280 && tick<7010));
    }
}
}
int main() {
    using namespace queueFixture;
    run("real-thread-cold",false,[]{return test(Fault::None,true);});
    run("real-thread-relay",false,[]{return test(Fault::None);});
    run("real-thread-pointer-move",false,[]{return test(Fault::PointerMove);});
    run("real-thread-delayed-foreground",false,[]{return test(Fault::Delayed);});
    run("real-thread-duplicate",true,[]{return test(Fault::DoublePress);});
    run("real-thread-replaced",true,[]{return test(Fault::ProcessChanged);});
    run("real-thread-link-change",true,[]{return test(Fault::WrongInstall);});
    run("real-thread-newer-intent",true,[]{return test(Fault::NewIntent);});
    run("real-thread-shutdown",true,[]{return test(Fault::OwnerGone);});
    run("real-thread-user-switch",true,[]{return test(Fault::UserSwitch);});
    run("real-thread-denied",true,[]{return test(Fault::Denied);});
    run("real-thread-accepted-no-ui",true,[]{return test(Fault::NoWindow);});
    run("real-thread-focus-rejected",true,[]{return test(Fault::FocusRejected);});
    run("real-thread-no-com",true,[]{return test(Fault::ComFailure);});
    run("real-thread-account-appeared",true,[]{return test(Fault::AccountAppeared);});
    run("real-profile-ordinary",false,[]{return test(Fault::None,false,true);});
    run("real-profile-pointer",false,[]{return test(Fault::PointerMove,false,true);});
    run("real-profile-retarget",true,[]{return test(Fault::WrongInstall,false,true);});
    run("real-profile-user-switch",true,[]{return test(Fault::UserSwitch,false,true);});
    run("real-profile-denial",true,[]{return test(Fault::Denied,false,true);});
    return finish();
}
