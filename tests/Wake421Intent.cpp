#include "Wake421Host.h"
using namespace test421;
using Key = activation_policy::WindowKey;
using Click = activation_policy::Intent;
bool activate(Key key, const Click& click) {
#if WAKE421_ORIGINAL
    return Launcher::ActivateIfCurrent(key, click);
#else
    return Launcher::ActivateTrayIfCurrent(key, click);
#endif
}
bool closeSelected(Key key) {
#if WAKE421_ORIGINAL
    return Launcher::CloseWindowGracefully(reinterpret_cast<HWND>(key.hwnd));
#else
    return Launcher::CloseIfCurrent(key);
#endif
}
int main() {
    using Launcher::BeginIntent;
    using Launcher::CurrentWindowKey;
    run("visible",false,[]{
        auto c = BeginIntent();
        return activate(CurrentWindowKey(A),c) && win(A).focus == 1 && foreground == A && errors.empty();
    });
    run("pointer-motion",false,[]{
        auto c = BeginIntent(); ++inputTime;
        return activate(CurrentWindowKey(A),c) && win(A).focus == 1 && foreground == A && errors.empty();
    });
    run("empty-foreground",false,[]{
        foreground = nullptr;
        auto c = BeginIntent();
        return activate(CurrentWindowKey(A),c) && win(A).focus == 1 && foreground == A && errors.empty();
    });
    run("already-owned",false,[]{
        auto c = BeginIntent(); ++inputTime; foreground = A;
        return activate(CurrentWindowKey(A),c) && !win(A).focus && foreground == A && errors.empty();
    });
    run("visible-owned-dialog",false,[]{
        win(A).enabled = false; win(modal).visible = true;
        auto c = BeginIntent();
        return activate(CurrentWindowKey(A),c) && foreground == modal && win(modal).focus == 1 &&
               !win(A).focus && errors.empty();
    });
    run("restore",false,[]{
        win(A).iconic = true;
        auto c = BeginIntent();
        return activate(CurrentWindowKey(A),c) && win(A).restore == 1 && win(A).focus == 1 &&
               foreground == A && errors.empty();
    });
    run("restore-late-motion",false,[]{
        slowRestore = win(A).iconic = true;
        auto c = BeginIntent();
        if (!activate(CurrentWindowKey(A),c) || pending != 1) return false;
        ++inputTime; tick += 80; win(A).iconic = false;
        Launcher::PollActivationReceipt();
        Launcher::PollActivationReceipt(true);
        return foreground == A && win(A).restore == 1 && win(A).focus == 1 && errors.empty();
    });
    run("restore-late",false,[]{
        slowRestore = win(A).iconic = true;
        auto c = BeginIntent();
        if (!activate(CurrentWindowKey(A),c) || pending != 1) return false;
        tick += 80; win(A).iconic = false;
        Launcher::PollActivationReceipt();
        Launcher::PollActivationReceipt(true);
        return foreground == A && win(A).restore == 1 && win(A).focus == 1 && errors.empty();
    });
    run("known-close",false,[]{
        return closeSelected(CurrentWindowKey(A)) && win(A).close == 1 && !win(modal).close && errors.empty();
    });
    run("no-sysmenu-close",false,[]{
        win(A).style = 0;
        return closeSelected(CurrentWindowKey(A)) && win(A).close == 1 && !win(modal).close && errors.empty();
    });
    run("changed-intent",true,[]{
        auto c = BeginIntent(); BeginIntent();
        return !activate(CurrentWindowKey(A),c) && !win(A).focus && errors.empty();
    });
    run("foreground-switched",true,[]{
        auto c = BeginIntent(); ++inputTime; foreground = B;
        return !activate(CurrentWindowKey(A),c) && foreground == B && !win(A).focus && errors.empty();
    });
    run("failed-input-sample",true,[]{
        auto c = BeginIntent(); inputValid = false;
        return !activate(CurrentWindowKey(A),c) && !win(A).focus && errors.empty();
    });
    run("failed-input-origin",true,[]{
        inputValid = false; auto c = BeginIntent(); inputValid = true;
        return !activate(CurrentWindowKey(A),c) && !win(A).focus && errors.empty();
    });
    run("stale-epoch",true,[]{
        auto c = BeginIntent(); auto key = CurrentWindowKey(A); Launcher::InvalidateWindow(A);
        return !activate(key,c) && !win(A).focus && errors.empty();
    });
    run("late-restore-switched",true,[]{
        slowRestore = win(A).iconic = true; auto c = BeginIntent();
        if (!activate(CurrentWindowKey(A),c)) return false;
        ++inputTime; foreground = B; win(A).iconic = false;
        Launcher::PollActivationReceipt();
        return foreground == B && !win(A).focus && errors.empty();
    });
    run("denied-foreground",true,[]{
        acceptFocus = false; auto c = BeginIntent();
        if (!activate(CurrentWindowKey(A),c)) return false;
        Launcher::PollActivationReceipt(true); Launcher::PollActivationReceipt(true);
        return foreground == initial && win(A).focus == 1 &&
               errors == std::vector<DWORD>{Launcher::kActivationDenied};
    });
    run("hidden-target",true,[]{
        win(A).visible = false; auto c = BeginIntent();
        return !activate(CurrentWindowKey(A),c) && !win(A).focus && !win(A).restore;
    });
    run("refused-close",true,[]{
        acceptClose = false;
        return !closeSelected(CurrentWindowKey(A)) && win(A).denied == 1 && !win(A).close;
    });
    run("stale-close",true,[]{
        auto key = CurrentWindowKey(A); ++win(A).tid;
        return !closeSelected(key) && !win(A).close;
    });
    run("swap-class-lookup-close",true,[]{
        swapWhileLookingUp = true;
        return !closeSelected(CurrentWindowKey(A)) && !win(A).close;
    });
    run("save-prompt",true,[]{
        win(A).enabled = false; win(modal).visible = true;
        return !closeSelected(CurrentWindowKey(A)) && !win(A).close && !win(modal).close &&
               !win(modal).focus && errors.empty();
    });
    run("deferred-still-strict",true,[]{
        auto c = BeginIntent(); ++inputTime;
        return !Launcher::ActivateIfCurrent(CurrentWindowKey(A),c) && !win(A).focus;
    });
    return finish();
}
