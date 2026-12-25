#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <string>
#include <unordered_set>
#include <vector>

namespace notif_layout {

// 便签至少留出 100 DIP。空间不足时上方月历和仪表区域可独立滚动。
inline float NoteCardTop(float panelHeight) {
    return std::clamp(panelHeight - 100.0f, 132.0f, 472.0f);
}

struct CardMeasureInput {
    uint64_t id = 0;
    size_t itemIndex = 0;
    bool hasBody = false;
    // DirectWrite 实测正文高度（DIP，未裁剪前）；<=0 时表示无正文
    float measuredBodyHeightDip = 0.0f;
};

struct CardLayoutBox {
    uint64_t id = 0;
    size_t itemIndex = 0;
    float xDip = 0.0f;
    float yDip = 0.0f;
    float wDip = 0.0f;
    float hDip = 0.0f;
    float bodyTopOffsetDip = 48.0f;
    float bodyHeightDip = 0.0f;
    bool visible = false;
};

struct ListLayoutResult {
    std::vector<CardLayoutBox> cards;
    float totalContentHeightDip = 0.0f;
    float maxScrollDip = 0.0f;
    float clampedScrollDip = 0.0f;
};

constexpr float kHeaderAndTitleDip = 48.0f;  // 顶部应用行 (26) + 标题行 (20) + 间距 (2)
constexpr float kBottomPadDip = 10.0f;
constexpr float kCardGapDip = 8.0f;
constexpr float kMinNoBodyCardHDip = 64.0f;
constexpr float kSingleLineBodyDip = 17.5f;
constexpr float kMaxBodyHeightDip = 54.0f;  // 最多完整展示 3 行正文（约 3 * 17.5），超出截断显示省略号

// 将长通知正文中的连续回车/空白收敛，避免单条邮件因空行撑爆卡片或破坏横幅单行展示。
inline std::wstring NormalizePreviewBody(const std::wstring& raw, bool singleLine) {
    std::wstring out;
    out.reserve(raw.size());
    bool lastWasSpace = false;
    int consecutiveNewlines = 0;
    for (wchar_t ch : raw) {
        if (ch == L'\r') continue;
        if (ch == L'\n' || ch == L'\t') {
            if (singleLine) {
                if (!out.empty() && !lastWasSpace) {
                    out.push_back(L' ');
                    lastWasSpace = true;
                }
            } else {
                if (out.empty()) continue;
                if (ch == L'\t') {
                    if (!lastWasSpace) {
                        out.push_back(L' ');
                        lastWasSpace = true;
                    }
                } else if (consecutiveNewlines == 0) {
                    out.push_back(L'\n');
                    ++consecutiveNewlines;
                    lastWasSpace = true;
                }
            }
            continue;
        }
        if (ch == L' ') {
            if (!out.empty() && !lastWasSpace) {
                out.push_back(L' ');
                lastWasSpace = true;
            }
            continue;
        }
        out.push_back(ch);
        lastWasSpace = false;
        consecutiveNewlines = 0;
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\n')) out.pop_back();
    return out;
}

inline float ComputeCardBodyHeightDip(bool hasBody, float measuredBodyHeightDip) {
    if (!hasBody || measuredBodyHeightDip <= 0.5f) return 0.0f;
    return std::clamp(std::ceil(measuredBodyHeightDip + 2.0f), kSingleLineBodyDip, kMaxBodyHeightDip);
}

inline float ComputeCardTotalHeightDip(bool hasBody, float measuredBodyHeightDip) {
    const float bodyH = ComputeCardBodyHeightDip(hasBody, measuredBodyHeightDip);
    if (bodyH <= 0.5f) return kMinNoBodyCardHDip;
    return kHeaderAndTitleDip + bodyH + kBottomPadDip;
}

inline ListLayoutResult ComputeListLayout(const std::vector<CardMeasureInput>& items, float cardXDip,
                                          float cardWDip, float viewportTopDip, float viewportBottomDip,
                                          float requestedScrollDip, float gapDip = kCardGapDip) {
    ListLayoutResult res;
    res.cards.reserve(items.size());

    float totalH = 0.0f;
    std::vector<float> bodyHeights(items.size(), 0.0f);
    std::vector<float> cardHeights(items.size(), 0.0f);
    for (size_t i = 0; i < items.size(); ++i) {
        bodyHeights[i] = ComputeCardBodyHeightDip(items[i].hasBody, items[i].measuredBodyHeightDip);
        cardHeights[i] = ComputeCardTotalHeightDip(items[i].hasBody, items[i].measuredBodyHeightDip);
        totalH += cardHeights[i];
        if (i + 1 < items.size()) totalH += gapDip;
    }

    const float viewportH = std::max(1.0f, viewportBottomDip - viewportTopDip);
    res.totalContentHeightDip = totalH;
    res.maxScrollDip = std::max(0.0f, totalH - viewportH + 4.0f);
    res.clampedScrollDip = std::clamp(requestedScrollDip, 0.0f, res.maxScrollDip);

    float yDip = viewportTopDip - res.clampedScrollDip;
    for (size_t i = 0; i < items.size(); ++i) {
        CardLayoutBox box;
        box.id = items[i].id;
        box.itemIndex = items[i].itemIndex;
        box.xDip = cardXDip;
        box.yDip = yDip;
        box.wDip = cardWDip;
        box.hDip = cardHeights[i];
        box.bodyTopOffsetDip = kHeaderAndTitleDip;
        box.bodyHeightDip = bodyHeights[i];
        box.visible = (yDip + box.hDip >= viewportTopDip - 4.0f) && (yDip <= viewportBottomDip + 4.0f);
        res.cards.push_back(box);
        yDip += box.hDip + gapDip;
    }

    return res;
}

// ----------------------------------------------------------------------------
// 通知去重指纹、持久化清除过滤（根治 #6 循环加载）与微信多窗口物理抖动识别（#7）
// ----------------------------------------------------------------------------

inline uint64_t ComputeNotificationFingerprint(const std::wstring& appName, const std::wstring& title,
                                               const std::wstring& body, const std::wstring& timeText) {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](const std::wstring& s) {
        for (wchar_t ch : s) {
            h ^= static_cast<uint64_t>(ch);
            h *= 1099511628211ull;
        }
        h ^= 0xFFull;
        h *= 1099511628211ull;
    };
    mix(appName);
    mix(title);
    mix(body);
    mix(timeText);
    return h == 0 ? 1ull : h;
}

// 统一按到达时间戳降序排序（最新消息永远置顶，同时间戳按 ID 降序保持稳定顺序）
template <typename Container>
inline void SortNotificationsNewestFirst(Container& items) {
    std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.arrivalFileTime != b.arrivalFileTime) {
            return a.arrivalFileTime > b.arrivalFileTime;
        }
        return a.id > b.id;
    });
}

