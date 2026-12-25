#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace file_search_logic {

enum class QuickSearchMode : int {
    Files = 0,
    Clipboard = 1,
};

enum class FileCategory : uint8_t {
    All = 0,       // 全部（同时也作为索引条目中未归入特定类的普通文件标记）
    Folder = 1,    // 文件夹
    Document = 2,  // 文档
    Image = 3,     // 图片
    Media = 4,     // 音视频
    Archive = 5,   // 压缩包
    Program = 6,   // 程序
};

inline constexpr int kFileCategoryCount = 7;

inline const wchar_t* FileCategoryLabel(FileCategory cat) {
    switch (cat) {
        case FileCategory::All:      return L"全部";
        case FileCategory::Folder:   return L"文件夹";
        case FileCategory::Document: return L"文档";
        case FileCategory::Image:    return L"图片";
        case FileCategory::Media:    return L"音视频";
        case FileCategory::Archive:  return L"压缩包";
        case FileCategory::Program:  return L"程序";
    }
    return L"全部";
}

inline char AsciiLowerByte(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline std::string AsciiLowerCopy(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = AsciiLowerByte(s[i]);
    }
    return out;
}

inline std::wstring WideLowerCopy(std::wstring_view s) {
    std::wstring out(s.size(), L'\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<wchar_t>(towlower(s[i]));
    }
    return out;
}

inline constexpr size_t kMaxExtensionBytes = 16;

inline std::string_view ExtractExtViewUtf8(std::string_view name) {
    const size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return {};
    }
    const std::string_view ext = name.substr(dot + 1);
    if (ext.size() > kMaxExtensionBytes) return {};
    return ext;
}

inline bool EqualsExtLower(std::string_view rawExt, const char* targetLower) {
    size_t i = 0;
    for (; i < rawExt.size() && targetLower[i] != '\0'; ++i) {
        if (AsciiLowerByte(rawExt[i]) != targetLower[i]) return false;
    }
    return i == rawExt.size() && targetLower[i] == '\0';
}

inline FileCategory ClassifyFileCategory(std::string_view nameUtf8, bool isDir) {
    if (isDir) return FileCategory::Folder;
    const std::string_view ext = ExtractExtViewUtf8(nameUtf8);
    if (ext.empty()) return FileCategory::All;

    char buf[kMaxExtensionBytes]{};
    const size_t n = ext.size();
    for (size_t i = 0; i < n; ++i) buf[i] = AsciiLowerByte(ext[i]);
    const std::string_view e(buf, n);

    // 压缩包
    static constexpr const char* kArchiveExts[] = {
        "zip", "rar", "7z", "tar", "gz", "bz2", "xz", "tgz", "zst", "iso", "cab", "wim", "dmg", "pkg", "lz4",
    };
    for (const char* x : kArchiveExts) {
        if (e == x) return FileCategory::Archive;
    }

    // 图片
    static constexpr const char* kImageExts[] = {
        "png", "jpg", "jpeg", "webp", "gif", "bmp", "ico", "svg", "psd", "ai", "heic", "heif",
        "tif", "tiff", "avif", "raw", "cr2", "nef", "arw", "dng", "tga", "exr",
    };
    for (const char* x : kImageExts) {
        if (e == x) return FileCategory::Image;
    }

    // 音视频
    static constexpr const char* kMediaExts[] = {
        "mp4", "mkv", "mov", "avi", "webm", "flv", "wmv", "m4v", "ts", "m2ts", "mpg", "mpeg", "rmvb", "3gp",
        "mp3", "flac", "wav", "aac", "m4a", "ogg", "opus", "wma", "ape", "mid", "midi",
    };
    for (const char* x : kMediaExts) {
        if (e == x) return FileCategory::Media;
    }

    // 程序
    static constexpr const char* kProgramExts[] = {
        "exe", "msi", "msix", "appx", "lnk", "bat", "cmd", "com", "scr", "jar", "apk", "ps1", "vbs",
    };
    for (const char* x : kProgramExts) {
        if (e == x) return FileCategory::Program;
    }

    // 文档与代码
    static constexpr const char* kDocExts[] = {
        "pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "md", "markdown", "csv", "rtf",
        "wps", "et", "dps", "epub", "odt", "ods", "odp", "json", "xml", "yaml", "yml", "ini", "toml",
        "log", "c", "cc", "cpp", "h", "hpp", "py", "js", "ts", "tsx", "jsx", "go", "rs", "java",
        "cs", "html", "htm", "css", "scss", "sql", "sh", "tex", "srt", "ass", "vtt",
    };
    for (const char* x : kDocExts) {
        if (e == x) return FileCategory::Document;
    }

    return FileCategory::All;
}

