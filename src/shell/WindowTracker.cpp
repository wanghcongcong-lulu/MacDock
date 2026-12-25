#include "pch.h"

#include "shell/AppResolver.h"
#include "shell/ProcessAppId.h"
#include "shell/GameWindowLogic.h"
#include "shell/WindowTracker.h"
#include "shell/Launcher.h"
#include "shell/WorkAreaLogic.h"

WindowTracker* WindowTracker::s_instance = nullptr;

namespace {

struct PidMeta {
    activation_policy::WindowKey source{};
    std::wstring exePath;
    std::wstring exeLower;
    std::wstring aumid;
    bool displayOnly = false;  // Best-effort PID/name fallback is not activation evidence.
};

std::wstring QueryProcessImagePathFallback(DWORD pid) {
    return workarea_logic::QueryProcessImagePathSafe(pid);
}

struct WindowAppModelProps {
    std::wstring aumid;
    std::wstring relaunchCommand;
    std::wstring relaunchIcon;
    std::wstring relaunchDisplayName;
};

// 单次 SHGetPropertyStoreForWindow 读取窗口级 AppUserModel 属性（精准区分 Edge/Chrome PWA 并获取图标与重启命令）
// Match the host lifetime and, for UWP, its independently changing child.
WindowAppModelProps QueryWindowAppModelProps(HWND hwnd, activation_policy::WindowKey content = {}) {
    WindowAppModelProps out;
    if (!hwnd) return out;

    const auto host = Launcher::CurrentWindowKey(hwnd);
    if (!host) return out;
    struct CachedProps {
        activation_policy::WindowKey host;
        activation_policy::WindowKey content;
        ULONGLONG tickMs = 0;
        WindowAppModelProps props;
    };
    static std::unordered_map<HWND, CachedProps> s_cache;
    const ULONGLONG nowMs = GetTickCount64();
    if (auto it = s_cache.find(hwnd); it != s_cache.end()) {
        if (activation_policy::Same(it->second.host, host) &&
            ((!content && !it->second.content) || activation_policy::Same(content, it->second.content)) &&
            nowMs >= it->second.tickMs &&
            (nowMs - it->second.tickMs) < 15000ULL) {
            return it->second.props;
        }
    }

    static constexpr GUID kFmtAppUserModel = {
        0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
    static constexpr PROPERTYKEY kPkeyRelaunchCmd{kFmtAppUserModel, 2};
    static constexpr PROPERTYKEY kPkeyRelaunchIcon{kFmtAppUserModel, 3};
    static constexpr PROPERTYKEY kPkeyRelaunchName{kFmtAppUserModel, 4};
    static constexpr PROPERTYKEY kPkeyAumid{kFmtAppUserModel, 5};

    winrt::com_ptr<IPropertyStore> store;
    if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(store.put()))) && store) {
        auto readStr = [&](const PROPERTYKEY& pk) -> std::wstring {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            std::wstring val;
            if (SUCCEEDED(store->GetValue(pk, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0]) {
                val = pv.pwszVal;
            }
            PropVariantClear(&pv);
            return val;
        };

        out.aumid = readStr(kPkeyAumid);
        out.relaunchCommand = readStr(kPkeyRelaunchCmd);
        out.relaunchIcon = readStr(kPkeyRelaunchIcon);
        out.relaunchDisplayName = readStr(kPkeyRelaunchName);
    }

    if (!activation_policy::Same(host, Launcher::CurrentWindowKey(hwnd))) return {};
    if (s_cache.size() >= 256) {
        for (auto it = s_cache.begin(); it != s_cache.end();) {
            if (!IsWindow(it->first) || nowMs < it->second.tickMs || (nowMs - it->second.tickMs) >= 15000ULL) {
                it = s_cache.erase(it);
            } else {
                ++it;
            }
        }
        if (s_cache.size() >= 256) s_cache.clear();
    }
    s_cache[hwnd] = CachedProps{host, content, nowMs, out};
    return out;
}

std::wstring QueryWindowAumid(HWND hwnd) {
    return QueryWindowAppModelProps(hwnd).aumid;
}