inline bool ShouldSuppressNotification(uint64_t id, uint64_t fingerprint, int64_t arrivalFileTime,
                                       const std::unordered_set<uint64_t>& dismissedIds,
                                       const std::unordered_set<uint64_t>& dismissedFingerprints,
                                       int64_t clearedBeforeFileTime) {
    if (id != 0 && dismissedIds.count(id) > 0) return true;
    if (fingerprint != 0 && dismissedFingerprints.count(fingerprint) > 0) return true;
    if (clearedBeforeFileTime > 0 && arrivalFileTime > 0 && arrivalFileTime <= clearedBeforeFileTime) {
        return true;
    }
    return false;
}

struct WindowShakeSampleState {
    bool initialized = false;
    int lastLeft = 0;
    int lastTop = 0;
    int width = 0;
    int height = 0;
    int lastSignX = 0;
    int lastSignY = 0;
    int reversals = 0;
    uint64_t lastTickMs = 0;
    uint64_t windowStartMs = 0;
    uint64_t lastAlertMs = 0;
};

// 检测微信/QQ等聊天窗口的物理抖动（短时间内无鼠标拖拽且宽高不变的高频往返位移）
inline bool FeedWindowShakeSample(WindowShakeSampleState& st, int left, int top, int width, int height,
                                  uint64_t tickMs, bool mouseButtonDown) {
    if (mouseButtonDown || width <= 40 || height <= 40) {
        st.initialized = true;
        st.lastLeft = left;
        st.lastTop = top;
        st.width = width;
        st.height = height;
        st.lastSignX = 0;
        st.lastSignY = 0;
        st.reversals = 0;
        st.lastTickMs = tickMs;
        return false;
    }

    if (!st.initialized || width != st.width || height != st.height) {
        st.initialized = true;
        st.lastLeft = left;
        st.lastTop = top;
        st.width = width;
        st.height = height;
        st.lastSignX = 0;
        st.lastSignY = 0;
        st.reversals = 0;
        st.lastTickMs = tickMs;
        return false;
    }

    const int dx = left - st.lastLeft;
    const int dy = top - st.lastTop;
    const int stepDist = std::abs(dx) + std::abs(dy);
    if (stepDist == 0) return false;

    const uint64_t dt = (tickMs >= st.lastTickMs) ? (tickMs - st.lastTickMs) : 0;
    st.lastLeft = left;
    st.lastTop = top;
    st.lastTickMs = tickMs;

    const int signX = (dx > 0) ? 1 : (dx < 0 ? -1 : 0);
    const int signY = (dy > 0) ? 1 : (dy < 0 ? -1 : 0);
    const bool rapidSmallStep = (dt <= 200) && (stepDist >= 2) && (stepDist <= 84);
    const bool reversedX = (signX != 0 && st.lastSignX != 0 && signX != st.lastSignX);
    const bool reversedY = (signY != 0 && st.lastSignY != 0 && signY != st.lastSignY);

    if (rapidSmallStep) {
        if (st.reversals == 0) {
            st.windowStartMs = tickMs;
            st.reversals = 1;
        } else if ((reversedX || reversedY) && (tickMs - st.windowStartMs <= 800)) {
            ++st.reversals;
        } else if (tickMs - st.windowStartMs > 800) {
            st.windowStartMs = tickMs;
            st.reversals = 1;
        }
    } else {
        st.reversals = 0;
    }

    if (signX != 0) st.lastSignX = signX;
    if (signY != 0) st.lastSignY = signY;

    if (st.reversals >= 4) {
        st.reversals = 0;
        if (st.lastAlertMs == 0 || tickMs - st.lastAlertMs >= 3200) {
            st.lastAlertMs = tickMs;
            return true;
        }
    }
    return false;
}