// 高速 ASCII 大小写无关子串查找（兼容 UTF-8 中文精确字节匹配，零内存分配）
inline size_t FindAsciiCaseInsensitive(std::string_view haystack, std::string_view needleLower) {
    const size_t nLen = needleLower.size();
    if (nLen == 0) return 0;
    if (haystack.size() < nLen) return std::string_view::npos;

    const char first = needleLower[0];
    const bool firstIsAlpha = (first >= 'a' && first <= 'z');
    const char firstUpper = firstIsAlpha ? static_cast<char>(first - ('a' - 'A')) : first;
    const size_t limit = haystack.size() - nLen;

    for (size_t i = 0; i <= limit; ++i) {
        const char ch = haystack[i];
        if (ch != first && (!firstIsAlpha || ch != firstUpper)) continue;
        size_t j = 1;
        for (; j < nLen; ++j) {
            if (AsciiLowerByte(haystack[i + j]) != needleLower[j]) break;
        }
        if (j == nLen) return i;
    }
    return std::string_view::npos;
}

inline bool EqualsAsciiCaseInsensitive(std::string_view a, std::string_view bLower) {
    if (a.size() != bLower.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLowerByte(a[i]) != bLower[i]) return false;
    }
    return true;
}

// UTF-8 文件名中的 ? 消耗一个码点；* 回溯时也只停在码点边界。
inline size_t NextUtf8Offset(std::string_view text, size_t offset) {
    if (offset >= text.size()) return text.size();
    ++offset;
    while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xC0u) == 0x80u) ++offset;
    return offset;
}

inline bool WildcardMatchAsciiCaseInsensitive(std::string_view text, std::string_view patLower) {
    size_t ti = 0;
    size_t pi = 0;
    size_t starPi = std::string_view::npos;
    size_t starTi = 0;
    while (ti < text.size()) {
        if (pi < patLower.size() && patLower[pi] == '?') {
            ti = NextUtf8Offset(text, ti);
            ++pi;
        } else if (pi < patLower.size() && patLower[pi] == '*') {
            starPi = pi++;
            starTi = ti;
        } else if (pi < patLower.size() && AsciiLowerByte(text[ti]) == patLower[pi]) {
            ++ti;
            ++pi;
        } else if (starPi != std::string_view::npos) {
            pi = starPi + 1;
            starTi = NextUtf8Offset(text, starTi);
            ti = starTi;
        } else {
            return false;
        }
    }
    while (pi < patLower.size() && patLower[pi] == '*') ++pi;
    return pi == patLower.size();
}

struct QueryTerm {
    std::string textLower;
    bool negated = false;
    bool isWildcard = false;
    bool matchPath = false;
};

struct ParsedFileQuery {
    std::vector<QueryTerm> terms;
    std::vector<std::string> requiredExts;
    std::vector<std::string> excludedExts;
    bool hasPathTerms = false;
    bool hasNameOnlyPositive = false;
    bool isEmpty = true;
};

