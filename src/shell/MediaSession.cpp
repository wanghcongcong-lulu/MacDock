#include "pch.h"
#include "core/FixtureBoundary.h"

#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>

#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/IconExtractor.h"
#include "shell/Launcher.h"
#include "shell/MediaSession.h"
#include "shell/MediaSessionLogic.h"
#include <system_error>
#include "shell/SystemAudio.h"
#include "shell/TrayBridge.h"

namespace {

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

struct ScopedWinRtApartment {
    bool initialized = false;
    explicit ScopedWinRtApartment(winrt::apartment_type type = winrt::apartment_type::multi_threaded) {
        try {
            winrt::init_apartment(type);
            initialized = true;
        } catch (...) {
            initialized = false;
        }
    }
    ~ScopedWinRtApartment() {
        if (initialized) {
            try {
                winrt::uninit_apartment();
            } catch (...) {
            }
        }
    }
    ScopedWinRtApartment(const ScopedWinRtApartment&) = delete;
    ScopedWinRtApartment& operator=(const ScopedWinRtApartment&) = delete;
};

IconBitmap DecodeBytesWithWic(const uint8_t* data, size_t size) {
    if (!data || size == 0) return {};
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(wic.put()))) ||
        !wic) {
        return {};
    }
    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())) || !stream) return {};
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size)))) return {};

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                            decoder.put())) ||
        !decoder) {
        return {};
    }
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())) || !frame) return {};

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return {};

    winrt::com_ptr<IWICBitmapSource> src = frame;
    constexpr UINT kMaxAlbumArtDim = 256;
    if (w > kMaxAlbumArtDim || h > kMaxAlbumArtDim) {
        const double sc = static_cast<double>(kMaxAlbumArtDim) / static_cast<double>(std::max(w, h));
        const UINT dstW = std::max<UINT>(1, static_cast<UINT>(std::lround(w * sc)));
        const UINT dstH = std::max<UINT>(1, static_cast<UINT>(std::lround(h * sc)));
        winrt::com_ptr<IWICBitmapScaler> scaler;
        // Do not fall through to a full-size allocation if scaling failed.
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) || !scaler ||
            FAILED(scaler->Initialize(frame.get(), dstW, dstH, WICBitmapInterpolationModeHighQualityCubic))) {
            return {};
        }
        src = scaler;
        w = dstW;
        h = dstH;
    }

    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(converter.put())) || !converter) return {};
    if (FAILED(converter->Initialize(src.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return {};
    }

    IconBitmap bmp;
    bmp.width = static_cast<int>(w);
    bmp.height = static_cast<int>(h);
    bmp.bgra.resize(static_cast<size_t>(w) * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(bmp.bgra.size()), bmp.bgra.data()))) {
        return {};
    }
    return bmp;
}

IconBitmap ReadThumbnailBitmap(const wss::IRandomAccessStreamReference& thumbRef,
                               const media_stop::Event& stop) {
    if (!thumbRef || stop.IsSet()) return {};
    try {
        const auto stream = media_stop::Await(stop, [&] { return thumbRef.OpenReadAsync(); });
        if (!stream || stop.IsSet()) return {};
        const uint64_t sz = stream.Size();
        if (sz == 0 || sz > 8 * 1024 * 1024 || stop.IsSet()) return {};
        wss::Buffer buf(static_cast<uint32_t>(sz));
        const auto readBuf = media_stop::Await(stop, [&] {
            return stream.ReadAsync(buf, static_cast<uint32_t>(sz), wss::InputStreamOptions::None);
        });
        if (stop.IsSet()) return {};
        const uint32_t len = readBuf.Length();
        if (len == 0 || stop.IsSet()) return {};
        return DecodeBytesWithWic(readBuf.data(), len);
    } catch (...) {
        return {};
    }
}

std::wstring CleanSourceAppName(const std::wstring& appId) {
    return universal_lyrics::FriendlyPlayerName(appId);
}

bool IsDedicatedMusicAudioOutputActive() {
    winrt::com_ptr<IMMDeviceEnumerator> devEnum;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(devEnum.put()))) ||
        !devEnum) {
        return false;
    }

    // 仅枚举专业音乐软件进程的独立音频会话峰值，彻底杜绝抖音/微信视频号/浏览器视频声音误触播放状态
    auto checkDeviceMusicSessions = [](IMMDevice* dev) -> bool {
        if (!dev) return false;
        winrt::com_ptr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr,
                                 reinterpret_cast<void**>(mgr.put()))) ||
            !mgr) {
            return false;
        }
        winrt::com_ptr<IAudioSessionEnumerator> sEnum;
        if (FAILED(mgr->GetSessionEnumerator(sEnum.put())) || !sEnum) return false;
        int count = 0;
        sEnum->GetCount(&count);
        for (int i = 0; i < count; ++i) {
            winrt::com_ptr<IAudioSessionControl> ctrl;
            if (FAILED(sEnum->GetSession(i, ctrl.put())) || !ctrl) continue;
            AudioSessionState state = AudioSessionStateInactive;
            if (FAILED(ctrl->GetState(&state)) || state != AudioSessionStateActive) continue;
            winrt::com_ptr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2), ctrl2.put_void())) || !ctrl2) continue;
            DWORD pid = 0;
            if (FAILED(ctrl2->GetProcessId(&pid)) || pid <= 4) continue;
            winrt::com_ptr<IAudioMeterInformation> smeter;
            if (FAILED(ctrl->QueryInterface(__uuidof(IAudioMeterInformation), smeter.put_void())) || !smeter) continue;
            float peak = 0.0f;
            if (FAILED(smeter->GetPeakValue(&peak)) || peak <= 0.004f) continue;

            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t pbuf[MAX_PATH * 2]{};
                DWORD plen = ARRAYSIZE(pbuf);
                const bool ok = (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) != FALSE) && plen > 0;
                CloseHandle(hp);
                if (ok && universal_lyrics::ClassifyMediaAppPriority(std::wstring(pbuf, plen)) > 0) {
                    return true;
                }
            }
        }
        return false;
    };

    winrt::com_ptr<IMMDevice> mmDev;
    if (SUCCEEDED(devEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, mmDev.put())) &&
        checkDeviceMusicSessions(mmDev.get())) {
        return true;
    }
    winrt::com_ptr<IMMDevice> conDev;
    if (SUCCEEDED(devEnum->GetDefaultAudioEndpoint(eRender, eConsole, conDev.put())) &&
        checkDeviceMusicSessions(conDev.get())) {
        return true;
    }

    winrt::com_ptr<IMMDeviceCollection> col;
    if (SUCCEEDED(devEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put())) && col) {
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count && i < 12; ++i) {
            winrt::com_ptr<IMMDevice> item;
            if (SUCCEEDED(col->Item(i, item.put())) && checkDeviceMusicSessions(item.get())) {
                return true;
            }
        }
    }
    return false;
}

