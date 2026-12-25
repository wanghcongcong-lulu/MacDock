#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include "core/FixtureBoundary.h"
#include <shlobj.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "winhttp.lib")

namespace universal_lyrics {

struct SyncedLyricLine {
    double timeSec = 0.0;
    std::wstring text;
};

struct WindowTrackFallback {
    bool found = false;
    std::wstring title;
    std::wstring artist;
    std::wstring sourceApp;
    std::wstring rawExePath;
    std::wstring desktopLyricLine;
};

inline std::wstring ToLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) ch = static_cast<wchar_t>(std::towlower(ch));
    return out;
}

inline std::wstring TrimCopy(const std::wstring& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n' || s[b] == 0x3000)) {
        ++b;
    }
    size_t e = s.size();
    while (e > b &&
           (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n' || s[e - 1] == 0x3000)) {
        --e;
    }
    return s.substr(b, e - b);
}

inline std::wstring Utf8ToWideStr(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (len <= 0) {
        cp = CP_UTF8;
        flags = 0;
        len = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
    }
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::string WideToUtf8Str(const std::wstring& w) {
    if (w.empty()) return {};
    const int len =
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::string Base64DecodeBytes(const std::string& b64) {
    if (b64.empty()) return {};
    DWORD outLen = 0;
    if (!CryptStringToBinaryA(b64.data(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &outLen,
                              nullptr, nullptr) ||
        outLen == 0) {
        return {};
    }
    std::string out(outLen, '\0');
    if (!CryptStringToBinaryA(b64.data(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64,
                              reinterpret_cast<BYTE*>(out.data()), &outLen, nullptr, nullptr)) {
        return {};
    }
    out.resize(outLen);
    return out;
}

inline std::wstring UnescapeHtmlEntities(const std::wstring& s) {
    if (s.find(L'&') == std::wstring::npos) return s;
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s.compare(i, 6, L"&apos;") == 0 || s.compare(i, 5, L"&#39;") == 0 || s.compare(i, 6, L"&#039;") == 0) {
            out.push_back(L'\'');
            i += (s[i + 2] == L'3') ? 5 : 6;
        } else if (s.compare(i, 6, L"&quot;") == 0 || s.compare(i, 5, L"&#34;") == 0) {
            out.push_back(L'"');
            i += (s[i + 1] == L'#') ? 5 : 6;
        } else if (s.compare(i, 5, L"&amp;") == 0 || s.compare(i, 5, L"&#38;") == 0) {
            out.push_back(L'&');
            i += 5;
        } else if (s.compare(i, 4, L"&lt;") == 0) {
            out.push_back(L'<');
            i += 4;
        } else if (s.compare(i, 4, L"&gt;") == 0) {
            out.push_back(L'>');
            i += 4;
        } else if (s.compare(i, 6, L"&nbsp;") == 0) {
            out.push_back(L' ');
            i += 6;
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

inline std::wstring UrlEncodeWide(const std::wstring& s) {
    const std::string utf8 = WideToUtf8Str(s);
    std::wstring out;
    out.reserve(utf8.size() * 3);
    constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else {
            out.push_back(L'%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

// ----------------------------------------------------------------------------
// 1. 播放器身份识别与 SMTC 多会话智能优选（防止被暂停的浏览器视频劫持）
// ----------------------------------------------------------------------------
inline std::wstring FriendlyPlayerName(const std::wstring& rawAppIdOrPath) {
    if (rawAppIdOrPath.empty()) return L"音乐";
    const std::wstring low = ToLowerCopy(rawAppIdOrPath);
    if (low.find(L"cloudmusic") != std::wstring::npos || low.find(L"netease") != std::wstring::npos) {
        return L"网易云音乐";
    }
    if (low.find(L"qqmusic") != std::wstring::npos) return L"QQ音乐";
    if (low.find(L"kugou") != std::wstring::npos) return L"酷狗音乐";
    if (low.find(L"kwmusic") != std::wstring::npos || low.find(L"kuwo") != std::wstring::npos) return L"酷我音乐";
    if (low.find(L"sodamusic") != std::wstring::npos || low.find(L"qishui") != std::wstring::npos) return L"汽水音乐";
    if (low.find(L"lx-music") != std::wstring::npos || low.find(L"lxmusic") != std::wstring::npos) return L"洛雪音乐";
    if (low.find(L"yesplaymusic") != std::wstring::npos) return L"YesPlayMusic";
    if (low.find(L"spotify") != std::wstring::npos) return L"Spotify";
    if (low.find(L"applemusic") != std::wstring::npos || low.find(L"appleinc.applemusic") != std::wstring::npos ||
        low.find(L"amplibraryagent") != std::wstring::npos || low.find(L"itunes") != std::wstring::npos) {
        return L"Apple Music";
    }
    if (low.find(L"foobar2000") != std::wstring::npos) return L"Foobar2000";
    if (low.find(L"musicbee") != std::wstring::npos) return L"MusicBee";
    if (low.find(L"aimp") != std::wstring::npos) return L"AIMP";
    if (low.find(L"potplayer") != std::wstring::npos) return L"PotPlayer";
    if (low.find(L"cider") != std::wstring::npos) return L"Cider";
    if (low.find(L"listen1") != std::wstring::npos) return L"Listen 1";
    if (low.find(L"saltplayer") != std::wstring::npos) return L"椒盐音乐";

    const size_t slash = rawAppIdOrPath.find_last_of(L"\\/");
    std::wstring name = (slash == std::wstring::npos) ? rawAppIdOrPath : rawAppIdOrPath.substr(slash + 1);
    const size_t excl = name.find(L'!');
    if (excl != std::wstring::npos) name = name.substr(0, excl);
    const size_t dot = ToLowerCopy(name).rfind(L".exe");
    if (dot != std::wstring::npos && dot + 4 == name.size()) name = name.substr(0, dot);
    return name.empty() ? L"音乐" : name;
}

inline std::wstring ExtractAppLeafTokenLower(const std::wstring& appIdOrPath) {
    std::wstring low = ToLowerCopy(appIdOrPath);
    if (low.empty()) return low;
    // 对完整文件路径只取最后一层文件名（避免父目录如 "WeChat Files" / "Chrome" 触发黑名单误杀第三方音乐软件！）
    if (low.find(L":\\") != std::wstring::npos || low.find(L":/") != std::wstring::npos ||
        low.rfind(L"\\\\", 0) == 0) {
        const size_t slash = low.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1 < low.size()) {
            low = low.substr(slash + 1);
        }
    }
    return low;
}

inline bool IsExcludedNonMusicApp(const std::wstring& appIdOrPath) {
    const std::wstring low = ExtractAppLeafTokenLower(appIdOrPath);
    if (low.empty()) return true;
    // 专业音乐软件特例：Plexamp 含 "plex"，优先放行，绝不被 plex 视频服务器黑名单误杀
    if (low.find(L"plexamp") != std::wstring::npos) return false;
    static const wchar_t* kExcludedNonMusic[] = {
        L"wallpaper32", L"wallpaper64", L"lively",    L"douyin",     L"tiktok",     L"weixin",
        L"wechat",      L"wechatappex", L"bilibili",  L"msedge",     L"chrome",     L"firefox",
        L"brave",       L"opera",       L"vivaldi",   L"quark",      L"360se",      L"360chrome",
        L"qqbrowser",   L"qiyi",        L"qqlive",    L"youku",      L"mgtv",       L"jianying",
        L"vlc",         L"mpv",         L"kodi",      L"obs64",      L"obs32",      L"plex.exe",
        L"plexmediaserver", L"potplayer", L"wmplayer", L"movies",    L"zunevideo",  L"discord",
        L"telegram",    L"dingtalk",    L"feishu",    L"lark",       L"tim.exe",    L"qq.exe",
        L"tencent.qq!", L"tencent.qq_",
    };
    for (const wchar_t* ex : kExcludedNonMusic) {
        if (low.find(ex) != std::wstring::npos) return true;
    }
    return false;
}

inline bool IsDedicatedMusicApp(const std::wstring& appIdOrPath) {
    const std::wstring low = ExtractAppLeafTokenLower(appIdOrPath);
    if (low.empty()) return false;
    if (IsExcludedNonMusicApp(low)) return false;

    // 专业音乐软件全量白名单（覆盖中英文名、真实 AUMID、开源/第三方音乐客户端）
    static const wchar_t* kDedicatedMusic[] = {
        L"cloudmusic",   L"netease",      L"qqmusic",       L"kugou",         L"kgmusic",
        L"kgconcept",    L"kwmusic",      L"kuwomusic",     L"kwplayer",      L"kuwo",
        L"sodamusic",    L"soda.exe",     L"com.luna.music", L"bytedance.luna", L"qishui",
        L"lx-music",     L"lxmusic",      L"cn.toside.music", L"spotify",     L"applemusic",
        L"appleinc.applemusic", L"amplibraryagent", L"itunes", L"foobar2000", L"musicbee",
        L"aimp",         L"yesplay",      L"cider",         L"listen1",       L"dopamine",
        L"saltplayer",   L"zyplayer",     L"music.ui",      L"zunemusic",     L"groovemusic",
        L"microsoft.media.player", L"migumusic", L"migu",   L"tidal",         L"deezer",
        L"amazonmusic",  L"amazon music", L"roon",          L"audirvana",     L"hiby",
        L"bodian",       L"qianqian",     L"ytmusic",       L"youtube-music", L"feeluown",
        L"moekoe",       L"alger",        L"musicfree",     L"splayer",       L"imsyy.splayer",
        L"orpheus",      L"betterncm",    L"spotube",       L"harmonoid",     L"strawberry",
        L"clementine",   L"winamp",       L"mediamonkey",   L"streammusic",   L"feishin",
        L"musicfox",     L"plexamp",      L"sonixd",        L"navidrome",     L"nplayer",
        L"neteasecloud", L"网易云",       L"qq音乐",        L"酷狗",          L"酷我",
        L"汽水音乐",     L"洛雪",         L"落雪",          L"波点音乐",      L"咪咕音乐",
        L"椒盐音乐",     L"千千音乐",     L"音流",
    };
    for (const wchar_t* kw : kDedicatedMusic) {
        if (low.find(kw) != std::wstring::npos) return true;
    }
    return false;
}

inline int ClassifyMediaAppPriority(const std::wstring& appId) {
    if (IsExcludedNonMusicApp(appId)) return -100;
    if (IsDedicatedMusicApp(appId)) return 120;
    // v3.5.4：非黑名单且具备音乐相关特征（music/audio/player/fm）的第三方播放器适度放行；其余未知进程拒绝
    const std::wstring low = ExtractAppLeafTokenLower(appId);
    if (low.find(L"music") != std::wstring::npos || low.find(L"audio") != std::wstring::npos ||
        low.find(L"hifi") != std::wstring::npos || low.find(L"flac") != std::wstring::npos ||
        low.find(L"fm.") != std::wstring::npos || low.find(L"音乐") != std::wstring::npos) {
        return 60;
    }
    return -100;
}

inline int ScoreSmtcCandidate(const std::wstring& appId, bool isPlaying, bool isSystemCurrent, bool hasTitle) {
    const int appPrio = ClassifyMediaAppPriority(appId);
    if (appPrio < 0) return -1000;
    int score = appPrio;
    if (isPlaying) score += 1000;
    if (hasTitle) score += 80;
    if (isSystemCurrent) score += 25;
    return score;
}

// SMTC RPC 节流决策纯函数（根治 QQ 音乐等 32 位客户端下 MacDock + NPSMSvc CPU 飙升 30%+25%）：
// 仅在切换会话、尚无标题、收到 MediaPropertiesChanged 事件（且满足最小节流间隔 900ms），
// 或超过低频健康复核周期（6000ms）时才跨进程调用 TryGetMediaPropertiesAsync()！
inline bool ShouldQuerySmtcMediaProperties(bool sessionChanged, bool hasCachedTitle, bool propsDirtyEvent,
                                           uint64_t nowMs, uint64_t lastQueryMs,
                                           uint64_t minEventIntervalMs = 900ULL,
                                           uint64_t steadyRecheckIntervalMs = 6000ULL) {
    if (sessionChanged) return true;
    const uint64_t elapsed = (lastQueryMs == 0 || nowMs < lastQueryMs) ? steadyRecheckIntervalMs : (nowMs - lastQueryMs);
    if (!hasCachedTitle) return elapsed >= minEventIntervalMs;
    if (propsDirtyEvent && elapsed >= minEventIntervalMs) return true;
    return elapsed >= steadyRecheckIntervalMs;
}

// 判断是否需要执行全系统进程+窗口扫描 (ScanRunningMusicPlayerWindows)：
// 当 SMTC 已正常提供曲名且已有同步 LRC 歌词时完全跳过全进程快照；否则按间隔节流扫描！
inline bool ShouldRunPlayerWindowFallbackScan(bool smtcHasTitle, bool smtcPlaying, bool hasSyncedLyrics,
                                              uint64_t nowMs, uint64_t lastScanMs,
                                              uint64_t lyricScanIntervalMs = 1800ULL,
                                              uint64_t fallbackScanIntervalMs = 2400ULL) {
    if (smtcHasTitle && hasSyncedLyrics) return false;
    const uint64_t elapsed = (lastScanMs == 0 || nowMs < lastScanMs) ? fallbackScanIntervalMs : (nowMs - lastScanMs);
    if (!smtcHasTitle) return elapsed >= fallbackScanIntervalMs;
    return smtcPlaying && elapsed >= lyricScanIntervalMs;
}

inline winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession SelectBestMediaSession(
    const winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager& mgr) {
    using namespace winrt::Windows::Media::Control;
    if (!mgr) return nullptr;

    GlobalSystemMediaTransportControlsSession currentSess{nullptr};
    std::wstring currentId;
    try {
        currentSess = mgr.GetCurrentSession();
        if (currentSess) currentId = std::wstring(currentSess.SourceAppUserModelId());
    } catch (...) {
    }

    GlobalSystemMediaTransportControlsSession bestSess{nullptr};
    int bestScore = -1;

    try {
        const auto sessions = mgr.GetSessions();
        if (sessions) {
            const uint32_t count = sessions.Size();
            for (uint32_t i = 0; i < count; ++i) {
                auto s = sessions.GetAt(i);
                if (!s) continue;
                auto pb = s.GetPlaybackInfo();
                if (!pb) continue;
                const auto st = pb.PlaybackStatus();
                if (st == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed) continue;
                const std::wstring aid(s.SourceAppUserModelId());
                if (ClassifyMediaAppPriority(aid) < 0) continue;
                const bool playing = (st == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                const bool isCur = (!currentId.empty() && aid == currentId);
                const int sc = ScoreSmtcCandidate(aid, playing, isCur, true);
                if (sc > bestScore) {
                    bestScore = sc;
                    bestSess = s;
                }
            }
        }
    } catch (...) {
    }

    // 严禁兜底返回非专业音乐软件的 currentSess（如抖音、视频号、浏览器视频）
    return bestSess;
}

// ----------------------------------------------------------------------------
// 2. 歌名清洗与 16+ 款主流播放器窗口标题解析（含酷狗「歌手 - 歌名」双格式支持）
// ----------------------------------------------------------------------------
inline std::wstring StripBracketNoiseForSearch(const std::wstring& raw) {
    std::wstring s = TrimCopy(raw);
    if (s.empty()) return s;

    // 去除常见尾部干扰词，保留核心曲名以提高跨平台命中率
    static const wchar_t* kTailNoise[] = {
        L"(Live)",       L"（Live）",     L"(live)",       L"（live）",     L"(现场版)",
        L"（现场版）",   L"(伴奏)",       L"（伴奏）",     L"[无损]",       L"【无损】",
        L"(Explicit)",   L"(Remastered)", L"- 酷狗音乐",   L"- QQ音乐",     L"- 网易云音乐",
        L"- 酷我音乐",   L"- 汽水音乐",   L"- 洛雪音乐助手", L"- Spotify",
    };
    for (const wchar_t* tag : kTailNoise) {
        const size_t pos = ToLowerCopy(s).rfind(ToLowerCopy(tag));
        if (pos != std::wstring::npos && pos > 1 && pos + wcslen(tag) >= s.size() - 1) {
            s = TrimCopy(s.substr(0, pos));
        }
    }
    return s;
}

inline void NormalizeMediaMetadataForApp(const std::wstring& appIdOrSource, std::wstring& ioTitle,
                                         std::wstring& ioArtist) {
    ioTitle = TrimCopy(ioTitle);
    ioArtist = TrimCopy(ioArtist);
    const std::wstring low = ToLowerCopy(appIdOrSource);
    const bool isAppleMusic =
        (low.find(L"applemusic") != std::wstring::npos || low.find(L"apple music") != std::wstring::npos ||
         low.find(L"appleinc.applemusic") != std::wstring::npos || low.find(L"itunes") != std::wstring::npos);
    if (isAppleMusic && !ioArtist.empty()) {
        // Windows 版 Apple Music 的 SMTC 会将歌手与专辑拼接为「歌手 — 专辑名」，剥离专辑后缀还原纯净歌手名
        for (const wchar_t* dash : {L" — ", L" – ", L" ― "}) {
            const size_t pos = ioArtist.find(dash);
            if (pos != std::wstring::npos && pos > 0) {
                ioArtist = TrimCopy(ioArtist.substr(0, pos));
                break;
            }
        }
    }
}

inline std::wstring PrimaryArtistClean(const std::wstring& artist) {
    if (artist.empty()) return {};
    std::wstring out = TrimCopy(artist);
    for (const wchar_t* dash : {L" — ", L" – ", L" ― "}) {
        const size_t pos = out.find(dash);
        if (pos != std::wstring::npos && pos > 0) {
            out = TrimCopy(out.substr(0, pos));
            break;
        }
    }
    for (const wchar_t* sep : {L" / ", L"/", L"、", L",", L"&", L" feat.", L" ft.", L" Feat."}) {
        const size_t pos = out.find(sep);
        if (pos != std::wstring::npos && pos > 0) {
            out = TrimCopy(out.substr(0, pos));
            break;
        }
    }
    return out;
}

inline bool IsIdleOrSystemWindowTitle(const std::wstring& rawTitle) {
    const std::wstring t = TrimCopy(rawTitle);
    if (t.empty()) return true;
    const std::wstring low = ToLowerCopy(t);
    static const wchar_t* kExactIdle[] = {
        L"网易云音乐",     L"qq音乐",           L"酷狗音乐",         L"酷我音乐",
        L"汽水音乐",       L"洛雪音乐助手",     L"lx music",         L"spotify",
        L"spotify free",   L"spotify premium",  L"apple music",      L"itunes",
        L"foobar2000",     L"musicbee",         L"aimp",             L"yesplaymusic",
        L"桌面歌词",       L"desktoplyrics",    L"miniplayer",       L"default ime",
        L"msctfime ui",    L"gdi+ window",      L"chrome legacy window",
        L"酷狗桌面歌词",   L"音乐让生活更美好", L"就是歌多",         L"听我想听的歌",
        L"播放队列",       L"播放列表",         L"正在播放",         L"迷你模式",
        L"精简模式",       L"歌词",             L"搜索",             L"设置",
        L"登录",           L"微信登录",         L"qq登录",           L"提示",
        L"play queue",     L"playlist",         L"now playing",      L"mini mode",
        L"settings",       L"login",
    };
    for (const wchar_t* idle : kExactIdle) {
        if (low == idle) return true;
    }
    if (low.rfind(L"gdi+ window", 0) == 0 || low.rfind(L"qwindow", 0) == 0 ||
        low.rfind(L"qqmusic_", 0) == 0 || low.rfind(L"cloudmusic_", 0) == 0 ||
        low.rfind(L"kugou_", 0) == 0 || low.rfind(L"kwmusic_", 0) == 0 ||
        low.rfind(L"orpheus_", 0) == 0 || low.rfind(L"txguifoundation", 0) == 0 ||
        low.rfind(L"chrome_", 0) == 0 || low.rfind(L"cef_", 0) == 0) {
        return true;
    }
    // 屏蔽内部插件/句柄标识符式标题（纯 ASCII 含下划线且无空格，如 QQMusic_MolePlugIn / WebView_Host）
    if (t.find(L'_') != std::wstring::npos && t.find(L' ') == std::wstring::npos) {
        bool allAsciiIdent = true;
        for (wchar_t ch : t) {
            if (!((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') ||
                  (ch >= L'a' && ch <= L'z') || ch == L'_' || ch == L'.' || ch == L'-')) {
                allAsciiIdent = false;
                break;
            }
        }
        if (allAsciiIdent) return true;
    }
    return false;
}

// 解析任意播放器主窗口标题（自动剥离播放器尾缀，识别酷狗「歌手 - 歌名」与其他播放器「歌名 - 歌手」）
inline bool ParsePlayerWindowTitle(const std::wstring& rawWindowTitle, const std::wstring& exeNameLower,
                                   std::wstring& outTitle, std::wstring& outArtist) {
    outTitle.clear();
    outArtist.clear();
    std::wstring s = TrimCopy(rawWindowTitle);
    if (IsIdleOrSystemWindowTitle(s)) return false;

    // 先剥离尾部「 - 酷狗音乐」「 - QQ音乐」「 [foobar2000]」等软件名后缀
    static const wchar_t* kAppSuffixes[] = {
        L" - 酷狗音乐",       L" - 酷狗概念版",   L" - QQ音乐",       L" - 网易云音乐",
        L" - 酷我音乐",       L" - 汽水音乐",     L" - 洛雪音乐助手", L" - LX Music",
        L" - YesPlayMusic",   L" - Spotify",      L" - Apple Music",  L" - MusicBee",
        L" - AIMP",           L" - PotPlayer",    L" [foobar2000]",   L" - foobar2000",
    };
    for (const wchar_t* suf : kAppSuffixes) {
        const std::wstring lowS = ToLowerCopy(s);
        const std::wstring lowSuf = ToLowerCopy(suf);
        if (lowS.size() > lowSuf.size() &&
            lowS.compare(lowS.size() - lowSuf.size(), lowSuf.size(), lowSuf) == 0) {
            s = TrimCopy(s.substr(0, s.size() - lowSuf.size()));
            break;
        }
    }
    if (IsIdleOrSystemWindowTitle(s)) return false;

    const bool artistFirstFormat =
        (exeNameLower.find(L"kugou") != std::wstring::npos || exeNameLower.find(L"aimp") != std::wstring::npos);

    size_t sepPos = s.find(L" - ");
    size_t sepLen = 3;
    if (sepPos == std::wstring::npos) {
        sepPos = s.find(L" — ");
        sepLen = 3;
    }
    if (sepPos != std::wstring::npos && sepPos > 0 && sepPos + sepLen < s.size()) {
        const std::wstring left = TrimCopy(s.substr(0, sepPos));
        const std::wstring right = TrimCopy(s.substr(sepPos + sepLen));
        if (artistFirstFormat) {
            outArtist = left;
            outTitle = right;
        } else {
            outTitle = left;
            outArtist = right;
        }
    } else {
        outTitle = s;
    }
    return !outTitle.empty();
}

inline WindowTrackFallback ScanRunningMusicPlayerWindows() {
    WindowTrackFallback result;

    static const wchar_t* kMusicProcesses[] = {
        L"cloudmusic.exe",       L"qqmusic.exe",     L"kugou.exe",          L"kugou7.exe",
        L"kugou8.exe",           L"kgconcept.exe",   L"kwmusic.exe",        L"kuwomusic.exe",
        L"kwplayer.exe",         L"sodamusic.exe",   L"soda.exe",           L"qishui.exe",
        L"lx-music-desktop.exe", L"yesplaymusic.exe", L"spotify.exe",       L"applemusic.exe",
        L"amplibraryagent.exe",  L"itunes.exe",      L"foobar2000.exe",     L"musicbee.exe",
        L"aimp.exe",             L"cider.exe",       L"listen1.exe",        L"zyplayer.exe",
        L"dopamine.exe",         L"musicfree.exe",   L"splayer.exe",        L"alger.exe",
        L"moekoe.exe",           L"bodian.exe",      L"migumusic.exe",      L"tidal.exe",
        L"deezer.exe",           L"saltplayer.exe",  L"winamp.exe",         L"mediamonkey.exe",
        L"plexamp.exe",          L"spotube.exe",     L"strawberry.exe",     L"harmonoid.exe",
    };

    struct ProcInfo {
        std::wstring exeLower;
        std::wstring fullPath;
        int priority = 0;
    };
    std::unordered_map<DWORD, ProcInfo> musicPids;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                const std::wstring exeLow = ToLowerCopy(pe.szExeFile);
                for (size_t i = 0; i < ARRAYSIZE(kMusicProcesses); ++i) {
                    if (exeLow == kMusicProcesses[i]) {
                        std::wstring fullPath = pe.szExeFile;
                        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                            wchar_t buf[MAX_PATH * 2]{};
                            DWORD sz = ARRAYSIZE(buf);
                            if (QueryFullProcessImageNameW(hp, 0, buf, &sz) && sz > 0) fullPath.assign(buf, sz);
                            CloseHandle(hp);
                        }
                        musicPids.emplace(pe.th32ProcessID, ProcInfo{exeLow, fullPath, 100 - static_cast<int>(i)});
                        break;
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    if (musicPids.empty()) return result;

    struct EnumCtx {
        const std::unordered_map<DWORD, ProcInfo>* pids = nullptr;
        WindowTrackFallback* out = nullptr;
        int bestScore = -1;
    } ctx{&musicPids, &result, -1};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            auto it = c->pids->find(pid);

            wchar_t cls[96]{};
            GetClassNameW(hwnd, cls, ARRAYSIZE(cls));

            // 1) 独立桌面歌词浮窗直读（支持网易云 DesktopLyrics / 酷狗 KugouLyric / 通用桌面歌词层）
            const bool isKnownLyricCls =
                (wcscmp(cls, L"DesktopLyrics") == 0 || wcsstr(cls, L"Lyric") != nullptr ||
                 wcsstr(cls, L"lyric") != nullptr);
            if (IsWindowVisible(hwnd) && (isKnownLyricCls || it != c->pids->end())) {
                const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                RECT rc{};
                GetWindowRect(hwnd, &rc);
                const int w = rc.right - rc.left;
                const int h = rc.bottom - rc.top;
                const bool looksLikeDesktopLyricOverlay =
                    isKnownLyricCls ||
                    (it != c->pids->end() && (ex & WS_EX_TOPMOST) != 0 && (ex & WS_EX_LAYERED) != 0 &&
                     w >= 240 && h >= 28 && h <= 180);
                if (looksLikeDesktopLyricOverlay) {
                    wchar_t lyrBuf[256]{};
                    if (InternalGetWindowText(hwnd, lyrBuf, ARRAYSIZE(lyrBuf)) > 0) {
                        const std::wstring txt = TrimCopy(lyrBuf);
                        if (!IsIdleOrSystemWindowTitle(txt) && txt.find(L" - ") == std::wstring::npos &&
                            c->out->desktopLyricLine.empty()) {
                            c->out->desktopLyricLine = txt;
                        }
                    }
                }
            }

            if (it == c->pids->end()) return TRUE;

            // 2) 主窗口或最小化到托盘的隐藏主窗口标题扫描（严格跳过不可见插件小窗、工具弹窗与空尺寸辅助窗，
            //    彻底杜绝 QQMusic_MolePlugIn / 播放队列 等内部辅助窗冒充歌曲标题！）
            const LONG_PTR winEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((winEx & WS_EX_TOOLWINDOW) != 0 && (winEx & WS_EX_APPWINDOW) == 0) {
                return TRUE;
            }
            const bool isVis = (IsWindowVisible(hwnd) != FALSE);
            const bool isMin = (IsIconic(hwnd) != FALSE);
            if (!isMin) {
                RECT wrc{};
                if (!GetWindowRect(hwnd, &wrc) || (wrc.right - wrc.left) < 120 || (wrc.bottom - wrc.top) < 80) {
                    return TRUE;
                }
            }
            wchar_t titleBuf[256]{};
            if (InternalGetWindowText(hwnd, titleBuf, ARRAYSIZE(titleBuf)) <= 0) return TRUE;

            std::wstring parsedTitle, parsedArtist;
            if (!ParsePlayerWindowTitle(titleBuf, it->second.exeLower, parsedTitle, parsedArtist)) {
                return TRUE;
            }
            // 不可见且未最小化的隐藏窗（如驻留后台插件窗）必须包含明确的「歌名 - 歌手」结构才允许采信
            if (!isVis && !isMin && parsedArtist.empty()) {
                return TRUE;
            }

            int sc = it->second.priority;
            if (IsWindowVisible(hwnd)) sc += 30;
            if (!parsedArtist.empty()) sc += 40;
            if (sc > c->bestScore) {
                c->bestScore = sc;
                c->out->found = true;
                c->out->title = std::move(parsedTitle);
                c->out->artist = std::move(parsedArtist);
                c->out->sourceApp = FriendlyPlayerName(it->second.exeLower);
                c->out->rawExePath = it->second.fullPath;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return result;
}

// ----------------------------------------------------------------------------
// 3. 自适应单调时间轴推算器（彻底根治 Position 恒为 0 或长间隔轮询导致卡在 00:00 的缺陷！）
// ----------------------------------------------------------------------------
struct AdaptiveTimelineTracker {
    std::wstring trackKey;
    double currentPosSec = 0.0;
    double lastRawSmtcPosSec = -1.0;
    std::chrono::steady_clock::time_point lastTick{};
    bool initialized = false;

    void Reset() {
        trackKey.clear();
        currentPosSec = 0.0;
        lastRawSmtcPosSec = -1.0;
        initialized = false;
    }

    double Update(const std::wstring& newTrackKey, bool playing, double smtcRawPosSec,
                  double smtcExtrapolatedPosSec, double durationSec,
                  std::chrono::steady_clock::time_point now) {
        if (newTrackKey.empty()) {
            Reset();
            return 0.0;
        }
        const double clampedExtrapolated =
            (durationSec > 1.0) ? std::clamp(smtcExtrapolatedPosSec, 0.0, durationSec)
                                : std::max(0.0, smtcExtrapolatedPosSec);

        if (!initialized || newTrackKey != trackKey) {
            trackKey = newTrackKey;
            currentPosSec = clampedExtrapolated;
            lastRawSmtcPosSec = smtcRawPosSec;
            lastTick = now;
            initialized = true;
            return currentPosSec;
        }

        const double dt =
            std::clamp(std::chrono::duration<double>(now - lastTick).count(), 0.0, 120.0);
        lastTick = now;

        const bool rawPositionChanged = (std::fabs(smtcRawPosSec - lastRawSmtcPosSec) > 0.35);
        if (rawPositionChanged) {
            lastRawSmtcPosSec = smtcRawPosSec;
            currentPosSec = clampedExtrapolated;
        } else if (playing) {
            if (clampedExtrapolated > currentPosSec + 0.15 &&
                std::fabs(clampedExtrapolated - (currentPosSec + dt)) < 3.5) {
                currentPosSec = clampedExtrapolated;
            } else {
                currentPosSec += dt;
            }
        }

        if (durationSec > 1.0 && currentPosSec > durationSec) {
            currentPosSec = durationSec;
        }
        return currentPosSec;
    }

    double InterpolateNow(bool playing, double durationSec,
                          std::chrono::steady_clock::time_point now) const {
        if (!initialized) return 0.0;
        double pos = currentPosSec;
        if (playing && lastTick.time_since_epoch().count() > 0) {
            const double dt =
                std::clamp(std::chrono::duration<double>(now - lastTick).count(), 0.0, 120.0);
            pos += dt;
        }
        if (durationSec > 1.0 && pos > durationSec) pos = durationSec;
        return pos;
    }

    // BUG-19C：独立灵动岛进程接收主进程命名管道媒体快照时的无抖动单调时间轴同步
    double SyncExternal(const std::wstring& newTrackKey, bool playing, double externalPosSec,
                        double durationSec, std::chrono::steady_clock::time_point now) {
        if (newTrackKey.empty()) {
            Reset();
            return 0.0;
        }
        const double clampedPos =
            (durationSec > 1.0) ? std::clamp(externalPosSec, 0.0, durationSec) : std::max(0.0, externalPosSec);
        if (!initialized || newTrackKey != trackKey) {
            trackKey = newTrackKey;
            currentPosSec = clampedPos;
            lastRawSmtcPosSec = clampedPos;
            lastTick = now;
            initialized = true;
            return currentPosSec;
        }
        const double localPos = InterpolateNow(playing, durationSec, now);
        if (!playing || std::fabs(clampedPos - localPos) > 0.45) {
            currentPosSec = clampedPos;
            lastTick = now;
        } else {
            currentPosSec = localPos;
            lastTick = now;
        }
        return currentPosSec;
    }
};

// 从 WinRT TimelineProperties 提取原始进度与基于 LastUpdatedTime 补偿后的真实进度
inline void ExtractSmtcTimelineSeconds(
    const winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionTimelineProperties& tl,
    bool playing, double& outRawPosSec, double& outExtrapolatedPosSec, double& outDurationSec) {
    outRawPosSec = 0.0;
    outExtrapolatedPosSec = 0.0;
    outDurationSec = 0.0;
    if (!tl) return;

    const double startSec = std::chrono::duration<double>(tl.StartTime()).count();
    const double posSec = std::chrono::duration<double>(tl.Position()).count() - startSec;
    const double endSec = std::chrono::duration<double>(tl.EndTime()).count() - startSec;
    outRawPosSec = std::max(0.0, posSec);
    outExtrapolatedPosSec = outRawPosSec;
    outDurationSec = std::max(0.0, endSec);

    if (playing) {
        const auto lastUpdated = tl.LastUpdatedTime();
        if (lastUpdated.time_since_epoch().count() > 0) {
            const auto nowUtc = winrt::clock::now();
            const double ageSec = std::chrono::duration<double>(nowUtc - lastUpdated).count();
            if (ageSec > 0.0 && ageSec < 600.0) {
                outExtrapolatedPosSec = outRawPosSec + ageSec;
                if (outDurationSec > 1.0) {
                    outExtrapolatedPosSec = std::min(outExtrapolatedPosSec, outDurationSec);
                }
            }
        }
    }
}

// ----------------------------------------------------------------------------
// 4. LRC 解析（过滤「作词/作曲/编曲」残缺头部桩，彻底解决卡在“作词作曲”不显示歌词！）
// ----------------------------------------------------------------------------
inline bool IsLyricCreditMetadataLine(const std::wstring& rawText) {
    const std::wstring t = TrimCopy(rawText);
    if (t.empty()) return true;
    const std::wstring low = ToLowerCopy(t);

    static const wchar_t* kCreditPrefixes[] = {
        L"作词",       L"作曲",       L"编曲",       L"词:",        L"词：",       L"曲:",        L"曲：",
        L"词/曲",      L"词曲",       L"制作人",     L"出品",       L"混音",       L"母带",       L"录音",
        L"监制",       L"统筹",       L"企划",       L"宣传",       L"推广",       L"营销",       L"发行",
        L"吉他",       L"贝斯",       L"鼓:",        L"鼓：",       L"弦乐",       L"和声",       L"配唱",
        L"编唱",       L"合声",       L"原唱",       L"翻唱",       L"文案",       L"封面",       L"op:",
        L"op：",       L"sp:",        L"sp：",       L"lyricist",   L"composer",   L"arranged",   L"produced",
        L"written by", L"lyrics by",  L"music by",
    };
    for (const wchar_t* pfx : kCreditPrefixes) {
        if (low.rfind(pfx, 0) == 0) return true;
    }
    // 兼容「歌名 - 歌手」作为第 0 秒首行且紧跟冒号演职员表的情况
    if ((low.find(L"作词:") != std::wstring::npos || low.find(L"作词：") != std::wstring::npos ||
         low.find(L"作曲:") != std::wstring::npos || low.find(L"作曲：") != std::wstring::npos ||
         low.find(L"编曲:") != std::wstring::npos || low.find(L"编曲：") != std::wstring::npos) &&
        t.size() <= 48) {
        return true;
    }
    return false;
}

inline size_t CountSubstantiveLyricLines(const std::vector<SyncedLyricLine>& lines) {
    size_t count = 0;
    for (const auto& l : lines) {
        if (!IsLyricCreditMetadataLine(l.text)) {
            ++count;
        }
    }
    return count;
}

inline bool HasValidSyncedLyricBody(const std::vector<SyncedLyricLine>& lines) {
    if (CountSubstantiveLyricLines(lines) >= 3) return true;
    for (const auto& l : lines) {
        if (l.text.find(L"纯音乐") != std::wstring::npos ||
            ToLowerCopy(l.text).find(L"instrumental") != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

inline std::vector<SyncedLyricLine> ParseSyncedLrc(const std::wstring& rawLrc) {
    std::vector<SyncedLyricLine> out;
    if (rawLrc.empty()) return out;

    std::wstring lrcText = UnescapeHtmlEntities(rawLrc);
    if (!lrcText.empty() && lrcText.front() == L'\xFEFF') {
        lrcText.erase(lrcText.begin());
    }
    double offsetSec = 0.0;
    size_t pos = 0;
    while (pos < lrcText.size()) {
        size_t nl = lrcText.find(L'\n', pos);
        if (nl == std::wstring::npos) nl = lrcText.size();
        std::wstring line = lrcText.substr(pos, nl - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        pos = nl + 1;

        if (line.rfind(L"[offset:", 0) == 0) {
            const size_t close = line.find(L']');
            if (close != std::wstring::npos) {
                const int ms = _wtoi(line.substr(8, close - 8).c_str());
                offsetSec = static_cast<double>(ms) / 1000.0;
            }
            continue;
        }

        std::vector<double> stamps;
        size_t p = 0;
        while (p < line.size() && line[p] == L'[') {
            const size_t close = line.find(L']', p);
            if (close == std::wstring::npos) break;
            const std::wstring tag = line.substr(p + 1, close - p - 1);
            const size_t colon = tag.find(L':');
            if (colon != std::wstring::npos && colon > 0) {
                bool allDigits = true;
                for (size_t i = 0; i < colon; ++i) {
                    if (tag[i] < L'0' || tag[i] > L'9') {
                        allDigits = false;
                        break;
                    }
                }
                if (allDigits) {
                    const int mins = _wtoi(tag.substr(0, colon).c_str());
                    std::wstring secPart = tag.substr(colon + 1);
                    for (wchar_t& ch : secPart) {
                        if (ch == L':') ch = L'.';
                    }
                    const double secs = _wtof(secPart.c_str());
                    stamps.push_back(std::max(0.0, mins * 60.0 + secs - offsetSec));
                }
            }
            p = close + 1;
        }
        if (stamps.empty()) continue;

        std::wstring text = TrimCopy(line.substr(p));
        if (text.empty() || text == L"//") continue;

        for (double ts : stamps) {
            out.push_back({ts, text});
        }
    }
    std::sort(out.begin(), out.end(),
              [](const SyncedLyricLine& a, const SyncedLyricLine& b) { return a.timeSec < b.timeSec; });
    return out;
}

inline void PickSyncedLyricAt(const std::vector<SyncedLyricLine>& lines, double posSec,
                              std::wstring& outCurrent, std::wstring& outNext) {
    outCurrent.clear();
    outNext.clear();
    if (lines.empty()) return;
    size_t idx = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].timeSec <= posSec + 0.25) {
            idx = i;
        } else {
            break;
        }
    }

    // 关键体验修复（需求6）：若当前命中的是前奏「作词 / 作曲 / 编曲」信息行，自动跳过演职员表直接展示首句真实歌词！
    if (IsLyricCreditMetadataLine(lines[idx].text)) {
        size_t firstReal = idx + 1;
        while (firstReal < lines.size() && IsLyricCreditMetadataLine(lines[firstReal].text)) {
            ++firstReal;
        }
        if (firstReal < lines.size()) {
            idx = firstReal;
        }
    }

    outCurrent = lines[idx].text;
    size_t nextIdx = idx + 1;
    while (nextIdx < lines.size() && IsLyricCreditMetadataLine(lines[nextIdx].text)) {
        ++nextIdx;
    }
    if (nextIdx < lines.size()) outNext = lines[nextIdx].text;
}

// ----------------------------------------------------------------------------
// 5. 三级代理容错 HTTP 客户端 + 本地磁盘缓存 + 酷狗/QQ音乐/网易云/LRCLIB 四源级联搜词
// ----------------------------------------------------------------------------
inline std::string UniversalHttpGet(const std::wstring& host, const std::wstring& pathAndQuery,
                                    bool useHttps = true, const wchar_t* extraHeaders = nullptr) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    (void)fixture_boundary::BlockExternal();
    return {};
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    auto doFetch = [&](DWORD accessType, const wchar_t* proxyName, const wchar_t* proxyBypass) -> std::string {
        HINTERNET hSession = WinHttpOpen(
            L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/126.0.0.0 Safari/537.36",
            accessType, proxyName ? proxyName : WINHTTP_NO_PROXY_NAME,
            proxyBypass ? proxyBypass : WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return {};
        WinHttpSetTimeouts(hSession, 3500, 3800, 4500, 5000);
        if (useHttps) {
            DWORD http2Opt = WINHTTP_PROTOCOL_FLAG_HTTP2;
            WinHttpSetOption(hSession, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &http2Opt, sizeof(http2Opt));
        }

        const INTERNET_PORT port = useHttps ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
        HINTERNET hConn = WinHttpConnect(hSession, host.c_str(), port, 0);
        if (!hConn) {
            WinHttpCloseHandle(hSession);
            return {};
        }
        const DWORD reqFlags = useHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", pathAndQuery.c_str(), nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        std::string body;
        if (hReq) {
            DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
            const DWORD hdrLen = extraHeaders ? static_cast<DWORD>(-1L) : 0;
            if (WinHttpSendRequest(hReq, extraHeaders ? extraHeaders : WINHTTP_NO_ADDITIONAL_HEADERS, hdrLen,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD status = 0, statusSz = sizeof(status);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSz, WINHTTP_NO_HEADER_INDEX);
                if (status == 200) {
                    constexpr size_t kMaxBodyBytes = 384 * 1024;
                    constexpr DWORD kMaxChunkBytes = 32768;
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && body.size() < kMaxBodyBytes) {
                        const size_t remaining = kMaxBodyBytes - body.size();
                        const DWORD toRead = static_cast<DWORD>(std::min<size_t>(
                            {static_cast<size_t>(avail), static_cast<size_t>(kMaxChunkBytes), remaining}));
                        const size_t oldSz = body.size();
                        body.resize(oldSz + toRead);
                        DWORD read = 0;
                        if (!WinHttpReadData(hReq, body.data() + oldSz, toRead, &read) || read == 0) {
                            body.resize(oldSz);
                            break;
                        }
                        body.resize(oldSz + read);
                    }
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        return body;
    };

    std::string out = doFetch(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr);
    if (!out.empty()) return out;

    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ieCfg{};
    if (WinHttpGetIEProxyConfigForCurrentUser(&ieCfg)) {
        if (ieCfg.lpszAutoConfigUrl) GlobalFree(ieCfg.lpszAutoConfigUrl);
        if (ieCfg.lpszProxy && ieCfg.lpszProxy[0]) {
            out = doFetch(WINHTTP_ACCESS_TYPE_NAMED_PROXY, ieCfg.lpszProxy, ieCfg.lpszProxyBypass);
        }
        if (ieCfg.lpszProxy) GlobalFree(ieCfg.lpszProxy);
        if (ieCfg.lpszProxyBypass) GlobalFree(ieCfg.lpszProxyBypass);
        if (!out.empty()) return out;
    }

    return doFetch(WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr);
#endif
}

inline std::filesystem::path GetLyricsCacheFilePath(const std::wstring& cleanTitle,
                                                    const std::wstring& cleanArtist) {
    std::filesystem::path dir;
    const DWORD envLen = GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", nullptr, 0);
    if (envLen > 1) {
        std::wstring overrideDir(envLen, L'\0');
        const DWORD written = GetEnvironmentVariableW(L"MACDOCK_DATA_DIR", overrideDir.data(), envLen);
        if (written > 0 && written < envLen) {
            overrideDir.resize(written);
            overrideDir = TrimCopy(overrideDir);
            if (!overrideDir.empty()) {
                dir = std::filesystem::path(overrideDir) / L"lyrics_cache";
            }
        }
    }
    if (dir.empty()) {
        wchar_t localAppData[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localAppData)) || !localAppData[0]) {
            return {};
        }
        dir = std::filesystem::path(localAppData) / L"MacDock" / L"lyrics_cache";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const std::wstring key = ToLowerCopy(TrimCopy(cleanTitle)) + L"|" + ToLowerCopy(TrimCopy(cleanArtist));
    uint64_t fnv = 14695981039346656037ULL;
    for (wchar_t ch : key) {
        fnv ^= static_cast<uint64_t>(ch);
        fnv *= 1099511628211ULL;
    }
    wchar_t name[48]{};
    swprintf_s(name, L"v2_%016llx.lrc", static_cast<unsigned long long>(fnv));
    return dir / name;
}

// 引擎 1：酷狗音乐公开 LRC 检索（国内曲库最全、无版权盲区、免 Cookie 零风控、<200ms 极速返回）
inline std::wstring TryFetchKugouLrcRaw(const std::wstring& title, const std::wstring& artist,
                                        double durationSec, double* outMatchedDurSec = nullptr) {
    using namespace winrt::Windows::Data::Json;
    try {
        const std::wstring query = artist.empty() ? title : (title + L" " + artist);
        const std::string searchRaw = UniversalHttpGet(
            L"mobilecdn.kugou.com",
            L"/api/v3/search/song?format=json&keyword=" + UrlEncodeWide(query) + L"&page=1&pagesize=6",
            false);
        if (searchRaw.empty()) return {};

        JsonObject root{nullptr};
        if (!JsonObject::TryParse(Utf8ToWideStr(searchRaw), root) || !root.HasKey(L"data")) return {};
        const auto dataVal = root.Lookup(L"data");
        if (dataVal.ValueType() != JsonValueType::Object) return {};
        const auto dataObj = dataVal.GetObject();
        if (!dataObj.HasKey(L"info") || dataObj.Lookup(L"info").ValueType() != JsonValueType::Array) return {};

        const auto infoArr = dataObj.Lookup(L"info").GetArray();
        const uint32_t count = std::min<uint32_t>(infoArr.Size(), 4u);
        std::wstring bestHash;
        int bestDurMs = 0;
        double bestDiff = 1e9;
        for (uint32_t i = 0; i < count; ++i) {
            if (infoArr.GetAt(i).ValueType() != JsonValueType::Object) continue;
            const auto item = infoArr.GetAt(i).GetObject();
            if (!item.HasKey(L"hash") || item.Lookup(L"hash").ValueType() != JsonValueType::String) continue;
            const std::wstring h(item.Lookup(L"hash").GetString());
            if (h.empty()) continue;
            int durSec = 0;
            if (item.HasKey(L"duration") && item.Lookup(L"duration").ValueType() == JsonValueType::Number) {
                durSec = static_cast<int>(item.Lookup(L"duration").GetNumber());
            }
            if (durationSec > 5.0 && durSec > 0) {
                const double diff = std::fabs(durationSec - static_cast<double>(durSec)) + i * 2.5;
                if (diff < bestDiff) {
                    bestDiff = diff;
                    bestHash = h;
                    bestDurMs = durSec * 1000;
                }
            } else if (bestHash.empty()) {
                bestHash = h;
                bestDurMs = durSec * 1000;
            }
        }
        if (bestHash.empty()) return {};

        std::wstring krcQuery = L"/search?ver=1&man=yes&client=mobi&keyword=" + UrlEncodeWide(query) + L"&hash=" +
                                bestHash;
        if (bestDurMs > 0) krcQuery += L"&duration=" + std::to_wstring(bestDurMs);
        const std::string candRaw = UniversalHttpGet(L"krcs.kugou.com", krcQuery, true);
        if (candRaw.empty()) return {};

        JsonObject candRoot{nullptr};
        if (!JsonObject::TryParse(Utf8ToWideStr(candRaw), candRoot) || !candRoot.HasKey(L"candidates") ||
            candRoot.Lookup(L"candidates").ValueType() != JsonValueType::Array) {
            return {};
        }
        const auto cands = candRoot.Lookup(L"candidates").GetArray();
        const uint32_t maxCand = std::min<uint32_t>(cands.Size(), 3u);
        for (uint32_t i = 0; i < maxCand; ++i) {
            if (cands.GetAt(i).ValueType() != JsonValueType::Object) continue;
            const auto cObj = cands.GetAt(i).GetObject();
            if (!cObj.HasKey(L"id") || !cObj.HasKey(L"accesskey")) continue;
            const auto idVal = cObj.Lookup(L"id");
            std::wstring cid;
            if (idVal.ValueType() == JsonValueType::String) {
                cid = std::wstring(idVal.GetString());
            } else if (idVal.ValueType() == JsonValueType::Number) {
                cid = std::to_wstring(static_cast<int64_t>(idVal.GetNumber()));
            } else {
                continue;
            }
            if (cObj.Lookup(L"accesskey").ValueType() != JsonValueType::String) continue;
            const std::wstring akey(cObj.Lookup(L"accesskey").GetString());
            if (cid.empty() || akey.empty()) continue;

            const std::string dlRaw = UniversalHttpGet(
                L"lyrics.kugou.com",
                L"/download?ver=1&client=pc&id=" + UrlEncodeWide(cid) + L"&accesskey=" + UrlEncodeWide(akey) +
                    L"&fmt=lrc&charset=utf8",
                true);
            if (dlRaw.empty()) continue;

            JsonObject dlObj{nullptr};
            if (!JsonObject::TryParse(Utf8ToWideStr(dlRaw), dlObj) || !dlObj.HasKey(L"content") ||
                dlObj.Lookup(L"content").ValueType() != JsonValueType::String) {
                continue;
            }
            const std::string b64 = WideToUtf8Str(std::wstring(dlObj.Lookup(L"content").GetString()));
            const std::string decoded = Base64DecodeBytes(b64);
            const std::wstring lrcWide = Utf8ToWideStr(decoded);
            if (HasValidSyncedLyricBody(ParseSyncedLrc(lrcWide))) {
                if (outMatchedDurSec && bestDurMs > 1000) {
                    *outMatchedDurSec = static_cast<double>(bestDurMs) / 1000.0;
                }
                return lrcWide;
            }
        }
        return {};
    } catch (...) {
        return {};
    }
}

// 引擎 2：QQ 音乐官方公开 LRC 检索（完美覆盖周杰伦及腾讯系独家版权曲目）
inline std::wstring TryFetchQQMusicLrcRaw(const std::wstring& title, const std::wstring& artist) {
    using namespace winrt::Windows::Data::Json;
    const std::wstring query = artist.empty() ? title : (title + L" " + artist);
    const wchar_t* kHeaders = L"Referer: https://y.qq.com/\r\n";
    const std::string searchRaw = UniversalHttpGet(
        L"c.y.qq.com", L"/splcloud/fcgi-bin/smartbox_new.fcg?is_xml=0&key=" + UrlEncodeWide(query) + L"&g_tk=5381",
        true, kHeaders);
    if (searchRaw.empty()) return {};

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Utf8ToWideStr(searchRaw), root) || !root.HasKey(L"data")) return {};
    const auto dataVal = root.Lookup(L"data");
    if (dataVal.ValueType() != JsonValueType::Object) return {};
    const auto dataObj = dataVal.GetObject();
    if (!dataObj.HasKey(L"song") || dataObj.Lookup(L"song").ValueType() != JsonValueType::Object) return {};
    const auto songObj = dataObj.Lookup(L"song").GetObject();
    if (!songObj.HasKey(L"itemlist") || songObj.Lookup(L"itemlist").ValueType() != JsonValueType::Array) {
        return {};
    }

    const auto items = songObj.Lookup(L"itemlist").GetArray();
    const uint32_t maxCheck = std::min<uint32_t>(items.Size(), 3u);
    for (uint32_t i = 0; i < maxCheck; ++i) {
        if (items.GetAt(i).ValueType() != JsonValueType::Object) continue;
        const auto it = items.GetAt(i).GetObject();
        if (!it.HasKey(L"mid") || it.Lookup(L"mid").ValueType() != JsonValueType::String) continue;
        const std::wstring mid(it.Lookup(L"mid").GetString());
        if (mid.empty()) continue;

        const std::string lyrRaw = UniversalHttpGet(
            L"c.y.qq.com",
            L"/lyric/fcgi-bin/fcg_query_lyric_new.fcg?songmid=" + UrlEncodeWide(mid) +
                L"&format=json&nobase64=0",
            true, kHeaders);
        if (lyrRaw.empty()) continue;

        JsonObject lyrObj{nullptr};
        if (!JsonObject::TryParse(Utf8ToWideStr(lyrRaw), lyrObj) || !lyrObj.HasKey(L"lyric") ||
            lyrObj.Lookup(L"lyric").ValueType() != JsonValueType::String) {
            continue;
        }
        const std::string b64 = WideToUtf8Str(std::wstring(lyrObj.Lookup(L"lyric").GetString()));
        const std::string decoded = Base64DecodeBytes(b64);
        const std::wstring lrcWide = UnescapeHtmlEntities(Utf8ToWideStr(decoded));
        if (HasValidSyncedLyricBody(ParseSyncedLrc(lrcWide))) {
            return lrcWide;
        }
    }
    return {};
}

// 引擎 3：网易云音乐新版 CloudSearch 接口（严格校验正文字数，跳过 VIP 仅含「作词/作曲」两行的残缺歌词，并同步提取毫秒级总时长 dt 回填 SMTC 缺失进度！）
inline std::wstring TryFetchNetEaseLrcRaw(const std::wstring& title, const std::wstring& artist,
                                          double* outMatchedDurSec = nullptr) {
    using namespace winrt::Windows::Data::Json;
    const std::wstring query = artist.empty() ? title : (title + L" " + artist);
    const wchar_t* kHeaders = L"Referer: https://music.163.com/\r\nCookie: os=pc; appver=2.10.13\r\n";

    std::string searchRaw = UniversalHttpGet(
        L"music.163.com",
        L"/api/cloudsearch/pc?s=" + UrlEncodeWide(query) + L"&type=1&offset=0&limit=5", true, kHeaders);
    if (searchRaw.empty() && !artist.empty()) {
        searchRaw = UniversalHttpGet(
            L"music.163.com",
            L"/api/cloudsearch/pc?s=" + UrlEncodeWide(title) + L"&type=1&offset=0&limit=5", true, kHeaders);
    }
    if (searchRaw.empty()) return {};

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Utf8ToWideStr(searchRaw), root) || !root.HasKey(L"result")) return {};
    const auto resVal = root.Lookup(L"result");
    if (resVal.ValueType() != JsonValueType::Object) return {};
    const auto resObj = resVal.GetObject();
    if (!resObj.HasKey(L"songs") || resObj.Lookup(L"songs").ValueType() != JsonValueType::Array) return {};

    const auto songs = resObj.Lookup(L"songs").GetArray();
    const uint32_t maxCheck = std::min<uint32_t>(songs.Size(), 3u);
    for (uint32_t i = 0; i < maxCheck; ++i) {
        if (songs.GetAt(i).ValueType() != JsonValueType::Object) continue;
        const auto sObj = songs.GetAt(i).GetObject();
        if (!sObj.HasKey(L"id") || sObj.Lookup(L"id").ValueType() != JsonValueType::Number) continue;
        const int64_t songId = static_cast<int64_t>(sObj.Lookup(L"id").GetNumber());
        if (songId <= 0) continue;
        double songDurSec = 0.0;
        if (sObj.HasKey(L"dt") && sObj.Lookup(L"dt").ValueType() == JsonValueType::Number) {
            songDurSec = sObj.Lookup(L"dt").GetNumber() / 1000.0;
        } else if (sObj.HasKey(L"duration") && sObj.Lookup(L"duration").ValueType() == JsonValueType::Number) {
            songDurSec = sObj.Lookup(L"duration").GetNumber() / 1000.0;
        }

        const std::string lyrRaw = UniversalHttpGet(
            L"music.163.com",
            L"/api/song/lyric?os=pc&id=" + std::to_wstring(songId) + L"&lv=-1&kv=-1&tv=-1", true, kHeaders);
        if (lyrRaw.empty()) continue;

        JsonObject lyrRoot{nullptr};
        if (!JsonObject::TryParse(Utf8ToWideStr(lyrRaw), lyrRoot) || !lyrRoot.HasKey(L"lrc")) continue;
        const auto lrcVal = lyrRoot.Lookup(L"lrc");
        if (lrcVal.ValueType() != JsonValueType::Object) continue;
        const auto lrcObj = lrcVal.GetObject();
        if (!lrcObj.HasKey(L"lyric") || lrcObj.Lookup(L"lyric").ValueType() != JsonValueType::String) continue;

        const std::wstring lrcWide(lrcObj.Lookup(L"lyric").GetString());
        if (HasValidSyncedLyricBody(ParseSyncedLrc(lrcWide))) {
            if (outMatchedDurSec && songDurSec > 1.0) {
                *outMatchedDurSec = songDurSec;
            }
            return lrcWide;
        }
    }
    return {};
}

// 引擎 4：LRCLIB 全球开放同步歌词库（覆盖欧美 / 日韩 / Spotify / Apple Music 国际曲目）
inline std::wstring TryFetchLrclibLrcRaw(const std::wstring& title, const std::wstring& artist,
                                         double* outMatchedDurSec = nullptr) {
    using namespace winrt::Windows::Data::Json;
    std::wstring path = L"/api/get?track_name=" + UrlEncodeWide(title);
    if (!artist.empty()) path += L"&artist_name=" + UrlEncodeWide(artist);
    std::string jsonRaw = UniversalHttpGet(L"lrclib.net", path, true);
    if (jsonRaw.empty()) {
        const std::wstring q = artist.empty() ? title : (title + L" " + artist);
        jsonRaw = UniversalHttpGet(L"lrclib.net", L"/api/search?q=" + UrlEncodeWide(q), true);
    }
    if (jsonRaw.empty()) return {};

    const std::wstring wide = Utf8ToWideStr(jsonRaw);
    JsonObject obj{nullptr};
    JsonArray arr{nullptr};
    if (JsonObject::TryParse(wide, obj) && obj && obj.HasKey(L"syncedLyrics") &&
        obj.Lookup(L"syncedLyrics").ValueType() == JsonValueType::String) {
        const std::wstring lrc(obj.Lookup(L"syncedLyrics").GetString());
        if (HasValidSyncedLyricBody(ParseSyncedLrc(lrc))) {
            if (outMatchedDurSec && obj.HasKey(L"duration") &&
                obj.Lookup(L"duration").ValueType() == JsonValueType::Number) {
                const double d = obj.Lookup(L"duration").GetNumber();
                if (d > 1.0) *outMatchedDurSec = d;
            }
            return lrc;
        }
    } else if (JsonArray::TryParse(wide, arr) && arr && arr.Size() > 0) {
        for (const auto& elem : arr) {
            if (elem.ValueType() != JsonValueType::Object) continue;
            const auto item = elem.GetObject();
            if (item.HasKey(L"syncedLyrics") &&
                item.Lookup(L"syncedLyrics").ValueType() == JsonValueType::String) {
                const std::wstring lrc(item.Lookup(L"syncedLyrics").GetString());
                if (HasValidSyncedLyricBody(ParseSyncedLrc(lrc))) {
                    if (outMatchedDurSec && item.HasKey(L"duration") &&
                        item.Lookup(L"duration").ValueType() == JsonValueType::Number) {
                        const double d = item.Lookup(L"duration").GetNumber();
                        if (d > 1.0) *outMatchedDurSec = d;
                    }
                    return lrc;
                }
            }
        }
    }
    return {};
}

inline double ExtractCachedDurationMetaFromLrc(const std::wstring& rawLrc,
                                               const std::vector<SyncedLyricLine>& parsed) {
    const size_t tagPos = rawLrc.find(L"[macdock_duration:");
    if (tagPos != std::wstring::npos) {
        const size_t close = rawLrc.find(L']', tagPos + 18);
        if (close != std::wstring::npos) {
            const double v = _wtof(rawLrc.substr(tagPos + 18, close - (tagPos + 18)).c_str());
            if (v > 5.0 && v < 7200.0) return v;
        }
    }
    if (!parsed.empty() && parsed.back().timeSec > 15.0) {
        return parsed.back().timeSec + 10.0;
    }
    return 0.0;
}

// 四引擎统一入口 + 跨进程本地磁盘缓存（主程序与独立灵动岛自动共享秒开缓存，并输出匹配曲目的精确总时长供网易云 3.x 回填进度条）
inline std::vector<SyncedLyricLine> FetchSyncedLyricsUniversal(const std::wstring& rawTitle,
                                                               const std::wstring& rawArtist,
                                                               const std::wstring& sourceAppHint = {},
                                                               double durationSec = 0.0,
                                                               double* outMatchedDurationSec = nullptr) {
#ifdef MACDOCK_TEST_SOURCE_ROOT
    (void)fixture_boundary::BlockExternal();
    return {};
#elif defined(MACDOCK_INTERNAL_VERIFY)
    (void)fixture_boundary::BlockExternal();
    return {};
#else
    if (outMatchedDurationSec) *outMatchedDurationSec = 0.0;
    const std::wstring cleanTitle = StripBracketNoiseForSearch(rawTitle);
    const std::wstring cleanArtist = PrimaryArtistClean(rawArtist);
    if (cleanTitle.empty()) return {};

    const auto cachePath = GetLyricsCacheFilePath(cleanTitle, cleanArtist);
    if (!cachePath.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(cachePath, ec)) {
            std::ifstream ifs(cachePath, std::ios::binary);
            if (ifs.is_open()) {
                std::string cachedUtf8((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                const std::wstring cachedWide = Utf8ToWideStr(cachedUtf8);
                auto cachedLines = ParseSyncedLrc(cachedWide);
                if (HasValidSyncedLyricBody(cachedLines)) {
                    if (outMatchedDurationSec) {
                        *outMatchedDurationSec = ExtractCachedDurationMetaFromLrc(cachedWide, cachedLines);
                    }
                    return cachedLines;
                }
            }
        }
    }

    const std::wstring srcLow = ToLowerCopy(sourceAppHint);
    const bool preferNetEaseFirst =
        (srcLow.find(L"网易") != std::wstring::npos || srcLow.find(L"cloudmusic") != std::wstring::npos);
    const bool preferQQFirst =
        (srcLow.find(L"qq") != std::wstring::npos);
    const bool isAppleOrGlobal =
        (srcLow.find(L"apple") != std::wstring::npos || srcLow.find(L"spotify") != std::wstring::npos);

    double matchedDur = 0.0;
    auto tryAllEngines = [&](const std::wstring& t, const std::wstring& a) -> std::wstring {
        std::wstring lrc;
        if (isAppleOrGlobal) {
            lrc = TryFetchLrclibLrcRaw(t, a, &matchedDur);
            if (!lrc.empty()) return lrc;
            lrc = TryFetchQQMusicLrcRaw(t, a);
            if (!lrc.empty()) return lrc;
            lrc = TryFetchKugouLrcRaw(t, a, durationSec, &matchedDur);
            if (!lrc.empty()) return lrc;
            return TryFetchNetEaseLrcRaw(t, a, &matchedDur);
        }
        if (preferNetEaseFirst) {
            lrc = TryFetchNetEaseLrcRaw(t, a, &matchedDur);
            if (!lrc.empty()) return lrc;
        } else if (preferQQFirst) {
            lrc = TryFetchQQMusicLrcRaw(t, a);
            if (!lrc.empty()) return lrc;
        }

        lrc = TryFetchKugouLrcRaw(t, a, durationSec, &matchedDur);
        if (!lrc.empty()) return lrc;

        if (!preferQQFirst) {
            lrc = TryFetchQQMusicLrcRaw(t, a);
            if (!lrc.empty()) return lrc;
        }
        if (!preferNetEaseFirst) {
            lrc = TryFetchNetEaseLrcRaw(t, a, &matchedDur);
            if (!lrc.empty()) return lrc;
        }

        return TryFetchLrclibLrcRaw(t, a, &matchedDur);
    };

    std::wstring foundRaw = tryAllEngines(cleanTitle, cleanArtist);
    if (foundRaw.empty() && !cleanArtist.empty()) {
        foundRaw = tryAllEngines(cleanTitle, L"");
    }

    auto parsed = ParseSyncedLrc(foundRaw);
    if (matchedDur <= 1.0 && !parsed.empty() && parsed.back().timeSec > 15.0) {
        matchedDur = parsed.back().timeSec + 10.0;
    }
    if (outMatchedDurationSec && matchedDur > 1.0) {
        *outMatchedDurationSec = matchedDur;
    }
    if (HasValidSyncedLyricBody(parsed) && !cachePath.empty()) {
        try {
            std::wstring toCache = foundRaw;
            if (matchedDur > 1.0) {
                wchar_t durTag[64]{};
                swprintf_s(durTag, L"[macdock_duration:%.2f]\n", matchedDur);
                toCache = std::wstring(durTag) + toCache;
            }
            const std::string outUtf8 = WideToUtf8Str(toCache);
            const std::wstring finalPath = cachePath.wstring();
            const std::wstring tmpPath = finalPath + L".tmp." + std::to_wstring(GetCurrentThreadId());
            bool wroteOk = false;
            {
                std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
                if (ofs.is_open()) {
                    ofs.write(outUtf8.data(), static_cast<std::streamsize>(outUtf8.size()));
                    ofs.flush();
                    wroteOk = ofs.good();
                }
            }
            if (wroteOk) {
                if (!MoveFileExW(tmpPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    DeleteFileW(tmpPath.c_str());
                }
            } else {
                DeleteFileW(tmpPath.c_str());
            }
        } catch (...) {
        }
    }
    return parsed;
#endif
}

}  // namespace universal_lyrics
