#include "pch.h"

#include "app/Config.h"
#include "shell/HotkeyManager.h"
#include <system_error>

HotkeyManager* HotkeyManager::s_instance = nullptr;

namespace {

// 鼠标侧键使用独立消息 id，不占用键盘注册编号。
constexpr int kIdSnapLeft = 9110;
constexpr int kIdSnapRight = 9111;
struct ClassicBinding {
    HotkeyAction action;
    std::wstring DockConfig::*key;
    const wchar_t* name;
};
constexpr std::array<ClassicBinding, 7> kClassic{{
    {HotkeyAction::Launchpad, &DockConfig::launchpadHotkey, L"启动台"},
    {HotkeyAction::Spotlight, &DockConfig::spotlightHotkey, L"聚焦搜索"},
    {HotkeyAction::MissionControl, &DockConfig::missionControlHotkey, L"调度中心"},
    {HotkeyAction::ToggleStageManager, &DockConfig::stageManagerHotkey, L"开关台前调度"},
    {HotkeyAction::ControlCenter, &DockConfig::controlCenterHotkey, L"控制中心"},
    {HotkeyAction::NotificationCenter, &DockConfig::notificationCenterHotkey, L"通知中心"},
    {HotkeyAction::ToggleTaskbar, &DockConfig::toggleTaskbarHotkey, L"任务栏"},
}};

const wchar_t* ActionName(HotkeyAction action) {
    for (const auto& slot : kClassic) if (slot.action == action) return slot.name;
    if (action == HotkeyAction::QuickSearch) return L"全局索引";
    if (action == HotkeyAction::StageSwitchNext) return L"台前任务切换";
    return L"快捷分屏";
}

std::wstring Describe(HotkeyAction action, UINT mods, UINT vk) {
    return std::wstring(ActionName(action)) + L" " +
           hotkey_logic::FormatShortcutDisplay(hotkey_logic::FormatShortcutCanonical(mods, vk));
}

void SendHarmlessMaskKey() {
    // BUG-2 铁律：严禁在物理 Win 键按下期间注入 VK_F24（0x87）！
    // Windows 10/11 explorer.exe 将 Win+F24 硬编码为系统全屏截图热键（等同 Win+PrtScn），会把全屏位图写入系统剪贴板覆盖用户复制内容！
    // 改用 Microsoft 官方保留的未分配虚拟键码 0xE8：同样阻断孤立 Win/Alt 弹出开始菜单或窗口菜单栏，且 100% 零系统热键副作用、零剪贴板读写！
    constexpr WORD kHarmlessUnassignedVk = 0xE8;
    INPUT inp[2]{};
    inp[0].type = INPUT_KEYBOARD;
    inp[0].ki.wVk = kHarmlessUnassignedVk;
    inp[1].type = INPUT_KEYBOARD;
    inp[1].ki.wVk = kHarmlessUnassignedVk;
    inp[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inp, sizeof(INPUT));
}

}  // namespace

HotkeyManager::~HotkeyManager() {
    UninstallAllHooks();
    UnregisterAll();
    if (s_instance == this) s_instance = nullptr;
}

void HotkeyManager::Initialize(HWND targetHwnd, ActionCallback onAction) {
    CancelQueuedWinDigitRequests();
    m_hwnd = targetHwnd;
    m_onAction = std::move(onAction);
    s_instance = this;
    UpdateLowLevelHooks();
}

HotkeyManager::Bindings HotkeyManager::Bindings::Read(const DockConfig& config) {
    Bindings out;
    for (size_t i = 0; i < kClassic.size(); ++i)
        out.classic[i] = hotkey_logic::NormalizeShortcutString(config.*kClassic[i].key);
    out.quick = config.quickSearchHotkey;
    out.stage = hotkey_logic::NormalizeShortcutString(config.stageSwitcherHotkey, L"alt+tab");
    out.global = config.enableGlobalHotkeys;
    out.snap = config.enableSnapHotkeys;
    out.search = config.enableDoubleCtrlSearch;
    out.switcher = config.replaceAltTabWithStage && out.stage != L"off";
    return out;
}

