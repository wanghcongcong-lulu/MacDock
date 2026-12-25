// Synthetic only. No MacDock client, sidecar, system key, real user token, or named kernel object.
#include "pch.h"
#include "core/Log.h"
#include "core/StringUtil.h"
#include <atomic>
#include <cstdio>
#include <thread>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <condition_variable>
#include <deque>

namespace Log { void Write(const wchar_t*, ...) {} }
namespace fake {
int checks = 0, failed = 0;
void Check(bool ok, const char* expr, int line) {
    ++checks;
    if (!ok) { ++failed; std::printf("FAIL:%d %s\n",line,expr); }
}
#define REQUIRE(x) fake::Check(!!(x),#x,__LINE__)
char wrongProc, wrongEvent, ourProc, fakeThread, parentSync, fakeJob, fakePipe;
constexpr DWORD otherPid = 8888, childPid = 9999;
const DWORD ui = GetCurrentThreadId();
std::atomic<DWORD> windowPid{otherPid};
int launches = 0, jobBound = 0, closes = 0, ownStops = 0, callbackCount = 0;
int processHandles = 0, jobHandles = 0, startupAttributes = 0, threadHandles = 0, syncHandles = 0;
bool nested = true, graceful = true, acceptWork = true, resumeFails = false, cancelLaunch = false;
std::atomic<bool> exited{true}, peerExited{false}, exactImage{false}, holdDrain{false};
std::atomic<int> queryHandles{}, invalidRights{}, gracefulRequests{}, connections{}, drainStarted{};
std::atomic<DWORD> clientPid{childPid};
std::atomic<bool> wrongTag{}, failEvent{}, onlyOnce{}, peerWindowAbsent{};
std::wstring lastCommand;
DWORD lastCreationFlags = 0, lastJobFlags = 0, lastParentRights = 0;
HANDLE stopEvent = nullptr;
bool listedHandles = false;
std::function<void()> onCreate;
std::deque<std::pair<PTP_SIMPLE_CALLBACK, void*>> tasks;
BOOL WINAPI Submit(PTP_SIMPLE_CALLBACK fn, void* arg, PTP_CALLBACK_ENVIRON) {
    if (!acceptWork) return FALSE;
    tasks.emplace_back(fn, arg);
    return TRUE;
}
void Work() {
    while (!tasks.empty()) {
        auto [fn, arg] = tasks.front();
        tasks.pop_front();
        std::thread task([=] { fn(nullptr, arg); });
        task.join();
        ++callbackCount;
    }
}
BOOL WINAPI Duplicate(HANDLE, HANDLE, HANDLE, LPHANDLE dest, DWORD rights, BOOL inherit, DWORD options) {
    if (!inherit || options != 0) return FALSE;
    lastParentRights = rights;
    ++syncHandles;
    *dest = &parentSync;
    return TRUE;
}
BOOL WINAPI InitAttributes(LPPROC_THREAD_ATTRIBUTE_LIST list, DWORD n, DWORD, PSIZE_T size) {
    if (!list) { *size = 128; return FALSE; }
    ++startupAttributes;
    return n == 1;
}
BOOL WINAPI SetAttributes(LPPROC_THREAD_ATTRIBUTE_LIST, DWORD, DWORD_PTR which, PVOID values, SIZE_T length,
                          PVOID, PSIZE_T) {
    const auto handles = static_cast<const HANDLE*>(values);
    listedHandles = which == PROC_THREAD_ATTRIBUTE_HANDLE_LIST && length == sizeof(HANDLE) * 2 &&
                    handles[0] == &parentSync && handles[1] != nullptr;
    if (listedHandles) stopEvent = handles[1];
    return listedHandles;
}
void WINAPI DropAttributes(LPPROC_THREAD_ATTRIBUTE_LIST) { --startupAttributes; }
BOOL WINAPI Launch(LPCWSTR, LPWSTR command, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL inherit,
                  DWORD flags, LPVOID, LPCWSTR, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    if (onCreate) onCreate();
    if (cancelLaunch || !inherit || !listedHandles || si->cb != sizeof(STARTUPINFOEXW)) return FALSE;
    ++launches;
    lastCommand = command;
    lastCreationFlags = flags;
    pi->dwProcessId = childPid;
    pi->hProcess = &ourProc;
    pi->hThread = &fakeThread;
    ++processHandles;
    ++threadHandles;
    exited = false;
    return TRUE;
}
HANDLE WINAPI Job(LPSECURITY_ATTRIBUTES, LPCWSTR) { ++jobHandles; return &fakeJob; }
BOOL WINAPI Limit(HANDLE, JOBOBJECTINFOCLASS, LPVOID data, DWORD) {
    lastJobFlags = static_cast<JOBOBJECT_EXTENDED_LIMIT_INFORMATION*>(data)->BasicLimitInformation.LimitFlags;
    return TRUE;
}
BOOL WINAPI Assign(HANDLE job, HANDLE process) {
    if (!nested || job != &fakeJob || process != &ourProc) return FALSE;
    ++jobBound;
    return TRUE;
}
DWORD WINAPI Resume(HANDLE h) { return h == &fakeThread && !resumeFails ? 1 : MAXDWORD; }
DWORD WINAPI ProcessId(HANDLE h) { return h == &ourProc ? childPid : (h == &wrongProc ? otherPid : 0); }
BOOL WINAPI QueryImage(HANDLE h, DWORD, LPWSTR out, LPDWORD size) {
    if (h != &wrongProc) return FALSE;
    const auto image = exactImage.load() ? L"Z:\\fixture\\tools\\DynamicIsland\\MacDockIsland.exe"
                                         : L"Z:\\other\\tools\\DynamicIsland\\MacDockIsland.exe";
    if (*size <= wcslen(image)) return FALSE;
    wcscpy_s(out, *size, image);
    *size = static_cast<DWORD>(wcslen(image));
    return TRUE;
}
BOOL WINAPI Peer(HANDLE, PULONG pid) { *pid = clientPid; return TRUE; }
std::atomic<int> delivered{0};

int badPosts = 0, badEvents = 0, opens = 0, wrongStops = 0, uiWaits = 0, reloads = 0;
DWORD WINAPI Image(HMODULE, LPWSTR out, DWORD n) {
    const wchar_t text[] = L"Z:\\fixture\\MacDock.exe";
    wcscpy_s(out, n, text);
    return ARRAYSIZE(text)-1;
}
DWORD WINAPI Attributes(LPCWSTR) { return FILE_ATTRIBUTE_NORMAL; }
HWND WINAPI Find(LPCWSTR, LPCWSTR title) {
    if (peerWindowAbsent || !title || wrongTag) return nullptr;
    return windowPid ? reinterpret_cast<HWND>(&windowPid) : nullptr;
}
BOOL WINAPI Valid(HWND w) { return w == reinterpret_cast<HWND>(&windowPid); }
DWORD WINAPI WindowOwner(HWND w, LPDWORD pid) {
    if (!Valid(w)) return 0;
    if (pid) *pid = windowPid;
    return 1;
}
BOOL WINAPI Post(HWND w, UINT msg, WPARAM, LPARAM) {
    if (Valid(w) && windowPid == otherPid && exactImage && !peerExited && msg == WM_CLOSE) ++gracefulRequests;
    else if (Valid(w) && windowPid == otherPid && exactImage && !peerExited && msg == WM_APP + 107) ++reloads;
    else if (!Valid(w) || windowPid != childPid) ++badPosts;
    else if (msg == WM_APP + 107) ++reloads;
    return TRUE;
}
HANDLE WINAPI ForeignEvent(DWORD, BOOL, LPCWSTR) { ++opens; return &wrongEvent; }
HANDLE WINAPI ForeignProcess(DWORD access, BOOL, DWORD pid) {
    if (access != (PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE)) { ++invalidRights; return nullptr; }
    if (pid != otherPid) return nullptr;
    ++queryHandles;
    return &wrongProc;
}
BOOL WINAPI Token(HANDLE, DWORD, PHANDLE) { return FALSE; }
enum class Io { Connect, Read, Write, Good };
std::atomic<Io> io{Io::Connect};
std::atomic<int> pipes{}, events{}, pokes{}, cancels{}, drained{}, freedPending{}, started{};
std::atomic<HANDLE> pending{};
std::atomic_bool sent{};
HANDLE WINAPI CreatePipe(LPCWSTR, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, LPSECURITY_ATTRIBUTES) {
    ++pipes;
    return &fakePipe;
}
HANDLE WINAPI Poke(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) {
    ++pokes;
    return INVALID_HANDLE_VALUE;
}
BOOL Defer(OVERLAPPED* o) {
    pending.store(o->hEvent);
    ++started;
    SetLastError(ERROR_IO_PENDING);
    return FALSE;
}
BOOL WINAPI Connect(HANDLE, OVERLAPPED* o) {
    const int attempt = ++connections;
    if (io == Io::Connect || (onlyOnce && attempt > 1)) return Defer(o);
    return TRUE;
}
BOOL WINAPI Disconnect(HANDLE) { return TRUE; }
BOOL WINAPI Peek(HANDLE, LPVOID, DWORD, LPDWORD, LPDWORD avail, LPDWORD) {
    *avail = (io == Io::Read || (io == Io::Good && !sent)) ? 256 : 0;
    return TRUE;
}
BOOL WINAPI Read(HANDLE, LPVOID p, DWORD n, LPDWORD got, OVERLAPPED* o) {
    if (io == Io::Read) return Defer(o);
    static constexpr char config[] =
        "{\"t\":\"cfg_b\",\"k\":\"islandAutoCollapse\",\"v\":null}\n"
        "{\"t\":\"cfg_b\",\"k\":\"islandAutoCollapse\",\"v\":true}\n"
        "{\"t\":\"cfg_b\",\"k\":\"islandAutoCollapse\",\"v\":false}\n"
        "{\"t\":\"cfg_s\",\"k\":\"wakeTrayApp\",\"v\":\"legacy|hint\"}\n";
    if (n < sizeof(config)-1 || sent.exchange(true)) return FALSE;
    memcpy(p, config, sizeof(config)-1); *got = sizeof(config)-1;
    return TRUE;
}
BOOL WINAPI Write(HANDLE, LPCVOID, DWORD n, LPDWORD out, OVERLAPPED* o) {
    if (io == Io::Write) return Defer(o);
    *out = n;
    return TRUE;
}
BOOL WINAPI Cancel(HANDLE, OVERLAPPED* o) {
    if (o && o->hEvent == pending.load()) ++cancels;
    return TRUE;
}
BOOL WINAPI Result(HANDLE, OVERLAPPED* o, DWORD* got, BOOL wait) {
    *got = 0;
    if (wait && o->hEvent == pending.load()) {
        ++drainStarted;
        for (int i = 0; holdDrain && i < 500; ++i) ::Sleep(1);
        ++drained;
        pending.store(nullptr);
        SetLastError(ERROR_OPERATION_ABORTED);
    } else SetLastError(ERROR_IO_INCOMPLETE);
    return FALSE;
}
HANDLE WINAPI Event(LPSECURITY_ATTRIBUTES, BOOL manual, BOOL initial, LPCWSTR) {
    if (failEvent) return nullptr;
    auto h = ::CreateEventW(nullptr, manual, initial, nullptr);
    if (h) ++events;
    return h;
}
BOOL WINAPI Signal(HANDLE h) {
    if (h == &wrongEvent) { ++badEvents; return TRUE; }
    return ::SetEvent(h);
}
BOOL WINAPI Close(HANDLE h) {
    if (h == &wrongEvent) return TRUE;
    if (h == &wrongProc) { --queryHandles; return TRUE; }
    if (h == &ourProc) { --processHandles; ++closes; return TRUE; }
    if (h == &fakeJob) { --jobHandles; return TRUE; }
    if (h == &fakeThread) { --threadHandles; return TRUE; }
    if (h == &parentSync) { --syncHandles; return TRUE; }
    if (h == &fakePipe) { --pipes; return TRUE; }
    if (pending.load() == h) { pending.store(nullptr); ++freedPending; }
    if (h && ::CloseHandle(h)) { --events; return TRUE; }
    return FALSE;
}
DWORD WINAPI Wait(HANDLE h, DWORD ms) {
    if (h == &wrongProc) {
        if (GetCurrentThreadId() == ui && ms > 0) ++uiWaits;
        return peerExited ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    }
    if (h == &ourProc) {
        if (GetCurrentThreadId() == ui && ms > 0) ++uiWaits;
        if (ms && graceful && stopEvent && ::WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) exited = true;
        return exited ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    }
    if (h == &parentSync) return peerExited ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    return ::WaitForSingleObject(h, ms);
}
BOOL WINAPI Terminate(HANDLE h, UINT) {
    if (h == &wrongProc) ++wrongStops;
    if (h == &ourProc) { ++ownStops; exited = true; }
    return TRUE;
}
template<class F> bool Until(F predicate) {
    for (int n = 0; n < 2000; ++n) {
        if (predicate()) return true;
        ::Sleep(1);
    }
    return false;
}
}
// The island sends small newline-delimited actions. Verify that the UI
// never accepts an unconfigured stream or appends to a partial frame.
namespace writer_fixture {
char slot;
bool allowMode, nonblocking;
unsigned writes;
enum class Reply { All, Busy, Partial, Broken } reply;
BOOL WINAPI SetMode(HANDLE h, LPDWORD mode, LPDWORD max, LPDWORD timeout) {
    nonblocking = h == &slot && allowMode && mode && *mode == (PIPE_READMODE_BYTE | PIPE_NOWAIT) &&
                  !max && !timeout;
    return nonblocking;
}
BOOL WINAPI Send(HANDLE h, LPCVOID, DWORD n, LPDWORD sent, LPOVERLAPPED op) {
    ++writes;
    if (!nonblocking || h != &slot || !sent || op || !n) return FALSE;
    if (reply == Reply::Broken) return FALSE;
    *sent = reply == Reply::All ? n : reply == Reply::Partial ? n - 1 : 0;
    return TRUE;
}
}
#define SetNamedPipeHandleState writer_fixture::SetMode
#define WriteFile writer_fixture::Send
#include "shell/IslandPipeWriter.h"
#undef WriteFile
#undef SetNamedPipeHandleState

