#pragma once

#include <windows.h>
#include <tlhelp32.h>
#include <uiautomation.h>
#include <winrt/base.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace music_favorite {

enum class MusicPlayerKind {
    Unknown = 0,
    NetEaseCloudMusic = 1,
    QQMusic = 2,
    KuGouMusic = 3,
    KuwoMusic = 4,
    SodaMusic = 5,
    AppleMusic = 6,
    Spotify = 7,
};

enum class FavoriteTriggerStatus {
    Failed = 0,
    TriggeredViaGlobalHotkey = 1,
    TriggeredViaUiaControl = 2,
    NeedHotkeyOrVisibleWindow = 3,
};

struct FavoriteTriggerOutcome {
    FavoriteTriggerStatus status = FavoriteTriggerStatus::Failed;
    MusicPlayerKind player = MusicPlayerKind::Unknown;
    bool knownLikedState = false;
    bool isNowLiked = false;
};

inline std::wstring ToLowerTrim(const std::wstring& raw) {
    size_t b = 0;
    size_t e = raw.size();
    while (b < e && iswspace(raw[b])) ++b;
    while (e > b && iswspace(raw[e - 1])) --e;
    std::wstring out;
    out.reserve(e - b);
    for (size_t i = b; i < e; ++i) {
        out.push_back(static_cast<wchar_t>(towlower(raw[i])));
    }
    return out;
}

inline MusicPlayerKind IdentifyMusicPlayerKind(const std::wstring& sourceOrExeHint) {
    const std::wstring low = ToLowerTrim(sourceOrExeHint);
    if (low.empty()) return MusicPlayerKind::Unknown;
    if (low.find(L"网易") != std::wstring::npos || low.find(L"cloudmusic") != std::wstring::npos ||
        low.find(L"netease") != std::wstring::npos || low.find(L"orpheus") != std::wstring::npos) {
        return MusicPlayerKind::NetEaseCloudMusic;
    }
    if (low.find(L"qq音乐") != std::wstring::npos || low.find(L"qqmusic") != std::wstring::npos ||
        low.find(L"qq music") != std::wstring::npos) {
        return MusicPlayerKind::QQMusic;
    }
    if (low.find(L"酷狗") != std::wstring::npos || low.find(L"kugou") != std::wstring::npos) {
        return MusicPlayerKind::KuGouMusic;
    }
    if (low.find(L"酷我") != std::wstring::npos || low.find(L"kuwo") != std::wstring::npos) {
        return MusicPlayerKind::KuwoMusic;
    }
    if (low.find(L"汽水") != std::wstring::npos || low.find(L"soda") != std::wstring::npos) {
        return MusicPlayerKind::SodaMusic;
    }
    if (low.find(L"apple") != std::wstring::npos) {
        return MusicPlayerKind::AppleMusic;
    }
    if (low.find(L"spotify") != std::wstring::npos) {
        return MusicPlayerKind::Spotify;
    }
    return MusicPlayerKind::Unknown;
}