// 递归解包 ApplicationFrameWindow（兼容最小化/挂起的 UWP 及 WinUI 3 / XAML Island 非 CoreWindow 子窗）
activation_policy::WindowKey FindRealUwpChildWindow(HWND frameHwnd, DWORD framePid, bool frameIconic) {
    struct UwpChildCtx {
        DWORD framePid = 0;
        activation_policy::WindowKey visibleCore{};
        activation_policy::WindowKey visibleAny{};
        activation_policy::WindowKey any{};
    } ctx{framePid};

    EnumChildWindows(
        frameHwnd,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<UwpChildCtx*>(lp);
            const auto key = Launcher::CurrentWindowKey(child);
            if (!key || key.pid == c->framePid) return TRUE;
            if (!c->any) c->any = key;
            DWORD cloaked = 0;
            const bool isCloaked =
                SUCCEEDED(DwmGetWindowAttribute(child, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
            const bool vis = (IsWindowVisible(child) != FALSE) && !isCloaked;
            if (vis) {
                wchar_t cls[64]{};
                GetClassNameW(child, cls, ARRAYSIZE(cls));
                if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
                    c->visibleCore = key;
                    return FALSE;
                }
                if (!c->visibleAny) c->visibleAny = key;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ctx.visibleCore) return ctx.visibleCore;
    if (ctx.visibleAny) return ctx.visibleAny;
    return frameIconic ? ctx.any : activation_policy::WindowKey{};
}

bool QueryPidMetaCached(activation_policy::WindowKey source,
                        std::unordered_map<DWORD, PidMeta>& cache, PidMeta& out) {
    if (!source) return false;
    const DWORD pid = source.pid;
    // A PID by itself can be recycled inside one scan or across scans.
    // Other windows of the same live process can still share one query.
    const auto alive = [pid](activation_policy::WindowKey key) {
        return key.pid == pid && activation_policy::Same(
            key, Launcher::CurrentWindowKey(reinterpret_cast<HWND>(key.hwnd)));
    };
    if (auto it = cache.find(pid); it != cache.end() && alive(it->second.source)) {
        out = it->second;
        out.source = source;
        return true;
    }

    struct TimedPidMeta {
        ULONGLONG tickMs = 0;
        PidMeta meta;
    };
    static std::unordered_map<DWORD, TimedPidMeta> s_globalPidCache;
    const ULONGLONG nowMs = GetTickCount64();
    if (auto gIt = s_globalPidCache.find(pid); gIt != s_globalPidCache.end()) {
        if (nowMs >= gIt->second.tickMs && (nowMs - gIt->second.tickMs) < 3000ULL &&
            alive(gIt->second.meta.source)) {
            cache.insert_or_assign(pid, gIt->second.meta);
            out = gIt->second.meta;
            out.source = source;
            return true;
        }
    }

    PidMeta m;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD len = ARRAYSIZE(buf);
        if (QueryFullProcessImageNameW(h, 0, buf, &len) && len > 0) {
            m.exePath.assign(buf, len);
            m.exeLower = AppResolver::NormalizeLower(m.exePath);
        }
        m.aumid = process_app_id::Read(h, m.exeLower);
        CloseHandle(h);
    }
    if (m.exePath.empty()) {
        m.displayOnly = true;
        m.exePath = QueryProcessImagePathFallback(pid);
        if (!m.exePath.empty()) {
            m.exeLower = AppResolver::NormalizeLower(m.exePath);
        }
    }
    if (!alive(source)) return false;
    m.source = source;
    if (s_globalPidCache.size() >= 256) {
        for (auto gIt = s_globalPidCache.begin(); gIt != s_globalPidCache.end();) {
            if (nowMs < gIt->second.tickMs || (nowMs - gIt->second.tickMs) >= 3000ULL) {
                gIt = s_globalPidCache.erase(gIt);
            } else {
                ++gIt;
            }
        }
        if (s_globalPidCache.size() >= 256) s_globalPidCache.clear();
    }
    s_globalPidCache[pid] = TimedPidMeta{nowMs, m};
    cache.insert_or_assign(pid, m);
    out = std::move(m);
    return true;
}

bool IsIgnoredWindowClass(const wchar_t* cls) {
    if (wcsncmp(cls, L"MacDock", 7) == 0) return true;
    // 彻底过滤 GDI+ 隐藏钩子窗 ("GDI+ Hook Window Class" / "GDI+ Window (douyin...)")、截图选区遮罩及系统辅助输入窗！
    if (wcsncmp(cls, L"GDI+", 4) == 0) return true;
    if (workarea_logic::IsScreenshotWindowClass(cls)) return true;
    return wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
           wcscmp(cls, L"ApplicationManager_DesktopShellWindow") == 0 ||
           wcscmp(cls, L"MultitaskingViewFrame") == 0 || wcscmp(cls, L"ForegroundStaging") == 0 ||
           wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
           wcscmp(cls, L"DummyDWMListenerWindow") == 0 || wcscmp(cls, L"IME") == 0 ||
           wcscmp(cls, L"MSCTFIME UI") == 0 || wcscmp(cls, L"CiceroUIWndFrame") == 0 ||
           wcscmp(cls, L"CEF-OSC-WIDGET") == 0;
}

std::wstring_view ExtractFileNameLower(const std::wstring& pathLower) {
    const size_t pos = pathLower.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring_view(pathLower)
                                       : std::wstring_view(pathLower).substr(pos + 1);
}

thread_local winrt::com_ptr<IVirtualDesktopManager> g_tlsVdm;

bool IsIgnoredProcessExeLower(const std::wstring& exeLower) {
    if (exeLower.empty()) return false;
    if (workarea_logic::IsScreenshotOverlayHostProcessName(exeLower.c_str())) return true;
    const std::wstring_view name = ExtractFileNameLower(exeLower);
    return name == L"searchhost.exe" || name == L"searchapp.exe" || name == L"startmenuexperiencehost.exe" ||
           name == L"shellexperiencehost.exe" || name == L"textinputhost.exe" || name == L"lockapp.exe" ||
           name == L"widgets.exe" || name == L"widgetboard.exe" || name == L"widgetservice.exe" ||
           name == L"microsoftstartfeedprovider.exe" || name == L"crossdeviceresume.exe" ||
           name == L"mirror_dock.exe" || name == L"scrcpy.exe" || name == L"adb.exe";
}

// A caption alone is document content, not a window role. Keep a verified
// Listary popup out of app tracking without hiding it or changing its state.
bool IsVerifiedListaryPreviewPopup(HWND hwnd, const std::wstring& title, const PidMeta& meta,
                                   activation_policy::WindowKey host) {
    if (_wcsicmp(title.c_str(), L"ListaryPreviewPopup") != 0 || meta.displayOnly ||
        !activation_policy::Same(meta.source, host)) return false;
    const auto image = ExtractFileNameLower(meta.exeLower);
    if (image != L"listary.exe" && image != L"listaryservice.exe") return false;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    return (ex & WS_EX_APPWINDOW) == 0 && (style & WS_POPUP) != 0 &&
           (style & (WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX)) == 0 &&
           activation_policy::Same(host, Launcher::CurrentWindowKey(hwnd));
}

bool IsAppWindow(HWND hwnd, DWORD selfPid) {
    if (!IsWindowVisible(hwnd)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == selfPid) return false;

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return false;
    if ((exStyle & WS_EX_NOACTIVATE) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return false;

    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (IsIgnoredWindowClass(cls)) return false;
    const bool isKnownGameCls = game_logic::IsKnownGameWindowClass(cls);

    // 兼容 Delphi/VCL/Qt/WPF/MFC 等挂载不可见或 0x0 隐藏宿主 Owner 窗的主界面，以及 RiotWindowClass 游戏窗，绝不误杀！
    if (!isKnownGameCls) {
        if (HWND owner = GetWindow(hwnd, GW_OWNER); owner != nullptr && (exStyle & WS_EX_APPWINDOW) == 0) {
            HWND rootOwner = GetAncestor(owner, GA_ROOTOWNER);
            if (!rootOwner) rootOwner = owner;
            bool ownerVisibleLarge = false;
            if (IsWindowVisible(rootOwner)) {
                RECT orc{};
                if (GetWindowRect(rootOwner, &orc) && (orc.right - orc.left > 8) && (orc.bottom - orc.top > 8)) {
                    ownerVisibleLarge = true;
                }
            }
            if (ownerVisibleLarge) return false;
            // 隐藏 Owner 下的子窗需具备主窗最小尺寸（避免放行极小气泡/提示窗）
            if (!IsIconic(hwnd)) {
                RECT wr{};
                if (!GetWindowRect(hwnd, &wr) || (wr.right - wr.left < 160) || (wr.bottom - wr.top < 100)) {
                    return false;
                }
            }
        }
    }

    // 复用线程局部缓存的 IVirtualDesktopManager，仅对 Cloaked / 最小化窗口执行跨进程虚拟桌面校验并缓存 1.2s：
    // Windows 10/11 处于其他虚拟桌面的非最小化窗口必然带 DWM_CLOAKED_SHELL 标记，未 Cloaked 的正常可见窗 100% 位于当前桌面，
    // 省去每次 Refresh 对数十个可见窗同步发起 Explorer COM RPC（彻底消除 kTimerWindowSync 25ms 掉帧毛刺）！
    auto isOnCurrentVirtualDesktop = [](HWND h) -> bool {
        const auto host = Launcher::CurrentWindowKey(h);
        if (!host) return false;
        struct VdmCacheEntry {
            bool onCurrent = true;
            ULONGLONG tickMs = 0;
            activation_policy::WindowKey host{};
        };
        static std::unordered_map<HWND, VdmCacheEntry> s_vdmCache;
        const ULONGLONG nowMs = GetTickCount64();
        if (auto it = s_vdmCache.find(h); it != s_vdmCache.end()) {
            if (activation_policy::Same(host, it->second.host) &&
                nowMs >= it->second.tickMs && (nowMs - it->second.tickMs) < 1200ULL) {
                return it->second.onCurrent;
            }
        }
        if (!g_tlsVdm) {
            CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(g_tlsVdm.put()));
        }
        bool res = true;
        if (const auto vdm = g_tlsVdm) {
            BOOL onCurrent = TRUE;
            const HRESULT hr = vdm->IsWindowOnCurrentVirtualDesktop(h, &onCurrent);
            if (hr == RPC_E_DISCONNECTED || hr == CO_E_OBJNOTCONNECTED || hr == RPC_E_SERVER_DIED ||
                hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE)) {
                // A restarted Explorer may leave a disconnected COM proxy.
                // Do not make an unverified desktop visible for the next TTL.
                if (g_tlsVdm && g_tlsVdm.get() == vdm.get()) {
                    g_tlsVdm = nullptr;
                    s_vdmCache.clear();
                }
                return false;
            }
            if (SUCCEEDED(hr) && !onCurrent) res = false;
        }
        if (!activation_policy::Same(host, Launcher::CurrentWindowKey(h))) return false;
        if (s_vdmCache.size() >= 128) {
            for (auto it = s_vdmCache.begin(); it != s_vdmCache.end();) {
                if (!IsWindow(it->first) || nowMs < it->second.tickMs || (nowMs - it->second.tickMs) >= 1200ULL) {
                    it = s_vdmCache.erase(it);
                } else {
                    ++it;
                }
            }
            if (s_vdmCache.size() >= 128) s_vdmCache.clear();
        }
        s_vdmCache[h] = VdmCacheEntry{res, nowMs, host};
        return res;
    };

    const bool iconic = (IsIconic(hwnd) != FALSE);
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        // Item 10 + v4.0.0：计算器等 UWP 与拼多多商家版等现代 Electron/CEF 应用最小化时会被框架或 Shell 标记
        // DWM_CLOAKED_APP(1) / DWM_CLOAKED_SHELL(2)，只要仍在当前虚拟桌面且正常尺寸有效即放行追踪以便一键唤起！
        if (!iconic || !isOnCurrentVirtualDesktop(hwnd)) {
            return false;
        }
        const bool isMinimizedUwpFrame = (wcscmp(cls, L"ApplicationFrameWindow") == 0);
        if (!isMinimizedUwpFrame) {
            WINDOWPLACEMENT wp{sizeof(wp)};
            const bool validNormalRect =
                GetWindowPlacement(hwnd, &wp) &&
                (wp.rcNormalPosition.right - wp.rcNormalPosition.left) >= 160 &&
                (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) >= 100;
            if (!validNormalRect) return false;
        }
    } else if (iconic && !isOnCurrentVirtualDesktop(hwnd)) {
        return false;
    }

    if (!iconic) {
        // 过滤完全不可见的透明占位/阴影壳窗（如 WPS/Qt/Electron 隐藏透明度 0 宿窗）
        if ((exStyle & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD lwaFlags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwaFlags) &&
                (lwaFlags & LWA_ALPHA) != 0 && alpha == 0) {
                return false;
            }
        }
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            if (rc.right - rc.left < 32 || rc.bottom - rc.top < 24) {
                return false;
            }
            // BUG-8A：过滤 WeGame 关闭主窗口后残留的微型悬浮加速球/通知条等非主窗口，防止劫持 Dock 点击阻断托盘主界面唤醒
            if (wcscmp(cls, L"CefTopWindow") == 0 && (rc.right - rc.left < 360 || rc.bottom - rc.top < 260)) {
                return false;
            }
            // 过滤完全落在虚拟屏幕之外的离屏辅助宿窗（防止 WPS/个人程序离屏渲染窗污染窗口列表）
            const int vLeft = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int vTop = GetSystemMetrics(SM_YVIRTUALSCREEN);
            const int vRight = vLeft + GetSystemMetrics(SM_CXVIRTUALSCREEN);
            const int vBottom = vTop + GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (rc.right <= vLeft - 16 || rc.left >= vRight + 16 ||
                rc.bottom <= vTop - 16 || rc.top >= vBottom + 16) {
                return false;
            }
        }
        // 排除微信/QQ跨多屏全虚拟桌面截图覆盖窗，防止截图期间被纳入普通应用跟踪触发 StageManager 自动最小化其他窗口！
        if (workarea_logic::IsLiveScreenshotOverlayWindow(hwnd)) {
            return false;
        }
    } else {
        // 过滤完全透明且无标准交互样式的最小化后台辅助宿窗；保留带标题/正常尺寸的自绘/CEF 商业应用（如拼多多商家版）
        if ((exStyle & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD lwaFlags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwaFlags) &&
                (lwaFlags & LWA_ALPHA) != 0 && alpha < 16) {
                const LONG_PTR stMin = GetWindowLongPtrW(hwnd, GWL_STYLE);
                const bool hasAppHint = ((stMin & (WS_CAPTION | WS_MINIMIZEBOX)) != 0) ||
                                        ((exStyle & WS_EX_APPWINDOW) != 0);
                WINDOWPLACEMENT wp{sizeof(wp)};
                const bool hasRealSize =
                    GetWindowPlacement(hwnd, &wp) &&
                    (wp.rcNormalPosition.right - wp.rcNormalPosition.left) >= 200 &&
                    (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) >= 140;
                if (!hasAppHint || !hasRealSize) {
                    return false;
                }
            }
        }
        // 兼容无边框自绘应用（Electron/Tauri/Qt/Flutter/CEF 去掉 WS_MINIMIZEBOX）与全屏游戏窗口（如 RiotWindowClass）：
        // 已知游戏窗口切屏最小化后一律无条件保留，不因 rcNormalPosition 暂小或缺少 WS_MINIMIZEBOX 被吞！
        if (!isKnownGameCls) {
            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            WINDOWPLACEMENT wp{sizeof(wp)};
            int nw = 0, nh = 0;
            if (GetWindowPlacement(hwnd, &wp)) {
                nw = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
                nh = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
            }
            const bool hasMinStyle = ((style & WS_MINIMIZEBOX) != 0) || ((exStyle & WS_EX_APPWINDOW) != 0);
            if (hasMinStyle) {
                if (nw < 64 || nh < 48) return false;
            } else {
                if (nw < 160 || nh < 100) return false;
            }
        }
    }
    return true;
}