void ClientWriterRegression() {
    using namespace writer_fixture;
    island_ipc::ClientWriter writer;
    const std::string frame="{\"t\":\"cfg_b\",\"k\":\"islandAutoCollapse\",\"v\":false}\n";
    REQUIRE(!writer.Bind(&slot) && !writer.Connected());
    REQUIRE(!writer.Send(frame) && !writes);
    allowMode=true;
    for (int n=0; n<100; ++n) {
        for (auto fault : {Reply::Busy, Reply::Partial, Reply::Broken}) {
            nonblocking=false;
            REQUIRE(writer.Bind(&slot) && nonblocking && writer.Connected());
            const auto start=writes;
            REQUIRE(!writer.Send("") && !writer.Send("truncated") && !writer.Send(frame+frame));
            REQUIRE(!writer.Send(std::string(65536,'s')+"\n") && writes==start);
            reply=Reply::All;
            REQUIRE(writer.Send(frame) && writes==start+1);
            reply=fault;
            REQUIRE(!writer.Send(frame) && writes==start+2 && !writer.Connected());
            reply=Reply::All;
            REQUIRE(!writer.Send(frame) && writes==start+2);
            REQUIRE(writer.Detach()==&slot && writer.Detach()==INVALID_HANDLE_VALUE);
        }
    }
}