inline void AppendExtList(std::string_view listRaw, std::vector<std::string>& out) {
    size_t pos = 0;
    while (pos < listRaw.size()) {
        size_t sep = listRaw.find_first_of(";,|", pos);
        if (sep == std::string_view::npos) sep = listRaw.size();
        std::string_view item = listRaw.substr(pos, sep - pos);
        while (!item.empty() && item.front() == '.') item.remove_prefix(1);
        if (!item.empty() && item.size() <= kMaxExtensionBytes) {
            out.push_back(AsciiLowerCopy(item));
        }
        pos = sep + 1;
    }
}

inline ParsedFileQuery ParseFileQuery(std::string_view rawUtf8) {
    ParsedFileQuery q{};
    std::vector<std::string> rawTokens;
    size_t i = 0;
    while (i < rawUtf8.size()) {
        while (i < rawUtf8.size() && (rawUtf8[i] == ' ' || rawUtf8[i] == '\t')) ++i;
        if (i >= rawUtf8.size()) break;

        std::string tok;
        bool inQuotes = false;
        while (i < rawUtf8.size()) {
            const char c = rawUtf8[i];
            if (c == '"') {
                inQuotes = !inQuotes;
                ++i;
                continue;
            }
            if (!inQuotes && (c == ' ' || c == '\t')) break;
            tok.push_back(c);
            ++i;
        }
        if (!tok.empty()) rawTokens.push_back(std::move(tok));
    }

    for (auto& tok : rawTokens) {
        bool neg = false;
        std::string_view sv(tok);
        if (!sv.empty() && sv.front() == '!') {
            neg = true;
            sv.remove_prefix(1);
        }
        if (sv.empty()) continue;

        if (sv.size() > 4 && AsciiLowerByte(sv[0]) == 'e' && AsciiLowerByte(sv[1]) == 'x' &&
            AsciiLowerByte(sv[2]) == 't' && sv[3] == ':') {
            AppendExtList(sv.substr(4), neg ? q.excludedExts : q.requiredExts);
            continue;
        }

        QueryTerm t{};
        t.negated = neg;
        t.textLower = AsciiLowerCopy(sv);
        for (char& ch : t.textLower) {
            if (ch == '/') ch = '\\';
        }
        t.matchPath = (t.textLower.find('\\') != std::string::npos);
        t.isWildcard = (t.textLower.find('*') != std::string::npos ||
                        t.textLower.find('?') != std::string::npos);
        if (t.matchPath) q.hasPathTerms = true;
        if (!t.negated && !t.matchPath) q.hasNameOnlyPositive = true;
        q.terms.push_back(std::move(t));
    }

    q.isEmpty = q.terms.empty() && q.requiredExts.empty() && q.excludedExts.empty();
    return q;
}