struct EnumContext {
    DWORD selfPid = 0;
    HWND foreground = nullptr;
    std::unordered_map<DWORD, PidMeta> pidCache;
    std::unordered_map<std::wstring, size_t> indexByKey;
    std::vector<TrackedApp> apps;
};

BOOL CALLBACK EnumTopWindowProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumContext*>(lParam);
    if (!IsAppWindow(hwnd, ctx->selfPid)) return TRUE;

    const auto host = Launcher::CurrentWindowKey(hwnd);
    if (!host) return TRUE;
    DWORD pid = host.pid;

    PidMeta meta;
    if (!QueryPidMetaCached(host, ctx->pidCache, meta)) return TRUE;
    activation_policy::WindowKey contentWindow{};
    bool liveChild = false;

    // 历史 UWP 窗口身份缓存：防止计算器等 UWP 最小化几秒进入 PLM 挂起后 CoreWindow detach 导致失去真实子进程信息
    struct FrameSnapshot {
        activation_policy::WindowKey host;
        PidMeta content;
        DWORD contentPid;
    };
    static std::unordered_map<HWND, FrameSnapshot> s_frames;

    if (ExtractFileNameLower(meta.exeLower) == L"applicationframehost.exe") {
        const bool iconic = (IsIconic(hwnd) != FALSE);
        const auto child = FindRealUwpChildWindow(hwnd, pid, iconic);
        if (child && child.pid != pid) {
            if (!QueryPidMetaCached(child, ctx->pidCache, meta)) return TRUE;
            pid = child.pid;
            contentWindow = child;
            liveChild = true;
        } else if (iconic) {
            // UWP 挂起态回退：先查窗口级 AUMID，再查历史缓存，确保存活于 Dock 列表支持一键恢复！
            if (auto itM = s_frames.find(hwnd);
                itM != s_frames.end() && activation_policy::Same(host, itM->second.host)) {
                meta = itM->second.content;
                pid = itM->second.contentPid;
                contentWindow = meta.source;
            } else {
                const std::wstring wAumid = QueryWindowAumid(hwnd);
                if (wAumid.empty()) return TRUE;
                contentWindow = host;
                meta.aumid = wAumid;
                meta.exePath.clear();
                meta.exeLower.clear();
            }
        } else {
            return TRUE;
        }
    }

    if (IsIgnoredProcessExeLower(meta.exeLower)) return TRUE;

    // 优先读取窗口级 AppUserModel 属性（让 Edge/Chrome 真 PWA 拥有独立稳定身份、真实名称、原生图标与准确启动指令，
    // 普通浏览器及多 Profile 仍归并回主图标）
    WindowAppModelProps winProps = QueryWindowAppModelProps(
        hwnd, pid == host.pid ? activation_policy::WindowKey{} : contentWindow);
    if (!activation_policy::Same(host, Launcher::CurrentWindowKey(hwnd))) return TRUE;
    if (liveChild) {
        // Do not carry a half-read frame through a detach or a nested COM callback.
        if (!activation_policy::Same(contentWindow, FindRealUwpChildWindow(hwnd, host.pid, IsIconic(hwnd) != FALSE)))
            return TRUE;
        if (s_frames.size() >= 128) s_frames.clear();
        s_frames[hwnd] = FrameSnapshot{host, meta, pid};
    }
    std::wstring effectiveAumid = !winProps.aumid.empty() ? winProps.aumid : meta.aumid;

    wchar_t winCls[64]{};
    GetClassNameW(hwnd, winCls, ARRAYSIZE(winCls));

    // 访达 (explorer.exe) 严格仅将真实文件资源管理器窗口 (CabinetWClass) 视为应用窗口，
    // 杜绝系统隐藏壳窗被归入访达导致点击 Dock 访达图标无法弹出资源管理器！
    if (ExtractFileNameLower(meta.exeLower) == L"explorer.exe") {
        if (wcscmp(winCls, L"CabinetWClass") != 0) return TRUE;
    }

    // 严禁跨进程调用 GetWindowTextW（会发送同步 WM_GETTEXT，若外部程序未响应将拖死 MacDock UI 线程！）
    // 改用内核直读窗口标题的 InternalGetWindowText，微秒级返回、永不阻塞！
    wchar_t titleBuf[256]{};
    InternalGetWindowText(hwnd, titleBuf, ARRAYSIZE(titleBuf));
    std::wstring title(titleBuf);
    if (IsVerifiedListaryPreviewPopup(hwnd, title, meta, host)) return TRUE;

    // 彻底过滤 Chrome/Edge/Electron 后台驻留进程的无标题幽灵宿主窗（关闭浏览器后后台进程保留空标题 Chrome_WidgetWin_*），
    // 根治关闭 Chrome 后 Dock 仍残留最小化卡片及蓝色运行胶囊的缺陷！
    const bool isChromiumWidgetCls =
        (wcscmp(winCls, L"Chrome_WidgetWin_1") == 0 || wcscmp(winCls, L"Chrome_WidgetWin_0") == 0 ||
         wcscmp(winCls, L"Chrome_WidgetWin_2") == 0);
    if (title.empty() && isChromiumWidgetCls) {
        return TRUE;
    }
    const bool isKnownGameWin =
        game_logic::IsKnownGameWindowClass(winCls) || workarea_logic::IsKnownGameExecutable(meta.exePath.c_str());
    const bool isLolGameWin = game_logic::IsLolGameWindowOrExe(winCls, meta.exePath);
    const bool isLolClientWin = !isLolGameWin && game_logic::IsLolClientExecutable(meta.exePath);

    if (title.empty() && IsIconic(hwnd) && !isKnownGameWin) {
        const LONG_PTR minStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const LONG_PTR minExStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        // 放行具备最小化/系统菜单/WS_EX_APPWINDOW 且正常尺寸达标的无边框最小化应用（如拼多多商家版）；
        // 仅过滤无交互样式或尺寸过小的后台辅助宿窗（Chrome 无标题幽灵已由上方 isChromiumWidgetCls 拦截）。
        if ((minStyle & (WS_CAPTION | WS_MINIMIZEBOX | WS_SYSMENU)) == 0 &&
            (minExStyle & WS_EX_APPWINDOW) == 0) {
            return TRUE;
        }
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (!GetWindowPlacement(hwnd, &wp) ||
            (wp.rcNormalPosition.right - wp.rcNormalPosition.left) < 180 ||
            (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) < 120) {
            return TRUE;
        }
    }
    if (title.empty()) {
        if (isLolGameWin) {
            title = L"英雄联盟 (游戏窗口)";
        } else if (isLolClientWin) {
            title = L"英雄联盟 (主页)";
        } else {
            title = !meta.exePath.empty()
                        ? AppResolver::FriendlyNameForPath(meta.exePath)
                        : (!effectiveAumid.empty() ? effectiveAumid : (L"应用 #" + std::to_wstring(pid)));
        }
    }

    std::wstring exeNameLow;
    if (!meta.exeLower.empty()) {
        const size_t sl = meta.exeLower.find_last_of(L"\\/");
        exeNameLow = (sl == std::wstring::npos) ? meta.exeLower : meta.exeLower.substr(sl + 1);
    }
    const bool isBrowserExe =
        (exeNameLow == L"msedge.exe" || exeNameLow == L"chrome.exe" ||
         exeNameLow == L"brave.exe" || exeNameLow == L"vivaldi.exe" ||
         AppResolver::IsBrowserProxyExe(exeNameLow));
    const bool cmdIsPwa = isBrowserExe && AppResolver::IsBrowserPwaCommandLine(winProps.relaunchCommand);
    // P0-11：非浏览器进程绝不误判为 PWA（防止 VS Code/飞书/Discord/Telegram 等带显式窗口 AUMID 的常规软件把首个窗口标题误当应用名）
    const bool isPwa = isBrowserExe && (AppResolver::IsBrowserPwaAumid(effectiveAumid, exeNameLow) || cmdIsPwa);
    if (isPwa && effectiveAumid.empty()) {
        const std::wstring pwaId = AppResolver::ExtractBrowserPwaAppId(winProps.relaunchCommand);
        if (!pwaId.empty()) {
            effectiveAumid = L"pwa:" + pwaId;
        }
    }
    const std::wstring aumidLower = AppResolver::NormalizeLower(effectiveAumid);

    std::wstring key;
    if (!isPwa && !meta.exeLower.empty() &&
        (isBrowserExe || AppResolver::UseDesktopPath(meta.exeLower, aumidLower))) {
        // 普通 Edge / Chrome（含多 Profile 窗口）统一归并到主浏览器 exe 键，彻底根治重复图标！
        key = L"exe:" + meta.exeLower;
    } else if (!aumidLower.empty()) {
        key = L"aumid:" + aumidLower;
    } else if (!meta.exeLower.empty()) {
        key = L"exe:" + meta.exeLower;
    } else {
        key = L"pid:" + std::to_wstring(pid);
    }

    auto it = ctx->indexByKey.find(key);
    size_t idx = 0;
    if (it == ctx->indexByKey.end()) {
        idx = ctx->apps.size();
        ctx->indexByKey.emplace(key, idx);

        TrackedApp app;
        app.key = key;
        app.exePath = meta.exePath;
        app.exePathLower = meta.exeLower;
        app.aumid = (isBrowserExe && !isPwa) ? L"" : effectiveAumid;
        app.aumidLower = (isBrowserExe && !isPwa) ? L"" : aumidLower;
        app.isBrowserPwa = (isBrowserExe && isPwa);
        if (app.isBrowserPwa) {
            app.relaunchCommand = winProps.relaunchCommand;
            app.relaunchIconResource = winProps.relaunchIcon;
        }
        // 仅真 PWA 优先采用 RelaunchDisplayNameResource（非 @ 资源路径时）再回退窗口标题；普通浏览器始终用浏览器友好名；
        // 英雄联盟双窗口（主页大厅 + 对局游戏窗）清晰标注中文角色，彻底消除识别混淆！
        if (isLolGameWin) {
            app.displayName = L"英雄联盟 · 游戏窗口";
        } else if (isLolClientWin) {
            app.displayName = L"英雄联盟 · 主页";
        } else if (app.isBrowserPwa && !winProps.relaunchDisplayName.empty() && winProps.relaunchDisplayName[0] != L'@') {
            app.displayName = winProps.relaunchDisplayName;
        } else {
            app.displayName = (!isPwa && !meta.exePath.empty()) ? AppResolver::FriendlyNameForPath(meta.exePath) : title;
        }
        if (app.displayName.empty()) app.displayName = title;
        ctx->apps.push_back(std::move(app));
    } else {
        idx = it->second;
    }

    auto& app = ctx->apps[idx];
    TrackedWindow win;
    win.hwnd = hwnd;
    win.pid = pid;
    win.host = host;
    win.contentWindow = contentWindow;
    if (!meta.displayOnly) win.exePathLower = meta.exeLower;
    if (!isBrowserExe || isPwa) win.aumidLower = aumidLower;
    win.title = std::move(title);
    win.minimized = IsIconic(hwnd) != FALSE;
    win.foreground = (hwnd == ctx->foreground);
    if (win.minimized) {
        WINDOWPLACEMENT wpMon{sizeof(wpMon)};
        if (GetWindowPlacement(hwnd, &wpMon) && (wpMon.rcNormalPosition.right > wpMon.rcNormalPosition.left)) {
            RECT normalScreen = wpMon.rcNormalPosition;
            if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
                if (HMONITOR pm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                    MONITORINFO pmi{sizeof(pmi)};
                    if (GetMonitorInfoW(pm, &pmi)) {
                        OffsetRect(&normalScreen, pmi.rcWork.left - pmi.rcMonitor.left,
                                   pmi.rcWork.top - pmi.rcMonitor.top);
                    }
                }
            }
            win.monitor = MonitorFromRect(&normalScreen, MONITOR_DEFAULTTONEAREST);
        }
    }
    if (!win.monitor) {
        win.monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    }
    app.windows.push_back(std::move(win));

    if (std::find(app.pids.begin(), app.pids.end(), pid) == app.pids.end()) {
        app.pids.push_back(pid);
    }
    return TRUE;
}

}  // namespace