// 查找指定进程名的运行中进程 EXE 完整路径与主窗口
bool FindRunningMusicExe(const std::vector<std::wstring>& exeNamesLower, std::wstring& outExePath,
                         HWND& outHwnd) {
    outExePath.clear();
    outHwnd = nullptr;

    std::unordered_map<DWORD, std::wstring> matchedPids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                const std::wstring procLower = AppResolver::NormalizeLower(pe.szExeFile);
                for (const auto& want : exeNamesLower) {
                    if (procLower == want) {
                        std::wstring fullPath;
                        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                            wchar_t buf[MAX_PATH * 2]{};
                            DWORD sz = ARRAYSIZE(buf);
                            if (QueryFullProcessImageNameW(hp, 0, buf, &sz)) fullPath = buf;
                            CloseHandle(hp);
                        }
                        if (!fullPath.empty() && outExePath.empty()) outExePath = fullPath;
                        matchedPids.emplace(pe.th32ProcessID, fullPath);
                        break;
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    if (matchedPids.empty()) return false;

    struct FindCtx {
        const std::unordered_map<DWORD, std::wstring>* pids = nullptr;
        HWND bestVisible = nullptr;
        int bestScore = -10000;
    } ctx{&matchedPids, nullptr, -10000};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<FindCtx*>(lp);
            if (!IsWindowVisible(hwnd)) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (c->pids->find(pid) == c->pids->end()) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) return TRUE;
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
                return TRUE;
            }
            if (!IsIconic(hwnd)) {
                RECT rc{};
                if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 260 || (rc.bottom - rc.top) < 180) {
                    return TRUE;
                }
            }
            wchar_t cls[96]{};
            GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
            if (wcsncmp(cls, L"GDI+", 4) == 0 || wcscmp(cls, L"Chrome_WidgetWin_0") == 0 ||
                wcscmp(cls, L"Static") == 0 || wcscmp(cls, L"SysShadow") == 0) {
                return TRUE;
            }
            wchar_t title[160]{};
            InternalGetWindowText(hwnd, title, ARRAYSIZE(title));
            if (!title[0] || _wcsnicmp(title, L"GDI+ Window", 11) == 0) return TRUE;
            // 排除点 X 关主窗后仍残留在桌面的歌词浮窗、迷你条与阴影窗，避免误判为主窗口导致点击无反应！
            if (wcsstr(title, L"歌词") != nullptr || wcsstr(title, L"Lyric") != nullptr ||
                wcsstr(title, L"lyric") != nullptr || wcsstr(title, L"迷你") != nullptr ||
                wcsstr(title, L"Mini") != nullptr || wcsstr(title, L"浮窗") != nullptr ||
                wcsstr(title, L"悬浮") != nullptr || wcsstr(title, L"Shadow") != nullptr) {
                return TRUE;
            }
            int score = IsIconic(hwnd) ? 80 : 100;
            if (wcscmp(cls, L"OrpheusBrowserHost") == 0 || wcscmp(cls, L"TXGuiFoundation") == 0 ||
                wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"ApplicationFrameWindow") == 0) {
                score += 60;
            }
            if (score > c->bestScore) {
                c->bestScore = score;
                c->bestVisible = hwnd;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    outHwnd = ctx.bestVisible;
    return !outExePath.empty() || outHwnd != nullptr;
}

bool IsAppleMusicInstalled(std::wstring& outLaunchTarget) {
    outLaunchTarget.clear();
    const std::wstring aliasExe = Str::ExpandEnv(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\AppleMusic.exe");
    if (GetFileAttributesW(aliasExe.c_str()) != INVALID_FILE_ATTRIBUTES) {
        outLaunchTarget = L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App";
        return true;
    }
    const std::wstring resolved =
        AppResolver::ResolveAppsFolderExePath(L"AppleInc.AppleMusicWin_nzyj5cx40ttqa!App");
    if (!resolved.empty()) {
        outLaunchTarget = L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App";
        return true;
    }
    return false;
}

std::wstring FindInstalledMusicAppPath() {
    // 1. 先检查注册表 NotifyIconSettings 历史路径（能精准命中安装在 D:\ / E:\ 自定义盘的网易云/QQ音乐等）
    static const wchar_t* kKnownExes[] = {L"cloudmusic.exe", L"qqmusic.exe", L"sodamusic.exe",
                                          L"kugou.exe",      L"kwmusic.exe", L"spotify.exe",
                                          L"applemusic.exe", L"lx-music-desktop.exe"};
    HKEY hNotify = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hNotify) ==
        ERROR_SUCCESS) {
        wchar_t subName[128]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD subLen = ARRAYSIZE(subName);
            const LONG enumRes =
                RegEnumKeyExW(hNotify, idx, subName, &subLen, nullptr, nullptr, nullptr, nullptr);
            if (enumRes == ERROR_NO_MORE_ITEMS) break;
            if (enumRes != ERROR_SUCCESS) continue;
            HKEY sub = nullptr;
            if (RegOpenKeyExW(hNotify, subName, 0, KEY_READ, &sub) == ERROR_SUCCESS) {
                wchar_t exeBuf[MAX_PATH * 2]{};
                DWORD cb = sizeof(exeBuf) - sizeof(wchar_t);
                DWORD type = 0;
                if (RegQueryValueExW(sub, L"ExecutablePath", nullptr, &type,
                                     reinterpret_cast<BYTE*>(exeBuf), &cb) == ERROR_SUCCESS &&
                    (type == REG_SZ || type == REG_EXPAND_SZ)) {
                    const size_t chars = std::min<size_t>(cb / sizeof(wchar_t), ARRAYSIZE(exeBuf) - 1);
                    exeBuf[chars] = L'\0';
                    if (exeBuf[0]) {
                        std::wstring p = exeBuf;
                        p = Str::ExpandEnv(p);
                        const std::wstring lower = AppResolver::NormalizeLower(p);
                        for (const wchar_t* kw : kKnownExes) {
                            if (lower.find(kw) != std::wstring::npos &&
                                GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                RegCloseKey(sub);
                                RegCloseKey(hNotify);
                                return p;
                            }
                        }
                    }
                }
                RegCloseKey(sub);
            }
        }
        RegCloseKey(hNotify);
    }

    // 2. 检查常见安装路径（含 Windows 商店 MSIX 版 Apple Music）与开始菜单快捷方式
    std::wstring appleMusicTarget;
    const bool hasAppleMusic = IsAppleMusicInstalled(appleMusicTarget);

    const std::vector<std::wstring> candidates = {
        L"%ProgramFiles(x86)%\\Netease\\CloudMusic\\cloudmusic.exe",
        L"%ProgramFiles%\\Netease\\CloudMusic\\cloudmusic.exe",
        L"%LOCALAPPDATA%\\Netease\\CloudMusic\\cloudmusic.exe",
        L"D:\\CloudMusic\\cloudmusic.exe",
        L"D:\\Program Files (x86)\\Netease\\CloudMusic\\cloudmusic.exe",
        L"%ProgramFiles(x86)%\\Tencent\\QQMusic\\QQMusic.exe",
        L"%APPDATA%\\Spotify\\Spotify.exe",
        L"%ProgramFiles%\\iTunes\\iTunes.exe",
    };
    for (const auto& c : candidates) {
        const std::wstring exp = Str::ExpandEnv(c);
        if (GetFileAttributesW(exp.c_str()) != INVALID_FILE_ATTRIBUTES) return exp;
    }
    if (hasAppleMusic) return appleMusicTarget;

    for (REFKNOWNFOLDERID fid : {FOLDERID_CommonPrograms, FOLDERID_Programs}) {
        const std::wstring dir = Str::KnownFolder(fid);
        if (dir.empty()) continue;
        std::error_code ec;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 std::filesystem::path(dir), std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::wstring stem = AppResolver::NormalizeLower(entry.path().stem().wstring());
            if (stem.find(L"网易云音乐") != std::wstring::npos || stem.find(L"qq音乐") != std::wstring::npos ||
                stem.find(L"apple music") != std::wstring::npos || stem.find(L"酷狗") != std::wstring::npos ||
                stem.find(L"汽水音乐") != std::wstring::npos || stem.find(L"spotify") != std::wstring::npos) {
                return entry.path().wstring();
            }
        }
    }
    return {};
}

}  // namespace