std::vector<HotkeyManager::Registration> HotkeyManager::Requested(const Bindings& keys) {
    std::vector<Registration> wanted;
    auto add = [&](HotkeyAction action, const std::wstring& shortcut) {
        Registration reg{action};
        if (hotkey_logic::ParseShortcutString(shortcut, reg.mods, reg.vk)) wanted.push_back(reg);
    };
    // 快搜、任务切换均独立于经典热键总开关。双 Ctrl 用 Raw Input，Alt+Tab 仍由原切换器处理。
    if (keys.search) add(HotkeyAction::QuickSearch, keys.quick);
    if (keys.switcher && keys.stage != L"alt+tab") add(HotkeyAction::StageSwitchNext, keys.stage);
    if (keys.global) {
        for (size_t i = 0; i < kClassic.size(); ++i) add(kClassic[i].action, keys.classic[i]);
        if (keys.snap) {
            add(HotkeyAction::SnapLeft, L"ctrl+alt+left");
            add(HotkeyAction::SnapRight, L"ctrl+alt+right");
            add(HotkeyAction::SnapCenter, L"ctrl+alt+down");
            add(HotkeyAction::SnapMaximize, L"ctrl+alt+enter");
        }
    }
    return wanted;
}

int HotkeyManager::NextRegistrationId(const std::vector<int>& staged) {
    // Never reuse an ID which is still owned, including a provisional registration or failed release.
    constexpr int first = 9200, end = 0x8000;
    for (int remaining = end - first; remaining > 0; --remaining) {
        if (m_nextRegistrationId >= end) m_nextRegistrationId = first;
        const int id = m_nextRegistrationId++;
        if (!m_pendingRelease.contains(id) &&
            std::none_of(m_registered.begin(), m_registered.end(), [id](auto& r) { return r.id == id; }) &&
            std::find(staged.begin(), staged.end(), id) == staged.end()) return id;
    }
    return 0;
}

void HotkeyManager::Release(int id) {
    if (!m_hwnd || UnregisterHotKey(m_hwnd, id)) return;
    const DWORD error = GetLastError();
    if (error != ERROR_HOTKEY_NOT_REGISTERED && error != ERROR_INVALID_WINDOW_HANDLE)
        m_pendingRelease.insert(id); // 已不再分发；下次重绑与退出时重试。
}

void HotkeyManager::RetryReleases() {
    auto pending = std::move(m_pendingRelease);
    m_pendingRelease.clear();
    for (int id : pending) Release(id);
}

std::wstring HotkeyManager::ApplyBindings(Bindings next, bool checked, const std::function<bool()>& persist,
                                         bool retryUnavailable) {
    const bool suspended = m_gameModeSuspended.load(std::memory_order_acquire);
    const auto requested = Requested(next);
    const auto previous = Requested(m_bindings);
    auto contains = [](const auto& list, const Registration& key) {
        return std::any_of(list.begin(), list.end(), [&](const auto& r) { return r.Matches(key); });
    };
    RetryReleases();
    std::vector<Registration> active;
    active.reserve(requested.size());
    std::vector<int> staged;
    staged.reserve(requested.size());
    auto reject = [&](std::wstring reason) {
        for (int id : staged) Release(id);
        reason += L"，已保留原设置";
        if (!m_pendingRelease.empty()) reason += L"；部分键仍被占用，请重试。";
        return reason;
    };
    std::wstring warning;
    for (const auto& key : requested) {
        const bool changed = retryUnavailable || !contains(previous, key);
        if (suspended || !m_hwnd) {
            if (checked && changed) return reject(suspended ? L"游戏模式中无法验证新快捷键" : L"快捷键服务尚未就绪");
            continue;
        }
        auto collision = std::find_if(active.begin(), active.end(), [&](const auto& other) {
            return key.mods == other.mods && key.vk == other.vk;
        });
        if (collision != active.end()) {
            const auto reason = Describe(key.action, key.mods, key.vk) + L" 与" + ActionName(collision->action) + L"冲突";
            if (checked && (changed || !contains(previous, *collision))) return reject(reason);
            if (warning.empty()) warning = reason;
            continue;
        }
        const auto retained = std::find_if(m_registered.begin(), m_registered.end(),
            [&](const auto& old) { return old.Matches(key); });
        if (retained != m_registered.end()) {
            active.push_back(*retained);
            continue;
        }

        // 预设导入可能在一次刷新中交换两个操作；保留旧消息对应关系，换用新 id。
        if (!checked) {
            auto moved = std::find_if(m_registered.begin(), m_registered.end(), [&](const auto& other) {
                return other.mods == key.mods && other.vk == key.vk && other.action != key.action;
            });
            if (moved != m_registered.end()) {
                Release(moved->id);
                m_registered.erase(moved);
            }
        }
        auto reg = key;
        reg.id = NextRegistrationId(staged);
        if (!reg.id) {
            if (checked) return reject(L"系统快捷键注册编号不足");
            warning = L"系统快捷键注册编号不足，请重启 MacDock";
            continue;
        }
        const UINT flags = key.action == HotkeyAction::StageSwitchNext ? 0u : MOD_NOREPEAT;
        if (!RegisterHotKey(m_hwnd, reg.id, reg.mods | flags, reg.vk)) {
            const auto error = GetLastError();
            const auto reason = Describe(key.action, key.mods, key.vk) +
                (error == ERROR_HOTKEY_ALREADY_REGISTERED ? L" 已被占用" : L" 注册失败，系统代码 " + std::to_wstring(error));
            // 启动时某个已保存的组合键被占用，不应阻挡其余快捷键或无关设置的变更。
            if (checked && changed) return reject(reason);
            if (warning.empty()) warning = reason;
            continue;
        }
        staged.push_back(reg.id);
        active.push_back(reg);
    }
    // 旧键在新键注册与写盘均成功前始终可用。保存失败仅回收本次新增项。
    if (persist) {
        bool saved = false;
        try {
            saved = persist();
        } catch (...) {
            return reject(L"保存快捷键配置时发生异常");
        }
        if (!saved) return reject(L"快捷键配置未能保存");
    }
    for (const auto& old : m_registered) if (!contains(active, old)) Release(old.id);
    m_registered = std::move(active);
    m_registrationWarning = std::move(warning);
    const bool stageChanged = next.switcher != m_bindings.switcher || next.stage != m_bindings.stage;
    m_bindings = std::move(next);
    if (stageChanged) {
        m_stageUseAltTab.store(m_bindings.switcher && m_bindings.stage == L"alt+tab", std::memory_order_release);
        m_stageSwitchEnabled.store(m_bindings.switcher, std::memory_order_release);
        m_altTabSessionActive.store(false);
        UpdateLowLevelHooks();
    }
    return {};
}