bool TrackedWindow::IsCurrent() const {
    const auto expected = host;
    const HWND window = hwnd;
    const DWORD content = pid;
    const auto expectedChild = contentWindow;
    if (!activation_policy::Same(expected, Launcher::CurrentWindowKey(window))) return false;
    if (content == expected.pid && !expectedChild) return true;
    // An iconic UWP frame may temporarily lose its child. Recheck the host
    // after enumeration as well; a replacement must not inherit the click.
    const bool iconic = IsIconic(window) != FALSE;
    const auto child = FindRealUwpChildWindow(window, expected.pid, iconic);
    const bool live = child && child.pid == content &&
                      (!expectedChild || activation_policy::Same(child, expectedChild));
    return (live || (iconic && !child)) &&
           activation_policy::Same(expected, Launcher::CurrentWindowKey(window));
}

WindowTracker::~WindowTracker() {
    Stop();
}

void WindowTracker::Start(HWND notifyHwnd, UINT notifyMsg) {
    Stop();
    m_notifyHwnd = notifyHwnd;
    Launcher::SetActivationOwner(notifyHwnd);
    m_notifyMsg = notifyMsg;
    m_registeredMs = GetTickCount64();
    s_instance = this;

    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    m_hookSystem = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                   &WindowTracker::WinEventProc, 0, 0, flags);
    // 精确订阅 CREATE..HIDE (0x8000..0x8003) 与 NAMECHANGE (0x800C)，跳过 LOCATIONCHANGE (0x800B) 高频风暴！
    m_hookObject = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, nullptr,
                                   &WindowTracker::WinEventProc, 0, 0, flags);
    m_hookName = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, nullptr,
                                 &WindowTracker::WinEventProc, 0, 0, flags);
    m_hookCloak = SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr,
                                  &WindowTracker::WinEventProc, 0, 0, flags);
    Refresh();
}

