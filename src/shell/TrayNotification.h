#pragma once

#include <windows.h>
#include <shellapi.h>
#include <memory>
#include <new>
#include "shell/AppBarExplorer.h"

// One serial lane for MacDock's own notification icon. Only POD values cross
// this boundary: never a DockWindow*, HWND callback, or shared UI HICON.
class TrayNotification {
    struct Target {
        HWND hwnd{};
        DWORD tid{};
        UINT id{};
        bool Live() const noexcept {
            DWORD pid{};
            return hwnd && tid && GetWindowThreadProcessId(hwnd, &pid) == tid &&
                   pid == GetCurrentProcessId();
        }
        bool operator==(const Target&) const = default;
    };
    struct Request {
        Target owner{};
        HINSTANCE instance{};
        UINT resource{}, message{};
        wchar_t tip[128]{};
    };
    struct Receipt {
        Target owner{};
        AppBarExplorer shell{};
    };
    struct Mailbox {
        SRWLOCK lock = SRWLOCK_INIT;
        CONDITION_VARIABLE finished = CONDITION_VARIABLE_INIT;
        Request desired{};
        Receipt shown{};
        AppBarExplorer attempted{};
        ULONGLONG generation{};
        unsigned retries{};
        bool active{}, pending{}, stopping{};
    };
    struct Locked {
        SRWLOCK& lock;
        explicit Locked(Mailbox& b) noexcept : lock(b.lock) { AcquireSRWLockExclusive(&lock); }
        ~Locked() { ReleaseSRWLockExclusive(&lock); }
        Locked(const Locked&) = delete;
        Locked& operator=(const Locked&) = delete;
    };
    using State = std::shared_ptr<Mailbox>;
    State state_ = std::make_shared<Mailbox>();

    static bool Reconcile(Mailbox& b, ULONGLONG generation, const AppBarExplorer& shell,
                          const Request& request, Receipt& shown) noexcept {
        if (shown.owner.hwnd && (!shown.owner.Live() || (shell.hwnd && shell != shown.shell)))
            shown = {};
        if (!request.owner.hwnd && !shown.owner.hwnd) return true;
        const auto current = [&] {
            if (!shell.Ready()) return false;
            Locked guard(b);
            return generation == b.generation;
        };
        if (!current()) return false;
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        if (shown.owner.hwnd && shown.owner != request.owner) {
            data.hWnd = shown.owner.hwnd;
            data.uID = shown.owner.id;
            if (!shown.owner.Live() || !Shell_NotifyIconW(NIM_DELETE, &data)) return false;
            shown = {};
        }
        if (!request.owner.hwnd) return true;
        if (!current() || !request.owner.Live()) return false;

        data.hWnd = request.owner.hwnd;
        data.uID = request.owner.id;
        data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        data.uCallbackMessage = request.message;
        wcscpy_s(data.szTip, request.tip);
        const HICON icon = static_cast<HICON>(LoadImageW(
            request.instance, MAKEINTRESOURCEW(request.resource), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        data.hIcon = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
        bool accepted = false;
        if (data.hIcon && current() && request.owner.Live()) {
            if (shown.owner.hwnd) accepted = Shell_NotifyIconW(NIM_MODIFY, &data) != FALSE;
            if (!accepted && current() && request.owner.Live())
                accepted = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
        }
        // The shell copies the image. The shared fallback must not be destroyed.
        if (icon) DestroyIcon(icon);
        if (accepted) shown = {request.owner, shell};
        return accepted && shell.Ready() && request.owner.Live();
    }

    static void CALLBACK Worker(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
        std::unique_ptr<State> hold(static_cast<State*>(context));
        auto& b = **hold;
        CallbackMayRunLong(instance);
        for (;;) {
            Request request;
            Receipt shown;
            ULONGLONG generation;
            {
                Locked guard(b);
                generation = b.generation;
                request = b.desired;
                shown = b.shown;
            }
            const auto shell = AppBarExplorer::Current();
            const bool ok = Reconcile(b, generation, shell, request, shown);
            Locked guard(b);
            // Even a superseded ADD may have succeeded. Its receipt is needed
            // for cleanup before committing the newest request.
            b.shown = shown;
            b.attempted = shell;
            if (generation != b.generation) continue;
            b.active = false;
            b.pending = !ok;
            WakeAllConditionVariable(&b.finished);
            return;
        }
    }
    bool SubmitLocked() noexcept {
        auto& b = *state_;
        ++b.generation;
        b.pending = true;
        if (b.active) return true;
        auto* hold = new (std::nothrow) State(state_);
        if (!hold) return false;
        b.active = true;
        if (TrySubmitThreadpoolCallback(Worker, hold, nullptr)) return true;
        b.active = false;
        delete hold;
        return false;
    }

public:
    TrayNotification() = default;
    TrayNotification(const TrayNotification&) = delete;
    TrayNotification& operator=(const TrayNotification&) = delete;
    ~TrayNotification() { Shutdown(); }

    bool Show(HWND hwnd, UINT id, UINT message, HINSTANCE instance,
              UINT resource, const wchar_t* tip) noexcept {
        Request request{{hwnd, GetCurrentThreadId(), id}, instance, resource, message};
        if (!request.owner.Live() || !message || !tip) return false;
        wcsncpy_s(request.tip, tip, _TRUNCATE);
        auto& b = *state_;
        Locked guard(b);
        if (b.stopping) return false;
        b.desired = request;
        b.retries = 0;
        return SubmitLocked();
    }
    bool Hide() noexcept {
        auto& b = *state_;
        Locked guard(b);
        if (b.stopping || (!b.active && !b.shown.owner.hwnd && !b.desired.owner.hwnd)) return true;
        b.desired = {};
        b.retries = 0;
        return SubmitLocked();
    }
    void RetryUnavailable() noexcept {
        const auto shell = AppBarExplorer::Current();
        if (!shell.Ready()) return;
        auto& b = *state_;
        Locked guard(b);
        if (b.stopping || b.active) return;
        if (!b.pending && (!b.desired.owner.hwnd || b.shown.shell == shell)) return;
        if (shell != b.attempted) {
            b.retries = 0;
            b.attempted = shell;
        }
        if (b.retries >= 3) return;
        ++b.retries;
        SubmitLocked();
    }
    bool Idle() const noexcept {
        Locked guard(*state_);
        return !state_->active;
    }
    bool Shutdown() noexcept {
        auto& b = *state_;
        Locked guard(b);
        if (b.stopping) return !b.active && !b.shown.owner.hwnd;
        b.stopping = true;
        b.desired = {};
        if (!b.active && !b.shown.owner.hwnd) return true;
        if (!SubmitLocked()) return false;
        // Only terminal teardown waits, and never on the lifetime of Explorer.
        // A late worker owns its mailbox and cannot touch a destroyed Dock.
        const ULONGLONG start = GetTickCount64();
        while (b.active) {
            const auto elapsed = GetTickCount64() - start;
            if (elapsed >= 90) return false;
            if (!SleepConditionVariableSRW(&b.finished, &b.lock, 90 - static_cast<DWORD>(elapsed), 0))
                return false;
        }
        return !b.shown.owner.hwnd;
    }
};
