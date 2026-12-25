#pragma once
#include <utility>
#include "shell/NotificationFeed.h"

namespace notification_click {
enum class Part {
    None, Banner, BannerClose, BannerMenu, Card, CardClose, CardMute, CardMenu,
    DetailBack, DetailOpen, DetailClear, DetailMute, ClearAll, Refresh, ToggleDnd,
    NotificationsTab, WidgetsTab, PreviousMonth, NextMonth, Widget
};

// A pointer press is about the item the user saw, not the slot under the
// cursor at some later time. Do not pin a decoded image or store this on disk.
struct Press {
    Part part = Part::None;
    SystemNotificationItem item;
    void Cancel() { *this = {}; }
};

class PointerEvent {
public:
    // Consume the old press before any action (including a blank hit) so
    // reentrant messages or duplicate releases cannot repeat the operation.
    PointerEvent(Press& held, bool down)
        : held_(held), previous_(std::exchange(held, Press{})), down_(down) {}

    bool Click(Part part, const SystemNotificationItem& item = {}) const {
        if (part == Part::None) return false;
        if (down_) {
            held_ = {part, item};
            held_.item.preloadedIcon.reset();
            return false;
        }
        const auto& old = previous_.item;
        return part == previous_.part && old.id == item.id && old.winrtId == item.winrtId &&
               old.targetHwnd == item.targetHwnd && old.appId == item.appId && old.appName == item.appName &&
               ((!old.targetProof && !item.targetProof) || activation_policy::Same(old.targetProof, item.targetProof)) &&
               old.exePath == item.exePath && old.declaredLaunch == item.declaredLaunch &&
               old.launchUri == item.launchUri && old.arrivalFileTime == item.arrivalFileTime &&
               old.title == item.title && old.body == item.body;
    }
private:
    Press& held_;
    const Press previous_;
    const bool down_;
};
}  // namespace notification_click
