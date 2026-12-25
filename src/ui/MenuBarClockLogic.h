#pragma once

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>

namespace menu_clock {

struct MenuBarClockOptions {
    // 日期样式："month_day_cn" (12月10日，默认) | "ymd_cn" (2026年12月10日) | "iso" (2026-12-10) | "slash" (12/10) | "none"
    std::wstring dateStyle = L"month_day_cn";
    // 星期样式："zhou" (周四，默认) | "xingqi" (星期四) | "en_short" (Thu) | "none"
    std::wstring weekdayStyle = L"zhou";
    // 小时制：true = 24小时制（默认），false = 12小时制
    bool use24Hour = true;
    // 时段样式："cn" (12h 显示 上午/下午，默认) | "cn_period" (凌晨/早上/上午/中午/下午/晚上) | "en" (12h 显示 AM/PM) | "none"
    std::wstring amPmStyle = L"cn";
    // 是否显示秒
    bool showSeconds = false;
    // 高级自定义格式模板（非空时优先生效，支持 yyyy/yy/MM/M/dd/d/dddd/ddd/EEE/HH/H/hh/h/mm/ss/tt 及 '文本' 转义）
    std::wstring customFormat;

    bool operator==(const MenuBarClockOptions& o) const {
        return dateStyle == o.dateStyle && weekdayStyle == o.weekdayStyle && use24Hour == o.use24Hour &&
               amPmStyle == o.amPmStyle && showSeconds == o.showSeconds && customFormat == o.customFormat;
    }
    bool operator!=(const MenuBarClockOptions& o) const { return !(*this == o); }
};

inline std::wstring NormalizeDateStyle(std::wstring_view raw) {
    if (raw == L"ymd_cn" || raw == L"iso" || raw == L"slash" || raw == L"none") {
        return std::wstring(raw);
    }
    return L"month_day_cn";
}

inline std::wstring NormalizeWeekdayStyle(std::wstring_view raw) {
    if (raw == L"xingqi" || raw == L"en_short" || raw == L"none") {
        return std::wstring(raw);
    }
    return L"zhou";
}

inline std::wstring NormalizeAmPmStyle(std::wstring_view raw) {
    if (raw == L"cn_period" || raw == L"en" || raw == L"none") {
        return std::wstring(raw);
    }
    return L"cn";
}

inline std::wstring SanitizeCustomClockFormat(std::wstring_view raw) {
    size_t start = 0;
    while (start < raw.size() && (raw[start] == L' ' || raw[start] == L'\t' || raw[start] == L'\r' || raw[start] == L'\n')) {
        ++start;
    }
    size_t end = raw.size();
    while (end > start && (raw[end - 1] == L' ' || raw[end - 1] == L'\t' || raw[end - 1] == L'\r' || raw[end - 1] == L'\n')) {
        --end;
    }
    std::wstring out;
    out.reserve(std::min<size_t>(64, end - start));
    for (size_t i = start; i < end && out.size() < 64; ++i) {
        const wchar_t ch = raw[i];
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') continue;
        out.push_back(ch);
    }
    return out;
}

inline const wchar_t* FormatChineseDayPeriod(WORD hour24) {
    if (hour24 < 6) return L"凌晨";
    if (hour24 < 9) return L"早上";
    if (hour24 < 12) return L"上午";
    if (hour24 == 12) return L"中午";
    if (hour24 < 18) return L"下午";
    return L"晚上";
}

inline const wchar_t* WeekdayZhou(WORD dayOfWeek) {
    static const wchar_t* kDays[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
    return kDays[std::clamp<int>(dayOfWeek, 0, 6)];
}

inline const wchar_t* WeekdayXingqi(WORD dayOfWeek) {
    static const wchar_t* kDays[] = {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"};
    return kDays[std::clamp<int>(dayOfWeek, 0, 6)];
}

inline const wchar_t* WeekdayEnShort(WORD dayOfWeek) {
    static const wchar_t* kDays[] = {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"};
    return kDays[std::clamp<int>(dayOfWeek, 0, 6)];
}

inline const wchar_t* WeekdayEnLong(WORD dayOfWeek) {
    static const wchar_t* kDays[] = {L"Sunday",   L"Monday", L"Tuesday", L"Wednesday",
                                     L"Thursday", L"Friday", L"Saturday"};
    return kDays[std::clamp<int>(dayOfWeek, 0, 6)];
}

inline bool NeedsFastSecondTimer(const MenuBarClockOptions& opt) {
    const std::wstring fmt = SanitizeCustomClockFormat(opt.customFormat);
    if (!fmt.empty()) {
        bool inQuote = false;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == L'\'') {
                if (i + 1 < fmt.size() && fmt[i + 1] == L'\'') {
                    ++i;
                } else {
                    inQuote = !inQuote;
                }
                continue;
            }
            if (!inQuote && fmt[i] == L's') {
                return true;
            }
        }
        return false;
    }
    return opt.showSeconds;
}

inline std::wstring ExpandCustomClockPattern(const SYSTEMTIME& st, std::wstring_view pattern,
                                             const MenuBarClockOptions& opt) {
    std::wstring out;
    out.reserve(pattern.size() + 24);
    const WORD hour12 = static_cast<WORD>((st.wHour % 12 == 0) ? 12 : (st.wHour % 12));
    const std::wstring amPmMode = NormalizeAmPmStyle(opt.amPmStyle);

    size_t i = 0;
    while (i < pattern.size()) {
        const wchar_t ch = pattern[i];
        if (ch == L'\'') {
            if (i + 1 < pattern.size() && pattern[i + 1] == L'\'') {
                out.push_back(L'\'');
                i += 2;
                continue;
            }
            ++i;
            while (i < pattern.size()) {
                if (pattern[i] == L'\'') {
                    if (i + 1 < pattern.size() && pattern[i + 1] == L'\'') {
                        out.push_back(L'\'');
                        i += 2;
                    } else {
                        ++i;
                        break;
                    }
                } else {
                    out.push_back(pattern[i++]);
                }
            }
            continue;
        }

        size_t run = 1;
        while (i + run < pattern.size() && pattern[i + run] == ch) {
            ++run;
        }

        wchar_t buf[32]{};
        switch (ch) {
            case L'y':
                if (run >= 4) {
                    swprintf_s(buf, L"%04u", st.wYear);
                    out += buf;
                    i += 4;
                } else if (run >= 2) {
                    swprintf_s(buf, L"%02u", static_cast<unsigned>(st.wYear % 100));
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wYear);
                    out += buf;
                    i += 1;
                }
                break;

            case L'M':
                if (run >= 2) {
                    swprintf_s(buf, L"%02u", st.wMonth);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wMonth);
                    out += buf;
                    i += 1;
                }
                break;

            case L'd':
                if (run >= 4) {
                    out += WeekdayXingqi(st.wDayOfWeek);
                    i += 4;
                } else if (run == 3) {
                    out += WeekdayZhou(st.wDayOfWeek);
                    i += 3;
                } else if (run == 2) {
                    swprintf_s(buf, L"%02u", st.wDay);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wDay);
                    out += buf;
                    i += 1;
                }
                break;

            case L'E':
                if (run >= 4) {
                    out += WeekdayEnLong(st.wDayOfWeek);
                    i += run;
                } else {
                    out += WeekdayEnShort(st.wDayOfWeek);
                    i += std::min<size_t>(run, 3);
                }
                break;

            case L'H':
                if (run >= 2) {
                    swprintf_s(buf, L"%02u", st.wHour);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wHour);
                    out += buf;
                    i += 1;
                }
                break;