inline bool IsWeChatProcessPath(const std::wstring& exeLower) {
    const auto slash = exeLower.find_last_of(L"\\/");
    const auto name = exeLower.substr(slash == std::wstring::npos ? 0 : slash + 1);
    return _wcsicmp(name.c_str(), L"weixin.exe") == 0 || _wcsicmp(name.c_str(), L"wechat.exe") == 0 ||
           _wcsicmp(name.c_str(), L"wechatappex.exe") == 0;
}

// 判断某个窗口类名与标题是否属于后台托盘回调窗、自绘右键菜单窗、提示气泡或隐藏辅助窗：
// 绝不允许此类内部窗口触发菜单栏红点闪烁或伪造 "[WxTrayIconMessageWindow] 发来新消息" 假通知！
inline bool IsInternalTrayOrAuxiliaryWindow(const std::wstring& className, const std::wstring& windowTitle,
                                            bool isVisible) {
    if (!isVisible) return true;
    auto containsCI = [](const std::wstring& hay, const wchar_t* needle) -> bool {
        if (!needle || !needle[0]) return false;
        const size_t nlen = wcslen(needle);
        if (hay.size() < nlen) return false;
        for (size_t i = 0; i + nlen <= hay.size(); ++i) {
            if (_wcsnicmp(hay.c_str() + i, needle, nlen) == 0) return true;
        }
        return false;
    };
    if (className == L"#32768" || className == L"ToastWnd" || className == L"WeChatNotifyWndForPC" ||
        className == L"SysShadow" || className == L"tooltips_class32" ||
        className == L"tray_icon_app" || className == L"TRAY_CLASS" ||
        className == L"Electron_NotifyIconHostWindow" || className == L"Chrome_StatusTrayWindow") {
        return true;
    }
    if (containsCI(className, L"TrayIcon") || containsCI(className, L"tray_icon") ||
        containsCI(className, L"NotifyIcon") || containsCI(className, L"StatusTray") ||
        containsCI(className, L"MessageWindow") || containsCI(className, L"Popup") ||
        containsCI(className, L"ToolTip") || containsCI(className, L"Shadow")) {
        return true;
    }
    if (containsCI(windowTitle, L"TrayIcon") || containsCI(windowTitle, L"MessageWindow") ||
        containsCI(windowTitle, L"NotifyIcon") ||
        containsCI(windowTitle, L"CA4BDE8A-7139-44FE-96B2-9CF79E381B20")) {
        return true;
    }
    return false;
}