// 纯函数判定：区分底部播放控制栏中的「红心/喜欢」动作按钮与左侧歌单导航栏中的「我喜欢的音乐 / Liked Songs」歌单项！
inline bool IsMusicPlayerHeartControlCandidate(const std::wstring& rawName,
                                               const std::wstring& rawAutomationId,
                                               const RECT& elemRc,
                                               const RECT& winRc,
                                               bool* outCurrentlyLiked = nullptr) {
    if (outCurrentlyLiked) *outCurrentlyLiked = false;
    const std::wstring nm = ToLowerTrim(rawName);
    const std::wstring aid = ToLowerTrim(rawAutomationId);
    if (nm.empty() && aid.empty()) return false;

    // 严禁误点左侧导航栏中的「我喜欢的音乐 / 喜欢的音乐 / Liked Songs」歌单入口！
    if (nm == L"我喜欢的音乐" || nm == L"喜欢的音乐" || nm.find(L"喜欢的音乐") != std::wstring::npos ||
        nm == L"liked songs" || nm == L"favorite songs") {
        return false;
    }
    // 排除评论区或顶部窗口控制按钮（最小化/最大化/关闭/设置/桌面歌词/播放列表）
    if (nm.find(L"评论") != std::wstring::npos || nm.find(L"分享") != std::wstring::npos ||
        nm.find(L"下载") != std::wstring::npos || nm.find(L"关闭") != std::wstring::npos ||
        nm.find(L"最小化") != std::wstring::npos || nm.find(L"歌词") != std::wstring::npos) {
        return false;
    }

    const int winH = winRc.bottom - winRc.top;
    const int elemW = elemRc.right - elemRc.left;
    const int elemH = elemRc.bottom - elemRc.top;
    if (elemW <= 4 || elemH <= 4 || elemW > 120 || elemH > 90) {
        return false;
    }
    // 若主窗高度正常（>= 320px），底部播放栏通常位于窗口底部 165px 区域内（或迷你播放器全高 <= 320px）
    const bool inBottomTransportZone = (winH < 320) || (elemRc.top >= winRc.bottom - 165);
    if (!inBottomTransportZone) {
        return false;
    }

    const bool unlikedAction =
        (nm == L"喜欢" || nm == L"喜欢该歌曲" || nm == L"添加到我喜欢" || nm == L"加入我喜欢" ||
         nm == L"收藏" || nm == L"添加到收藏" || nm == L"红心" ||
         nm == L"like" || nm == L"favorite" || nm == L"love" ||
         nm == L"add to liked songs" || nm == L"save to your library" || nm == L"add to favorites");
    const bool alreadyLikedAction =
        (nm == L"取消喜欢" || nm == L"取消收藏" || nm == L"已喜欢" || nm == L"已收藏" ||
         nm == L"unlike" || nm == L"unfavorite" || nm == L"remove from liked songs" ||
         nm == L"remove from your library" || nm == L"remove from favorites");

    const bool aidHeart =
        (!aid.empty() && (aid == L"like" || aid == L"btnlike" || aid == L"btn_like" ||
                          aid == L"favorite" || aid == L"btnfavorite" || aid == L"heart"));

    if (alreadyLikedAction) {
        if (outCurrentlyLiked) *outCurrentlyLiked = true;
        return true;
    }
    if (unlikedAction || aidHeart) {
        if (outCurrentlyLiked) *outCurrentlyLiked = false;
        return true;
    }
    // 兼容部分版本 QQ 音乐底部心形按钮标题为 "我喜欢"（仅在底部播放栏且按钮近似正方形图标尺寸 <= 52px 时放行）
    if (nm == L"我喜欢" && elemW <= 56 && elemH <= 56) {
        return true;
    }
    return false;
}

inline bool IsProcessRunningByExeNames(std::initializer_list<const wchar_t*> exeNamesLower,
                                       MusicPlayerKind* outDetectedKind = nullptr) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            const std::wstring fn = ToLowerTrim(pe.szExeFile);
            for (const wchar_t* want : exeNamesLower) {
                if (fn == want) {
                    found = true;
                    if (outDetectedKind) *outDetectedKind = IdentifyMusicPlayerKind(fn);
                    break;
                }
            }
            if (found) break;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// 内核级全局热键占用探测 + 零抢焦点后台 WM_HOTKEY 触发：
// 1) 先用 RegisterHotKey(nullptr, probeId, mods, vk) 试探该组合键是否已被音乐客户端向内核注册；
// 2) 若试探注册成功（说明客户端未开启全局热键），立刻 UnregisterHotKey 并放弃 SendInput，100% 杜绝误触发前台 IDE/浏览器快捷键！
// 3) 若返回 ERROR_HOTKEY_ALREADY_REGISTERED 且对应音乐进程存活（且未被 MacDock 自身占用），发送组合键由 win32k 直接路由至后台播放器！
inline bool TryTriggerRegisteredPlayerGlobalHotkey(MusicPlayerKind kind, bool macdockOwnsCtrlAltL = false) {
    UINT mods = 0;
    WORD vk = 0;
    if (kind == MusicPlayerKind::NetEaseCloudMusic) {
        if (macdockOwnsCtrlAltL) return false;
        mods = MOD_CONTROL | MOD_ALT;
        vk = 'L';
    } else if (kind == MusicPlayerKind::QQMusic) {
        mods = MOD_CONTROL | MOD_ALT;
        vk = 'V';
    } else {
        return false;
    }

    constexpr int kProbeHotkeyId = 0x7EED;
    if (RegisterHotKey(nullptr, kProbeHotkeyId, mods | MOD_NOREPEAT, vk) != FALSE) {
        // 注册成功说明音乐播放器并未在后台注册该全局快捷键：立刻注销探针并安全退出，绝不盲发按键！
        UnregisterHotKey(nullptr, kProbeHotkeyId);
        return false;
    }
    if (GetLastError() != ERROR_HOTKEY_ALREADY_REGISTERED) {
        return false;
    }

    const bool ctrlHeld = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool altHeld = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    std::vector<INPUT> seq;
    seq.reserve(6);
    auto pushKey = [&](WORD k, bool up) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = k;
        in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
        seq.push_back(in);
    };
    if (!ctrlHeld) pushKey(VK_LCONTROL, false);
    if (!altHeld) pushKey(VK_LMENU, false);
    pushKey(vk, false);
    pushKey(vk, true);
    if (!altHeld) pushKey(VK_LMENU, true);
    if (!ctrlHeld) pushKey(VK_LCONTROL, true);
    return SendInput(static_cast<UINT>(seq.size()), seq.data(), sizeof(INPUT)) == seq.size();
}

