#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace dock_sync {

struct RecentSlotState {
    std::wstring key;
    bool hasVisibleWindow = false;
    bool aliveInBackgroundTray = false;
    bool suppressedByUser = false;
    uint64_t lastActiveTickMs = 0;
};

// 计算未固定（Recent）槽位在窗口关闭后的保留集合（返回应保留的索引集合，按原顺序）：
// 1) 仍有可见窗口的应用：必须保留；
// 2) 窗口已关闭但仍在后台系统托盘驻留的应用（如微信/QQ/网盘）：必须保留，点击可唤醒；
// 3) 窗口已关闭且彻底退出的应用：像 macOS 原生程序坞一样保留最近 maxClosedRetained 个（默认 3 个），
//    不因用户从 Dock 关闭应用而瞬间突兀消失；仅当用户主动隐藏/拖出移除（suppressedByUser）时才立即删除。
inline std::vector<bool> ComputeRecentRetentionMask(const std::vector<RecentSlotState>& slots,
                                                    size_t maxClosedRetained = 3) {
    std::vector<bool> keep(slots.size(), false);
    std::vector<size_t> closedCandidates;

    for (size_t i = 0; i < slots.size(); ++i) {
        const auto& s = slots[i];
        if (s.suppressedByUser) {
            keep[i] = false;
            continue;
        }
        if (s.hasVisibleWindow || s.aliveInBackgroundTray) {
            keep[i] = true;
        } else {
            closedCandidates.push_back(i);
        }
    }

    // 按最近活跃时间倒序保留最新的 maxClosedRetained 个已关闭近期应用
    std::stable_sort(closedCandidates.begin(), closedCandidates.end(), [&](size_t a, size_t b) {
        return slots[a].lastActiveTickMs > slots[b].lastActiveTickMs;
    });
    const size_t retainCount = std::min(closedCandidates.size(), maxClosedRetained);
    for (size_t k = 0; k < retainCount; ++k) {
        keep[closedCandidates[k]] = true;
    }
    return keep;
}

struct AppWindowCandidate {
    uintptr_t hwnd = 0;
    std::wstring title;
    std::wstring className;
    bool isMinimized = false;
    bool isForeground = false;
};

enum class AppClickAction { None, ActivateHwnd, MinimizeHwnd, WakeBackgroundTray };

struct AppClickDecision {
    AppClickAction action = AppClickAction::None;
    uintptr_t targetHwnd = 0;
};

inline bool IsWeChatMainWindowCandidate(const std::wstring& className, const std::wstring& title) {
    if (className == L"WeChatMainWndForPC" || className == L"mmui::MainWindow" ||
        className == L"TXGuiFoundation" || className == L"Chrome_WidgetWin_1") {
        if (className == L"WeChatMainWndForPC" || className == L"mmui::MainWindow") return true;
    }
    std::wstring clean = title;
    while (!clean.empty() && clean.front() == L' ') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == L' ') clean.pop_back();
    return clean == L"微信" || clean == L"WeChat" || clean == L"Weixin" || clean == L"微信测试版" ||
           clean == L"QQ" || clean == L"TIM" || clean.find(L"千牛") != std::wstring::npos;
}