void WindowTracker::Stop() {
    ++m_scanSerial;
    if (s_instance == this) {
        s_instance = nullptr;
        Launcher::SetActivationOwner(nullptr);
    }
    m_notifyHwnd = nullptr;
    m_notifyMsg = 0;
    m_dirtyTicket = 0;
    m_registeredMs = 0;
    m_dirtyPosted.store(false);
    m_lastMinimizeTicket = 0;
    for (auto& entry : m_pending) entry = {};
    m_foreground = {};
    m_lastTrackedActive = {};
    m_apps.clear();
    if (m_hookSystem) {
        UnhookWinEvent(m_hookSystem);
        m_hookSystem = nullptr;
    }
    if (m_hookObject) {
        UnhookWinEvent(m_hookObject);
        m_hookObject = nullptr;
    }
    if (m_hookName) {
        UnhookWinEvent(m_hookName);
        m_hookName = nullptr;
    }
    if (m_hookCloak) {
        UnhookWinEvent(m_hookCloak);
        m_hookCloak = nullptr;
    }
}

void CALLBACK WindowTracker::WinEventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                                          LONG idChild, DWORD, DWORD eventTime) {
    if (!s_instance || !hwnd || !hook) return;
    // Unhooking does not retract events that are already queued.
    const auto expectedHook = event < EVENT_OBJECT_CREATE ? s_instance->m_hookSystem :
                              event == EVENT_OBJECT_NAMECHANGE ? s_instance->m_hookName :
                              event == EVENT_OBJECT_CLOAKED || event == EVENT_OBJECT_UNCLOAKED ?
                                  s_instance->m_hookCloak : s_instance->m_hookObject;
    if (hook != expectedHook) return;
    // Hook handles can be reused. Reject a demonstrably pre-registration
    // timestamp, including across a DWORD clock wrap. Never compare raw ticks.
    if (eventTime) {
        const auto now = GetTickCount64();
        const DWORD age = static_cast<DWORD>(now) - eventTime;
        if (age < 0x80000000u && now >= s_instance->m_registeredMs &&
            age > now - s_instance->m_registeredMs) return;
    }

    static const DWORD s_selfPid = GetCurrentProcessId();
    if (event == EVENT_SYSTEM_MINIMIZESTART) {
        if (idObject == OBJID_WINDOW && idChild == CHILDID_SELF) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == s_selfPid) return;
            s_instance->QueueWindowEvent(1, hwnd);
            s_instance->SignalDirty();
        }
        return;
    }

    if (event == EVENT_SYSTEM_MINIMIZEEND) {
        s_instance->CancelPendingMinimize(hwnd);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == s_selfPid) return;
        s_instance->SignalDirty();
        return;
    }

    if (event == EVENT_SYSTEM_FOREGROUND) {
        if (idObject == OBJID_WINDOW && idChild == CHILDID_SELF && s_instance->m_notifyHwnd) {
            s_instance->QueueWindowEvent(3, hwnd);
        }
        s_instance->SignalDirty();
        return;
    }

    if (event >= EVENT_OBJECT_CREATE) {
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
        if (event != EVENT_OBJECT_CREATE && event != EVENT_OBJECT_DESTROY &&
            event != EVENT_OBJECT_SHOW && event != EVENT_OBJECT_HIDE &&
            event != EVENT_OBJECT_NAMECHANGE && event != EVENT_OBJECT_CLOAKED &&
            event != EVENT_OBJECT_UNCLOAKED) {
            return;
        }
        // 高频 WinEvent 风暴拦截：立即丢弃 MacDock 自身窗口、所有 WS_CHILD 子控件（浏览器/Electron 内部控件）
        // 以及不可见/工具窗的标题变动；对顶层应用标题变动 (NAMECHANGE) 做 350ms 节流，彻底根治空载高 CPU 与动画期重型刷新风暴！
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        // WINEVENT_SKIPOWNPROCESS already excludes events originating here.
        // The handle may belong to a different PID by the time destroy arrives.
        if (event == EVENT_OBJECT_DESTROY) Launcher::InvalidateWindow(hwnd);
        if (pid == s_selfPid) return;
        if (event != EVENT_OBJECT_DESTROY) {
            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            if ((style & WS_CHILD) != 0) return;
            if (event == EVENT_OBJECT_NAMECHANGE) {
                if (!IsWindowVisible(hwnd)) return;
                const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                if ((ex & WS_EX_TOOLWINDOW) != 0 && (ex & WS_EX_APPWINDOW) == 0) return;
                static std::atomic<ULONGLONG> s_lastNameChangePostMs{0};
                const ULONGLONG nowMs = GetTickCount64();
                ULONGLONG prevMs = s_lastNameChangePostMs.load(std::memory_order_relaxed);
                if (nowMs >= prevMs && (nowMs - prevMs) < 350ULL) {
                    return;
                }
                s_lastNameChangePostMs.store(nowMs, std::memory_order_relaxed);
            }
        }
    } else if (event != EVENT_SYSTEM_MOVESIZEEND) {
        return;
    }

    s_instance->SignalDirty();
}