void HotkeyManager::ConfigureBindings(const DockConfig& config) {
    ApplyBindings(Bindings::Read(config), false);
}

std::wstring HotkeyManager::CommitSettings(DockConfig& live, const DockConfig& proposed,
                                          const std::function<bool(const DockConfig&)>& persist) {
    if (!persist) return L"快捷键配置未能保存，已保留原设置";
    // 设置页快照可能已经过时，不能覆盖其他模块刚保存的数据。
    DockConfig updated = live;
    for (const auto& slot : kClassic) updated.*slot.key = proposed.*slot.key;
    updated.enableGlobalHotkeys = proposed.enableGlobalHotkeys;
    updated.enableSnapHotkeys = proposed.enableSnapHotkeys;
    updated.enableWinDigitHotkeys = proposed.enableWinDigitHotkeys;
    updated.enableMouseSideSnap = proposed.enableMouseSideSnap;
    updated.enableDoubleCtrlSearch = proposed.enableDoubleCtrlSearch;
    updated.quickSearchHotkey = proposed.quickSearchHotkey;
    updated.replaceAltTabWithStage = proposed.replaceAltTabWithStage;
    updated.stageSwitcherHotkey = proposed.stageSwitcherHotkey;
    auto bindings = Bindings::Read(updated);
    const bool retry = bindings == Bindings::Read(live) &&
                       updated.enableWinDigitHotkeys == live.enableWinDigitHotkeys &&
                       updated.enableMouseSideSnap == live.enableMouseSideSnap;
    const auto result = ApplyBindings(std::move(bindings), true, [&] { return persist(updated); }, retry);
    if (result.empty()) live = std::move(updated);
    return result;
}

void HotkeyManager::SetHotkeysEnabled(bool enabled) {
    auto next = m_bindings;
    next.global = enabled;
    ApplyBindings(std::move(next), false);
}

void HotkeyManager::SetSnapHotkeysEnabled(bool enabled) {
    auto next = m_bindings;
    next.snap = enabled;
    ApplyBindings(std::move(next), false);
}

bool HotkeyManager::DecodeWinDigitRequest(WPARAM generation, LPARAM payload, int& ordinal, bool& shift) const {
    if (!m_hwnd || !m_winDigitSwitchEnabled.load(std::memory_order_acquire) ||
        m_gameModeSuspended.load(std::memory_order_acquire) ||
        generation != m_winDigitGeneration.load(std::memory_order_acquire) ||
        (payload & kWinDigitTagged) == 0 || (payload & ~static_cast<LPARAM>(0x3f)) != 0) return false;
    const int digit = static_cast<int>(payload & 0x0f);
    if (digit < 1 || digit > 9) return false;
    ordinal = digit;
    shift = (payload & kWinDigitShift) != 0;
    return true;
}

void HotkeyManager::SetWinDigitSwitchEnabled(bool enabled) {
    if (m_winDigitSwitchEnabled.exchange(enabled, std::memory_order_acq_rel) == enabled) return;
    CancelQueuedWinDigitRequests();
    UpdateLowLevelHooks();
}

