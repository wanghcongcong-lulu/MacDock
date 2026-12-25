// Real RecycleBin implementation with the shell boundary replaced.
// No shell registration, no drive scan, no window on the real desktop.
#include "pch.h"
#include "dock/TrashImage.h"
#include <atomic>
#include <cstdio>
static std::atomic<int> queries{0}, active{0}, maximum{0}, fail{0}, items{1};
static std::atomic<int> posts{0}, ready{0}, wrongPost{0}, blockMs{0}, locks{0}, unlocks{0};
static std::atomic<ULONG_PTR> ticket{0};
static std::atomic<bool> refuse{false}, rejectLock{false};
static HWND sink = reinterpret_cast<HWND>(UINT_PTR(321));
static const DWORD pumpId = GetCurrentThreadId();
static constexpr UINT kReply = WM_APP + 116;
static DWORD DrvMask() { return 4; }
static UINT DrvType(const wchar_t*) { return DRIVE_FIXED; }
static HRESULT SlowQuery(LPCWSTR,SHQUERYRBINFO* info) {
    const auto n = ++active;
    maximum.store(std::max(n,maximum.load()));
    const bool error=fail.load()!=0;
    info->i64NumItems=items.load();
    const int pause=blockMs.exchange(0);
    ++queries;
    if (pause>0) Sleep(pause);
    --active;
    return error ? E_FAIL : S_OK;
}
static HRESULT NoWatch(REFKNOWNFOLDERID,DWORD,HANDLE,PIDLIST_ABSOLUTE*) { return E_FAIL; }
static HANDLE LockNotify(HANDLE,DWORD,PIDLIST_ABSOLUTE**,LONG*) { if(rejectLock)return nullptr; ++locks;return HANDLE(INT_PTR(1)); }
static BOOL UnlockNotify(HANDLE) { ++unlocks;return TRUE; }
static BOOL QueueResult(HWND h, UINT msg, WPARAM key, LPARAM arg) {
    if (h!=sink || msg!=kReply || !key || arg) ++wrongPost;
    if (refuse.load()) return FALSE;
    ticket.store(key);
    ++posts;
    return PostThreadMessageW(pumpId,msg,key,arg);
}
// The watch owner and both notification APIs remain synthetic even if
// test changes later make the failed-folder path reach registration.
static HWND TestShell() { return reinterpret_cast<HWND>(UINT_PTR{0xCAFE}); }
static DWORD Owner(HWND hwnd,DWORD* pid) {
    if (hwnd==TestShell()) {
        if (pid) *pid=0xFEED;
        return 0xBEEF;
    }
    if (hwnd!=sink) return 0;
    if (pid) *pid=GetCurrentProcessId();
    return pumpId;
}
#define GetShellWindow TestShell
#define SHChangeNotifyRegister(...) 0UL
#define SHChangeNotifyDeregister(...) FALSE
#define GetWindowThreadProcessId Owner
#define GetLogicalDrives DrvMask
#define GetDriveTypeW DrvType
#define SHQueryRecycleBinW SlowQuery
#define SHGetKnownFolderIDList NoWatch
#define SHChangeNotification_Lock LockNotify
#define SHChangeNotification_Unlock UnlockNotify
#define PostMessageW QueueResult
#include "shell/RecycleBin.cpp"
#undef PostMessageW
#define REQUIRE(x) do {if (!(x)) {printf("FAIL %d %s\n",__LINE__,#x);return 1;}} while(false)
static int heartbeats=0, changes=0;
static bool last;
static void Pump(RecycleBin& bin) {
    MSG m{};
    while (PeekMessageW(&m,nullptr,0,0,PM_REMOVE)) {
        if (m.message==kReply && bin.ConsumeResult(m.wParam,last)) ++changes;
        if (m.message==WM_TIMER) ++heartbeats;
    }
}
template<class F> static bool Until(RecycleBin& bin, F condition, int limit=3000) {
    const auto end=GetTickCount64()+limit;
    do {
        Pump(bin);
        if (condition()) return true;
        MsgWaitForMultipleObjectsEx(0,nullptr,10,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
    } while (GetTickCount64() < end);
    return false;
}
static bool Idle() { Locked guard;return !mailbox.running && !mailbox.watchRunning; }
template<class T> static void Recheck(T& bin) {
    if constexpr(requires{bin.RetryUnavailable();}) bin.RetryUnavailable();
}
namespace {
std::function<void()> imageTask;
int imageSubmissions = 0, imageLoads = 0;
bool refuseImage = false;
bool DeferImage(std::function<void()> fn) {
    ++imageSubmissions;
    if (refuseImage || imageTask) return false;
    imageTask = std::move(fn);
    return true;
}
trash_image::Rendered FakeImage(const trash_image::Request& request) {
    ++imageLoads;
    return {IconBitmap{1,1,{uint8_t(request.full ? 2 : 1),0,0,255}},!request.custom.empty()};
}
int CheckImages() {
    using namespace trash_image;
    Queue queue;
    Request key{L"custom",L"synthetic",128,false,true};
    for (int i=0; i<2000; ++i) {
        key.full = (i & 1) != 0;
        queue.RequestImage(key, FakeImage, DeferImage);
    }
    REQUIRE(imageSubmissions == 1 && imageTask && !imageLoads && !queue.Collect(DeferImage));
    std::exchange(imageTask, {})();
    const auto* frame = queue.Collect(DeferImage);
    REQUIRE(frame && frame->request == key && frame->image.bitmap.bgra[0] == 2 && imageLoads == 1);
    REQUIRE(!queue.Collect(DeferImage));
    key.full = false;
    REQUIRE(queue.Cached(key));
    key.custom.clear();
    REQUIRE(!queue.Cached(key));
    queue.RequestImage(key, FakeImage, DeferImage);
    queue.Cancel();
    REQUIRE(imageTask);
    std::exchange(imageTask, {})();
    REQUIRE(imageLoads == 1 && !queue.Collect(DeferImage));
    refuseImage = true;
    queue.RequestImage(key, FakeImage, DeferImage);
    REQUIRE(!queue.Collect(DeferImage));
    frame = queue.Collect(DeferImage);
    REQUIRE(frame && frame->image.bitmap.Empty() && !imageTask && imageSubmissions == 5);
    refuseImage = false;
    {
        Queue closing;
        closing.RequestImage(key, FakeImage, DeferImage);
    }
    REQUIRE(imageTask);
    std::exchange(imageTask, {})();
    REQUIRE(imageLoads == 1);
    queue.RequestImage(key, FakeImage, DeferImage);
    REQUIRE(imageTask);
    std::exchange(imageTask, {})();
    frame = queue.Collect(DeferImage);
    REQUIRE(frame && frame->request == key && frame->image.bitmap.bgra[0] == 1 && imageLoads == 2);
    printf("TrashImage coalesced=2000 cancellation=ok retries=bounded shutdown=ok providers=synthetic\n");
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    REQUIRE(CheckImages() == 0);
    int stall=(argc==2 && std::string_view(argv[1])=="--slow")?30000:320;
    RecycleBin bin;
    const UINT_PTR timer=SetTimer(nullptr,0,20,nullptr);
    REQUIRE(timer);
    const auto started=GetTickCount64();
    blockMs=stall;
    bin.Register(sink,WM_APP+2,kReply);
    const auto reg=GetTickCount64()-started;
    REQUIRE(reg<250);
    REQUIRE(Until(bin,[]{return queries.load()>0;}));
    // Old call is stuck. A re-registration must not spawn another worker or accept its result.
    auto old=mailbox.generation;
    items=0;
    const auto t=GetTickCount64();
    for(int i=0;i<1000;++i)bin.HandleNotify(0,0);
    for(int i=0;i<100;++i)bin.Register(sink,WM_APP+2,kReply);
    for(int i=0;i<1000;++i)bin.HandleNotify(0,0);
    auto burst=GetTickCount64()-t;
    REQUIRE(burst<250 && !bin.HasItems());
    REQUIRE(Until(bin,[]{return Idle();},stall+3000));
    Pump(bin);
    printf("stall=%d register_ms=%llu burst_2000_rebind_100_ms=%llu heartbeats=%d probes=%d peak=%d posts=%d\n",
           stall,reg,burst,heartbeats,queries.load(),maximum.load(),posts.load());
    REQUIRE(heartbeats>(stall/100) && !bin.HasItems() && changes==0);
    REQUIRE(queries==2 && maximum==1 && posts==1 && !bin.ConsumeResult(old,last));
    REQUIRE(locks==2000 && unlocks==2000);
    items=1;
    bin.HandleNotify(0,0);
    REQUIRE(Until(bin,[&]{return Idle() && bin.HasItems();}));
    REQUIRE(changes==1 && last && !bin.ConsumeResult(ticket,last));
    // Failed scan is unknown, not empty.
    fail=1;items=0;
    bin.HandleNotify(0,0); REQUIRE(Until(bin,[]{return Idle();}));
    Pump(bin); REQUIRE(bin.HasItems() && changes==1);
    fail=0;refuse=true;
    bin.HandleNotify(0,0); REQUIRE(Until(bin,[]{return Idle();}));
    Pump(bin); REQUIRE(bin.HasItems() && changes==1);
    refuse=false;
    const auto previous=queries.load();
    Recheck(bin); // retry delivery, not the expensive shell query
    REQUIRE(Until(bin,[&]{return Idle() && !bin.HasItems();}));
    REQUIRE(changes==2 && !last && queries==previous);
    rejectLock=true;bin.HandleNotify(0,0);
    REQUIRE(Until(bin,[]{return Idle();}));Pump(bin);
    REQUIRE(queries==previous && locks==unlocks);
    rejectLock=false;
    // Queued but undelivered result cannot mutate a new registration.
    items=1;bin.HandleNotify(0,0);
    const auto end=GetTickCount64()+3000;
    while (!Idle() && GetTickCount64()<end) Sleep(2);
    REQUIRE(Idle());
    auto stale=ticket.load();
    items=0;bin.Register(sink,WM_APP+2,kReply);
    REQUIRE(!bin.ConsumeResult(stale,last));
    REQUIRE(Until(bin,[]{return Idle();}));Pump(bin);
    REQUIRE(changes==2 && !bin.HasItems());
    bin.Unregister();
    auto dest=std::make_unique<RecycleBin>();
    items=1;blockMs=350;
    dest->Register(sink,WM_APP+2,kReply);
    REQUIRE(Until(bin,[]{return active.load()==1;}));
    const auto count=posts.load();
    const auto close=GetTickCount64();
    dest.reset();
    const auto latency=GetTickCount64()-close;
    REQUIRE(latency<100);
    REQUIRE(Until(bin,[]{return Idle();}));Pump(bin);
    REQUIRE(posts==count && wrongPost==0);
    REQUIRE(KillTimer(nullptr,timer));
    printf("unknown_preserves_cache=ok stale_cookie=ok close_ms=%llu late_posts=0 notification_lock_balance=%d\n",
           latency,unlocks.load()-locks.load());
    return 0;
}
