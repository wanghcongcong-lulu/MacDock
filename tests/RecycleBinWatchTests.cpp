// No real HWND, drive, watch or shell message. Exercise the production
// subscription and query scheduling with delayed Win32 boundary substitutes.
#include "pch.h"
#include <atomic>
#include <cstdio>
#include <memory>
#include <new>

namespace watches {
const HWND sink=reinterpret_cast<HWND>(UINT_PTR{0xAC05});
const DWORD caller=GetCurrentThreadId();
constexpr UINT change=WM_APP+40,ready=WM_APP+41;
std::atomic<int> getDelay{},subscribeDelay{},retireDelay{},queryDelay{};
std::atomic<int> folders{},subscriptions{},retired{},live{},queries{},active{},events{},uiCalls{},peak{},watching{},bad{};
std::atomic<bool> owner{true},deny{};
int beats{},checks{},failures{};
// Independent fault controls. A shell restart invalidates the old subscription;
// the same integer in the new process need not belong to this viewer.
const HWND desktop=reinterpret_cast<HWND>(UINT_PTR{0xAC06});
std::atomic<DWORD> shellPid{0x1234};
std::atomic<ULONG> liveToken{},foreignToken{};
std::atomic<int> rejects{},deniedQueues{},refusedRetires{},retireAttempts{},foreignRetires{},
                 deniedQueries{},duplicateAdds{},failedQueries{},watchSubmits{},requestsWhileBusy{};
std::atomic<bool> restartDuringAdd{},loseDuringAdd{},waitForQuery{},insideQuery{},releaseQuery{},refusePost{};
std::atomic<int> pendingWork{},uiDiagnostic{},uiShellReads{};
struct Work { PTP_SIMPLE_CALLBACK function; void* context; };
void CALLBACK tracked(PTP_CALLBACK_INSTANCE instance,void* arg) {
    const std::unique_ptr<Work> work(static_cast<Work*>(arg));
    work->function(instance,work->context);
    --pendingWork;
}
void Trace(LPCWSTR) { if (caller==GetCurrentThreadId()) ++uiDiagnostic; }
HWND Shell() {
    if (caller==GetCurrentThreadId()) ++uiShellReads;
    return shellPid ? desktop : nullptr;
}
BOOL Submit(PTP_SIMPLE_CALLBACK callback,void* context,PTP_CALLBACK_ENVIRON env) {
    if (rejects>0) { --rejects; ++deniedQueues; return FALSE; }
    if (insideQuery) ++requestsWhileBusy;
    auto* work=new (std::nothrow) Work{callback,context};
    if (!work) return FALSE;
    ++pendingWork;
    if (!TrySubmitThreadpoolCallback(tracked,work,env)) {
        --pendingWork;delete work;return FALSE;
    }
    ++watchSubmits;
    return TRUE;
}
void changeShell() {
    foreignToken=liveToken.exchange(0);
    live=0;
    ++shellPid;
}
#define CHECK(x) do {++checks; if (!(x) && ++failures<=15) printf("FAIL %d: %s\n",__LINE__,#x);}while(0)
void pauseFor(std::atomic<int>& duration) {
    if (caller==GetCurrentThreadId()) ++uiCalls;
    const int ms=duration.exchange(0);
    if (ms>0) Sleep(ms); // provider timing injection only
}
struct WatchScope {
    WatchScope(){const int n=++watching;peak.store(std::max(peak.load(),n));}
    ~WatchScope(){--watching;}
};
DWORD threadOf(HWND h,DWORD* pid) {
    if (h==desktop) {
        if (pid) *pid=shellPid;
        return 0x5678;
    }
    if (h!=sink) {++bad;return 0;}
    if(pid)*pid=GetCurrentProcessId()+(owner.load()?0u:1u);
    return caller;
}
HRESULT folder(REFKNOWNFOLDERID,DWORD,HANDLE,PIDLIST_ABSOLUTE* out) {
    WatchScope scope;
    ++folders;
    pauseFor(getDelay);
    *out=static_cast<LPITEMIDLIST>(CoTaskMemAlloc(sizeof(ITEMIDLIST)));
    if (!*out) return E_OUTOFMEMORY;
    ZeroMemory(*out,sizeof(ITEMIDLIST));
    return S_OK;
}
ULONG subscribe(HWND h,int flags,LONG,UINT message,int count,const SHChangeNotifyEntry* entry) {
    WatchScope scope;
    if (!owner || h!=sink || message!=change || count!=1 || !entry || !entry->pidl ||
        !(flags&SHCNRF_NewDelivery)) ++bad;
    if (deny) return 0;
    const ULONG id=static_cast<ULONG>(++subscriptions);
    pauseFor(subscribeDelay);
    liveToken=id;
    if (++live>1) {++bad;++duplicateAdds;}
    if (restartDuringAdd.exchange(false)) changeShell();
    if (loseDuringAdd.exchange(false)) shellPid=0;
    return id;
}
BOOL retire(ULONG id) {
    WatchScope scope;
    if(!id)++bad;
    ++retireAttempts;
    if (id==foreignToken && id!=0) {++foreignRetires;return FALSE;}
    if (refusedRetires>0) {--refusedRetires;return FALSE;}
    ++retired;pauseFor(retireDelay);
    liveToken=0;
    if (--live<0) ++bad;
    return TRUE;
}
HRESULT query(LPCWSTR,SHQUERYRBINFO* data) {
    ++active;++queries;
    pauseFor(queryDelay);
    if (waitForQuery.exchange(false)) {
        insideQuery=true;
        const auto stop=GetTickCount64()+4000;
        while(!releaseQuery && GetTickCount64()<stop) Sleep(1);
        if (!releaseQuery) ++bad;
        insideQuery=false;
    }
    if (deniedQueries>0) {--deniedQueries;++failedQueries;--active;return E_FAIL;}
    data->i64NumItems=1;
    --active;
    return S_OK;
}
BOOL post(HWND h,UINT msg,WPARAM generation,LPARAM l) {
    if(!owner || h!=sink || msg!=ready || !generation || l) ++bad;
    if (refusePost) return FALSE;
    ++events;
    return TRUE;
}
template<class F> bool until(F ok,int timeout=2200) {
    const auto stop=GetTickCount64()+timeout;
    while(GetTickCount64()<=stop) {
        MSG msg{};
        while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) if(msg.message==WM_TIMER) ++beats;
        if(ok())return true;
        MsgWaitForMultipleObjectsEx(0,nullptr,10,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
    }
    return false;
}
} // namespace watches

