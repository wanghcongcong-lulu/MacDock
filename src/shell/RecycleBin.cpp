#include "pch.h"

#include "shell/RecycleBin.h"
#include <utility>
#ifdef MACDOCK_INTERNAL_VERIFY
#include "core/FixtureBoundary.h"
#endif

namespace {
// One primary Dock (secondary docks mirror it). State outlives every HWND and is
// trivially destructible. No pool callback ever dereferences a Dock or RecycleBin.
// An Explorer restart replaces the subscriber, not a possibly stalled worker.
constexpr unsigned kRetryBudget = 3;
// A change-notification cookie is an opaque Shell receipt, not a stable
// process-wide identity. Never replay a stale number against a replacement
// Shell. A temporarily absent shell is not evidence that a watch was removed.
struct WatchOwner {
    HWND window{};
    DWORD pid{}, tid{};
    bool operator==(const WatchOwner&) const = default;
    static WatchOwner Current() noexcept {
        WatchOwner owner{};
        owner.window=GetShellWindow();
        if (owner.window) owner.tid=GetWindowThreadProcessId(owner.window,&owner.pid);
        return owner.pid && owner.tid ? owner : WatchOwner{};
    }
};
struct WatchReceipt {
    ULONG token{};
    WatchOwner owner{};
    ULONG_PTR generation{};
    bool BoundTo(ULONG_PTR wanted) const noexcept {
        return token && generation==wanted;
    }
};
struct BinMailbox {
    SRWLOCK lock = SRWLOCK_INIT;
    HWND target = nullptr;
    UINT ready = 0;
    UINT notify = 0;
    DWORD targetThread = 0;
    WatchReceipt watch{};
    bool watchRunning = false;
    bool watchQueueRejected = false;
    unsigned bindRetries = 0;
    unsigned probeRetries = 0;
    bool probeFailed = false;
    bool undelivered = false;
    ULONG_PTR generation = 0;
    bool running = false;
    bool dirty = false;
    bool posted = false;
    bool latest = false;
};
BinMailbox mailbox;
struct Locked {
    Locked() { AcquireSRWLockExclusive(&mailbox.lock); }
    ~Locked() { ReleaseSRWLockExclusive(&mailbox.lock); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};

bool Recipient(HWND hwnd,DWORD thread) noexcept {
    DWORD pid=0;
    return hwnd && thread && GetWindowThreadProcessId(hwnd,&pid)==thread && pid==GetCurrentProcessId();
}

std::optional<bool> ProbeFixedVolumes() noexcept {
    // Even local fixed disks can take minutes here. Never called by the UI.
    const DWORD mask = GetLogicalDrives();
    bool checked = false;
    bool failed = false;
    wchar_t root[] = L"A:\\";
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        root[0] = static_cast<wchar_t>(L'A' + i);
        const auto type = GetDriveTypeW(root);
        if (type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR) failed = true;
        if (type != DRIVE_FIXED) continue;
        checked = true;
        SHQUERYRBINFO info{};
        info.cbSize = sizeof(info);
        if (FAILED(SHQueryRecycleBinW(root, &info))) {
            failed = true;
            continue;
        }
        if (info.i64NumItems > 0 || info.i64Size > 0) return true;
    }
    if (!checked || failed) return std::nullopt;  // Keep last known state on partial failure.
    return false;
}

void CALLBACK RunProbe(PTP_CALLBACK_INSTANCE instance, void*) noexcept {
    CallbackMayRunLong(instance);
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        ULONG_PTR generation = 0;
        {
            Locked guard;
            if (!mailbox.target || !mailbox.dirty || mailbox.watchRunning) {
                mailbox.running = false;
                break;
            }
            mailbox.dirty = false;
            generation = mailbox.generation;
        }
        // No locks across COM or disk access; one dirty bit represents all later events.
        const ULONGLONG start = GetTickCount64();
        const auto result = SUCCEEDED(apartment) ? ProbeFixedVolumes() : std::nullopt;
        {
            Locked guard;
            const bool current=generation==mailbox.generation && Recipient(mailbox.target,mailbox.targetThread);
            if (current) mailbox.probeFailed=!result.has_value();
            if (current && result) {
                mailbox.latest = *result;
                mailbox.probeRetries=kRetryBudget;
                // A queued completion consumes the newest result. Keep the destination
                // stable until this non-waiting post completes. Never send a pointer.
                if (!mailbox.posted)
                    mailbox.posted = !!PostMessageW(mailbox.target, mailbox.ready, generation, 0);
                mailbox.undelivered=!mailbox.posted;
            }
            if (!mailbox.target || !mailbox.dirty || mailbox.watchRunning) {
                mailbox.running = false;
                break;
            }
        }
        // Rate-limit repeated *background* scans under a continuous shell storm.
        // Not a timeout, retry thread or UI wait; a long call consumes the entire budget.
        constexpr DWORD kBurstInterval = 200;
        const auto elapsed = GetTickCount64() - start;
        if (elapsed < kBurstInterval) Sleep(static_cast<DWORD>(kBurstInterval - elapsed));
    }
    if (SUCCEEDED(apartment)) CoUninitialize();
}