std::vector<LyricLine> MediaSession::ParseLrc(const std::wstring& lrcText) {
    const auto uLines = universal_lyrics::ParseSyncedLrc(lrcText);
    std::vector<LyricLine> out;
    out.reserve(uLines.size());
    for (const auto& l : uLines) {
        out.push_back({l.timeSec, l.text});
    }
    return out;
}

void MediaSession::PickLyricAt(const std::vector<LyricLine>& lines, double posSec, std::wstring& outCurrent,
                               std::wstring& outNext) {
    std::vector<universal_lyrics::SyncedLyricLine> uLines;
    uLines.reserve(lines.size());
    for (const auto& l : lines) {
        uLines.push_back({l.timeSec, l.text});
    }
    universal_lyrics::PickSyncedLyricAt(uLines, posSec, outCurrent, outNext);
}

MediaSession::MediaSession() {
#ifdef MACDOCK_INTERNAL_VERIFY
    ++s_defaultStarts;
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0)) return;
#endif
#if defined(MACDOCK_TEST_SOURCE_ROOT) || defined(MACDOCK_INTERNAL_VERIFY)
    return; // Probes and parser tests must never start SMTC or lyrics workers.
#else
    m_state = std::make_shared<SharedState>();
    m_state->wake = std::make_shared<WakeEventHolder>();
    auto state = m_state;
    m_workerThread = std::thread([state]() { PersistentWorkerMain(state); });
#endif
}

MediaSession::~MediaSession() {
    if (m_state) {
        m_state->shuttingDown.store(true, std::memory_order_release);
        m_state->stop.Signal();
        if (m_state->wake) m_state->wake->Signal();
    }
    if (m_workerThread.joinable()) {
        if (std::this_thread::get_id() == m_workerThread.get_id()) {
            m_workerThread.detach();
        } else {
            m_workerThread.join();
        }
    }
    // P0-5：wake 由 std::shared_ptr<WakeEventHolder> 引用计数托管并在最终析构时加锁关闭句柄，彻底消除析构期句柄 UAF！
}

void MediaSession::RequestRefresh(bool forceImmediate) {
    if (!m_state || m_state->shuttingDown.load(std::memory_order_acquire)) return;
    if (forceImmediate) {
        m_state->forceRefresh.store(true, std::memory_order_release);
        m_state->smtcPlaybackDirty.store(true, std::memory_order_release);
        m_state->smtcPropsDirty.store(true, std::memory_order_release);
        if (m_state->wake) m_state->wake->Signal();
        return;
    }
    // 节流保护：Dock 260ms 后台心跳不再触发频繁跨进程 NPSMSvc 轮询；常驻线程已由 WinRT 事件驱动 + 低频校准自运转！
    const uint64_t nowMs = GetTickCount64();
    uint64_t prevMs = m_state->lastWakeRequestMs.load(std::memory_order_acquire);
    constexpr uint64_t kMinWakeGapMs = 1200ULL;
    if ((prevMs == 0 || nowMs < prevMs || nowMs - prevMs >= kMinWakeGapMs) &&
        m_state->lastWakeRequestMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel)) {
        if (m_state->wake) m_state->wake->Signal();
    }
}

void MediaSession::FetchLyricsWorker(const std::shared_ptr<SharedState>& state, std::wstring trackKey,
                                     std::wstring title, std::wstring artist, std::wstring sourceApp,
                                     double durationSec, uint64_t trackRevision) {
    ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
    std::vector<LyricLine> parsed;
    double matchedDurSec = 0.0;
    try {
        if (!state->shuttingDown.load(std::memory_order_acquire)) {
            const auto lines =
                universal_lyrics::FetchSyncedLyricsUniversal(title, artist, sourceApp, durationSec, &matchedDurSec);
            parsed.reserve(lines.size());
            for (const auto& l : lines) parsed.push_back({l.timeSec, l.text});
        }
    } catch (...) {
        // A failed lookup completes only the corresponding track, never its successor.
        parsed.clear();
        matchedDurSec = 0.0;
    }
    bool stale = false;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        const bool stopping = state->shuttingDown.load(std::memory_order_acquire);
        if (media_session_logic::MayPublishLyrics(stopping, state->lastTrackKey, trackKey,
                                                  state->trackRevision, trackRevision)) {
            state->fetchedTrackKey = std::move(trackKey);
            state->lyrics = std::move(parsed);
            state->snapshot.hasSyncedLyrics = !state->lyrics.empty();
            state->snapshot.lyricsLoading = false;
            state->snapshot.lyricsChecked = true;
            if (matchedDurSec > 1.0) {
                state->fallbackLyricsDurationSec = matchedDurSec;
                if (state->snapshot.durationSec <= 1.0) state->snapshot.durationSec = matchedDurSec;
            }
        } else {
            stale = !stopping && !state->lastTrackKey.empty();
        }
        state->fetchingLyrics.store(false, std::memory_order_release);
    }
    if (stale) {
        state->smtcPlaybackDirty.store(true, std::memory_order_release);
        if (state->wake) state->wake->Signal();
    }
}