inline HWND FindMusicPlayerMainWindow(MusicPlayerKind& ioKind) {
    struct FindCtx {
        MusicPlayerKind want = MusicPlayerKind::Unknown;
        MusicPlayerKind matchedKind = MusicPlayerKind::Unknown;
        HWND bestHwnd = nullptr;
        int bestScore = 0;
    } ctx{ioKind, MusicPlayerKind::Unknown, nullptr, 0};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            if (!IsWindow(hwnd)) return TRUE;
            auto* c = reinterpret_cast<FindCtx*>(lp);
            wchar_t cls[96]{};
            if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return TRUE;
            if (wcscmp(cls, L"DesktopLyrics") == 0 || wcscmp(cls, L"orpheus_trayicon_window") == 0) {
                return TRUE;
            }

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid <= 4) return TRUE;

            std::wstring exeNameLow;
            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t buf[MAX_PATH * 2]{};
                DWORD cch = ARRAYSIZE(buf);
                if (QueryFullProcessImageNameW(hp, 0, buf, &cch) && cch > 0) {
                    exeNameLow = ToLowerTrim(std::filesystem::path(buf).filename().wstring());
                }
                CloseHandle(hp);
            }
            const MusicPlayerKind k = IdentifyMusicPlayerKind(exeNameLow);
            if (k == MusicPlayerKind::Unknown) return TRUE;
            if (c->want != MusicPlayerKind::Unknown && k != c->want) return TRUE;

            RECT rc{};
            WINDOWPLACEMENT wp{sizeof(wp)};
            if (IsIconic(hwnd) && GetWindowPlacement(hwnd, &wp)) {
                rc = wp.rcNormalPosition;
            } else {
                GetWindowRect(hwnd, &rc);
            }
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (w < 240 || h < 72) return TRUE;

            int sc = 50;
            if (IsWindowVisible(hwnd)) sc += 60;
            if (!IsIconic(hwnd)) sc += 30;
            if (wcscmp(cls, L"OrpheusBrowserHost") == 0 || wcscmp(cls, L"TXGuiFoundation") == 0 ||
                wcsncmp(cls, L"Chrome_WidgetWin_1", 18) == 0 ||
                wcscmp(cls, L"WinUIDesktopWin32WindowClass") == 0) {
                sc += 40;
            }
            if (sc > c->bestScore) {
                c->bestScore = sc;
                c->bestHwnd = hwnd;
                c->matchedKind = k;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ctx.bestHwnd && ioKind == MusicPlayerKind::Unknown) {
        ioKind = ctx.matchedKind;
    }
    return ctx.bestHwnd;
}