inline void FormatWeChatWindowNotification(const std::wstring& rawWindowTitle, bool isShake,
                                           std::wstring& outAppName, std::wstring& outTitle,
                                           std::wstring& outBody) {
    std::wstring clean = NormalizePreviewBody(rawWindowTitle, true);
    const bool isGenericMain = clean.empty() || clean == L"微信" || clean == L"WeChat" ||
                               clean == L"Weixin" || clean == L"微信测试版";
    if (isGenericMain) {
        outAppName = L"微信";
        outTitle = isShake ? L"💬 微信主窗口抖动新消息提醒" : L"💬 微信主窗口收到新消息";
        outBody = L"微信未提供消息预览，点击查看";
    } else {
        outAppName = L"微信 · 独立聊天窗";
        outTitle = L"💬 [" + clean + (isShake ? L"] 窗口抖动提醒" : L"] 发来新消息");
        outBody = L"消息来源窗口：「" + clean + L"」· 点击立即切换至该聊天窗口";
    }
}

// ----------------------------------------------------------------------------
// iOS 26 / iPhone 桌面风格未读消息红点数字角标格式化与几何计算（#4）
// ----------------------------------------------------------------------------

struct IosBadgeMetrics {
    float widthDip = 0.0f;
    float heightDip = 0.0f;
};

// 格式化角标文本：1 -> "1"，80 -> "80"，2289 -> "2,289"，>=10000 -> "9,999+"
inline std::wstring FormatIosBadgeCount(int count) {
    if (count <= 0) return L"";
    if (count >= 10000) return L"9,999+";
    if (count >= 1000) {
        const int thousands = count / 1000;
        const int rem = count % 1000;
        wchar_t buf[16]{};
        swprintf_s(buf, L"%d,%03d", thousands, rem);
        return buf;
    }
    return std::to_wstring(count);
}

// 单数字为正圆红点（如 1、5），多位数自动加宽为圆角胶囊（如 80、2,289）
inline IosBadgeMetrics ComputeIosBadgeSizeDip(int count, float baseHeightDip = 20.0f) {
    if (count <= 0) return {0.0f, 0.0f};
    const float h = std::max(14.0f, baseHeightDip);
    const float k = h / 20.0f;
    if (count < 10) return {h, h};
    if (count < 100) return {std::round(26.5f * k), h};
    if (count < 1000) return {std::round(33.0f * k), h};
    if (count < 10000) return {std::round(42.5f * k), h};
    return {std::round(47.0f * k), h};
}

// 从通知摘要或通讯软件窗口标题提取未读条数：
// - 始终识别显式“N条未读 / [N条] / 共 N 封未读”格式；
// - 当 allowLooseParenCount=true（通讯/社交/邮箱窗口标题）时，额外识别首尾 "(12)"、"（5）"、"(2,289)"。
inline int ExtractUnreadCountFromText(const std::wstring& text, bool allowLooseParenCount) {
    if (text.empty()) return 0;

    auto parseDigitsWithComma = [&](size_t start, size_t& outEnd) -> int {
        long long val = 0;
        int digits = 0;
        size_t p = start;
        while (p < text.size()) {
            const wchar_t ch = text[p];
            if (ch >= L'0' && ch <= L'9') {
                val = val * 10 + (ch - L'0');
                ++digits;
                if (val > 99999) val = 99999;
                ++p;
            } else if (ch == L',' && digits > 0 && p + 1 < text.size() && text[p + 1] >= L'0' &&
                       text[p + 1] <= L'9') {
                ++p;
            } else {
                break;
            }
        }
        outEnd = p;
        return digits > 0 ? static_cast<int>(val) : 0;
    };

    // 1. 显式条数模式："[23条]"、"您有 12 条未读"、"共 5 封未读"
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] >= L'1' && text[i] <= L'9') {
            size_t endPos = i;
            const int n = parseDigitsWithComma(i, endPos);
            if (n > 0 && endPos < text.size()) {
                size_t u = endPos;
                while (u < text.size() && text[u] == L' ') ++u;
                const std::wstring tail = text.substr(u, std::min<size_t>(6, text.size() - u));
                if (tail.rfind(L"条]", 0) == 0 || tail.rfind(L"条】", 0) == 0 ||
                    tail.rfind(L"条未读", 0) == 0 || tail.rfind(L"条新消息", 0) == 0 ||
                    tail.rfind(L"封未读", 0) == 0 || tail.rfind(L"封新邮件", 0) == 0) {
                    return n;
                }
            }
            i = (endPos > i) ? (endPos - 1) : i;
        }
    }

    if (!allowLooseParenCount) return 0;

    auto isOpenParen = [](wchar_t c) { return c == L'(' || c == L'（' || c == L'[' || c == L'【'; };
    auto matchingClose = [](wchar_t open, wchar_t close) {
        return (open == L'(' && close == L')') || (open == L'（' && close == L'）') ||
               (open == L'[' && close == L']') || (open == L'【' && close == L'】');
    };

    // Trim whitespace
    size_t first = 0;
    size_t last = text.size();
    while (first < last && text[first] == L' ') ++first;
    while (last > first && text[last - 1] == L' ') --last;
    if (first >= last) return 0;

    // 2. 前缀 "(5) Telegram"
    if (isOpenParen(text[first]) && first + 2 < last) {
        size_t endPos = first + 1;
        const int n = parseDigitsWithComma(first + 1, endPos);
        if (n > 0 && endPos < last) {
            if (text[endPos] == L'+') ++endPos;
            if (endPos < last && matchingClose(text[first], text[endPos])) {
                return n;
            }
        }
    }

    // 3. 后缀 "微信 (12)" / "QQ（80）"
    const wchar_t tailCh = text[last - 1];
    if (tailCh == L')' || tailCh == L'）' || tailCh == L']' || tailCh == L'】') {
        size_t openPos = last - 1;
        while (openPos > first && !isOpenParen(text[openPos])) {
            --openPos;
        }
        if (isOpenParen(text[openPos]) && matchingClose(text[openPos], tailCh)) {
            size_t endPos = openPos + 1;
            const int n = parseDigitsWithComma(openPos + 1, endPos);
            if (n > 0) {
                if (endPos < last - 1 && text[endPos] == L'+') ++endPos;
                if (endPos == last - 1) return n;
            }
        }
    }

    return 0;
}