// 微信/通用多窗口点击决策（纯函数，支持单元测试）：
// - 存在新消息提醒 (hadAttention) 时，优先精准唤醒发来新消息的窗口 (lastAttentionHwnd / lastAttentionSession)；
//   若未绑定具体子窗则优先激活主窗口（主窗口隐藏在托盘而仅有独立聊天窗打开时，通过托盘协议唤醒主窗口），
//   绝不无脑反复置顶 Z 序首位的独立聊天窗。
// - 无新消息提醒且多窗并存时，按 HWND 数值稳定序轮换，避免受 Z 序变动影响只在两窗间死循环。
inline AppClickDecision SelectAppClickDecision(const std::vector<AppWindowCandidate>& candidates,
                                               bool isWeChat, bool hadAttention,
                                               uintptr_t lastAttentionHwnd,
                                               const std::wstring& lastAttentionSession,
                                               uintptr_t foregroundHwnd, bool backgroundTrayAlive,
                                               bool allowSingleFgMinimize) {
    if (candidates.empty()) {
        return {backgroundTrayAlive ? AppClickAction::WakeBackgroundTray : AppClickAction::None, 0};
    }

    auto findIndexByHwnd = [&](uintptr_t h) -> int {
        if (h == 0) return -1;
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (candidates[i].hwnd == h) return static_cast<int>(i);
        }
        return -1;
    };

    int mainIdx = -1;
    if (isWeChat) {
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (IsWeChatMainWindowCandidate(candidates[i].className, candidates[i].title)) {
                mainIdx = static_cast<int>(i);
                break;
            }
        }
    }

    if (hadAttention) {
        if (const int attnIdx = findIndexByHwnd(lastAttentionHwnd); attnIdx >= 0) {
            return {AppClickAction::ActivateHwnd, candidates[attnIdx].hwnd};
        }
        if (!lastAttentionSession.empty()) {
            for (const auto& c : candidates) {
                if (!c.title.empty() && c.title.find(lastAttentionSession) != std::wstring::npos) {
                    return {AppClickAction::ActivateHwnd, c.hwnd};
                }
            }
        }
        if (isWeChat) {
            if (mainIdx >= 0) {
                return {AppClickAction::ActivateHwnd, candidates[mainIdx].hwnd};
            }
            if (backgroundTrayAlive) {
                return {AppClickAction::WakeBackgroundTray, 0};
            }
        }
        for (const auto& c : candidates) {
            if (!c.isMinimized) return {AppClickAction::ActivateHwnd, c.hwnd};
        }
        return {AppClickAction::ActivateHwnd, candidates[0].hwnd};
    }

    if (isWeChat && mainIdx < 0 && backgroundTrayAlive) {
        // 微信主窗口已被关闭到后台托盘，当前仅残存独立聊天窗口：点击 Dock 图标应唤醒主窗口！
        return {AppClickAction::WakeBackgroundTray, 0};
    }

    if (candidates.size() == 1) {
        const auto& only = candidates[0];
        const bool onlyIsFg =
            (foregroundHwnd != 0) ? (only.hwnd != 0 && only.hwnd == foregroundHwnd) : only.isForeground;
        if (allowSingleFgMinimize && only.hwnd != 0 && onlyIsFg && !only.isMinimized) {
            return {AppClickAction::MinimizeHwnd, only.hwnd};
        }
        return {AppClickAction::ActivateHwnd, only.hwnd};
    }

    // 多窗口决策：
    // - 若当前仅有 1 个未最小化的可见窗口且正处于前台，再次点击 Dock 图标应直接将该窗口最小化收起（绝不反把已最小化的另一窗口弹出来造成“无法收起”）；
    // - 若有 >= 2 个未最小化的可见窗口并存，则按稳定序在未最小化窗口间切换；当轮换至最后一个未最小化窗口后再次点击，或对主窗唯一型通讯软件点击时，平滑最小化当前前台窗口。
    std::vector<size_t> stableOrder(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i) stableOrder[i] = i;
    std::sort(stableOrder.begin(), stableOrder.end(), [&](size_t a, size_t b) {
        return candidates[a].hwnd < candidates[b].hwnd;
    });

    size_t unminimizedCount = 0;
    for (const auto& c : candidates) {
        if (!c.isMinimized) ++unminimizedCount;
    }

    int fgOrderPos = -1;
    for (size_t i = 0; i < stableOrder.size(); ++i) {
        const auto& c = candidates[stableOrder[i]];
        const bool isRealFg = (foregroundHwnd != 0) ? (c.hwnd == foregroundHwnd) : c.isForeground;
        if (isRealFg && !c.isMinimized) {
            fgOrderPos = static_cast<int>(i);
            break;
        }
    }
    if (fgOrderPos >= 0) {
        const auto& fgCand = candidates[stableOrder[static_cast<size_t>(fgOrderPos)]];
        if (allowSingleFgMinimize && (unminimizedCount <= 1 || isWeChat)) {
            return {AppClickAction::MinimizeHwnd, fgCand.hwnd};
        }
        // 在其他未最小化窗口中顺位切换
        for (size_t step = 1; step < stableOrder.size(); ++step) {
            const size_t nextIdx = stableOrder[(static_cast<size_t>(fgOrderPos) + step) % stableOrder.size()];
            if (!candidates[nextIdx].isMinimized) {
                return {AppClickAction::ActivateHwnd, candidates[nextIdx].hwnd};
            }
        }
        const size_t nextIdx = stableOrder[(static_cast<size_t>(fgOrderPos) + 1) % stableOrder.size()];
        return {AppClickAction::ActivateHwnd, candidates[nextIdx].hwnd};
    }

    if (isWeChat && mainIdx >= 0 && !candidates[mainIdx].isMinimized) {
        return {AppClickAction::ActivateHwnd, candidates[mainIdx].hwnd};
    }
    for (size_t idx : stableOrder) {
        if (!candidates[idx].isMinimized) {
            return {AppClickAction::ActivateHwnd, candidates[idx].hwnd};
        }
    }
    return {AppClickAction::ActivateHwnd, candidates[stableOrder[0]].hwnd};
}

struct MinimizedSlotDecision {
    bool createMinimizedTiles = false;
    bool suppressRecentDuplicate = false;
};

// 最小化窗口槽位去重策略（纯函数，单测防回归）：
// 1) 当开启「将窗口最小化到应用程序图标」(minimizeToAppIcon=true，默认开启)：
//    无论固定应用还是未固定运行应用，一律吸入程序坞中原应用图标，绝不在右侧生成第二个重复图标；
// 2) 当用户主动关闭 minimizeToAppIcon 希望使用右侧独立最小化卡片时：
//    - 严格遵守 showRunningUnpinned（关闭时不冒出未固定应用）；
//    - 若未固定应用的全部窗口均已最小化，则隐藏其重复的 Recent 槽位，仅保留右侧最小化卡片，杜绝左右双图标重复！
inline MinimizedSlotDecision DecideMinimizedSlotBehavior(bool stageManagerEnabled, bool showRunningUnpinned,
                                                         bool minimizeToAppIcon, bool isPinned,
                                                         bool hasNonMinimizedWindow,
                                                         bool hasMinimizedWindow) {
    MinimizedSlotDecision out{};
    if (stageManagerEnabled || !hasMinimizedWindow) return out;
    if (minimizeToAppIcon) return out;
    if (!isPinned && !showRunningUnpinned) return out;
    out.createMinimizedTiles = true;
    if (!isPinned && !hasNonMinimizedWindow) {
        out.suppressRecentDuplicate = true;
    }
    return out;
}

}  // namespace dock_sync