bool WindowTracker::CanNotify() const {
    DWORD owner = 0;
    return m_notifyHwnd && m_notifyMsg &&
           GetWindowThreadProcessId(m_notifyHwnd, &owner) && owner == GetCurrentProcessId();
}

void WindowTracker::SignalDirty() {
    if (m_dirtyPosted.load() || !CanNotify()) return;
    bool expected = false;
    if (!m_dirtyPosted.compare_exchange_strong(expected, true)) return;
    static std::atomic<UINT_PTR> serial{0};
    m_dirtyTicket = ++serial;
    if (!m_dirtyTicket) m_dirtyTicket = ++serial;
    if (!PostMessageW(m_notifyHwnd, m_notifyMsg, 0, static_cast<LPARAM>(m_dirtyTicket))) {
        // A full queue must not disable all further notifications.
        m_dirtyTicket = 0;
        m_dirtyPosted.store(false);
    }
}

void WindowTracker::ScheduleRefresh(LPARAM value, UINT_PTR timer, UINT delay) {
    if (!value || static_cast<UINT_PTR>(value) != m_dirtyTicket) return;
    m_dirtyTicket = 0;
    if (!CanNotify() || !SetTimer(m_notifyHwnd, timer, delay, nullptr))
        m_dirtyPosted.store(false);
}