inline std::wstring UnescapeXmlEntities(std::wstring s) {
    auto replaceAll = [&](const wchar_t* from, const wchar_t* to) {
        size_t pos = 0;
        const size_t flen = wcslen(from);
        const size_t tlen = wcslen(to);
        while ((pos = s.find(from, pos)) != std::wstring::npos) {
            s.replace(pos, flen, to);
            pos += tlen;
        }
    };
    replaceAll(L"&lt;", L"<");
    replaceAll(L"&gt;", L">");
    replaceAll(L"&quot;", L"\"");
    replaceAll(L"&apos;", L"'");
    replaceAll(L"&amp;", L"&");
    return s;
}

inline bool IsNavigableUriCandidate(const std::wstring& candidate) {
    if (candidate.empty() || candidate.size() > 2048) return false;
    auto startsCI = [&](const wchar_t* prefix) {
        const size_t len = wcslen(prefix);
        return candidate.size() >= len && _wcsnicmp(candidate.c_str(), prefix, len) == 0;
    };
    if (startsCI(L"https://") || startsCI(L"http://") || startsCI(L"mailto:") ||
        startsCI(L"ms-") || startsCI(L"windowsdefender:") || startsCI(L"macdock://")) {
        return true;
    }
    const size_t schemePos = candidate.find(L"://");
    if (schemePos != std::wstring::npos && schemePos >= 2 && schemePos <= 24) {
        for (size_t i = 0; i < schemePos; ++i) {
            const wchar_t ch = candidate[i];
            if (!iswalnum(ch) && ch != L'+' && ch != L'-' && ch != L'.') return false;
        }
        return true;
    }
    return false;
}

inline std::wstring ExtractHttpUrlFromText(const std::wstring& text) {
    if (text.empty()) return L"";
    size_t pos = std::wstring::npos;
    for (const wchar_t* prefix : {L"https://", L"http://"}) {
        const size_t plen = wcslen(prefix);
        for (size_t i = 0; i + plen <= text.size(); ++i) {
            if (_wcsnicmp(text.c_str() + i, prefix, plen) == 0) {
                pos = i;
                break;
            }
        }
        if (pos != std::wstring::npos) break;
    }
    if (pos == std::wstring::npos) return L"";
    size_t end = pos;
    while (end < text.size()) {
        const wchar_t ch = text[end];
        if (ch <= 32 || ch == L'"' || ch == L'\'' || ch == L'<' || ch == L'>' || ch == L'{' ||
            ch == L'}' || ch == L')' || ch == L']' || ch == L'）' || ch == L'】') {
            break;
        }
        ++end;
    }
    std::wstring url = text.substr(pos, end - pos);
    while (!url.empty() &&
           (url.back() == L'.' || url.back() == L',' || url.back() == L';' || url.back() == L'!')) {
        url.pop_back();
    }
    return url.size() > 10 ? url : L"";
}