void MediaSession::PersistentWorkerMain(const std::shared_ptr<SharedState>& state) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return;
#else
    ScopedWinRtApartment winrtGuard(winrt::apartment_type::multi_threaded);
    std::weak_ptr<SharedState> weakState = state;
    const auto stopping = [&] { return state->shuttingDown.load(std::memory_order_acquire); };

    wmc::GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    winrt::event_token tokSessions{};
    winrt::event_token tokCurrent{};
    bool sessionsBound = false;
    bool currentBound = false;

    wmc::GlobalSystemMediaTransportControlsSession boundSession{nullptr};
    std::wstring boundSessionAppId;
    winrt::event_token tokPlayback{};
    winrt::event_token tokProps{};
    bool playbackBound = false;
    bool propsBound = false;

    auto signalWakeThrottled = [](const std::shared_ptr<SharedState>& st, uint64_t minGapMs = 600ULL) {
        if (!st || !st->wake || st->shuttingDown.load(std::memory_order_acquire)) return;
        const uint64_t now = GetTickCount64();
        uint64_t prev = st->lastEventWakeMs.load(std::memory_order_acquire);
        if (prev != 0 && now >= prev && (now - prev < minGapMs)) return;
        if (st->lastEventWakeMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
            st->wake->Signal();
        }
    };

    // Acquisition and revocation are independent for every token. A partial
    // registration or a disconnected provider must not orphan the other event.
    auto unbindSession = [&]() {
        if (boundSession && playbackBound) {
            try { boundSession.PlaybackInfoChanged(tokPlayback); }
            catch (...) { state->smtcPlaybackDirty.store(true, std::memory_order_release); }
        }
        if (boundSession && propsBound) {
            try { boundSession.MediaPropertiesChanged(tokProps); }
            catch (...) { state->smtcPropsDirty.store(true, std::memory_order_release); }
        }
        playbackBound = propsBound = false;
        boundSession = nullptr;
        boundSessionAppId.clear();
    };

    auto unbindManager = [&]() {
        unbindSession();
        if (mgr && sessionsBound) {
            try { mgr.SessionsChanged(tokSessions); }
            catch (...) { state->smtcSessionsDirty.store(true, std::memory_order_release); }
        }
        if (mgr && currentBound) {
            try { mgr.CurrentSessionChanged(tokCurrent); }
            catch (...) { state->smtcSessionsDirty.store(true, std::memory_order_release); }
        }
        sessionsBound = currentBound = false;
        mgr = nullptr;
    };

    auto ensureManager = [&](uint64_t nowMs, uint64_t& lastRetryMs) {
        if (stopping() || mgr || (lastRetryMs != 0 && nowMs - lastRetryMs < 6000ULL)) return;
        lastRetryMs = nowMs;
        try {
            mgr = media_stop::Await(state->stop, [] {
                return wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
            });
            if (mgr && !stopping()) {
                tokSessions = mgr.SessionsChanged([weakState, signalWakeThrottled](auto const&, auto const&) {
                    if (auto st = weakState.lock(); st && !st->shuttingDown.load(std::memory_order_acquire)) {
                        st->smtcSessionsDirty.store(true, std::memory_order_release);
                        st->smtcPropsDirty.store(true, std::memory_order_release);
                        signalWakeThrottled(st, 500ULL);
                    }
                });
                sessionsBound = true;
                if (stopping()) return;
                tokCurrent = mgr.CurrentSessionChanged([weakState, signalWakeThrottled](auto const&, auto const&) {
                    if (auto st = weakState.lock(); st && !st->shuttingDown.load(std::memory_order_acquire)) {
                        st->smtcSessionsDirty.store(true, std::memory_order_release);
                        st->smtcPropsDirty.store(true, std::memory_order_release);
                        signalWakeThrottled(st, 500ULL);
                    }
                });
                currentBound = true;
            }
        } catch (...) {
            unbindManager();
        }
    };

    auto bindSessionEvents = [&](const wmc::GlobalSystemMediaTransportControlsSession& sess, const std::wstring& appId) {
        if (boundSession && boundSession == sess && boundSessionAppId == appId) return false;
        unbindSession();
        if (!sess || stopping()) return true;
        boundSession = sess;
        boundSessionAppId = appId;
        try {
            // 故意不订阅 TimelinePropertiesChanged：QQ 音乐等 32 位客户端高频推送进度会导致 NPSMSvc 疯狂跨进程 COM 回调拉满 CPU！
            // 歌词时间轴完全由本地 AdaptiveTimelineTracker 单调时钟平滑推进 + 低频校准即可。
            tokPlayback = boundSession.PlaybackInfoChanged([weakState, signalWakeThrottled](auto const&, auto const&) {
                if (auto st = weakState.lock(); st && !st->shuttingDown.load(std::memory_order_acquire)) {
                    st->smtcPlaybackDirty.store(true, std::memory_order_release);
                    signalWakeThrottled(st, 220ULL);
                }
            });
            playbackBound = true;
            if (stopping()) return true;
            tokProps = boundSession.MediaPropertiesChanged([weakState, signalWakeThrottled](auto const&, auto const&) {
                if (auto st = weakState.lock(); st && !st->shuttingDown.load(std::memory_order_acquire)) {
                    st->lastPropsEventTickMs.store(GetTickCount64(), std::memory_order_release);
                    st->smtcPropsDirty.store(true, std::memory_order_release);
                    signalWakeThrottled(st, 220ULL);
                }
            });
            propsBound = true;
        } catch (...) {
            // Keep the selected session and any acquired token. The regular
            // poll still updates metadata if one subscription is unavailable.
            state->smtcPropsDirty.store(true, std::memory_order_release);
        }
        return true;
    };

    uint64_t lastMgrRetryMs = 0;
    uint64_t lastPollMs = 0;
    uint64_t lastSessionReselectMs = 0;
    uint64_t lastPropsQueryMs = 0;
    uint64_t lastWinFallbackScanMs = 0;
    uint64_t pendingPostCmdRefreshAtMs = 0;
    uint64_t nextDelayedCoverRecheckAtMs = 0;
    int delayedCoverRechecksRemaining = 0;
    uint64_t currentArtContentHash = 0;
    uint64_t prevTrackArtContentHash = 0;
    std::wstring cachedSmtcTitle;
    std::wstring cachedSmtcArtist;
    std::wstring cachedSmtcRawAppId;
    std::wstring cachedSmtcSourceApp;
    std::wstring lastDesktopLyric;
    universal_lyrics::WindowTrackFallback cachedWinFallback{};

    auto computeArtPixelsHash = [](const IconBitmap& bmp) -> uint64_t {
        if (bmp.Empty()) return 0;
        uint64_t h = 14695981039346656037ULL;
        h = (h ^ static_cast<uint64_t>(bmp.width)) * 1099511628211ULL;
        h = (h ^ static_cast<uint64_t>(bmp.height)) * 1099511628211ULL;
        // A byte stride often sampled just the blue channel of every
        // 128th pixel. Decode is bounded to 256x256; cover all BGRA bytes.
        for (const auto value : bmp.bgra) {
            h = (h ^ static_cast<uint64_t>(value)) * 1099511628211ULL;
        }
        return (h == 0) ? 1ULL : h;
    };

    while (!state->shuttingDown.load(std::memory_order_acquire)) {
        const uint64_t nowMs = GetTickCount64();
        // P0-5：在唯一常驻 worker 线程串行排空播放控制命令队列（零 detached 线程、复用长生命周期 SMTC 会话）
        {
            std::deque<MediaControlCmd> cmds;
            {
                std::lock_guard<std::mutex> clk(state->cmdMutex);
                cmds.swap(state->pendingCmds);
            }
            if (!cmds.empty()) {
                ensureManager(nowMs, lastMgrRetryMs);
                for (MediaControlCmd cmd : cmds) {
                    if (state->shuttingDown.load(std::memory_order_acquire)) break;
                    bool handled = false;
                    bool submitted = false;
                    try {
                        wmc::GlobalSystemMediaTransportControlsSession sess = boundSession;
                        if (!sess && mgr) sess = universal_lyrics::SelectBestMediaSession(mgr);
                        if (stopping()) break;
                        if (sess) {
                            handled = media_stop::Await(state->stop, [&] {
                                auto task = cmd == MediaControlCmd::TogglePlayPause ? sess.TryTogglePlayPauseAsync()
                                    : (cmd == MediaControlCmd::NextTrack ? sess.TrySkipNextAsync()
                                                                         : sess.TrySkipPreviousAsync());
                                submitted = true;
                                return task;
                            });
                        }
                    } catch (...) {
                        // A timeout or unknown completion after submission is
                        // not proof of rejection. A key replay could undo it.
                        handled = submitted;
                    }
                    if (state->shuttingDown.load(std::memory_order_acquire)) break;
                if (!handled) {
                        if (cmd == MediaControlCmd::TogglePlayPause) {
                            SystemAudio::SendMediaPlayPause();
                        } else if (cmd == MediaControlCmd::NextTrack) {
                            SystemAudio::SendMediaNext();
                        } else {
                            SystemAudio::SendMediaPrev();
                        }
                    }
                    if (cmd == MediaControlCmd::TogglePlayPause) {
                        state->smtcPlaybackDirty.store(true, std::memory_order_release);
                        pendingPostCmdRefreshAtMs = GetTickCount64() + 120ULL;
                    } else {
                        state->smtcPropsDirty.store(true, std::memory_order_release);
                        pendingPostCmdRefreshAtMs = GetTickCount64() + 180ULL;
                    }
                }
            }
        }
        if (state->shuttingDown.load(std::memory_order_acquire)) break;
        if (pendingPostCmdRefreshAtMs != 0 && nowMs >= pendingPostCmdRefreshAtMs) {
            pendingPostCmdRefreshAtMs = 0;
            state->forceRefresh.store(true, std::memory_order_release);
        }
        const bool delayedCoverDue =
            (delayedCoverRechecksRemaining > 0 && nextDelayedCoverRecheckAtMs != 0 &&
             nowMs >= nextDelayedCoverRecheckAtMs);
        const bool forced = state->forceRefresh.exchange(false, std::memory_order_acq_rel);
        const bool sessionPending = state->smtcSessionsDirty.load(std::memory_order_acquire);
        const bool playbackPending = state->smtcPlaybackDirty.load(std::memory_order_acquire);
        const bool propsEligible = state->smtcPropsDirty.load(std::memory_order_acquire) &&
            (lastPropsQueryMs == 0 || nowMs < lastPropsQueryMs ||
             nowMs - lastPropsQueryMs >= media_session_logic::kPropsGapMs);

        bool playingPrev = false;
        bool hadSessionPrev = false;
        bool hasSyncedLyricsPrev = false;
        double fallbackDurPrev = 0.0;
        std::wstring prevTrackKey;
        MediaSnapshot next;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            prevTrackKey = state->lastTrackKey;
            playingPrev = state->snapshot.playing;
            hadSessionPrev = state->snapshot.hasSession;
            hasSyncedLyricsPrev = !state->lyrics.empty();
            fallbackDurPrev = state->fallbackLyricsDurationSec;
            next.albumArt = state->snapshot.albumArt;
            next.artRevision = state->snapshot.artRevision;
            next.hasSyncedLyrics = state->snapshot.hasSyncedLyrics;
            next.lyricsLoading = state->snapshot.lyricsLoading;
            next.lyricsChecked = state->snapshot.lyricsChecked;
        }

        const uint64_t steadyIntervalMs = playingPrev ? 2200ULL : (hadSessionPrev ? 3500ULL : 4500ULL);
        const bool timeDue = (lastPollMs == 0) || (nowMs - lastPollMs >= steadyIntervalMs);
        const bool eventDue = (sessionPending || playbackPending || propsEligible) &&
                              (lastPollMs == 0 || nowMs < lastPollMs ||
                               nowMs - lastPollMs >= media_session_logic::kPollGapMs);

        if (forced || timeDue || eventDue || delayedCoverDue) {
            lastPollMs = nowMs;
            const bool sessDirty = state->smtcSessionsDirty.exchange(false, std::memory_order_acq_rel);
            state->smtcPlaybackDirty.exchange(false, std::memory_order_acq_rel);
            // Consume even when no session exists. An event arriving during the
            // provider call remains pending until the next eligible poll.
            const bool propsDirty = propsEligible && state->smtcPropsDirty.exchange(false, std::memory_order_acq_rel);
            if (delayedCoverDue)
                media_session_logic::ConsumeCoverRetry(nowMs, delayedCoverRechecksRemaining, nextDelayedCoverRecheckAtMs);
            ensureManager(nowMs, lastMgrRetryMs);
            if (state->shuttingDown.load(std::memory_order_acquire)) break;

            std::wstring trackKey;
            double smtcRawPosSec = 0.0;
            double smtcExtrapPosSec = 0.0;
            bool trackChanged = false;
            bool smtcGotSession = false;

            if (mgr) {
                try {
                    wmc::GlobalSystemMediaTransportControlsSession session{nullptr};
                    const bool needReselect =
                        forced || sessDirty || !boundSession ||
                        (lastSessionReselectMs == 0 || nowMs - lastSessionReselectMs >= 6000ULL);
                    if (needReselect) {
                        lastSessionReselectMs = nowMs;
                        session = universal_lyrics::SelectBestMediaSession(mgr);
                    } else {
                        session = boundSession;
                    }
                    if (stopping()) break;
                    if (session) {
                        const auto pb = session.GetPlaybackInfo();
                        if (stopping()) break;
                        const auto status = pb ? pb.PlaybackStatus()
                                               : wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed;
                        if (stopping()) break;
                        if (status != wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed) {
                            smtcGotSession = true;
                            next.hasSession = true;
                            next.playing =
                                (status == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                            next.rawAppId = std::wstring(session.SourceAppUserModelId());
                            if (stopping()) break;
                            next.sourceApp = CleanSourceAppName(next.rawAppId);

                            const bool sessionSwitched = bindSessionEvents(session, next.rawAppId);
                            if (stopping()) break;
                            if (sessionSwitched) {
                                cachedSmtcTitle.clear();
                                cachedSmtcArtist.clear();
                                cachedSmtcRawAppId = next.rawAppId;
                                cachedSmtcSourceApp = next.sourceApp;
                                lastPropsQueryMs = 0;
                            }

                            if (const auto tl = session.GetTimelineProperties()) {
                                if (stopping()) break;
                                universal_lyrics::ExtractSmtcTimelineSeconds(
                                    tl, next.playing, smtcRawPosSec, smtcExtrapPosSec, next.durationSec);
                                next.positionSec = smtcExtrapPosSec;
                            }
                            if (stopping()) break;

                            const bool wantPropsQuery =
                                forced || delayedCoverDue ||
                                universal_lyrics::ShouldQuerySmtcMediaProperties(
                                    sessionSwitched, !cachedSmtcTitle.empty(), propsDirty, nowMs, lastPropsQueryMs,
                                    260ULL);
                            if (wantPropsQuery) {
                                lastPropsQueryMs = nowMs;
                                const auto props = media_stop::Await(state->stop, [&] {
                                    return session.TryGetMediaPropertiesAsync();
                                });
                                if (stopping()) break;
                                if (props) {
                                    std::wstring t(props.Title());
                                    if (stopping()) break;
                                    std::wstring a(props.Artist());
                                    if (stopping()) break;
                                    universal_lyrics::NormalizeMediaMetadataForApp(next.rawAppId, t, a);
                                    cachedSmtcTitle = std::move(t);
                                    cachedSmtcArtist = std::move(a);
                                    cachedSmtcRawAppId = next.rawAppId;
                                    cachedSmtcSourceApp = next.sourceApp;
                                    trackKey = cachedSmtcTitle + L"|" + cachedSmtcArtist + L"|" + cachedSmtcSourceApp;
                                    if (stopping()) break;
                                    IconBitmap freshArt = ReadThumbnailBitmap(props.Thumbnail(), state->stop);
                                    if (stopping()) break;
                                    const uint64_t freshHash = computeArtPixelsHash(freshArt);
                                    if (trackKey != prevTrackKey) {
                                        trackChanged = true;
                                        prevTrackArtContentHash = currentArtContentHash;
                                        currentArtContentHash = freshHash;
                                        next.albumArt = std::move(freshArt);
                                        ++next.artRevision;
                                        next.hasSyncedLyrics = false;
                                        next.lyricsLoading = !cachedSmtcTitle.empty();
                                        next.lyricsChecked = false;
                                        // BUG-19C：网易云 3.x / Electron 播放器常先推新歌标题、300~900ms 后才异步推新封面（此时 freshArt 仍是上一首封面或为空），
                                        // 自动排入 3 次轻量封面复核（+320ms / +900ms / +2100ms），一旦像素哈希更新立即刷新 Dock 音乐胶囊封面！
                                        if (freshHash == 0 || freshHash == prevTrackArtContentHash) {
                                            delayedCoverRechecksRemaining = 3;
                                            nextDelayedCoverRecheckAtMs = nowMs + 320ULL;
                                        } else {
                                            delayedCoverRechecksRemaining = 1;
                                            nextDelayedCoverRecheckAtMs = nowMs + 650ULL;
                                        }
                                        // 补偿不报 SMTC Timeline 的客户端（如网易云 3.x）从收到切歌事件到首次拉取属性之间的起始毫秒差，消除歌词整体滞后
                                        const uint64_t evtTick =
                                            state->lastPropsEventTickMs.load(std::memory_order_acquire);
                                        if (next.playing && smtcExtrapPosSec <= 0.05 && evtTick != 0 &&
                                            nowMs >= evtTick && (nowMs - evtTick) <= 2500ULL) {
                                            smtcExtrapPosSec = static_cast<double>(nowMs - evtTick) * 0.001;
                                        }
                                    } else {
                                        // 同一首歌收到二次 MediaPropertiesChanged 或延时封面复核：若新封面像素与旧封面不同，立即热更新！
                                        if (freshHash != 0 && freshHash != currentArtContentHash) {
                                            currentArtContentHash = freshHash;
                                            next.albumArt = std::move(freshArt);
                                            ++next.artRevision;
                                            delayedCoverRechecksRemaining = 0;
                                            nextDelayedCoverRecheckAtMs = 0;
                                        }
                                    }
                                }
                            }
                            next.title = cachedSmtcTitle;
                            next.artist = cachedSmtcArtist;
                            trackKey = next.title + L"|" + next.artist + L"|" + next.sourceApp;
                            if (!trackChanged && next.durationSec <= 1.0 && fallbackDurPrev > 1.0) {
                                next.durationSec = fallbackDurPrev;
                            }
                        } else {
                            unbindSession();
                            cachedSmtcTitle.clear();
                            cachedSmtcArtist.clear();
                        }
                    } else {
                        unbindSession();
                        cachedSmtcTitle.clear();
                        cachedSmtcArtist.clear();
                    }
                } catch (...) {
                    unbindManager();
                    cachedSmtcTitle.clear();
                    cachedSmtcArtist.clear();
                    next.hasSession = false;
                    next.playing = false;
                }
            }

            // 第 2 层全播放器兜底：仅当 SMTC 无曲名，或正在播放且尚无同步 LRC 歌词需要桌面歌词时才按间隔节流扫描，
            // 彻底消除有 SMTC 播放时每 260ms 无谓执行 CreateToolhelp32Snapshot + EnumWindows！
            if (state->shuttingDown.load(std::memory_order_acquire)) break;
            const bool needWinScan = universal_lyrics::ShouldRunPlayerWindowFallbackScan(
                smtcGotSession && !next.title.empty(), next.playing, hasSyncedLyricsPrev, nowMs,
                lastWinFallbackScanMs);
            if (needWinScan) {
                lastWinFallbackScanMs = nowMs;
                cachedWinFallback = universal_lyrics::ScanRunningMusicPlayerWindows();
                if (stopping()) break;
                lastDesktopLyric = cachedWinFallback.desktopLyricLine;
            } else if (!smtcGotSession && !cachedWinFallback.found) {
                lastDesktopLyric.clear();
            }

            if ((!next.hasSession || next.title.empty()) && cachedWinFallback.found) {
                next.hasSession = true;
                next.playing = IsDedicatedMusicAudioOutputActive();
                if (stopping()) break;
                next.title = cachedWinFallback.title;
                next.artist = cachedWinFallback.artist;
                next.sourceApp = cachedWinFallback.sourceApp;
                next.rawAppId = cachedWinFallback.rawExePath;
                smtcRawPosSec = 0.0;
                smtcExtrapPosSec = 0.0;
                next.durationSec = 0.0;
                trackKey = next.title + L"|" + next.artist + L"|" + next.sourceApp;
                if (trackKey != prevTrackKey) {
                    trackChanged = true;
                    next.albumArt = {};
                    if (!cachedWinFallback.rawExePath.empty()) {
                        if (stopping()) break;
                        next.albumArt = IconExtractor::Extract(cachedWinFallback.rawExePath, 96);
                    }
                    ++next.artRevision;
                    next.hasSyncedLyrics = false;
                    next.lyricsLoading = !next.title.empty();
                    next.lyricsChecked = false;
                }
            }

            if (!next.hasSession || next.title.empty()) {
                next.hasSession = false;
                next.title.clear();
                next.artist.clear();
                next.sourceApp.clear();
                next.rawAppId.clear();
                next.albumArt = {};
                next.hasSyncedLyrics = false;
                next.lyricsLoading = false;
                next.lyricsChecked = false;
                trackKey.clear();
                lastDesktopLyric.clear();
            }

            if (state->shuttingDown.load(std::memory_order_acquire)) break;

            bool shouldFetchLyrics = false;
            std::wstring fetchTitle, fetchArtist, fetchSource;
            double fetchDuration = 0.0;
            uint64_t fetchRevision = 0;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (stopping()) break;
                if (state->lastTrackKey != trackKey || !next.hasSession) {
                    if (state->lastTrackKey != trackKey) ++state->trackRevision;
                    state->fetchedTrackKey.clear();
                    state->lyrics.clear();
                    state->fallbackLyricsDurationSec = 0.0;
                    if (!next.hasSession) {
                        currentArtContentHash = 0;
                        prevTrackArtContentHash = 0;
                        delayedCoverRechecksRemaining = 0;
                        nextDelayedCoverRecheckAtMs = 0;
                    }
                } else {
                    // A concurrent lyric completion may have updated these
                    // fields while the provider was returning metadata.
                    next.hasSyncedLyrics = state->snapshot.hasSyncedLyrics;
                    next.lyricsLoading = state->snapshot.lyricsLoading;
                    next.lyricsChecked = state->snapshot.lyricsChecked;
                    if (next.durationSec <= 1.0 && state->fallbackLyricsDurationSec > 1.0)
                        next.durationSec = state->fallbackLyricsDurationSec;
                }
                state->liveDesktopLyric = lastDesktopLyric;
                const double trackedPos = state->timelineTracker.Update(
                    trackKey, next.playing, smtcRawPosSec, smtcExtrapPosSec, next.durationSec,
                    std::chrono::steady_clock::now());
                next.positionSec = trackedPos;
                state->snapshot = std::move(next);
                state->lastTrackKey = trackKey;

                if (!state->snapshot.title.empty() && state->fetchedTrackKey != trackKey) {
                    bool exp = false;
                    if (state->fetchingLyrics.compare_exchange_strong(exp, true)) {
                        shouldFetchLyrics = true;
                        state->snapshot.lyricsLoading = true;
                        fetchTitle = state->snapshot.title;
                        fetchArtist = state->snapshot.artist;
                        fetchSource = state->snapshot.sourceApp;
                        fetchDuration = state->snapshot.durationSec;
                        fetchRevision = state->trackRevision;
                    }
                }
            }

            if (shouldFetchLyrics) {
                try {
                    std::thread([state, trackKey, fetchTitle, fetchArtist, fetchSource, fetchDuration, fetchRevision]() {
                        FetchLyricsWorker(state, trackKey, fetchTitle, fetchArtist, fetchSource, fetchDuration, fetchRevision);
                    }).detach();
                } catch (const std::system_error&) {
                    // Let the next normal poll retry if the worker could not be created.
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->fetchingLyrics.store(false, std::memory_order_release);
                    state->snapshot.lyricsLoading = false;
                }
            }
        }

        DWORD waitMs = playingPrev ? 450u : (hadSessionPrev ? 1000u : 1500u);
        waitMs = media_session_logic::NextEventWait(
            waitMs, GetTickCount64(), lastPollMs, lastPropsQueryMs,
            state->smtcSessionsDirty.load(std::memory_order_acquire) ||
            state->smtcPlaybackDirty.load(std::memory_order_acquire),
            state->smtcPropsDirty.load(std::memory_order_acquire));
        if (delayedCoverRechecksRemaining > 0 && nextDelayedCoverRecheckAtMs != 0) {
            const uint64_t curMs = GetTickCount64();
            const uint64_t remCov =
                (nextDelayedCoverRecheckAtMs > curMs) ? (nextDelayedCoverRecheckAtMs - curMs) : 15ULL;
            waitMs = static_cast<DWORD>(std::min<uint64_t>(waitMs, std::max<uint64_t>(15ULL, remCov)));
        }
        if (pendingPostCmdRefreshAtMs != 0) {
            const uint64_t curMs = GetTickCount64();
            const uint64_t rem = (pendingPostCmdRefreshAtMs > curMs) ? (pendingPostCmdRefreshAtMs - curMs) : 10ULL;
            waitMs = static_cast<DWORD>(std::min<uint64_t>(waitMs, std::max<uint64_t>(10ULL, rem)));
        }
        HANDLE hWake = state->wake ? state->wake->RawHandle() : nullptr;
        if (hWake) {
            WaitForSingleObject(hWake, waitMs);
        } else {
            Sleep(waitMs);
        }
    }

    unbindManager();