#define GetModuleFileNameW fake::Image
#define GetFileAttributesW fake::Attributes
#define FindWindowW fake::Find
#define IsWindow fake::Valid
#define GetWindowThreadProcessId fake::WindowOwner
#define PostMessageW fake::Post
#define OpenEventW fake::ForeignEvent
#define OpenProcess fake::ForeignProcess
#define OpenProcessToken fake::Token
#define CreateNamedPipeW fake::CreatePipe
#define CreateFileW fake::Poke
#define ConnectNamedPipe fake::Connect
#define DisconnectNamedPipe fake::Disconnect
#define PeekNamedPipe fake::Peek
#define ReadFile fake::Read
#define WriteFile fake::Write
#define CancelIoEx fake::Cancel
#define GetOverlappedResult fake::Result
#define CreateEventW fake::Event
#define SetEvent fake::Signal
#define CloseHandle fake::Close
#define WaitForSingleObject fake::Wait
#define TerminateProcess fake::Terminate
#define GetProcessId fake::ProcessId
#define QueryFullProcessImageNameW fake::QueryImage
#define GetNamedPipeClientProcessId fake::Peer
#include "shell/IslandIpc.h"
#define TrySubmitThreadpoolCallback fake::Submit
#define DuplicateHandle fake::Duplicate
#define InitializeProcThreadAttributeList fake::InitAttributes
#define UpdateProcThreadAttribute fake::SetAttributes
#define DeleteProcThreadAttributeList fake::DropAttributes
#define CreateProcessW fake::Launch
#define CreateJobObjectW fake::Job
#define SetInformationJobObject fake::Limit
#define AssignProcessToJobObject fake::Assign
#define ResumeThread fake::Resume
#include "shell/IslandProcessController.cpp"