void WindowTracker::CancelPendingMinimize(HWND hwnd) {
    for (auto& e : m_pending) {
        if (e.kind != 1 || e.target.hwnd != hwnd) continue;
        if (e.ticket == m_lastMinimizeTicket) m_lastMinimizeTicket = 0;
        e = {};
    }
}

void WindowTracker::QueueWindowEvent(WPARAM kind, HWND hwnd) {
    if (!CanNotify()) return;
    const auto host = Launcher::CurrentWindowKey(hwnd);
    if (!host || host.pid == GetCurrentProcessId()) return;
    TrackedWindow target;
    target.hwnd = hwnd;
    target.host = host;
    target.pid = host.pid;
    // Keep the last known UWP content identity without enumerating children
    // from the hook. No COM or cross-thread window messaging in this path.
    for (const auto& app : m_apps) {
        for (const auto& win : app.windows) {
            if (win.hwnd != hwnd) continue;
            if (!activation_policy::Same(win.host, host)) return;
            target.pid = win.pid;
            target.contentWindow = win.contentWindow;
        }
    }
    if (kind == 1) {
        CancelPendingMinimize(hwnd);
    } else {
        // Only the latest foreground transition can still be authoritative.
        for (auto& e : m_pending) if (e.kind == 3) e = {};
    }
    static std::atomic<UINT_PTR> serial{0};
    auto ticket = ++serial;
    if (!ticket) ticket = ++serial;
    auto& entry = m_pending[ticket % m_pending.size()];
    if (entry.ticket == m_lastMinimizeTicket) m_lastMinimizeTicket = 0;
    entry = {ticket, kind, std::move(target)};
    if (kind == 1) m_lastMinimizeTicket = ticket;
    // Minimize has a periodic synchronization fallback, even if posting fails.
    if (!PostMessageW(m_notifyHwnd, m_notifyMsg, kind, static_cast<LPARAM>(ticket)) && kind != 1)
        entry = {};
}