#endif
}

MediaSnapshot MediaSession::Snapshot() const {
    if (!m_state) return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    MediaSnapshot snap = m_state->snapshot;
    if (snap.hasSession) {
        if (snap.durationSec <= 1.0 && m_state->fallbackLyricsDurationSec > 1.0) {
            snap.durationSec = m_state->fallbackLyricsDurationSec;
        }
        const double livePos =
            m_state->timelineTracker.InterpolateNow(snap.playing, snap.durationSec, std::chrono::steady_clock::now());
        snap.positionSec = livePos;
        if (!m_state->lyrics.empty()) {
            // 提前 90ms 预补偿渲染与跨进程传输延迟，确保歌词精准踩点不滞后
            PickLyricAt(m_state->lyrics, livePos + 0.09, snap.currentLyric, snap.nextLyric);
            snap.hasSyncedLyrics = true;
            snap.lyricsLoading = false;
        } else if (!m_state->liveDesktopLyric.empty()) {
            snap.currentLyric = m_state->liveDesktopLyric;
            snap.hasSyncedLyrics = true;
            snap.lyricsLoading = false;
        }
    }
    return snap;
}

namespace {

// 进程正在后台托盘运行但无可见主窗（用户点了右上角 X 关闭到托盘）时，走完整托盘安全唤醒链路！
bool WakeHiddenMusicProcess(const std::wstring& exePath, const std::wstring& fallbackDisplayName) {
    if (exePath.empty()) return false;
    const std::wstring exeLow = AppResolver::NormalizeLower(exePath);
    const std::wstring fnLow =
        AppResolver::NormalizeLower(std::filesystem::path(exePath).filename().wstring());
    if (fnLow == L"applemusic.exe" || exeLow.find(L"\\windowsapps\\appleinc.applemusic") != std::wstring::npos) {
        return Launcher::Launch(L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App");
    }

    // 1. 优先复用 TrayBridge 缓存中的托盘对象（带精确 trayCallbackHwnd / notifyUid / tooltip）
    const auto bgApps = TrayBridge::GetCachedBackgroundApps();
    for (const auto& bg : bgApps) {
        const std::wstring bgFnLow =
            AppResolver::NormalizeLower(std::filesystem::path(bg.exePath).filename().wstring());
        if (!fnLow.empty() && bgFnLow == fnLow) {
            return TrayBridge::ActivateOrLaunchBackgroundApp(bg);
        }
    }

    // 2. 缓存暂未命中时，直接收集运行中进程 PID 构造实时托盘对象走完整唤醒（原生回调 + UIA + 降权单实例唤醒 + 隐藏主窗恢复）
    BackgroundTrayApp liveBg;
    liveBg.exePath = exePath;
    liveBg.name = fallbackDisplayName.empty() ? AppResolver::FriendlyNameForPath(exePath) : fallbackDisplayName;
    liveBg.pinKey = std::filesystem::path(fnLow).stem().wstring();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID > 4 && AppResolver::NormalizeLower(pe.szExeFile) == fnLow) {
                    if (liveBg.pid == 0) liveBg.pid = pe.th32ProcessID;
                    liveBg.pids.push_back(pe.th32ProcessID);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    if (liveBg.pid != 0) {
        return TrayBridge::ActivateOrLaunchBackgroundApp(liveBg);
    }
    return Launcher::Launch(exePath);
}

}  // namespace

bool MediaSession::ActivateOrLaunchPlayer(const std::wstring& preferredPath) const {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return false;
#else
    if (!m_state) return false;
    if (!preferredPath.empty()) {
        const std::wstring expanded = Str::ExpandEnv(preferredPath);
        const auto resolved = AppResolver::ResolveConfigTarget(expanded);
        if (!resolved.exeNameLower.empty()) {
            std::wstring runExe;
            HWND runHwnd = nullptr;
            if (FindRunningMusicExe({resolved.exeNameLower}, runExe, runHwnd)) {
                if (runHwnd && IsWindow(runHwnd) && IsWindowVisible(runHwnd)) {
                    return Launcher::ActivateWindow(runHwnd);
                }
                if (!runExe.empty()) {
                    return WakeHiddenMusicProcess(runExe, resolved.displayName);
                }
            }
        }
        return Launcher::Launch(expanded);
    }

    const MediaSnapshot snap = Snapshot();
    if (!snap.rawAppId.empty()) {
        const std::wstring lowId = AppResolver::NormalizeLower(snap.rawAppId);
        if (lowId.find(L"applemusic") != std::wstring::npos ||
            lowId.find(L"appleinc.applemusic") != std::wstring::npos ||
            lowId.find(L"amplibraryagent") != std::wstring::npos) {
            std::wstring runExe;
            HWND runHwnd = nullptr;
            if (FindRunningMusicExe({L"applemusic.exe"}, runExe, runHwnd) && runHwnd && IsWindow(runHwnd) &&
                IsWindowVisible(runHwnd)) {
                return Launcher::ActivateWindow(runHwnd);
            }
            if (Launcher::Launch(L"shell:AppsFolder\\AppleInc.AppleMusicWin_nzyj5cx40ttqa!App")) return true;
        }
        std::wstring stem = lowId;
        const size_t slash = stem.find_last_of(L"\\/");
        if (slash != std::wstring::npos) stem = stem.substr(slash + 1);
        if (stem.find(L".exe") == std::wstring::npos && stem.find(L'!') == std::wstring::npos) {
            stem += L".exe";
        }
        std::wstring runExe;
        HWND runHwnd = nullptr;
        if (FindRunningMusicExe({stem}, runExe, runHwnd)) {
            if (runHwnd && IsWindow(runHwnd) && IsWindowVisible(runHwnd)) {
                return Launcher::ActivateWindow(runHwnd);
            }
            if (!runExe.empty()) return WakeHiddenMusicProcess(runExe, snap.sourceApp);
        }
        if (snap.rawAppId.find(L'!') != std::wstring::npos) {
            if (Launcher::Launch(L"shell:AppsFolder\\" + snap.rawAppId)) return true;
        }
    }

    {
        std::wstring runExe;
        HWND runHwnd = nullptr;
        if (FindRunningMusicExe({L"applemusic.exe", L"cloudmusic.exe", L"qqmusic.exe", L"sodamusic.exe",
                                 L"qishui.exe", L"soda.exe", L"kugou.exe", L"kugou7.exe", L"kwmusic.exe",
                                 L"kuwomusic.exe", L"spotify.exe", L"lx-music-desktop.exe",
                                 L"yesplaymusic.exe", L"foobar2000.exe", L"musicbee.exe", L"aimp.exe",
                                 L"itunes.exe"},
                                runExe, runHwnd)) {
            if (runHwnd && IsWindow(runHwnd) && IsWindowVisible(runHwnd)) {
                return Launcher::ActivateWindow(runHwnd);
            }
            if (!runExe.empty()) return WakeHiddenMusicProcess(runExe, snap.sourceApp);
        }
    }

    const std::wstring installed = FindInstalledMusicAppPath();
    if (!installed.empty()) {
        return Launcher::Launch(installed);
    }

    return Launcher::Launch(L"mswindowsmusic:");
#endif
}

std::wstring MediaSession::DetectInstalledMusicPlayerName(const std::wstring& preferredPath) {
#ifdef MACDOCK_INTERNAL_VERIFY
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    if (!preferredPath.empty()) {
        const std::wstring low = AppResolver::NormalizeLower(preferredPath);
        if (low.find(L"applemusic") != std::wstring::npos || low.find(L"appleinc.applemusic") != std::wstring::npos) {
            return L"Apple Music";
        }
        return AppResolver::FriendlyNameForPath(Str::ExpandEnv(preferredPath));
    }
    static std::mutex s_cacheMutex;
    static std::wstring s_cachedName;
    static ULONGLONG s_cachedAtMs = 0;
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(s_cacheMutex);
        if (!s_cachedName.empty() && now - s_cachedAtMs < 45000) {
            return s_cachedName;
        }
    }