int main() {
    using namespace fake;
    ClientWriterRegression();
    {
        IslandProcessController off;
        REQUIRE(!off.IsRunning());
        off.NotifyConfigChanged();
        off.SyncState(false);
        off.Stop();
    }
    std::printf("unused-controller foreignEvent=%d foreignPost=%d open=%d terminate=%d UIwait=%d\n",
                badEvents,badPosts,opens,wrongStops,uiWaits);
    REQUIRE(!badEvents); REQUIRE(!badPosts); REQUIRE(!opens); REQUIRE(!wrongStops); REQUIRE(!uiWaits);

    using island_ipc::ManagedLaunch;
    using island_ipc::FindManagedIslandWindow;
    IslandProcessController ctl;
    ctl.SyncState(true);
    REQUIRE(ctl.IsTransitioning() && !ctl.IsRunning());
    Work();
    REQUIRE(ctl.IsRunning() && !ctl.IsTransitioning());
    REQUIRE(launches == 1 && processHandles == 1 && jobHandles == 1 && jobBound == 1);
    REQUIRE(lastParentRights == SYNCHRONIZE && listedHandles && !syncHandles && !startupAttributes);
    REQUIRE((lastJobFlags & JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK) != 0);
    REQUIRE((lastJobFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0);
    REQUIRE((lastCreationFlags & CREATE_SUSPENDED) != 0 && (lastCreationFlags & EXTENDED_STARTUPINFO_PRESENT) != 0);
    REQUIRE(!FindManagedIslandWindow());
    ctl.NotifyConfigChanged();
    REQUIRE(!badPosts);
    windowPid = childPid;
    REQUIRE(FindManagedIslandWindow() != nullptr);
    ctl.SyncState(true);
    REQUIRE(reloads == 1 && launches == 1);
    wrongTag = true;
    REQUIRE(!FindManagedIslandWindow());
    wrongTag = false;
    ManagedLaunch parsed;
    const auto start = lastCommand.find(ManagedLaunch::kPrefix);
    REQUIRE(start != std::wstring::npos);
    if (start != std::wstring::npos) REQUIRE(ManagedLaunch::Parse(lastCommand.substr(start), parsed));
    REQUIRE(parsed.hostPid == GetCurrentProcessId() && parsed.parent == &parentSync && parsed.stop == stopEvent);
    REQUIRE(parsed.Active());
    peerExited = true;
    REQUIRE(!parsed.Active());
    peerExited = false;
    for (auto bad : {L"", L"0,4,8", L"12,0,8", L"12,4,4", L"-1,1,2", L"3,4,5junk", L"4,8,12,16",
                     L"4294967296,4,8", L"3,4,18446744073709551616"}) {
        REQUIRE(!ManagedLaunch::Parse(std::wstring(ManagedLaunch::kPrefix) + bad, parsed));
    }

    auto& server = island_ipc::HostPipeServer::Instance();
    failEvent = true;
    REQUIRE(!server.Start({}, {}));
    failEvent = false;
    REQUIRE(!server.IsClientConnected());
    int expected = 0;
    for (int cycle = 0; cycle < 10; ++cycle) {
        for (auto mode : {Io::Connect, Io::Read, Io::Write}) {
            io = mode;
            REQUIRE(server.Start({}, {}));
            if (mode == Io::Write) REQUIRE(server.EnqueueFrame("test\n"));
            ++expected;
            REQUIRE(Until([&]{return started.load() == expected;}));
            server.Stop();
            REQUIRE(Until([&]{return events == 1 && pipes == 0;}));
            REQUIRE(cancels.load() == expected);
            REQUIRE(drained.load() == expected);
            REQUIRE(freedPending.load() == 0);
            REQUIRE(!server.IsClientConnected() && !server.EnqueueFrame("late\n"));
        }
    }
    // Hold completion on the old worker. Stop must not wait on it, and a
    // newly started session may deliver explicit commands independently.
    holdDrain = true;
    io = Io::Read;
    REQUIRE(server.Start([](auto&, bool){ ++delivered; }, {}));
    REQUIRE(Until([&]{ return started.load() == expected + 1; }));
    server.Stop();
    REQUIRE(Until([&]{return drainStarted.load() == expected + 1;}));
    REQUIRE(drained.load() == expected);
    io = Io::Good;
    sent = false;
    std::atomic<int> truth{}, falsity{}, legacy{};
    REQUIRE(server.Start([&](const std::wstring& key, bool value) {
        if (key == L"islandAutoCollapse") { if (value) ++truth; else ++falsity; }
    }, [&](const std::wstring& key, const std::wstring& text) {
        if (key == L"wakeTrayApp" && text == L"legacy|hint") ++legacy;
    }));
    REQUIRE(Until([&]{ return legacy == 1; }));
    REQUIRE(truth == 1 && falsity == 1 && delivered == 0);
    holdDrain = false;
    REQUIRE(Until([&]{return drained.load() == expected + 1;}));
    REQUIRE(server.IsClientConnected());
    server.Stop();
    REQUIRE(Until([&]{return events == 1 && pipes == 0;}));

    // Reentrant stop during dispatch must not deadlock or replay the other two lines.
    sent = false;
    REQUIRE(server.Start([&](auto&, bool) { ++delivered; server.Stop(); }, {}));
    REQUIRE(Until([&]{return events == 1 && pipes == 0;}));
    REQUIRE(delivered == 1 && !server.IsClientConnected());
    REQUIRE(!pokes && !freedPending);
    std::printf("managed-pipe pending=%d cancel=%d drained=%d earlyRelease=%d pokes=%d\n",
                started.load(),cancels.load(),drained.load(),freedPending.load(),pokes.load());
    ctl.Stop();
    REQUIRE(!parsed.Active() && !ctl.IsRunning() && !FindManagedIslandWindow());
    ctl.SyncState(true);
    REQUIRE(tasks.size() == 1);
    Work();
    REQUIRE(ctl.IsRunning() && launches == 2 && !ownStops && !uiWaits);
    for (int cycle = 0; cycle < 100; ++cycle) {
        graceful = cycle % 2 == 0;
        nested = cycle % 3 != 0;
        const int ends = ownStops;
        ctl.Stop();
        ctl.SyncState(true);
        ctl.SyncState(false);
        ctl.SyncState(true);
        REQUIRE(tasks.size() == 1);
        Work();
        REQUIRE(ctl.IsRunning() && !ctl.IsTransitioning());
        REQUIRE(!uiWaits && !wrongStops && ownStops == ends + !graceful);
        REQUIRE(processHandles == 1 && jobHandles == static_cast<int>(nested) && events == 1);
        REQUIRE(!startupAttributes && !syncHandles && !threadHandles);
    }
    graceful = true;
    nested = true;
    exited = true;  // stale/reused PID, same class and title
    REQUIRE(!ctl.IsRunning() && !FindManagedIslandWindow());
    ctl.NotifyConfigChanged();
    REQUIRE(reloads == 1);
    ctl.SyncState(true);
    Work();
    REQUIRE(ctl.IsRunning() && processHandles == 1);
    ctl.Stop();
    Work();
    REQUIRE(!processHandles && !events && !jobHandles);

    acceptWork = false;
    ctl.SyncState(true);
    REQUIRE(!ctl.IsRunning() && !ctl.IsTransitioning());
    acceptWork = true;
    resumeFails = true;
    ctl.SyncState(true);
    Work();
    REQUIRE(!ctl.IsRunning() && !processHandles && !events && !jobHandles);
    resumeFails = false;
    cancelLaunch = true;
    ctl.SyncState(true);
    Work();
    REQUIRE(!ctl.IsRunning() && !events && !startupAttributes && !syncHandles);
    cancelLaunch = false;
    {
        IslandProcessController temporary;
        temporary.SyncState(true);
    }
    const int before = launches;
    Work();
    REQUIRE(before == launches && !events && !processHandles);
    {
        IslandProcessController temporary;
        temporary.SyncState(true);
        Work();
        REQUIRE(temporary.IsRunning());
    }
    Work(); // teardown retains no pointer into the expired controller
    REQUIRE(!processHandles && !threadHandles && !jobHandles && !events);

    // Standalone compatibility: same path + exact title + verified connection,
    // never by class or PID alone. No host destructor closes this borrowed peer.
    clientPid = otherPid;
    windowPid = otherPid;
    io = Io::Good;
    onlyOnce = true;
    auto clean = [&]{return !events && !pipes && !queryHandles;};
    for (int reason = 0; reason < 4; ++reason) {
        exactImage = reason != 0;
        peerExited = reason == 1;
        wrongTag = reason == 2;
        peerWindowAbsent = reason == 3;
        connections = 0;
        sent = false;
        REQUIRE(server.Start({}, {}));
        REQUIRE(Until([&]{return connections >= 2;}));
        REQUIRE(!server.IsClientConnected() && !FindManagedIslandWindow() && !ctl.IsRunning());
        REQUIRE(!ctl.RequestManualClose());
        server.Stop();
        REQUIRE(Until(clean));
    }
    wrongTag = false;
    peerWindowAbsent = false;
    exactImage = true;
    peerExited = false;
    onlyOnce = false;
    const int beforeManual = launches;
    for (int host = 0; host < 5; ++host) {
        sent = false;
        connections = 0;
        REQUIRE(server.Start({}, {}));
        REQUIRE(Until([&]{return server.IsClientConnected() && sent.load();}));
        REQUIRE(ctl.IsRunning() && FindManagedIslandWindow() && queryHandles == 1);
        {
            IslandProcessController empty;
            empty.Stop();
            empty.SyncState(false);
        }
        ctl.SyncState(true);
        REQUIRE(!ctl.IsTransitioning() && launches == beforeManual && gracefulRequests == host);
        REQUIRE(ctl.RequestManualClose());
        REQUIRE(gracefulRequests == host + 1);
        server.Stop();
        REQUIRE(Until(clean));
        REQUIRE(!ctl.IsRunning() && !ctl.RequestManualClose());
    }
    REQUIRE(!wrongStops && !invalidRights && !badEvents && !badPosts && !uiWaits);
    REQUIRE(!tasks.size() && !processHandles && !jobHandles && !syncHandles && !threadHandles && !events && !pipes);
    REQUIRE(!freedPending && !pokes && launches == closes);
    std::printf("controller jobs=%d launches=%d closes=%d ownedFallback=%d manualRequests=%d pidForce=%d foreignPost=%d UIwait=%d\n",
                callbackCount, launches, closes, ownStops, gracefulRequests.load(), wrongStops, badPosts, uiWaits);
    std::printf("IslandLifecycleTests checks=%d failed=%d\n", checks, failed);
    return failed ? 1 : 0;
}