// 从 Windows Toast XML 中提取可跳转协议链接（launch="..." 或 <action activationType="protocol" arguments="..."/>）
inline std::wstring ExtractToastLaunchUri(const std::wstring& xml) {
    if (xml.empty()) return L"";
    auto readAttrInTag = [](const std::wstring& tag, const wchar_t* attrName) -> std::wstring {
        const std::wstring needleEq = std::wstring(attrName) + L"=";
        size_t p = 0;
        while ((p = tag.find(needleEq, p)) != std::wstring::npos) {
            if (p > 0 && (iswalnum(tag[p - 1]) || tag[p - 1] == L'-' || tag[p - 1] == L'_')) {
                p += needleEq.size();
                continue;
            }
            const size_t valStart = p + needleEq.size();
            if (valStart >= tag.size()) break;
            const wchar_t quote = tag[valStart];
            if (quote != L'"' && quote != L'\'') {
                p = valStart;
                continue;
            }
            const size_t closeQ = tag.find(quote, valStart + 1);
            if (closeQ == std::wstring::npos) break;
            return UnescapeXmlEntities(tag.substr(valStart + 1, closeQ - valStart - 1));
        }
        return L"";
    };

    // 1. 优先扫描 <action ... arguments="..." ...>（protocol 类型或明确 URI 参数）
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t actStart = xml.find(L"<action", pos);
        if (actStart == std::wstring::npos) break;
        const size_t actEnd = xml.find(L'>', actStart);
        if (actEnd == std::wstring::npos) break;
        const std::wstring tag = xml.substr(actStart, actEnd - actStart + 1);
        const std::wstring actType = readAttrInTag(tag, L"activationType");
        const std::wstring argsVal = readAttrInTag(tag, L"arguments");
        if (!argsVal.empty() &&
            (_wcsicmp(actType.c_str(), L"protocol") == 0 || IsNavigableUriCandidate(argsVal))) {
            return argsVal;
        }
        pos = actEnd + 1;
    }

    // 2. 再扫描 <toast ... launch="..."> 及其内嵌 URL
    const size_t toastStart = xml.find(L"<toast");
    if (toastStart != std::wstring::npos) {
        const size_t toastEnd = xml.find(L'>', toastStart);
        if (toastEnd != std::wstring::npos) {
            const std::wstring toastTag = xml.substr(toastStart, toastEnd - toastStart + 1);
            const std::wstring launchVal = readAttrInTag(toastTag, L"launch");
            if (IsNavigableUriCandidate(launchVal)) return launchVal;
            const std::wstring embeddedUrl = ExtractHttpUrlFromText(launchVal);
            if (!embeddedUrl.empty()) return embeddedUrl;
        }
    }
    return L"";
}

inline std::wstring ExtractWeChatSessionHint(const std::wstring& title) {
    size_t pos = 0;
    while (pos < title.size()) {
        const size_t lb = title.find(L'[', pos);
        if (lb == std::wstring::npos) break;
        const size_t rb = title.find(L']', lb + 1);
        if (rb == std::wstring::npos) break;
        if (rb > lb + 1) {
            const std::wstring inner = title.substr(lb + 1, rb - lb - 1);
            // 跳过 "[2条]" 之类计数标签，只取真实联系人/群聊名称
            const bool isCountTag = (inner.back() == L'条' && inner.size() >= 2 &&
                                     inner[0] >= L'0' && inner[0] <= L'9');
            if (!isCountTag) return inner;
        }
        pos = rb + 1;
    }
    return L"";
}

// ----------------------------------------------------------------------------
// 跨端手机已读同步消闪判定（修复「手机上查看了消息后，电脑顶部菜单栏与 Dock 图标仍持续闪烁」）
// ----------------------------------------------------------------------------
struct RemoteReadWatchSnapshot {
    uint64_t elapsedMs = 0;            // 距离最近一次触发提醒已过去的毫秒数
    bool sawWindowTitleUnread = false; // 触发后曾观测到该应用窗口标题带有 (N) / [N条] 未读数
    int currentWindowTitleUnread = 0;  // 当前该应用全部窗口标题中的最大未读数
    bool sawWeChatUnread = false;      // 触发后曾观测到微信未读角标或未读浮窗
    bool currentWeChatUnread = false;  // 当前微信是否仍存在未读角标或未读浮窗
    bool sawSystemToast = false;       // 触发后曾观测到系统通知中心存在该应用未读通知
    bool currentSystemToast = false;   // 当前系统通知中心是否仍保留该应用未读通知
    bool sawPopupVisible = false;      // 触发自右下角临时消息卡片弹窗
    bool currentPopupVisible = false;  // 当前该消息卡片弹窗是否仍可见
};