void HotkeyManager::SetMouseSideButtonSnapEnabled(bool enabled) {
    if (m_mouseSideSnapEnabled.exchange(enabled, std::memory_order_acq_rel) == enabled) return;
    UpdateLowLevelHooks();
}

void HotkeyManager::SetGameModeSuspended(bool suspended) {
    if (m_gameModeSuspended.exchange(suspended, std::memory_order_acq_rel) == suspended) return;
    ResetModifierStates();
    ApplyBindings(m_bindings, false);
    UpdateLowLevelHooks();
}

void HotkeyManager::ResetModifierStates() {
    CancelQueuedWinDigitRequests();
    m_altTabSessionActive.store(false, std::memory_order_release);
    m_lwinDown.store(false, std::memory_order_release);
    m_rwinDown.store(false, std::memory_order_release);
    m_consumedWinDigitMask.store(0, std::memory_order_release);
    m_winMaskSentForChord.store(false, std::memory_order_release);
    m_requireFreshWinDown.store(true, std::memory_order_release);
    m_consumedXBtn1.store(false, std::memory_order_release);
    m_consumedXBtn2.store(false, std::memory_order_release);
    m_cornerCandidate = 0;
    m_cornerEnterMs = 0;
    m_cornerLatched = false;
    m_seenOutsideCorner = false;
}

void HotkeyManager::DisableAll() {
    m_bindings.global = m_bindings.snap = m_bindings.search = m_bindings.switcher = false;
    m_hotCornersEnabled = false;
    m_winDigitSwitchEnabled.store(false, std::memory_order_release);
    m_mouseSideSnapEnabled.store(false, std::memory_order_release);
    m_stageSwitchEnabled.store(false, std::memory_order_release);
    m_altTabSessionActive.store(false, std::memory_order_release);
    UninstallAllHooks();
    UnregisterAll();
}

void HotkeyManager::ConfigureActionHotkey(HotkeyAction action, const std::wstring& shortcut) {
    for (size_t i = 0; i < kClassic.size(); ++i) {
        if (kClassic[i].action != action) continue;
        auto next = m_bindings;
        next.classic[i] = hotkey_logic::NormalizeShortcutString(shortcut);
        ApplyBindings(std::move(next), true);
        return;
    }
}

void HotkeyManager::ConfigureLaunchpadHotkey(const std::wstring& shortcut) {
    ConfigureActionHotkey(HotkeyAction::Launchpad, shortcut);
}

void HotkeyManager::ConfigureSpotlightHotkey(const std::wstring& shortcut) {
    ConfigureActionHotkey(HotkeyAction::Spotlight, shortcut);
}

void HotkeyManager::SetHotCornersEnabled(bool enabled) {
    m_hotCornersEnabled = enabled;
    m_cornerCandidate = 0;
    m_cornerEnterMs = 0;
    m_cornerLatched = false;
    m_seenOutsideCorner = false;
}

void HotkeyManager::ConfigureStageSwitcher(bool enabled, const std::wstring& shortcut) {
    auto next = m_bindings;
    next.stage = hotkey_logic::NormalizeShortcutString(shortcut, L"alt+tab");
    next.switcher = enabled && next.stage != L"off";
    ApplyBindings(std::move(next), true);
}

void HotkeyManager::UpdateLowLevelHooks() {
    const bool active = (m_hwnd != nullptr) && !m_gameModeSuspended.load(std::memory_order_acquire);
    const bool needKbHook =
        active && ((m_stageSwitchEnabled.load(std::memory_order_acquire) &&
                    m_stageUseAltTab.load(std::memory_order_acquire)) ||
                   m_winDigitSwitchEnabled.load(std::memory_order_acquire));
    const bool needMouseHook = active && m_mouseSideSnapEnabled.load(std::memory_order_acquire);

    if (!needKbHook && !needMouseHook) {
        UninstallAllHooks();
        return;
    }

    // Queue initialization can block, and an overloaded message queue can reject
    // a stop message. Use one private event per worker for state changes and stop.
    if (m_hookThread.joinable() && (m_hookThreadExited.load(std::memory_order_acquire) ||
                                    m_hookThreadStop.load(std::memory_order_acquire))) {
        UninstallAllHooks();
    }
    m_wantKbHook.store(needKbHook);
    m_wantMouseHook.store(needMouseHook);
    if (m_hookThread.joinable()) {
        if (!SetEvent(m_hookWake) && m_registrationWarning.empty())
            m_registrationWarning = L"快捷键工作线程无法收到设置变更，请重试。";
        return;
    }

    m_hookWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_hookWake) {
        m_hookThreadStop.store(false, std::memory_order_release);
        m_hookThreadExited.store(false, std::memory_order_release);
        try {
            m_hookThread = std::thread([this]() { HookThreadMain(); });
            return;
        } catch (const std::system_error&) {
            // No thread was launched. Drop the event and report the failed start.
            m_hookThreadExited.store(true, std::memory_order_release);
            CloseHandle(m_hookWake);
            m_hookWake = nullptr;
        }
    }
    m_wantKbHook.store(false);
    m_wantMouseHook.store(false);
    if (m_registrationWarning.empty())
        m_registrationWarning = L"快捷键工作线程启动失败，请稍后重试。";
}

