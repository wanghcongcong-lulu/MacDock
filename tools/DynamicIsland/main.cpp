// MacDockIsland.exe —— MacDock 内置独立进程版「240Hz 旗舰灵动岛」小软件 (Sidecar 零耦合架构)
// 核心特性：
// 1. 真 240Hz (4.166ms) 高精度帧时钟 + 预分配零拷贝画布（动画期零 GDI/D2D 纹理重分配，静止期 0% CPU 自动休眠）；
// 2. 双位置模式一键切换：「⚓ 磁吸固定在 Dock 栏正上方（单向只读坐标，与 Dock 代码 0 交互）」↔「⬆️ 悬浮在屏幕顶部 / Finder 栏正下方」，支持自由拖拽；
// 3. iPhone 原生「主岛 + 水滴分离副岛 (Split Droplet)」流体形态（同时听歌 + 番茄钟/文件暂存/AI 运行时自动分裂右侧水滴）；
// 4. 岛仔 (Fly-Star) 同款「专辑封面主色调自动提取流光 + 胶囊内 240Hz 平滑滚动歌词 + 实时音频频谱」；
// 5. macOS NotchNook 同款「📥 文件拖拽中转架 (File Drop Shelf)」：支持直接将文件拖入灵动岛暂存，一键写入系统 CF_HDROP 剪贴板随时在微信/文件夹粘贴；
// 6. macOS Alcove 同款「🔊 音量 / 静音 / ⚡ 充电突变 HUD 胶囊」：调节系统音量或插拔电源时自动弹出 1.8 秒丝滑进度胶囊；
// 7. 再次点击 Dock 栏上的「灵动岛」图标即可直接切换展开 / 收起灵动岛面板。

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include "core/FixtureBoundary.h"
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <tlhelp32.h>
#include <UIAutomation.h>
#include <winhttp.h>
#ifdef MACDOCK_INTERNAL_VERIFY
#include <psapi.h>
#include <cstdarg>
#pragma comment(lib, "psapi.lib")
#endif

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#ifdef MACDOCK_INTERNAL_VERIFY
#include "../../tests/OfflineClientApis.h"
#include "../../tests/OfflineFixture.h"
#endif

#include "app/ConfigLock.h"
#include "app/ConfigFile.h"
#include "core/AtomicFile.h"
#include "render/GlassLens.h"
#include "shell/IslandIpc.h"
#include "core/FocusTimer.h"
#include "core/IslandState.h"
#include "core/FileShelf.h"
#include "shell/IslandPipeWriter.h"
#include "shell/MediaStop.h"
#include "shell/SessionShutdown.h"
#include "shell/VisibleMessageCard.h"
#include "shell/IslandInbox.h"
#include "shell/NotificationActivation.h"
#include "ui/NotificationLayout.h"
#include "shell/MusicFavoriteController.h"
#include "shell/TrayWakeLogic.h"
#include "shell/UniversalLyricsEngine.h"
#include "shell/WorkAreaLogic.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "imm32.lib")

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus;

namespace {

constexpr wchar_t kIslandWndClass[] = L"MacDockStandaloneIslandWindow";

constexpr UINT kMsgToggleExpand = WM_APP + 100;
constexpr UINT kMsgSwitchAnchor = WM_APP + 101;
constexpr UINT kMsgReloadConfig = WM_APP + 107;
constexpr UINT kMsgLyricUpdated = WM_APP + 104;
constexpr UINT kMsgExternalLiveEvent = WM_APP + 105;
constexpr UINT kMsgExternalClearApp = WM_APP + 106;
constexpr UINT kMsgHostPipeEvent = WM_APP + 108;
constexpr UINT_PTR kTimerLowFreqPoll = 2;

std::wstring ResolveIslandFontFamily(IDWriteFactory* dw, bool useAppleFont) {
    winrt::com_ptr<IDWriteFontCollection> coll;
    if (dw) dw->GetSystemFontCollection(coll.put(), FALSE);
    auto hasFamily = [&](const wchar_t* name) -> bool {
        if (!coll || !name || !*name) return false;
        UINT32 idx = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(coll->FindFamilyName(name, &idx, &exists)) && exists != FALSE;
    };
    if (useAppleFont) {
        static constexpr const wchar_t* kApplePrefs[] = {
            L"PingFang SC", L"SF Pro Display", L"SF Pro Text", L"Segoe UI Variable Display",
            L"Microsoft YaHei UI", L"Segoe UI",
        };
        for (const wchar_t* f : kApplePrefs) {
            if (hasFamily(f)) return f;
        }
    } else {
        static constexpr const wchar_t* kWinPrefs[] = {
            L"Segoe UI Variable Display", L"Microsoft YaHei UI", L"Segoe UI",
        };
        for (const wchar_t* f : kWinPrefs) {
            if (hasFamily(f)) return f;
        }
    }
    return L"Microsoft YaHei UI";
}

// 固定预分配画布尺寸 (DIP)：彻底消除 240Hz 弹簧缩放动画期间的 GDI HBITMAP / D2D RenderTarget 重复分配开销！
constexpr float kCanvasWidthDip = 468.0f;
constexpr float kCanvasHeightDip = 204.0f;

void PlayIslandPomodoroChime() {
    static const std::vector<uint8_t> kWav = []() {
        constexpr uint32_t kRate = 22050;
        constexpr uint32_t kSamples = static_cast<uint32_t>(kRate * 1.32f);
        constexpr uint32_t kDataBytes = kSamples * 2;
        std::vector<uint8_t> buf(44 + kDataBytes, 0);
        auto w32 = [&](size_t off, uint32_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFF);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
        };
        auto w16 = [&](size_t off, uint16_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFF);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        };
        memcpy(buf.data() + 0, "RIFF", 4);
        w32(4, 36 + kDataBytes);
        memcpy(buf.data() + 8, "WAVEfmt ", 8);
        w32(16, 16);
        w16(20, 1);
        w16(22, 1);
        w32(24, kRate);
        w32(28, kRate * 2);
        w16(32, 2);
        w16(34, 16);
        memcpy(buf.data() + 36, "data", 4);
        w32(40, kDataBytes);
        constexpr double kTwoPi = 6.283185307179586;
        struct Note { double t0, dur, f1, f2, amp; };
        constexpr Note kNotes[3] = {
            {0.12, 0.36, 1046.50, 2093.00, 0.34},
            {0.34, 0.38, 1318.51, 2637.02, 0.36},
            {0.58, 0.70, 1567.98, 2093.00, 0.44},
        };
        auto* pcm = reinterpret_cast<int16_t*>(buf.data() + 44);
        for (uint32_t i = 0; i < kSamples; ++i) {
            const double t = static_cast<double>(i) / kRate;
            double v = 0.0;
            if (t < 0.12) {
                v += 0.018 * std::sin(kTwoPi * 440.0 * t);
            }
            for (const auto& n : kNotes) {
                if (t >= n.t0 && t < n.t0 + n.dur) {
                    const double dt = t - n.t0;
                    const double atk = std::min(1.0, dt / 0.012);
                    const double dec = std::exp(-dt * 5.2);
                    v += n.amp * atk * dec * (0.72 * std::sin(kTwoPi * n.f1 * dt) + 0.28 * std::sin(kTwoPi * n.f2 * dt));
                }
            }
            v = std::clamp(v, -0.95, 0.95);
            pcm[i] = static_cast<int16_t>(v * 32767.0);
        }
        return buf;
    }();
    using FnPlaySoundW = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);
    static FnPlaySoundW pPlaySound = []() -> FnPlaySoundW {
        HMODULE h = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return h ? reinterpret_cast<FnPlaySoundW>(GetProcAddress(h, "PlaySoundW")) : nullptr;
    }();
    constexpr DWORD kSndMemory = 0x0004;
    constexpr DWORD kSndAsync = 0x0001;
    constexpr DWORD kSndNoDefault = 0x0002;
    if (!pPlaySound || !pPlaySound(reinterpret_cast<LPCWSTR>(kWav.data()), nullptr, kSndMemory | kSndAsync | kSndNoDefault)) {
        MessageBeep(MB_ICONASTERISK);
    }
}

enum class IslandTab : int {
    Media = 0,
    Shelf = 1,
    Pomodoro = 2,
    System = 3,
};

enum class CompactMode : int {
    TimeCpu = 0,
    AiStatus = 1,
    SysMetrics = 2,
    MinimalClock = 3,
};

    enum class HudKind : int {
    None = 0,
    Volume = 1,
    Mute = 2,
    Charging = 3,
    WeChat = 4,
    ShelfAdded = 5,
    NewEmail = 6,
    PomodoroDone = 7,
    MusicFavorite = 8,
};

struct Spring1D {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;

    void Snap(float v) {
        value = v;
        target = v;
        velocity = 0.0f;
    }

    bool IsSettled(float eps = 0.12f, float velEps = 0.65f) const {
        return std::fabs(target - value) < eps && std::fabs(velocity) < velEps;
    }

    bool Step(float dt, float response = 0.16f, float damping = 0.80f, float eps = 0.12f, float velEps = 0.65f) {
        if (IsSettled(eps, velEps)) {
            value = target;
            velocity = 0.0f;
            return false;
        }
        const float omega = 2.0f * 3.14159265f / std::max(0.045f, response);
        const float f = 1.0f + 2.0f * dt * damping * omega;
        const float oo = omega * omega;
        const float hoo = dt * oo;
        const float hhoo = dt * hoo;
        const float detInv = 1.0f / (f + hhoo);
        const float detX = f * value + dt * velocity + hhoo * target;
        const float detV = velocity + hoo * (target - value);
        value = detX * detInv;
        velocity = detV * detInv;
        return true;
    }
};

struct MediaSnapshot {
    bool hasSession = false;
    bool playing = false;
    std::wstring title;
    std::wstring artist;
    std::wstring sourceApp;
    std::wstring inlineLyric;
    std::wstring nextLyric;
    double positionSec = 0.0;
    double durationSec = 0.0;
    std::vector<uint8_t> coverBgra;
    int coverW = 0;
    int coverH = 0;
    uint64_t coverHash = 0;
    float dominantR = 0.28f;
    float dominantG = 0.68f;
    float dominantB = 1.00f;
};

using IslandLyricLine = universal_lyrics::SyncedLyricLine;

// BUG-P0-07: 歌词异步抓取共享桥接状态（通过 shared_ptr 持有，彻底杜绝 detached 线程访问已析构的栈对象）
struct SharedLyricBridge {
    std::atomic<bool> stop{false};
    std::atomic<bool> fetchingLyrics{false};
    std::atomic<bool> mediaUpdated{false};
    std::atomic<HWND> hwnd{nullptr};

    std::mutex mutex;
    MediaSnapshot media;
    std::vector<IslandLyricLine> lyricLines;
    std::wstring lyricTrackKey;
    std::wstring fetchedLyricTrackKey;
    std::wstring lastFastRenderedLyric;
    universal_lyrics::AdaptiveTimelineTracker islandTimeline;
    double fallbackLyricsDurationSec = 0.0;
    bool coverBitmapDirty = false;

    std::mutex favMutex;
    struct PendingFavoriteResult {
        bool updateLiked = false;
        std::wstring title;
        std::wstring artist;
        bool nowLiked = false;
        std::wstring tip;
        uint64_t durationMs = 2400;
    };
    std::vector<PendingFavoriteResult> pendingFavorites;

    // Host ordering, track identity and artwork are a single mutex-protected
    // snapshot. Epochs also distinguish A -> B -> A while an operation is pending.
    uint64_t trackRevision{};
    uint64_t hostSequence{};
    bool hostLyricsVisible{};
    struct PollState {
        std::wstring appId, title, artist;
        uint64_t lastQuery{}, lastScan{};
        double lastDuration{}, lastRawPosition{};
        bool lastPlaying{};
        universal_lyrics::WindowTrackFallback window{};
    } poll; // media thread only, never shared between island instances

    static std::wstring TrackKey(bool has, const std::wstring& title, const std::wstring& artist,
                                 const std::wstring& source) {
        if (!has || title.empty()) return {};
        return std::to_wstring(title.size())+L":"+title+std::to_wstring(artist.size())+L":"+artist+source;
    }
    bool Matches(bool has, const std::wstring& title, const std::wstring& artist,
                 const std::wstring& source) const {
        return media.hasSession==has && media.title==title && media.artist==artist && media.sourceApp==source;
    }
    void ResetTrack(const std::wstring& key) {
        ++trackRevision;
        lyricTrackKey=key;
        fetchedLyricTrackKey.clear();
        lyricLines.clear();
        lastFastRenderedLyric.clear();
        fallbackLyricsDurationSec=0.0;
        hostLyricsVisible=false;
        coverBitmapDirty=true;
        media={};
    }
    static void TransferCover(MediaSnapshot& dst, MediaSnapshot& src) {
        dst.coverBgra=std::move(src.coverBgra);
        dst.coverHash=src.coverHash;
        dst.coverW=src.coverW;
        dst.coverH=src.coverH;
        dst.dominantR=src.dominantR;
        dst.dominantG=src.dominantG;
        dst.dominantB=src.dominantB;
    }
};

// BUG-P2-19: RAII 封装 WinRT apartment 初始化/反初始化，保证异常路径严格配对 uninit_apartment
struct ScopedWinRtApartment {
    bool initialized = false;
    explicit ScopedWinRtApartment(winrt::apartment_type type = winrt::apartment_type::multi_threaded) {
        try {
            winrt::init_apartment(type);
            initialized = true;
        } catch (...) {
        }
    }
    ~ScopedWinRtApartment() {
        if (initialized) {
            winrt::uninit_apartment();
        }
    }
    ScopedWinRtApartment(const ScopedWinRtApartment&) = delete;
    ScopedWinRtApartment& operator=(const ScopedWinRtApartment&) = delete;
};

void StripUtf8Bom(std::string& raw) {
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
}

std::wstring GetEnvMacDockDataDir() {
    const DWORD len = GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", nullptr, 0);
    if (len <= 1) return L"";
    std::wstring dir(len, L'\0');
    const DWORD got = GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", dir.data(), len);
    if (got == 0) return L"";
    dir.resize(got);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    return dir;
}

std::wstring GetRoamingMacDockDir() {
    if (std::wstring envDir = GetEnvMacDockDataDir(); !envDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(envDir), ec);
        return envDir;
    }
    wchar_t appData[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
        std::wstring dir = std::wstring(appData) + L"\\MacDock";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    return L"";
}

std::vector<std::wstring> GetLocalConfigBackupPaths() {
    std::vector<std::wstring> paths;
    if (std::wstring envDir = GetEnvMacDockDataDir(); !envDir.empty()) {
        std::error_code ec;
        const std::wstring shadowDir = envDir + L"\\local_shadow";
        std::filesystem::create_directories(std::filesystem::path(shadowDir), ec);
        paths.push_back(shadowDir + L"\\config.backup.json");
        paths.push_back(envDir + L"\\config.backup.json");
        return paths;
    }
    wchar_t localApp[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, localApp))) {
        std::wstring dir = std::wstring(localApp) + L"\\MacDock";
        CreateDirectoryW(dir.c_str(), nullptr);
        paths.push_back(dir + L"\\config.backup.json");
    }
    return paths;
}

std::wstring FormatCompactAiLabel(const std::wstring& aiNames) {
    if (aiNames.empty()) return {};
    const size_t sep = aiNames.find(L" / ");
    if (sep == std::wstring::npos) {
        return (aiNames.size() > 18) ? (aiNames.substr(0, 17) + L"…") : aiNames;
    }
    size_t count = 1;
    size_t pos = sep;
    while (pos != std::wstring::npos) {
        ++count;
        pos = aiNames.find(L" / ", pos + 3);
    }
    const std::wstring first = aiNames.substr(0, sep);
    if (first.empty() || first.size() > 16) {
        return std::to_wstring(count) + L" 个 AI";
    }
    return first;
}

std::wstring GetConfigFilePath() {
    const std::wstring dir = GetRoamingMacDockDir();
    return dir.empty() ? L"" : (dir + L"\\config.json");
}

std::wstring GetIslandStateFilePath() {
    const std::wstring dir = GetRoamingMacDockDir();
    return dir.empty() ? L"" : (dir + L"\\island_state.json");
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

// 将暂存架中的文件路径列表写入系统剪贴板 (CF_HDROP)，方便用户在微信、浏览器或任意文件夹直接 Ctrl+V 粘贴文件
bool CopyFilesToClipboardHdrop(HWND ownerHwnd, const std::vector<std::wstring>& files) {
    if (files.empty()) return false;
    size_t totalChars = 1;  // 末尾额外 '\0'
    for (const auto& f : files) {
        if (!f.empty()) totalChars += f.size() + 1;
    }
    const size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    HGLOBAL hGlobal = GlobalAlloc(GHND | GMEM_SHARE, bytes);
    if (!hGlobal) return false;

    auto* df = static_cast<DROPFILES*>(GlobalLock(hGlobal));
    if (!df) {
        GlobalFree(hGlobal);
        return false;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
    for (const auto& f : files) {
        if (f.empty()) continue;
        memcpy(dst, f.c_str(), (f.size() + 1) * sizeof(wchar_t));
        dst += f.size() + 1;
    }
    *dst = L'\0';
    GlobalUnlock(hGlobal);

    if (!OpenClipboard(ownerHwnd)) {
        GlobalFree(hGlobal);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_HDROP, hGlobal)) {
        CloseClipboard();
        GlobalFree(hGlobal);
        return false;
    }
    CloseClipboard();
    return true;
}

struct IslandWinSqliteApi {
    using sqlite3 = void;
    using sqlite3_stmt = void;
    using FnOpenV2 = int(__cdecl*)(const char*, sqlite3**, int, const char*);
    using FnClose = int(__cdecl*)(sqlite3*);
    using FnPrepareV2 = int(__cdecl*)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    using FnStep = int(__cdecl*)(sqlite3_stmt*);
    using FnFinalize = int(__cdecl*)(sqlite3_stmt*);
    using FnColInt64 = int64_t(__cdecl*)(sqlite3_stmt*, int);
    using FnColText = const unsigned char*(__cdecl*)(sqlite3_stmt*, int);
    using FnColBytes = int(__cdecl*)(sqlite3_stmt*, int);
    using FnColBlob = const void*(__cdecl*)(sqlite3_stmt*, int);

    HMODULE mod = nullptr;
    FnOpenV2 open_v2 = nullptr;
    FnClose close = nullptr;
    FnPrepareV2 prepare_v2 = nullptr;
    FnStep step = nullptr;
    FnFinalize finalize = nullptr;
    FnColInt64 column_int64 = nullptr;
    FnColText column_text = nullptr;
    FnColBytes column_bytes = nullptr;
    FnColBlob column_blob = nullptr;

    bool Load() {
        if (mod) return true;
        mod = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return false;
        open_v2 = reinterpret_cast<FnOpenV2>(GetProcAddress(mod, "sqlite3_open_v2"));
        close = reinterpret_cast<FnClose>(GetProcAddress(mod, "sqlite3_close"));
        prepare_v2 = reinterpret_cast<FnPrepareV2>(GetProcAddress(mod, "sqlite3_prepare_v2"));
        step = reinterpret_cast<FnStep>(GetProcAddress(mod, "sqlite3_step"));
        finalize = reinterpret_cast<FnFinalize>(GetProcAddress(mod, "sqlite3_finalize"));
        column_int64 = reinterpret_cast<FnColInt64>(GetProcAddress(mod, "sqlite3_column_int64"));
        column_text = reinterpret_cast<FnColText>(GetProcAddress(mod, "sqlite3_column_text"));
        column_bytes = reinterpret_cast<FnColBytes>(GetProcAddress(mod, "sqlite3_column_bytes"));
        column_blob = reinterpret_cast<FnColBlob>(GetProcAddress(mod, "sqlite3_column_blob"));
        return open_v2 && close && prepare_v2 && step && finalize && column_int64 && column_text &&
               column_bytes && column_blob;
    }
};

std::wstring UnescapeIslandXml(std::wstring s) {
    auto rep = [&](const wchar_t* from, const wchar_t* to) {
        size_t p = 0;
        const size_t fl = wcslen(from), tl = wcslen(to);
        while ((p = s.find(from, p)) != std::wstring::npos) {
            s.replace(p, fl, to);
            p += tl;
        }
    };
    rep(L"&lt;", L"<");
    rep(L"&gt;", L">");
    rep(L"&quot;", L"\"");
    rep(L"&apos;", L"'");
    rep(L"&amp;", L"&");
    return s;
}

void ExtractIslandToastText(const std::wstring& xml, std::wstring& outTitle, std::wstring& outBody) {
    outTitle.clear();
    outBody.clear();
    // Item 11A 强化：大小写无关解析 <text>，剥离 CDATA 并跳过 placement="attribution"
    const std::wstring xmlLow = universal_lyrics::ToLowerCopy(xml);
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t open = xmlLow.find(L"<text", pos);
        if (open == std::wstring::npos) break;
        const size_t afterTag = open + 5;
        if (afterTag < xmlLow.size() && xmlLow[afterTag] != L'>' && xmlLow[afterTag] != L' ' &&
            xmlLow[afterTag] != L'\t' && xmlLow[afterTag] != L'\r' && xmlLow[afterTag] != L'\n' &&
            xmlLow[afterTag] != L'/') {
            pos = afterTag;
            continue;
        }
        const size_t gt = xml.find(L'>', open);
        if (gt == std::wstring::npos) break;
        if (gt > open && xml[gt - 1] == L'/') {
            pos = gt + 1;
            continue;
        }
        const std::wstring openTagLow = xmlLow.substr(open, gt - open + 1);
        const size_t close = xmlLow.find(L"</text>", gt + 1);
        if (close == std::wstring::npos) break;
        pos = close + 7;
        if (openTagLow.find(L"placement=\"attribution\"") != std::wstring::npos ||
            openTagLow.find(L"placement='attribution'") != std::wstring::npos) {
            continue;
        }
        std::wstring inner = xml.substr(gt + 1, close - gt - 1);
        if (inner.size() >= 12 && inner.rfind(L"<![CDATA[", 0) == 0 &&
            inner.compare(inner.size() - 3, 3, L"]]>") == 0) {
            inner = inner.substr(9, inner.size() - 12);
        }
        std::wstring val = UnescapeIslandXml(inner);
        while (!val.empty() && (val.front() == L' ' || val.front() == L'\r' || val.front() == L'\n')) val.erase(val.begin());
        while (!val.empty() && (val.back() == L' ' || val.back() == L'\r' || val.back() == L'\n')) val.pop_back();
        if (!val.empty()) {
            if (outTitle.empty()) outTitle = std::move(val);
            else {
                if (!outBody.empty()) outBody += L" · ";
                outBody += val;
            }
        }
    }
}

bool ContainsAsciiCI(const std::wstring& hay, const wchar_t* needle) {
    if (!needle || !needle[0]) return false;
    const size_t nl = wcslen(needle);
    if (hay.size() < nl) return false;
    for (size_t i = 0; i + nl <= hay.size(); ++i) {
        if (_wcsnicmp(hay.c_str() + i, needle, nl) == 0) return true;
    }
    return false;
}

bool IsWeChatAuxiliaryWindow(const std::wstring& cls, const std::wstring& title, bool visible) {
    if (!visible) return true;
    if (cls == L"#32768" || cls == L"SysShadow" || cls == L"tooltips_class32" ||
        cls == L"ToastWnd" || cls == L"WeChatNotifyWndForPC" || cls == L"QWindowPopupSaveBits") {
        return true;
    }
    if (ContainsAsciiCI(cls, L"TrayIcon") || ContainsAsciiCI(cls, L"MessageWindow") ||
        ContainsAsciiCI(cls, L"Popup") || ContainsAsciiCI(cls, L"ToolTip") ||
        ContainsAsciiCI(cls, L"Shadow")) {
        return true;
    }
    if (ContainsAsciiCI(title, L"TrayIcon") || ContainsAsciiCI(title, L"MessageWindow") ||
        ContainsAsciiCI(title, L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20")) {
        return true;
    }
    return false;
}

bool IsTrueWeChatMainWnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"WeChatMainWndForPC") == 0 || wcscmp(cls, L"mmui::MainWindow") == 0) return true;
    wchar_t ttl[160]{};
    InternalGetWindowText(hwnd, ttl, ARRAYSIZE(ttl));
    WINDOWPLACEMENT wp{sizeof(wp)};
    RECT rc{};
    if (GetWindowPlacement(hwnd, &wp)) rc = wp.rcNormalPosition;
    else GetWindowRect(hwnd, &rc);
    if ((rc.right - rc.left) < 360 || (rc.bottom - rc.top) < 280) return false;
    return wcscmp(ttl, L"微信") == 0 || wcscmp(ttl, L"WeChat") == 0 ||
           wcscmp(ttl, L"Weixin") == 0 || wcscmp(ttl, L"微信测试版") == 0;
}

int ParseWeChatWindowUnreadCount(const std::wstring& text) {
    if (text.empty()) return 0;
    size_t first = 0, last = text.size();
    while (first < last && text[first] == L' ') ++first;
    while (last > first && text[last - 1] == L' ') --last;
    if (first >= last) return 0;
    const wchar_t tail = text[last - 1];
    if (tail == L')' || tail == L'）' || tail == L']' || tail == L'】') {
        const wchar_t openExpected = (tail == L')') ? L'(' : (tail == L'）' ? L'（' : (tail == L']' ? L'[' : L'【'));
        size_t pos = last - 1;
        while (pos > first && text[pos] != openExpected) --pos;
        if (text[pos] == openExpected && pos + 1 < last - 1) {
            int val = 0;
            bool ok = true;
            for (size_t i = pos + 1; i < last - 1; ++i) {
                if (text[i] >= L'0' && text[i] <= L'9') {
                    val = std::min(99999, val * 10 + (text[i] - L'0'));
                } else if (text[i] == L'+' && i + 1 == last - 1 && val > 0) {
                    break;
                } else if (text[i] == L',') {
                    continue;
                } else {
                    ok = false;
                    break;
                }
            }
            if (ok && val > 0) return val;
        }
    }
    return 0;
}

std::wstring CleanWeChatTitleLabel(std::wstring title) {
    while (!title.empty() && title.back() == L' ') title.pop_back();
    if (!title.empty() && (title.back() == L')' || title.back() == L'）')) {
        const wchar_t openCh = (title.back() == L')') ? L'(' : L'（';
        const size_t p = title.rfind(openCh);
        if (p != std::wstring::npos && p > 0) {
            title.resize(p);
            while (!title.empty() && title.back() == L' ') title.pop_back();
        }
    }
    return title;
}

struct IncomingAppToast {
    std::wstring appKey;
    std::wstring appName;
    std::wstring title;
    std::wstring body;
};

bool ClassifyToastHandlerToMessagingApp(const std::wstring& handlerId, std::wstring& outKey, std::wstring& outName) {
    if (ContainsAsciiCI(handlerId, L"weixin") || ContainsAsciiCI(handlerId, L"wechat") ||
        handlerId.find(L"微信") != std::wstring::npos) {
        outKey = L"wechat";
        outName = L"微信";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"tencent.qq") || ContainsAsciiCI(handlerId, L"\\qq.exe") ||
        ContainsAsciiCI(handlerId, L"qqnt") || handlerId == L"QQ") {
        outKey = L"qq";
        outName = L"QQ";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"tencent.tim") || ContainsAsciiCI(handlerId, L"\\tim.exe")) {
        outKey = L"tim";
        outName = L"TIM";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"aliworkbench") || ContainsAsciiCI(handlerId, L"qianniu") ||
        handlerId.find(L"千牛") != std::wstring::npos) {
        outKey = L"aliworkbench";
        outName = L"千牛";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"dingtalk") || handlerId.find(L"钉钉") != std::wstring::npos) {
        outKey = L"dingtalk";
        outName = L"钉钉";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"feishu") || ContainsAsciiCI(handlerId, L"lark") ||
        handlerId.find(L"飞书") != std::wstring::npos) {
        outKey = L"feishu";
        outName = L"飞书";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"telegram")) {
        outKey = L"telegram";
        outName = L"Telegram";
        return true;
    }
    if (ContainsAsciiCI(handlerId, L"outlook") || ContainsAsciiCI(handlerId, L"thunderbird") ||
        ContainsAsciiCI(handlerId, L"foxmail") || ContainsAsciiCI(handlerId, L"windowscommunicationsapps") ||
        handlerId.find(L"邮件") != std::wstring::npos || handlerId.find(L"邮箱") != std::wstring::npos) {
        outKey = L"mail";
        outName = L"邮箱";
        return true;
    }
    return false;
}

bool PollNewMessagingWpnToast(int64_t& inOutLastArrivalFt, IncomingAppToast& outToast) {
    outToast = {};
    wchar_t localApp[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, localApp))) {
        return false;
    }
    const std::wstring base = std::wstring(localApp) + L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
    if (GetFileAttributesW(base.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    static IslandWinSqliteApi sq;
    if (!sq.Load()) return false;

    // 优先以 SQLITE_OPEN_READONLY (1) 直接无锁读取原库（支援 WAL 实时帧）；
    // 若 open_v2 / prepare_v2 / step 遭遇 Win11 WPN WAL 锁冲突，立即降级拷贝 .db + -wal + -shm 临时快照读取。
    const char* sql =
        "SELECT COALESCE(h.PrimaryId, ''), n.Payload, n.ArrivalTime "
        "FROM Notification n LEFT JOIN NotificationHandler h ON n.HandlerId = h.RecordId "
        "WHERE n.Type = 'toast' AND n.Payload IS NOT NULL "
        "ORDER BY n.ArrivalTime DESC LIMIT 12;";

    auto runQueryOnPath = [&](const std::wstring& dbPath, bool& outFound) -> bool {
        outFound = false;
        IslandWinSqliteApi::sqlite3* db = nullptr;
        if (sq.open_v2(WideToUtf8(dbPath).c_str(), &db, 1 /*SQLITE_OPEN_READONLY*/, nullptr) != 0 || !db) {
            if (db) sq.close(db);
            return false;
        }
        IslandWinSqliteApi::sqlite3_stmt* stmt = nullptr;
        if (sq.prepare_v2(db, sql, -1, &stmt, nullptr) != 0 || !stmt) {
            sq.close(db);
            return false;
        }
        int64_t newestFt = inOutLastArrivalFt;
        int rc = 0;
        while ((rc = sq.step(stmt)) == 100) {
            const int64_t arrival = sq.column_int64(stmt, 2);
            if (arrival <= inOutLastArrivalFt) break;
            newestFt = std::max(newestFt, arrival);
            const unsigned char* appUtf8 = sq.column_text(stmt, 0);
            const std::wstring handlerId = appUtf8 ? Utf8ToWide(reinterpret_cast<const char*>(appUtf8)) : L"";
            std::wstring key, name;
            if (!ClassifyToastHandlerToMessagingApp(handlerId, key, name)) continue;
            const void* pPtr = sq.column_blob(stmt, 1);
            const int pLen = sq.column_bytes(stmt, 1);
            if (!pPtr || pLen <= 0) continue;
            std::wstring t, b;
            ExtractIslandToastText(Utf8ToWide(std::string(static_cast<const char*>(pPtr), static_cast<size_t>(pLen))), t, b);
            if (t.empty() && b.empty()) continue;
            if (!outFound) {
                outToast.appKey = std::move(key);
                outToast.appName = std::move(name);
                outToast.title = std::move(t);
                outToast.body = std::move(b);
                outFound = true;
            }
        }
        sq.finalize(stmt);
        sq.close(db);
        // 100=SQLITE_ROW(提前break), 101=SQLITE_DONE；其余为 SQLITE_BUSY/LOCKED 等错误需走快照回退
        if (rc != 100 && rc != 101) return false;
        inOutLastArrivalFt = newestFt;
        return true;
    };

    bool found = false;
    if (runQueryOnPath(base, found)) {
        return found;
    }

    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(tmpDir), tmpDir);
    const std::wstring tempSnapDb =
        std::wstring(tmpDir) + L"macdock_island_wpn_" + std::to_wstring(GetCurrentProcessId()) + L".db";
    if (CopyFileW(base.c_str(), tempSnapDb.c_str(), FALSE)) {
        CopyFileW((base + L"-wal").c_str(), (tempSnapDb + L"-wal").c_str(), FALSE);
        CopyFileW((base + L"-shm").c_str(), (tempSnapDb + L"-shm").c_str(), FALSE);
        runQueryOnPath(tempSnapDb, found);
        DeleteFileW(tempSnapDb.c_str());
        DeleteFileW((tempSnapDb + L"-wal").c_str());
        DeleteFileW((tempSnapDb + L"-shm").c_str());
    }
    return found;
}

bool IsVisiblePopupMenuActive() {
    auto hasVisibleClass = [](const wchar_t* cls) -> bool {
        HWND cur = nullptr;
        while ((cur = FindWindowExW(nullptr, cur, cls, nullptr)) != nullptr) {
            if (IsWindowVisible(cur)) return true;
        }
        return false;
    };
    return hasVisibleClass(L"#32768") || hasVisibleClass(L"QWindowPopupSaveBits") ||
           ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
}

void ActivateWeChatWindowSafely(HWND owner, HWND preferredHwnd, const std::wstring& exePathFallback);

void ActivateMessagingAppSafely(HWND owner, const std::wstring& appKey, HWND preferredHwnd,
                                const std::wstring& exePathFallback) {
    if (appKey == L"mail") {
        // UX-07：按用户配置邮箱域名直接打开对应网页收件箱，避免 mailto: 弹出“撰写新邮件”草稿窗或硬编码跳 QQ 邮箱
        std::wstring webmailUrl;
        const std::wstring dir = GetRoamingMacDockDir();
        if (!dir.empty()) {
            JsonObject obj{nullptr};
            if (config_file::Read(dir+L"\\config.json",obj,nullptr,16*1024*1024)==config_file::ReadResult::Complete) {
                std::wstring emailAddr;
                if (obj.HasKey(L"emailAccounts") && obj.Lookup(L"emailAccounts").ValueType() == JsonValueType::Array) {
                    const auto arr = obj.Lookup(L"emailAccounts").GetArray();
                    for (uint32_t i = 0; i < arr.Size(); ++i) {
                        if (arr.GetAt(i).ValueType() != JsonValueType::Object) continue;
                        const auto acc = arr.GetAt(i).GetObject();
                        const bool en = !acc.HasKey(L"enabled") ||
                                        (acc.Lookup(L"enabled").ValueType() == JsonValueType::Boolean &&
                                         acc.Lookup(L"enabled").GetBoolean());
                        if (!en) continue;
                        if (acc.HasKey(L"address") && acc.Lookup(L"address").ValueType() == JsonValueType::String) {
                            emailAddr = universal_lyrics::ToLowerCopy(std::wstring(acc.Lookup(L"address").GetString()));
                            if (!emailAddr.empty()) break;
                        }
                    }
                }
                if (emailAddr.empty() && obj.HasKey(L"emailAddress") &&
                    obj.Lookup(L"emailAddress").ValueType() == JsonValueType::String) {
                    emailAddr = universal_lyrics::ToLowerCopy(std::wstring(obj.Lookup(L"emailAddress").GetString()));
                }
                if (emailAddr.empty()) {
                    for (const wchar_t* k : {L"emailAccount", L"mailAccount", L"imapUser", L"islandEmailUser"}) {
                        if (obj.HasKey(k) && obj.Lookup(k).ValueType() == JsonValueType::String) {
                            emailAddr = universal_lyrics::ToLowerCopy(std::wstring(obj.Lookup(k).GetString()));
                            if (!emailAddr.empty()) break;
                        }
                    }
                }
                const auto atPos = emailAddr.find(L'@');
                if (atPos != std::wstring::npos) {
                    const std::wstring dom = emailAddr.substr(atPos + 1);
                    if (dom.find(L"qq.com") != std::wstring::npos || dom.find(L"foxmail.com") != std::wstring::npos) {
                        webmailUrl = L"https://mail.qq.com";
                    } else if (dom.find(L"163.com") != std::wstring::npos) {
                        webmailUrl = L"https://mail.163.com";
                    } else if (dom.find(L"126.com") != std::wstring::npos) {
                        webmailUrl = L"https://mail.126.com";
                    } else if (dom.find(L"gmail.com") != std::wstring::npos) {
                        webmailUrl = L"https://mail.google.com";
                    } else if (dom.find(L"outlook.com") != std::wstring::npos ||
                               dom.find(L"hotmail.com") != std::wstring::npos ||
                               dom.find(L"live.com") != std::wstring::npos) {
                        webmailUrl = L"https://outlook.live.com/mail/";
                    } else if (dom.find(L"icloud.com") != std::wstring::npos) {
                        webmailUrl = L"https://www.icloud.com/mail";
                    } else if (dom.find(L"sina.") != std::wstring::npos) {
                        webmailUrl = L"https://mail.sina.com.cn";
                    }
                }
            }
        }
        if (!webmailUrl.empty()) {
            ShellExecuteW(nullptr, L"open", webmailUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        if (notification_activation::IsExecutable(exePathFallback)) {
            notification_activation::OpenAsync(owner, notification_activation::Source(exePathFallback));
            return;
        }
        ShellExecuteW(nullptr, L"open", L"https://outlook.live.com/mail/", nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    if (appKey.empty() || appKey == L"wechat") {
        ActivateWeChatWindowSafely(owner, preferredHwnd, exePathFallback);
        return;
    }

    // Item 3 & 4 核心修复（针对 QQ / TIM / 千牛 / 钉钉 / 飞书 / Telegram）：
    // 1) 严禁对 QQNT 隐藏的 Chrome_WidgetWin_1 壳窗跨进程强行 SW_SHOW / SC_RESTORE（会绕过 Electron BrowserWindow.show() 渲染管线重建导致纯白屏！）；
    // 2) 先检查可见窗 → 扫描 HWND_MESSAGE 与顶层托盘回调窗（含 WM_APP+1 id=1/0/2 与双击）→ 每次触发后在 Sleep 后**重新枚举**可见窗口 →
    //    若仍未唤出则走 UIA InvokePattern 触发系统托盘图标（与主程序 TrayBridge Stage B 同源，100% 触发原生重绘绝不白屏！）；
    // 3) 枚举窗口标题一律改用内核直读 InternalGetWindowText，绝不向挂起/最小化 QQ 跨进程同步发 WM_GETTEXT 导致卡死！
    const std::wstring keyCopy = appKey;
    const std::wstring exeCopy = exePathFallback;
    std::thread([owner, keyCopy, preferredHwnd, exeCopy]() {
        AllowSetForegroundWindow(ASFW_ANY);
        const bool isElectronQqFamily = (keyCopy == L"qq" || keyCopy == L"tim");

        auto focusVisibleWin = [&](HWND w) -> bool {
            if (!w || !IsWindow(w) || !IsWindowVisible(w) || IsHungAppWindow(w)) return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (pid != 0) AllowSetForegroundWindow(pid);
            if (IsIconic(w)) {
                ShowWindowAsync(w, SW_RESTORE);
            }
            SetWindowPos(w, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
            BringWindowToTop(w);
            if (!SetForegroundWindow(w) || GetForegroundWindow() != w) {
                SwitchToThisWindow(w, TRUE);
            }
            return true;
        };

        if (notification_activation::MatchesWindow(preferredHwnd, exeCopy) &&
            (GetWindowLongPtrW(preferredHwnd, GWL_STYLE) & WS_DISABLED) == 0) {
            if (focusVisibleWin(preferredHwnd)) return;
        }

        // 需求 2 防线：飞书为标准 Electron 单实例架构，后台隐藏态直接重拉单实例 exe 干净唤醒
        if (keyCopy == L"feishu" || keyCopy == L"lark") {
            std::wstring feishuExe = exeCopy;
            if (feishuExe.empty() || GetFileAttributesW(feishuExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if (snap != INVALID_HANDLE_VALUE) {
                    PROCESSENTRY32W pe{sizeof(pe)};
                    if (Process32FirstW(snap, &pe)) {
                        do {
                            if (_wcsicmp(pe.szExeFile, L"Feishu.exe") == 0 || _wcsicmp(pe.szExeFile, L"Lark.exe") == 0) {
                                if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                                    wchar_t pBuf[MAX_PATH * 2]{};
                                    DWORD pLen = ARRAYSIZE(pBuf);
                                    if (QueryFullProcessImageNameW(hp, 0, pBuf, &pLen) && pLen > 0) {
                                        feishuExe.assign(pBuf, pLen);
                                    }
                                    CloseHandle(hp);
                                    if (!feishuExe.empty()) break;
                                }
                            }
                        } while (Process32NextW(snap, &pe));
                    }
                    CloseHandle(snap);
                }
            }
            notification_activation::OpenAsync(owner, notification_activation::Source(feishuExe));
            return;
        }

        std::unordered_set<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            if (Process32FirstW(snap, &pe)) {
                do {
                    const wchar_t* fn = pe.szExeFile;
                    const bool match =
                        (keyCopy == L"qq" && _wcsicmp(fn, L"QQ.exe") == 0) ||
                        (keyCopy == L"tim" && _wcsicmp(fn, L"TIM.exe") == 0) ||
                        (keyCopy == L"aliworkbench" && (_wcsicmp(fn, L"AliWorkbench.exe") == 0 || _wcsicmp(fn, L"Qianniu.exe") == 0)) ||
                        (keyCopy == L"dingtalk" && _wcsicmp(fn, L"DingTalk.exe") == 0) ||
                        (keyCopy == L"telegram" && _wcsicmp(fn, L"Telegram.exe") == 0);
                    if (match) pids.insert(pe.th32ProcessID);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }

        if (pids.empty()) {
            notification_activation::OpenAsync(owner, notification_activation::Source(exeCopy));
            return;
        }

        struct FindBestWin {
            const std::unordered_set<DWORD>* pids = nullptr;
            std::wstring appKey;
            HWND bestVis = nullptr;
            HWND bestHidden = nullptr;
        };
        auto scanAppWindows = [&]() -> FindBestWin {
            FindBestWin fctx{&pids, keyCopy, nullptr, nullptr};
            EnumWindows(
                [](HWND hw, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<FindBestWin*>(lp);
                    DWORD pid = 0;
                    GetWindowThreadProcessId(hw, &pid);
                    if (c->pids->count(pid) == 0) return TRUE;
                    const LONG_PTR st = GetWindowLongPtrW(hw, GWL_STYLE);
                    const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
                    if ((st & (WS_CHILD | WS_DISABLED)) != 0) return TRUE;
                    if ((ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) != 0) return TRUE;
                    if (!IsWindowVisible(hw) && (ex & WS_EX_NOACTIVATE) != 0) return TRUE;
                    wchar_t cls[96]{}, ttl[160]{};
                    GetClassNameW(hw, cls, ARRAYSIZE(cls));
                    if (wcscmp(cls, L"Chrome_WidgetWin_0") == 0 ||
                        wcscmp(cls, L"Chrome_StatusTrayWindow") == 0 ||
                        wcscmp(cls, L"Electron_NotifyIconHostWindow") == 0) {
                        return TRUE;
                    }
                    if (GetWindow(hw, GW_OWNER) != nullptr) return TRUE;
                    InternalGetWindowText(hw, ttl, ARRAYSIZE(ttl));
                    if (!ttl[0] || wcsstr(ttl, L"Tray") != nullptr || wcsstr(cls, L"Shadow") != nullptr) return TRUE;
                    WINDOWPLACEMENT wp{sizeof(wp)};
                    if (!GetWindowPlacement(hw, &wp) || (wp.rcNormalPosition.right - wp.rcNormalPosition.left) < 240 ||
                        (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) < 180) {
                        return TRUE;
                    }
                    const bool isExactMain = (c->appKey == L"qq" && wcscmp(ttl, L"QQ") == 0) ||
                                             (c->appKey == L"tim" && wcscmp(ttl, L"TIM") == 0);
                    if (IsWindowVisible(hw)) {
                        if (!c->bestVis || isExactMain) c->bestVis = hw;
                    } else {
                        if (!c->bestHidden || isExactMain) c->bestHidden = hw;
                    }
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&fctx));
            return fctx;
        };

        // 0. 已存在可见主窗时直接激活（绝不误发托盘 Toggle 把窗口藏回托盘）
        if (auto pre = scanAppWindows(); pre.bestVis && IsWindowVisible(pre.bestVis)) {
            focusVisibleWin(pre.bestVis);
            return;
        }

        // 1. Stage A1/A2：同时扫描 HWND_MESSAGE 与顶层窗口查找托盘回调窗并精准触发
        auto triggerTrayPass = [&](bool dblClickFallback) -> bool {
            bool sentAny = false;
            auto tryHwnd = [&](HWND h) {
                if (!h || !IsWindow(h)) return;
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (pids.count(pid) == 0) return;
                wchar_t cls[128]{};
                GetClassNameW(h, cls, ARRAYSIZE(cls));
                if (wcscmp(cls, L"Chrome_StatusTrayWindow") == 0 ||
                    wcscmp(cls, L"Electron_NotifyIconHostWindow") == 0) {
                    AllowSetForegroundWindow(pid);
                    for (WPARAM id : {WPARAM{1}, WPARAM{0}, WPARAM{2}}) {
                        if (!dblClickFallback) {
                            PostMessageW(h, WM_APP + 1, id, WM_LBUTTONDOWN);
                            PostMessageW(h, WM_APP + 1, id, WM_LBUTTONUP);
                        } else {
                            PostMessageW(h, WM_APP + 1, id, WM_LBUTTONDBLCLK);
                        }
                    }
                    sentAny = true;
                }
            };
            HWND msgChild = nullptr;
            while ((msgChild = FindWindowExW(HWND_MESSAGE, msgChild, nullptr, nullptr)) != nullptr) {
                tryHwnd(msgChild);
            }
            struct TrayEnumCtx {
                decltype(tryHwnd)* fn;
            } tctx{&tryHwnd};
            EnumWindows(
                [](HWND hw, LPARAM lp) -> BOOL {
                    (*reinterpret_cast<TrayEnumCtx*>(lp)->fn)(hw);
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&tctx));
            return sentAny;
        };

        auto waitAndFocusWoken = [&](int rounds, DWORD sleepMs) -> bool {
            for (int r = 0; r < rounds; ++r) {
                Sleep(sleepMs);
                auto post = scanAppWindows();
                if (post.bestVis && IsWindowVisible(post.bestVis)) {
                    focusVisibleWin(post.bestVis);
                    return true;
                }
            }
            return false;
        };

        if (triggerTrayPass(false) && waitAndFocusWoken(6, 45)) {
            return;
        }
        if (triggerTrayPass(true) && waitAndFocusWoken(5, 45)) {
            return;
        }

        // 2. Stage B：经 UI Automation InvokePattern 触发系统任务栏/溢出区原生托盘图标（与主程序 TrayBridge 同源，100% 触发 QQNT Electron BrowserWindow.show() 重建 GPU 画面，绝不白屏！）
        auto invokeTrayIconUia = [](const std::wstring& keyword) -> bool {
            if (keyword.empty()) return false;
            const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool needUninit = (hrCo == S_OK || hrCo == S_FALSE);
            bool invoked = false;
            winrt::com_ptr<IUIAutomation> uia;
            if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(uia.put()))) &&
                uia) {
                const std::wstring keyLow = universal_lyrics::ToLowerCopy(keyword);
                auto searchRoot = [&](HWND rootHwnd) -> bool {
                    if (!rootHwnd || !IsWindow(rootHwnd)) return false;
                    winrt::com_ptr<IUIAutomationElement> rootEl;
                    if (FAILED(uia->ElementFromHandle(rootHwnd, rootEl.put())) || !rootEl) return false;
                    winrt::com_ptr<IUIAutomationCondition> cond;
                    VARIANT vt{};
                    vt.vt = VT_I4;
                    vt.lVal = UIA_ButtonControlTypeId;
                    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, cond.put())) || !cond) {
                        return false;
                    }
                    winrt::com_ptr<IUIAutomationElementArray> elems;
                    if (FAILED(rootEl->FindAll(TreeScope_Subtree, cond.get(), elems.put())) || !elems) {
                        return false;
                    }
                    int count = 0;
                    elems->get_Length(&count);
                    for (int i = 0; i < count; ++i) {
                        winrt::com_ptr<IUIAutomationElement> el;
                        if (FAILED(elems->GetElement(i, el.put())) || !el) continue;
                        BSTR bName = nullptr;
                        if (SUCCEEDED(el->get_CurrentName(&bName)) && bName) {
                            std::wstring nLow = universal_lyrics::ToLowerCopy(std::wstring(bName, SysStringLen(bName)));
                            SysFreeString(bName);
                            const bool exactOrPrefix =
                                (nLow == keyLow) ||
                                (nLow.rfind(keyLow + L" ", 0) == 0) ||
                                (nLow.rfind(keyLow + L"(", 0) == 0) ||
                                (nLow.rfind(keyLow + L":", 0) == 0) ||
                                (nLow.rfind(keyLow + L"：", 0) == 0) ||
                                (keyLow.size() >= 3 && nLow.find(keyLow) != std::wstring::npos);
                            if (exactOrPrefix) {
                                winrt::com_ptr<IUIAutomationInvokePattern> pat;
                                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(pat.put()))) &&
                                    pat && SUCCEEDED(pat->Invoke())) {
                                    return true;
                                }
                            }
                        }
                    }
                    return false;
                };
                HWND trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
                HWND notifyWnd = trayWnd ? FindWindowExW(trayWnd, nullptr, L"TrayNotifyWnd", nullptr) : nullptr;
                invoked = searchRoot(notifyWnd ? notifyWnd : trayWnd);
                if (!invoked) {
                    HWND overflowWnd = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
                    if (!overflowWnd) overflowWnd = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
                    invoked = searchRoot(overflowWnd);
                }
            }
            if (needUninit) CoUninitialize();
            return invoked;
        };

        std::wstring trayKeyword;
        if (keyCopy == L"qq") trayKeyword = L"QQ";
        else if (keyCopy == L"tim") trayKeyword = L"TIM";
        else if (keyCopy == L"aliworkbench") trayKeyword = L"千牛";
        else if (keyCopy == L"dingtalk") trayKeyword = L"钉钉";
        else if (keyCopy == L"telegram") trayKeyword = L"Telegram";

        if (!trayKeyword.empty() && invokeTrayIconUia(trayKeyword) && waitAndFocusWoken(7, 50)) {
            return;
        }

        // 3. Stage B2：严禁对 QQ/TIM 或 Electron Chrome_WidgetWin_1 隐藏壳窗强行 SW_SHOW（必发白屏！）
        auto finalScan = scanAppWindows();
        if (finalScan.bestVis && IsWindowVisible(finalScan.bestVis)) {
            focusVisibleWin(finalScan.bestVis);
        } else if (!isElectronQqFamily && finalScan.bestHidden) {
            wchar_t hCls[96]{};
            GetClassNameW(finalScan.bestHidden, hCls, ARRAYSIZE(hCls));
            if (wcscmp(hCls, L"Chrome_WidgetWin_1") != 0) {
                ShowWindowAsync(finalScan.bestHidden, SW_SHOW);
                ShowWindowAsync(finalScan.bestHidden, SW_RESTORE);
                SetForegroundWindow(finalScan.bestHidden);
            }
        }
    }).detach();
}

void ActivateWeChatWindowSafely(HWND owner, HWND preferredHwnd, const std::wstring& exePathFallback) {
    auto grantAndFocusWin = [](HWND w) -> bool {
        if (!w || !IsWindow(w) || !IsWindowVisible(w) || IsHungAppWindow(w)) return false;
        DWORD targetPid = 0;
        const DWORD targetTid = GetWindowThreadProcessId(w, &targetPid);
        HWND curFg = GetForegroundWindow();
        const DWORD fgTid = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
        const DWORD myTid = GetCurrentThreadId();

        auto isSafeAttach = [](HWND targetHwnd) -> bool {
            if (!targetHwnd || !IsWindow(targetHwnd) || IsHungAppWindow(targetHwnd)) return false;
            wchar_t clsBuf[96]{};
            if (GetClassNameW(targetHwnd, clsBuf, ARRAYSIZE(clsBuf)) == 0) return false;
            return !tray_wake::IsUnsafeForCrossProcessAttachInputClass(clsBuf);
        };
        bool attachedFg = false;
        bool attachedTarget = false;
        if (fgTid != 0 && fgTid != myTid && isSafeAttach(curFg)) {
            attachedFg = (AttachThreadInput(fgTid, myTid, TRUE) != FALSE);
        }
        if (targetTid != 0 && targetTid != myTid && targetTid != fgTid && isSafeAttach(w)) {
            attachedTarget = (AttachThreadInput(targetTid, myTid, TRUE) != FALSE);
        }

        AllowSetForegroundWindow(ASFW_ANY);
        if (targetPid != 0) AllowSetForegroundWindow(targetPid);

        if (IsIconic(w)) {
            ShowWindowAsync(w, SW_RESTORE);
        } else {
            ShowWindowAsync(w, SW_SHOW);
        }
        SetWindowPos(w, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        BringWindowToTop(w);
        SetForegroundWindow(w);

        if (attachedTarget) AttachThreadInput(targetTid, myTid, FALSE);
        if (attachedFg) AttachThreadInput(fgTid, myTid, FALSE);
        return true;
    };

    if (preferredHwnd && IsWindow(preferredHwnd) && IsWindowVisible(preferredHwnd)) {
        wchar_t cls[96]{}, ttl[128]{};
        GetClassNameW(preferredHwnd, cls, ARRAYSIZE(cls));
        InternalGetWindowText(preferredHwnd, ttl, ARRAYSIZE(ttl));
        if (!IsWeChatAuxiliaryWindow(cls, ttl, true) && grantAndFocusWin(preferredHwnd)) {
            return;
        }
    }

    struct TrayWakeTarget {
        HWND hwnd = nullptr;
        UINT callbackMsg = 0;
        DWORD pid = 0;
    };
    struct FindCtx {
        std::unordered_set<DWORD> pids;
        HWND mainHwnd = nullptr;
        HWND fallbackHwnd = nullptr;
        std::vector<TrayWakeTarget> trayTargets;
    } ctx;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"Weixin.exe") == 0 || _wcsicmp(pe.szExeFile, L"WeChat.exe") == 0) {
                    ctx.pids.insert(pe.th32ProcessID);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    auto inspectTrayHwnd = [&](HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (ctx.pids.count(pid) == 0) return;

        wchar_t cls[128]{}, ttl[160]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        InternalGetWindowText(hwnd, ttl, ARRAYSIZE(ttl));

        // 兼容微信 4.x (WxTrayIconMessageWindow / 0x8385)、Qt 托盘 (0x8065) 与微信 3.9 (WeChatMainWndForPC / WM_USER+1)
        if (wcscmp(ttl, L"WxTrayIconMessageWindow") == 0 ||
            wcsstr(cls, L"WxTrayIconMessageWindowClass") != nullptr) {
            ctx.trayTargets.push_back({hwnd, 0x8385u, pid});
        } else if (wcscmp(ttl, L"QTrayIconMessageWindow") == 0 ||
                   wcsstr(ttl, L"TrayIconMessageWindow") != nullptr ||
                   wcsstr(cls, L"QSystemTrayIconSys") != nullptr) {
            ctx.trayTargets.push_back({hwnd, WM_APP + 101u /*0x8065*/, pid});
        } else if (wcscmp(cls, L"WeChatMainWndForPC") == 0) {
            ctx.trayTargets.push_back({hwnd, WM_USER + 1u /*0x0401*/, pid});
        }
    };

    if (!ctx.pids.empty()) {
        // 关键：微信 4.x 托盘消息窗口常驻于 HWND_MESSAGE 消息树内，EnumWindows 无法枚举，必须同步扫描 HWND_MESSAGE！
        HWND msgChild = nullptr;
        while ((msgChild = FindWindowExW(HWND_MESSAGE, msgChild, nullptr, nullptr)) != nullptr) {
            inspectTrayHwnd(msgChild);
        }

        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<FindCtx*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (c->pids.count(pid) == 0) return TRUE;
                wchar_t cls[128]{}, ttl[160]{};
                GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
                InternalGetWindowText(hwnd, ttl, ARRAYSIZE(ttl));
                if (wcscmp(ttl, L"WxTrayIconMessageWindow") == 0 ||
                    wcsstr(cls, L"WxTrayIconMessageWindowClass") != nullptr) {
                    c->trayTargets.push_back({hwnd, 0x8385u, pid});
                } else if (wcscmp(ttl, L"QTrayIconMessageWindow") == 0 ||
                           wcsstr(ttl, L"TrayIconMessageWindow") != nullptr ||
                           wcsstr(cls, L"QSystemTrayIconSys") != nullptr) {
                    c->trayTargets.push_back({hwnd, WM_APP + 101u, pid});
                } else if (wcscmp(cls, L"WeChatMainWndForPC") == 0) {
                    c->trayTargets.push_back({hwnd, WM_USER + 1u, pid});
                }
                if (IsWindowVisible(hwnd) && !IsWeChatAuxiliaryWindow(cls, ttl, true)) {
                    if (!c->mainHwnd && IsTrueWeChatMainWnd(hwnd)) c->mainHwnd = hwnd;
                    if (!c->fallbackHwnd) c->fallbackHwnd = hwnd;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
    }

    if (ctx.mainHwnd && grantAndFocusWin(ctx.mainHwnd)) return;

    if (!ctx.trayTargets.empty()) {
        const auto targets = ctx.trayTargets;
        const auto alivePids = ctx.pids;
        std::thread([targets, alivePids, grantAndFocusWin]() {
            AllowSetForegroundWindow(ASFW_ANY);
            POINT pt{};
            GetCursorPos(&pt);
            const WPARAM wpPt = MAKEWPARAM(pt.x, pt.y);
            auto tryFocusVisibleMain = [&]() -> bool {
                HWND existing = nullptr;
                EnumWindows(
                    [](HWND hw, LPARAM lp) -> BOOL {
                        if (IsWindowVisible(hw) && IsTrueWeChatMainWnd(hw)) {
                            *reinterpret_cast<HWND*>(lp) = hw;
                            return FALSE;
                        }
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&existing));
                return existing && grantAndFocusWin(existing);
            };

            // 1. 首选单次 NOTIFYICON_VERSION_4 NIN_SELECT (0x0400) 精准唤醒微信 4.x / Qt 托盘
            for (const auto& t : targets) {
                if (!IsWindow(t.hwnd)) continue;
                if (t.pid != 0) AllowSetForegroundWindow(t.pid);
                if (t.callbackMsg == 0x8385u || t.callbackMsg == (WM_APP + 101u)) {
                    PostMessageW(t.hwnd, t.callbackMsg, wpPt, MAKELPARAM(0x0400 /*NIN_SELECT*/, 0));
                } else {
                    PostMessageW(t.hwnd, WM_SYSCOMMAND, SC_RESTORE, 0);
                }
            }
            for (int wait = 0; wait < 7; ++wait) {
                Sleep(45);
                if (tryFocusVisibleMain()) return;
            }

            // 2. 二阶段兜底：仅当未显现时直接查找已登录隐藏主窗恢复，严禁对存活微信进程调 ShellExecuteW 弹新登录窗！
            struct HiddenFind {
                const std::unordered_set<DWORD>* pids = nullptr;
                HWND found = nullptr;
            } hf{&alivePids, nullptr};
            EnumWindows(
                [](HWND hw, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<HiddenFind*>(lp);
                    DWORD p = 0;
                    GetWindowThreadProcessId(hw, &p);
                    if (c->pids->count(p) == 0) return TRUE;
                    if (IsTrueWeChatMainWnd(hw)) {
                        c->found = hw;
                        return FALSE;
                    }
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&hf));
            if (hf.found && IsWindow(hf.found)) {
                DWORD p = 0;
                GetWindowThreadProcessId(hf.found, &p);
                if (p != 0) AllowSetForegroundWindow(p);
                PostMessageW(hf.found, WM_SYSCOMMAND, SC_RESTORE, 0);
                ShowWindowAsync(hf.found, SW_SHOW);
                ShowWindowAsync(hf.found, SW_RESTORE);
                Sleep(60);
                grantAndFocusWin(hf.found);
            }
        }).detach();
        return;
    }

    if (ctx.fallbackHwnd && grantAndFocusWin(ctx.fallbackHwnd)) return;
    // 铁律：仅在微信进程完全未运行（ctx.pids.empty()）时才允许冷启动 Weixin.exe，绝不对已登录微信弹出新登录窗！
    if (ctx.pids.empty()) {
        notification_activation::OpenAsync(owner, notification_activation::Source(exePathFallback));
    }
}

// Manual duplicate-launch commands may target the same installed companion only.
// Automatic host control never falls back to this path.
HWND MatchingManualIsland() {
    const auto window = island_ipc::FindIslandWindow();
    return island_ipc::MatchPeerWindow(window, island_ipc::WindowPid(window), island_ipc::Image::Self) ? window : nullptr;
}

#ifdef MACDOCK_INTERNAL_VERIFY
struct IslandProbeState {
    bool injecting = false, captured = false, unexpected = false;
    bool failCanvasBind = false, focusFixture = false;
    int presented = 0, requests = 0;
    std::wstring key, ticket;
    notification_activation::Target source;
    notification_activation::Route route{};
};
#endif

class StandaloneIslandApp {
public:
    bool Initialize(HINSTANCE hInst, const island_ipc::ManagedLaunch& managed) {
        m_hInst = hInst;
        m_managed = managed;
        if (managed.parent) {
            m_stopEvent = managed.stop;  // borrowed; never reset a shutdown requested before window creation
            if (!managed.Active()) return false;
        } else {
            const auto stopEvName = island_ipc::ResolveStopEventName();
            m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, stopEvName.c_str());
            if (!m_stopEvent) return false;
            ResetEvent(m_stopEvent);
        }

        // 创建 Windows 10/11 原生高精度等待定时器 (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x00000002)，支撑真 240Hz (4.166ms) 帧率
        m_highResTimer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/,
                                                TIMER_ALL_ACCESS);
        if (!m_highResTimer) {
            m_highResTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }

        QueryPerformanceFrequency(&m_qpcFreq);
        QueryPerformanceCounter(&m_lastFrameQpc);

        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts,
                                     reinterpret_cast<void**>(m_d2dFactory.put())))) {
            return false;
        }
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(m_dwrite.put())))) {
            return false;
        }
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m_wic.put()));

        // 先加载本地灵动岛状态（位置/暂存文件），再以 config.json 为权威配置源覆盖 islandStyle / islandAutoCollapse / useAppleFont 等！
        LoadIslandStateFromDisk();
        LoadConfigFromDisk(true);
        RebuildTextFormats();
        UpdateMonitorDpi();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = hInst;
        wc.lpfnWndProc = &StandaloneIslandApp::WndProc;
        wc.lpszClassName = kIslandWndClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        RegisterClassExW(&wc);

        m_widthSpr.Snap(216.0f);
        m_heightSpr.Snap(36.0f);
        m_expandSpr.Snap(0.0f);
        m_dropletSpr.Snap(0.0f);

        const std::wstring wndTitle = island_ipc::ResolveIslandWindowTitle();
        m_hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_ACCEPTFILES,
            kIslandWndClass, wndTitle.c_str(), WS_POPUP,
            0, 0, 10, 10, nullptr, nullptr, hInst, this);
        if (!m_hwnd) return false;
        m_lyricBridge->hwnd.store(m_hwnd);
        ImmAssociateContext(m_hwnd, nullptr);
        DragAcceptFiles(m_hwnd, TRUE);
        ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);

        int initCx = 0, initTopY = 0;
        ComputeTargetWindowAnchor(static_cast<int>(kCanvasWidthDip * m_dpiScale),
                                  static_cast<int>(kCanvasHeightDip * m_dpiScale), initCx, initTopY);
        m_winXSpr.Snap(static_cast<float>(initCx));
        m_winYSpr.Snap(static_cast<float>(initTopY));

        ConsumeExternalLiveEventFile();
        StartHostPipeClient();
        StartBackgroundMediaWorker();
        UpdateTargetDimensions();
        RenderAndPresent();

        SetTimer(m_hwnd, kTimerLowFreqPoll, 450, nullptr);
        return true;
    }

    // 240Hz (4.166ms) 高精度事件驱动主循环：形变期 240Hz、音乐律动 60Hz、纯 HUD/静态态降频至 50~150ms，静止期 0% CPU 内核等待
    int RunMessageLoop() {
        MSG msg{};
        const auto stopping = [this] {
            return m_managed.parent ? !m_managed.Active() : WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0;
        };
        while (!stopping()) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    return static_cast<int>(msg.wParam);
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            if (stopping()) break;

            const int64_t nextDue100ns = StepFrame240Hz();
            if (stopping()) break;

            if (nextDue100ns < 0 && m_highResTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = nextDue100ns;
                SetWaitableTimer(m_highResTimer, &due, 0, nullptr, nullptr, FALSE);
                HANDLE handles[3]{m_stopEvent};
                DWORD hCount = 1;
                if (m_managed.parent) handles[hCount++] = m_managed.parent;
                const DWORD stopCount = hCount;
                handles[hCount++] = m_highResTimer;
                const DWORD maxWaitMs =
                    std::clamp<DWORD>(static_cast<DWORD>((-nextDue100ns) / 10000LL + 12LL), 16u, 200u);
                const DWORD wr =
                    MsgWaitForMultipleObjectsEx(hCount, handles, maxWaitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                if (wr < stopCount) break;
            } else {
                // 静止态零 CPU 休眠，m_stopEvent 置位可 0ms 瞬时唤醒退出
                HANDLE handles[2]{m_stopEvent, m_managed.parent};
                const DWORD hCount = m_managed.parent ? 2 : 1;
                const DWORD wr = MsgWaitForMultipleObjectsEx(hCount, handles, 240, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                if (wr < hCount) break;
                QueryPerformanceCounter(&m_lastFrameQpc);
            }
        }
        // 通过 m_stopEvent 0ms 跳出时，显式落盘状态并先于 DIB/GDI 析构销毁窗口
        SaveShutdownStateOnce();
        if (m_hwnd && IsWindow(m_hwnd)) {
            DestroyWindow(m_hwnd);
        }
        return 0;
    }

    void StopWorkers() noexcept {
        m_workerStop.store(true);
        m_mediaStop->Signal();
        if (m_lyricBridge) {
            m_lyricBridge->stop.store(true);
            m_lyricBridge->hwnd.store(nullptr);
        }
        if (m_stopEvent) SetEvent(m_stopEvent);
    }

    ~StandaloneIslandApp() {
        StopWorkers();
        // The pipe reader is the only owner allowed to close its handle.
        if (m_pipeThread.joinable()) m_pipeThread.join();
        if (m_mediaThread.joinable()) m_mediaThread.join();
        SaveShutdownStateOnce();
        if (m_hwnd && IsWindow(m_hwnd)) {
            DestroyWindow(m_hwnd);
        }
        if (m_highResTimer) CloseHandle(m_highResTimer);
        if (m_stopEvent && !m_managed.parent) CloseHandle(m_stopEvent);
        ReleaseDib();
    }

private:
#ifdef MACDOCK_INTERNAL_VERIFY
    friend struct IslandOfflineProbe;
    IslandProbeState* m_probe = nullptr;
#endif
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        StandaloneIslandApp* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<StandaloneIslandApp*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<StandaloneIslandApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
#ifdef MACDOCK_INTERNAL_VERIFY
        if (self && self->m_probe &&
            (!self->m_probe->injecting || (msg != kMsgHostPipeEvent && msg != WM_LBUTTONDOWN &&
                                          msg != WM_LBUTTONUP && msg != WM_CANCELMODE && msg != WM_MOUSEWHEEL))) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
#endif
        return self ? self->HandleMessage(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    CompactMode GetCompactMode() const {
        return static_cast<CompactMode>(std::clamp(m_compactMode.load(), 0, 3));
    }

    void SetCompactMode(CompactMode mode) {
        m_compactMode.store(static_cast<int>(mode));
    }

    void ResetCustomPosition() {
        m_hasCustomPos = false;
        m_customCenterX = -1;
        m_customTopY = -1;
    }

    void ApplyPendingUiActions() {
        if (m_pendingCollapseForAlert.exchange(false)) {
            m_expanded = false;
            m_hoverConfirmed = false;
            m_hoverEnterTickMs = 0;
        }
        std::vector<SharedLyricBridge::PendingFavoriteResult> favs;
        if (m_lyricBridge) {
            std::lock_guard<std::mutex> lk(m_lyricBridge->favMutex);
            favs.swap(m_lyricBridge->pendingFavorites);
        }
        for (const auto& f : favs) {
            if (f.updateLiked) {
                SetCurrentTrackLiked(f.title, f.artist, f.nowLiked);
                SaveIslandStateToDisk();
            }
            if (!f.tip.empty()) {
                TriggerHud(HudKind::MusicFavorite, f.tip, 100, f.durationMs);
            }
        }
    }

    // 返回值：负数为 100ns 相对等待间隔（-41660=240Hz, -160000=60Hz, -600000~-1200000=降频节能），0 表示静止休眠
    int64_t StepFrame240Hz() {
        ApplyPendingUiActions();
        if (m_fullscreenHidden.load()) return 0LL;

        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        float dt = static_cast<float>(nowQpc.QuadPart - m_lastFrameQpc.QuadPart) /
                   static_cast<float>(m_qpcFreq.QuadPart);
        m_lastFrameQpc = nowQpc;
        dt = std::clamp(dt, 0.001f, 0.033f);

        const uint64_t nowMs = GetTickCount64();

        // 实时精确检测光标是否位于灵动岛实体区域内（解决分层透明窗口 WM_MOUSELEAVE 偶发漏触发问题）
        POINT curPt{};
        GetCursorPos(&curPt);
        const float curDipX = (static_cast<float>(curPt.x) - m_winXSpr.value) / std::max(1.0f, m_dpiScale);
        const float curDipY = (static_cast<float>(curPt.y) - m_winYSpr.value) / std::max(1.0f, m_dpiScale);
        const bool inThinLine = (m_lineSpr.value > 0.45f);
        // UX-06：收紧顶部微光线态热区（避免划过浏览器顶部标签页时误触展开）
        const float padX = inThinLine ? 4.0f : ((m_expanded || m_hoverConfirmed) ? 10.0f : 4.0f);
        const float padTop = inThinLine ? 2.0f : ((m_expanded || m_hoverConfirmed) ? 10.0f : 4.0f);
        const float padBot = inThinLine ? 2.0f : ((m_expanded || m_hoverConfirmed) ? 10.0f : 4.0f);
        const bool inMainPill = (curDipX >= m_pillRcDip.left - padX && curDipX <= m_pillRcDip.right + padX &&
                                 curDipY >= m_pillRcDip.top - padTop && curDipY <= m_pillRcDip.bottom + padBot);
        const bool inDroplet = (m_dropletRcDip.right > m_dropletRcDip.left) &&
                               (curDipX >= m_dropletRcDip.left - 4.0f && curDipX <= m_dropletRcDip.right + 4.0f &&
                                curDipY >= m_dropletRcDip.top - 4.0f && curDipY <= m_dropletRcDip.bottom + 4.0f);
        const bool cursorInIsland = inMainPill || inDroplet;

        const bool cursorMoved =
            (std::fabs(curDipX - m_cursorDipX) > 0.5f || std::fabs(curDipY - m_cursorDipY) > 0.5f);
        m_cursorDipX = curDipX;
        m_cursorDipY = curDipY;
        const bool msgDropletNow = IsMsgDropletAlertActive(nowMs);
        const bool hudKindIsInteractiveAlert =
            (nowMs < m_hudExpireMs.load()) &&
            (static_cast<HudKind>(m_hudKindAtomic.load()) == HudKind::WeChat ||
             static_cast<HudKind>(m_hudKindAtomic.load()) == HudKind::NewEmail);

        // 若右侧圆形应用消息图标正在显示，节流检测对应应用是否已被切到前台处理；一旦用户已查看处理，立即收起消失！
        if (msgDropletNow) {
            CheckAndClearDropletIfForegroundHandled(nowMs);
        }

        if (cursorInIsland) {
            m_pointerInside = true;
            m_outsideSinceMs = 0;
            // 提醒可直接点击，已读摘要过期后主岛仍可悬停展开。侧边图标单独处理。
            if (hudKindIsInteractiveAlert || inDroplet) {
                m_hoverConfirmed = false;
                m_hoverEnterTickMs = nowMs;
                if (hudKindIsInteractiveAlert && m_hudExpireMs.load() < nowMs + 2200) {
                    m_hudExpireMs.store(nowMs + 2200);
                }
            } else if (nowMs < m_suppressHoverUntilMs || m_clickOnlyExpand) {
                m_hoverConfirmed = false;
                m_hoverEnterTickMs = nowMs;
            } else if (m_inGameOrFullscreen && m_autoLineMode) {
                m_hoverConfirmed = false;
                m_hoverEnterTickMs = nowMs;
            } else {
                if (m_hoverEnterTickMs == 0) m_hoverEnterTickMs = nowMs;
                if (!m_hoverConfirmed && (nowMs - m_hoverEnterTickMs >= 260)) {
                    m_hoverConfirmed = true;
                }
            }
            m_expandGraceUntilMs = 0;
        } else {
            m_pointerInside = false;
            m_hoverEnterTickMs = 0;
            if (m_outsideSinceMs == 0) m_outsideSinceMs = nowMs;

            if ((m_expanded || m_hoverConfirmed) && !m_lbtnDown && !m_inContextMenu) {
                const bool graceExpired = (nowMs >= m_expandGraceUntilMs);
                const bool clickedOutside = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                if (((m_autoCollapse || !m_expanded) && graceExpired && (nowMs - m_outsideSinceMs >= 380)) ||
                    (clickedOutside && (nowMs - m_outsideSinceMs >= 120))) {
                    m_expanded = false;
                    m_hoverConfirmed = false;
                }
            }
        }

        FinishFocusIfDue(nowMs);

        UpdateTargetDimensions();

        const int canvasWPx = static_cast<int>(std::ceil(kCanvasWidthDip * m_dpiScale));
        const int canvasHPx = static_cast<int>(std::ceil(kCanvasHeightDip * m_dpiScale));
        int targetWinX = 0, targetWinY = 0;
        ComputeTargetWindowAnchor(canvasWPx, canvasHPx, targetWinX, targetWinY);
        m_winXSpr.target = static_cast<float>(targetWinX);
        m_winYSpr.target = static_cast<float>(targetWinY);

        const bool wMoved = m_widthSpr.Step(dt, 0.16f, 0.80f, 0.08f, 0.50f);
        const bool hMoved = m_heightSpr.Step(dt, 0.16f, 0.80f, 0.08f, 0.50f);
        const bool eMoved = m_expandSpr.Step(dt, 0.15f, 0.84f, 0.004f, 0.02f);
        const bool dMoved = m_dropletSpr.Step(dt, 0.18f, 0.78f, 0.004f, 0.02f);
        const bool lMoved = m_lineSpr.Step(dt, 0.18f, 0.84f, 0.004f, 0.02f);
        const bool hpMoved = m_heartPulseSpr.Step(dt, 0.13f, 0.62f, 0.004f, 0.02f);
        if (m_heartPulseSpr.target > 1.01f && std::fabs(m_heartPulseSpr.value - m_heartPulseSpr.target) < 0.04f) {
            m_heartPulseSpr.target = 1.0f;
        }
        const bool xMoved = m_dragging ? false : m_winXSpr.Step(dt, 0.14f, 0.86f, 0.10f, 0.50f);
        const bool yMoved = m_dragging ? false : m_winYSpr.Step(dt, 0.14f, 0.86f, 0.10f, 0.50f);

        const bool springsMoving = wMoved || hMoved || eMoved || dMoved || lMoved || hpMoved || xMoved || yMoved;
        const bool hudActive = (nowMs < m_hudExpireMs.load());
        const bool dropletAlertActive = IsMsgDropletAlertActive(nowMs);
        const bool dropletTimedPulse = (nowMs < m_msgDropletExpireMs.load());
        const bool mediaPlaying = m_mediaPlaying.load();
        const bool audioActive = mediaPlaying && (m_audioPeak.load() > 0.012f);
        const bool mediaDirty = m_lyricBridge->mediaUpdated.exchange(false);
        const bool metricsDirty = m_metricsDirty.exchange(false);
        if (audioActive || mediaPlaying || m_expanded || m_hoverConfirmed) {
            m_lyricScrollPhase += dt * 28.0f;
        }

        // BUG-P2-28 + BUG 4 持久水滴低功耗分层调度：
        // 1) 弹簧形变期：240Hz (4.166ms)
        // 2) 音乐律动期：60Hz (16ms)
        // 3) 持久未读微信/消息水滴静息态：仅 250ms 轻量前台检测，不重复重绘 D2D，保持极低 CPU；
        //    收到新消息/悬停/点击时立即高刷响应！
        const bool hoverPending = inMainPill && !inDroplet && !hudKindIsInteractiveAlert &&
                                  !m_clickOnlyExpand && !m_hoverConfirmed && !m_expanded && m_hoverEnterTickMs > 0;
        const bool musicDynamic = audioActive || mediaPlaying;
        const bool lowFreqActive = hudActive || dropletTimedPulse || m_focus.running || m_expanded || m_hoverConfirmed ||
                                   hoverPending;
        const uint64_t steadyIntervalMs = musicDynamic ? 16ULL : 120ULL;
        bool shouldDrawFrame = springsMoving || mediaDirty || metricsDirty ||
                               (cursorMoved && (m_expanded || m_hoverConfirmed || hudKindIsInteractiveAlert || inDroplet));
        if (!shouldDrawFrame && (musicDynamic || hudActive || dropletTimedPulse || m_focus.running)) {
            if (nowMs - m_lastSteadyPresentMs >= steadyIntervalMs) {
                shouldDrawFrame = true;
            }
        }
        if (shouldDrawFrame) {
            m_lastSteadyPresentMs = nowMs;
            RenderAndPresent();
        }

        if (springsMoving) return -41660LL;         // 240Hz (4.166ms)
        if (musicDynamic) return -160000LL;         // 60Hz (16ms)
        if (hoverPending) return -500000LL;         // 50ms（悬停展开计时响应）
        if (lowFreqActive) {
            return (m_expanded || m_hoverConfirmed || hudActive || dropletTimedPulse) ? -800000LL : -1500000LL;
        }
        if (dropletAlertActive) return -2500000LL;  // 250ms 轻量监测前台切回处理，0 重绘开销
        return 0LL;                                 // 静止休眠
    }

    void TriggerHud(HudKind kind, const std::wstring& text, int pct, uint64_t durationMs = 1850,
                    HWND targetHwnd = nullptr, const std::wstring& appKey = L"",
                    const std::wstring& exePath = L"") {
        {
            std::lock_guard<std::mutex> lk(m_hudMutex);
            if (m_hudKind == HudKind::WeChat || m_hudKind == HudKind::NewEmail) m_alertPress.Changed();
            m_hudKind = kind;
            m_hudText = text;
            m_hudPct = std::clamp(pct, 0, 100);
            if (!appKey.empty()) m_hudAppKey = appKey;
            else if (kind == HudKind::WeChat) m_hudAppKey = L"wechat";
            else if (kind == HudKind::NewEmail) m_hudAppKey = L"mail";
            else m_hudAppKey.clear();
            m_hudAppExePath = exePath;
            m_hudTargetHwnd = targetHwnd;
            m_hudKindAtomic.store(static_cast<int>(kind));
            m_hudExpireMs.store(GetTickCount64() + durationMs);
        }
        m_lyricBridge->mediaUpdated.store(true);
        if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
            PostMessageW(hw, kMsgLyricUpdated, 0, 0);
        }
    }

    // 由 m_hudMutex 保护，摘要、图标和点击目标必须来自同一条提醒。
    void PresentInboxLocked() {
        m_alertPress.Changed();
        const auto& a = m_inbox.Top();
        const auto until = GetTickCount64() + 5200;
        m_msgDropletAppKey = m_hudAppKey = a.key;
        m_msgDropletAppName = a.name;
        m_msgDropletExePath = m_hudAppExePath = a.exe;
        m_msgDropletTargetHwnd = m_hudTargetHwnd = reinterpret_cast<HWND>(a.window);
        m_hudKind = a.key == L"mail" ? HudKind::NewEmail : HudKind::WeChat;
        m_hudText = a.text;
        m_hudPct = 100;
        m_hudKindAtomic.store(static_cast<int>(m_hudKind));
        m_msgDropletPending.store(true);
        m_msgDropletExpireMs.store(until);
        m_hudExpireMs.store(until);
        m_pendingCollapseForAlert.store(true);
    }

    void TriggerIncomingAppAlert(const std::wstring& key, const std::wstring& name,
                                 const std::wstring& exe, const std::wstring& text,
                                 HWND target = nullptr, bool detailed = false, const std::wstring& ticket = {}) {
        {
            std::lock_guard<std::mutex> lk(m_hudMutex);
            SYSTEMTIME local{};
            GetLocalTime(&local);
            if (!m_wechatAlertEnabled.load() || m_fullscreenHidden.load() ||
                notif_layout::EvaluateNotificationSilence(name, key, exe, m_muted, m_dnd, m_quiet,
                    m_quietStart, m_quietEnd, local.wHour * 60 + local.wMinute).suppressBanner) return;
            if (!m_inbox.Push({key, name, exe, text,
                    reinterpret_cast<uintptr_t>(target), GetTickCount64(), detailed, ticket})) return;
            PresentInboxLocked();
        }
        m_lyricBridge->mediaUpdated.store(true);
        if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load())
            PostMessageW(hw, kMsgLyricUpdated, 0, 0);
    }

    bool ClearDropletForApp(const std::wstring& appKey, std::wstring* clickedTicket = nullptr) {
        bool cleared = false;
        {
            std::lock_guard<std::mutex> lk(m_hudMutex);
            if (clickedTicket) {
                if (appKey.empty() || !m_alertPress.Matches() || !m_inbox.Count() || m_inbox.Top().key != appKey)
                    return false;
                *clickedTicket = m_inbox.Top().ticket;
            }
            const auto count = m_inbox.Count();
            m_inbox.Remove(appKey);
            cleared = count != m_inbox.Count();
            if (appKey.empty() || m_msgDropletAppKey == appKey) {
                m_alertPress.Changed();
                m_msgDropletPending.store(false);
                m_msgDropletExpireMs.store(0);
                m_msgDropletTargetHwnd = nullptr;
                m_msgDropletExePath.clear();
                m_msgDropletAppKey.clear();
                if (m_hudKind == HudKind::WeChat || m_hudKind == HudKind::NewEmail) {
                    m_hudExpireMs.store(0);
                    m_hudText.clear();
                    m_hudTargetHwnd = nullptr;
                    m_hudAppExePath.clear();
                    m_hudAppKey.clear();
                }
                if (m_inbox.Count()) PresentInboxLocked();
            }
        }
        if (cleared) {
            m_lyricBridge->mediaUpdated.store(true);
            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                PostMessageW(hw, kMsgLyricUpdated, 0, 0);
            }
        }
        return true;
    }

    void CheckAndClearDropletIfForegroundHandled(uint64_t nowMs) {
        HWND fg = GetForegroundWindow();
        if (!fg || fg == m_hwnd) return;
        // BUG-P2-28: 节流至 150ms 或仅在前台窗口句柄变化时查询进程名，避免每帧 OpenProcess 开销
        if (fg == m_lastCheckedFgHwnd && (nowMs - m_lastFgCheckMs < 150ULL)) return;
        m_lastCheckedFgHwnd = fg;
        m_lastFgCheckMs = nowMs;

        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid <= 4) return;

        std::wstring curAppKey;
        HWND targetHwnd = nullptr;
        {
            std::lock_guard<std::mutex> lk(m_hudMutex);
            curAppKey = m_msgDropletAppKey;
            targetHwnd = m_msgDropletTargetHwnd;
        }
        if (curAppKey.empty()) return;
        if (targetHwnd && fg == targetHwnd) {
            ClearDropletForApp(curAppKey);
            return;
        }

        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fgPid)) {
            wchar_t buf[MAX_PATH * 2]{};
            DWORD sz = ARRAYSIZE(buf);
            if (QueryFullProcessImageNameW(hp, 0, buf, &sz) && sz > 0) {
                const wchar_t* fn = wcsrchr(buf, L'\\');
                fn = fn ? (fn + 1) : buf;
                const bool matched =
                    (curAppKey == L"wechat" && (_wcsicmp(fn, L"Weixin.exe") == 0 || _wcsicmp(fn, L"WeChat.exe") == 0)) ||
                    (curAppKey == L"qq" && _wcsicmp(fn, L"QQ.exe") == 0) ||
                    (curAppKey == L"tim" && _wcsicmp(fn, L"TIM.exe") == 0) ||
                    (curAppKey == L"aliworkbench" && (_wcsicmp(fn, L"AliWorkbench.exe") == 0 || _wcsicmp(fn, L"Qianniu.exe") == 0)) ||
                    (curAppKey == L"dingtalk" && _wcsicmp(fn, L"DingTalk.exe") == 0) ||
                    (curAppKey == L"feishu" && (_wcsicmp(fn, L"Feishu.exe") == 0 || _wcsicmp(fn, L"Lark.exe") == 0)) ||
                    (curAppKey == L"telegram" && _wcsicmp(fn, L"Telegram.exe") == 0) ||
                    (curAppKey == L"mail" && (_wcsicmp(fn, L"olk.exe") == 0 || _wcsicmp(fn, L"OUTLOOK.EXE") == 0 ||
                                              _wcsicmp(fn, L"Foxmail.exe") == 0 || _wcsicmp(fn, L"thunderbird.exe") == 0));
                if (matched) {
                    CloseHandle(hp);
                    ClearDropletForApp(curAppKey);
                    return;
                }
            }
            CloseHandle(hp);
        }
    }

    void RebuildTextFormats() {
        if (!m_dwrite) return;
        const std::wstring fontName = ResolveIslandFontFamily(m_dwrite.get(), m_useAppleFont);
        m_fmtTitle = nullptr;
        m_fmtSub = nullptr;
        m_fmtBigTimer = nullptr;
        m_fmtTab = nullptr;
        m_dwrite->CreateTextFormat(fontName.c_str(), nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, 12.5f, L"zh-CN", m_fmtTitle.put());
        m_dwrite->CreateTextFormat(fontName.c_str(), nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, 11.0f, L"zh-CN", m_fmtSub.put());
        m_dwrite->CreateTextFormat(fontName.c_str(), nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, 23.0f, L"zh-CN", m_fmtBigTimer.put());
        m_dwrite->CreateTextFormat(fontName.c_str(), nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                   DWRITE_FONT_STRETCH_NORMAL, 10.5f, L"zh-CN", m_fmtTab.put());
        for (auto* fmt : {m_fmtTitle.get(), m_fmtSub.get(), m_fmtTab.get()}) {
            if (fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                winrt::com_ptr<IDWriteInlineObject> ell;
                m_dwrite->CreateEllipsisTrimmingSign(fmt, ell.put());
                fmt->SetTrimming(&trim, ell.get());
            }
        }
        if (m_fmtBigTimer) {
            m_fmtBigTimer->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_fmtBigTimer->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (m_fmtTab) {
            m_fmtTab->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_fmtTab->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    void CloseHostPipeHandle() {
        const auto handle = m_pipeWriter.Detach();
        m_hostMode.Disconnected();
        if (handle != INVALID_HANDLE_VALUE) {
            CancelIoEx(handle, nullptr);
            CloseHandle(handle);
        }
    }

    bool SendHostPipeFrame(const std::string& frame) {
        return m_pipeWriter.Send(frame);
    }

    void StartHostPipeClient() {
        m_pipeThread = std::thread([this]() {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            const std::wstring pipeName = island_ipc::ResolvePipeName();
            while (!m_workerStop.load()) {
                HANDLE hPipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                           OPEN_EXISTING, 0, nullptr);
                ULONG server = 0;
                if (hPipe != INVALID_HANDLE_VALUE &&
                    (!GetNamedPipeServerProcessId(hPipe, &server) ||
                     (m_managed.parent ? (server != m_managed.hostPid || !m_managed.Active())
                                       : !island_ipc::MatchImage(server, island_ipc::Image::Host)))) {
                    CloseHandle(hPipe);
                    hPipe = INVALID_HANDLE_VALUE;
                }
                if (hPipe != INVALID_HANDLE_VALUE && !m_pipeWriter.Bind(hPipe)) {
                    CloseHandle(hPipe);
                    hPipe = INVALID_HANDLE_VALUE;
                }
                if (hPipe == INVALID_HANDLE_VALUE) {
                    if (m_stopEvent) {
                        if (WaitForSingleObject(m_stopEvent, 900) == WAIT_OBJECT_0) break;
                    } else {
                        Sleep(900);
                    }
                    continue;
                }
                std::string accum;
                char buf[4096]{};
                while (!m_workerStop.load() && m_pipeWriter.Connected()) {
                    DWORD avail = 0;
                    if (!PeekNamedPipe(hPipe, nullptr, 0, nullptr, &avail, nullptr)) {
                        break;
                    }
                    if (avail == 0) {
                        if (m_stopEvent && WaitForSingleObject(m_stopEvent, 50) == WAIT_OBJECT_0) break;
                        continue;
                    }
                    DWORD got = 0;
                    if (!ReadFile(hPipe, buf, std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) ||
                        got == 0) {
                        break;
                    }
                    accum.append(buf, got);
                    size_t nl = std::string::npos;
                    while ((nl = accum.find('\n')) != std::string::npos) {
                        std::string line = accum.substr(0, nl);
                        accum.erase(0, nl + 1);
                        if (line.empty()) continue;
                        JsonObject obj{nullptr};
                        if (!JsonObject::TryParse(Utf8ToWide(line), obj) || !obj.HasKey(L"t") ||
                            obj.Lookup(L"t").ValueType() != JsonValueType::String) {
                            continue;
                        }
                        const std::wstring typ(obj.Lookup(L"t").GetString());
                        if (typ == L"evt" || typ == L"clr") {
                            if (typ == L"evt") {
                                m_pipeActions.Event(std::move(line));
                            } else {
                                if (!obj.HasKey(L"appKey") || obj.Lookup(L"appKey").ValueType() != JsonValueType::String)
                                    continue;
                                std::wstring key(obj.Lookup(L"appKey").GetString());
                                if (key.empty()) continue;
                                m_pipeActions.Clear(std::move(key));
                            }
                            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                                PostMessageW(hw, kMsgHostPipeEvent, 0, 0);
                            }
                        } else if (typ == L"game" && obj.HasKey(L"v") &&
                                   obj.Lookup(L"v").ValueType() == JsonValueType::Boolean) {
                            const bool active = obj.Lookup(L"v").GetBoolean();
                            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                                PostMessageW(hw, WM_APP + 215, active ? 1 : 0, m_hostMode.Stamp());
                            }
                        } else if (typ == L"media") {
                            auto rdS = [&](const wchar_t* k) -> std::wstring {
                                return (obj.HasKey(k) && obj.Lookup(k).ValueType() == JsonValueType::String)
                                           ? std::wstring(obj.Lookup(k).GetString())
                                           : L"";
                            };
                            auto rdB = [&](const wchar_t* k) -> bool {
                                return obj.HasKey(k) && obj.Lookup(k).ValueType() == JsonValueType::Boolean &&
                                       obj.Lookup(k).GetBoolean();
                            };
                            auto rdN = [&](const wchar_t* k) -> double {
                                return (obj.HasKey(k) && obj.Lookup(k).ValueType() == JsonValueType::Number)
                                           ? obj.Lookup(k).GetNumber()
                                           : 0.0;
                            };
                            const bool hasS = rdB(L"has");
                            const bool playing = rdB(L"play");
                            const std::wstring title = rdS(L"title");
                            const std::wstring artist = rdS(L"artist");
                            const std::wstring src = rdS(L"src");
                            const double posSec = rdN(L"pos");
                            const double durSec = rdN(L"dur");
                            const uint32_t artRev = static_cast<uint32_t>(island_state::Unsigned(rdN(L"artRev"),UINT32_MAX));
                            const std::wstring curL = rdS(L"curL");
                            const std::wstring nextL = rdS(L"nextL");
                            m_lastHostMediaMs.store(GetTickCount64(), std::memory_order_release);
                            const uint32_t prevArtRev = m_lastHostArtRev.exchange(artRev, std::memory_order_acq_rel);
                            bool needImmediateCoverRefresh = (artRev != prevArtRev && hasS);
                            {
                                std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
                                ++m_lyricBridge->hostSequence;
                                m_mediaPlaying.store(hasS && playing);
                                const auto pipeTrackKey = SharedLyricBridge::TrackKey(hasS,title,artist,src);
                                if (!m_lyricBridge->Matches(hasS,title,artist,src)) {
                                    needImmediateCoverRefresh = hasS;
                                    m_lyricBridge->ResetTrack(pipeTrackKey);
                                }
                                const double effDur =
                                    (durSec > 1.0) ? durSec : m_lyricBridge->fallbackLyricsDurationSec;
                                const double syncedPos = m_lyricBridge->islandTimeline.SyncExternal(
                                    pipeTrackKey, playing, posSec, effDur, std::chrono::steady_clock::now());
                                m_lyricBridge->media.hasSession = hasS;
                                m_lyricBridge->media.playing = playing;
                                m_lyricBridge->media.title = title;
                                m_lyricBridge->media.artist = artist;
                                m_lyricBridge->media.sourceApp = src;
                                m_lyricBridge->media.positionSec = syncedPos;
                                m_lyricBridge->media.durationSec = effDur;
                                m_lyricBridge->hostLyricsVisible = !curL.empty() || !nextL.empty();
                                if (m_lyricBridge->hostLyricsVisible || m_lyricBridge->lyricLines.empty()) {
                                    m_lyricBridge->media.inlineLyric = curL;
                                    m_lyricBridge->media.nextLyric = nextL;
                                } else {
                                    universal_lyrics::PickSyncedLyricAt(m_lyricBridge->lyricLines, syncedPos + 0.09,
                                                                        m_lyricBridge->media.inlineLyric,
                                                                        m_lyricBridge->media.nextLyric);
                                }
                                m_lyricBridge->mediaUpdated.store(true);
                            }
                            if (needImmediateCoverRefresh) {
                                m_forceMediaPoll.store(true, std::memory_order_release);
                            }
                            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                                PostMessageW(hw, kMsgLyricUpdated, 0, 0);
                            }
                        }
                    }
                    if (accum.size() > 131072) accum.clear();
                }

                CloseHostPipeHandle();
            }
            winrt::uninit_apartment();
        });
    }

    void DrainHostPipeUiQueue() {
        for (const auto& frame : m_pipeActions.Take()) {
            if (!frame.cleared.empty()) {
                ClearDropletForApp(frame.cleared);
                continue;
            }
            JsonObject obj{nullptr};
            if (JsonObject::TryParse(Utf8ToWide(frame.event), obj)) ConsumeLiveEventJsonObject(obj, true);
        }
    }

    void ConsumeExternalLiveEventFile() {
        std::lock_guard<std::mutex> liveLk(m_liveEventMutex);
        const std::wstring dir = GetRoamingMacDockDir();
        if (dir.empty()) return;
        const std::wstring path = dir + L"\\island_live_event.json";
        JsonObject obj{nullptr};
        if (config_file::Read(path,obj,nullptr,512*1024)!=config_file::ReadResult::Complete) return;

        const uint64_t seq = (obj.HasKey(L"seq") && obj.Lookup(L"seq").ValueType() == JsonValueType::Number)
                                 ? island_state::Unsigned(obj.Lookup(L"seq").GetNumber())
                                 : 0;
        const uint64_t lastSeq = m_lastConsumedLiveEventSeq.load();
        if (seq == 0 || seq <= lastSeq) return;
        if (lastSeq == 0) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
                FILETIME nowFt{};
                GetSystemTimeAsFileTime(&nowFt);
                const uint64_t fU = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
                const uint64_t nU = (static_cast<uint64_t>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
                if (nU > fU && (nU - fU) > 40000000ULL) {
                    m_lastConsumedLiveEventSeq.store(seq);
                    return;
                }
            }
        }
        ConsumeLiveEventJsonObject(obj, false);
    }

    void ConsumeLiveEventJsonObject(const JsonObject& obj, bool fromPipe) {
        const uint64_t seq = (obj.HasKey(L"seq") && obj.Lookup(L"seq").ValueType() == JsonValueType::Number)
                                 ? island_state::Unsigned(obj.Lookup(L"seq").GetNumber())
                                 : 0;
        const uint64_t lastSeq = m_lastConsumedLiveEventSeq.load();
        if (seq != 0) {
            if (seq == lastSeq || (!fromPipe && seq < lastSeq)) return;
            m_lastConsumedLiveEventSeq.store(seq);
        } else if (!fromPipe) {
            return;
        }

        auto rdStr = [&](const wchar_t* k) -> std::wstring {
            if (obj.HasKey(k) && obj.Lookup(k).ValueType() == JsonValueType::String) {
                return std::wstring(obj.Lookup(k).GetString());
            }
            return L"";
        };
        const std::wstring kind = rdStr(L"kind");
        const std::wstring appKey = rdStr(L"appKey");
        const std::wstring appName = rdStr(L"appName");
        std::wstring exePath = rdStr(L"exePath");
        const auto ticket = fromPipe ? rdStr(L"ticket") : std::wstring{};
        const std::wstring title = rdStr(L"title");
        const std::wstring body = rdStr(L"body");
        const uintptr_t rawHwnd = (obj.HasKey(L"hwnd") && obj.Lookup(L"hwnd").ValueType() == JsonValueType::Number)
                                      ? static_cast<uintptr_t>(island_state::Unsigned(obj.Lookup(L"hwnd").GetNumber()))
                                      : 0;

        // UX-07：当用户关闭灵动岛消息提醒开关时，统一拦截微信/QQ/飞书/钉钉/新邮件全部外部提醒，不再绕过开关继续弹窗
        if (!m_wechatAlertEnabled.load()) return;
        // A compatibility JSON file is not proof that an arbitrary program is an installed source.
        if (!fromPipe && notification_activation::IsExecutable(exePath) &&
            !notification_activation::MatchesWindow(reinterpret_cast<HWND>(rawHwnd), exePath)) exePath.clear();

        if (kind == L"email" || appKey == L"mail") {
            std::wstring msg = L"✉️ 新邮件";
            if (!body.empty()) msg += L" · " + body;
            else if (!title.empty()) msg += L" · " + title;
            m_lastAlertTriggerMs.store(GetTickCount64());
            TriggerIncomingAppAlert(L"mail", L"邮箱", exePath, msg, reinterpret_cast<HWND>(rawHwnd), !body.empty(), ticket);
            return;
        }

        const uint64_t nowMs = GetTickCount64();
        m_lastAlertTriggerMs.store(nowMs);

        // 需求 9 修复：统一规范化跨进程 appKey（微信统一为 "wechat"），确保点击必走安全唤醒且切回微信秒清红点；
        // 同时精简冗余重复前缀（如「💬 微信 · 微信新消息」），保证贴顶刘海内文本干净不溢出。
        std::wstring normAppKey, normDispName;
        if (!ClassifyToastHandlerToMessagingApp(appKey, normAppKey, normDispName) &&
            !ClassifyToastHandlerToMessagingApp(appName, normAppKey, normDispName) &&
            !ClassifyToastHandlerToMessagingApp(exePath, normAppKey, normDispName)) {
            normAppKey = appKey.empty() ? exePath : appKey;
            if (normAppKey.empty()) return;
        }

        std::wstring dispName = !appName.empty() ? appName : (!normDispName.empty() ? normDispName : L"新消息");
        std::wstring msg = dispName;
        if (!body.empty() && !message_preview::IsFallback(body) && !title.empty() &&
            title != dispName && title != dispName + L"新消息") msg += L" · " + title;
        if (!body.empty()) {
            msg += L" · " + body;
        } else if (!title.empty() && title != dispName) {
            msg += L" · " + title;
        }
        TriggerIncomingAppAlert(normAppKey, dispName, exePath, msg, reinterpret_cast<HWND>(rawHwnd),
                                !message_preview::IsFallback(body), ticket);
    }

    static UINT QueryEffectiveDpiForMonitor(HMONITOR mon) {
        if (!mon) return 0;
        using FnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static FnGetDpiForMonitor fn = []() -> FnGetDpiForMonitor {
            HMODULE hShcore = LoadLibraryExW(L"Shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return hShcore ? reinterpret_cast<FnGetDpiForMonitor>(GetProcAddress(hShcore, "GetDpiForMonitor"))
                           : nullptr;
        }();
        if (fn) {
            UINT dpiX = 96, dpiY = 96;
            if (SUCCEEDED(fn(mon, 0 /*MDT_EFFECTIVE_DPI*/, &dpiX, &dpiY)) && dpiX >= 96) {
                return dpiX;
            }
        }
        return 0;
    }

    void UpdateMonitorDpi() {
        POINT pt{GetSystemMetrics(SM_CXSCREEN) / 2, 12};
        if (m_hasCustomPos) {
            pt = POINT{m_customCenterX, m_customTopY + 16};
        } else if (m_anchorDockTop) {
            HWND hDock = HostWindow(L"MacDockInputWindow");
            RECT rcDock{};
            if (hDock && IsWindowVisible(hDock) && GetWindowRect(hDock, &rcDock) &&
                (rcDock.right - rcDock.left) > 80 && (rcDock.bottom - rcDock.top) > 24) {
                pt = POINT{(rcDock.left + rcDock.right) / 2, (rcDock.top + rcDock.bottom) / 2};
            } else {
                pt = POINT{GetSystemMetrics(SM_CXSCREEN) / 2, GetSystemMetrics(SM_CYSCREEN) - 40};
            }
        }
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (!mon) mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(mon, &mi)) {
            m_monLeft = mi.rcMonitor.left;
            m_monTop = mi.rcMonitor.top;
            m_monRight = mi.rcMonitor.right;
            m_monBottom = mi.rcMonitor.bottom;
        } else {
            m_monLeft = 0;
            m_monTop = 0;
            m_monRight = GetSystemMetrics(SM_CXSCREEN);
            m_monBottom = GetSystemMetrics(SM_CYSCREEN);
        }
        UINT dpi = QueryEffectiveDpiForMonitor(mon);
        if (dpi < 96 && m_hwnd) {
            const UINT wDpi = GetDpiForWindow(m_hwnd);
            if (wDpi >= 96) dpi = wDpi;
        }
        if (dpi < 96) {
            dpi = GetDpiForSystem();
        }
        const float newScale = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
        if (std::fabs(newScale - m_dpiScale) > 0.01f) {
            m_dpiScale = newScale;
            ReleaseDib();
        }
    }

    // 单向只读探测 Dock 栏或监视器顶部几何坐标（0 消息交互、0 耦合、0 冲突）：
    // - 当 m_anchorDockTop == true 时：磁吸在底部 Dock 栏正上方，展开时向上生长，绝不遮挡 Dock 图标；
    // - 当 m_anchorDockTop == false 时：置于屏幕最顶部 (y = m_monTop)，直接覆盖在 Finder 栏正上方，展开时向下生长。
    void ComputeTargetWindowAnchor(int canvasWPx, int canvasHPx, int& outWinX, int& outWinY) const {
        if (m_hasCustomPos) {
            // UX-20：断联外接副屏或改分辨率后，自动将自定义拖拽坐标安全夹紧回最近在线监视器，绝不飞出屏幕不可见！
            RECT clampRc{m_monLeft, m_monTop, m_monRight, m_monBottom};
            if (HMONITOR nearest = MonitorFromPoint(POINT{m_customCenterX, m_customTopY + 16}, MONITOR_DEFAULTTONEAREST)) {
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(nearest, &mi)) {
                    clampRc = mi.rcMonitor;
                }
            }
            const int safeHalfW = std::max(120, canvasWPx / 2);
            const int minCx = static_cast<int>(clampRc.left) + safeHalfW;
            const int maxCx = std::max(minCx, static_cast<int>(clampRc.right) - safeHalfW);
            const int clampedCx = std::clamp(m_customCenterX, minCx, maxCx);
            // 当锚定 Dock 上方时，胶囊绘制在 canvas 底部，因此允许 minTop 为 clampRc.top - canvasHPx + 48，maxTop 为 clampRc.bottom - canvasHPx
            const int minTop = m_anchorDockTop ? (static_cast<int>(clampRc.top) - canvasHPx + 54)
                                               : static_cast<int>(clampRc.top);
            const int maxTop = m_anchorDockTop ? std::max(minTop, static_cast<int>(clampRc.bottom) - canvasHPx + 4)
                                               : std::max(minTop, static_cast<int>(clampRc.bottom) - 80);
            const int clampedY = std::clamp(m_customTopY, minTop, maxTop);
            outWinX = clampedCx - canvasWPx / 2;
            outWinY = clampedY;
            return;
        }

        if (m_anchorDockTop) {
            HWND hDock = HostWindow(L"MacDockInputWindow");
            RECT rcDock{};
            if (hDock && IsWindowVisible(hDock) && GetWindowRect(hDock, &rcDock) &&
                (rcDock.right - rcDock.left) > 80 && (rcDock.bottom - rcDock.top) > 24 &&
                rcDock.top > m_monTop + 200) {
                const int dockCx = (rcDock.left + rcDock.right) / 2;
                const int gapPx = static_cast<int>(std::lround(4.0f * m_dpiScale));
                outWinX = dockCx - canvasWPx / 2;
                outWinY = rcDock.top - gapPx - canvasHPx;
                return;
            }
            // 若 Dock 处于自动隐藏收起态，则优雅贴在屏幕底部上方
            outWinX = (m_monLeft + m_monRight) / 2 - canvasWPx / 2;
            outWinY = m_monBottom - static_cast<int>(std::lround(74.0f * m_dpiScale)) - canvasHPx;
            return;
        }

        // 屏幕最顶部模式：直接置于显示器最顶边 (m_monTop)，覆盖在 Finder 菜单栏之上，贴合原生 macOS 刘海体验
        outWinX = (m_monLeft + m_monRight) / 2 - canvasWPx / 2;
        outWinY = m_monTop + (m_notchStyle ? 0 : static_cast<int>(std::lround(4.0f * m_dpiScale)));
    }

    // 仅在发现 Finder 栏或 Dock 栏排在灵动岛 Z 序上方时才将其拉回最顶层；截图遮罩激活期间主动下沉并开启鼠标穿透（BUG-19B）
    void EnsureTopmostAboveFinder() {
        if (!m_hwnd || m_fullscreenHidden.load()) return;
        HMONITOR islandMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
        if (HWND ssOverlay = workarea_logic::FindActiveScreenshotOverlayWindow(islandMon)) {
            if (!m_screenshotPassThrough) {
                m_screenshotPassThrough = true;
                const LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
                if ((ex & WS_EX_TRANSPARENT) == 0) {
                    SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT);
                }
            }
            SetWindowPos(m_hwnd, ssOverlay, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER);
            return;
        } else if (m_screenshotPassThrough) {
            m_screenshotPassThrough = false;
            const LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) != 0) {
                SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
            }
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER);
            return;
        }
        HWND hFinder = HostWindow(L"MacDockMenuBar");
        bool needRaise = false;
        if (hFinder && IsWindowVisible(hFinder)) {
            for (HWND prev = GetWindow(m_hwnd, GW_HWNDPREV); prev != nullptr; prev = GetWindow(prev, GW_HWNDPREV)) {
                if (prev == hFinder) {
                    needRaise = true;
                    break;
                }
            }
        }
        if (needRaise) {
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER);
        }
    }

    bool FinishFocusIfDue(uint64_t now) {
        if (!m_focus.Finish(now)) return false;
        PlayIslandPomodoroChime();
        TriggerHud(HudKind::PomodoroDone, L"专注已完成，休息一下吧", 100, 4800);
        return true;
    }

    void LoadIslandStateFromDisk() {
        const std::wstring path = GetIslandStateFilePath();
        if (path.empty()) return;
        JsonObject obj{nullptr};
        try {
            if(m_stateDocument.Load(path,obj)!=config_file::ReadResult::Complete) return;
        } catch (...) {
            return;
        }
        int uiVer = 0;
        if (obj.HasKey(L"uiStyleVersion") && obj.Lookup(L"uiStyleVersion").ValueType() == JsonValueType::Number) {
            uiVer = static_cast<int>(obj.Lookup(L"uiStyleVersion").GetNumber());
        }
        if (obj.HasKey(L"anchorDockTop") && obj.Lookup(L"anchorDockTop").ValueType() == JsonValueType::Boolean) {
            m_anchorDockTop = obj.Lookup(L"anchorDockTop").GetBoolean();
        }
        // v3.5.1 首次升级自动切换为全新 iOS 26.7 液态黑曜石悬浮灵动胶囊（用户后续手动切回刘海仍永久记忆）
        if (uiVer >= 267 && obj.HasKey(L"notchStyle") &&
            obj.Lookup(L"notchStyle").ValueType() == JsonValueType::Boolean) {
            m_notchStyle = obj.Lookup(L"notchStyle").GetBoolean();
        } else {
            m_notchStyle = false;
        }
        if (obj.HasKey(L"compactMode") && obj.Lookup(L"compactMode").ValueType() == JsonValueType::Number) {
            const int cm = island_state::Position(obj.Lookup(L"compactMode").GetNumber());
            if (cm >= 0 && cm <= 3) SetCompactMode(static_cast<CompactMode>(cm));
        }
        if (obj.HasKey(L"customCenterX") && obj.Lookup(L"customCenterX").ValueType() == JsonValueType::Number) {
            m_customCenterX = island_state::Position(obj.Lookup(L"customCenterX").GetNumber());
        }
        if (obj.HasKey(L"customTopY") && obj.Lookup(L"customTopY").ValueType() == JsonValueType::Number) {
            m_customTopY = island_state::Position(obj.Lookup(L"customTopY").GetNumber());
        }
        if (obj.HasKey(L"hasCustomPos") && obj.Lookup(L"hasCustomPos").ValueType() == JsonValueType::Boolean) {
            m_hasCustomPos = obj.Lookup(L"hasCustomPos").GetBoolean();
        } else {
            // 兼容旧版未写 hasCustomPos 字段的状态文件
            m_hasCustomPos = (m_customCenterX > 0 && m_customTopY >= 0);
        }
        if (obj.HasKey(L"clickOnlyExpand") && obj.Lookup(L"clickOnlyExpand").ValueType() == JsonValueType::Boolean) {
            m_clickOnlyExpand = obj.Lookup(L"clickOnlyExpand").GetBoolean();
        }
        if (obj.HasKey(L"shelvedFiles") && obj.Lookup(L"shelvedFiles").ValueType() == JsonValueType::Array) {
            m_shelvedFiles.clear();
            for (const auto& v : obj.Lookup(L"shelvedFiles").GetArray()) {
                if (v.ValueType() == JsonValueType::String) {
                    const std::wstring fp(v.GetString());
                    veyrell::RestoreEntry(m_shelvedFiles,fp);
                    if (m_shelvedFiles.size()>=veyrell::shelfLimit) break;
                }
            }
        }
        if (obj.HasKey(L"likedTracks") && obj.Lookup(L"likedTracks").ValueType() == JsonValueType::Array) {
            std::lock_guard<std::mutex> lk(m_likedMutex);
            m_likedTracks.clear();
            m_likedTracksOrder.clear();
            for (const auto& v : obj.Lookup(L"likedTracks").GetArray()) {
                if (v.ValueType() == JsonValueType::String) {
                    const std::wstring tk(v.GetString());
                    if (!tk.empty() && m_likedTracks.insert(tk).second) {
                        m_likedTracksOrder.push_back(tk);
                    }
                }
            }
        }
    }

    void SaveShutdownStateOnce() {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe) return;
#endif
        if (m_shutdownStateSaved) return;
        m_shutdownStateSaved = true;
        SaveIslandStateToDisk();
    }

    void SaveIslandStateToDisk() const {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe) { m_probe->unexpected = true; return; }
#endif
        const std::wstring path = GetIslandStateFilePath();
        if (path.empty()) return;
        try {
            m_stateDocument.Save(path,[&](JsonObject& obj) {
                obj.SetNamedValue(L"uiStyleVersion", JsonValue::CreateNumberValue(island_state::kStyleVersion));
                obj.SetNamedValue(L"anchorDockTop", JsonValue::CreateBooleanValue(m_anchorDockTop));
                obj.SetNamedValue(L"notchStyle", JsonValue::CreateBooleanValue(m_notchStyle));
                obj.SetNamedValue(L"compactMode", JsonValue::CreateNumberValue(static_cast<int>(GetCompactMode())));
                obj.SetNamedValue(L"hasCustomPos", JsonValue::CreateBooleanValue(m_hasCustomPos));
                obj.SetNamedValue(L"customCenterX", JsonValue::CreateNumberValue(m_customCenterX));
                obj.SetNamedValue(L"customTopY", JsonValue::CreateNumberValue(m_customTopY));
                obj.SetNamedValue(L"clickOnlyExpand", JsonValue::CreateBooleanValue(m_clickOnlyExpand));
                JsonArray arr;
                for (const auto& f : m_shelvedFiles) {
                    arr.Append(JsonValue::CreateStringValue(f));
                }
                obj.SetNamedValue(L"shelvedFiles", arr);
                JsonArray likedArr;
                {
                    std::lock_guard<std::mutex> lk(m_likedMutex);
                    for (const auto& tk : m_likedTracksOrder) {
                        likedArr.Append(JsonValue::CreateStringValue(tk));
                    }
                }
                obj.SetNamedValue(L"likedTracks", likedArr);
            });
        } catch (...) {
        }
    }

    static constexpr UINT kMsgSyncIslandConfigToMain = WM_APP + 108;
    static constexpr UINT kMsgTriggerSplitScreenToMain = WM_APP + 109;

    HWND HostWindow(const wchar_t* cls) const {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe) return nullptr;
#endif
        if (m_managed.parent) {
            if (!m_managed.Active()) return nullptr;
            HWND after = nullptr;
            while ((after = FindWindowExW(nullptr, after, cls, nullptr)) != nullptr) {
                DWORD owner = 0;
                if (GetWindowThreadProcessId(after, &owner) && owner == m_managed.hostPid) return after;
            }
            return nullptr;
        }
        // The standalone app has no inherited relationship. Never send
        // commands across installation roots or confuse a tagged fixture with the user.
        const auto window = FindWindowW(cls, nullptr);
        if (!window || wcscmp(cls, L"MacDockRenderWindow") != 0) return window;
        if (!island_ipc::GetInstanceTagSuffix().empty()) return nullptr;
        return island_ipc::MatchPeerWindow(window, island_ipc::WindowPid(window), island_ipc::Image::Host)
            ? window : nullptr;
    }

    void NotifyMainDockConfigChanged() const {
        if (HWND hMain = HostWindow(L"MacDockRenderWindow")) {
            PostMessageW(hMain, kMsgSyncIslandConfigToMain, 0, 0);
        }
    }

    static bool AtomicWriteConfigWithLock(const std::wstring& path, const std::string& outUtf8,
                                          const config_file::Observation& before) {
        if (path.empty() || outUtf8.size() < 16) return false;
        JsonObject next{nullptr};
        if (config_file::Parse(outUtf8,next)!=config_file::ReadResult::Complete ||
            !config_file::CanEditIslandSettings(next) ||
            !before.Commit(path,outUtf8)) return false;
        // Distinguish a mirror failure from failure of the primary commit:
        // the host must still learn about a successful primary change.
        try {
            const auto mirror=[&](const std::wstring& backup) {
                config_file::Observation watch;
                if (!config_file::CanRefreshBackup(backup,next,watch) || !watch.Commit(backup,outUtf8))
                    OutputDebugStringW(L"MacDockIsland: backup unavailable or newer, kept prior copy.\n");
            };
            mirror(path+L".bak");
            for (const auto& shadowPath:GetLocalConfigBackupPaths()) mirror(shadowPath);
        } catch (...) {
            OutputDebugStringW(L"MacDockIsland: primary saved; backup update failed.\n");
        }
        return true;
    }

    void LoadConfigFromDisk(bool initial) {
        const std::wstring path = GetConfigFilePath();
        if (path.empty()) return;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return;
        const uint64_t writeTime =
            (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
        if (!initial && writeTime == m_lastConfigWriteTime) return;

        JsonObject obj{nullptr};
        {
            config_lock::Lease lease;
            if (!lease) return;  // the next normal poll observes the committed image
            if (config_file::Read(path,obj)!=config_file::ReadResult::Complete) return;
            WIN32_FILE_ATTRIBUTE_DATA verified{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &verified) ||
                CompareFileTime(&fad.ftLastWriteTime,&verified.ftLastWriteTime)!=0 ||
                fad.nFileSizeHigh!=verified.nFileSizeHigh || fad.nFileSizeLow!=verified.nFileSizeLow) return;
        }
        m_lastConfigWriteTime = writeTime;

        bool visualChanged = false;
        if (obj.HasKey(L"islandStyle") &&
            obj.Lookup(L"islandStyle").ValueType() == JsonValueType::String) {
            const std::wstring style(obj.Lookup(L"islandStyle").GetString());
            const bool wantNotch = (style == L"notch");
            if (wantNotch != m_notchStyle || (wantNotch && m_anchorDockTop)) {
                m_notchStyle = wantNotch;
                if (m_notchStyle) {
                    // 切到「MacBook 贴顶刘海岛」时自动退出「磁吸 Dock 上方」并恢复顶部居中
                    m_anchorDockTop = false;
                    ResetCustomPosition();
                    UpdateMonitorDpi();
                }
                SaveIslandStateToDisk();
                visualChanged = true;
            }
        }
        if (obj.HasKey(L"islandAutoCollapse") &&
            obj.Lookup(L"islandAutoCollapse").ValueType() == JsonValueType::Boolean) {
            m_autoCollapse = obj.Lookup(L"islandAutoCollapse").GetBoolean();
        }
        if (obj.HasKey(L"islandAutoLineMode") &&
            obj.Lookup(L"islandAutoLineMode").ValueType() == JsonValueType::Boolean) {
            const bool nextLine = obj.Lookup(L"islandAutoLineMode").GetBoolean();
            if (nextLine != m_autoLineMode) {
                m_autoLineMode = nextLine;
                m_idleSinceMs = 0;
                visualChanged = true;
            }
        }
        if (obj.HasKey(L"useAppleFont") &&
            obj.Lookup(L"useAppleFont").ValueType() == JsonValueType::Boolean) {
            const bool nextApple = obj.Lookup(L"useAppleFont").GetBoolean();
            if (nextApple != m_useAppleFont) {
                m_useAppleFont = nextApple;
                if (!initial) RebuildTextFormats();
                visualChanged = true;
            }
        }
        // 独立进程的音频、系统通知和卡片回退都遵循主程序的静音设置。
        {
            auto readBool = [&](const wchar_t* key) {
                return obj.HasKey(key) && obj.Lookup(key).ValueType() == JsonValueType::Boolean &&
                       obj.Lookup(key).GetBoolean();
            };
            auto minute = [&](const wchar_t* key, int fallback) {
                if (!obj.HasKey(key) || obj.Lookup(key).ValueType() != JsonValueType::Number) return fallback;
                const double n = obj.Lookup(key).GetNumber();
                return (n >= 0 && n < 1440) ? static_cast<int>(n) : fallback;
            };
            std::vector<std::wstring> muted;
            if (obj.HasKey(L"notificationMutedApps") &&
                obj.Lookup(L"notificationMutedApps").ValueType() == JsonValueType::Array) {
                for (const auto& v : obj.Lookup(L"notificationMutedApps").GetArray())
                    if (v.ValueType() == JsonValueType::String) muted.emplace_back(v.GetString());
            }
            bool clear = false;
            {
                std::lock_guard<std::mutex> lock(m_hudMutex);
                m_dnd = readBool(L"notificationDndEnabled");
                m_quiet = readBool(L"notificationQuietHoursEnabled");
                m_quietStart = minute(L"notificationQuietStartMin", 1320);
                m_quietEnd = minute(L"notificationQuietEndMin", 480);
                clear = m_dnd || m_muted != muted;
                m_muted = std::move(muted);
            }
            if (clear && !initial) ClearDropletForApp(L"");
        }
        if (obj.HasKey(L"islandWeChatAlert") &&
            obj.Lookup(L"islandWeChatAlert").ValueType() == JsonValueType::Boolean) {
            const bool enabled = obj.Lookup(L"islandWeChatAlert").GetBoolean();
            if (m_wechatAlertEnabled.exchange(enabled) && !enabled) ClearDropletForApp(L"");
        }
        if (obj.HasKey(L"gameModeAutoDetect") &&
            obj.Lookup(L"gameModeAutoDetect").ValueType() == JsonValueType::Boolean) {
            m_gameModeAutoDetect = obj.Lookup(L"gameModeAutoDetect").GetBoolean();
        }
        {
            const bool ghOn = obj.HasKey(L"enableGlobalHotkeys") &&
                              obj.Lookup(L"enableGlobalHotkeys").ValueType() == JsonValueType::Boolean &&
                              obj.Lookup(L"enableGlobalHotkeys").GetBoolean();
            std::wstring lpHk = L"ctrl+alt+l";
            if (obj.HasKey(L"launchpadHotkey") &&
                obj.Lookup(L"launchpadHotkey").ValueType() == JsonValueType::String) {
                lpHk = universal_lyrics::ToLowerCopy(std::wstring(obj.Lookup(L"launchpadHotkey").GetString()));
            }
            m_macdockOwnsCtrlAltL.store(ghOn && lpHk == L"ctrl+alt+l", std::memory_order_release);
        }
        if (obj.HasKey(L"gameModeApps") &&
            obj.Lookup(L"gameModeApps").ValueType() == JsonValueType::Array) {
            std::vector<std::wstring> customGames;
            for (const auto& elem : obj.Lookup(L"gameModeApps").GetArray()) {
                if (elem.ValueType() != JsonValueType::String) continue;
                std::wstring tok(elem.GetString());
                const size_t slash = tok.find_last_of(L"\\/");
                if (slash != std::wstring::npos) tok = tok.substr(slash + 1);
                tok = universal_lyrics::TrimCopy(tok);
                if (tok.empty()) continue;
                std::wstring low = universal_lyrics::ToLowerCopy(tok);
                if (low.size() < 4 || low.substr(low.size() - 4) != L".exe") low += L".exe";
                if (std::find(customGames.begin(), customGames.end(), low) == customGames.end()) {
                    customGames.push_back(std::move(low));
                }
            }
            m_customGameApps = std::move(customGames);
        } else if (obj.HasKey(L"gameModeApps")) {
            m_customGameApps.clear();
        }
        // 同步读取用户已启用的 AI 额度服务配置，打通 IslandHubService 与灵动岛展示
        if (obj.HasKey(L"aiProviders") &&
            obj.Lookup(L"aiProviders").ValueType() == JsonValueType::Array) {
            std::wstring enabledNames;
            int enabledCnt = 0;
            for (const auto& elem : obj.Lookup(L"aiProviders").GetArray()) {
                if (elem.ValueType() != JsonValueType::Object) continue;
                const auto po = elem.GetObject();
                const bool en = po.HasKey(L"enabled") &&
                                po.Lookup(L"enabled").ValueType() == JsonValueType::Boolean &&
                                po.Lookup(L"enabled").GetBoolean();
                if (!en) continue;
                ++enabledCnt;
                if (po.HasKey(L"name") && po.Lookup(L"name").ValueType() == JsonValueType::String) {
                    const std::wstring nm(po.Lookup(L"name").GetString());
                    if (!nm.empty()) {
                        if (!enabledNames.empty()) enabledNames += L" / ";
                        enabledNames += nm;
                    }
                }
            }
            std::lock_guard<std::mutex> lk(m_aiMutex);
            m_configuredAiCount = enabledCnt;
            m_configuredAiNames = std::move(enabledNames);
        }
        if (visualChanged && !initial && m_hwnd && IsWindow(m_hwnd)) {
            CheckFullscreenGameOrVideo();
            UpdateTargetDimensions();
            RenderAndPresent();
        }
    }

    bool CommitConfigValue(const wchar_t* key, const winrt::Windows::Data::Json::IJsonValue& value) {
        const auto path = GetConfigFilePath();
        if (path.empty()) return false;
        bool wrote = false;
        {
            config_lock::Lease lease;
            if (!lease) return false;
            JsonObject obj{nullptr};
            config_file::Observation before;
            if (before.Capture(path,obj)!=config_file::ReadResult::Complete ||
                !config_file::CanEditIslandSettings(obj)) return false;
            if (!obj.HasKey(key) || obj.Lookup(key).Stringify()!=value.Stringify()) {
                obj.SetNamedValue(key,value);
                if (!AtomicWriteConfigWithLock(path, WideToUtf8(std::wstring(obj.Stringify())),before)) return false;
                wrote = true;
            }
            // The normal poll must consume the entire revision, not just our
            // own field. Another host setting in this image may still be new.
            m_lastConfigWriteTime = 0;
        }
        if (wrote) NotifyMainDockConfigChanged();
        return true;
    }

    void ReportConfigWriteFailure() {
        m_lastConfigWriteTime = 0;
        TriggerHud(HudKind::ShelfAdded, L"设置未保存，请检查配置占用或版本后重试", 0, 3000);
    }

    void PersistConfigString(const wchar_t* key, const std::wstring& value) {
        if (!key) return;
        try {
            if (SendHostPipeFrame(island_ipc::BuildConfigSetStrFrame(key, value)) ||
                CommitConfigValue(key, JsonValue::CreateStringValue(value))) return;
        } catch (const std::exception&) {
            ReportConfigWriteFailure();
            return;
        } catch (const winrt::hresult_error&) {
            ReportConfigWriteFailure();
            return;
        }
        ReportConfigWriteFailure();
    }

    void PersistConfigBool(const wchar_t* key, bool value) {
        if (!key) return;
        try {
            if (SendHostPipeFrame(island_ipc::BuildConfigSetBoolFrame(key, value)) ||
                CommitConfigValue(key, JsonValue::CreateBooleanValue(value))) return;
        } catch (const std::exception&) {
            ReportConfigWriteFailure();
            return;
        } catch (const winrt::hresult_error&) {
            ReportConfigWriteFailure();
            return;
        }
        ReportConfigWriteFailure();
    }

    void PersistEnabledToConfig(bool enabled) {
        SaveIslandStateToDisk();
        PersistConfigBool(L"dynamicIslandEnabled", enabled);
    }

    void ApplyGameOrFullscreenState(bool detectedFullOrMaximized, bool isStrictFullscreenOrGame = false) {
        // Item 6（灵动岛游戏模式自动避让）：
        // 无论是否开启 m_autoLineMode（自动缩闪光条），只要进入游戏模式（主进程 IPC 通知或本进程全屏/游戏检测），
        // 必须最高优先级执行 SW_HIDE 完全隐藏避让，退出游戏模式后立即自动恢复显示与置顶！
        const bool strictGameHide = isStrictFullscreenOrGame || m_hostMode.Active();
        if (strictGameHide) {
            m_inGameOrFullscreen = true;
            m_expanded = false;
            m_hoverConfirmed = false;
            if (!m_fullscreenHidden.exchange(true)) {
                if (m_hwnd) {
                    ShowWindow(m_hwnd, SW_HIDE);
                }
            }
            return;
        }

        // 已退出游戏/全屏模式：若此前因游戏模式隐藏，立即无损恢复显示并重绘
        const bool wasHiddenForGame = m_fullscreenHidden.exchange(false);
        if (wasHiddenForGame && m_hwnd) {
            m_inGameOrFullscreen = m_autoLineMode ? detectedFullOrMaximized : false;
            UpdateTargetDimensions();
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            RenderAndPresent();
            return;
        }

        if (m_autoLineMode) {
            // Item 20：仅当普通应用窗口最大化时收缩为顶部闪光条防遮挡，桌面及非最大化正常显示
            const bool prevState = m_inGameOrFullscreen;
            m_inGameOrFullscreen = detectedFullOrMaximized;
            if (prevState != m_inGameOrFullscreen && m_hwnd) {
                if (m_inGameOrFullscreen) {
                    m_expanded = false;
                    m_hoverConfirmed = false;
                }
                UpdateTargetDimensions();
                RenderAndPresent();
            }
            return;
        }

        m_inGameOrFullscreen = false;
    }

    void CheckFullscreenGameOrVideo() {
        if (m_hostMode.Active()) {
            ApplyGameOrFullscreenState(true, true);
            return;
        }
        if (m_gameModeAutoDetect) {
            QUERY_USER_NOTIFICATION_STATE quns{};
            if (SUCCEEDED(SHQueryUserNotificationState(&quns)) && quns == QUNS_RUNNING_D3D_FULL_SCREEN) {
                ApplyGameOrFullscreenState(true, true);
                return;
            }
        }
        HWND fg = GetForegroundWindow();
        if (fg == m_hwnd) {
            return;
        }
        // BUG-P1-35 / Item 6: 退出全屏/游戏回到桌面或前台窗口进入 DWM Cloaked 关闭过渡态时必须立即解除隐藏恢复灵动岛！
        if (!fg || !IsWindow(fg) || !IsWindowVisible(fg) || IsIconic(fg) ||
            fg == GetDesktopWindow() || fg == GetShellWindow()) {
            ApplyGameOrFullscreenState(false, false);
            return;
        }
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            ApplyGameOrFullscreenState(false, false);
            return;
        }
        wchar_t cls[96]{};
        GetClassNameW(fg, cls, ARRAYSIZE(cls));
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 || wcsncmp(cls, L"MacDock", 7) == 0) {
            ApplyGameOrFullscreenState(false, false);
            return;
        }

        // 仅关注与灵动岛同一显示器的前台窗口
        HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        POINT islPt{m_hasCustomPos ? m_customCenterX : (m_monLeft + m_monRight) / 2,
                    m_hasCustomPos ? (m_customTopY + 16) : (m_monTop + 8)};
        HMONITOR islMon = MonitorFromPoint(islPt, MONITOR_DEFAULTTONEAREST);
        if (!islMon) islMon = MonitorFromPoint(islPt, MONITOR_DEFAULTTOPRIMARY);
        if (fgMon != islMon) {
            ApplyGameOrFullscreenState(false, false);
            return;
        }

        // 已知全屏游戏及用户自定义游戏名单检测（兼容反作弊保护进程零句柄查询）
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (m_gameModeAutoDetect && fgPid != 0 && fgPid != GetCurrentProcessId()) {
            std::wstring exeBase;
            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fgPid)) {
                wchar_t exeBuf[MAX_PATH * 2]{};
                DWORD sz = ARRAYSIZE(exeBuf);
                if (QueryFullProcessImageNameW(hp, 0, exeBuf, &sz) && sz > 0) {
                    const wchar_t* b = wcsrchr(exeBuf, L'\\');
                    exeBase = b ? (b + 1) : exeBuf;
                }
                CloseHandle(hp);
            } else {
                struct NtUnicodeStr { USHORT Length; USHORT MaximumLength; PWSTR Buffer; };
                struct SysPidInfo { PVOID ProcessId; NtUnicodeStr ImageName; };
                using FnNtQ = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
                static FnNtQ fnNt = []() -> FnNtQ {
                    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
                    return hNt ? reinterpret_cast<FnNtQ>(GetProcAddress(hNt, "NtQuerySystemInformation")) : nullptr;
                }();
                if (fnNt) {
                    wchar_t ntBuf[512]{};
                    SysPidInfo info{reinterpret_cast<PVOID>(static_cast<uintptr_t>(fgPid)),
                                    {0, static_cast<USHORT>(sizeof(ntBuf) - sizeof(wchar_t)), ntBuf}};
                    ULONG rl = 0;
                    if (fnNt(88, &info, sizeof(info), &rl) >= 0 && info.ImageName.Length > 0 && info.ImageName.Buffer) {
                        std::wstring full(info.ImageName.Buffer, info.ImageName.Length / sizeof(wchar_t));
                        const size_t sl = full.find_last_of(L"\\/");
                        exeBase = (sl != std::wstring::npos) ? full.substr(sl + 1) : full;
                    }
                }
            }
            if (!exeBase.empty()) {
                const wchar_t* base = exeBase.c_str();
                bool matchedCustomGame = false;
                for (const auto& customExe : m_customGameApps) {
                    if (_wcsicmp(base, customExe.c_str()) == 0) {
                        matchedCustomGame = true;
                        break;
                    }
                }
                if (matchedCustomGame ||
                    _wcsicmp(base, L"League of Legends.exe") == 0 ||
                    _wcsicmp(base, L"VALORANT-Win64-Shipping.exe") == 0 ||
                    _wcsicmp(base, L"cs2.exe") == 0 || _wcsicmp(base, L"dota2.exe") == 0 ||
                    _wcsicmp(base, L"YuanShen.exe") == 0 || _wcsicmp(base, L"GenshinImpact.exe") == 0 ||
                    _wcsicmp(base, L"StarRail.exe") == 0 ||
                    _wcsicmp(base, L"b1-Win64-Shipping.exe") == 0 ||
                    _wcsicmp(base, L"NarakaBladepoint.exe") == 0 ||
                    _wcsicmp(base, L"DeltaForceClient-Win64-Shipping.exe") == 0) {
                    ApplyGameOrFullscreenState(true, true);
                    return;
                }
            }
        }

        // BUG-4 & BUG-20：先检查从最大化进入 F11 / HTML5 视频全屏的浏览器窗口（此时 IsZoomed 仍为 TRUE，但物理边界已铺满全屏），
        // 确保视频全屏时灵动岛彻底隐藏避让，仅普通桌面最大化才收缩为顶部闪光条！
        if (IsZoomed(fg)) {
            RECT zrc{};
            MONITORINFO zmi{sizeof(zmi)};
            const LONG_PTR fgStyle = GetWindowLongPtrW(fg, GWL_STYLE);
            const bool isBrowserCls =
                (wcscmp(cls, L"Chrome_WidgetWin_1") == 0 || wcscmp(cls, L"MozillaWindowClass") == 0);
            if (GetWindowRect(fg, &zrc) && GetMonitorInfoW(islMon, &zmi)) {
                RECT visualRc = zrc;
                if (!SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &visualRc, sizeof(visualRc)))) {
                    visualRc = zrc;
                }
                if (workarea_logic::IsMaximizedWindowActuallyFullscreen(
                        true, isBrowserCls, fgStyle, visualRc, zrc, zmi.rcMonitor, zmi.rcWork)) {
                    ApplyGameOrFullscreenState(true, true);
                    return;
                }
            }
            ApplyGameOrFullscreenState(true, false);
            return;
        }

        RECT rc{};
        RECT cliRc{};
        MONITORINFO mi{sizeof(mi)};
        if (GetWindowRect(fg, &rc) && GetClientRect(fg, &cliRc) && GetMonitorInfoW(islMon, &mi)) {
            const int monW = m_monRight - m_monLeft;
            const int monH = m_monBottom - m_monTop;
            const bool coversMonitor =
                (rc.left <= m_monLeft + 2 && rc.top <= m_monTop + 2 && rc.right >= m_monRight - 2 &&
                 rc.bottom >= m_monBottom - 2) &&
                ((cliRc.right - cliRc.left) >= monW - 4 && (cliRc.bottom - cliRc.top) >= monH - 4);
            if (coversMonitor && !IsZoomed(fg)) {
                ApplyGameOrFullscreenState(true, true);
                return;
            }
            // 无边框自绘最大化窗口（覆盖整个工作区且贴顶）也同样收缩为顶部闪光条
            const int workW = mi.rcWork.right - mi.rcWork.left;
            const int workH = mi.rcWork.bottom - mi.rcWork.top;
            const bool pseudoMaximized =
                (rc.top <= mi.rcWork.top + 6) &&
                ((rc.right - rc.left) >= workW - 14) &&
                ((rc.bottom - rc.top) >= workH - 20);
            ApplyGameOrFullscreenState(pseudoMaximized, false);
        }
    }

    void StartBackgroundMediaWorker() {
#ifdef MACDOCK_INTERNAL_VERIFY
        (void)fixture_boundary::BlockExternal();
        return;
#else
        m_mediaThread = std::thread([this]() {
            ScopedWinRtApartment winrtApt(winrt::apartment_type::multi_threaded);

            // BUG-P1-34: 后台 MTA 线程独立创建本线程的 IWICImagingFactory，严禁共享主线程 STA 的 m_wic
            winrt::com_ptr<IWICImagingFactory> workerWic;
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(workerWic.put()));

            winrt::com_ptr<IMMDeviceEnumerator> devEnum;
            winrt::com_ptr<IMMDevice> device;
            winrt::com_ptr<IMMDevice> consoleDevice;
            winrt::com_ptr<IAudioEndpointVolume> epVol;
            winrt::com_ptr<IAudioMeterInformation> masterMeter;
            winrt::com_ptr<IAudioMeterInformation> consoleMeter;
            std::wstring boundDeviceId;

            auto clearAudioBinding = [&]() {
                epVol = nullptr;
                masterMeter = nullptr;
                device = nullptr;
                boundDeviceId.clear();
                m_lastVolPct = -1;
                m_lastMuted = false;
                m_audioPeak.store(0.0f);
                m_musicAudioHoldUntilMs.store(0);
            };
            auto rebindDefaultAudioEndpoint = [&]() {
                if (m_workerStop.load()) return;
                if (!devEnum && (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                         IID_PPV_ARGS(devEnum.put()))) || !devEnum)) {
                    clearAudioBinding();
                    return;
                }
                consoleDevice = nullptr;
                consoleMeter = nullptr;
                if (SUCCEEDED(devEnum->GetDefaultAudioEndpoint(eRender, eConsole, consoleDevice.put())) && consoleDevice) {
                    consoleDevice->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(consoleMeter.put()));
                }
                winrt::com_ptr<IMMDevice> curDev;
                if (FAILED(devEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, curDev.put())) || !curDev) {
                    curDev = consoleDevice;
                    if (!curDev) {
                        clearAudioBinding();
                        devEnum = nullptr;  // retry after audio-service or device loss
                        return;
                    }
                }
                LPWSTR rawId = nullptr;
                std::wstring newId;
                const auto idResult = curDev->GetId(&rawId);
                const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(rawId, &CoTaskMemFree);
                if (SUCCEEDED(idResult) && id) newId = id.get();
                const bool same = !newId.empty() && newId == boundDeviceId;
                if (same && epVol && masterMeter) return;
                if (!same) clearAudioBinding();
                else if (!epVol) m_lastVolPct = -1;

                boundDeviceId = newId;
                device = curDev;
                epVol = nullptr;
                masterMeter = nullptr;
                device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(epVol.put()));
                device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(masterMeter.put()));
                if (epVol && m_lastVolPct < 0) {
                    float initV = 0.0f;
                    BOOL initM = FALSE;
                    if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&initV)) && SUCCEEDED(epVol->GetMute(&initM))) {
                        m_lastVolPct = static_cast<int>(std::lround(initV * 100.0f));
                        m_lastMuted = (initM != FALSE);
                    }
                }
            };

            // 枚举全部活跃音频端点（兼容蓝牙耳机/USB DAC/多声卡），仅采集专用音乐软件进程峰值，严防微信/抖音干扰
            auto sampleDedicatedMusicPeak = [](IMMDeviceEnumerator* pEnum, IMMDevice* devMulti,
                                               IMMDevice* devConsole) -> float {
                float maxPeak = 0.0f;
                auto scanDevice = [&](IMMDevice* d) {
                    if (!d) return;
                    winrt::com_ptr<IAudioSessionManager2> mgr;
                    if (FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(mgr.put()))) ||
                        !mgr) {
                        return;
                    }
                    winrt::com_ptr<IAudioSessionEnumerator> sEnum;
                    if (FAILED(mgr->GetSessionEnumerator(sEnum.put())) || !sEnum) return;
                    int count = 0;
                    sEnum->GetCount(&count);
                    for (int i = 0; i < count; ++i) {
                        winrt::com_ptr<IAudioSessionControl> ctrl;
                        if (FAILED(sEnum->GetSession(i, ctrl.put())) || !ctrl) continue;
                        AudioSessionState st = AudioSessionStateInactive;
                        if (FAILED(ctrl->GetState(&st)) || st != AudioSessionStateActive) continue;
                        winrt::com_ptr<IAudioSessionControl2> ctrl2;
                        if (FAILED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2), ctrl2.put_void())) || !ctrl2) {
                            continue;
                        }
                        DWORD spid = 0;
                        if (FAILED(ctrl2->GetProcessId(&spid)) || spid <= 4) continue;
                        winrt::com_ptr<IAudioMeterInformation> smeter;
                        if (FAILED(ctrl->QueryInterface(__uuidof(IAudioMeterInformation), smeter.put_void())) || !smeter) {
                            continue;
                        }
                        float pk = 0.0f;
                        if (FAILED(smeter->GetPeakValue(&pk)) || pk <= maxPeak) continue;

                        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spid)) {
                            wchar_t pbuf[MAX_PATH * 2]{};
                            DWORD plen = ARRAYSIZE(pbuf);
                            const bool ok = (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) != FALSE) && plen > 0;
                            CloseHandle(hp);
                            if (ok && universal_lyrics::ClassifyMediaAppPriority(std::wstring(pbuf, plen)) > 0) {
                                maxPeak = pk;
                            }
                        }
                    }
                };
                scanDevice(devMulti);
                if (devConsole && devConsole != devMulti) scanDevice(devConsole);
                if (maxPeak < 0.01f && pEnum) {
                    winrt::com_ptr<IMMDeviceCollection> col;
                    if (SUCCEEDED(pEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put())) && col) {
                        UINT n = 0;
                        col->GetCount(&n);
                        for (UINT i = 0; i < n && i < 8; ++i) {
                            winrt::com_ptr<IMMDevice> it;
                            if (SUCCEEDED(col->Item(i, it.put())) && it) scanDevice(it.get());
                        }
                    }
                }
                return std::clamp(maxPeak, 0.0f, 1.0f);
            };

            rebindDefaultAudioEndpoint();
            if (m_workerStop.load()) return;

            GlobalSystemMediaTransportControlsSessionManager gsmtcMgr{nullptr};
            try {
                gsmtcMgr = media_stop::Await(*m_mediaStop, [] { return GlobalSystemMediaTransportControlsSessionManager::RequestAsync(); });
            } catch (...) {
            }

            // BUG-P1-34: 后台线程仅监听 island_live_event.json 写入时间戳，变化时投递 kMsgExternalLiveEvent 交由 UI 线程单线程消费
            if (m_workerStop.load()) return;
            uint64_t lastSeenLiveEventWriteTime = 0;
            {
                const std::wstring dir = GetRoamingMacDockDir();
                if (!dir.empty()) {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (GetFileAttributesExW((dir + L"\\island_live_event.json").c_str(), GetFileExInfoStandard, &fad)) {
                        lastSeenLiveEventWriteTime =
                            (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                            fad.ftLastWriteTime.dwLowDateTime;
                    }
                }
            }

            uint64_t lastRebindMs = GetTickCount64();
            uint64_t lastManagerRetryMs = lastRebindMs;
            uint64_t lastMediaPollMs = 0;
            uint64_t lastMetricsPollMs = 0;
            uint64_t lastLiveEventPollMs = 0;
            uint64_t lastVolPollMs = 0;
            uint64_t lastLyricFastMs = 0;
            uint64_t lastImAudioPollMs = 0;
            uint64_t lastMusicPeakPollMs = 0;

            while (!m_workerStop.load()) {
                const uint64_t nowMs = GetTickCount64();
                const bool playingNow = m_mediaPlaying.load();

                // A missing meter/volume may recover without an endpoint ID
                // change. Do not rebuild COM devices on every frame or tie
                // manager acquisition frequency to an audio-device failure.
                const uint64_t rebindPeriod = devEnum && epVol && masterMeter ? 5000ULL : 1500ULL;
                if (nowMs - lastRebindMs >= rebindPeriod) {
                    lastRebindMs = nowMs;
                    rebindDefaultAudioEndpoint();
                }
                if (!gsmtcMgr && nowMs - lastManagerRetryMs >= 5000ULL) {
                    lastManagerRetryMs = nowMs;
                    try {
                        gsmtcMgr = media_stop::Await(*m_mediaStop, [] { return GlobalSystemMediaTransportControlsSessionManager::RequestAsync(); });
                    } catch (...) {
                        gsmtcMgr = nullptr;  // bounded retry during the next manager interval
                    }
                }
                if (m_workerStop.load()) break;

                // BUG-11 / BUG-12 核心省电门控：同时读取多媒体与控制台输出端点总峰值，完全静音时 0 次会话枚举、0 次多端点扫描！
                float masterPeak = 0.0f;
                bool hasMasterSound = false;
                bool anyMeterValid = false;
                if (masterMeter) {
                    if (SUCCEEDED(masterMeter->GetPeakValue(&masterPeak))) {
                        anyMeterValid = true;
                        if (masterPeak > 0.002f) hasMasterSound = true;
                    } else {
                        masterMeter = nullptr;
                    }
                }
                if (!hasMasterSound && consoleMeter) {
                    float cPeak = 0.0f;
                    if (SUCCEEDED(consoleMeter->GetPeakValue(&cPeak))) {
                        anyMeterValid = true;
                        if (cPeak > 0.002f) hasMasterSound = true;
                    } else {
                        consoleMeter = nullptr;
                    }
                }
                if (!anyMeterValid) hasMasterSound = device || consoleDevice;

                if (!m_fullscreenHidden.load() && (hasMasterSound || playingNow)) {
                    if (nowMs - lastMusicPeakPollMs >= 90ULL) {
                        lastMusicPeakPollMs = nowMs;
                        const float musicPeak = sampleDedicatedMusicPeak(devEnum.get(), device.get(), consoleDevice.get());
                        m_audioPeak.store(musicPeak);
                        if (musicPeak > 0.008f) {
                            m_musicAudioHoldUntilMs.store(nowMs + 1400ULL);
                        }
                    }
                    if (hasMasterSound && (nowMs - lastImAudioPollMs >= 140ULL)) {
                        lastImAudioPollMs = nowMs;
                        PollFastImAudioPulses(device.get(), consoleDevice.get());
                    }
                } else {
                    if (m_audioPeak.load() > 0.0f) {
                        m_audioPeak.store(0.0f);
                    }
                }
                // 关键根治：一旦系统主音频进入静音，立即复位全部 IM 脉冲状态，防止首条消息后 wasActive 永久卡死导致后续微信消息全部失效！
                if (!hasMasterSound && !m_imAudioStates.empty()) {
                    for (auto& [k, st] : m_imAudioStates) {
                        if (st.wasActive || st.silentSinceMs == 0) {
                            st.silentSinceMs = nowMs;
                        }
                        st.wasActive = false;
                        st.activeTicks = 0;
                        st.activeStartMs = 0;
                    }
                }

                if (epVol && (nowMs - lastVolPollMs >= 160ULL)) {
                    lastVolPollMs = nowMs;
                    float curV = 0.0f;
                    BOOL curM = FALSE;
                    if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&curV)) && SUCCEEDED(epVol->GetMute(&curM))) {
                        const int vPct = static_cast<int>(std::lround(curV * 100.0f));
                        const bool muted = (curM != FALSE);
                        if (m_lastVolPct < 0) {
                            // The initial read can fail while the endpoint is
                            // waking. Seed silently on the first good sample.
                            m_lastVolPct = vPct;
                            m_lastMuted = muted;
                        } else {
                            if (muted != m_lastMuted) {
                                m_lastMuted = muted;
                                m_lastVolPct = vPct;
                                wchar_t buf[64]{};
                                _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
                                             muted ? L"🔇 系统音频已静音" : L"🔊 已取消静音 · %d%%", vPct);
                                TriggerHud(muted ? HudKind::Mute : HudKind::Volume, buf, vPct, 1850);
                            } else if (std::abs(vPct - m_lastVolPct) >= 2) {
                                m_lastVolPct = vPct;
                                wchar_t buf[64]{};
                                _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"🔊 音量  %d%%", vPct);
                                TriggerHud(HudKind::Volume, buf, vPct, 1650);
                            }
                        }
                    } else {
                        epVol = nullptr;
                        m_lastVolPct = -1;
                    }
                }

                // 当 MacDock 主进程通过命名管道持续推送媒体快照时，仅在曲目切换需要刷新封面或主进程断连时才回退本进程 SMTC 查询，消灭双倍轮询！
                const bool hostMediaFresh =
                    m_pipeWriter.Connected() &&
                    (nowMs - m_lastHostMediaMs.load(std::memory_order_acquire) < 6000ULL);
                const bool forcePollNow = m_forceMediaPoll.exchange(false, std::memory_order_acq_rel);
                const uint64_t mediaPollInterval = hostMediaFresh ? 12000ULL : (playingNow ? 1600ULL : 3200ULL);
                if (forcePollNow || (nowMs - lastMediaPollMs >= mediaPollInterval)) {
                    lastMediaPollMs = nowMs;
                    PollMediaSession(gsmtcMgr, workerWic.get(), forcePollNow);
                } else if (playingNow && (nowMs - lastLyricFastMs >= 75ULL)) {
                    lastLyricFastMs = nowMs;
                    FastTickLyricTimeline();
                }

                // 主进程实时提醒事件文件（微信/邮件）保持 450ms 快速响应（仅单次 stat 几乎零开销，有更新才投递 UI 线程解析）
                if (nowMs - lastLiveEventPollMs >= 450ULL) {
                    lastLiveEventPollMs = nowMs;
                    const std::wstring dir = GetRoamingMacDockDir();
                    if (!dir.empty()) {
                        WIN32_FILE_ATTRIBUTE_DATA fad{};
                        if (GetFileAttributesExW((dir + L"\\island_live_event.json").c_str(), GetFileExInfoStandard,
                                                 &fad)) {
                            const uint64_t wt =
                                (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                fad.ftLastWriteTime.dwLowDateTime;
                            if (wt != 0 && wt != lastSeenLiveEventWriteTime) {
                                lastSeenLiveEventWriteTime = wt;
                                if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                                    PostMessageW(hw, kMsgExternalLiveEvent, 0, 0);
                                }
                            }
                        }
                    }
                }
                if (nowMs - lastMetricsPollMs >= 3200ULL) {
                    lastMetricsPollMs = nowMs;
                    PollSystemMetricsAiAndWeChat();
                }

                const DWORD waitMs = (playingNow || (hasMasterSound && anyMeterValid)) ? 45u : 180u;
                if (m_stopEvent) {
                    if (WaitForSingleObject(m_stopEvent, waitMs) == WAIT_OBJECT_0) break;
                } else {
                    Sleep(waitMs);
                }
            }
        });
#endif
    }

    // 纯本地单调时钟推进歌词时间轴（0 次跨进程 SMTC / NPSMSvc RPC，彻底解决播放 QQ 音乐时服务主机高 CPU！）
    void FastTickLyricTimeline() {
        bool wokeUi = false;
        {
            std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
            if (!m_lyricBridge->media.hasSession || !m_lyricBridge->media.playing) {
                return;
            }
            if (m_lyricBridge->media.durationSec <= 1.0 && m_lyricBridge->fallbackLyricsDurationSec > 1.0) {
                m_lyricBridge->media.durationSec = m_lyricBridge->fallbackLyricsDurationSec;
            }
            m_lyricBridge->media.positionSec = m_lyricBridge->islandTimeline.InterpolateNow(
                m_lyricBridge->media.playing, m_lyricBridge->media.durationSec, std::chrono::steady_clock::now());
            if (!m_lyricBridge->hostLyricsVisible && !m_lyricBridge->lyricLines.empty()) {
                std::wstring curL, nextL;
                // 提前 90ms 预判补偿渲染管线延迟，并写回 media.inlineLyric / nextLyric，彻底根治歌词滞后于实际播放进度！
                universal_lyrics::PickSyncedLyricAt(m_lyricBridge->lyricLines, m_lyricBridge->media.positionSec + 0.09,
                                                    curL, nextL);
                m_lyricBridge->media.inlineLyric = curL;
                m_lyricBridge->media.nextLyric = nextL;
                if (!curL.empty() && curL != m_lyricBridge->lastFastRenderedLyric) {
                    m_lyricBridge->lastFastRenderedLyric = curL;
                    m_lyricBridge->mediaUpdated.store(true);
                    wokeUi = true;
                }
            }
        }
        if (wokeUi) {
            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                PostMessageW(hw, kMsgLyricUpdated, 0, 0);
            }
        }
    }

    void PollFastImAudioPulses(IMMDevice* devMulti, IMMDevice* devConsole) {
        if (!m_wechatAlertEnabled.load() || m_fullscreenHidden.load()) return;
        if (IsVisiblePopupMenuActive()) return;

        HWND fgWnd = GetForegroundWindow();
        DWORD fgPid = 0;
        std::wstring fgExeBase;
        if (fgWnd) {
            GetWindowThreadProcessId(fgWnd, &fgPid);
            if (fgPid > 4) {
                if (HANDLE hfg = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fgPid)) {
                    wchar_t fbuf[MAX_PATH * 2]{};
                    DWORD flen = ARRAYSIZE(fbuf);
                    if (QueryFullProcessImageNameW(hfg, 0, fbuf, &flen) && flen > 0) {
                        const wchar_t* fn = wcsrchr(fbuf, L'\\');
                        fgExeBase = universal_lyrics::ToLowerCopy(fn ? (fn + 1) : fbuf);
                    }
                    CloseHandle(hfg);
                }
            }
        }
        // 当微信视频号 / 小程序独立窗口 (WeChatAppEx.exe) 在前台播放视频时，禁止将微信视频音频误报为新消息 HUD 盖掉音乐胶囊！
        const bool wechatVideoFg = (fgExeBase == L"wechatappex.exe" || fgExeBase == L"weixin.exe" ||
                                    fgExeBase == L"wechat.exe");

        struct AppPeak {
            float peak = 0.0f;
            std::wstring appName;
            std::wstring exePath;
        };
        std::unordered_map<std::wstring, AppPeak> peaks;

        IMMDevice* devs[2] = {devMulti, (devConsole != devMulti) ? devConsole : nullptr};
        for (IMMDevice* d : devs) {
            if (!d) continue;
            winrt::com_ptr<IAudioSessionManager2> mgr;
            if (FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(mgr.put()))) ||
                !mgr) {
                continue;
            }
            winrt::com_ptr<IAudioSessionEnumerator> sEnum;
            if (FAILED(mgr->GetSessionEnumerator(sEnum.put())) || !sEnum) continue;
            int count = 0;
            sEnum->GetCount(&count);
            for (int i = 0; i < count; ++i) {
                winrt::com_ptr<IAudioSessionControl> ctrl;
                if (FAILED(sEnum->GetSession(i, ctrl.put())) || !ctrl) continue;
                winrt::com_ptr<IAudioSessionControl2> ctrl2;
                if (FAILED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2), ctrl2.put_void())) || !ctrl2) continue;
                DWORD spid = 0;
                if (FAILED(ctrl2->GetProcessId(&spid)) || spid <= 4 || spid == fgPid) continue;
                winrt::com_ptr<IAudioMeterInformation> smeter;
                if (FAILED(ctrl->QueryInterface(__uuidof(IAudioMeterInformation), smeter.put_void())) || !smeter) {
                    continue;
                }
                float pk = 0.0f;
                if (FAILED(smeter->GetPeakValue(&pk))) continue;

                if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spid)) {
                    wchar_t pbuf[MAX_PATH * 2]{};
                    DWORD plen = ARRAYSIZE(pbuf);
                    if (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) && plen > 0) {
                        const wchar_t* fn = wcsrchr(pbuf, L'\\');
                        fn = fn ? (fn + 1) : pbuf;
                        std::wstring appKey, appName;
                        if (_wcsicmp(fn, L"Weixin.exe") == 0 || _wcsicmp(fn, L"WeChat.exe") == 0) {
                            appKey = L"wechat";
                            appName = L"微信";
                        } else if (_wcsicmp(fn, L"QQ.exe") == 0) {
                            appKey = L"qq";
                            appName = L"QQ";
                        } else if (_wcsicmp(fn, L"TIM.exe") == 0) {
                            appKey = L"tim";
                            appName = L"TIM";
                        } else if (_wcsicmp(fn, L"AliWorkbench.exe") == 0 || _wcsicmp(fn, L"Qianniu.exe") == 0) {
                            appKey = L"aliworkbench";
                            appName = L"千牛";
                        } else if (_wcsicmp(fn, L"DingTalk.exe") == 0) {
                            appKey = L"dingtalk";
                            appName = L"钉钉";
                        } else if (_wcsicmp(fn, L"Feishu.exe") == 0 || _wcsicmp(fn, L"Lark.exe") == 0) {
                            appKey = L"feishu";
                            appName = L"飞书";
                        }
                        if (!appKey.empty()) {
                            auto& ap = peaks[appKey];
                            if (pk > ap.peak) ap.peak = pk;
                            if (ap.appName.empty()) ap.appName = appName;
                            if (ap.exePath.empty()) ap.exePath.assign(pbuf, plen);
                        }
                    }
                    CloseHandle(hp);
                }
            }
        }

        const uint64_t nowMs = GetTickCount64();
        for (auto& [key, state] : m_imAudioStates) {
            if (peaks.find(key) == peaks.end()) {
                if (state.wasActive || state.silentSinceMs == 0) {
                    state.silentSinceMs = nowMs;
                }
                state.wasActive = false;
                state.activeTicks = 0;
                state.activeStartMs = 0;
            }
        }
        for (const auto& [key, ap] : peaks) {
            if (key == L"wechat" && wechatVideoFg) {
                auto& st = m_imAudioStates[key];
                st.wasActive = true;
                st.activeTicks = 10;
                st.silentSinceMs = 0;
                st.longAudioCooldownUntilMs = nowMs + 12000ULL;
                continue;
            }
            auto& st = m_imAudioStates[key];
            if (ap.peak > 0.009f) {
                if (st.activeStartMs == 0) st.activeStartMs = nowMs;
                ++st.activeTicks;
                // UX-07：若单次发声持续 >= 1800ms（语音通话/视频号/语音消息播放），进入 12s 长音频冷却期，
                // 避免说话间歇或通话静音片段每隔 1.6 秒不断误报“微信收到新消息”！
                if (nowMs - st.activeStartMs >= 1800ULL) {
                    st.longAudioCooldownUntilMs = nowMs + 12000ULL;
                }
                const bool silentLongEnough = (st.silentSinceMs == 0) || (nowMs - st.silentSinceMs >= 2200ULL);
                const bool inLongAudioCooldown = (nowMs < st.longAudioCooldownUntilMs);
                if (!st.wasActive && st.activeTicks == 1 && silentLongEnough && !inLongAudioCooldown &&
                    (nowMs - st.lastFireMs >= 2600ULL) &&
                    (nowMs - m_lastAlertTriggerMs.load() >= 1500ULL)) {
                    st.lastFireMs = nowMs;
                    m_lastAlertTriggerMs.store(nowMs);
                    st.wasActive = true;
                    st.silentSinceMs = 0;
                    if (key == L"wechat" && !ap.exePath.empty()) {
                        std::lock_guard<std::mutex> lk(m_hudMutex);
                        m_wechatExePath = ap.exePath;
                    }
                    const std::wstring hudMsg = L"💬 " + ap.appName + L"收到新消息 · 点击立即查看";
                    TriggerIncomingAppAlert(key, ap.appName, ap.exePath, hudMsg, nullptr);
                }
                st.wasActive = true;
                st.silentSinceMs = 0;
            } else if (ap.peak <= 0.003f) {
                if (st.wasActive || st.silentSinceMs == 0) {
                    st.silentSinceMs = nowMs;
                }
                st.wasActive = false;
                st.activeTicks = 0;
                st.activeStartMs = 0;
            }
        }
    }

    void PollMediaSession(const GlobalSystemMediaTransportControlsSessionManager& mgr, IWICImagingFactory* workerWic,
                          bool forceCoverRefresh = false) {
#ifdef MACDOCK_INTERNAL_VERIFY
        (void)fixture_boundary::BlockExternal();
        return;
#else
        if (m_workerStop.load()) return;
        uint64_t observedSequence{},observedRevision{};
        uint32_t observedArt{};
        {
            std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
            if (m_lyricBridge->stop.load()) return;
            observedSequence=m_lyricBridge->hostSequence;
            observedRevision=m_lyricBridge->trackRevision;
            observedArt=m_lastHostArtRev.load(std::memory_order_acquire);
        }
        MediaSnapshot next;
        double smtcRawPos = 0.0;
        double smtcExtrapPos = 0.0;
        const uint64_t nowMs = GetTickCount64();
        const bool musicAudioLive = (m_audioPeak.load() > 0.008f) || (nowMs < m_musicAudioHoldUntilMs.load());

        auto& cache=m_lyricBridge->poll;
        if (mgr) {
            try {
                auto sess = universal_lyrics::SelectBestMediaSession(mgr);
                if (sess) {
                    const std::wstring appId(sess.SourceAppUserModelId());
                    next.sourceApp = universal_lyrics::FriendlyPlayerName(appId);
                    next.hasSession = true;
                    auto pb = sess.GetPlaybackInfo();
                    if (pb) {
                        next.playing =
                            (pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                    }
                    auto tl = sess.GetTimelineProperties();
                    if (tl) {
                        universal_lyrics::ExtractSmtcTimelineSeconds(tl, next.playing, smtcRawPos, smtcExtrapPos,
                                                                      next.durationSec);
                        next.positionSec = smtcExtrapPos;
                    }

                    const bool sessionChanged = (appId != cache.appId);
                    const bool tlTrackJump =
                        (std::fabs(next.durationSec - cache.lastDuration) > 1.5) ||
                        (next.durationSec > 5.0 && smtcRawPos + 2.5 < cache.lastRawPosition);
                    const bool playChanged = (next.playing != cache.lastPlaying);
                    const bool propsEvent = sessionChanged || tlTrackJump || playChanged || cache.title.empty();
                    const bool forceFreshCover =
                        forceCoverRefresh && (cache.lastQuery == 0 || nowMs - cache.lastQuery >= 200ULL);
                    const bool needPropsQuery =
                        forceFreshCover ||
                        universal_lyrics::ShouldQuerySmtcMediaProperties(
                            sessionChanged, !cache.title.empty(), propsEvent, nowMs, cache.lastQuery, 260ULL);
                    cache.lastDuration = next.durationSec;
                    cache.lastRawPosition = smtcRawPos;
                    cache.lastPlaying = next.playing;

                    if (needPropsQuery) {
                        cache.lastQuery = nowMs;
                        auto props = media_stop::Await(*m_mediaStop,[&] { return sess.TryGetMediaPropertiesAsync(); });
                        if (props) {
                            next.title = universal_lyrics::TrimCopy(std::wstring(props.Title()));
                            next.artist = universal_lyrics::TrimCopy(std::wstring(props.Artist()));
                            universal_lyrics::NormalizeMediaMetadataForApp(next.sourceApp, next.title, next.artist);
                            cache.appId = appId;
                            cache.title = next.title;
                            cache.artist = next.artist;
                            if (next.title.empty() && next.artist.empty()) {
                                next.hasSession = false;
                            } else if (workerWic) {
                                // Hash every byte of a bounded, complete read. A short read or
                                // a failed decode cannot evict a valid image of the same track.
                                const auto loadCover = [&] {
                                    auto thumbRef = props.Thumbnail();
                                    if (!thumbRef) return;
                                    auto stream = media_stop::Await(*m_mediaStop, [&] { return thumbRef.OpenReadAsync(); });
                                    if (!stream) return;
                                    const auto length = stream.Size();
                                    if (!length || length >= 4 * 1024 * 1024) return;
                                    const auto sz = static_cast<uint32_t>(length);
                                    winrt::Windows::Storage::Streams::Buffer buf(sz);
                                    auto bytes = media_stop::Await(*m_mediaStop, [&] {
                                        return stream.ReadAsync(buf,sz,winrt::Windows::Storage::Streams::InputStreamOptions::None);
                                    });
                                    if (!bytes || bytes.Length()!=sz || !bytes.data() || m_workerStop.load()) return;
                                    const auto* raw=bytes.data();
                                    uint64_t hash=(14695981039346656037ULL ^ sz)*1099511628211ULL;
                                    for (uint32_t i=0;i<sz;++i) hash=(hash ^ raw[i])*1099511628211ULL;
                                    if (!hash) hash=1;
                                    {
                                        std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
                                        if (m_lyricBridge->Matches(next.hasSession,next.title,next.artist,next.sourceApp) &&
                                            hash==m_lyricBridge->media.coverHash &&
                                            !m_lyricBridge->media.coverBgra.empty()) return;
                                    }
                                    DecodeCoverAndExtractColor(workerWic,raw,sz,next);
                                    if (!next.coverBgra.empty()) next.coverHash=hash;
                                };
                                loadCover();
                            }
                        }
                    } else {
                        // 节流复用已缓存曲目与专辑封面，避免高频跨进程呼叫 NPSMSvc TryGetMediaPropertiesAsync！
                        next.title = cache.title;
                        next.artist = cache.artist;
                        if (next.title.empty() && next.artist.empty()) {
                            next.hasSession = false;
                        }
                    }
                } else {
                    cache.appId.clear();
                    cache.title.clear();
                    cache.artist.clear();
                    cache.lastDuration = 0.0;
                    cache.lastRawPosition = 0.0;
                    cache.lastPlaying = false;
                }
            } catch (...) {
                // 若微信视频等抢占导致 SMTC TryGetMediaPropertiesAsync 异常，必须重置 smtcReportedState 允许窗口标题+音乐音频回退接管
                if (next.title.empty()) {
                    next.hasSession = false;
                }
            }
        }

        if (m_workerStop.load()) return;
        bool hasSyncedLyricsNow = false;
        std::wstring prevInlineLyric;
        {
            std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
            if (m_lyricBridge->Matches(next.hasSession,next.title,next.artist,next.sourceApp)) {
                hasSyncedLyricsNow=!m_lyricBridge->lyricLines.empty();
                prevInlineLyric=m_lyricBridge->media.inlineLyric;
            }
        }
        if (universal_lyrics::ShouldRunPlayerWindowFallbackScan(
                next.hasSession && !next.title.empty(), next.playing, hasSyncedLyricsNow, nowMs,
                cache.lastScan)) {
            cache.lastScan = nowMs;
            cache.window = universal_lyrics::ScanRunningMusicPlayerWindows();
        }
        const auto& winFallback = cache.window;
        const bool sameFallback=!next.hasSession || (next.sourceApp==winFallback.sourceApp &&
            (winFallback.title.empty() || next.title==winFallback.title));
        if (sameFallback && !winFallback.desktopLyricLine.empty() && (next.playing || musicAudioLive)) {
            next.inlineLyric = winFallback.desktopLyricLine;
            next.hasSession = true;
        } else if (!hasSyncedLyricsNow && !prevInlineLyric.empty() && next.playing) {
            next.inlineLyric = prevInlineLyric;
        }
        // 当 SMTC 无活跃曲目，或 SMTC 会话已暂停但另一款无 SMTC 第三方音乐软件正在发声时，允许窗口回退通道接管显示！
        const bool fallbackOverridePaused =
            winFallback.found && !next.playing && musicAudioLive &&
            (!next.hasSession || next.title.empty() ||
             universal_lyrics::ToLowerCopy(next.sourceApp) != universal_lyrics::ToLowerCopy(winFallback.sourceApp));
        if (winFallback.found && (!next.hasSession || next.title.empty() || fallbackOverridePaused)) {
            next.hasSession = true;
            next.title = winFallback.title;
            next.artist = winFallback.artist.empty() ? winFallback.sourceApp : winFallback.artist;
            next.sourceApp = winFallback.sourceApp;
            universal_lyrics::NormalizeMediaMetadataForApp(next.sourceApp, next.title, next.artist);
            next.coverBgra.clear();
            next.coverHash=0;
            next.coverW=next.coverH=0;
            next.inlineLyric=winFallback.desktopLyricLine;
            smtcRawPos=smtcExtrapPos=0.0;
            next.durationSec=0.0;
            next.playing = musicAudioLive;
        }

        // 严禁在 SMTC 明确上报 Paused 时再用音频峰值覆盖 next.playing = true，彻底消灭 420ms 震荡弹跳！

        if (m_workerStop.load()) return;
        const auto trackKey=SharedLyricBridge::TrackKey(next.hasSession,next.title,next.artist,next.sourceApp);
        bool shouldFetchLyrics=false;
        std::wstring fetchTitle,fetchArtist,fetchSource;
        double fetchDuration=0.0;
        uint64_t fetchRevision{};
        auto bridge=m_lyricBridge;
        {
            std::lock_guard<std::mutex> lk(bridge->mutex);
            if (bridge->stop.load() || m_workerStop.load() || bridge->trackRevision!=observedRevision) return;
            const auto lastHost=m_lastHostMediaMs.load(std::memory_order_acquire);
            const auto now=GetTickCount64();
            const bool hostCurrent = observedSequence!=bridge->hostSequence ||
                (m_pipeWriter.Connected() && lastHost && now>=lastHost && now-lastHost<6000);
            const bool same=bridge->Matches(next.hasSession,next.title,next.artist,next.sourceApp);
            auto& current=bridge->media;
            const bool validArt=!next.coverBgra.empty() && next.coverHash && next.coverW>0 && next.coverH>0;
            if (hostCurrent) {
                // A local query is allowed to supply missing pixels, never to
                // rewind the host's timeline, track, playback state or lyrics.
                if (!same || observedArt!=m_lastHostArtRev.load(std::memory_order_acquire)) return;
                if (validArt && (next.coverHash!=current.coverHash || current.coverBgra.empty())) {
                    SharedLyricBridge::TransferCover(current,next);
                    bridge->coverBitmapDirty=true;
                    bridge->mediaUpdated.store(true);
                }
            } else {
                if (!same) bridge->ResetTrack(trackKey);
                bridge->hostLyricsVisible=false;
                if (next.durationSec<=1.0 && bridge->fallbackLyricsDurationSec>1.0)
                    next.durationSec=bridge->fallbackLyricsDurationSec;
                const bool changedCover=validArt && (next.coverHash!=current.coverHash || current.coverBgra.empty());
                if (changedCover) bridge->coverBitmapDirty=true;
                next.positionSec=bridge->islandTimeline.Update(trackKey,next.playing,smtcRawPos,smtcExtrapPos,
                                                              next.durationSec,std::chrono::steady_clock::now());
                if (!bridge->lyricLines.empty())
                    universal_lyrics::PickSyncedLyricAt(bridge->lyricLines,next.positionSec+0.09,
                                                        next.inlineLyric,next.nextLyric);
                const bool changed = !same || changedCover || next.playing!=current.playing ||
                    next.inlineLyric!=current.inlineLyric || next.nextLyric!=current.nextLyric ||
                    next.durationSec!=current.durationSec || (!next.playing && next.positionSec!=current.positionSec);
                if (!validArt && same) SharedLyricBridge::TransferCover(next,current);
                m_mediaPlaying.store(next.hasSession && next.playing);
                current=std::move(next);
                if (changed) bridge->mediaUpdated.store(true);
            }
            if (current.hasSession && !current.title.empty() && !bridge->hostLyricsVisible &&
                bridge->fetchedLyricTrackKey!=trackKey && !bridge->fetchingLyrics.load()) {
                fetchTitle=current.title;
                fetchArtist=current.artist;
                fetchSource=current.sourceApp;
                fetchDuration=current.durationSec;
                fetchRevision=bridge->trackRevision;
                shouldFetchLyrics=!bridge->fetchingLyrics.exchange(true);
            }
        }

        if (shouldFetchLyrics) {
            // A detached request owns only the bridge. Failed dispatch and
            // exceptions must release the ticket, not poison future retries.
            try {
                std::thread([bridge,trackKey,fetchRevision,fetchTitle,fetchArtist,fetchSource,fetchDuration]() {
                    struct Ticket {
                        SharedLyricBridge& state;
                        ~Ticket() { state.fetchingLyrics.store(false); }
                    } ticket{*bridge};
                    const auto valid=[&] {
                        return !bridge->stop.load() && !bridge->hostLyricsVisible &&
                               bridge->trackRevision==fetchRevision && bridge->lyricTrackKey==trackKey;
                    };
                    try {
                        {
                            std::lock_guard<std::mutex> lk(bridge->mutex);
                            if (!valid()) return;
                        }
                        double duration=0.0;
                        auto lines=universal_lyrics::FetchSyncedLyricsUniversal(fetchTitle,fetchArtist,fetchSource,
                                                                               fetchDuration,&duration);
                        std::lock_guard<std::mutex> lk(bridge->mutex);
                        if (!valid()) return;
                        bridge->lyricLines=std::move(lines);
                        if (duration>1.0) {
                            bridge->fallbackLyricsDurationSec=duration;
                            if (bridge->media.durationSec<=1.0) bridge->media.durationSec=duration;
                        }
                        if (!bridge->lyricLines.empty()) {
                            const double pos=bridge->islandTimeline.InterpolateNow(
                                bridge->media.playing,bridge->media.durationSec,std::chrono::steady_clock::now());
                            universal_lyrics::PickSyncedLyricAt(bridge->lyricLines,pos+0.09,
                                                                bridge->media.inlineLyric,bridge->media.nextLyric);
                        }
                        bridge->fetchedLyricTrackKey=trackKey;
                        bridge->mediaUpdated.store(true);
                        if (HWND hw=bridge->hwnd.load(); hw && !bridge->stop.load())
                            PostMessageW(hw,kMsgLyricUpdated,0,0);
                    } catch (...) {
                        // No result committed: the next eligible poll may retry.
                    }
                }).detach();
            } catch (...) {
                bridge->fetchingLyrics.store(false);
            }
        }
#endif
    }

    // 解码专辑封面并自动提取高饱和主色调（岛仔 Fly-Star 同款专辑流光氛围色算法）
    static void DecodeCoverAndExtractColor(IWICImagingFactory* wic, const uint8_t* bytes, size_t len,
                                           MediaSnapshot& out) {
        if (!wic || !bytes || len == 0) return;
        winrt::com_ptr<IWICStream> stream;
        if (FAILED(wic->CreateStream(stream.put())) || !stream) return;
        if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(len)))) return;
        winrt::com_ptr<IWICBitmapDecoder> dec;
        if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, dec.put())) ||
            !dec) {
            return;
        }
        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(dec->GetFrame(0, frame.put())) || !frame) return;
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) || !scaler) return;
        if (FAILED(scaler->Initialize(frame.get(), 96, 96, WICBitmapInterpolationModeHighQualityCubic))) return;
        winrt::com_ptr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(conv.put())) || !conv) return;
        if (FAILED(conv->Initialize(scaler.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) {
            return;
        }
        out.coverW = 96;
        out.coverH = 96;
        out.coverBgra.resize(96 * 96 * 4);
        if (FAILED(conv->CopyPixels(nullptr, 96 * 4, static_cast<UINT>(out.coverBgra.size()), out.coverBgra.data()))) {
            out.coverBgra.clear();
            return;
        }

        double sumR = 0.0, sumG = 0.0, sumB = 0.0, weightSum = 0.0;
        for (size_t i = 0; i + 3 < out.coverBgra.size(); i += 16) {
            const float b = out.coverBgra[i] / 255.0f;
            const float g = out.coverBgra[i + 1] / 255.0f;
            const float r = out.coverBgra[i + 2] / 255.0f;
            const float maxC = std::max({r, g, b});
            const float minC = std::min({r, g, b});
            const float sat = (maxC > 0.05f) ? ((maxC - minC) / maxC) : 0.0f;
            if (maxC > 0.18f && maxC < 0.96f && sat > 0.20f) {
                const double w = static_cast<double>(sat * sat) + 0.1;
                sumR += r * w;
                sumG += g * w;
                sumB += b * w;
                weightSum += w;
            }
        }
        if (weightSum > 0.01) {
            out.dominantR = std::clamp(static_cast<float>(sumR / weightSum) * 1.15f + 0.12f, 0.25f, 1.0f);
            out.dominantG = std::clamp(static_cast<float>(sumG / weightSum) * 1.15f + 0.12f, 0.25f, 1.0f);
            out.dominantB = std::clamp(static_cast<float>(sumB / weightSum) * 1.15f + 0.12f, 0.25f, 1.0f);
        }
    }

    void PollSystemMetricsAiAndWeChat() {
        bool metricsChanged = false;
        MEMORYSTATUSEX mem{sizeof(mem)};
        if (GlobalMemoryStatusEx(&mem)) {
            const int newRam = static_cast<int>(mem.dwMemoryLoad);
            const int prevRam = m_ramPct.load();
            if (prevRam == 0 || std::abs(newRam - prevRam) >= 2) {
                m_ramPct.store(newRam);
                metricsChanged = true;
            }
        }
        SYSTEM_POWER_STATUS sps{};
        if (GetSystemPowerStatus(&sps) && sps.BatteryLifePercent <= 100) {
            const int bPct = static_cast<int>(sps.BatteryLifePercent);
            const bool charging = (sps.ACLineStatus == 1 || (sps.BatteryFlag & 8) != 0);
            if (m_hasPrevChargeState && charging != m_batCharging.load()) {
                wchar_t buf[80]{};
                _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
                             charging ? L"⚡ 电源已接入 · 正在充电 (%d%%)" : L"🔋 已切换至电池供电 (%d%%)", bPct);
                TriggerHud(HudKind::Charging, buf, bPct, 2400);
            }
            m_hasPrevChargeState = true;
            if (m_batPct.exchange(bPct) != bPct) metricsChanged = true;
            if (m_batCharging.exchange(charging) != charging) metricsChanged = true;
        }

        FILETIME idle{}, kernel{}, user{};
        if (GetSystemTimes(&idle, &kernel, &user)) {
            auto toU64 = [](const FILETIME& ft) {
                return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            };
            const uint64_t i = toU64(idle), k = toU64(kernel), u = toU64(user);
            if (m_prevTotalCpu > 0) {
                const uint64_t dIdle = i - m_prevIdleCpu;
                const uint64_t dTotal = (k + u) - m_prevTotalCpu;
                if (dTotal > 0) {
                    const int busy = static_cast<int>(
                        std::clamp<uint64_t>((dTotal - std::min(dIdle, dTotal)) * 100 / dTotal, 0, 100));
                    const int prevCpu = m_cpuPct.load();
                    // 滞回阈值 3%：防止 1% 抖动触发空闲胶囊无效重绘（BUG-12）
                    if (prevCpu == 0 || std::abs(busy - prevCpu) >= 3) {
                        m_cpuPct.store(busy);
                        metricsChanged = true;
                    }
                }
            }
            m_prevIdleCpu = i;
            m_prevTotalCpu = k + u;
        }

        SYSTEMTIME stNow{};
        GetLocalTime(&stNow);
        if (stNow.wMinute != m_lastMetricMinute) {
            m_lastMetricMinute = stNow.wMinute;
            if (GetCompactMode() == CompactMode::MinimalClock) {
                metricsChanged = true;
            }
        }

        // Item 14：三层 AI 助手深度探测（20+ 客户端进程 + 浏览器/终端窗口标题 + 已启用 AI 额度配置），告别长期「待命中」
        std::wstring detectedAi;
        std::wstring allAi;
        auto appendAi = [&](const wchar_t* name, bool preferFront = false) {
            if (!name || !name[0]) return;
            if (preferFront || detectedAi.empty()) detectedAi = name;
            if (allAi.find(name) == std::wstring::npos) {
                if (preferFront && !allAi.empty()) {
                    allAi = std::wstring(name) + L" / " + allAi;
                } else {
                    if (!allAi.empty()) allAi += L" / ";
                    allAi += name;
                }
            }
        };
        std::unordered_set<DWORD> wechatPids;
        std::wstring wechatExePath;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            if (Process32FirstW(snap, &pe)) {
                do {
                    const wchar_t* fn = pe.szExeFile;
                    if (_wcsicmp(fn, L"Antigravity.exe") == 0) appendAi(L"Antigravity");
                    else if (_wcsicmp(fn, L"Cursor.exe") == 0) appendAi(L"Cursor");
                    else if (_wcsicmp(fn, L"Windsurf.exe") == 0) appendAi(L"Windsurf");
                    else if (_wcsicmp(fn, L"Trae.exe") == 0 || _wcsicmp(fn, L"Trae CN.exe") == 0) appendAi(L"Trae");
                    else if (_wcsicmp(fn, L"Kiro.exe") == 0) appendAi(L"Kiro");
                    else if (_wcsicmp(fn, L"claude.exe") == 0 || _wcsicmp(fn, L"claude-code.exe") == 0) appendAi(L"Claude");
                    else if (_wcsicmp(fn, L"codex.exe") == 0) appendAi(L"CodeX");
                    else if (_wcsicmp(fn, L"WorkBuddy.exe") == 0) appendAi(L"WorkBuddy");
                    else if (_wcsicmp(fn, L"ChatGPT.exe") == 0) appendAi(L"ChatGPT");
                    else if (_wcsicmp(fn, L"Doubao.exe") == 0 || _wcsicmp(fn, L"DoubaoWork.exe") == 0) appendAi(L"豆包");
                    else if (_wcsicmp(fn, L"DeepSeek.exe") == 0) appendAi(L"DeepSeek");
                    else if (_wcsicmp(fn, L"Kimi.exe") == 0) appendAi(L"Kimi");
                    else if (_wcsicmp(fn, L"Yuanbao.exe") == 0) appendAi(L"腾讯元宝");
                    else if (_wcsicmp(fn, L"Tongyi.exe") == 0) appendAi(L"通义千问");
                    else if (_wcsicmp(fn, L"Cherry Studio.exe") == 0 || _wcsicmp(fn, L"CherryStudio.exe") == 0) appendAi(L"Cherry Studio");
                    else if (_wcsicmp(fn, L"Chatbox.exe") == 0) appendAi(L"Chatbox");
                    else if (_wcsicmp(fn, L"LM Studio.exe") == 0) appendAi(L"LM Studio");
                    else if (_wcsicmp(fn, L"ollama.exe") == 0 || _wcsicmp(fn, L"ollama app.exe") == 0) appendAi(L"Ollama");
                    else if (_wcsicmp(fn, L"Weixin.exe") == 0 || _wcsicmp(fn, L"WeChat.exe") == 0) {
                        wechatPids.insert(pe.th32ProcessID);
                        if (wechatExePath.empty()) {
                            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                                wchar_t pbuf[MAX_PATH * 2]{};
                                DWORD plen = ARRAYSIZE(pbuf);
                                if (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) && plen > 0) {
                                    wechatExePath.assign(pbuf, plen);
                                }
                                CloseHandle(hp);
                            }
                        }
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }

        // 第二层：扫描当前可见窗口标题（覆盖浏览器中的 ChatGPT/Claude/Gemini/DeepSeek/豆包/Kimi/Grok 与终端内 Claude Code/Codex/Gemini CLI）
        struct AiWindowScanCtx {
            HWND fg = nullptr;
            std::wstring fgAi;
            std::vector<std::wstring> otherAis;
        } aiWinCtx{GetForegroundWindow()};
        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                if (!IsWindowVisible(hwnd)) return TRUE;
                wchar_t title[256]{};
                // Item 3 修复：改用内核直读 InternalGetWindowText，绝不向已最小化/挂起窗口（如 QQNT）跨进程发送同步 WM_GETTEXT！
                if (InternalGetWindowText(hwnd, title, ARRAYSIZE(title)) <= 0) return TRUE;
                const std::wstring low = universal_lyrics::ToLowerCopy(title);
                const wchar_t* hit = nullptr;
                if (low.find(L"antigravity") != std::wstring::npos) hit = L"Antigravity";
                else if (low.find(L"chatgpt") != std::wstring::npos) hit = L"ChatGPT";
                else if (low.find(L"claude") != std::wstring::npos) hit = L"Claude";
                else if (low.find(L"gemini") != std::wstring::npos) hit = L"Gemini";
                else if (low.find(L"deepseek") != std::wstring::npos) hit = L"DeepSeek";
                else if (low.find(L"codex") != std::wstring::npos) hit = L"CodeX";
                else if (low.find(L"cursor") != std::wstring::npos) hit = L"Cursor";
                else if (low.find(L"windsurf") != std::wstring::npos) hit = L"Windsurf";
                else if (low.find(L"trae") != std::wstring::npos) hit = L"Trae";
                else if (low.find(L"grok") != std::wstring::npos) hit = L"Grok";
                else if (low.find(L"kimi") != std::wstring::npos) hit = L"Kimi";
                else if (low.find(L"perplexity") != std::wstring::npos) hit = L"Perplexity";
                else if (low.find(L"豆包") != std::wstring::npos) hit = L"豆包";
                else if (low.find(L"通义") != std::wstring::npos || low.find(L"千问") != std::wstring::npos) hit = L"通义千问";
                else if (low.find(L"元宝") != std::wstring::npos) hit = L"腾讯元宝";
                if (hit) {
                    auto* ctx = reinterpret_cast<AiWindowScanCtx*>(lp);
                    if (hwnd == ctx->fg) ctx->fgAi = hit;
                    else ctx->otherAis.emplace_back(hit);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&aiWinCtx));
        if (!aiWinCtx.fgAi.empty()) appendAi(aiWinCtx.fgAi.c_str(), true);
        for (const auto& s : aiWinCtx.otherAis) appendAi(s.c_str(), false);

        if (!wechatExePath.empty()) {
            std::lock_guard<std::mutex> lk(m_hudMutex);
            m_wechatExePath = wechatExePath;
        }
        {
            std::lock_guard<std::mutex> lk(m_aiMutex);
            // 第三层兜底：若用户已在设置中启用 AI 额度管家，显示已接入监控的 AI 服务而非「待命中」
            if (detectedAi.empty() && m_configuredAiCount > 0 && !m_configuredAiNames.empty()) {
                detectedAi = m_configuredAiNames;
                allAi = m_configuredAiNames;
            }
            if (m_activeAiName != detectedAi) metricsChanged = true;
            m_activeAiName = detectedAi;
            m_allActiveAiNames = allAi;
        }
        m_hasActiveAi.store(!detectedAi.empty());

        if (metricsChanged) {
            m_metricsDirty.store(true);
            if (HWND hw = m_lyricBridge->hwnd.load(); hw && !m_lyricBridge->stop.load()) {
                PostMessageW(hw, kMsgLyricUpdated, 0, 0);
            }
        }

        if (!m_wechatAlertEnabled.load() || m_fullscreenHidden.load()) return;

        // 判断用户当前是否正在操作可见右键菜单弹窗，避免缓存的隐藏 QWindowPopupSaveBits 永久静音后续微信提醒！
        const bool userInteractingTrayMenu = IsVisiblePopupMenuActive();

        // 1. 只读直连查询 Windows Toast 数据库中刚到达的微信 / QQ / TIM / 千牛 / 钉钉 / 飞书 / Telegram / 邮件通知
        if (m_lastWeChatArrivalFt == 0) {
            FILETIME ftNow{};
            GetSystemTimeAsFileTime(&ftNow);
            m_lastWeChatArrivalFt =
                static_cast<int64_t>((static_cast<uint64_t>(ftNow.dwHighDateTime) << 32) | ftNow.dwLowDateTime);
        }
        IncomingAppToast newToast{};
        if (PollNewMessagingWpnToast(m_lastWeChatArrivalFt, newToast)) {
            const uint64_t now = GetTickCount64();
            // Item 11A 核心修复：真实 WPN Toast 正文享有更高优先级，允许直接覆写音频脉冲/占位提醒，不受 900ms 冷却吞噬！
            const bool hasRealDetail = !newToast.body.empty() || (!newToast.title.empty() && newToast.title != newToast.appName);
            if (hasRealDetail || (now - m_lastAlertTriggerMs.load() > 900)) {
                m_lastAlertTriggerMs.store(now);
                const std::wstring prefix = (newToast.appKey == L"mail") ? L"✉️ " : L"💬 ";
                std::wstring msg = prefix + newToast.appName;
                if (!newToast.title.empty() && newToast.title != newToast.appName) msg += L" · " + newToast.title;
                if (!newToast.body.empty()) msg += L": " + newToast.body;
                TriggerIncomingAppAlert(newToast.appKey, newToast.appName,
                                        (newToast.appKey == L"wechat") ? wechatExePath : L"", msg, nullptr, hasRealDetail);
                return;
            }
        }

        if (wechatPids.empty()) {
            m_lastWeChatWinUnread.clear();
            m_prevWeChatHoverSig = 0;
            m_wechatHoverBaselineReady = false;
            return;
        }

        HWND fgWnd = GetForegroundWindow();

        struct WeChatScanCtx {
            const std::unordered_set<DWORD>* pids = nullptr;
            HWND fgWnd = nullptr;
            bool hasToastWnd = false;
            HWND toastHwnd = nullptr;
            uint64_t qtHoverSig = 0;
            std::vector<std::tuple<HWND, std::wstring, int>> unreadWindows;
            std::unordered_set<uintptr_t> aliveHwnds;
        } scanCtx{&wechatPids, fgWnd, false, nullptr, 0, {}, {}};

        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                auto* sc = reinterpret_cast<WeChatScanCtx*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                wchar_t cls[96]{};
                if (!GetClassNameW(hwnd, cls, ARRAYSIZE(cls))) return TRUE;

                if (IsWindowVisible(hwnd) &&
                    (wcscmp(cls, L"ToastWnd") == 0 || wcscmp(cls, L"WeChatNotifyWndForPC") == 0)) {
                    if (sc->pids->empty() || sc->pids->count(pid) > 0) {
                        sc->hasToastWnd = true;
                        sc->toastHwnd = hwnd;
                    }
                    return TRUE;
                }
                if (sc->pids->count(pid) == 0) return TRUE;

                wchar_t ttl[256]{};
                InternalGetWindowText(hwnd, ttl, ARRAYSIZE(ttl));
                // 严格遵循微信自身提醒策略：不再采集隐藏的 mmui::UnreadMessageHoverWindow 尺寸指纹（消息免打扰会话同样会修改该隐藏窗），
                // 仅通过微信真实提醒信号（可见 ToastWnd/WeChatNotifyWndForPC、提示音脉冲、窗口标题 (N) 未读增长及主进程托盘真闪烁 IPC）触发！
                if (!IsWindowVisible(hwnd)) return TRUE;
                if (IsWeChatAuxiliaryWindow(cls, ttl, true)) return TRUE;

                RECT rc{};
                if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 180 || (rc.bottom - rc.top) < 120) {
                    return TRUE;
                }
                const uintptr_t key = reinterpret_cast<uintptr_t>(hwnd);
                sc->aliveHwnds.insert(key);
                const int unread = ParseWeChatWindowUnreadCount(ttl);
                sc->unreadWindows.emplace_back(hwnd, CleanWeChatTitleLabel(ttl), unread);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&scanCtx));

        for (auto it = m_lastWeChatWinUnread.begin(); it != m_lastWeChatWinUnread.end();) {
            if (scanCtx.aliveHwnds.count(it->first) == 0) it = m_lastWeChatWinUnread.erase(it);
            else ++it;
        }

        const uint64_t nowMs = GetTickCount64();
        m_wechatHoverBaselineReady = true;
        m_prevWeChatHoverSig = 0;

        if (scanCtx.hasToastWnd && !userInteractingTrayMenu &&
            (nowMs - m_lastAlertTriggerMs.load() > 2200)) {
            m_lastAlertTriggerMs.store(nowMs);
            std::wstring toastMsg = L"💬 微信收到新消息 · 点击立即进入";
            std::wstring uTitle, uBody;
            if (scanCtx.toastHwnd && message_preview::ReadVisibleCard(scanCtx.toastHwnd, uTitle, uBody) && !uBody.empty()) {
                toastMsg = L"💬 微信";
                if (!uTitle.empty()) toastMsg += L" · " + uTitle;
                toastMsg += L": " + uBody;
            }
            TriggerIncomingAppAlert(L"wechat", L"微信", wechatExePath, toastMsg, nullptr, !uBody.empty());
            return;
        }

        int maxUnreadNow = 0;
        bool sawUnreadDropToZero = false;
        for (const auto& [hw, cleanName, unread] : scanCtx.unreadWindows) {
            maxUnreadNow = std::max(maxUnreadNow, unread);
            const uintptr_t key = reinterpret_cast<uintptr_t>(hw);
            auto itPrev = m_lastWeChatWinUnread.find(key);
            if (itPrev == m_lastWeChatWinUnread.end()) {
                m_lastWeChatWinUnread[key] = unread;
                continue;
            }
            const int prevUnread = itPrev->second;
            itPrev->second = unread;
            if (prevUnread > 0 && unread == 0) {
                sawUnreadDropToZero = true;
            }
            if (unread > prevUnread && hw != fgWnd && !userInteractingTrayMenu &&
                (nowMs - m_lastAlertTriggerMs.load() > 1500)) {
                m_lastAlertTriggerMs.store(nowMs);
                const std::wstring sessionLbl = cleanName.empty() ? L"微信主窗口" : cleanName;
                const std::wstring msg =
                    L"💬 微信 · " + sessionLbl + L" (" + std::to_wstring(unread) + L"条未读)";
                TriggerIncomingAppAlert(L"wechat", L"微信", wechatExePath, msg, hw);
                return;
            }
        }
        // 若此前确实存在未读并观测到全部窗口标题未读归零（如手机端已读），同步自动收起常驻微信水滴！
        if (sawUnreadDropToZero && maxUnreadNow == 0 && !scanCtx.hasToastWnd) {
            ClearDropletForApp(L"wechat");
        }
    }

    bool IsMsgDropletAlertActive(uint64_t nowMs) const {
        return m_msgDropletPending.load() || (nowMs < m_msgDropletExpireMs.load());
    }

    bool ShouldShowSplitDroplet(uint64_t nowMs) const {
        if (IsMsgDropletAlertActive(nowMs)) return true;
        // 移除常驻右侧 AI 机器人圆形小图标，保持主灵动岛简洁且始终严格居中
        return m_focus.running || !m_shelvedFiles.empty();
    }

    float QueryFinderBarHeightDip() const {
        HWND hFinder = HostWindow(L"MacDockMenuBar");
        RECT rc{};
        if (hFinder && IsWindowVisible(hFinder) && GetWindowRect(hFinder, &rc) &&
            rc.bottom > rc.top && rc.top <= m_monTop + 8 &&
            (rc.right - rc.left) > (rc.bottom - rc.top) * 2) {
            const float hDip = static_cast<float>(rc.bottom - rc.top) / std::max(1.0f, m_dpiScale);
            return std::clamp(hDip, 22.0f, 42.0f);
        }
        return 28.0f;
    }

    static constexpr float kPanelWidthDip = 428.0f;
    static constexpr float kPanelHeightDip = 176.0f;

    void UpdateTargetDimensions() {
        const uint64_t now = GetTickCount64();
        const bool hudActive = (now < m_hudExpireMs.load());
        const HudKind hkAtomic = static_cast<HudKind>(m_hudKindAtomic.load());
        const bool msgHudActive =
            hudActive && (hkAtomic == HudKind::WeChat || hkAtomic == HudKind::NewEmail);
        const bool msgDropletActive = IsMsgDropletAlertActive(now);
        // BUG-P2-28: 直接读原子 m_mediaPlaying，严禁每帧锁互斥量并深拷贝 36KB MediaSnapshot
        const bool musicActive = m_mediaPlaying.load();
        const bool canShrinkInGame =
            m_autoLineMode && m_inGameOrFullscreen &&
            !msgHudActive && !hudActive &&
            !m_expanded && !m_hoverConfirmed && !m_pointerInside && !m_inContextMenu && !m_dragging;

        if (canShrinkInGame) {
            m_lineSpr.target = 1.0f;
            m_widthSpr.target = 86.0f;
            m_heightSpr.target = 4.5f;
            m_expandSpr.target = 0.0f;
            m_dropletSpr.target = 0.0f;
            return;
        }
        m_idleSinceMs = 0;
        m_lineSpr.target = 0.0f;

        if (msgHudActive && !m_expanded) {
            // 需求 9：贴顶刘海态收紧消息 HUD 宽度至 304 DIP（为刘海圆耳与右侧常驻圆形水滴预留充裕屏幕内空间，绝不溢出画布！）
            const bool isTopNotch = (m_notchStyle && !m_anchorDockTop);
            m_widthSpr.target = m_pointerInside ? 366.0f : (isTopNotch ? 304.0f : 326.0f);
            m_heightSpr.target = m_pointerInside ? 64.0f :
                (isTopNotch ? std::max(30.0f, QueryFinderBarHeightDip() + 4.0f) : 36.0f);
            m_expandSpr.target = 0.0f;
            m_dropletSpr.target = msgDropletActive ? 1.0f : 0.0f;
        } else if (m_expanded || m_hoverConfirmed) {
            m_widthSpr.target = kPanelWidthDip;
            m_heightSpr.target = kPanelHeightDip;
            m_expandSpr.target = 1.0f;
            m_dropletSpr.target = 0.0f;
        } else if (hudActive) {
            m_widthSpr.target = 288.0f;
            m_heightSpr.target = 36.0f;
            m_expandSpr.target = 0.0f;
            m_dropletSpr.target = msgDropletActive ? 1.0f : 0.0f;
        } else {
            const CompactMode cm = GetCompactMode();
            const float notchH = (m_notchStyle && !m_anchorDockTop) ? QueryFinderBarHeightDip() : 34.0f;
            float targetW = (musicActive || m_focus.running || !m_autoCollapse) ? 238.0f : 184.0f;
            if (cm == CompactMode::AiStatus && !musicActive && !m_focus.running) {
                targetW = 212.0f;
            } else if (cm == CompactMode::SysMetrics && !musicActive && !m_focus.running) {
                targetW = 236.0f;
            }
            m_widthSpr.target = targetW;
            m_heightSpr.target = notchH;
            m_expandSpr.target = 0.0f;
            m_dropletSpr.target = ShouldShowSplitDroplet(now) ? 1.0f : 0.0f;
        }
    }

    ID2D1Bitmap* GetOrLoadDropletAppIcon(ID2D1RenderTarget* rt, const std::wstring& appKey,
                                         const std::wstring& exeHint) {
        if (!rt || !m_wic || appKey.empty() || appKey == L"mail") return nullptr;
        auto it = m_dropletIconCache.find(appKey);
        if (it != m_dropletIconCache.end() && it->second) {
            return it->second.get();
        }

        std::wstring resolvedExe = notification_activation::IsExecutable(exeHint) ? exeHint : L"";
        if (resolvedExe.empty() && !notification_activation::IsMessenger(appKey)) return nullptr;
        if (resolvedExe.empty() || GetFileAttributesW(resolvedExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe{sizeof(pe)};
                if (Process32FirstW(snap, &pe)) {
                    do {
                        const wchar_t* fn = pe.szExeFile;
                        const bool match =
                            (appKey == L"wechat" && (_wcsicmp(fn, L"Weixin.exe") == 0 || _wcsicmp(fn, L"WeChat.exe") == 0)) ||
                            (appKey == L"qq" && _wcsicmp(fn, L"QQ.exe") == 0) ||
                            (appKey == L"tim" && _wcsicmp(fn, L"TIM.exe") == 0) ||
                            (appKey == L"aliworkbench" && (_wcsicmp(fn, L"AliWorkbench.exe") == 0 || _wcsicmp(fn, L"Qianniu.exe") == 0)) ||
                            (appKey == L"dingtalk" && _wcsicmp(fn, L"DingTalk.exe") == 0) ||
                            (appKey == L"feishu" && (_wcsicmp(fn, L"Feishu.exe") == 0 || _wcsicmp(fn, L"Lark.exe") == 0)) ||
                            (appKey == L"telegram" && _wcsicmp(fn, L"Telegram.exe") == 0);
                        if (match) {
                            if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                                wchar_t pbuf[MAX_PATH * 2]{};
                                DWORD plen = ARRAYSIZE(pbuf);
                                if (QueryFullProcessImageNameW(hp, 0, pbuf, &plen) && plen > 0) {
                                    resolvedExe.assign(pbuf, plen);
                                }
                                CloseHandle(hp);
                            }
                            if (!resolvedExe.empty()) break;
                        }
                    } while (Process32NextW(snap, &pe));
                }
                CloseHandle(snap);
            }
        }
        if (resolvedExe.empty()) return nullptr;

        SHFILEINFOW sfi{};
        if (!SHGetFileInfoW(resolvedExe.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) || !sfi.hIcon) {
            return nullptr;
        }
        winrt::com_ptr<IWICBitmap> wicBmp;
        const HRESULT hrBmp = m_wic->CreateBitmapFromHICON(sfi.hIcon, wicBmp.put());
        DestroyIcon(sfi.hIcon);
        if (FAILED(hrBmp) || !wicBmp) return nullptr;

        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(m_wic->CreateBitmapScaler(scaler.put())) || !scaler) return nullptr;
        if (FAILED(scaler->Initialize(wicBmp.get(), 64, 64, WICBitmapInterpolationModeHighQualityCubic))) return nullptr;

        winrt::com_ptr<IWICFormatConverter> conv;
        if (FAILED(m_wic->CreateFormatConverter(conv.put())) || !conv) return nullptr;
        if (FAILED(conv->Initialize(scaler.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return nullptr;
        }

        std::vector<uint8_t> bgra(64 * 64 * 4);
        if (FAILED(conv->CopyPixels(nullptr, 64 * 4, static_cast<UINT>(bgra.size()), bgra.data()))) {
            return nullptr;
        }

        D2D1_BITMAP_PROPERTIES bp =
            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::com_ptr<ID2D1Bitmap> gpuBmp;
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(64, 64), bgra.data(), 64 * 4, &bp, gpuBmp.put())) || !gpuBmp) {
            return nullptr;
        }
        m_dropletIconCache[appKey] = gpuBmp;
        return gpuBmp.get();
    }

    void EnsureFixedCanvasDib() {
        const int targetW = static_cast<int>(std::ceil(kCanvasWidthDip * m_dpiScale));
        const int targetH = static_cast<int>(std::ceil(kCanvasHeightDip * m_dpiScale));
        if (targetW == m_dibW && targetH == m_dibH && m_memDc && m_dib && m_dcTarget) return;
        ReleaseDib();

        m_dibW = std::max(64, targetW);
        m_dibH = std::max(64, targetH);

        HDC screenDc = nullptr;
#ifdef MACDOCK_INTERNAL_VERIFY
        if (!m_probe)
#endif
            screenDc = GetDC(nullptr);
        m_memDc = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = m_dibW;
        bmi.bmiHeader.biHeight = -m_dibH;  // Top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        m_dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_dibPixels), nullptr, 0);
        if (screenDc) ReleaseDC(nullptr, screenDc);

        // A half-bound target is not a canvas. On any failure return to the
        // empty state; a subsequent frame at the same DPI must retry.
        if (!m_memDc || !m_dib || !m_dibPixels || !m_d2dFactory) {
            ReleaseDib();
            return;
        }
        m_oldBmp = SelectObject(m_memDc, m_dib);
        if (!m_oldBmp || m_oldBmp == HGDI_ERROR) {
            m_oldBmp = nullptr;
            ReleaseDib();
            return;
        }
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f * m_dpiScale, 96.0f * m_dpiScale);
        if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, m_dcTarget.put())) || !m_dcTarget) {
            ReleaseDib();
            return;
        }
        m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const RECT bindRc{0, 0, m_dibW, m_dibH};
        HRESULT bound = m_dcTarget->BindDC(m_memDc, &bindRc);
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe && m_probe->failCanvasBind) bound = E_FAIL;
#endif
        if (FAILED(bound)) {
            ReleaseDib();
            return;
        }
        std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
        m_lyricBridge->coverBitmapDirty = true;
    }

    void ReleaseDib() {
        m_coverGpuBmp = nullptr;
        m_dropletIconCache.clear();
        LiquidGlass::lens::Clear();
        m_dcTarget = nullptr;
        if (m_memDc && m_oldBmp) {
            SelectObject(m_memDc, m_oldBmp);
            m_oldBmp = nullptr;
        }
        if (m_dib) {
            DeleteObject(m_dib);
            m_dib = nullptr;
        }
        if (m_memDc) {
            DeleteDC(m_memDc);
            m_memDc = nullptr;
        }
        m_dibPixels = nullptr;
        m_dibW = 0;
        m_dibH = 0;
    }

    D2D1_RECT_F ComputeMainPillRectDip() const {
        const float lineT = std::clamp(m_lineSpr.value, 0.0f, 1.0f);
        const float curWDip = std::clamp(m_widthSpr.value, 48.0f, kCanvasWidthDip - 20.0f);
        const float curHDip = std::clamp(m_heightSpr.value, 4.0f, kCanvasHeightDip - 16.0f);
        // 主岛体始终严格居中（不再因右侧临时水滴把主灵动岛往左挤偏）
        const float cxDip = kCanvasWidthDip * 0.5f;
        const float left = cxDip - curWDip * 0.5f;
        const float right = cxDip + curWDip * 0.5f;

        if (m_anchorDockTop) {
            const float bottom = kCanvasHeightDip - 8.0f;
            return D2D1::RectF(left, bottom - curHDip, right, bottom);
        }
        const float baseTop = m_notchStyle ? 0.0f : 6.0f;
        const float lineTop = m_notchStyle ? 1.5f : 3.0f;
        const float top = baseTop + (lineTop - baseTop) * lineT;
        return D2D1::RectF(left, top, right, top + curHDip);
    }

    void RenderAndPresent() {
        if (!m_hwnd || m_fullscreenHidden.load()) return;
        EnsureFixedCanvasDib();
        if (!m_dcTarget || !m_memDc) {
            m_alertPress.Present(m_alertPress.BeginFrame(), false);
            return;
        }

        const auto alertFrame = m_alertPress.BeginFrame();
        m_dcTarget->BeginDraw();
        m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        m_pillRcDip = ComputeMainPillRectDip();
        const float curH = m_pillRcDip.bottom - m_pillRcDip.top;
        const float expT = std::clamp(m_expandSpr.value, 0.0f, 1.0f);
        // iPhone iOS 26.7 灵动岛：胶囊态全圆角 (h/2)，展开态顺滑变形至 34 DIP 苹果大圆角超椭圆观感
        const float radius = std::min(curH * 0.5f, 17.5f + 16.5f * expT);

        DrawIslandSurface(m_dcTarget.get(), m_pillRcDip, radius);

        const auto drawResult = m_dcTarget->EndDraw();
        if (FAILED(drawResult)) {
            m_alertPress.Present(alertFrame, false);
            if (drawResult == D2DERR_RECREATE_TARGET) ReleaseDib();
            return;
        }

        const int winX = static_cast<int>(std::lround(m_winXSpr.value));
        const int winY = static_cast<int>(std::lround(m_winYSpr.value));

        POINT ptDst{winX, winY};
        SIZE szWin{m_dibW, m_dibH};
        POINT ptSrc{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        const bool shown = UpdateLayeredWindow(m_hwnd, nullptr, &ptDst, &szWin, m_memDc, &ptSrc, 0, &bf, ULW_ALPHA) != FALSE;
        m_alertPress.Present(alertFrame, shown);
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe) {
            if (shown) ++m_probe->presented;
            else m_probe->unexpected = true;
            return;
        }
#endif
        EnsureTopmostAboveFinder();
    }

    winrt::com_ptr<ID2D1PathGeometry> BuildMacNotchGeometry(const D2D1_RECT_F& rc, float bottomR, float earR) const {
        winrt::com_ptr<ID2D1PathGeometry> geo;
        if (!m_d2dFactory || FAILED(m_d2dFactory->CreatePathGeometry(geo.put()))) return nullptr;
        winrt::com_ptr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(sink.put()))) return nullptr;

        const float bR = std::min(bottomR, std::min((rc.right - rc.left) * 0.45f, (rc.bottom - rc.top) * 0.85f));
        const float eR = std::min(earR, (rc.bottom - rc.top) * 0.40f);

        // 原生 MacBook Pro 刘海轮廓：顶边平齐贴顶 + 左右反圆角「耳朵」外扩 + 底部顺滑大圆角
        sink->BeginFigure(D2D1::Point2F(rc.left - eR, rc.top), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(rc.right + eR, rc.top));
        sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
            D2D1::Point2F(rc.right, rc.top), D2D1::Point2F(rc.right, rc.top + eR)));
        sink->AddLine(D2D1::Point2F(rc.right, rc.bottom - bR));
        sink->AddArc(D2D1::ArcSegment(
            D2D1::Point2F(rc.right - bR, rc.bottom), D2D1::SizeF(bR, bR), 0.0f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(D2D1::Point2F(rc.left + bR, rc.bottom));
        sink->AddArc(D2D1::ArcSegment(
            D2D1::Point2F(rc.left, rc.bottom - bR), D2D1::SizeF(bR, bR), 0.0f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(D2D1::Point2F(rc.left, rc.top + eR));
        sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
            D2D1::Point2F(rc.left, rc.top), D2D1::Point2F(rc.left - eR, rc.top)));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        return geo;
    }

    // 辅助：在圆角几何蒙版内绘制高清专辑封面，贴合 iPhone iOS 26.7 灵动岛的圆润封面观感
    void DrawRoundedBitmap(ID2D1RenderTarget* rt, ID2D1Bitmap* bmp, const D2D1_RECT_F& rc, float radius) const {
        if (!rt || !bmp) return;
        winrt::com_ptr<ID2D1RoundedRectangleGeometry> clipGeo;
        if (m_d2dFactory &&
            SUCCEEDED(m_d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rc, radius, radius),
                                                                   clipGeo.put())) &&
            clipGeo) {
            D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(rc, clipGeo.get());
            rt->PushLayer(lp, nullptr);
            rt->DrawBitmap(bmp, rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            rt->PopLayer();
        } else {
            rt->DrawBitmap(bmp, rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    }

    static std::wstring FormatMediaTime(double sec, bool negativePrefix = false) {
        const int total = std::max(0, static_cast<int>(std::floor(sec + 0.5)));
        const int m = total / 60;
        const int s = total % 60;
        wchar_t buf[24]{};
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, negativePrefix ? L"-%d:%02d" : L"%d:%02d", m, s);
        return buf;
    }

    // 绘制 iOS 26.7 矢量媒体控制图标（上一首 / 播放 / 暂停 / 下一首），支持实时悬停玻璃高光
    // Keep the button, its hover state and its hit rectangle in the same
    // coordinate space. The only panel transform is a positive uniform scale.
    static D2D1_RECT_F PanelHitRect(ID2D1RenderTarget* rt, const D2D1_RECT_F& bounds) {
        D2D1::Matrix3x2F transform;
        rt->GetTransform(&transform);
        const auto a = transform.TransformPoint(D2D1::Point2F(bounds.left, bounds.top));
        const auto b = transform.TransformPoint(D2D1::Point2F(bounds.right, bounds.bottom));
        return D2D1::RectF(a.x, a.y, b.x, b.y);
    }

    void DrawVectorMediaBtn(ID2D1RenderTarget* rt, int id, const D2D1_RECT_F& rc, int kind, bool primaryOrb,
                            D2D1_COLOR_F accentCol) {
        const auto hit = PanelHitRect(rt, rc);
        const bool hovered = m_pointerInside && ContainsPoint(hit, m_cursorDipX, m_cursorDipY);
        const float cx = (rc.left + rc.right) * 0.5f;
        const float cy = (rc.top + rc.bottom) * 0.5f;
        const float r = std::min(rc.right - rc.left, rc.bottom - rc.top) * 0.5f;

        if (primaryOrb) {
            winrt::com_ptr<ID2D1SolidColorBrush> orbBg, orbRim;
            rt->CreateSolidColorBrush(
                hovered ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f),
                orbBg.put());
            rt->CreateSolidColorBrush(
                D2D1::ColorF(0.65f + accentCol.r * 0.35f, 0.65f + accentCol.g * 0.35f, 0.65f + accentCol.b * 0.35f,
                             hovered ? 0.55f : 0.30f),
                orbRim.put());
            const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r);
            if (orbBg) rt->FillEllipse(el, orbBg.get());
            if (orbRim) rt->DrawEllipse(el, orbRim.get(), 0.9f);
        } else if (hovered) {
            winrt::com_ptr<ID2D1SolidColorBrush> hovBg;
            rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f), hovBg.put());
            if (hovBg) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), hovBg.get());
        }

        winrt::com_ptr<ID2D1SolidColorBrush> iconB;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.0f, hovered ? 1.0f : 0.92f), iconB.put());
        if (!iconB) {
            m_hitBtns.push_back({id, hit});
            return;
        }

        auto drawTriangle = [&](D2D1_POINT_2F p0, D2D1_POINT_2F p1, D2D1_POINT_2F p2) {
            winrt::com_ptr<ID2D1PathGeometry> tri;
            winrt::com_ptr<ID2D1GeometrySink> sink;
            if (m_d2dFactory && SUCCEEDED(m_d2dFactory->CreatePathGeometry(tri.put())) &&
                SUCCEEDED(tri->Open(sink.put()))) {
                sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(p1);
                sink->AddLine(p2);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(tri.get(), iconB.get());
            }
        };

        if (kind == 0) {
            // 上一首：双左三角（iPhone SF Symbol backward.fill）
            drawTriangle(D2D1::Point2F(cx - 7.5f, cy), D2D1::Point2F(cx - 0.5f, cy - 5.2f),
                         D2D1::Point2F(cx - 0.5f, cy + 5.2f));
            drawTriangle(D2D1::Point2F(cx - 0.5f, cy), D2D1::Point2F(cx + 6.5f, cy - 5.2f),
                         D2D1::Point2F(cx + 6.5f, cy + 5.2f));
        } else if (kind == 1) {
            // 暂停：双圆角竖柱（iPhone SF Symbol pause.fill）
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx - 5.2f, cy - 6.2f, cx - 1.6f, cy + 6.2f), 1.5f, 1.5f), iconB.get());
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx + 1.6f, cy - 6.2f, cx + 5.2f, cy + 6.2f), 1.5f, 1.5f), iconB.get());
        } else if (kind == 2) {
            // 播放：饱满右三角（iPhone SF Symbol play.fill）
            drawTriangle(D2D1::Point2F(cx - 4.2f, cy - 6.5f), D2D1::Point2F(cx + 6.8f, cy),
                         D2D1::Point2F(cx - 4.2f, cy + 6.5f));
        } else if (kind == 4 || kind == 5) {
            // 需求 18：红心收藏按钮（kind==5 为已收藏实心 Apple Music 宝石红 #FF2D55 + 微光脉冲，kind==4 为未收藏流光描边心形）
            const bool liked = (kind == 5);
            const float pulse = std::max(0.85f, m_heartPulseSpr.value);
            const float s = 6.4f * pulse;
            const float hy = cy + 0.6f * pulse;
            winrt::com_ptr<ID2D1PathGeometry> heartGeo;
            winrt::com_ptr<ID2D1GeometrySink> sink;
            if (m_d2dFactory && SUCCEEDED(m_d2dFactory->CreatePathGeometry(heartGeo.put())) &&
                SUCCEEDED(heartGeo->Open(sink.put()))) {
                sink->BeginFigure(D2D1::Point2F(cx, hy + s * 0.92f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx - s * 0.18f, hy + s * 0.76f),
                    D2D1::Point2F(cx - s * 1.15f, hy + s * 0.22f),
                    D2D1::Point2F(cx - s * 1.05f, hy - s * 0.36f)));
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx - s * 0.96f, hy - s * 0.92f),
                    D2D1::Point2F(cx - s * 0.22f, hy - s * 0.96f),
                    D2D1::Point2F(cx, hy - s * 0.42f)));
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx + s * 0.22f, hy - s * 0.96f),
                    D2D1::Point2F(cx + s * 0.96f, hy - s * 0.92f),
                    D2D1::Point2F(cx + s * 1.05f, hy - s * 0.36f)));
                sink->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx + s * 1.15f, hy + s * 0.22f),
                    D2D1::Point2F(cx + s * 0.18f, hy + s * 0.76f),
                    D2D1::Point2F(cx, hy + s * 0.92f)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                if (liked) {
                    winrt::com_ptr<ID2D1SolidColorBrush> heartGlowB, heartFillB;
                    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.176f, 0.333f, 0.24f), heartGlowB.put());
                    rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.176f, 0.333f, 0.98f), heartFillB.put());
                    if (heartGlowB) {
                        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.92f, r * 0.92f), heartGlowB.get());
                    }
                    if (heartFillB) rt->FillGeometry(heartGeo.get(), heartFillB.get());
                } else {
                    rt->DrawGeometry(heartGeo.get(), iconB.get(), hovered ? 1.75f : 1.55f);
                }
            }
        } else {
            // 下一首：双右三角（iPhone SF Symbol forward.fill）
            drawTriangle(D2D1::Point2F(cx - 6.5f, cy - 5.2f), D2D1::Point2F(cx + 0.5f, cy),
                         D2D1::Point2F(cx - 6.5f, cy + 5.2f));
            drawTriangle(D2D1::Point2F(cx + 0.5f, cy - 5.2f), D2D1::Point2F(cx + 7.5f, cy),
                         D2D1::Point2F(cx + 0.5f, cy + 5.2f));
        }
        m_hitBtns.push_back({id, hit});
    }

    void DrawIslandSurface(ID2D1RenderTarget* rt, D2D1_RECT_F rc, float radius) {
        const uint64_t nowMs = GetTickCount64();
        const float tSec = static_cast<float>(nowMs % 1000000ULL) * 0.001f;
        const bool hudActive = (nowMs < m_hudExpireMs.load());
        const float expRaw = std::clamp(m_expandSpr.value, 0.0f, 1.0f);
        const float expAlpha = std::clamp((expRaw - 0.28f) / 0.72f, 0.0f, 1.0f);

        MediaSnapshot snap;
        {
            std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
            const auto& src = m_lyricBridge->media;
            snap.hasSession = src.hasSession;
            snap.playing = src.playing;
            snap.title = src.title;
            snap.artist = src.artist;
            snap.sourceApp = src.sourceApp;
            snap.inlineLyric = src.inlineLyric;
            snap.nextLyric = src.nextLyric;
            snap.positionSec = src.positionSec;
            snap.durationSec = (src.durationSec > 1.0) ? src.durationSec : m_lyricBridge->fallbackLyricsDurationSec;
            snap.dominantR = src.dominantR;
            snap.dominantG = src.dominantG;
            snap.dominantB = src.dominantB;

            if (snap.hasSession) {
                snap.positionSec = m_lyricBridge->islandTimeline.InterpolateNow(
                    snap.playing, snap.durationSec, std::chrono::steady_clock::now());
            }
            if (!m_lyricBridge->hostLyricsVisible && !m_lyricBridge->lyricLines.empty()) {
                universal_lyrics::PickSyncedLyricAt(m_lyricBridge->lyricLines, snap.positionSec + 0.09,
                                                    snap.inlineLyric, snap.nextLyric);
            }
            // BUG-P2-28: 切歌到无封面曲目时立即清空旧封面，避免残留上一首歌的专辑图
            if (m_lyricBridge->coverBitmapDirty) {
                m_coverGpuBmp = nullptr;
                if (!src.coverBgra.empty() && src.coverW > 0 && src.coverH > 0) {
                    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    rt->CreateBitmap(D2D1::SizeU(src.coverW, src.coverH), src.coverBgra.data(), src.coverW * 4, &bp,
                                     m_coverGpuBmp.put());
                }
                m_lyricBridge->coverBitmapDirty = false;
            } else if (!m_coverGpuBmp && !src.coverBgra.empty() && src.coverW > 0 && src.coverH > 0) {
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                rt->CreateBitmap(D2D1::SizeU(src.coverW, src.coverH), src.coverBgra.data(), src.coverW * 4, &bp,
                                 m_coverGpuBmp.put());
            }
        }

        // 将专辑主色适度提亮，用于 iOS 26.7 波形渐层与液态镜面光边
        const float domR = std::clamp(snap.dominantR * 1.12f + 0.08f, 0.22f, 1.0f);
        const float domG = std::clamp(snap.dominantG * 1.12f + 0.08f, 0.22f, 1.0f);
        const float domB = std::clamp(snap.dominantB * 1.12f + 0.08f, 0.26f, 1.0f);
        const D2D1_COLOR_F accentCol = D2D1::ColorF(domR, domG, domB, 0.98f);

        winrt::com_ptr<ID2D1SolidColorBrush> shadowOuterB, shadowInnerB, bodyB, rimB, textB, subB, accentB, greenB,
            orangeB, purpleB, glassBtnB, specTextB;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, (expAlpha > 0.1f) ? 0.18f : 0.10f),
                                  shadowOuterB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, (expAlpha > 0.1f) ? 0.34f : 0.20f),
                                  shadowInnerB.put());
        // iPhone iOS 26.7 深邃黑曜石 OLED 质感核心 (#030407)
        rt->CreateSolidColorBrush(D2D1::ColorF(0.012f, 0.015f, 0.025f, 0.975f), bodyB.put());
        rt->CreateSolidColorBrush(accentCol, accentB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(0.19f, 0.82f, 0.35f, 0.96f), greenB.put());  // Apple System Green
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.62f, 0.04f, 0.96f), orangeB.put());  // Apple System Orange
        rt->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.35f, 0.95f, 0.96f), purpleB.put()); // Apple System Purple
        rt->CreateSolidColorBrush(
            hudActive ? D2D1::ColorF(0.19f, 0.82f, 0.35f, 0.52f)
                      : (snap.playing ? D2D1::ColorF(domR, domG, domB, 0.36f)
                                      : D2D1::ColorF(1.0f, 1.0f, 1.0f, (expAlpha > 0.1f) ? 0.18f : 0.14f)),
            rimB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.985f, 1.0f, 0.97f), textB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(0.72f, 0.75f, 0.81f, 0.88f), subB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.095f), glassBtnB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(0.78f, 0.82f, 0.88f, 0.56f), specTextB.put());

        // 0. 绘制 iOS 26.7 液态黑曜石岛体外壳（双层柔影 + 曲面深度渐层 + 专辑氛围光 + 对角线镜面高光环）
        const float lineT = std::clamp(m_lineSpr.value, 0.0f, 1.0f);
        const bool useNotchGeo = (!m_anchorDockTop && m_notchStyle && lineT < 0.35f);
        if (useNotchGeo) {
            const float curH = std::max(20.0f, rc.bottom - rc.top);
            const float compactR = std::min(10.0f, curH * 0.42f);
            const float bottomR = compactR + (24.0f - compactR) * expAlpha;
            const float compactEar = std::min(5.0f, curH * 0.22f);
            const float earR = compactEar + (10.0f - compactEar) * expAlpha;
            if (expAlpha > 0.08f) {
                const D2D1_RECT_F shRc{rc.left - 2.0f, rc.top, rc.right + 2.0f, rc.bottom + 4.0f * expAlpha};
                if (auto shGeo = BuildMacNotchGeometry(shRc, bottomR + 2.0f, earR)) {
                    rt->FillGeometry(shGeo.get(), shadowInnerB.get());
                }
            }
            if (auto notchGeo = BuildMacNotchGeometry(rc, bottomR, earR)) {
                rt->FillGeometry(notchGeo.get(), bodyB.get());
                rt->DrawGeometry(notchGeo.get(), rimB.get(), 0.95f);
            }
        } else {
            // 双层悬浮软阴影（近距贴合影 + 远距弥散影；细线态下克制阴影防止脏边）
            if (lineT < 0.75f) {
                const D2D1_ROUNDED_RECT outerSh = D2D1::RoundedRect(
                    D2D1::RectF(rc.left - 3.0f, rc.top + 1.5f, rc.right + 3.0f, rc.bottom + 5.5f + 2.5f * expAlpha),
                    radius + 3.0f, radius + 3.0f);
                const D2D1_ROUNDED_RECT innerSh = D2D1::RoundedRect(
                    D2D1::RectF(rc.left - 1.0f, rc.top + 1.0f, rc.right + 1.0f, rc.bottom + 2.5f + 1.5f * expAlpha),
                    radius + 1.0f, radius + 1.0f);
                rt->FillRoundedRectangle(outerSh, shadowOuterB.get());
                rt->FillRoundedRectangle(innerSh, shadowInnerB.get());
            }

            const D2D1_ROUNDED_RECT mainRR = D2D1::RoundedRect(rc, radius, radius);
            const float bodyAlphaScale = 1.0f - lineT * (m_inGameOrFullscreen ? 0.42f : 0.22f);
            // 垂直 OLED 黑曜石微曲面光泽底色
            winrt::com_ptr<ID2D1GradientStopCollection> bodyStops;
            winrt::com_ptr<ID2D1LinearGradientBrush> bodyGrad;
            const D2D1_GRADIENT_STOP bStops[3] = {
                {0.0f, D2D1::ColorF(0.055f, 0.062f, 0.085f, 0.98f * bodyAlphaScale)},
                {0.22f, D2D1::ColorF(0.016f, 0.019f, 0.030f, 0.98f * bodyAlphaScale)},
                {1.0f, D2D1::ColorF(0.008f, 0.010f, 0.016f, 0.99f * bodyAlphaScale)},
            };
            if (SUCCEEDED(rt->CreateGradientStopCollection(bStops, 3, bodyStops.put())) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                        D2D1::Point2F(rc.left, rc.bottom)),
                    bodyStops.get(), bodyGrad.put()))) {
                rt->FillRoundedRectangle(mainRR, bodyGrad.get());
            } else {
                rt->FillRoundedRectangle(mainRR, bodyB.get());
            }

            // 细线静默/游戏态：叠加一层柔和液态微光条，兼顾浅色与深色壁纸/游戏画面的优雅可见性
            if (lineT > 0.18f) {
                const float sheenAlpha = (m_inGameOrFullscreen ? 0.30f : 0.48f) * lineT;
                const D2D1_GRADIENT_STOP lineGlowStops[3] = {
                    {0.0f, D2D1::ColorF(0.92f, 0.96f, 1.0f, sheenAlpha * 0.28f)},
                    {0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, sheenAlpha)},
                    {1.0f, D2D1::ColorF(0.92f, 0.96f, 1.0f, sheenAlpha * 0.28f)},
                };
                winrt::com_ptr<ID2D1GradientStopCollection> lgCol;
                winrt::com_ptr<ID2D1LinearGradientBrush> lgBr;
                if (SUCCEEDED(rt->CreateGradientStopCollection(lineGlowStops, 3, lgCol.put())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                            D2D1::Point2F(rc.right, rc.top)),
                        lgCol.get(), lgBr.put()))) {
                    rt->FillRoundedRectangle(mainRR, lgBr.get());
                }
            }

            // 播放音乐时，在岛体左侧封面后方叠加一抹柔和的 iOS 26.7 专辑色微辉光（极克制、不刺眼）
            if (snap.playing && expAlpha > 0.15f && m_activeTab == IslandTab::Media) {
                winrt::com_ptr<ID2D1RoundedRectangleGeometry> pillGeo;
                if (m_d2dFactory && SUCCEEDED(m_d2dFactory->CreateRoundedRectangleGeometry(mainRR, pillGeo.put()))) {
                    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(rc, pillGeo.get());
                    rt->PushLayer(lp, nullptr);
                    const D2D1_GRADIENT_STOP glowStops[2] = {
                        {0.0f, D2D1::ColorF(domR, domG, domB, 0.20f * expAlpha)},
                        {1.0f, D2D1::ColorF(domR, domG, domB, 0.0f)},
                    };
                    winrt::com_ptr<ID2D1GradientStopCollection> gCol;
                    winrt::com_ptr<ID2D1RadialGradientBrush> gBr;
                    if (SUCCEEDED(rt->CreateGradientStopCollection(glowStops, 2, gCol.put())) &&
                        SUCCEEDED(rt->CreateRadialGradientBrush(
                            D2D1::RadialGradientBrushProperties(D2D1::Point2F(rc.left + 58.0f, rc.top + 48.0f),
                                                                D2D1::Point2F(0.0f, 0.0f), 115.0f, 88.0f),
                            gCol.get(), gBr.put()))) {
                        rt->FillRoundedRectangle(mainRR, gBr.get());
                    }
                    rt->PopLayer();
                }
            }

            // 顶部液态玻璃弧面弯月高光（Liquid Glass Specular Arc）
            {
                const D2D1_GRADIENT_STOP sheenStops[3] = {
                    {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f)},
                    {0.28f, D2D1::ColorF(0.92f, 0.96f, 1.0f, 0.03f)},
                    {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)},
                };
                winrt::com_ptr<ID2D1GradientStopCollection> sCol;
                winrt::com_ptr<ID2D1LinearGradientBrush> sBr;
                if (SUCCEEDED(rt->CreateGradientStopCollection(sheenStops, 3, sCol.put())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                            D2D1::Point2F(rc.left, rc.top + (rc.bottom - rc.top) * 0.45f)),
                        sCol.get(), sBr.put()))) {
                    rt->FillRoundedRectangle(mainRR, sBr.get());
                }
            }

            // iOS 26.7 对角线菲涅耳镜面描边（Specular Rim Highlight）
            const D2D1_ROUNDED_RECT rimRR = D2D1::RoundedRect(
                D2D1::RectF(rc.left + 0.55f, rc.top + 0.55f, rc.right - 0.55f, rc.bottom - 0.55f),
                std::max(1.0f, radius - 0.55f), std::max(1.0f, radius - 0.55f));
            const D2D1_COLOR_F rimTopCol =
                hudActive ? D2D1::ColorF(0.30f, 0.92f, 0.48f, 0.62f)
                          : (snap.playing ? D2D1::ColorF(0.75f + domR * 0.25f, 0.75f + domG * 0.25f, 0.75f + domB * 0.25f, 0.44f)
                                          : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f));
            const D2D1_COLOR_F rimMidCol =
                snap.playing ? D2D1::ColorF(domR, domG, domB, 0.16f) : D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.09f);
            const D2D1_COLOR_F rimBotCol =
                snap.playing ? D2D1::ColorF(domR, domG, domB, 0.34f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f);
            const D2D1_GRADIENT_STOP rStops[3] = {{0.0f, rimTopCol}, {0.50f, rimMidCol}, {1.0f, rimBotCol}};
            winrt::com_ptr<ID2D1GradientStopCollection> rCol;
            winrt::com_ptr<ID2D1LinearGradientBrush> rGrad;
            if (SUCCEEDED(rt->CreateGradientStopCollection(rStops, 3, rCol.put())) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top),
                                                        D2D1::Point2F(rc.right, rc.bottom)),
                    rCol.get(), rGrad.put()))) {
                rt->DrawRoundedRectangle(rimRR, rGrad.get(), 1.05f);
            } else {
                rt->DrawRoundedRectangle(rimRR, rimB.get(), 1.0f);
            }

        }

        // 1. 绘制「右侧独立圆形图标水滴 (Circular App-Icon / Activity Droplet)」及液态粘连桥
        m_dropletRcDip = {0, 0, 0, 0};
        const float dropT = std::clamp(m_dropletSpr.value, 0.0f, 1.0f);
        const bool msgDropletShowing = IsMsgDropletAlertActive(nowMs);
        if (dropT > 0.04f && expAlpha < 0.25f) {
            // 需求 9 核心几何修复：
            // 贴顶刘海模式（rc.top == 0、pillH 约 22~28 DIP）下，此前硬编码 baseR = 17.5f 导致 top = -3.5 DIP 直接顶出屏幕裁切！
            // 现根据 pillH 与画布边界严格自适配半径、圆心 Y 与最右边界，保证圆形水滴、外阴影与红点 100% 完整落于屏幕内！
            const float pillH = std::max(18.0f, rc.bottom - rc.top);
            const bool isTopNotch = (m_notchStyle && !m_anchorDockTop);
            const float maxSafeR = isTopNotch ? std::clamp(pillH * 0.5f - 2.0f, 9.0f, 15.0f) : 16.5f;
            const float baseR = msgDropletShowing ? maxSafeR : std::min(maxSafeR, pillH * 0.5f - 1.5f);
            const float dropR = baseR * dropT;
            const float earClearance = isTopNotch ? 6.5f : 0.0f;
            const float gap = ((msgDropletShowing ? 8.0f : 6.5f) + earClearance) * dropT;
            float dropCx = rc.right + gap + dropR;
            const float maxDropCx = kCanvasWidthDip - dropR - 4.0f;
            if (dropCx > maxDropCx) dropCx = maxDropCx;
            float cy = (rc.top + rc.bottom) * 0.5f;
            if (cy - dropR < 2.0f) cy = dropR + 2.0f;
            if (cy + dropR > kCanvasHeightDip - 2.0f) cy = kCanvasHeightDip - dropR - 2.0f;
            m_dropletRcDip = D2D1::RectF(dropCx - dropR, cy - dropR, dropCx + dropR, cy + dropR);

            if (dropT < 0.86f) {
                const float bridgeH = (1.0f - dropT) * dropR * 0.95f;
                rt->FillRectangle(D2D1::RectF(rc.right - 3.0f, cy - bridgeH, dropCx - dropR + 3.0f, cy + bridgeH),
                                  bodyB.get());
            }

            const D2D1_ELLIPSE outerShadowEll =
                D2D1::Ellipse(D2D1::Point2F(dropCx, cy + 1.5f), dropR + 1.2f, dropR + 1.2f);
            rt->FillEllipse(outerShadowEll, shadowInnerB.get());

            const D2D1_ELLIPSE innerEll = D2D1::Ellipse(D2D1::Point2F(dropCx, cy), dropR, dropR);
            rt->FillEllipse(innerEll, bodyB.get());

            if (msgDropletShowing && dropT > 0.45f) {
                std::wstring dAppKey, dExePath;
                {
                    std::lock_guard<std::mutex> lk(m_hudMutex);
                    dAppKey = m_msgDropletAppKey;
                    dExePath = m_msgDropletExePath;
                }
                winrt::com_ptr<ID2D1SolidColorBrush> glowRimB;
                D2D1_COLOR_F glowCol = D2D1::ColorF(0.19f, 0.82f, 0.35f, 0.78f);
                if (dAppKey == L"qq" || dAppKey == L"tim" || dAppKey == L"dingtalk" || dAppKey == L"telegram") {
                    glowCol = D2D1::ColorF(0.16f, 0.62f, 1.0f, 0.80f);
                } else if (dAppKey == L"mail") {
                    glowCol = D2D1::ColorF(0.22f, 0.68f, 1.0f, 0.84f);
                } else if (dAppKey == L"aliworkbench") {
                    glowCol = D2D1::ColorF(1.0f, 0.58f, 0.12f, 0.80f);
                }
                rt->CreateSolidColorBrush(glowCol, glowRimB.put());
                rt->DrawEllipse(innerEll, glowRimB ? glowRimB.get() : greenB.get(), 1.25f);

                if (dAppKey == L"mail") {
                    winrt::com_ptr<ID2D1SolidColorBrush> mailBgB;
                    rt->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.56f, 0.98f, 0.96f), mailBgB.put());
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dropCx, cy), dropR * 0.76f, dropR * 0.76f),
                                    mailBgB ? mailBgB.get() : accentB.get());
                    const float ew = dropR * 0.82f;
                    const float eh = dropR * 0.58f;
                    const D2D1_RECT_F envRc{dropCx - ew * 0.5f, cy - eh * 0.5f, dropCx + ew * 0.5f, cy + eh * 0.5f};
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(envRc, 2.0f, 2.0f), textB.get(), 1.4f);
                    rt->DrawLine(D2D1::Point2F(envRc.left + 1.0f, envRc.top + 1.0f), D2D1::Point2F(dropCx, cy + 1.2f),
                                 textB.get(), 1.3f);
                    rt->DrawLine(D2D1::Point2F(envRc.right - 1.0f, envRc.top + 1.0f), D2D1::Point2F(dropCx, cy + 1.2f),
                                 textB.get(), 1.3f);
                } else if (ID2D1Bitmap* appBmp = GetOrLoadDropletAppIcon(rt, dAppKey, dExePath)) {
                    const float iconRad = dropR * 0.74f;
                    const D2D1_RECT_F icoRc{dropCx - iconRad, cy - iconRad, dropCx + iconRad, cy + iconRad};
                    rt->DrawBitmap(appBmp, icoRc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else if (m_fmtTab) {
                    const wchar_t* fbTxt = (dAppKey == L"qq") ? L"QQ" : L"💬";
                    rt->DrawTextW(fbTxt, static_cast<UINT32>(wcslen(fbTxt)), m_fmtTab.get(), m_dropletRcDip, textB.get());
                }
                winrt::com_ptr<ID2D1SolidColorBrush> redDotB;
                rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.23f, 0.19f, 0.98f), redDotB.put());
                if (redDotB) {
                    const float dotR = std::clamp(dropR * 0.22f, 2.5f, 3.2f);
                    const float dotX = std::min(kCanvasWidthDip - dotR - 1.5f, dropCx + dropR * 0.54f);
                    const float dotY = std::max(dotR + 1.5f, cy - dropR * 0.54f);
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), dotR, dotR), redDotB.get());
                }
            } else {
                rt->DrawEllipse(innerEll, rimB.get(), 0.95f);
                if (dropT > 0.55f && m_fmtTab) {
                    const wchar_t* badge = !m_shelvedFiles.empty() ? L"📥" : (m_focus.running ? L"🍅" : L"🤖");
                    rt->DrawTextW(badge, static_cast<UINT32>(wcslen(badge)), m_fmtTab.get(), m_dropletRcDip, textB.get());
                    ID2D1Brush* dotB =
                        !m_shelvedFiles.empty() ? purpleB.get() : (m_focus.running ? orangeB.get() : greenB.get());
                    rt->FillEllipse(
                        D2D1::Ellipse(D2D1::Point2F(dropCx + dropR * 0.56f, cy + dropR * 0.56f), 2.5f, 2.5f), dotB);
                }
            }
        }

        m_hitBtns.clear();
        m_controlsReady = true;
        m_mediaTrackRcDip = {};
        m_mediaTrackDurationSec = 0.0;

        // 2. iOS 26.7 紧凑胶囊态 & 实时 HUD 态
        if (expAlpha < 0.22f) {
            const float lineFade = std::clamp(1.0f - lineT * 2.4f, 0.0f, 1.0f);
            const float compactOpacity = std::clamp(1.0f - expAlpha / 0.22f, 0.0f, 1.0f) * lineFade;
            if (compactOpacity <= 0.01f) return;
            D2D1_LAYER_PARAMETERS cLp = D2D1::LayerParameters(rc, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                              D2D1::IdentityMatrix(), compactOpacity);
            const bool pushedCompact = (compactOpacity < 0.99f);
            if (pushedCompact) rt->PushLayer(cLp, nullptr);

            const float cy = (rc.top + rc.bottom) * 0.5f;

            if (hudActive) {
                HudKind hk = HudKind::None;
                std::wstring hText;
                int hPct = 0;
                {
                    std::lock_guard<std::mutex> lk(m_hudMutex);
                    hk = m_hudKind;
                    hText = m_hudText;
                    hPct = m_hudPct;
                }
                if (hk == HudKind::WeChat || hk == HudKind::NewEmail) {
                    const bool isMailAlert = (hk == HudKind::NewEmail);
                    const float dotCx = rc.left + 19.0f;
                    winrt::com_ptr<ID2D1SolidColorBrush> mailBlueB;
                    rt->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.58f, 1.0f, 0.96f), mailBlueB.put());
                    ID2D1Brush* themeAlertB = (isMailAlert && mailBlueB) ? mailBlueB.get() : greenB.get();
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, cy), 4.6f, 4.6f), themeAlertB);
                    winrt::com_ptr<ID2D1SolidColorBrush> ringB;
                    rt->CreateSolidColorBrush(
                        isMailAlert ? D2D1::ColorF(0.20f, 0.66f, 1.0f, 0.36f)
                                    : D2D1::ColorF(0.20f, 0.90f, 0.45f, 0.34f),
                        ringB.put());
                    if (ringB) {
                        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, cy), 7.5f, 7.5f), ringB.get(), 1.2f);
                    }
                    const bool reading = rc.bottom - rc.top >= 54.0f;
                    const float openW = 64.0f;
                    const D2D1_RECT_F openRc{rc.right - openW - 9.0f, cy - 11.5f, rc.right - 9.0f, cy + 11.5f};
                    const D2D1_RECT_F openHitRc{openRc.left - 8.0f, rc.top, rc.right, rc.bottom};
                    const bool hoverOpenBtn =
                        m_pointerInside && (m_cursorDipX >= openHitRc.left && m_cursorDipX <= openHitRc.right &&
                                            m_cursorDipY >= openHitRc.top && m_cursorDipY <= openHitRc.bottom);
                    winrt::com_ptr<ID2D1SolidColorBrush> openBtnB;
                    rt->CreateSolidColorBrush(
                        isMailAlert
                            ? (hoverOpenBtn ? D2D1::ColorF(0.22f, 0.66f, 1.0f, 1.0f)
                                            : D2D1::ColorF(0.12f, 0.56f, 0.98f, 0.96f))
                            : (hoverOpenBtn ? D2D1::ColorF(0.24f, 0.90f, 0.44f, 1.0f)
                                            : D2D1::ColorF(0.19f, 0.82f, 0.35f, 0.95f)),
                        openBtnB.put());
                    rt->FillRoundedRectangle(D2D1::RoundedRect(openRc, 11.5f, 11.5f),
                                             openBtnB ? openBtnB.get() : themeAlertB);
                    if (m_fmtTab) {
                        const wchar_t* openTxt = L"查看 ↗";
                        rt->DrawTextW(openTxt, static_cast<UINT32>(wcslen(openTxt)), m_fmtTab.get(), openRc,
                                      textB.get());
                    }
                    m_hitBtns.push_back({501, openHitRc});
                    if (m_fmtSub) {
                        m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        const D2D1_RECT_F msgTxtRc =
                            D2D1::RectF(rc.left + 30.0f, rc.top + 1.0f, std::max(rc.left + 40.0f, openRc.left - 8.0f),
                                        rc.bottom - 1.0f);
                        if (reading) {
                            m_fmtSub->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            size_t count = 0;
                            { std::lock_guard<std::mutex> lk(m_hudMutex); count = m_inbox.Count(); }
                            if (count > 1) hText = L"[" + std::to_wstring(count) + L" 个应用 · 滚轮切换] " + hText;
                        }
                        rt->PushAxisAlignedClip(msgTxtRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                        rt->DrawTextW(hText.c_str(), static_cast<UINT32>(hText.size()), m_fmtSub.get(), msgTxtRc,
                                      textB.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        rt->PopAxisAlignedClip();
                        if (reading) m_fmtSub->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    }
                    if (pushedCompact) rt->PopLayer();
                    return;
                }
                ID2D1Brush* hudB = (hk == HudKind::Mute) ? orangeB.get()
                                                         : (hk == HudKind::Volume ? accentB.get() : greenB.get());
                if (m_fmtSub) {
                    m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    const float rightLimit = (hk == HudKind::Volume || hk == HudKind::Charging) ? (rc.right - 78.0f)
                                                                                                : (rc.right - 14.0f);
                    rt->DrawTextW(hText.c_str(), static_cast<UINT32>(hText.size()), m_fmtSub.get(),
                                  D2D1::RectF(rc.left + 16.0f, rc.top, rightLimit, rc.bottom), textB.get());
                }
                if (hk == HudKind::Volume || hk == HudKind::Charging) {
                    const float barX = rc.right - 70.0f;
                    const float barW = 54.0f;
                    const float barH = 6.0f;
                    rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(barX, cy - barH * 0.5f, barX + barW, cy + barH * 0.5f), 3.0f,
                                          3.0f),
                        glassBtnB.get());
                    const float fillW = std::max(6.0f, barW * std::clamp(hPct, 0, 100) / 100.0f);
                    rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(barX, cy - barH * 0.5f, barX + fillW, cy + barH * 0.5f), 3.0f,
                                          3.0f),
                        hudB);
                }
                if (pushedCompact) rt->PopLayer();
                return;
            }

            // 左侧：仅当专业音乐软件正在播放时显示 22×22 圆角专辑封面；暂停后自然回归 TrueDepth 镜头环（避免滞留暂停态）
            const float leftCx = rc.left + 19.0f;
            if (snap.playing && m_coverGpuBmp) {
                const D2D1_RECT_F covRc{leftCx - 10.5f, cy - 10.5f, leftCx + 10.5f, cy + 10.5f};
                DrawRoundedBitmap(rt, m_coverGpuBmp.get(), covRc, 6.0f);
                winrt::com_ptr<ID2D1SolidColorBrush> covRim;
                rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), covRim.put());
                rt->DrawRoundedRectangle(D2D1::RoundedRect(covRc, 6.0f, 6.0f), covRim ? covRim.get() : rimB.get(),
                                         0.8f);
            } else {
                // iPhone TrueDepth 光学传感器深邃镜头隐喻
                winrt::com_ptr<ID2D1SolidColorBrush> lensB, lensInnerB, lensGlintB;
                rt->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.08f, 0.14f, 1.0f), lensB.put());
                rt->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.22f, 0.40f, 0.65f), lensInnerB.put());
                rt->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.88f, 1.0f, 0.42f), lensGlintB.put());
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(leftCx, cy), 7.2f, 7.2f), lensB.get());
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(leftCx, cy), 7.2f, 7.2f), rimB.get(), 0.75f);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(leftCx, cy), 4.2f, 4.2f), lensInnerB.get());
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(leftCx - 1.4f, cy - 1.4f), 1.4f, 1.4f), lensGlintB.get());
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(leftCx + 2.2f, cy + 2.0f), 1.6f, 1.6f),
                                snap.playing ? accentB.get() : greenB.get());
            }

            // 中间实时歌词 / 歌名 / 番茄钟 / 自定义紧凑态文案（暂停音乐后不再停留在暂停歌曲，自然回归时钟/状态并允许缩细线）
            const CompactMode compactMode = GetCompactMode();
            std::wstring centerLabel;
            if (m_focus.running && !snap.playing) {
                centerLabel = L"🍅 " + FormatPomodoroClock();
            } else if (snap.playing && !snap.inlineLyric.empty()) {
                centerLabel = snap.inlineLyric;
            } else if (snap.playing && !snap.title.empty()) {
                centerLabel = snap.artist.empty() ? snap.title : (snap.title + L" · " + snap.artist);
            } else if (compactMode == CompactMode::AiStatus) {
                std::wstring aiName;
                {
                    std::lock_guard<std::mutex> lk(m_aiMutex);
                    aiName = m_activeAiName;
                }
                const std::wstring shortAi = FormatCompactAiLabel(aiName);
                centerLabel = shortAi.empty() ? L"AI 助手待命中" : (shortAi + L" 运行中");
            } else if (compactMode == CompactMode::SysMetrics) {
                centerLabel = L"CPU " + std::to_wstring(m_cpuPct.load()) + L"% · 内存 " +
                              std::to_wstring(m_ramPct.load()) + L"% · " +
                              std::to_wstring(m_batPct.load()) + L"%" +
                              (m_batCharging.load() ? L"⚡" : L"");
            } else if (compactMode == CompactMode::MinimalClock) {
                SYSTEMTIME st{};
                GetLocalTime(&st);
                static constexpr const wchar_t* kWeeks[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
                wchar_t buf[64]{};
                _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"%02u:%02u · %s", st.wHour, st.wMinute,
                             kWeeks[st.wDayOfWeek % 7]);
                centerLabel = buf;
            } else {
                // BUG-03 & BUG-P0-06 修复：默认紧凑态安全使用 std::wstring + 摘要裁剪，绝不用 swprintf_s(buf[64]) 引发溢出崩溃
                std::wstring aiName;
                {
                    std::lock_guard<std::mutex> lk(m_aiMutex);
                    aiName = m_activeAiName;
                }
                const std::wstring shortAi = FormatCompactAiLabel(aiName);
                if (!shortAi.empty()) {
                    centerLabel = shortAi + L" · CPU " + std::to_wstring(m_cpuPct.load()) + L"%";
                } else {
                    centerLabel = L"CPU " + std::to_wstring(m_cpuPct.load()) + L"% · 内存 " +
                                  std::to_wstring(m_ramPct.load()) + L"%";
                }
            }

            if (m_fmtSub) {
                m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                D2D1_RECT_F tr{rc.left + 35.0f, rc.top, rc.right - 41.0f, rc.bottom};
                if (tr.right > tr.left + 12.0f) {
                    rt->DrawTextW(centerLabel.c_str(), static_cast<UINT32>(centerLabel.size()), m_fmtSub.get(), tr,
                                  textB.get());
                }
            }

            // 右侧：iOS 26.7 六柱专辑色彩音律波形（严格仅在专业音乐软件播放时律动，绝不受视频/抖音音频干扰）
            const bool wavePlaying = snap.playing;
            DrawSpectrumBars(rt, rc.right - 34.0f, cy, 6, 15.0f, 3.0f, 2.0f, 1.6f, tSec, wavePlaying, accentCol);

            if (pushedCompact) rt->PopLayer();
            return;
        }

        // Layout the panel once at full size, then fit it into the animated
        // capsule. Anchoring the tab rail to the shrinking surface used to
        // move it through the fixed-height buttons on every transition.
        const float progress = std::clamp((expAlpha - 0.22f) / 0.78f, 0.0f, 1.0f);
        const float opacity = progress * progress * (3.0f - 2.0f * progress);
        // At the beginning and end of a fade, buttons are indistinguishable
        // from the background and must not accept destructive clicks.
        m_controlsReady = opacity >= 0.12f;
        const bool pushedExp = opacity < 0.999f;
        if (pushedExp) {
            const auto layer = D2D1::LayerParameters(rc, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                     D2D1::IdentityMatrix(), opacity);
            rt->PushLayer(layer, nullptr);
        }
        const auto center = D2D1::Point2F((rc.left + rc.right) * 0.5f, (rc.top + rc.bottom) * 0.5f);
        const float fit = std::min({1.0f, (rc.right - rc.left) / kPanelWidthDip,
                                    (rc.bottom - rc.top) / kPanelHeightDip});
        D2D1::Matrix3x2F previous;
        rt->GetTransform(&previous);
        if (fit < 1.0f)
            rt->SetTransform(D2D1::Matrix3x2F::Scale(fit, fit, center) * previous);
        rc = D2D1::RectF(center.x - kPanelWidthDip * 0.5f, center.y - kPanelHeightDip * 0.5f,
                         center.x + kPanelWidthDip * 0.5f, center.y + kPanelHeightDip * 0.5f);

        if (m_activeTab == IslandTab::Media) {
            // 顶部信息区：大号圆角专辑封面 (56×56, r=14) + 歌名 + 实时歌词/歌手 + 右侧 6 柱波形 + 顶角锚点微钮
            const D2D1_RECT_F covRc{rc.left + 18.0f, rc.top + 16.0f, rc.left + 74.0f, rc.top + 72.0f};
            const D2D1_ROUNDED_RECT covRR = D2D1::RoundedRect(covRc, 14.0f, 14.0f);
            rt->FillRoundedRectangle(covRR, glassBtnB.get());
            if (m_coverGpuBmp) {
                DrawRoundedBitmap(rt, m_coverGpuBmp.get(), covRc, 14.0f);
            } else if (m_fmtBigTimer) {
                rt->DrawTextW(L"🎵", 2, m_fmtBigTimer.get(), covRc, accentB.get());
            }
            winrt::com_ptr<ID2D1SolidColorBrush> covEdgeB;
            rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), covEdgeB.put());
            rt->DrawRoundedRectangle(covRR, covEdgeB ? covEdgeB.get() : rimB.get(), 0.95f);

            const std::wstring title = !snap.title.empty() ? snap.title : L"暂无正在播放的音乐";
            const bool hasLiveLyric = !snap.inlineLyric.empty();
            const std::wstring subLine =
                hasLiveLyric
                    ? snap.inlineLyric
                    : (!snap.artist.empty() ? snap.artist : L"支持网易云 / QQ音乐 / Spotify 实时歌词与声纹律动");
            if (m_fmtTitle) {
                m_fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_fmtTitle.get(),
                              D2D1::RectF(rc.left + 86.0f, rc.top + 20.0f, rc.right - 152.0f, rc.top + 42.0f),
                              textB.get());
            }
            if (m_fmtSub) {
                m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                winrt::com_ptr<ID2D1SolidColorBrush> lyricColB;
                if (hasLiveLyric) {
                    rt->CreateSolidColorBrush(
                        D2D1::ColorF(0.65f + domR * 0.35f, 0.65f + domG * 0.35f, 0.65f + domB * 0.35f, 0.94f),
                        lyricColB.put());
                }
                rt->DrawTextW(subLine.c_str(), static_cast<UINT32>(subLine.size()), m_fmtSub.get(),
                              D2D1::RectF(rc.left + 86.0f, rc.top + 43.0f, rc.right - 68.0f, rc.top + 65.0f),
                              (hasLiveLyric && lyricColB) ? lyricColB.get() : subB.get());
            }

            // 展开态右上角：6 柱 iOS 26.7 波形（位于锚点微钮下方，层级清晰零重叠）
            const bool wavePlaying = snap.playing;
            DrawSpectrumBars(rt, rc.right - 46.0f, rc.top + 52.0f, 6, 22.0f, 3.8f, 2.5f, 2.1f, tSec, wavePlaying,
                             accentCol);

            // 中部：iPhone 原生进度条 + 左右等宽时间戳 (mm:ss / -mm:ss)
            const float progY = rc.top + 84.0f;
            const float timeW = 36.0f;
            const float trackX0 = rc.left + 18.0f + timeW;
            const float trackX1 = rc.right - 18.0f - timeW;
            const bool hasDur = (snap.durationSec > 1.0);
            const double curPos =
                hasDur ? std::clamp(snap.positionSec, 0.0, snap.durationSec) : std::max(0.0, snap.positionSec);
            const float ratio = hasDur ? static_cast<float>(curPos / snap.durationSec) : 0.0f;
            const std::wstring leftTime = snap.hasSession ? FormatMediaTime(curPos, false) : L"0:00";
            const std::wstring rightTime = hasDur ? FormatMediaTime(snap.durationSec - curPos, true) : L"--:--";

            if (m_fmtTab) {
                rt->DrawTextW(leftTime.c_str(), static_cast<UINT32>(leftTime.size()), m_fmtTab.get(),
                              D2D1::RectF(rc.left + 16.0f, progY - 7.0f, trackX0 - 4.0f, progY + 10.0f),
                              specTextB.get());
                rt->DrawTextW(rightTime.c_str(), static_cast<UINT32>(rightTime.size()), m_fmtTab.get(),
                              D2D1::RectF(trackX1 + 4.0f, progY - 7.0f, rc.right - 16.0f, progY + 10.0f),
                              specTextB.get());
            }

            const float trackH = 4.2f;
            // UX-24：记录音乐进度条点击热区，支持点击进度条直接拖拽/跳转播放进度
            m_mediaTrackRcDip = PanelHitRect(rt, D2D1::RectF(trackX0, progY - 7.0f, trackX1, progY + trackH + 7.0f));
            m_mediaTrackDurationSec = hasDur ? snap.durationSec : 0.0;
            const D2D1_ROUNDED_RECT pTrack = D2D1::RoundedRect(
                D2D1::RectF(trackX0, progY, trackX1, progY + trackH), trackH * 0.5f, trackH * 0.5f);
            rt->FillRoundedRectangle(pTrack, glassBtnB.get());
            if (hasDur && ratio > 0.002f) {
                const float fillX = trackX0 + std::max(trackH, (trackX1 - trackX0) * ratio);
                const D2D1_ROUNDED_RECT pFill = D2D1::RoundedRect(
                    D2D1::RectF(trackX0, progY, fillX, progY + trackH), trackH * 0.5f, trackH * 0.5f);
                winrt::com_ptr<ID2D1GradientStopCollection> pCol;
                winrt::com_ptr<ID2D1LinearGradientBrush> pGrad;
                const D2D1_GRADIENT_STOP pStops[2] = {
                    {0.0f, D2D1::ColorF(domR, domG, domB, 0.92f)},
                    {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f)},
                };
                if (SUCCEEDED(rt->CreateGradientStopCollection(pStops, 2, pCol.put())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(trackX0, progY),
                                                            D2D1::Point2F(fillX, progY)),
                        pCol.get(), pGrad.put()))) {
                    rt->FillRoundedRectangle(pFill, pGrad.get());
                } else {
                    rt->FillRoundedRectangle(pFill, textB.get());
                }
            }

            // 控制栏：居中原生 iPhone 矢量播放控制（上一首 / 液态玻璃播放暂停圆球 / 下一首）+ 右侧红心收藏按钮（需求 18）
            const float ctrlCy = rc.top + 114.0f;
            const float midX = (rc.left + rc.right) * 0.5f;
            DrawVectorMediaBtn(rt, 101, D2D1::RectF(midX - 78.0f, ctrlCy - 16.0f, midX - 46.0f, ctrlCy + 16.0f), 0,
                               false, accentCol);
            DrawVectorMediaBtn(rt, 102, D2D1::RectF(midX - 18.0f, ctrlCy - 18.0f, midX + 18.0f, ctrlCy + 18.0f),
                               snap.playing ? 1 : 2, true, accentCol);
            DrawVectorMediaBtn(rt, 103, D2D1::RectF(midX + 46.0f, ctrlCy - 16.0f, midX + 78.0f, ctrlCy + 16.0f), 3,
                               false, accentCol);
            const bool curLiked = IsCurrentTrackLiked(snap.title, snap.artist);
            DrawVectorMediaBtn(rt, 104, D2D1::RectF(midX + 98.0f, ctrlCy - 16.0f, midX + 130.0f, ctrlCy + 16.0f),
                               curLiked ? 5 : 4, false, accentCol);
        } else if (m_activeTab == IslandTab::Shelf) {
            m_mediaTrackRcDip = {};
            // NotchNook 同款「文件引力中转架 (File Drop Shelf)」
            if (m_shelvedFiles.empty()) {
                m_shelfScrollOffset = 0;
                if (m_fmtTitle) {
                    m_fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    const wchar_t* t1 = L"📥 文件拖拽中转架";
                    rt->DrawTextW(t1, static_cast<UINT32>(wcslen(t1)), m_fmtTitle.get(),
                                  D2D1::RectF(rc.left + 20.0f, rc.top + 18.0f, rc.right - 152.0f, rc.top + 42.0f),
                                  textB.get());
                }
                if (m_fmtSub) {
                    m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    const wchar_t* t2 = L"将任意文件或图片直接拖到灵动岛上暂存，切窗口后一键复制粘贴";
                    rt->DrawTextW(t2, static_cast<UINT32>(wcslen(t2)), m_fmtSub.get(),
                                  D2D1::RectF(rc.left + 20.0f, rc.top + 46.0f, rc.right - 20.0f, rc.top + 70.0f),
                                  subB.get());
                }
                const float btnY = rc.top + 88.0f;
                const float cx = (rc.left + rc.right) * 0.5f;
                DrawPillButton(rt, 403, D2D1::RectF(cx - 92.0f, btnY, cx + 92.0f, btnY + 30.0f),
                               L"📂 打开下载文件夹体验拖入", false, glassBtnB.get(), purpleB.get(), textB.get());
            } else {
                // UX-24：暂存超过 2 个文件时支持滚轮翻页浏览全部 16 个文件，并显示页码提示
                const int maxOff = std::max(0, static_cast<int>(m_shelvedFiles.size()) - 2);
                const int off = std::clamp(m_shelfScrollOffset, 0, maxOff);
                const size_t showCnt = std::min<size_t>(2, m_shelvedFiles.size() - static_cast<size_t>(off));
                std::wstring hdr = L"暂存架  ";
                if (m_shelvedFiles.size() > 2) {
                    hdr += std::to_wstring(off + 1) + L"–" + std::to_wstring(off + static_cast<int>(showCnt)) +
                           L" / " + std::to_wstring(m_shelvedFiles.size()) + L"  ·  滚动翻页，右键管理";
                } else {
                    hdr += L"·  点击复制，右键管理";
                }
                if (m_fmtTitle) {
                    m_fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    rt->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_fmtTitle.get(),
                                  D2D1::RectF(rc.left + 20.0f, rc.top + 18.0f, rc.right - 152.0f, rc.top + 40.0f),
                                  textB.get());
                }
                float chipY = rc.top + 48.0f;
                const float chipW = (rc.right - rc.left - 48.0f) / static_cast<float>(std::max<size_t>(1, showCnt));
                for (size_t i = 0; i < showCnt; ++i) {
                    const size_t realIdx = static_cast<size_t>(off) + i;
                    const std::wstring fn = std::filesystem::path(m_shelvedFiles[realIdx]).filename().wstring();
                    const float cx0 = rc.left + 20.0f + static_cast<float>(i) * (chipW + 8.0f);
                    DrawPillButton(rt, 410 + static_cast<int>(i),
                                   D2D1::RectF(cx0, chipY, cx0 + chipW, chipY + 27.0f), fn.c_str(), false,
                                   glassBtnB.get(), purpleB.get(), textB.get());
                }
                const float btnY = rc.top + 88.0f;
                const float cx = (rc.left + rc.right) * 0.5f;
                DrawPillButton(rt, 401, D2D1::RectF(cx - 134.0f, btnY, cx + 14.0f, btnY + 30.0f),
                               L"📋 复制全部文件 (Ctrl+V)", true, glassBtnB.get(), purpleB.get(), textB.get());
                DrawPillButton(rt, 402, D2D1::RectF(cx + 22.0f, btnY, cx + 134.0f, btnY + 30.0f), L"🗑 清空暂存架",
                               false, glassBtnB.get(), orangeB.get(), textB.get());
            }
        } else if (m_activeTab == IslandTab::Pomodoro) {
            const std::wstring clockStr = FormatPomodoroClock();
            if (m_fmtBigTimer) {
                rt->DrawTextW(clockStr.c_str(), static_cast<UINT32>(clockStr.size()), m_fmtBigTimer.get(),
                              D2D1::RectF(rc.left + 20.0f, rc.top + 18.0f, rc.right - 20.0f, rc.top + 58.0f),
                              m_focus.running ? orangeB.get() : textB.get());
            }
            if (m_fmtSub) {
                m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                const wchar_t* hint = m_focus.running ? L"专注中 · 收起灵动岛可继续计时"
                    : (m_focus.active ? L"计时已暂停 · 点继续恢复" : L"在聚焦中输入「专注 15 分钟」自定时长");
                rt->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), m_fmtSub.get(),
                              D2D1::RectF(rc.left + 44.0f, rc.top + 58.0f, rc.right - 24.0f, rc.top + 78.0f),
                              subB.get());
            }
            const float btnY = rc.top + 88.0f;
            const float btnH = 30.0f;
            const float cx = (rc.left + rc.right) * 0.5f;
            DrawPillButton(rt, 201, D2D1::RectF(cx-135,btnY,cx-39,btnY+btnH),
                           m_focus.running ? L"暂停" : (m_focus.active ? L"继续" : L"开始专注"),
                           true,glassBtnB.get(),orangeB.get(),textB.get());
            DrawPillButton(rt, 203, D2D1::RectF(cx-31,btnY,cx+48,btnY+btnH),
                           L"＋1 分钟",false,glassBtnB.get(),orangeB.get(),textB.get());
            DrawPillButton(rt, 202, D2D1::RectF(cx+56,btnY,cx+135,btnY+btnH),
                           L"重置",false,glassBtnB.get(),orangeB.get(),textB.get());
        } else {
            // 系统监控 + AI 编程助手状态看板 + 胶囊显示切换
            std::wstring aiName, allAi;
            {
                std::lock_guard<std::mutex> lk(m_aiMutex);
                aiName = m_activeAiName;
                allAi = m_allActiveAiNames;
            }
            const std::wstring shortHeaderAi = FormatCompactAiLabel(aiName);
            const std::wstring headerLine =
                shortHeaderAi.empty() ? L"🤖 AI 编程助手待命中" : (L"🤖 " + shortHeaderAi + L" 活跃运行中");
            if (m_fmtTitle) {
                m_fmtTitle->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                rt->DrawTextW(headerLine.c_str(), static_cast<UINT32>(headerLine.size()), m_fmtTitle.get(),
                              D2D1::RectF(rc.left + 20.0f, rc.top + 18.0f, rc.right - 152.0f, rc.top + 40.0f),
                              textB.get());
            }

            // BUG-P0-06: 改用 std::wstring 拼接，彻底避免长 AI 列表撑爆固定缓冲区触发 __fastfail
            std::wstring detailLine;
            if (!allAi.empty()) {
                detailLine = L"已识别 AI：" + allAi + L"  ·  CPU " + std::to_wstring(m_cpuPct.load()) +
                             L"%  ·  内存 " + std::to_wstring(m_ramPct.load()) + L"%  ·  电量 " +
                             std::to_wstring(m_batPct.load()) + L"%" + (m_batCharging.load() ? L"⚡" : L"");
            } else {
                detailLine = L"监测 Antigravity / Cursor / Claude / CodeX  ·  电量 " +
                             std::to_wstring(m_batPct.load()) + L"%" + (m_batCharging.load() ? L"⚡" : L"");
            }
            if (m_fmtSub) {
                m_fmtSub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                rt->DrawTextW(detailLine.c_str(), static_cast<UINT32>(detailLine.size()), m_fmtSub.get(),
                              D2D1::RectF(rc.left + 20.0f, rc.top + 43.0f, rc.right - 18.0f, rc.top + 63.0f),
                              subB.get());
            }

            auto drawBar = [&](float x, float y, float w, float h, int pct, ID2D1Brush* fillB) {
                const D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), h * 0.5f, h * 0.5f);
                rt->FillRoundedRectangle(bg, glassBtnB.get());
                const float fw = std::max(h, w * std::clamp(pct, 0, 100) / 100.0f);
                const D2D1_ROUNDED_RECT fg = D2D1::RoundedRect(D2D1::RectF(x, y, x + fw, y + h), h * 0.5f, h * 0.5f);
                rt->FillRoundedRectangle(fg, fillB);
            };
            const float barW = (rc.right - rc.left - 52.0f) * 0.5f;
            drawBar(rc.left + 20.0f, rc.top + 69.0f, barW, 6.5f, m_cpuPct.load(), accentB.get());
            drawBar(rc.left + 32.0f + barW, rc.top + 69.0f, barW, 6.5f, m_ramPct.load(), greenB.get());

            const CompactMode curCompact = GetCompactMode();
            const wchar_t* modeLbl = L"显示: 时间·CPU";
            if (curCompact == CompactMode::AiStatus) modeLbl = L"显示: AI 状态";
            else if (curCompact == CompactMode::SysMetrics) modeLbl = L"显示: 资源电量";
            else if (curCompact == CompactMode::MinimalClock) modeLbl = L"显示: 极简时钟";

            const float btnY = rc.top + 90.0f;
            const float btnH = 29.0f;
            const float gapB = 8.0f;
            const float totalW = rc.right - rc.left - 36.0f;
            const float wMode = 132.0f;
            const float wReset = (totalW - wMode - gapB * 2.0f) * 0.5f;
            const float x0 = rc.left + 18.0f;
            DrawPillButton(rt, 303, D2D1::RectF(x0, btnY, x0 + wMode, btnY + btnH), modeLbl, false,
                           glassBtnB.get(), greenB.get(), textB.get());
            DrawPillButton(rt, 301, D2D1::RectF(x0 + wMode + gapB, btnY, x0 + wMode + gapB + wReset, btnY + btnH),
                           L"↺ 居中复位", false, glassBtnB.get(), accentB.get(), textB.get());
            DrawPillButton(rt, 302,
                           D2D1::RectF(x0 + wMode + gapB * 2.0f + wReset, btnY, rc.right - 18.0f, btnY + btnH),
                           L"关闭灵动岛", false, glassBtnB.get(), orangeB.get(), textB.get());
        }

        // 右上角精巧锚点与快捷分屏微胶囊（绘制于内容层之上，彻底消除 Z 序遮挡！）
        DrawPillButton(rt, 91, D2D1::RectF(rc.right - 144.0f, rc.top + 14.0f, rc.right - 117.0f, rc.top + 33.0f),
                       L"◧", false, glassBtnB.get(), accentB.get(), subB.get());
        DrawPillButton(rt, 92, D2D1::RectF(rc.right - 114.0f, rc.top + 14.0f, rc.right - 87.0f, rc.top + 33.0f),
                       L"◨", false, glassBtnB.get(), accentB.get(), subB.get());
        DrawPillButton(rt, 90, D2D1::RectF(rc.right - 84.0f, rc.top + 14.0f, rc.right - 16.0f, rc.top + 33.0f),
                       m_anchorDockTop ? L"⚓ Dock" : L"🔝 顶栏", false, glassBtnB.get(), accentB.get(), subB.get());

        // 底部 iOS 26.7 液态玻璃分段胶囊导航轨：[媒体] [暂存架] [番茄钟] [状态]
        const D2D1_RECT_F railRc{rc.left + 16.0f, rc.bottom - 38.0f, rc.right - 16.0f, rc.bottom - 12.0f};
        winrt::com_ptr<ID2D1SolidColorBrush> railBgB, railRimB, activeSegB;
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f), railBgB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f), railRimB.put());
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), activeSegB.put());
        const D2D1_ROUNDED_RECT railRR = D2D1::RoundedRect(railRc, 13.0f, 13.0f);
        if (railBgB) rt->FillRoundedRectangle(railRR, railBgB.get());
        if (railRimB) rt->DrawRoundedRectangle(railRR, railRimB.get(), 0.75f);

        const float tabPad = 2.5f;
        const float tabY = railRc.top + tabPad;
        const float tabH = (railRc.bottom - railRc.top) - tabPad * 2.0f;
        const float gap = 3.0f;
        const float tabW = ((railRc.right - railRc.left) - tabPad * 2.0f - gap * 3.0f) / 4.0f;
        const float tabX0 = railRc.left + tabPad;
        const std::wstring shelfTabLbl =
            m_shelvedFiles.empty() ? L"暂存架" : (L"暂存(" + std::to_wstring(m_shelvedFiles.size()) + L")");

        winrt::com_ptr<ID2D1SolidColorBrush> clearB;
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f), clearB.put());
        DrawPillButton(rt, 10, D2D1::RectF(tabX0, tabY, tabX0 + tabW, tabY + tabH), L"🎵 媒体",
                       m_activeTab == IslandTab::Media, clearB.get(), activeSegB.get(),
                       m_activeTab == IslandTab::Media ? textB.get() : subB.get());
        DrawPillButton(rt, 13,
                       D2D1::RectF(tabX0 + (tabW + gap), tabY, tabX0 + tabW * 2.0f + gap, tabY + tabH),
                       shelfTabLbl.c_str(), m_activeTab == IslandTab::Shelf, clearB.get(), activeSegB.get(),
                       m_activeTab == IslandTab::Shelf ? textB.get() : subB.get());
        DrawPillButton(rt, 11,
                       D2D1::RectF(tabX0 + (tabW + gap) * 2.0f, tabY, tabX0 + tabW * 3.0f + gap * 2.0f, tabY + tabH),
                       L"⏱ 番茄", m_activeTab == IslandTab::Pomodoro, clearB.get(), activeSegB.get(),
                       m_activeTab == IslandTab::Pomodoro ? textB.get() : subB.get());
        DrawPillButton(rt, 12,
                       D2D1::RectF(tabX0 + (tabW + gap) * 3.0f, tabY, tabX0 + tabW * 4.0f + gap * 3.0f, tabY + tabH),
                       L"⚡ 状态", m_activeTab == IslandTab::System, clearB.get(), activeSegB.get(),
                       m_activeTab == IslandTab::System ? textB.get() : subB.get());

        if (fit < 1.0f) rt->SetTransform(previous);
        if (pushedExp) rt->PopLayer();
    }

    // iOS 26.7 液态折射多柱波形渲染：彻底消除胶囊态低音量死区（归一化振幅映射 + 中心钟形包络 + 专辑色渐层）
    void DrawSpectrumBars(ID2D1RenderTarget* rt, float startX, float centerY, int count, float maxH, float minH,
                          float barW, float gap, float tSec, bool active, D2D1_COLOR_F accentCol) {
        if (!rt || count <= 0) return;
        const float peak = m_audioPeak.load();
        // 自动增益曲线 (AGC)：即便 Windows 系统音量较低，sqrt 映射也能保证清晰灵动的节拍律动
        const float agcPeak = std::clamp(std::sqrt(std::max(0.0f, peak)) * 1.48f, 0.0f, 1.0f);
        const float energy = active ? (0.48f + 0.52f * agcPeak) : 0.0f;

        winrt::com_ptr<ID2D1SolidColorBrush> idleB;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.76f, 0.80f, 0.88f, 0.42f), idleB.put());

        for (int i = 0; i < count; ++i) {
            const float normPos = (static_cast<float>(i) + 0.5f) / static_cast<float>(count);
            const float bell = 0.66f + 0.34f * std::sin(3.14159265f * normPos);
            float h = minH;
            if (active) {
                // 双谐波有机律动，模拟真实 Apple Music / iPhone 灵动岛声波呼吸感
                const float f1 = 7.8f + static_cast<float>((i * 3) % 5) * 1.15f;
                const float f2 = 13.4f + static_cast<float>((i * 2) % 4) * 1.45f;
                const float ph1 = static_cast<float>(i) * 1.18f;
                const float ph2 = static_cast<float>(i) * 2.07f;
                const float w1 = 0.5f + 0.5f * std::sin(tSec * f1 + ph1);
                const float w2 = 0.5f + 0.5f * std::sin(tSec * f2 + ph2);
                const float wave = std::clamp(w1 * 0.62f + w2 * 0.38f, 0.0f, 1.0f);
                const float amp = std::clamp(energy * bell * (0.22f + 0.78f * wave), 0.0f, 1.0f);
                h = minH + (maxH - minH) * amp;
            } else {
                h = minH + (maxH - minH) * 0.14f * bell;
            }

            const float bx = startX + static_cast<float>(i) * (barW + gap);
            const D2D1_RECT_F barRc{bx, centerY - h * 0.5f, bx + barW, centerY + h * 0.5f};
            const D2D1_ROUNDED_RECT br = D2D1::RoundedRect(barRc, barW * 0.5f, barW * 0.5f);

            if (active) {
                const float tintMix = 0.25f + 0.75f * bell;
                const D2D1_COLOR_F colTop =
                    D2D1::ColorF(std::min(1.0f, accentCol.r * 0.75f + 0.25f),
                                 std::min(1.0f, accentCol.g * 0.75f + 0.25f),
                                 std::min(1.0f, accentCol.b * 0.75f + 0.25f), 0.98f);
                const D2D1_COLOR_F colMid = D2D1::ColorF(
                    std::min(1.0f, accentCol.r * tintMix + 0.18f),
                    std::min(1.0f, accentCol.g * tintMix + 0.22f),
                    std::min(1.0f, accentCol.b * tintMix + 0.26f), 0.96f);
                const D2D1_GRADIENT_STOP barStops[3] = {{0.0f, colTop}, {0.5f, colMid}, {1.0f, colTop}};
                winrt::com_ptr<ID2D1GradientStopCollection> bCol;
                winrt::com_ptr<ID2D1LinearGradientBrush> bGrad;
                if (SUCCEEDED(rt->CreateGradientStopCollection(barStops, 3, bCol.put())) &&
                    SUCCEEDED(rt->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(D2D1::Point2F(bx, barRc.top),
                                                            D2D1::Point2F(bx, barRc.bottom)),
                        bCol.get(), bGrad.put()))) {
                    rt->FillRoundedRectangle(br, bGrad.get());
                } else if (idleB) {
                    rt->FillRoundedRectangle(br, idleB.get());
                }
            } else if (idleB) {
                rt->FillRoundedRectangle(br, idleB.get());
            }
        }
    }

    static constexpr int kOutside = -1, kDroplet = -2, kMediaSeek = -3, kBody = 0;

    static bool ContainsPoint(const D2D1_RECT_F& rc, float x, float y) {
        return rc.right > rc.left && rc.bottom > rc.top && x >= rc.left && x <= rc.right &&
               y >= rc.top && y <= rc.bottom;
    }
    int PressTarget(float x, float y) const {
        if (ContainsPoint(m_dropletRcDip, x, y)) return kDroplet;
        if (!ContainsPoint(m_pillRcDip, x, y)) return kOutside;
        for (const auto& b : m_hitBtns)
            if (ContainsPoint(b.rc, x, y)) return m_controlsReady ? b.id : kOutside;
        if ((m_expanded || m_hoverConfirmed) && m_activeTab == IslandTab::Media &&
            m_mediaTrackDurationSec > 1.0 && ContainsPoint(m_mediaTrackRcDip, x, y))
            return m_controlsReady ? kMediaSeek : kOutside;
        return kBody;
    }
    static bool UsesShelf(int target) {
        return target == 401 || target == 402 || target == 410 || target == 411;
    }
    bool PressStillValid(float x, float y) const {
        if (m_downTarget == kOutside || PressTarget(x, y) != m_downTarget) return false;
        // A wheel event or file drop can replace a row without moving it.
        return !UsesShelf(m_downTarget) ||
               (m_shelfScrollOffset == m_downShelfOffset && m_shelvedFiles == m_downShelf);
    }

    struct HitBtn {
        int id = 0;
        D2D1_RECT_F rc{};
    };

    void DrawPillButton(ID2D1RenderTarget* rt, int id, const D2D1_RECT_F& rc, const wchar_t* label, bool highlighted,
                        ID2D1Brush* normalB, ID2D1Brush* hiB, ID2D1Brush* textB) {
        const auto hit = PanelHitRect(rt, rc);
        const bool hovered = m_pointerInside && ContainsPoint(hit, m_cursorDipX, m_cursorDipY);
        const float r = (rc.bottom - rc.top) * 0.5f;
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, r, r);
        if (highlighted) {
            rt->FillRoundedRectangle(rr, hiB);
        } else if (hovered) {
            winrt::com_ptr<ID2D1SolidColorBrush> hovB;
            rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), hovB.put());
            if (hovB) rt->FillRoundedRectangle(rr, hovB.get());
        } else {
            rt->FillRoundedRectangle(rr, normalB);
        }
        LiquidGlass::lens::Rim(rt, rc, r, true, 1.0f, hovered || highlighted ? 0.82f : 0.20f);
        if (m_fmtTab) {
            auto labelRect = rc;
            if (id == 410 || id == 411) {
                labelRect.left += 8.0f;
                labelRect.right -= 8.0f;
            }
            rt->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_fmtTab.get(),
                          labelRect, textB, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        m_hitBtns.push_back({id, hit});
    }

    std::wstring FormatPomodoroClock() const {
        const int rem = m_focus.Remaining(GetTickCount64());
        wchar_t buf[32]{};
        _snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L"%02d:%02d", rem / 60, rem % 60);
        return buf;
    }

    void SeekAsync(int64_t target100ns) {
#ifdef MACDOCK_INTERNAL_VERIFY
        (void)target100ns;
        (void)fixture_boundary::BlockExternal();
#else
        auto stop=m_mediaStop;
        if (stop->IsSet()) return;
        try {
            std::thread([target100ns,stop] {
                if (stop->IsSet()) return;
                ScopedWinRtApartment apt(winrt::apartment_type::multi_threaded);
                try {
                    auto manager=media_stop::Await(*stop, [] {
                        return GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
                    });
                    if (manager && !stop->IsSet()) {
                        if (auto session=universal_lyrics::SelectBestMediaSession(manager))
                            media_stop::Await(*stop,[&] { return session.TryChangePlaybackPositionAsync(target100ns); });
                    }
                } catch (...) {
                    // The next observed player position supersedes this local preview.
                }
            }).detach();
        } catch (const std::system_error&) {
            m_forceMediaPoll.store(true,std::memory_order_release);
        }
#endif
    }

    void ControlAsync(int cmdId) {
#ifdef MACDOCK_INTERNAL_VERIFY
        (void)cmdId;
        (void)fixture_boundary::BlockExternal();
#else
        auto stop=m_mediaStop;
        if (stop->IsSet()) return;
        try {
            std::thread([cmdId,stop] {
                if (stop->IsSet()) return;
                ScopedWinRtApartment apt(winrt::apartment_type::multi_threaded);
                bool submitted=false,handled=false;
                try {
                    auto manager=media_stop::Await(*stop, [] {
                        return GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
                    });
                    if (manager && !stop->IsSet()) {
                        if (auto session=universal_lyrics::SelectBestMediaSession(manager)) {
                            handled=media_stop::Await(*stop,[&] {
                                auto operation=cmdId==101 ? session.TrySkipPreviousAsync()
                                    : (cmdId==102 ? session.TryTogglePlayPauseAsync() : session.TrySkipNextAsync());
                                submitted=true;
                                return operation;
                            });
                        }
                    }
                } catch (...) {
                    // Once dispatched, an unknown completion must not be replayed
                    // as a second global key (for example, toggling back to pause).
                    if (submitted) return;
                }
                if (!handled && !stop->IsSet())
                    SendMediaKey(cmdId==101 ? VK_MEDIA_PREV_TRACK :
                                 (cmdId==102 ? VK_MEDIA_PLAY_PAUSE : VK_MEDIA_NEXT_TRACK));
            }).detach();
        } catch (const std::system_error&) {
            m_forceMediaPoll.store(true,std::memory_order_release);
        }
#endif
    }

    static void SendMediaKey(BYTE vk) {
        keybd_event(vk, 0, KEYEVENTF_EXTENDEDKEY, 0);
        keybd_event(vk, 0, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP, 0);
    }

    void ShowShelfMenu(std::wstring path,POINT pt) {
        HMENU menu=CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu,MF_STRING,1,L"复制文件");
        AppendMenuW(menu,MF_STRING,2,L"在资源管理器中显示");
        AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
        AppendMenuW(menu,MF_STRING,3,L"移出暂存架（保留原文件）");
        SetForegroundWindow(m_hwnd);
        m_inContextMenu=true;
        const auto action=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON|TPM_NONOTIFY,pt.x,pt.y,0,m_hwnd,nullptr);
        DestroyMenu(menu);
        m_inContextMenu=false;
        m_outsideSinceMs=GetTickCount64();
        if (action == 3) {
            if (veyrell::RemoveEntry(m_shelvedFiles,path,m_shelfScrollOffset)) SaveIslandStateToDisk();
        } else if (action == 2) {
            PIDLIST_ABSOLUTE item=nullptr;
            const bool shown=SUCCEEDED(SHParseDisplayName(path.c_str(),nullptr,&item,0,nullptr)) && item &&
                             SUCCEEDED(SHOpenFolderAndSelectItems(item,0,nullptr,0));
            CoTaskMemFree(item);
            if (!shown) TriggerHud(HudKind::ShelfAdded,L"无法定位，请检查原文件是否已移动",0,2000);
        } else if (action == 1) {
            const bool copied=CopyFilesToClipboardHdrop(m_hwnd,{path});
            TriggerHud(HudKind::ShelfAdded,copied ? L"文件已复制" : L"未能复制文件",100,1500);
        }
        UpdateTargetDimensions();
        RenderAndPresent();
    }

    void ShowNativeRightClickMenu(int screenX, int screenY) {
        HMENU hMenu = CreatePopupMenu();
        if (!hMenu) return;
        AppendMenuW(hMenu, MF_STRING, 1, m_expanded ? L"收起灵动岛面板" : L"展开灵动岛完整面板");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (m_anchorDockTop ? MF_CHECKED : 0), 20,
                    L"⚓ 位置：磁吸固定在 Dock 栏正上方（与 Dock 零代码冲突）");
        AppendMenuW(hMenu, MF_STRING | (!m_anchorDockTop ? MF_CHECKED : 0), 21,
                    L"🔝 位置：置于屏幕最顶部（覆盖 Finder 栏）");
        AppendMenuW(hMenu, MF_STRING, 7, L"↺ 重置回默认居中锚点位置");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (m_activeTab == IslandTab::Media ? MF_CHECKED : 0), 2, L"切换至：🎵 媒体律动与歌词");
        AppendMenuW(hMenu, MF_STRING | (m_activeTab == IslandTab::Shelf ? MF_CHECKED : 0), 8,
                    L"切换至：📥 文件拖拽中转架 (File Shelf)");
        AppendMenuW(hMenu, MF_STRING | (m_activeTab == IslandTab::Pomodoro ? MF_CHECKED : 0), 3, L"切换至：⏱ 番茄专注计时");
        AppendMenuW(hMenu, MF_STRING | (m_activeTab == IslandTab::System ? MF_CHECKED : 0), 4,
                    L"切换至：⚡ AI 助手与系统状态");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (!m_notchStyle ? MF_CHECKED : 0), 5, L"外观形态：iPhone iOS 26.7 液态黑曜石灵动胶囊（推荐）");
        AppendMenuW(hMenu, MF_STRING | (m_notchStyle ? MF_CHECKED : 0), 6, L"外观形态：MacBook 贴顶刘海岛（贴齐 Finder 栏）");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        const CompactMode curCompact = GetCompactMode();
        const bool wechatAlertOn = m_wechatAlertEnabled.load();
        AppendMenuW(hMenu, MF_STRING | (curCompact == CompactMode::TimeCpu ? MF_CHECKED : 0), 30,
                    L"自定义显示：⏱ 时间与 CPU 占用");
        AppendMenuW(hMenu, MF_STRING | (curCompact == CompactMode::AiStatus ? MF_CHECKED : 0), 31,
                    L"自定义显示：🤖 AI 助手实时状态");
        AppendMenuW(hMenu, MF_STRING | (curCompact == CompactMode::SysMetrics ? MF_CHECKED : 0), 32,
                    L"自定义显示：📊 CPU / 内存 / 电量");
        AppendMenuW(hMenu, MF_STRING | (curCompact == CompactMode::MinimalClock ? MF_CHECKED : 0), 33,
                    L"自定义显示：🕒 极简时钟与星期");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, 50, L"◧ 快捷分屏：当前窗口贴靠左半屏");
        AppendMenuW(hMenu, MF_STRING, 51, L"◨ 快捷分屏：当前窗口贴靠右半屏");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING | (wechatAlertOn ? MF_CHECKED : 0), 40,
                    L"💬 消息与邮件提醒（滚轮切换未读应用）");
        AppendMenuW(hMenu, MF_STRING | (m_autoLineMode ? MF_CHECKED : 0), 41,
                    L"➖ 窗口全屏 / 最大化时自动缩为顶部闪光条");
        AppendMenuW(hMenu, MF_STRING | (m_clickOnlyExpand ? MF_CHECKED : 0), 42,
                    L"👆 仅点击展开灵动岛（禁止鼠标悬停自动展开）");
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, 9, L"关闭灵动岛（退出独立小软件）");

        SetForegroundWindow(m_hwnd);
        m_inContextMenu = true;
        const int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, screenX, screenY, 0,
                                       m_hwnd, nullptr);
        m_inContextMenu = false;
        const uint64_t menuDoneMs = GetTickCount64();
        m_outsideSinceMs = menuDoneMs;
        DestroyMenu(hMenu);

        switch (cmd) {
            case 1:
                m_expanded = !m_expanded;
                if (m_expanded) {
                    m_expandGraceUntilMs = menuDoneMs + 2500;
                } else {
                    m_hoverConfirmed = false;
                }
                break;
            case 20:
                m_anchorDockTop = true;
                if (m_notchStyle) {
                    m_notchStyle = false;
                    PersistConfigString(L"islandStyle", L"capsule");
                }
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                break;
            case 21:
                m_anchorDockTop = false;
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                break;
            case 50:
            case 51:
                if (HWND hMain = HostWindow(L"MacDockRenderWindow")) {
                    PostMessageW(hMain, kMsgTriggerSplitScreenToMain, (cmd == 50) ? 1u : 2u, 0);
                }
                break;
            case 2:
                m_activeTab = IslandTab::Media;
                m_expanded = true;
                m_expandGraceUntilMs = menuDoneMs + 2500;
                break;
            case 8:
                m_activeTab = IslandTab::Shelf;
                m_expanded = true;
                m_expandGraceUntilMs = menuDoneMs + 2500;
                break;
            case 3:
                m_activeTab = IslandTab::Pomodoro;
                m_expanded = true;
                m_expandGraceUntilMs = menuDoneMs + 2500;
                break;
            case 4:
                m_activeTab = IslandTab::System;
                m_expanded = true;
                m_expandGraceUntilMs = menuDoneMs + 2500;
                break;
            case 5:
                m_notchStyle = false;
                SaveIslandStateToDisk();
                PersistConfigString(L"islandStyle", L"capsule");
                break;
            case 6:
                m_notchStyle = true;
                m_anchorDockTop = false;
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                PersistConfigString(L"islandStyle", L"notch");
                break;
            case 7:
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                break;
            case 30:
            case 31:
            case 32:
            case 33:
                SetCompactMode(static_cast<CompactMode>(cmd - 30));
                SaveIslandStateToDisk();
                break;
            case 40: {
                const bool nextAlert = !m_wechatAlertEnabled.load();
                m_wechatAlertEnabled.store(nextAlert);
                PersistConfigBool(L"islandWeChatAlert", nextAlert);
                if (!nextAlert) ClearDropletForApp(L"");
                break;
            }
            case 41:
                m_autoLineMode = !m_autoLineMode;
                m_idleSinceMs = 0;
                PersistConfigBool(L"islandAutoLineMode", m_autoLineMode);
                CheckFullscreenGameOrVideo();
                break;
            case 42:
                m_clickOnlyExpand = !m_clickOnlyExpand;
                if (m_clickOnlyExpand) {
                    m_hoverConfirmed = false;
                }
                SaveIslandStateToDisk();
                break;
            case 9:
                PersistEnabledToConfig(false);
                StopWorkers();
                PostQuitMessage(0);
                return;
        }
        UpdateTargetDimensions();
        RenderAndPresent();
    }

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case notification_activation::kFailed:
                if (!m_fullscreenHidden.load()) {
                    TriggerHud(HudKind::ShelfAdded, notification_activation::FailureHint(wParam), 0, 3000);
                }
                return 0;

            case island_ipc::kStartFocus: {
                if (!wParam || wParam > 180 || lParam) return 0;
                const auto now=GetTickCount64();
                FinishFocusIfDue(now);
                const bool started=m_focus.Start(static_cast<int>(wParam),now);
                m_activeTab=IslandTab::Pomodoro;
                m_expanded=true;
                m_expandGraceUntilMs=now+3200;
                m_outsideSinceMs=now;
                UpdateTargetDimensions();
                RenderAndPresent();
                return started ? 1 : 2;
            }
            case kMsgToggleExpand:
                // 当用户点击 Dock 栏上的「灵动岛」应用图标时，直接丝滑展开或收起灵动岛面板！
                m_expanded = !m_expanded;
                if (m_expanded) {
                    m_expandGraceUntilMs = GetTickCount64() + 3200;
                    m_outsideSinceMs = GetTickCount64();
                } else {
                    m_hoverConfirmed = false;
                }
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

             case kMsgSwitchAnchor:
                m_anchorDockTop = (wParam != 0);
                if (m_anchorDockTop && m_notchStyle) {
                    m_notchStyle = false;
                    PersistConfigString(L"islandStyle", L"capsule");
                }
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

            case kMsgReloadConfig:
                m_lastConfigWriteTime = 0;
                LoadConfigFromDisk(false);
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

            case kMsgLyricUpdated:
                ApplyPendingUiActions();
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

            case kMsgExternalLiveEvent:
                ConsumeExternalLiveEventFile();
                ApplyPendingUiActions();
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

            case kMsgHostPipeEvent:
                DrainHostPipeUiQueue();
                ApplyPendingUiActions();
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;

            case kMsgExternalClearApp: {
                const std::wstring dir = GetRoamingMacDockDir();
                std::wstring clearedKey;
                if (!dir.empty()) {
                    std::string raw;
                    if (config_file::ReadBytes(dir+L"\\island_clear_event.txt",raw,4096)==config_file::ReadResult::Complete) {
                        StripUtf8Bom(raw);
                        clearedKey = universal_lyrics::TrimCopy(Utf8ToWide(raw));
                    }
                }
                // BUG-P1-34: 文件打开失败或读出空串时直接忽略，严禁误调 ClearDropletForApp(L"") 清空全部提醒！
                if (clearedKey.empty()) {
                    return 0;
                }
                ClearDropletForApp(clearedKey);
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;
            }

            case WM_APP + 215: {
                // Item 6：接收 MacDock 主进程 FullscreenDetector 实时游戏模式进入/退出同步信号
                const bool hostPresent = m_managed.parent != nullptr ||
                                         m_pipeWriter.Connected();
                if (!m_hostMode.Apply(wParam != 0, lParam, hostPresent)) return 0;
                if (m_hostMode.Active()) {
                    ApplyGameOrFullscreenState(true, true);
                } else {
                    CheckFullscreenGameOrVideo();
                }
                return 0;
            }

            case WM_DPICHANGED:
            case WM_DISPLAYCHANGE:
                UpdateMonitorDpi();
                RenderAndPresent();
                return 0;

            case WM_DROPFILES: {
                HDROP hDrop = reinterpret_cast<HDROP>(wParam);
                const UINT cnt = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                size_t added = 0;
                bool overflow=false;
                for (UINT i=0; i<cnt; ++i) {
                    const auto len=DragQueryFileW(hDrop,i,nullptr,0);
                    if (!len || len>32767) continue;
                    std::wstring path(len+1,L'\0');
                    if (DragQueryFileW(hDrop,i,path.data(),len+1)!=len) continue;
                    path.resize(len);
                    const auto status=veyrell::Shelve(m_shelvedFiles,path);
                    if (status==veyrell::ShelfResult::Full) { overflow=true; break; }
                    if (status==veyrell::ShelfResult::Added) ++added;
                }
                DragFinish(hDrop);
                if (added || overflow) {
                    m_activeTab=IslandTab::Shelf;
                    m_shelfScrollOffset=0;
                    if (added) SaveIslandStateToDisk();
                    const bool copied=added && CopyFilesToClipboardHdrop(m_hwnd,m_shelvedFiles);
                    const std::wstring tip = overflow ? L"暂存架已满 · 已保留 16 项，其余未加入"
                        : L"已暂存 " + std::to_wstring(m_shelvedFiles.size()) +
                          (copied ? L" 个文件 · 可按 Ctrl+V 粘贴" : L" 个文件 · 未能复制");
                    TriggerHud(HudKind::ShelfAdded,tip,100,2600);
                    RenderAndPresent();
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                if (!m_trackingLeave) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                    m_trackingLeave = true;
                }
                if (m_lbtnDown && !m_pressedOnActionBtn) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    const int dx = pt.x - m_dragStartCursor.x;
                    const int dy = pt.y - m_dragStartCursor.y;
                    if (!m_dragging && (std::abs(dx) > 10 || std::abs(dy) > 10)) {
                        m_dragging = true;
                    }
                    if (m_dragging) {
                        // BUG-P1-35: 支持跨屏（含左/上负坐标副屏）与贴顶拖拽，使用独立 m_hasCustomPos 标志并按当前监视器边界约束
                        RECT dragMonRc{m_monLeft, m_monTop, m_monRight, m_monBottom};
                        if (HMONITOR curMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
                            MONITORINFO dmi{sizeof(dmi)};
                            if (GetMonitorInfoW(curMon, &dmi)) {
                                dragMonRc = dmi.rcMonitor;
                            }
                        }
                        const int canvasWPx = static_cast<int>(std::ceil(kCanvasWidthDip * m_dpiScale));
                        const int safeHalfW = std::max(120, canvasWPx / 2);
                        m_hasCustomPos = true;
                        m_customCenterX = std::clamp(m_dragStartCenterX + dx,
                                                     static_cast<int>(dragMonRc.left) + safeHalfW,
                                                     std::max(static_cast<int>(dragMonRc.left) + safeHalfW,
                                                              static_cast<int>(dragMonRc.right) - safeHalfW));
                        // UX-20：锚定 Dock 上方时胶囊绘制在 canvas 底部，夹紧上限需扣除 canvasHPx，避免拖出屏幕底缘
                        const int canvasHPx = static_cast<int>(std::ceil(kCanvasHeightDip * m_dpiScale));
                        const int minTop = m_anchorDockTop ? (static_cast<int>(dragMonRc.top) - canvasHPx + 54)
                                                           : static_cast<int>(dragMonRc.top);
                        const int maxTop = m_anchorDockTop ? std::max(minTop, static_cast<int>(dragMonRc.bottom) - canvasHPx + 4)
                                                           : std::max(minTop, static_cast<int>(dragMonRc.bottom) - 80);
                        m_customTopY = std::clamp(m_dragStartTopY + dy, minTop, maxTop);
                        if (dragMonRc.left != m_monLeft || dragMonRc.top != m_monTop ||
                            dragMonRc.right != m_monRight || dragMonRc.bottom != m_monBottom) {
                            UpdateMonitorDpi();
                        }
                        const int finalCanvasWPx = static_cast<int>(std::ceil(kCanvasWidthDip * m_dpiScale));
                        m_winXSpr.Snap(static_cast<float>(m_customCenterX - finalCanvasWPx / 2));
                        m_winYSpr.Snap(static_cast<float>(m_customTopY));
                        RenderAndPresent();
                        return 0;
                    }
                }
                if (!m_pointerInside) {
                    m_pointerInside = true;
                    m_hoverEnterTickMs = GetTickCount64();
                }
                return 0;
            }

            case WM_MOUSEWHEEL: {
                if (!m_expanded && !m_hoverConfirmed && m_msgDropletPending.load()) {
                    {
                        std::lock_guard<std::mutex> lk(m_hudMutex);
                        if (!m_inbox.Count()) break;
                        m_inbox.Rotate(GET_WHEEL_DELTA_WPARAM(wParam) < 0);
                        PresentInboxLocked();
                    }
                    UpdateTargetDimensions();
                    RenderAndPresent();
                    return 0;
                }
                // UX-24：展开态文件暂存架支持滚轮翻看全部最多 16 个暂存文件
                if ((m_expanded || m_hoverConfirmed) && m_activeTab == IslandTab::Shelf &&
                    m_shelvedFiles.size() > 2) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    const int maxOff = std::max(0, static_cast<int>(m_shelvedFiles.size()) - 2);
                    m_shelfScrollOffset = std::clamp(m_shelfScrollOffset + (delta < 0 ? 1 : -1), 0, maxOff);
                    RenderAndPresent();
                    return 0;
                }
                break;
            }

            case WM_MOUSELEAVE:
                m_trackingLeave = false;
                if (m_pointerInside) {
                    m_pointerInside = false;
                    m_hoverLeaveTickMs = GetTickCount64();
                }
                return 0;

            case WM_CAPTURECHANGED:
            case WM_CANCELMODE:
#ifdef MACDOCK_INTERNAL_VERIFY
                if (m_probe) m_probe->captured = false;
#endif
                // BUG-P1-16: 捕获被系统抢占或模式取消时立刻清理按键与拖拽状态，防止 m_lbtnDown 永久卡死粘鼠
                if (m_dragging) {
                    SaveIslandStateToDisk();
                }
                m_lbtnDown = false;
                m_dragging = false;
                m_pressedOnActionBtn = false;
                m_downTarget = kOutside;
                m_downShelf.clear();
                if (msg == WM_CANCELMODE && GetCapture() == hwnd) ReleaseCapture();
                return 0;

            case WM_LBUTTONDOWN: {
                m_alertPress.Down();
                m_lbtnDown = true;
                m_dragging = false;
                m_pressedOnActionBtn = false;
                const float downDipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
                const float downDipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
                m_downTarget = PressTarget(downDipX, downDipY);
                m_pressedOnActionBtn = m_downTarget != kBody;
                m_downShelf.clear();
                if (UsesShelf(m_downTarget)) {
                    m_downShelfOffset = m_shelfScrollOffset;
                    m_downShelf = m_shelvedFiles;
                }
                if ((GetTickCount64() < m_hudExpireMs.load()) &&
                    (static_cast<HudKind>(m_hudKindAtomic.load()) == HudKind::WeChat ||
                     static_cast<HudKind>(m_hudKindAtomic.load()) == HudKind::NewEmail)) {
                    m_pressedOnActionBtn = true;
                }
                // 需求 9 核心修复：按下右侧常驻微信未读水滴时同样锁死防拖拽，杜绝手抖 >10px 触发误拖吞点击！
                if (m_dropletRcDip.right > m_dropletRcDip.left &&
                    downDipX >= m_dropletRcDip.left - 4.0f && downDipX <= m_dropletRcDip.right + 4.0f &&
                    downDipY >= m_dropletRcDip.top - 4.0f && downDipY <= m_dropletRcDip.bottom + 4.0f) {
                    m_pressedOnActionBtn = true;
                }
#ifdef MACDOCK_INTERNAL_VERIFY
                if (m_probe) { m_probe->captured = true; return 0; }
#endif
                GetCursorPos(&m_dragStartCursor);
                const int canvasWPx = static_cast<int>(std::ceil(kCanvasWidthDip * m_dpiScale));
                m_dragStartCenterX = static_cast<int>(std::lround(m_winXSpr.value)) + canvasWPx / 2;
                m_dragStartTopY = static_cast<int>(std::lround(m_winYSpr.value));
                SetCapture(hwnd);
                return 0;
            }

            case WM_LBUTTONUP: {
                bool captured;
#ifdef MACDOCK_INTERNAL_VERIFY
                if (m_probe) {
                    captured = m_probe->captured;
                    m_probe->captured = false;
                    if (((m_expanded || m_hoverConfirmed) && !(m_probe->focusFixture && m_activeTab == IslandTab::Pomodoro)) ||
                        m_mediaTrackDurationSec > 1.0) {
                        m_probe->unexpected = true;
                        return 0;
                    }
                } else
#endif
                    captured = GetCapture() == hwnd;
                const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) / m_dpiScale;
                const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) / m_dpiScale;
                // ReleaseCapture sends WM_CAPTURECHANGED synchronously. Decide
                // whether to commit the press before clearing its identity.
                const int target = m_downTarget;
                const bool validPress = m_lbtnDown && captured && m_alertPress.Matches() &&
                                        PressStillValid(dipX, dipY);
                const bool wasDragging = m_dragging;
#ifdef MACDOCK_INTERNAL_VERIFY
                if (!m_probe)
#endif
                    if (captured) ReleaseCapture();
                m_lbtnDown = false;
                m_dragging = false;
                m_pressedOnActionBtn = false;
                m_downTarget = kOutside;
                m_downShelf.clear();
                if (!validPress || wasDragging) {
                    // ReleaseCapture 触发的 WM_CAPTURECHANGED 已保存位置，不能继续执行点击。
                    return 0;
                }

                const uint64_t now = GetTickCount64();
                if (target == kDroplet) {
                    if (IsMsgDropletAlertActive(now)) {
                        std::wstring dKey, dExe, ticket;
                        HWND dHwnd = nullptr;
                        {
                            std::lock_guard<std::mutex> lk(m_hudMutex);
                            dKey = m_msgDropletAppKey;
                            dExe = (dKey == L"wechat" && m_msgDropletExePath.empty()) ? m_wechatExePath : m_msgDropletExePath;
                            dHwnd = m_msgDropletTargetHwnd;
                        }
                        if (!ClearDropletForApp(dKey, &ticket)) return 0;
                        m_expanded = false;
                        m_hoverConfirmed = false;
                        m_suppressHoverUntilMs = now + 1000;
                        ActivateAppFromIsland(dKey, dHwnd, dExe, ticket);
                    } else {
                        if (!m_shelvedFiles.empty()) m_activeTab = IslandTab::Shelf;
                        else if (m_focus.running) m_activeTab = IslandTab::Pomodoro;
                        else m_activeTab = IslandTab::System;
                        m_expanded = true;
                    }
                    UpdateTargetDimensions();
                    RenderAndPresent();
                    return 0;
                }

                if (target > 0) {
                    HandleButtonClick(target);
                    return 0;
                }

                // UX-24：点击音乐进度条直接按比例跳转播放进度（SMTC TryChangePlaybackPositionAsync）
                if (target == kMediaSeek) {
                    const double ratio = std::clamp(
                        static_cast<double>(dipX - m_mediaTrackRcDip.left) /
                            static_cast<double>(m_mediaTrackRcDip.right - m_mediaTrackRcDip.left),
                        0.0, 1.0);
                    const double targetSec = ratio * m_mediaTrackDurationSec;
                    const int64_t target100ns = static_cast<int64_t>(std::llround(targetSec * 10000000.0));
                    {
                        std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
                        if (!m_lyricBridge->lyricTrackKey.empty()) {
                            m_lyricBridge->media.positionSec = m_lyricBridge->islandTimeline.SyncExternal(
                                m_lyricBridge->lyricTrackKey, m_lyricBridge->media.playing, targetSec,
                                m_mediaTrackDurationSec, std::chrono::steady_clock::now());
                            if (!m_lyricBridge->hostLyricsVisible && !m_lyricBridge->lyricLines.empty()) {
                                universal_lyrics::PickSyncedLyricAt(m_lyricBridge->lyricLines, targetSec + 0.09,
                                                                    m_lyricBridge->media.inlineLyric,
                                                                    m_lyricBridge->media.nextLyric);
                            }
                            m_lyricBridge->mediaUpdated.store(true);
                        }
                    }
                    RenderAndPresent();
                    SeekAsync(target100ns);
                    return 0;
                }

                if (now < m_hudExpireMs.load()) {
                    HudKind hk = HudKind::None;
                    HWND targetHwnd = nullptr;
                    std::wstring hKey, hExe, ticket;
                    {
                        std::lock_guard<std::mutex> lk(m_hudMutex);
                        hk = m_hudKind;
                        targetHwnd = m_hudTargetHwnd;
                        hKey = m_hudAppKey;
                        hExe = (hKey == L"wechat" && m_hudAppExePath.empty()) ? m_wechatExePath : m_hudAppExePath;
                    }
                    if (hk == HudKind::WeChat || hk == HudKind::NewEmail) {
                        if (!ClearDropletForApp(hKey, &ticket)) return 0;
                    } else m_hudExpireMs.store(0);
                    m_expanded = false;
                    m_hoverConfirmed = false;
                    m_hoverEnterTickMs = 0;
                    m_suppressHoverUntilMs = now + 1000;
                    if (hk == HudKind::WeChat || hk == HudKind::NewEmail) {
                        ActivateAppFromIsland(
                            hKey.empty() ? ((hk == HudKind::NewEmail) ? L"mail" : L"wechat") : hKey,
                            targetHwnd, hExe, ticket);
                    }
                } else {
                    m_expanded = !m_expanded;
                    m_hoverConfirmed = false;
                    m_hoverEnterTickMs = 0;
                    if (!m_expanded) m_suppressHoverUntilMs = now + 900;
                }
                UpdateTargetDimensions();
                RenderAndPresent();
                return 0;
            }

            case WM_RBUTTONUP: {
                POINT pt{};
                GetCursorPos(&pt);
                const float x=GET_X_LPARAM(lParam)/m_dpiScale, y=GET_Y_LPARAM(lParam)/m_dpiScale;
                for (const auto& hit : m_hitBtns) {
                    if (m_controlsReady && (hit.id==410 || hit.id==411) && x>=hit.rc.left && x<=hit.rc.right &&
                        y>=hit.rc.top && y<=hit.rc.bottom) {
                        const auto off=std::clamp(m_shelfScrollOffset,0,std::max(0,static_cast<int>(m_shelvedFiles.size())-2));
                        const size_t idx=static_cast<size_t>(off+hit.id-410);
                        if (idx<m_shelvedFiles.size()) ShowShelfMenu(m_shelvedFiles[idx],pt);
                        return 0;
                    }
                }
                ShowNativeRightClickMenu(pt.x, pt.y);
                return 0;
            }

            case WM_TIMER:
                if (wParam == kTimerLowFreqPoll) {
                    LoadConfigFromDisk(false);
                    CheckFullscreenGameOrVideo();
                    EnsureTopmostAboveFinder();
                }
                return 0;

            case WM_CLOSE:
                StopWorkers();
                DestroyWindow(hwnd);
                return 0;

            case WM_DESTROY:
                StopWorkers();
                SaveShutdownStateOnce();
                m_hwnd = nullptr;
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void HandleButtonClick(int id) {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe && id != 501 && id != 201 && id != 202 && id != 203) { m_probe->unexpected = true; return; }
#endif
        switch (id) {
            case 10:
                m_activeTab = IslandTab::Media;
                break;
            case 13:
                m_activeTab = IslandTab::Shelf;
                break;
            case 11:
                m_activeTab = IslandTab::Pomodoro;
                break;
            case 12:
                m_activeTab = IslandTab::System;
                break;
            case 90:
                // 一键切换「⚓ Dock上方」↔「⬆️ 屏幕顶部」（切到 Dock 上方时同步退出贴顶刘海，避免状态拉扯）
                m_anchorDockTop = !m_anchorDockTop;
                if (m_anchorDockTop && m_notchStyle) {
                    m_notchStyle = false;
                    PersistConfigString(L"islandStyle", L"capsule");
                }
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                break;
            case 91:
            case 92:
                // Item 1：灵动岛快捷分屏按钮（因本窗 WS_EX_NOACTIVATE，不抢前台应用焦点，主进程直接对当前前台窗分屏）
                if (HWND hMain = HostWindow(L"MacDockRenderWindow")) {
                    PostMessageW(hMain, kMsgTriggerSplitScreenToMain, (id == 91) ? 1u : 2u, 0);
                }
                m_expanded = false;
                m_hoverConfirmed = false;
                break;
            case 101:
            case 102:
            case 103: {
                const int cmdId = id;
                ControlAsync(cmdId);
                m_forceMediaPoll.store(true, std::memory_order_release);
                break;
            }
            case 104: {
                // 需求 18：灵动岛音乐红心收藏一键联动（零抢焦点后台联动网易云 Ctrl+Alt+L / QQ音乐 Ctrl+Alt+V / UIA 播放栏红心）
                std::wstring curTitle, curArtist, curSource;
                {
                    std::lock_guard<std::mutex> lk(m_lyricBridge->mutex);
                    curTitle = m_lyricBridge->media.title;
                    curArtist = m_lyricBridge->media.artist;
                    curSource = m_lyricBridge->media.sourceApp;
                }
                if (curTitle.empty()) {
                    TriggerHud(HudKind::MusicFavorite, L"🎵 当前暂无正在播放的歌曲", 0, 2000);
                    break;
                }
                m_heartPulseSpr.target = 1.28f;
                const bool prevLiked = IsCurrentTrackLiked(curTitle, curArtist);
                const bool ownsCtrlAltL = m_macdockOwnsCtrlAltL.load(std::memory_order_acquire);
                auto bridge = m_lyricBridge;
                if (!bridge) break;
                std::thread([bridge, curTitle, curArtist, curSource, prevLiked, ownsCtrlAltL]() {
                    ScopedWinRtApartment winrtApt(winrt::apartment_type::multi_threaded);
                    const auto res =
                        music_favorite::TriggerMusicFavoriteToggle(curSource, prevLiked, ownsCtrlAltL);
                    if (bridge->stop.load(std::memory_order_acquire)) return;
                    SharedLyricBridge::PendingFavoriteResult out;
                    if (res.status == music_favorite::FavoriteTriggerStatus::TriggeredViaGlobalHotkey ||
                        res.status == music_favorite::FavoriteTriggerStatus::TriggeredViaUiaControl) {
                        const bool nowLiked = res.knownLikedState ? res.isNowLiked : !prevLiked;
                        out.updateLiked = true;
                        out.title = curTitle;
                        out.artist = curArtist;
                        out.nowLiked = nowLiked;
                        out.tip = (nowLiked ? L"❤️ 已喜欢 · " : L"🤍 已取消喜欢 · ") + curTitle;
                        out.durationMs = 2100;
                    } else if (res.player == music_favorite::MusicPlayerKind::NetEaseCloudMusic) {
                        out.tip = L"💡 请在网易云设置开启「全局快捷键」(Ctrl+Alt+L) 或保留主窗最小化";
                        out.durationMs = 3000;
                    } else if (res.player == music_favorite::MusicPlayerKind::QQMusic) {
                        out.tip = L"💡 请在 QQ 音乐设置开启「全局热键」(Ctrl+Alt+V) 或保留主窗最小化";
                        out.durationMs = 3000;
                    } else {
                        out.tip = L"💡 请将音乐播放器保持窗口最小化（勿彻底隐藏）以支持后台红心";
                        out.durationMs = 2800;
                    }
                    {
                        std::lock_guard<std::mutex> lk(bridge->favMutex);
                        bridge->pendingFavorites.push_back(std::move(out));
                    }
                    bridge->mediaUpdated.store(true);
                    if (HWND hw = bridge->hwnd.load(); hw && !bridge->stop.load(std::memory_order_acquire)) {
                        PostMessageW(hw, kMsgLyricUpdated, 0, 0);
                    }
                }).detach();
                break;
            }
            case 501: {
                // 点击来消息 / 新邮件「查看 ↗」胶囊：立即收起提醒与右侧圆形图标，精准唤醒目标软件！
                HWND targetHwnd = nullptr;
                std::wstring hKey, hExe, ticket;
                {
                    std::lock_guard<std::mutex> lk(m_hudMutex);
                    targetHwnd = m_hudTargetHwnd;
                    hKey = m_hudAppKey;
                    hExe = (hKey == L"wechat" && m_hudAppExePath.empty()) ? m_wechatExePath : m_hudAppExePath;
                }
                if (!ClearDropletForApp(hKey, &ticket)) break;
                m_expanded = false;
                m_hoverConfirmed = false;
                m_hoverEnterTickMs = 0;
                m_suppressHoverUntilMs = GetTickCount64() + 1000;
                ActivateAppFromIsland(hKey.empty() ? L"wechat" : hKey, targetHwnd, hExe, ticket);
                break;
            }
            case 201: {
                const auto now=GetTickCount64();
                if (!FinishFocusIfDue(now)) m_focus.Toggle(now);
                break;
            }
            case 202:
                m_focus.Reset();
                break;
            case 203: {
                const auto now=GetTickCount64();
                if (!FinishFocusIfDue(now) && !m_focus.AddMinute(now))
                    TriggerHud(HudKind::ShelfAdded,L"计时最长为 180 分钟",100,1500);
                break;
            }
            case 301:
                ResetCustomPosition();
                UpdateMonitorDpi();
                SaveIslandStateToDisk();
                break;
            case 302:
                PersistEnabledToConfig(false);
                StopWorkers();
                PostQuitMessage(0);
                return;
            case 303:
                SetCompactMode(static_cast<CompactMode>((static_cast<int>(GetCompactMode()) + 1) % 4));
                SaveIslandStateToDisk();
                break;
            case 401:
                if (CopyFilesToClipboardHdrop(m_hwnd, m_shelvedFiles)) {
                    TriggerHud(HudKind::ShelfAdded, L"📋 已复制全部暂存文件 · 可在任意窗口 Ctrl+V 粘贴", 100, 2200);
                }
                break;
            case 402:
                m_shelvedFiles.clear();
                m_shelfScrollOffset = 0;
                SaveIslandStateToDisk();
                break;
            case 403:
                ShellExecuteW(nullptr, L"open", L"shell:Downloads", nullptr, nullptr, SW_SHOWNORMAL);
                break;
            case 410:
            case 411: {
                const int maxOff = std::max(0, static_cast<int>(m_shelvedFiles.size()) - 2);
                const size_t idx = static_cast<size_t>(std::clamp(m_shelfScrollOffset, 0, maxOff)) +
                                   static_cast<size_t>(id - 410);
                if (idx < m_shelvedFiles.size()) {
                    const bool copied=CopyFilesToClipboardHdrop(m_hwnd, {m_shelvedFiles[idx]});
                    TriggerHud(HudKind::ShelfAdded, copied ? L"文件已复制 · Ctrl+V 粘贴" : L"未能复制文件", 100, 1800);
                }
                break;
            }
        }
        UpdateTargetDimensions();
        RenderAndPresent();
    }

    static std::wstring BuildLikedTrackKey(const std::wstring& title, const std::wstring& artist) {
        const std::wstring t = universal_lyrics::ToLowerCopy(universal_lyrics::TrimCopy(title));
        const std::wstring a = universal_lyrics::ToLowerCopy(universal_lyrics::TrimCopy(artist));
        return t.empty() ? L"" : (t + L"|" + a);
    }

    bool IsCurrentTrackLiked(const std::wstring& title, const std::wstring& artist) const {
        const std::wstring k = BuildLikedTrackKey(title, artist);
        if (k.empty()) return false;
        std::lock_guard<std::mutex> lk(m_likedMutex);
        return m_likedTracks.find(k) != m_likedTracks.end();
    }

    void SetCurrentTrackLiked(const std::wstring& title, const std::wstring& artist, bool liked) {
        const std::wstring k = BuildLikedTrackKey(title, artist);
        if (k.empty()) return;
        std::lock_guard<std::mutex> lk(m_likedMutex);
        if (liked) {
            if (m_likedTracks.insert(k).second) {
                m_likedTracksOrder.push_back(k);
                while (m_likedTracksOrder.size() > 400) {
                    m_likedTracks.erase(m_likedTracksOrder.front());
                    m_likedTracksOrder.erase(m_likedTracksOrder.begin());
                }
            }
        } else {
            m_likedTracks.erase(k);
            m_likedTracksOrder.erase(
                std::remove(m_likedTracksOrder.begin(), m_likedTracksOrder.end(), k),
                m_likedTracksOrder.end());
        }
    }

    void ActivateAppFromIsland(const std::wstring& appKey, HWND preferredHwnd, const std::wstring& exePathFallback,
                               const std::wstring& ticket) {
        namespace na = notification_activation;
        auto source = na::Source(exePathFallback);
#ifdef MACDOCK_INTERNAL_VERIFY
        if (m_probe) {
            if (preferredHwnd) m_probe->unexpected = true;
            ++m_probe->requests;
            m_probe->key = appKey;
            m_probe->ticket = ticket;
            m_probe->route = na::ChooseRoute(appKey, source, false);
            m_probe->source = std::move(source);
            return;  // no Shell, desktop, pipe, notification or application operation
        }
#endif
        const bool matched = source.kind == na::Kind::Executable && na::MatchesWindow(preferredHwnd, source.value);
        auto route = na::ChooseRoute(appKey, source, matched);
        if (route == na::Route::Relay) {
            // A host ticket with no independently verified window must not become a local launch.
            if (!ticket.empty()) {
                if (!SendHostPipeFrame(island_ipc::BuildConfigSetStrFrame(L"wakeTrayApp", ticket))) {
                    TriggerHud(HudKind::ShelfAdded, L"通知操作未送达，请从应用打开", 0, 3000);
                }
                return;
            }
            route = na::IsMessenger(appKey) ? na::Route::Messenger : na::Route::Direct;
        }
        if (route == na::Route::Direct) {
            na::OpenAsync(m_hwnd, std::move(source));
            return;
        }
        ActivateMessagingAppSafely(m_hwnd, appKey, matched ? preferredHwnd : nullptr,
                                     source.kind == na::Kind::Executable ? source.value : L"");
    }

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    island_ipc::ManagedLaunch m_managed{};
    HANDLE m_stopEvent = nullptr;
    HANDLE m_highResTimer = nullptr;
    LARGE_INTEGER m_qpcFreq{};
    LARGE_INTEGER m_lastFrameQpc{};

    winrt::com_ptr<ID2D1Factory> m_d2dFactory;
    winrt::com_ptr<ID2D1DCRenderTarget> m_dcTarget;
    winrt::com_ptr<IDWriteFactory> m_dwrite;
    winrt::com_ptr<IWICImagingFactory> m_wic;
    winrt::com_ptr<IDWriteTextFormat> m_fmtTitle;
    winrt::com_ptr<IDWriteTextFormat> m_fmtSub;
    winrt::com_ptr<IDWriteTextFormat> m_fmtBigTimer;
    winrt::com_ptr<IDWriteTextFormat> m_fmtTab;
    winrt::com_ptr<ID2D1Bitmap> m_coverGpuBmp;
    std::unordered_map<std::wstring, winrt::com_ptr<ID2D1Bitmap>> m_dropletIconCache;

    HDC m_memDc = nullptr;
    HBITMAP m_dib = nullptr;
    HGDIOBJ m_oldBmp = nullptr;
    uint32_t* m_dibPixels = nullptr;
    int m_dibW = 0;
    int m_dibH = 0;

    int m_monLeft = 0;
    int m_monTop = 0;
    int m_monRight = 1920;
    int m_monBottom = 1080;
    float m_dpiScale = 1.0f;

    bool m_anchorDockTop = false;
    bool m_hasCustomPos = false;
    int m_customCenterX = -1;
    int m_customTopY = -1;
    bool m_lbtnDown = false;
    bool m_dragging = false;
    bool m_pressedOnActionBtn = false;
    bool m_controlsReady = false;
    int m_downTarget = kOutside;
    int m_downShelfOffset = 0;
    std::vector<std::wstring> m_downShelf;
    float m_cursorDipX = -100.0f;
    float m_cursorDipY = -100.0f;
    uint64_t m_suppressHoverUntilMs = 0;
    uint64_t m_lastSteadyPresentMs = 0;
    HWND m_lastCheckedFgHwnd = nullptr;
    uint64_t m_lastFgCheckMs = 0;
    POINT m_dragStartCursor{};
    int m_dragStartCenterX = 0;
    int m_dragStartTopY = 0;

    bool m_trackingLeave = false;
    bool m_pointerInside = false;
    bool m_hoverConfirmed = false;
    uint64_t m_hoverEnterTickMs = 0;
    uint64_t m_hoverLeaveTickMs = 0;
    uint64_t m_outsideSinceMs = 0;
    uint64_t m_expandGraceUntilMs = 0;
    bool m_inContextMenu = false;
    bool m_expanded = false;
    bool m_notchStyle = false;
    std::atomic<int> m_compactMode{static_cast<int>(CompactMode::TimeCpu)};
    bool m_autoCollapse = true;
    bool m_autoLineMode = true;
    bool m_clickOnlyExpand = false;  // 保留用户已保存的仅点击展开偏好。
    bool m_inGameOrFullscreen = false;
    island_ipc::HostFullscreen m_hostMode;
    uint64_t m_idleSinceMs = 0;
    std::atomic<bool> m_wechatAlertEnabled{true};
    bool m_gameModeAutoDetect = true;
    std::vector<std::wstring> m_customGameApps;
    std::atomic<bool> m_fullscreenHidden{false};
    std::atomic<bool> m_pendingCollapseForAlert{false};
    uint64_t m_lastConfigWriteTime = 0;

    Spring1D m_widthSpr;
    Spring1D m_heightSpr;
    Spring1D m_expandSpr;
    Spring1D m_dropletSpr;
    Spring1D m_lineSpr;
    Spring1D m_heartPulseSpr{1.0f, 0.0f, 1.0f};
    Spring1D m_winXSpr;
    Spring1D m_winYSpr;
    D2D1_RECT_F m_pillRcDip{};
    D2D1_RECT_F m_dropletRcDip{};
    D2D1_RECT_F m_mediaTrackRcDip{};
    double m_mediaTrackDurationSec = 0.0;
    float m_lyricScrollPhase = 0.0f;

    IslandTab m_activeTab = IslandTab::Media;
    std::vector<HitBtn> m_hitBtns;
    std::vector<std::wstring> m_shelvedFiles;
    int m_shelfScrollOffset = 0;

    veyrell::FocusTimer m_focus;

    std::atomic<bool> m_workerStop{false};
    std::shared_ptr<media_stop::Event> m_mediaStop=std::make_shared<media_stop::Event>();
    std::thread m_mediaThread;
    std::shared_ptr<SharedLyricBridge> m_lyricBridge = std::make_shared<SharedLyricBridge>();
    std::atomic<bool> m_mediaPlaying{false};
    std::atomic<float> m_audioPeak{0.0f};
    std::atomic<uint64_t> m_musicAudioHoldUntilMs{0};
    int m_lastVolPct = -1;
    bool m_lastMuted = false;

    std::atomic<int> m_cpuPct{8};
    std::atomic<int> m_ramPct{45};
    std::atomic<int> m_batPct{100};
    std::atomic<bool> m_batCharging{true};
    std::atomic<bool> m_metricsDirty{false};
    int m_lastMetricMinute = -1;
    bool m_hasPrevChargeState = false;
    uint64_t m_prevIdleCpu = 0;
    uint64_t m_prevTotalCpu = 0;

    std::mutex m_aiMutex;
    std::wstring m_activeAiName;
    std::wstring m_allActiveAiNames;
    int m_configuredAiCount = 0;
    std::wstring m_configuredAiNames;
    std::atomic<bool> m_hasActiveAi{false};

    struct ImAudioState {
        bool wasActive = false;
        int activeTicks = 0;
        uint64_t lastFireMs = 0;
        uint64_t silentSinceMs = 0;
        uint64_t activeStartMs = 0;
        uint64_t longAudioCooldownUntilMs = 0;
    };
    std::unordered_map<std::wstring, ImAudioState> m_imAudioStates;

    island_inbox::Inbox m_inbox;
    bool m_dnd = false, m_quiet = false;
    int m_quietStart = 1320, m_quietEnd = 480;
    std::vector<std::wstring> m_muted;
    notification_activation::AlertPress m_alertPress;
    std::mutex m_hudMutex;
    HudKind m_hudKind = HudKind::None;
    std::atomic<int> m_hudKindAtomic{0};
    std::wstring m_hudText;
    std::wstring m_hudAppKey;
    std::wstring m_hudAppExePath;
    int m_hudPct = 0;
    HWND m_hudTargetHwnd = nullptr;
    std::wstring m_wechatExePath;

    std::wstring m_msgDropletAppKey;
    std::wstring m_msgDropletAppName;
    std::wstring m_msgDropletExePath;
    HWND m_msgDropletTargetHwnd = nullptr;
    std::atomic<bool> m_msgDropletPending{false};
    std::atomic<uint64_t> m_msgDropletExpireMs{0};

    std::mutex m_liveEventMutex;
    int64_t m_lastWeChatArrivalFt = 0;
    uint64_t m_prevWeChatHoverSig = 0;
    bool m_wechatHoverBaselineReady = false;
    std::atomic<uint64_t> m_lastConsumedLiveEventSeq{0};
    std::unordered_map<uintptr_t, int> m_lastWeChatWinUnread;
    std::atomic<uint64_t> m_lastAlertTriggerMs{0};
    std::atomic<uint64_t> m_hudExpireMs{0};
    mutable island_state::Document m_stateDocument;
    bool m_shutdownStateSaved = false;
    bool m_useAppleFont = true;
    std::thread m_pipeThread;
    island_ipc::ClientWriter m_pipeWriter;
    std::atomic<uint64_t> m_lastHostMediaMs{0};
    std::atomic<uint32_t> m_lastHostArtRev{0};
    std::atomic<bool> m_forceMediaPoll{false};
    std::atomic<bool> m_macdockOwnsCtrlAltL{false};
    bool m_screenshotPassThrough = false;
    mutable std::mutex m_likedMutex;
    std::unordered_set<std::wstring> m_likedTracks;
    std::vector<std::wstring> m_likedTracksOrder;
    island_inbox::PendingFrames m_pipeActions;
};

#ifdef MACDOCK_INTERNAL_VERIFY
#include "../../tests/IslandClientProbe.inl"
#endif

void PruneOldIslandCrashDumps(const std::wstring& crashDir, size_t maxKeep = 5) {
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW((crashDir + L"\\island_crash_*.dmp").c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    struct DmpItem {
        std::wstring path;
        uint64_t ft = 0;
    };
    std::vector<DmpItem> files;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const uint64_t ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                            fd.ftLastWriteTime.dwLowDateTime;
        files.push_back({crashDir + L"\\" + fd.cFileName, ft});
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
    if (files.size() <= maxKeep) return;
    std::sort(files.begin(), files.end(), [](const DmpItem& a, const DmpItem& b) { return a.ft > b.ft; });
    for (size_t i = maxKeep; i < files.size(); ++i) {
        DeleteFileW(files[i].path.c_str());
    }
}

LONG WINAPI IslandCrashFilter(EXCEPTION_POINTERS* ep) {
    struct IslandMinidumpExcParam {
        DWORD threadId;
        EXCEPTION_POINTERS* exceptionPointers;
        BOOL clientPointers;
    };
    using MiniDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, DWORD, const IslandMinidumpExcParam*, const void*, const void*);
    std::wstring crashDir;
    wchar_t overrideDir[MAX_PATH * 2]{};
    const DWORD ovLen = GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", overrideDir, ARRAYSIZE(overrideDir));
    if (ovLen > 0 && ovLen < ARRAYSIZE(overrideDir)) {
        crashDir = std::wstring(overrideDir, ovLen) + L"\\crashes";
    } else {
        PWSTR localRaw = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localRaw)) && localRaw) {
            crashDir = std::wstring(localRaw) + L"\\MacDock\\crashes";
        }
        if (localRaw) CoTaskMemFree(localRaw);
    }
    if (crashDir.empty()) return EXCEPTION_CONTINUE_SEARCH;

    SHCreateDirectoryExW(nullptr, crashDir.c_str(), nullptr);
    PruneOldIslandCrashDumps(crashDir, 5);
    HMODULE hDbg = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!hDbg) return EXCEPTION_CONTINUE_SEARCH;
    auto pWrite = reinterpret_cast<MiniDumpFn>(GetProcAddress(hDbg, "MiniDumpWriteDump"));
    if (pWrite) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t dmpPath[1024]{};
        _snwprintf_s(dmpPath, ARRAYSIZE(dmpPath), _TRUNCATE,
                     L"%s\\island_crash_%04u%02u%02u_%02u%02u%02u.dmp",
                     crashDir.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        HANDLE hFile = CreateFileW(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            IslandMinidumpExcParam mdei{GetCurrentThreadId(), ep, FALSE};
            pWrite(GetCurrentProcess(), GetCurrentProcessId(), hFile, 0x00001040u, ep ? &mdei : nullptr, nullptr, nullptr);
            CloseHandle(hFile);
        }
    }
    FreeLibrary(hDbg);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    // 进程级 CWE-427 DLL 劫持防护：仅信任 System32 解析隐式/显式系统 DLL
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (cmdLine && wcsstr(cmdLine, L"--macdock-island-offline-verify") != nullptr) {
#ifdef MACDOCK_INTERNAL_VERIFY
        if (wcscmp(cmdLine, L"--macdock-island-offline-verify") == 0) {
            fixture_boundary::Seal();
            return VerifyIslandOffline(hInst);
        }
#endif
        return ERROR_INVALID_PARAMETER;
    }
#ifdef MACDOCK_INTERNAL_VERIFY
    // An offline diagnostic binary is never an alternative entry point to
    // the real desktop. Even a malformed or missing switch must fail closed.
    return ERROR_INVALID_PARAMETER;
#else
    // A fixture must never fall back to production when the switch is missing or misspelled.
    if (GetEnvironmentVariableW(L"MACDOCK_ISOLATED_FIXTURE", nullptr, 0)) return ERROR_ACCESS_DENIED;
    SetUnhandledExceptionFilter(&IslandCrashFilter);
    session_shutdown::Configure(session_shutdown::kIsland);
    const std::wstring_view command = cmdLine ? cmdLine : L"";
    island_ipc::ManagedLaunch managed;
    island_ipc::NativeHandle owner, stop;
    if (command.starts_with(island_ipc::ManagedLaunch::kPrefix)) {
        if (!island_ipc::ManagedLaunch::Parse(command, managed)) return ERROR_INVALID_PARAMETER;
        DWORD flags = 0;
        for (const auto handle : {managed.parent, managed.stop}) {
            if (!GetHandleInformation(handle, &flags) || !(flags & HANDLE_FLAG_INHERIT) ||
                !SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0)) return ERROR_INVALID_HANDLE;
        }
        owner.reset(managed.parent);
        stop.reset(managed.stop);
        if (!managed.Active()) return 0;
    } else if (command == L"--stop") {
        const HWND existing = MatchingManualIsland();
        if (existing) PostMessageW(existing, WM_CLOSE, 0, 0);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const auto mutexName = island_ipc::ResolveMutexName();
    island_ipc::NativeHandle mutex(CreateMutexW(nullptr, TRUE, mutexName.c_str()));
    if (!mutex) return ERROR_OPEN_FAILED;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!managed.parent) {
            if (HWND existing = MatchingManualIsland()) {
                if (command == L"--anchor-dock") PostMessageW(existing, kMsgSwitchAnchor, 1, 0);
                else if (command == L"--anchor-top") PostMessageW(existing, kMsgSwitchAnchor, 0, 0);
                else PostMessageW(existing, kMsgToggleExpand, 0, 0);
            }
            return 0;
        }
        // A previous host may be exiting. Do not toggle or kill the existing
        // instance. Only proceed after receiving mutex ownership ourselves.
        HANDLE handles[] = {managed.stop, managed.parent, mutex.get()};
        const auto ready = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 1200);
        if ((ready != WAIT_OBJECT_0 + 2 && ready != WAIT_ABANDONED_0 + 2) || !managed.Active()) return 0;
    }

    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int code = 0;
    {
        StandaloneIslandApp app;
        if (app.Initialize(hInst, managed)) {
            code = app.RunMessageLoop();
        }
    }

    if (SUCCEEDED(hr)) CoUninitialize();
    ReleaseMutex(mutex.get());
    return code;
#endif
}