inline bool ShouldAutoClearRemoteReadAttention(const RemoteReadWatchSnapshot& s) {
    // 刚收到消息的前 1.8 秒内处于窗口标题/通知落库稳定期，不提前清除
    if (s.elapsedMs < 1800) return false;

    // 1. 窗口标题曾有 (N) 未读计数，如今已在后台归零（典型场景：手机查看消息后 PC 端标题从「微信 (2)」变回「微信」）
    if (s.sawWindowTitleUnread && s.currentWindowTitleUnread <= 0) {
        return true;
    }
    // 2. 微信曾检测到未读状态，如今未读数与未读浮窗均已归零
    if (s.sawWeChatUnread && !s.currentWeChatUnread && s.currentWindowTitleUnread <= 0) {
        return true;
    }
    // 3. 系统通知中心曾有该应用的活动通知，如今已被跨端同步撤销或清除
    if (s.sawSystemToast && !s.currentSystemToast && s.currentWindowTitleUnread <= 0) {
        return true;
    }
    // 4. 仅由纯瞬态提示音或已消失气泡触发、且全程无任何持久未读徽章/通知驻留（如微信 4.x 纯后台托盘态手机已读），
    //    在显著闪烁提醒满 16 秒后自动平息，彻底杜绝手机已读后电脑菜单栏死锁无限闪烁！
    const bool hasAnyLiveUnreadNow = (s.currentWindowTitleUnread > 0) || s.currentWeChatUnread ||
                                     s.currentSystemToast || s.currentPopupVisible;
    if (!hasAnyLiveUnreadNow && s.elapsedMs >= 16000) {
        return true;
    }
    return false;
}

// ----------------------------------------------------------------------------
// 通知免打扰、静默时段与「按应用静默黑名单」（纯函数，全量单元测试覆盖）
// ----------------------------------------------------------------------------
inline std::wstring NormalizeNotificationLower(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'\t' || out.front() == L'"')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t' || out.back() == L'"')) {
        out.pop_back();
    }
    return out;
}

inline std::wstring NormalizeMuteAppToken(const std::wstring& raw) {
    std::wstring s = NormalizeNotificationLower(raw);
    if (s.empty()) return {};
    if (const size_t sl = s.find_last_of(L"\\/"); sl != std::wstring::npos) {
        s = s.substr(sl + 1);
    }
    if (const size_t bang = s.find(L'!'); bang != std::wstring::npos && bang + 1 < s.size()) {
        // 对类似 "Package_xyz!Nutstore.App" 提取后缀或主标识供后继匹配
        const std::wstring prefix = s.substr(0, bang);
        if (prefix.find(L"nutstore") != std::wstring::npos) return L"nutstore";
    }
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".exe") == 0) {
        s.resize(s.size() - 4);
    }
    if (s == L"坚果云" || s.find(L"坚果云") != std::wstring::npos ||
        s == L"nutstore" || s == L"nutstoreclient" || s == L"jianguoyun" ||
        s.find(L"nutstore") != std::wstring::npos) {
        return L"坚果云";
    }
    if (s == L"weixin" || s == L"wechat" || s == L"微信") return L"微信";
    if (s == L"qq" || s == L"qqnt") return L"qq";
    if (s == L"cloudmusic" || s == L"网易云音乐") return L"网易云音乐";
    if (s == L"baidunetdisk" || s == L"百度网盘") return L"百度网盘";
    if (s == L"quark" || s == L"quarkclouddrive" || s == L"夸克网盘") return L"夸克网盘";
    if (s == L"dingtalk" || s == L"钉钉") return L"钉钉";
    if (s == L"feishu" || s == L"lark" || s == L"飞书") return L"飞书";
    return s;
}