inline bool MatchesExtFilter(std::string_view nameUtf8, bool isDir, const ParsedFileQuery& q) {
    if (q.requiredExts.empty() && q.excludedExts.empty()) return true;
    if (isDir) return q.requiredExts.empty();

    const std::string_view ext = ExtractExtViewUtf8(nameUtf8);
    if (!q.requiredExts.empty()) {
        if (ext.empty()) return false;
        bool ok = false;
        for (const auto& req : q.requiredExts) {
            if (EqualsAsciiCaseInsensitive(ext, req)) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    if (!q.excludedExts.empty() && !ext.empty()) {
        for (const auto& ex : q.excludedExts) {
            if (EqualsAsciiCaseInsensitive(ext, ex)) return false;
        }
    }
    return true;
}

inline bool MatchesNameOnlyTerms(std::string_view nameUtf8, const ParsedFileQuery& q, int& outScore) {
    int score = 0;
    for (const auto& t : q.terms) {
        if (t.matchPath) continue;
        bool matched = false;
        size_t pos = std::string_view::npos;
        if (t.isWildcard) {
            matched = WildcardMatchAsciiCaseInsensitive(nameUtf8, t.textLower);
            if (matched) pos = 0;
        } else {
            pos = FindAsciiCaseInsensitive(nameUtf8, t.textLower);
            matched = (pos != std::string_view::npos);
        }

        if (t.negated) {
            if (matched) return false;
        } else {
            if (!matched) return false;
            if (!t.isWildcard) {
                if (pos == 0) {
                    if (nameUtf8.size() == t.textLower.size()) {
                        score += 420;
                    } else if (nameUtf8.size() > t.textLower.size() && nameUtf8[t.textLower.size()] == '.') {
                        score += 340;
                    } else {
                        score += 220;
                    }
                } else {
                    const char prev = nameUtf8[pos - 1];
                    const bool boundary = (prev == ' ' || prev == '_' || prev == '-' || prev == '.' ||
                                           prev == '(' || prev == '[');
                    score += boundary ? 140 : 80;
                }
            } else {
                score += 180;
            }
        }
    }
    const int lenPenalty = static_cast<int>(std::min<size_t>(nameUtf8.size(), 64));
    outScore = score + (64 - lenPenalty);
    return true;
}

inline bool MatchesPathTerms(std::string_view fullPathUtf8, const ParsedFileQuery& q, int& inOutScore) {
    if (!q.hasPathTerms) return true;
    for (const auto& t : q.terms) {
        if (!t.matchPath) continue;
        const bool matched = t.isWildcard
                                 ? WildcardMatchAsciiCaseInsensitive(fullPathUtf8, t.textLower)
                                 : (FindAsciiCaseInsensitive(fullPathUtf8, t.textLower) != std::string_view::npos);
        if (t.negated) {
            if (matched) return false;
        } else {
            if (!matched) return false;
            inOutScore += 160;
        }
    }
    return true;
}

inline int PathRelevanceBonusUtf8(std::string_view fullPathUtf8) {
    int bonus = 0;
    // 降低系统/缓存/构建依赖目录权重，优先展示用户工作目录与常见文件夹
    if (FindAsciiCaseInsensitive(fullPathUtf8, "\\windows\\winsxs") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\$recycle.bin") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\system volume information") != std::string_view::npos) {
        return -240;
    }
    if (FindAsciiCaseInsensitive(fullPathUtf8, "\\windows\\") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\appdata\\local\\temp") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\node_modules\\") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\.git\\objects\\") != std::string_view::npos) {
        bonus -= 140;
    } else if (FindAsciiCaseInsensitive(fullPathUtf8, "\\appdata\\") != std::string_view::npos ||
               FindAsciiCaseInsensitive(fullPathUtf8, "\\programdata\\") != std::string_view::npos) {
        bonus -= 60;
    }

    if (FindAsciiCaseInsensitive(fullPathUtf8, "\\desktop\\") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\downloads\\") != std::string_view::npos ||
        FindAsciiCaseInsensitive(fullPathUtf8, "\\documents\\") != std::string_view::npos) {
        bonus += 70;
    }

    // 路径越浅轻微加分
    int depth = 0;
    for (char c : fullPathUtf8) {
        if (c == '\\') ++depth;
    }
    bonus += std::max(0, 24 - depth * 3);
    return bonus;
}

// 格式化带千分位逗号的计数（如 2,746,801）
inline std::wstring FormatCountWithCommas(uint64_t value) {
    const std::wstring raw = std::to_wstring(value);
    std::wstring out;
    out.reserve(raw.size() + raw.size() / 3);
    const size_t n = raw.size();
    for (size_t i = 0; i < n; ++i) {
        if (i > 0 && ((n - i) % 3 == 0)) out.push_back(L',');
        out.push_back(raw[i]);
    }
    return out;
}