void RequestLocked() noexcept {
    mailbox.dirty = true;
    if (mailbox.running || mailbox.watchRunning) return;
    mailbox.running = !!TrySubmitThreadpoolCallback(&RunProbe, nullptr, nullptr);
    if (!mailbox.running) {
        // A queue failure is not an endlessly pending external notification.
        mailbox.dirty=false;
        mailbox.probeFailed=true;
    }
}
// Resolving the virtual folder and (de)registering change notifications
// are also synchronous shell calls. They must never hold the mailbox lock.
// A separate single-flight lane lets shutdown retire an existing watch even
// if the scan lane is still blocked in a provider. A generation check after
// *each* shell boundary collapses rebind storms and discards stale results.
void CALLBACK ReconcileWatch(PTP_CALLBACK_INSTANCE instance,void*) noexcept {
    CallbackMayRunLong(instance);
    const HRESULT apartment=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    bool retriedClose=false;
    for (;;) {
        HWND target{};
        DWORD thread{};
        UINT notify{};
        ULONG_PTR generation{};
        WatchReceipt receipt{};
        bool reportRejection{};
        {
            Locked guard;
            target=mailbox.target;
            thread=mailbox.targetThread;
            notify=mailbox.notify;
            generation=mailbox.generation;
            receipt=mailbox.watch;
            reportRejection=std::exchange(mailbox.watchQueueRejected,false);
        }
        if (reportRejection)
            OutputDebugStringW(L"MacDock: recycle-bin watch resumed after queue rejection.\n");
        if (receipt.token && SUCCEEDED(apartment)) {
            const auto shell=WatchOwner::Current();
            if (shell.pid && (shell!=receipt.owner || SHChangeNotifyDeregister(receipt.token))) {
                receipt={};
            } else {
                OutputDebugStringW(L"MacDock: recycle-bin watch retirement pending.\n");
            }
        }
        const auto current=[&] {
            Locked guard;
            return target==mailbox.target && generation==mailbox.generation;
        };
        // If removal failed, retain the receipt and retry later. Registering a
        // second watch here could leak the old one and duplicate every event.
        if (!receipt.token && SUCCEEDED(apartment) && current() && Recipient(target,thread)) {
            LPITEMIDLIST pidl=nullptr;
            const HRESULT hr=SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder,0,nullptr,&pidl);
            if (SUCCEEDED(hr) && pidl) {
                const auto shell=WatchOwner::Current();
                if (shell.pid && current() && Recipient(target,thread)) {
                    SHChangeNotifyEntry entry{pidl,TRUE};
                    const ULONG token=SHChangeNotifyRegister(target,
                        SHCNRF_ShellLevel|SHCNRF_InterruptLevel|SHCNRF_NewDelivery,
                        SHCNE_ALLEVENTS,notify,1,&entry);
                    if (token) {
                        const auto after=WatchOwner::Current();
                        if (after==shell) receipt={token,shell,generation};
                        else if (!after.pid) receipt={token,shell,0};
                    }
                }
            }
            if (pidl) CoTaskMemFree(pidl);
        }
        {
            Locked guard;
            mailbox.watch=receipt;
            if (target!=mailbox.target || generation!=mailbox.generation) continue;
            if (target && !Recipient(target,thread)) {
                mailbox.target=nullptr;
                mailbox.targetThread=0;
                mailbox.dirty=mailbox.posted=false;
                continue;
            }
            // A closing window no longer polls. Allow one extra attempt on
            // this worker, never a wait in Unregister or a spin on failure.
            if (!target && receipt.token && !retriedClose) {
                retriedClose=true;
                continue;
            }
            mailbox.watchRunning=false;
            // Always sample once at registration, and after a successful bind
            // to catch events that occurred before the observer became live.
            if (target && (receipt.BoundTo(generation) || mailbox.dirty)) RequestLocked();
            break;
        }
    }
    if (SUCCEEDED(apartment)) CoUninitialize();
}

