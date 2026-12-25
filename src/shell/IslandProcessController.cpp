#include "pch.h"

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/IslandIpc.h"
#include "shell/IslandProcessController.h"

namespace {
using island_ipc::ManagedClient;
using island_ipc::NativeHandle;
constexpr UINT kIslandMsgReloadConfig = WM_APP + 107;

// One launch owns one event, one process and (where supported) its own job.
// Never rediscover ownership by window class, PID or the public --stop event.
struct IslandChild {
    explicit IslandChild(std::shared_ptr<ManagedClient> owner) : client(std::move(owner)) {}
    ~IslandChild() {
        if (process) client->Unbind(process.get());
    }

    std::shared_ptr<ManagedClient> client;
    NativeHandle stop;
    NativeHandle job;
    NativeHandle process;
    bool retiring = false;

    bool Alive() const {
        return process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT;
    }
    void RequestStop() {
        if (retiring || !process) return;
        retiring = true;
        client->Retire(process.get());
        if (stop) SetEvent(stop.get());
    }
    void FinishOnWorker() {
        RequestStop();
        if (WaitForSingleObject(process.get(), 1200) == WAIT_TIMEOUT) {
            // Only the original CreateProcess handle, never a reopened PID.
            if (TerminateProcess(process.get(), 0)) {
                WaitForSingleObject(process.get(), 300);
            } else {
                LOG(L"IslandProcessController: companion did not exit (%lu)", GetLastError());
            }
        }
    }

    // A restrictive outer job can prohibit nesting. In that case the inherited
    // parent wait handle remains the orphan-cleanup path in the child.
    void AttachJob() {
        NativeHandle guard(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        if (guard && SetInformationJobObject(guard.get(), JobObjectExtendedLimitInformation, &info, sizeof(info)) &&
            AssignProcessToJobObject(guard.get(), process.get())) {
            job = std::move(guard);
        } else {
            LOG(L"IslandProcessController: no nested job (%lu); using inherited host lifetime", GetLastError());
        }
    }

    bool Launch(const std::atomic<bool>& wanted) {
        const auto path = IslandProcessController::ResolveExecutablePath();
        if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
        const auto directory = Str::ParentDirectory(path);
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        stop.reset(CreateEventW(&attributes, TRUE, FALSE, nullptr));
        HANDLE source = nullptr;
        if (!stop || !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &source,
                                      SYNCHRONIZE, TRUE, 0)) return false;
        NativeHandle parent(source);
        const island_ipc::ManagedLaunch launch{GetCurrentProcessId(), parent.get(), stop.get()};
        std::wstring command = L"\"" + path + L"\" " + launch.Argument();

        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        std::vector<BYTE> storage(bytes);
        auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return false;
        HANDLE inherited[] = {parent.get(), stop.get()};
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = list;
        PROCESS_INFORMATION pi{};
        const bool created = UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                        sizeof(inherited), nullptr, nullptr) &&
            wanted.load() && CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, nullptr,
                directory.empty() ? nullptr : directory.c_str(), &startup.StartupInfo, &pi);
        const DWORD error = GetLastError();
        DeleteProcThreadAttributeList(list);
        SetHandleInformation(stop.get(), HANDLE_FLAG_INHERIT, 0);
        if (!created) {
            SetLastError(error);
            return false;
        }
        process.reset(pi.hProcess);
        NativeHandle thread(pi.hThread);
        AttachJob();
        if (!wanted.load() || !client->Bind(process.get()) || ResumeThread(thread.get()) == MAXDWORD) {
            RequestStop();
            TerminateProcess(process.get(), 1);  // still suspended, no window or user state
            return false;
        }
        LOG(L"IslandProcessController: launched owned companion (PID=%lu)", pi.dwProcessId);
        return true;
    }
};
}  // namespace

// Slow launch, orderly exit, and an immediately requested restart are serialized
// off the window thread. A callback retains only this state, never DockWindow or
// the controller. A burst of toggles converges to the last requested state.
struct IslandProcessController::State : std::enable_shared_from_this<State> {
    std::mutex mutex;
    std::atomic<bool> wanted{false};
    bool busy = false;
    uint64_t generation = 0;
    std::shared_ptr<ManagedClient> client = ManagedClient::ForHost();
    std::unique_ptr<IslandChild> child;