inline std::wstring FormatFileSizeSmart(uint64_t bytes, bool isDir) {
    if (isDir) return L"文件夹";
    wchar_t buf[48]{};
    if (bytes < 1024ULL) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

inline std::wstring FormatLocalTimeSmart(const SYSTEMTIME& localSt, const SYSTEMTIME& nowLocal) {
    wchar_t buf[64]{};
    if (localSt.wYear == 0) return {};

    // 计算距今天数差（用于「今天 / 昨天」）
    auto toDayNumber = [](const SYSTEMTIME& st) -> int64_t {
        FILETIME ft{};
        SYSTEMTIME midnight = st;
        midnight.wHour = 0;
        midnight.wMinute = 0;
        midnight.wSecond = 0;
        midnight.wMilliseconds = 0;
        if (!SystemTimeToFileTime(&midnight, &ft)) return 0;
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        return static_cast<int64_t>(u.QuadPart / 864000000000ULL);
    };

    const int64_t diffDays = toDayNumber(nowLocal) - toDayNumber(localSt);
    if (diffDays == 0) {
        swprintf_s(buf, L"今天 %02u:%02u", localSt.wHour, localSt.wMinute);
    } else if (diffDays == 1) {
        swprintf_s(buf, L"昨天 %02u:%02u", localSt.wHour, localSt.wMinute);
    } else if (localSt.wYear == nowLocal.wYear) {
        swprintf_s(buf, L"%u月%u日 %02u:%02u", localSt.wMonth, localSt.wDay, localSt.wHour, localSt.wMinute);
    } else {
        swprintf_s(buf, L"%u/%u/%u", localSt.wYear, localSt.wMonth, localSt.wDay);
    }
    return buf;
}

inline std::wstring FormatFileTimeSmart(FILETIME ftUtc, const SYSTEMTIME& nowLocal) {
    if (ftUtc.dwLowDateTime == 0 && ftUtc.dwHighDateTime == 0) return {};
    FILETIME ftLocal{};
    SYSTEMTIME stLocal{};
    if (!FileTimeToLocalFileTime(&ftUtc, &ftLocal) || !FileTimeToSystemTime(&ftLocal, &stLocal)) {
        return {};
    }
    return FormatLocalTimeSmart(stLocal, nowLocal);
}

// 纯函数双击 Ctrl 状态机（零误触：拦截 Ctrl+C/V/Shift/Alt/点击、拦截长按下蹲、带防连发冷却）
class DoubleCtrlDetector {
public:
    enum class Event {
        CtrlDown,
        CtrlUp,
        OtherKey,
        MouseClick,
    };

    static constexpr uint64_t kDefaultMaxHoldMs = 280;
    static constexpr uint64_t kDefaultDoubleTapWindowMs = 360;
    static constexpr uint64_t kDefaultCooldownMs = 320;

    void Reset() {
        m_ctrlDown = false;
        m_dirtied = false;
        m_downMs = 0;
        m_firstTapUpMs = 0;
    }

    bool Process(Event ev, uint64_t nowMs) {
        switch (ev) {
            case Event::OtherKey:
            case Event::MouseClick:
                if (m_ctrlDown) {
                    m_dirtied = true;
                }
                m_firstTapUpMs = 0;
                return false;

            case Event::CtrlDown:
                if (!m_ctrlDown) {
                    m_ctrlDown = true;
                    m_dirtied = false;
                    m_downMs = nowMs;
                    if (m_firstTapUpMs != 0 && nowMs >= m_firstTapUpMs &&
                        (nowMs - m_firstTapUpMs) > kDefaultDoubleTapWindowMs) {
                        m_firstTapUpMs = 0;
                    }
                }
                return false;

            case Event::CtrlUp:
                if (!m_ctrlDown) return false;
                m_ctrlDown = false;
                const bool heldTooLong = (nowMs >= m_downMs) && ((nowMs - m_downMs) > kDefaultMaxHoldMs);
                if (m_dirtied || heldTooLong) {
                    m_dirtied = false;
                    m_firstTapUpMs = 0;
                    return false;
                }

                if (m_firstTapUpMs != 0 && nowMs >= m_firstTapUpMs &&
                    (nowMs - m_firstTapUpMs) <= kDefaultDoubleTapWindowMs) {
                    m_firstTapUpMs = 0;
                    if (m_lastTriggerMs != 0 && nowMs >= m_lastTriggerMs &&
                        (nowMs - m_lastTriggerMs) < kDefaultCooldownMs) {
                        return false;
                    }
                    m_lastTriggerMs = nowMs;
                    return true;
                }

                m_firstTapUpMs = nowMs;
                return false;
        }
        return false;
    }

private:
    bool m_ctrlDown = false;
    bool m_dirtied = false;
    uint64_t m_downMs = 0;
    uint64_t m_firstTapUpMs = 0;
    uint64_t m_lastTriggerMs = 0;
};

// 智能场景识别：根据前台焦点窗口自动判断「搜全盘文件」还是「搜剪贴板」
struct ForegroundContext {
    std::wstring classNameLower;
    std::wstring exeNameLower;
    bool hasWin32Caret = false;
    bool uiaEditableFocus = false;
    bool uiaKnownNonEditable = false;
    bool isDesktopOrShell = false;
    bool isExplorerWindow = false;
    bool isFileDialog = false;
};

inline bool IsTextCentricAppExe(const std::wstring& exeLower) {
    static constexpr const wchar_t* kApps[] = {
        L"weixin.exe",      L"wechat.exe",          L"qq.exe",       L"tim.exe",
        L"dingtalk.exe",    L"feishu.exe",          L"lark.exe",     L"wxwork.exe",
        L"telegram.exe",    L"discord.exe",         L"slack.exe",    L"teams.exe",
        L"ms-teams.exe",    L"notepad.exe",         L"notepad++.exe", L"winword.exe",
        L"excel.exe",       L"powerpnt.exe",        L"wps.exe",      L"et.exe",
        L"wpp.exe",         L"onenote.exe",         L"code.exe",     L"cursor.exe",
        L"antigravity.exe", L"devenv.exe",          L"rider64.exe",  L"idea64.exe",
        L"pycharm64.exe",   L"clion64.exe",         L"goland64.exe", L"webstorm64.exe",
        L"sublime_text.exe", L"typora.exe",         L"obsidian.exe", L"notion.exe",
        L"windowsterminal.exe", L"cmd.exe",         L"powershell.exe", L"pwsh.exe",
        L"foxmail.exe",     L"outlook.exe",         L"olk.exe",      L"thunderbird.exe",
    };
    for (const wchar_t* a : kApps) {
        if (exeLower == a) return true;
    }
    return false;
}

inline QuickSearchMode DecideInitialSearchMode(const ForegroundContext& ctx) {
    // 1. 桌面空白处或系统文件打开/保存对话框：优先全盘搜文件
    if (ctx.isDesktopOrShell || ctx.isFileDialog) {
        return QuickSearchMode::Files;
    }

    // 2. 明确检测到活动文本光标或 UIA 可编辑输入框（含浏览器输入框、聊天框、编辑器、资源管理器重命名/地址栏）：自动进剪贴板
    if (ctx.hasWin32Caret || ctx.uiaEditableFocus) {
        return QuickSearchMode::Clipboard;
    }

    // 3. 文件资源管理器（且当前未在编辑重命名/地址栏）：自动进全盘文件
    if (ctx.isExplorerWindow) {
        return QuickSearchMode::Files;
    }

    // 4. UIA 明确回报当前焦点为不可编辑区域（如浏览器浏览网页空白处、看图、播放器、游戏大厅等）：进全盘文件
    if (ctx.uiaKnownNonEditable) {
        return QuickSearchMode::Files;
    }

    // 5. 兜底：对于自绘框架未暴露 Win32 Caret/UIA 的聊天与编辑软件（如微信/QQ/终端/IDE），进剪贴板；其余默认搜文件
    if (IsTextCentricAppExe(ctx.exeNameLower)) {
        return QuickSearchMode::Clipboard;
    }
    return QuickSearchMode::Files;
}

}  // namespace file_search_logic