void RequestWatchLocked() noexcept {
    if (mailbox.watchRunning || (!mailbox.watch.token && !mailbox.target)) return;
    mailbox.watchRunning=!!TrySubmitThreadpoolCallback(&ReconcileWatch,nullptr,nullptr);
    if (!mailbox.watchRunning) {
        // Never call a synchronous diagnostics sink on the UI under this lock.
        mailbox.watchQueueRejected=true;
        if (mailbox.target && mailbox.dirty) RequestLocked();
    }
}
} // namespace

RecycleBin::~RecycleBin() {
    Unregister();
    // Unregister can precede destruction. If its submission was refused,
    // give that outstanding receipt one last asynchronous cleanup attempt.
    Locked guard;
    if (!mailbox.target && mailbox.watchQueueRejected) RequestWatchLocked();
}

void RecycleBin::Register(HWND hwnd, UINT notifyMsg, UINT readyMsg) {
    Unregister();
#ifdef MACDOCK_INTERNAL_VERIFY
    if (fixture_boundary::BlockExternal()) return;
#endif
    const DWORD thread=GetCurrentThreadId();
    if (!notifyMsg || !readyMsg || notifyMsg==readyMsg || !Recipient(hwnd,thread)) return;
    Locked guard;
    if (++mailbox.generation==0) ++mailbox.generation;
    m_generation=mailbox.generation;
    mailbox.target=hwnd;
    mailbox.targetThread=thread;
    mailbox.ready=readyMsg;
    mailbox.notify=notifyMsg;
    mailbox.bindRetries=mailbox.probeRetries=kRetryBudget;
    mailbox.probeFailed=false;
    mailbox.undelivered=false;
    mailbox.posted=false;
    mailbox.dirty=true;
    RequestWatchLocked();
}

void RecycleBin::Unregister() {
    if (!m_generation) return;
    Locked guard;
    if (mailbox.generation==m_generation) {
        mailbox.target=nullptr;
        mailbox.targetThread=0;
        mailbox.dirty=false;
        mailbox.posted=false;
        RequestWatchLocked();
    }
    m_generation=0;
}

void RecycleBin::RetryUnavailable() {
    // Invoked from an existing low-rate host poll, not another timer. Never
    // rescan a huge bin just because a non-blocking UI post was refused.
    Locked guard;
    if (!m_generation || m_generation!=mailbox.generation ||
        !Recipient(mailbox.target,mailbox.targetThread)) return;
    if (mailbox.undelivered && !mailbox.posted) {
        mailbox.posted=!!PostMessageW(mailbox.target,mailbox.ready,m_generation,0);
        mailbox.undelivered=!mailbox.posted;
    }
    if (mailbox.watchRunning) return;
    if (!mailbox.running && mailbox.probeFailed && mailbox.probeRetries) {
        --mailbox.probeRetries;
        mailbox.dirty=true;
    }
    // Watch repair is independent of a stalled probe. A receipt from the
    // previous generation is a cleanup obligation, not an active binding.
    if (!mailbox.watch.BoundTo(m_generation) && mailbox.bindRetries) {
        --mailbox.bindRetries;
        RequestWatchLocked();
    } else if (mailbox.dirty) {
        RequestLocked();
    }
}

void RecycleBin::HandleNotify(WPARAM wParam, LPARAM lParam) {
#ifdef MACDOCK_INTERNAL_VERIFY
    if (fixture_boundary::BlockExternal()) return;
#endif
    PIDLIST_ABSOLUTE* pidls = nullptr;
    LONG eventId = 0;
    HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wParam), static_cast<DWORD>(lParam),
                                             &pidls, &eventId);
    if (!lock) return;
    SHChangeNotification_Unlock(lock);
    Locked guard;
    if (m_generation && m_generation == mailbox.generation && mailbox.target) {
        mailbox.probeRetries=kRetryBudget;
        RequestLocked();
    }
}

bool RecycleBin::ConsumeResult(WPARAM generation, bool& outHasItems) {
    Locked guard;
    if (!generation || generation != m_generation || generation != mailbox.generation ||
        !mailbox.target || !mailbox.posted) return false;
    mailbox.posted = false;
    if (mailbox.latest == m_hasItems) return false;
    outHasItems = m_hasItems = mailbox.latest;
    return true;
}
