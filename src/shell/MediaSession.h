#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "shell/IconExtractor.h"
#include "shell/MediaStop.h"
#include "shell/UniversalLyricsEngine.h"

struct LyricLine {
    double timeSec = 0.0;
    std::wstring text;
};

struct MediaSnapshot {
    bool hasSession = false;
    bool playing = false;
    std::wstring title;
    std::wstring artist;
    std::wstring sourceApp;
    std::wstring rawAppId;
    IconBitmap albumArt;
    uint32_t artRevision = 0;

    double positionSec = 0.0;
    double durationSec = 0.0;
    std::wstring currentLyric;
    std::wstring nextLyric;
    bool hasSyncedLyrics = false;
    bool lyricsLoading = false;
    bool lyricsChecked = false;
};

// 异步封装 Windows SMTC + 网易云音乐/全球双引擎实时 LRC 同步歌词检索 + 关联音乐软件唤起。
class MediaSession {
public:
    MediaSession();
#ifdef MACDOCK_INTERNAL_VERIFY
    // Construct without a provider. This must happen before the owner runs
    // any setup code: even one normal media worker can enumerate sessions.
    struct OfflineOnly {};
    explicit MediaSession(OfflineOnly) noexcept {}
    bool IsOffline() const noexcept { return !m_state && !m_workerThread.joinable(); }
    static unsigned DefaultStarts() noexcept { return s_defaultStarts.load(); }
#endif
    ~MediaSession();

    void RequestRefresh(bool forceImmediate = false);
    MediaSnapshot Snapshot() const;

    void TogglePlayPause();
    void NextTrack();
    void PrevTrack();

    // 唤起或启动用户配置的音乐软件（若未配置则自动识别当前播放源或本机网易云/QQ音乐/酷狗/Spotify）。
    bool ActivateOrLaunchPlayer(const std::wstring& preferredPath) const;
    static std::wstring DetectInstalledMusicPlayerName(const std::wstring& preferredPath);

    // 纯函数解析 LRC 格式歌词（便于单元测试）。
    static std::vector<LyricLine> ParseLrc(const std::wstring& lrcText);
    static void PickLyricAt(const std::vector<LyricLine>& lines, double posSec, std::wstring& outCurrent,
                            std::wstring& outNext);

private:
    enum class MediaControlCmd : uint8_t {
        TogglePlayPause,
        NextTrack,
        PrevTrack,
    };

    struct WakeEventHolder {
        std::mutex mu;
        HANDLE handle = nullptr;
        WakeEventHolder() : handle(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
        ~WakeEventHolder() {
            std::lock_guard<std::mutex> lk(mu);
            if (handle) {
                CloseHandle(handle);
                handle = nullptr;
            }
        }
        void Signal() {
            std::lock_guard<std::mutex> lk(mu);
            if (handle) SetEvent(handle);
        }
        HANDLE RawHandle() {
            std::lock_guard<std::mutex> lk(mu);
            return handle;
        }
    };

    struct SharedState {
        mutable std::mutex mutex;
        MediaSnapshot snapshot;
        std::wstring lastTrackKey;
        uint64_t trackRevision = 0;
        std::wstring fetchedTrackKey;
        std::wstring liveDesktopLyric;
        std::vector<LyricLine> lyrics;
        universal_lyrics::AdaptiveTimelineTracker timelineTracker;
        std::mutex cmdMutex;
        std::deque<MediaControlCmd> pendingCmds;
        std::atomic<bool> fetchingLyrics{false};
        std::atomic<bool> shuttingDown{false};
        media_stop::Event stop;
        std::atomic<bool> forceRefresh{false};
        std::atomic<bool> smtcSessionsDirty{true};
        std::atomic<bool> smtcPropsDirty{true};
        std::atomic<bool> smtcPlaybackDirty{true};
        std::atomic<uint64_t> lastPropsEventTickMs{0};
        std::atomic<uint64_t> lastWakeRequestMs{0};
        std::atomic<uint64_t> lastEventWakeMs{0};
        double fallbackLyricsDurationSec = 0.0;
        std::shared_ptr<WakeEventHolder> wake;
    };

    static void PersistentWorkerMain(const std::shared_ptr<SharedState>& state);
    static void FetchLyricsWorker(const std::shared_ptr<SharedState>& state, std::wstring trackKey,
                                  std::wstring title, std::wstring artist, std::wstring sourceApp,
                                  double durationSec, uint64_t trackRevision);

#ifdef MACDOCK_INTERNAL_VERIFY
    inline static std::atomic<unsigned> s_defaultStarts{0};
#endif
    std::shared_ptr<SharedState> m_state;
    std::thread m_workerThread;
};