void HotkeyManager::HookThreadMain() {
    m_hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    MSG msg{};
    if (!m_hookThreadStop.load(std::memory_order_acquire))
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    auto syncHooks = [this]() {
        const bool wantKb = !m_hookThreadStop.load(std::memory_order_acquire) && m_wantKbHook.load();
        const bool wantMouse = !m_hookThreadStop.load(std::memory_order_acquire) && m_wantMouseHook.load();
        if (wantKb && !m_kbHook) {
            m_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &HotkeyManager::LowLevelKeyboardProc,
                                         GetModuleHandleW(nullptr), 0);
        } else if (!wantKb && m_kbHook) {
            UnhookWindowsHookEx(m_kbHook);
            m_kbHook = nullptr;
            m_altTabSessionActive.store(false);
        }
        if (wantMouse && !m_mouseHook) {
            m_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &HotkeyManager::LowLevelMouseProc,
                                            GetModuleHandleW(nullptr), 0);
        } else if (!wantMouse && m_mouseHook) {
            UnhookWindowsHookEx(m_mouseHook);
            m_mouseHook = nullptr;
        }
    };

    if (!m_hookThreadStop.load(std::memory_order_acquire)) syncHooks();
    while (!m_hookThreadStop.load(std::memory_order_acquire)) {
        const DWORD wake = MsgWaitForMultipleObjectsEx(1, &m_hookWake, INFINITE, QS_ALLINPUT,
                                                        MWMO_INPUTAVAILABLE);
        if (m_hookThreadStop.load(std::memory_order_acquire)) break;
        if (wake == WAIT_OBJECT_0) {
            syncHooks();
        } else if (wake == WAIT_OBJECT_0 + 1) {
            // Peek also services sent messages. Return to the event wait after
            // each queued message so pending teardown is not starved.
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) && msg.message == WM_QUIT) break;
        } else {
            break;  // wait failed; clean up and let the next explicit update restart
        }
    }

    if (m_kbHook) {
        UnhookWindowsHookEx(m_kbHook);
        m_kbHook = nullptr;
    }
    if (m_mouseHook) {
        UnhookWindowsHookEx(m_mouseHook);
        m_mouseHook = nullptr;
    }
    m_hookThreadId.store(0, std::memory_order_release);
    m_hookThreadExited.store(true, std::memory_order_release);
}

void HotkeyManager::UninstallAllHooks() {
    CancelQueuedWinDigitRequests();
    m_wantKbHook.store(false);
    m_wantMouseHook.store(false);
    m_hookThreadStop.store(true, std::memory_order_release);
    if (m_hookWake) SetEvent(m_hookWake);
    // A worker request only signals cancellation. The UI owner retains the
    // thread and event and joins before destroying or reusing this object.
    if (GetCurrentThreadId() == m_hookThreadId.load(std::memory_order_acquire)) return;
    if (m_hookThread.joinable()) m_hookThread.join();
    if (m_hookWake) {
        CloseHandle(m_hookWake);
        m_hookWake = nullptr;
    }
    m_altTabSessionActive.store(false);
    m_lwinDown.store(false);
    m_rwinDown.store(false);
    m_consumedWinDigitMask.store(0);
    m_winMaskSentForChord.store(false);
    m_consumedXBtn1.store(false);
    m_consumedXBtn2.store(false);
}