inline FavoriteTriggerOutcome TriggerMusicFavoriteToggle(const std::wstring& sourceAppHint,
                                                         bool currentlyLikedHint = false,
                                                         bool macdockOwnsCtrlAltL = false) {
    FavoriteTriggerOutcome out{};
    out.player = IdentifyMusicPlayerKind(sourceAppHint);
    if (out.player == MusicPlayerKind::Unknown) {
        IsProcessRunningByExeNames(
            {L"cloudmusic.exe", L"qqmusic.exe", L"kugou.exe", L"kuwomusic.exe", L"sodamusic.exe",
             L"applemusic.exe", L"spotify.exe"},
            &out.player);
    }

    // 阶段 1：对已开启全局热键的网易云 (Ctrl+Alt+L) / QQ 音乐 (Ctrl+Alt+V)，直接走内核全局热键无感触发（完全隐藏在托盘也 100% 生效！）
    const bool neteaseAlive =
        (out.player == MusicPlayerKind::NetEaseCloudMusic) && IsProcessRunningByExeNames({L"cloudmusic.exe"});
    const bool qqMusicAlive =
        (out.player == MusicPlayerKind::QQMusic) && IsProcessRunningByExeNames({L"qqmusic.exe"});
    if ((neteaseAlive || qqMusicAlive) &&
        TryTriggerRegisteredPlayerGlobalHotkey(out.player, macdockOwnsCtrlAltL)) {
        out.status = FavoriteTriggerStatus::TriggeredViaGlobalHotkey;
        out.knownLikedState = true;
        out.isNowLiked = !currentlyLikedHint;
        return out;
    }

    // 阶段 2：零焦点抢占后台 UIA 控件调用（当播放器主窗可见或最小化时，无需全局热键即可直接点击底部播放栏红心按钮）
    HWND playerHwnd = FindMusicPlayerMainWindow(out.player);
    if (playerHwnd && IsWindow(playerHwnd) && IsWindowVisible(playerHwnd) && !IsHungAppWindow(playerHwnd)) {
        winrt::com_ptr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(uia.put()))) &&
            uia) {
            RECT winRc{};
            WINDOWPLACEMENT wp{sizeof(wp)};
            if (IsIconic(playerHwnd) && GetWindowPlacement(playerHwnd, &wp)) {
                winRc = wp.rcNormalPosition;
            } else {
                GetWindowRect(playerHwnd, &winRc);
            }

            winrt::com_ptr<IUIAutomationElement> root;
            if (SUCCEEDED(uia->ElementFromHandle(playerHwnd, root.put())) && root) {
                VARIANT vBtn{}, vChk{};
                vBtn.vt = VT_I4; vBtn.lVal = UIA_ButtonControlTypeId;
                vChk.vt = VT_I4; vChk.lVal = UIA_CheckBoxControlTypeId;
                winrt::com_ptr<IUIAutomationCondition> c1, c2, cond;
                uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vBtn, c1.put());
                uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vChk, c2.put());
                if (c1 && c2) uia->CreateOrCondition(c1.get(), c2.get(), cond.put());
                if (!cond) cond = c1;

                winrt::com_ptr<IUIAutomationElementArray> arr;
                if (cond && SUCCEEDED(root->FindAll(TreeScope_Descendants, cond.get(), arr.put())) && arr) {
                    int cnt = 0;
                    arr->get_Length(&cnt);
                    for (int i = 0; i < cnt && i < 240; ++i) {
                        winrt::com_ptr<IUIAutomationElement> el;
                        if (FAILED(arr->GetElement(i, el.put())) || !el) continue;
                        BSTR bNm = nullptr, bAid = nullptr;
                        std::wstring nm, aid;
                        if (SUCCEEDED(el->get_CurrentName(&bNm)) && bNm) {
                            nm.assign(bNm, SysStringLen(bNm));
                            SysFreeString(bNm);
                        }
                        if (SUCCEEDED(el->get_CurrentAutomationId(&bAid)) && bAid) {
                            aid.assign(bAid, SysStringLen(bAid));
                            SysFreeString(bAid);
                        }
                        RECT erc{};
                        el->get_CurrentBoundingRectangle(&erc);
                        bool wasLiked = currentlyLikedHint;
                        if (!IsMusicPlayerHeartControlCandidate(nm, aid, erc, winRc, &wasLiked)) {
                            continue;
                        }

                        bool invoked = false;
                        winrt::com_ptr<IUIAutomationInvokePattern> inv;
                        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(inv.put()))) && inv) {
                            invoked = SUCCEEDED(inv->Invoke());
                        }
                        if (!invoked) {
                            winrt::com_ptr<IUIAutomationTogglePattern> tog;
                            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(tog.put()))) &&
                                tog) {
                                invoked = SUCCEEDED(tog->Toggle());
                            }
                        }
                        if (!invoked) {
                            winrt::com_ptr<IUIAutomationLegacyIAccessiblePattern> leg;
                            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId,
                                                                  IID_PPV_ARGS(leg.put()))) &&
                                leg) {
                                invoked = SUCCEEDED(leg->DoDefaultAction());
                            }
                        }
                        if (invoked) {
                            out.status = FavoriteTriggerStatus::TriggeredViaUiaControl;
                            out.knownLikedState = true;
                            out.isNowLiked = !wasLiked;
                            return out;
                        }
                    }
                }
            }
        }
    }

    if (out.player == MusicPlayerKind::NetEaseCloudMusic || out.player == MusicPlayerKind::QQMusic ||
        playerHwnd != nullptr) {
        out.status = FavoriteTriggerStatus::NeedHotkeyOrVisibleWindow;
    }
    return out;
}

}  // namespace music_favorite