#ifdef OutputDebugStringW
#undef OutputDebugStringW
#endif
#define OutputDebugStringW watches::Trace
#define GetShellWindow watches::Shell
#define TrySubmitThreadpoolCallback watches::Submit
#define SHGetKnownFolderIDList watches::folder
#define SHChangeNotifyRegister watches::subscribe
#define SHChangeNotifyDeregister watches::retire
static HANDLE NoNotify(HANDLE,DWORD,PIDLIST_ABSOLUTE**,LONG*){return nullptr;}
static BOOL ReleaseNotify(HANDLE){return TRUE;}
static UINT Fixed(LPCWSTR){return DRIVE_FIXED;}
#define SHChangeNotification_Lock NoNotify
#define SHChangeNotification_Unlock ReleaseNotify
#define GetWindowThreadProcessId watches::threadOf
#define GetLogicalDrives() 4u
#define GetDriveTypeW Fixed
#define SHQueryRecycleBinW watches::query
#define PostMessageW watches::post
#include "shell/RecycleBin.cpp"
#undef TrySubmitThreadpoolCallback
#undef GetShellWindow

template<class T> void connect(T& bin) {
    if constexpr (requires{bin.Register(watches::sink,watches::change,watches::ready);})
        bin.Register(watches::sink,watches::change,watches::ready);
    else bin.Register(watches::sink,watches::change); // read-only replay on R3
}
template<class T> void retry(T& bin) {
    if constexpr(requires{bin.RetryUnavailable();}) bin.RetryUnavailable();
}
// Track work until callbacks have returned, not just until the last provider
// call. This also leaves the older synchronous R3 replay compilable.
static bool idleWatch() { return watches::pendingWork==0; }
static void recoveryScenarios(RecycleBin& bin) {
    using namespace watches;
    auto settle=[] { CHECK(until(idleWatch)); };
    auto poll=[&](int times) {for(int i=0;i<times;++i) {retry(bin);settle();}};
    auto reset=[&] {
        rejects=0; refusedRetires=0; deniedQueries=0;
        deny=false;bin.Unregister();settle();
        CHECK(!live && !active && !watching);
        // Do not let a buggy implementation poison the next independent probe.
        live=0;liveToken=0;foreignToken=0;
    };
    auto bind=[&] {connect(bin);settle();CHECK(live==1);};
    bind();
    const int startAdds=subscriptions.load(), startRetires=retired.load();
    refusedRetires=1;connect(bin);settle();poll(5);
    CHECK(duplicateAdds==0 && live==1);
    CHECK(subscriptions==startAdds+1 && retired==startRetires+1);
    printf("refused_once duplicate_adds=%d live=%d retired_delta=%d\n",
           duplicateAdds.load(),live.load(),retired-startRetires);
    reset();

    bind();
    const auto before=liveToken.load();
    rejects=2;
    connect(bin);settle();
    CHECK(deniedQueues==2);
    poll(5);
    CHECK(live==1 && liveToken!=before);
    printf("two_refusals old_id=%lu current_id=%lu\n",before,liveToken.load());
    reset();

    bind();
    const auto held=liveToken.load();
    rejects=2;
    waitForQuery=true;releaseQuery=false;
    const int beforeBusy=requestsWhileBusy.load();
    connect(bin);
    CHECK(until([] {return insideQuery.load();}));
    retry(bin);
    CHECK(requestsWhileBusy>beforeBusy);
    releaseQuery=true;settle();poll(5);
    CHECK(live==1 && liveToken!=held);
    printf("blocked_probe rebind_submissions=%d\n",requestsWhileBusy-beforeBusy);
    reset();

    bind();changeShell();
    connect(bin);settle();poll(4);
    CHECK(!foreignRetires && live==1);
    reset();
    restartDuringAdd=true;
    connect(bin);settle();poll(4);
    CHECK(!foreignRetires && live==1);
    reset();

    bind();refusedRetires=2;
    connect(bin);settle();changeShell();refusedRetires=0;
    connect(bin);settle();poll(4);
    CHECK(!foreignRetires && live==1);
    printf("restart foreign_retire_attempts=%d\n",foreignRetires.load());
    reset();

    for (bool separated:{false,true}) {
        bind();
        const auto original=liveToken.load();
        const int calls=retireAttempts.load();
        refusedRetires=100;
        if (separated) {
            // The worker may finish both close attempts before a subsequent
            // Register gets CPU time. Force that ordering, too.
            bin.Unregister();settle();
            CHECK(live==1 && liveToken==original && retireAttempts==calls+2);
        }
        connect(bin);settle();
        const auto issued=retireAttempts.load();
        CHECK(issued>=calls+1 && issued<=calls+3 && (!separated || issued==calls+3));
        poll(separated ? 5 : 100);
        CHECK(live==1 && liveToken==original && retireAttempts==issued+3);
        printf("permanent_refusal live=%d initial=%d poll_retries=%d separated=%d\n",
               live.load(),issued-calls,retireAttempts-issued,static_cast<int>(separated));
        reset();
    }

    bind();
    refusedRetires=1;
    bin.Unregister();settle();
    CHECK(live==0);
    reset();

    const auto startEvents=events.load();
    const auto oldQueries=queries.load();
    const int oldFailures=failedQueries.load();
    deniedQueries=1;
    bind();poll(5);
    CHECK(queries==oldQueries+2 && events==startEvents+1 && failedQueries==oldFailures+1);
    printf("transient_query requests=%d delivered=%d\n",queries-oldQueries,events-startEvents);
    reset();

    const auto q=queries.load();
    deniedQueries=100;
    bind();poll(100);
    CHECK(queries==q+4 && failedQueries==oldFailures+5);
    printf("permanent_query requests=%d\n",queries-q);
    reset();

    const auto accepted=watchSubmits.load();
    const auto rejected=deniedQueues.load();
    rejects=100;
    connect(bin);settle();poll(100);
    CHECK(watchSubmits==accepted && deniedQueues>rejected && deniedQueues<=rejected+8);
    printf("pool_offline refused=%d accepted=%d\n",deniedQueues-rejected,watchSubmits-accepted);
    reset();

    // A temporary missing locator is not evidence that a prior token vanished.
    bind();
    const auto shell=shellPid.load();
    const auto prev=liveToken.load();
    shellPid=0;connect(bin);settle();
    CHECK(live==1 && liveToken==prev);
    shellPid=shell;poll(5);
    CHECK(live==1 && liveToken!=prev);
    reset();
    // Locator vanishes inside registration, then recovers with the same PID.
    loseDuringAdd=true;
    bind();
    const auto uncertain=liveToken.load();
    shellPid=shell;poll(5);
    CHECK(live==1 && liveToken!=uncertain);
    reset();

    // Repairing the watch must not depend on UI queue capacity.
    const int posted=events.load();
    deny=true;refusePost=true;connect(bin);settle();
    CHECK(!live && events==posted);
    deny=false;poll(1);
    CHECK(live==1 && events==posted);
    const int scans=queries.load();
    refusePost=false;poll(1);
    CHECK(events==posted+1 && queries==scans);
    reset();

    // Refusing the teardown submission must leave enough state for one
    // nonblocking recovery opportunity at destruction.
    {
        RecycleBin closing;
        connect(closing);settle();CHECK(live==1);
        rejects=1;
        closing.Unregister();
    }
    settle();
    CHECK(!live);
    printf("rejected_close live=%d ui_diagnostic=%d ui_shell_reads=%d\n",
           live.load(),uiDiagnostic.load(),uiShellReads.load());
    // Explicitly settle any retained registration before returning.
    bind();reset();
    CHECK(!uiDiagnostic && !uiShellReads);
    CHECK(!uiCalls && !foreignRetires && !duplicateAdds && !bad && peak==1);
}
template<class T> static void checkCandidate(T& bin) {
    if constexpr (requires{bin.RetryUnavailable();}) recoveryScenarios(bin);
}
int main() {
    using namespace watches;
    const UINT_PTR timer=SetTimer(nullptr,0,20,nullptr);
    if(!timer)return 2;
    RecycleBin bin;
    getDelay=410; subscribeDelay=380;
    auto t=GetTickCount64();
    connect(bin);
    const auto cost=GetTickCount64()-t;
    CHECK(until([]{return live==1 && queries>0 && active==0;}));
    CHECK(cost<220 && beats>12);
    retireDelay=390;
    t=GetTickCount64();
    bin.Unregister();
    const auto close=GetTickCount64()-t;
    CHECK(close<220 && until([]{return !live && !watching;}));
    printf("slow_folder_ms=410 slow_add_ms=380 slow_remove_ms=390 register_ms=%llu remove_ms=%llu heartbeats=%d\n",
           cost,close,beats);
    getDelay=410;
    const auto begin=folders.load();
    t=GetTickCount64();
    connect(bin);
    CHECK(until([&]{return folders>begin;}));
    for(int i=0;i<100;++i) connect(bin);
    const auto churn=GetTickCount64()-t;
    CHECK(until([]{return live==1 && !watching && !active;}));
    CHECK(churn<220 && folders<=begin+3 && peak==1);
    printf("reattach_100_ms=%llu folder_work=%d subscription_worker_peak=%d\n",churn,folders-begin,peak.load());
    bin.Unregister();
    CHECK(until([]{return !live && !watching;}));
    // Deregistration cannot be queued behind a blocked SHQueryRecycleBinW.
    queryDelay=800;
    connect(bin);
    CHECK(until([]{return active==1;},300));
    const auto before=events.load();
    bin.Unregister();
    CHECK(until([]{return !live && active==1;},270));
    CHECK(until([]{return !active && !watching;}));
    CHECK(events==before);
    // Failed subscription may not suppress the initial sample.
    deny=true;
    const int previous=queries.load();
    connect(bin);
    CHECK(until([&]{return queries>previous && !watching && !live && active==0;}));
    deny=false;retry(bin);
    CHECK(until([]{return live==1 && !watching && active==0;},500));
    bin.Unregister();
    CHECK(until([]{return !live && !watching && !active;}));
    for(int i=0;i<100;++i) {
        connect(bin);
        CHECK(until([]{return live==1 && !watching;}));
        bin.Unregister();
        CHECK(until([]{return !live && !watching;}));
    }
    const auto adds=subscriptions.load();
    const int last=folders.load();
    getDelay=360;connect(bin);
    CHECK(until([&]{return folders>last;}));
    owner=false;
    CHECK(until([]{return !watching && !active;}));
    bin.Unregister();CHECK(until([]{return !live && !watching && !active;}));
    CHECK(subscriptions==adds && !uiCalls && !bad && peak==1 && subscriptions==retired);
    owner=true;
    CHECK(until(idleWatch));
    checkCandidate(bin);
    CHECK(KillTimer(nullptr,timer));
    printf("ui_calls=%d invalid=%d subscriptions=%d retired=%d active=%d live=%d checks=%d failures=%d\n",
           uiCalls.load(),bad.load(),subscriptions.load(),retired.load(),active.load(),live.load(),checks,failures);
    return failures?1:0;
}