inline bool ContainsTokenSegmentExact(const std::wstring& hayLower, const std::wstring& needleLower) {
    if (hayLower.empty() || needleLower.empty()) return false;
    auto isSep = [](wchar_t c) {
        return c == L'.' || c == L'_' || c == L'-' || c == L'!' || c == L'\\' || c == L'/' ||
               c == L' ' || c == L'\t' || c == L':';
    };
    size_t i = 0;
    const size_t n = hayLower.size();
    while (i < n) {
        while (i < n && isSep(hayLower[i])) ++i;
        const size_t start = i;
        while (i < n && !isSep(hayLower[i])) ++i;
        if (i > start) {
            const size_t segLen = i - start;
            if (segLen == needleLower.size() && hayLower.compare(start, segLen, needleLower) == 0) {
                return true;
            }
        }
    }
    return false;
}

inline bool MatchesMutedNotificationApp(const std::wstring& appName, const std::wstring& appId,
                                        const std::wstring& exePath,
                                        const std::vector<std::wstring>& mutedApps) {
    if (mutedApps.empty()) return false;
    const std::wstring tName = NormalizeMuteAppToken(appName);
    const std::wstring tId = NormalizeMuteAppToken(appId);
    const std::wstring tExe = NormalizeMuteAppToken(exePath);
    const std::wstring rawNameLow = NormalizeNotificationLower(appName);
    const std::wstring rawIdLow = NormalizeNotificationLower(appId);

    for (const auto& entry : mutedApps) {
        const std::wstring mTok = NormalizeMuteAppToken(entry);
        const std::wstring mLow = NormalizeNotificationLower(entry);
        if (mTok.empty() && mLow.empty()) continue;
        // 1. 规范化应用令牌精确匹配（覆盖坚果云/Nutstore、微信/Weixin、QQ/QQNT 等内置别名与 EXE 文件名）
        if (!mTok.empty() && (tName == mTok || tId == mTok || tExe == mTok)) return true;
        if (!mLow.empty()) {
            // 2. 原始应用名/AUMID 精确匹配，或按分词边界精确匹配（绝不做任意子串匹配或路径目录匹配，防止 "QQ" 误杀 QQMusic/QQBrowser 或 C:\Users\qq\...）
            if (rawNameLow == mLow || rawIdLow == mLow || tExe == mLow) return true;
            if (ContainsTokenSegmentExact(rawNameLow, mLow) || ContainsTokenSegmentExact(rawIdLow, mLow)) {
                return true;
            }
        }
    }
    return false;
}

inline bool IsTimeInQuietHours(int currentMinuteOfDay, int startMinuteOfDay, int endMinuteOfDay) {
    const int cur = std::clamp(currentMinuteOfDay, 0, 1439);
    const int start = std::clamp(startMinuteOfDay, 0, 1439);
    const int end = std::clamp(endMinuteOfDay, 0, 1439);
    if (start == end) return false;
    if (start < end) {
        return cur >= start && cur < end;
    }
    // 跨午夜时段（例如 22:00 ~ 08:00）
    return cur >= start || cur < end;
}

inline std::wstring FormatMinuteOfDay(int minuteOfDay) {
    const int clamped = ((minuteOfDay % 1440) + 1440) % 1440;
    const int h = clamped / 60;
    const int m = clamped % 60;
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02d:%02d", h, m);
    return buf;
}

struct NotificationSilenceDecision {
    bool silencedByBlacklist = false;
    bool silencedByDndOrQuiet = false;
    bool quietHoursActive = false;
    bool suppressBanner = false;
    bool suppressDockAttention = false;
    bool suppressListAndHistory = false;
};

inline NotificationSilenceDecision EvaluateNotificationSilence(const std::wstring& appName,
                                                               const std::wstring& appId,
                                                               const std::wstring& exePath,
                                                               const std::vector<std::wstring>& mutedApps,
                                                               bool dndEnabled, bool quietHoursEnabled,
                                                               int quietStartMin, int quietEndMin,
                                                               int currentMinuteOfDay,
                                                               bool quietHoursOverridden = false) {
    NotificationSilenceDecision dec{};
    dec.quietHoursActive = !quietHoursOverridden && quietHoursEnabled &&
                           IsTimeInQuietHours(currentMinuteOfDay, quietStartMin, quietEndMin);
    if (MatchesMutedNotificationApp(appName, appId, exePath, mutedApps)) {
        dec.silencedByBlacklist = true;
        dec.suppressBanner = true;
        dec.suppressDockAttention = true;
        dec.suppressListAndHistory = true;
        return dec;
    }
    if (dndEnabled || dec.quietHoursActive) {
        dec.silencedByDndOrQuiet = true;
        dec.suppressBanner = true;
        dec.suppressDockAttention = true;
        dec.suppressListAndHistory = false;
    }
    return dec;
}

}  // namespace notif_layout