HWND WindowTracker::TakeWindowEvent(WPARAM kind, LPARAM value) {
    const auto ticket = static_cast<UINT_PTR>(value);
    if (!ticket) return nullptr;
    auto& entry = m_pending[ticket % m_pending.size()];
    if (entry.ticket != ticket || entry.kind != kind) return nullptr;
    auto target = std::move(entry.target);
    entry = {};
    if (ticket == m_lastMinimizeTicket) m_lastMinimizeTicket = 0;
    if (!target.IsCurrent() || (kind == 3 && GetForegroundWindow() != target.hwnd)) return nullptr;
    return target.hwnd;
}

void WindowTracker::Refresh() {
    const auto scan = ++m_scanSerial;
    m_dirtyTicket = 0;
    m_dirtyPosted.store(false);
    const DWORD selfPid = GetCurrentProcessId();
    const HWND observed = GetForegroundWindow();
    const auto observedHost = Launcher::CurrentWindowKey(observed);
    const bool menu = observedHost && observedHost.pid == selfPid;
    const auto previous = m_lastTrackedActive;
    HWND rawFg = observed;
    if (menu) {
        // A Dock menu may cover the real foreground. Do not transfer the old
        // app's role to an unrelated window reusing that handle.
        rawFg = previous.hwnd && IsWindowVisible(previous.hwnd) && !IsIconic(previous.hwnd) &&
                previous.IsCurrent() ? previous.hwnd : nullptr;
    }

    EnumContext ctx;
    ctx.selfPid = selfPid;
    ctx.foreground = rawFg;
    EnumWindows(&EnumTopWindowProc, reinterpret_cast<LPARAM>(&ctx));

    // 反作弊路径补全：当 Tencent ACE / Riot Vanguard 剥离句柄导致 League of Legends.exe 仅拿到裸文件名时，
    // 利用同机存活的英雄联盟主页客户端路径推导出 ...\Game\League of Legends.exe 完整路径，保证图标与启动匹配 100% 完整！
    std::wstring lolClientExePath;
    for (const auto& a : ctx.apps) {
        if (game_logic::IsLolClientExecutable(a.exePath) && a.exePath.find_first_of(L"\\/") != std::wstring::npos) {
            lolClientExePath = a.exePath;
            break;
        }
    }
    if (!lolClientExePath.empty()) {
        for (auto& a : ctx.apps) {
            if (game_logic::IsLolGameExecutable(a.exePath) && a.exePath.find_first_of(L"\\/") == std::wstring::npos) {
                for (const auto& cand : game_logic::BuildSiblingLolGameExeCandidates(lolClientExePath)) {
                    if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        a.exePath = cand;
                        a.exePathLower = AppResolver::NormalizeLower(cand);
                        break;
                    }
                }
            }
        }
    }

    // A shell query can pump messages, including a nested Refresh or Stop.
    // Only the last scan may publish snapshots or authoritative foreground.
    if (scan != m_scanSerial) return;
    TrackedWindow verified;
    const auto expected = menu ? previous.host : observedHost;
    for (auto& app : ctx.apps) {
        for (auto& win : app.windows) {
            if (!win.foreground) continue;
            const bool sameContent = (!previous.contentWindow && !win.contentWindow) ||
                                     activation_policy::Same(previous.contentWindow, win.contentWindow);
            win.foreground = !win.minimized && activation_policy::Same(expected, win.host) &&
                             (!menu || (previous.pid == win.pid && sameContent)) && win.IsCurrent() &&
                             GetForegroundWindow() == observed &&
                             activation_policy::Same(observedHost, Launcher::CurrentWindowKey(observed));
            if (win.foreground) {
                verified.hwnd = win.hwnd;
                verified.host = win.host;
                verified.pid = win.pid;
                verified.contentWindow = win.contentWindow;
            }
        }
    }
    if (scan != m_scanSerial) return;
    m_apps = std::move(ctx.apps);
    m_foreground = verified;
    if (verified.hwnd) m_lastTrackedActive = verified;
}

HWND WindowTracker::ForegroundWindow() const {
    const auto target = m_foreground;
    if (!target.hwnd || !IsWindowVisible(target.hwnd) ||
        IsIconic(target.hwnd) || !target.IsCurrent()) return nullptr;
    const HWND fg = GetForegroundWindow();
    return fg == target.hwnd || Launcher::CurrentWindowKey(fg).pid == GetCurrentProcessId()
               ? target.hwnd : nullptr;
}

HWND WindowTracker::LastMinimizedOrActiveWindow() const {
    if (HWND fg = ForegroundWindow()) return fg;
    if (const auto ticket = m_lastMinimizeTicket) {
        const auto& entry = m_pending[ticket % m_pending.size()];
        if (entry.ticket == ticket && entry.kind == 1) {
            const auto target = entry.target;
            if (IsIconic(target.hwnd) && target.IsCurrent()) return target.hwnd;
        }
    }
    const auto previous = m_lastTrackedActive;
    if (previous.hwnd && previous.IsCurrent()) return previous.hwnd;
    for (const auto& app : m_apps) {
        for (const auto& w : app.windows) {
            if (w.minimized && w.hwnd && IsIconic(w.hwnd) && w.IsCurrent()) return w.hwnd;
        }
    }
    return nullptr;
}

std::wstring WindowTracker::ForegroundAppName() const {
    if (ForegroundWindow()) {
        for (const auto& app : m_apps) {
            if (app.HasForeground()) return app.displayName;
        }
    }
    return L"桌面";
}

HWND WindowTracker::TakeLastMinimizedHwnd() {
    return TakeWindowEvent(1, static_cast<LPARAM>(m_lastMinimizeTicket));
}

void WindowTracker::ReleaseThreadComCache() {
    g_tlsVdm = nullptr;
}