    std::wstring result = L"自动识别（含 Apple Music / 网易云 / QQ音乐等）";
    std::wstring runExe;
    HWND runHwnd = nullptr;
    if (FindRunningMusicExe({L"applemusic.exe", L"cloudmusic.exe", L"qqmusic.exe", L"sodamusic.exe",
                             L"qishui.exe", L"kugou.exe", L"kugou7.exe", L"kwmusic.exe",
                             L"lx-music-desktop.exe", L"yesplaymusic.exe", L"spotify.exe",
                             L"foobar2000.exe", L"musicbee.exe", L"aimp.exe"},
                            runExe, runHwnd) &&
        !runExe.empty()) {
        result = CleanSourceAppName(runExe) + L"（自动识别）";
    } else {
        const std::wstring installed = FindInstalledMusicAppPath();
        if (!installed.empty()) {
            result = CleanSourceAppName(installed) + L"（自动识别）";
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_cacheMutex);
        s_cachedName = result;
        s_cachedAtMs = now;
    }
    return result;
#endif
}

void MediaSession::TogglePlayPause() {
    if (!m_state || m_state->shuttingDown.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(m_state->cmdMutex);
        if (m_state->pendingCmds.size() < 8) {
            m_state->pendingCmds.push_back(MediaControlCmd::TogglePlayPause);
        }
    }
    if (m_state->wake) m_state->wake->Signal();
}

void MediaSession::NextTrack() {
    if (!m_state || m_state->shuttingDown.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(m_state->cmdMutex);
        if (m_state->pendingCmds.size() < 8) {
            m_state->pendingCmds.push_back(MediaControlCmd::NextTrack);
        }
    }
    if (m_state->wake) m_state->wake->Signal();
}

void MediaSession::PrevTrack() {
    if (!m_state || m_state->shuttingDown.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(m_state->cmdMutex);
        if (m_state->pendingCmds.size() < 8) {
            m_state->pendingCmds.push_back(MediaControlCmd::PrevTrack);
        }
    }
    if (m_state->wake) m_state->wake->Signal();
}