            case L'h':
                if (run >= 2) {
                    swprintf_s(buf, L"%02u", hour12);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", hour12);
                    out += buf;
                    i += 1;
                }
                break;

            case L'm':
                if (run >= 2) {
                    swprintf_s(buf, L"%02u", st.wMinute);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wMinute);
                    out += buf;
                    i += 1;
                }
                break;

            case L's':
                if (run >= 2) {
                    swprintf_s(buf, L"%02u", st.wSecond);
                    out += buf;
                    i += 2;
                } else {
                    swprintf_s(buf, L"%u", st.wSecond);
                    out += buf;
                    i += 1;
                }
                break;

            case L't':
                if (amPmMode == L"en") {
                    out += (st.wHour < 12) ? L"AM" : L"PM";
                } else if (amPmMode == L"cn_period") {
                    out += FormatChineseDayPeriod(st.wHour);
                } else {
                    out += (st.wHour < 12) ? L"上午" : L"下午";
                }
                i += std::min<size_t>(run, 2);
                break;

            default:
                out.push_back(ch);
                ++i;
                break;
        }
    }
    return out;
}

inline std::wstring FormatMenuBarClock(const SYSTEMTIME& st, const MenuBarClockOptions& opt,
                                       bool compactVertical = false) {
    const WORD hour12 = static_cast<WORD>((st.wHour % 12 == 0) ? 12 : (st.wHour % 12));
    if (compactVertical) {
        wchar_t buf[16]{};
        swprintf_s(buf, L"%02u:%02u", opt.use24Hour ? st.wHour : hour12, st.wMinute);
        return buf;
    }

    const std::wstring customFmt = SanitizeCustomClockFormat(opt.customFormat);
    if (!customFmt.empty()) {
        std::wstring customOut = ExpandCustomClockPattern(st, customFmt, opt);
        if (!customOut.empty()) return customOut;
    }

    std::wstring result;
    result.reserve(48);
    auto appendPart = [&](std::wstring_view part) {
        if (part.empty()) return;
        if (!result.empty()) result.push_back(L' ');
        result.append(part.data(), part.size());
    };

    const std::wstring dateMode = NormalizeDateStyle(opt.dateStyle);
    wchar_t dateBuf[32]{};
    if (dateMode == L"month_day_cn") {
        swprintf_s(dateBuf, L"%u月%u日", st.wMonth, st.wDay);
        appendPart(dateBuf);
    } else if (dateMode == L"ymd_cn") {
        swprintf_s(dateBuf, L"%04u年%u月%u日", st.wYear, st.wMonth, st.wDay);
        appendPart(dateBuf);
    } else if (dateMode == L"iso") {
        swprintf_s(dateBuf, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
        appendPart(dateBuf);
    } else if (dateMode == L"slash") {
        swprintf_s(dateBuf, L"%02u/%02u", st.wMonth, st.wDay);
        appendPart(dateBuf);
    }

    const std::wstring weekMode = NormalizeWeekdayStyle(opt.weekdayStyle);
    if (weekMode == L"zhou") {
        appendPart(WeekdayZhou(st.wDayOfWeek));
    } else if (weekMode == L"xingqi") {
        appendPart(WeekdayXingqi(st.wDayOfWeek));
    } else if (weekMode == L"en_short") {
        appendPart(WeekdayEnShort(st.wDayOfWeek));
    }

    const std::wstring amPmMode = NormalizeAmPmStyle(opt.amPmStyle);
    if (amPmMode == L"cn_period") {
        appendPart(FormatChineseDayPeriod(st.wHour));
    } else if (!opt.use24Hour && amPmMode == L"cn") {
        appendPart((st.wHour < 12) ? L"上午" : L"下午");
    }

    wchar_t timeBuf[24]{};
    const WORD dispHour = opt.use24Hour ? st.wHour : hour12;
    if (opt.showSeconds) {
        swprintf_s(timeBuf, L"%02u:%02u:%02u", dispHour, st.wMinute, st.wSecond);
    } else {
        swprintf_s(timeBuf, L"%02u:%02u", dispHour, st.wMinute);
    }
    appendPart(timeBuf);

    if (!opt.use24Hour && amPmMode == L"en") {
        appendPart((st.wHour < 12) ? L"AM" : L"PM");
    }

    return result;
}

}  // namespace menu_clock