LRESULT CALLBACK HotkeyManager::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && s_instance && !s_instance->m_gameModeSuspended.load(std::memory_order_acquire)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if ((kb->flags & LLKHF_INJECTED) != 0) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }

        const bool keyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool keyUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (kb->vkCode == VK_PROCESSKEY) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        const bool winDigitKey = kb->vkCode >= '1' && kb->vkCode <= '9';
        // Snapshot the generation before reading the modifiers, not just before posting.
        // A UI transition while the chord is being interpreted must cancel this request.
        const WPARAM winDigitGeneration = keyDown && winDigitKey
            ? s_instance->m_winDigitGeneration.load(std::memory_order_acquire) : 0;
        const bool altDown = (kb->flags & LLKHF_ALTDOWN) != 0;
        const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool asyncLWin = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0;
        const bool asyncRWin = (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;

        bool cachedL = s_instance->m_lwinDown.load(std::memory_order_acquire);
        bool cachedR = s_instance->m_rwinDown.load(std::memory_order_acquire);
        bool maskSent = s_instance->m_winMaskSentForChord.load(std::memory_order_acquire);
        bool reqFreshWin = s_instance->m_requireFreshWinDown.load(std::memory_order_acquire);
        const bool winDown = hotkey_logic::ReconcileWinKeyState(
            cachedL, cachedR, asyncLWin, asyncRWin, kb->vkCode, keyDown, keyUp, maskSent, reqFreshWin);
        s_instance->m_lwinDown.store(cachedL, std::memory_order_release);
        s_instance->m_rwinDown.store(cachedR, std::memory_order_release);
        s_instance->m_winMaskSentForChord.store(maskSent, std::memory_order_release);
        s_instance->m_requireFreshWinDown.store(reqFreshWin, std::memory_order_release);

        // 1. Item 9：适配 Win+1..9 快捷切换 Dock 应用槽位（发无害未分配 0xE8 掩码防弹开始菜单、绝不卡 Win 键且零剪贴板污染）
        if (winDigitKey && s_instance->m_winDigitSwitchEnabled.load(std::memory_order_acquire)) {
            const uint32_t digit = kb->vkCode - '0';
            const uint32_t bit = 1u << digit;
            if (keyDown && winDown && !altDown && !ctrlDown) {
                if (!s_instance->m_winMaskSentForChord.exchange(true)) {
                    SendHarmlessMaskKey();
                }
                s_instance->m_consumedWinDigitMask.fetch_or(bit);
                const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                const LPARAM payload = kWinDigitTagged | static_cast<LPARAM>(digit) |
                                       (shiftDown ? kWinDigitShift : 0);
                PostMessageW(s_instance->m_hwnd, WinDigitSwitchMessage(), winDigitGeneration, payload);
                return 1;
            }
            if (keyUp && (s_instance->m_consumedWinDigitMask.fetch_and(~bit) & bit) != 0) {
                return 1;
            }
        }

        // 2. Item 6：台前调度 Alt+Tab 切换器（同步吞掉 Tab keyUp + 支持 Esc 取消 + 抑制孤立 Alt 触发微信菜单抢焦点）
        if (s_instance->m_stageSwitchEnabled.load(std::memory_order_acquire) &&
            s_instance->m_stageUseAltTab.load(std::memory_order_acquire)) {
            if (kb->vkCode == VK_TAB) {
                if (keyDown && altDown && !ctrlDown && !winDown) {
                    const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    s_instance->m_altTabSessionActive.store(true);
                    PostMessageW(s_instance->m_hwnd, StageSwitchMessage(), shiftDown ? 1u : 0u, 0);
                    return 1;
                }
                if (keyUp && s_instance->m_altTabSessionActive.load()) {
                    return 1;
                }
            }
            if (keyDown && kb->vkCode == VK_ESCAPE && s_instance->m_altTabSessionActive.exchange(false)) {
                SendHarmlessMaskKey();
                PostMessageW(s_instance->m_hwnd, StageSwitchMessage(), 3u, 0);
                return 1;
            }
            if (keyUp && (kb->vkCode == VK_LMENU || kb->vkCode == VK_RMENU || kb->vkCode == VK_MENU)) {
                if (s_instance->m_altTabSessionActive.exchange(false)) {
                    SendHarmlessMaskKey();
                    PostMessageW(s_instance->m_hwnd, StageSwitchMessage(), 2u, 0);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK HotkeyManager::LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    // 极速短路：所有 WM_MOUSEMOVE / 普通左右键 0 开销瞬间透传（< 1 微秒）
    if (nCode != HC_ACTION || (wParam != WM_XBUTTONDOWN && wParam != WM_XBUTTONUP)) {
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }
    if (s_instance && !s_instance->m_gameModeSuspended.load(std::memory_order_acquire) &&
        s_instance->m_mouseSideSnapEnabled.load(std::memory_order_acquire)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        if ((ms->flags & LLMHF_INJECTED) != 0) {
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        }
        if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP) {
            const WORD xBtn = HIWORD(ms->mouseData);
            const bool isBtn1 = (xBtn == XBUTTON1);
            const bool isBtn2 = (xBtn == XBUTTON2);
            if (!isBtn1 && !isBtn2) {
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }
            if (wParam == WM_XBUTTONUP) {
                if (isBtn1 && s_instance->m_consumedXBtn1.exchange(false)) return 1;
                if (isBtn2 && s_instance->m_consumedXBtn2.exchange(false)) return 1;
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            // Item 1 零冲突鼠标侧键分屏触发条件：
            // 1) 按住 Alt + 鼠标侧键（任意位置：后退侧键左半屏 / 前进侧键右半屏）；
            // 2) 或光标停在普通应用窗口顶部标题栏带（顶部 42px 内），直接按侧键左/右分屏，普通内容区 100% 透传浏览器前进后退！
            const bool altHeld = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            bool onWindowTitleBand = false;
            if (!altHeld) {
                if (HWND under = WindowFromPoint(ms->pt)) {
                    HWND top = GetAncestor(under, GA_ROOT);
                    if (top && IsWindowVisible(top) && !IsIconic(top)) {
                        wchar_t cls[64]{};
                        GetClassNameW(top, cls, ARRAYSIZE(cls));
                        if (wcscmp(cls, L"Progman") != 0 && wcscmp(cls, L"WorkerW") != 0 &&
                            wcscmp(cls, L"Shell_TrayWnd") != 0 && wcsncmp(cls, L"MacDock", 7) != 0) {
                            RECT wr{};
                            UINT winDpi = 96;
                            if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
                                using PFN_GetDpiForWindow = UINT(WINAPI*)(HWND);
                                if (auto fn = reinterpret_cast<PFN_GetDpiForWindow>(
                                        GetProcAddress(u32, "GetDpiForWindow"))) {
                                    const UINT d = fn(top);
                                    if (d > 0) winDpi = d;
                                }
                            }
                            const int titleBandPx = MulDiv(42, static_cast<int>(winDpi), 96);
                            if (GetWindowRect(top, &wr) && ms->pt.y >= wr.top && ms->pt.y <= wr.top + titleBandPx) {
                                onWindowTitleBand = true;
                            }
                        }
                    }
                }
            }
            if (altHeld || onWindowTitleBand) {
                if (isBtn1) s_instance->m_consumedXBtn1.store(true);
                else s_instance->m_consumedXBtn2.store(true);
                PostMessageW(s_instance->m_hwnd, WM_HOTKEY, isBtn1 ? kIdSnapLeft : kIdSnapRight, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void HotkeyManager::UnregisterAll() {
    RetryReleases();
    for (const auto& reg : m_registered) Release(reg.id);
    m_registered.clear();
    m_registrationWarning.clear();
}

void HotkeyManager::ConfigureQuickSearchHotkey(bool enabled, const std::wstring& shortcut) {
    std::wstring low;
    for (wchar_t ch : shortcut) {
        if (!iswspace(ch)) low.push_back(static_cast<wchar_t>(towlower(ch)));
    }
    const std::wstring norm =
        (low.empty() || low == L"double_ctrl")
            ? L"double_ctrl"
            : (hotkey_logic::IsShortcutDisabled(low) ? L"off"
                                                     : hotkey_logic::NormalizeShortcutString(shortcut, L"double_ctrl"));
    auto next = m_bindings;
    next.search = enabled;
    next.quick = norm;
    ApplyBindings(std::move(next), true);
}

bool HotkeyManager::IsCurrentRegistration(WPARAM wParam, LPARAM lParam) const {
    if (m_gameModeSuspended.load(std::memory_order_acquire)) return false;
    return std::any_of(m_registered.begin(), m_registered.end(), [&](const auto& key) {
        return static_cast<WPARAM>(key.id) == wParam && key.vk == HIWORD(lParam) &&
               key.mods == (static_cast<UINT>(LOWORD(lParam)) & ~static_cast<UINT>(MOD_NOREPEAT));
    });
}

bool HotkeyManager::HandleHotkeyMessage(WPARAM wParam, LPARAM lParam) {
    if (!m_onAction || m_gameModeSuspended.load(std::memory_order_acquire)) return false;
    if (!lParam && (wParam == kIdSnapLeft || wParam == kIdSnapRight) &&
        m_mouseSideSnapEnabled.load(std::memory_order_acquire)) {
        m_onAction(wParam == kIdSnapLeft ? HotkeyAction::SnapLeft : HotkeyAction::SnapRight);
        return true;
    }
    if (!IsCurrentRegistration(wParam, lParam)) return false;
    for (const auto& key : m_registered) {
        if (static_cast<WPARAM>(key.id) != wParam) continue;
        m_onAction(key.action);
        return true;
    }
    return false;
}

bool HotkeyManager::HandleStageSwitchMessage(WPARAM wParam, LPARAM) {
    if (!m_onAction || m_gameModeSuspended.load(std::memory_order_acquire) ||
        !m_stageSwitchEnabled.load(std::memory_order_acquire) || !m_stageUseAltTab.load(std::memory_order_acquire))
        return false;
    if (wParam == 0) {
        m_onAction(HotkeyAction::StageSwitchNext);
    } else if (wParam == 1) {
        m_onAction(HotkeyAction::StageSwitchPrev);
    } else if (wParam == 2) {
        m_onAction(HotkeyAction::StageSwitchCommit);
    } else if (wParam == 3) {
        m_onAction(HotkeyAction::StageSwitchCancel);
    }
    return true;
}

void HotkeyManager::PollHotCorners(HMONITOR /*monitor*/, float dtSec) {
    if (!m_hotCornersEnabled || !m_onAction) return;
    if (m_cornerCooldownSec > 0.0f) {
        m_cornerCooldownSec = std::max(0.0f, m_cornerCooldownSec - dtSec);
    }

    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    // 始终基于光标真实所在显示器判断，杜绝多屏模式下把副屏顶边误判为主屏右上角
    HMONITOR curMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
    if (!curMon) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(curMon, &mi) || !PtInRect(&mi.rcMonitor, pt)) {
        m_cornerCandidate = 0;
        m_cornerEnterMs = 0;
        return;
    }

    // 确认该角是物理外角（紧邻屏幕外 2px 处无其他相连显示器，防止双屏接缝误触）
    const bool leftIsOuter = (MonitorFromPoint(POINT{mi.rcMonitor.left - 2, mi.rcMonitor.top + 8},
                                               MONITOR_DEFAULTTONULL) == nullptr);
    const bool rightIsOuter = (MonitorFromPoint(POINT{mi.rcMonitor.right + 2, mi.rcMonitor.top + 8},
                                                MONITOR_DEFAULTTONULL) == nullptr);
    const bool topIsOuter = (MonitorFromPoint(POINT{pt.x, mi.rcMonitor.top - 2},
                                              MONITOR_DEFAULTTONULL) == nullptr);

    // 若已锁存（上次已触发），必须先明确离开极角区域 >48px 后才解除锁存，杜绝鼠标停在角落循环自启
    const bool nearTopLeftZone = (pt.x <= mi.rcMonitor.left + 48 && pt.y <= mi.rcMonitor.top + 48);
    const bool nearTopRightZone = (pt.x >= mi.rcMonitor.right - 49 && pt.y <= mi.rcMonitor.top + 48);
    if (!nearTopLeftZone && !nearTopRightZone) {
        m_cornerLatched = false;
        m_seenOutsideCorner = true;
    }

    int corner = 0;
    if (topIsOuter && leftIsOuter && pt.x <= mi.rcMonitor.left + 2 && pt.y <= mi.rcMonitor.top + 2) {
        corner = 1;
    } else if (topIsOuter && rightIsOuter && pt.x >= mi.rcMonitor.right - 3 && pt.y <= mi.rcMonitor.top + 2) {
        corner = 2;
    }

    if (corner == 0) {
        m_cornerCandidate = 0;
        m_cornerEnterMs = 0;
        return;
    }

    // 交互上下文严格防误触：按下任意鼠标键、存在菜单弹窗、未曾移出过角落或仍处锁存/冷却期均不触发
    const bool anyMouseDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                              ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                              ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
    GUITHREADINFO gti{sizeof(gti)};
    const bool inMenuMode = (GetGUIThreadInfo(0, &gti) && (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0) ||
                            (FindWindowW(L"#32768", nullptr) != nullptr);
    if (anyMouseDown || inMenuMode || !m_seenOutsideCorner || m_cornerLatched || m_cornerCooldownSec > 0.0f) {
        m_cornerCandidate = 0;
        m_cornerEnterMs = 0;
        return;
    }

    // 右上角与最大化窗口关闭按钮 × 重叠：当前屏存在最大化前台窗口时禁止右上角触发启动台
    if (corner == 2) {
        if (HWND fg = GetForegroundWindow()) {
            if (IsZoomed(fg) && MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) == curMon) {
                m_cornerCandidate = 0;
                m_cornerEnterMs = 0;
                return;
            }
        }
    }

    const uint64_t nowMs = GetTickCount64();
    if (corner != m_cornerCandidate || m_cornerEnterMs == 0) {
        m_cornerCandidate = corner;
        m_cornerEnterMs = nowMs;
    } else if (nowMs >= m_cornerEnterMs && (nowMs - m_cornerEnterMs) >= 550ULL) {
        m_cornerCooldownSec = 1.6f;
        m_cornerLatched = true;
        m_cornerCandidate = 0;
        m_cornerEnterMs = 0;
        m_onAction(corner == 1 ? HotkeyAction::MissionControl : HotkeyAction::Launchpad);
    }
}