    void Reconcile() {
        for (;;) {
            std::unique_ptr<IslandChild> previous;
            uint64_t attempt = 0;
            {
                std::lock_guard lock(mutex);
                if (!child && !wanted.load()) { busy = false; return; }
                previous = std::move(child);
                attempt = generation;
            }
            if (previous) {
                previous->FinishOnWorker();
                continue;
            }
            auto next = std::make_unique<IslandChild>(client);
            const bool launched = next->Launch(wanted);
            if (!launched && wanted.load()) LOG(L"IslandProcessController: launch failed (%lu)", GetLastError());
            std::lock_guard lock(mutex);
            if (!launched && wanted.load() && generation != attempt) continue;
            if (launched) child = std::move(next);
            if (!launched || wanted.load()) { busy = false; return; }
            // Stop requested during process creation. Keep the sole worker until it has retired the child.
        }
    }

    static void CALLBACK Worker(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
        std::unique_ptr<std::shared_ptr<State>> hold(static_cast<std::shared_ptr<State>*>(context));
        if (instance) CallbackMayRunLong(instance);
        try {
            (*hold)->Reconcile();
        } catch (...) {
            std::lock_guard lock((*hold)->mutex);
            (*hold)->busy = false;
            LOG(L"IslandProcessController: companion lifecycle failed");
        }
    }

    void Request(bool enabled) {
        std::lock_guard lock(mutex);
        if (wanted.exchange(enabled) != enabled) ++generation;
        if (!enabled && child) child->RequestStop();
        if (busy || (!enabled && !child)) return;
        if (enabled && ((child && child->Alive()) || client->Manual())) {
            Reload();
            return;
        }
        busy = true;
        auto* retained = new (std::nothrow) std::shared_ptr<State>(shared_from_this());
        if (!retained || !TrySubmitThreadpoolCallback(&Worker, retained, nullptr)) {
            delete retained;
            busy = false;
            if (child && child->retiring) child.reset();
            LOG(L"IslandProcessController: lifecycle worker not available (%lu)", GetLastError());
        }
    }

    void Reload() const {
        if ((!child || child->retiring || !child->Alive()) && !client->Manual()) return;
        if (const auto window = island_ipc::FindManagedIslandWindow()) {
            PostMessageW(window, kIslandMsgReloadConfig, 0, 0);
        }
    }
};

IslandProcessController::IslandProcessController() : m_state(std::make_shared<State>()) {}
IslandProcessController::~IslandProcessController() { Stop(); }
void IslandProcessController::SyncState(bool enabled) { m_state->Request(enabled); }
void IslandProcessController::Stop() { m_state->Request(false); }
bool IslandProcessController::IsRunning() const {
    std::lock_guard lock(m_state->mutex);
    return (m_state->wanted && m_state->child && m_state->child->Alive()) || m_state->client->Manual();
}
bool IslandProcessController::RequestManualClose() const {
    // Only an explicit user toggle may request polite shutdown from an
    // independently started, verified peer. Stop()/destruction never do this.
    const auto window = island_ipc::FindIslandWindow();
    const DWORD pid = island_ipc::WindowPid(window);
    return pid && m_state->client->Manual(pid) && PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
}
bool IslandProcessController::IsTransitioning() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->busy;
}
void IslandProcessController::NotifyConfigChanged() const {
    std::lock_guard lock(m_state->mutex);
    m_state->Reload();
}

std::wstring IslandProcessController::ResolveExecutablePath() {
    wchar_t modBuf[MAX_PATH * 2]{};
    const DWORD length = GetModuleFileNameW(nullptr, modBuf, ARRAYSIZE(modBuf));
    if (!length || length >= ARRAYSIZE(modBuf)) return {};
    const std::wstring exeDir = Str::ParentDirectory(modBuf);
    const std::wstring candidate1 = exeDir + L"\\tools\\DynamicIsland\\MacDockIsland.exe";
    if (GetFileAttributesW(candidate1.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return candidate1;
    }
    const std::wstring candidate2 = exeDir + L"\\MacDockIsland.exe";
    if (GetFileAttributesW(candidate2.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return candidate2;
    }
    return candidate1;
}
