#pragma once
// Native adaptation of Veyrell 0.8 ui/commands.js. See THIRD_PARTY_NOTICES.md.
#include "core/MathEvalLogic.h"
#include <optional>
namespace veyrell {
using View = std::wstring_view;
inline std::wstring FoldWidth(View input) {
    std::wstring out(input);
    for (auto& c : out) {
        if (c >= 0xff01 && c <= 0xff5e) c -= 0xfee0;
        if (c == 0x3000) c = L' ';
        if (c == L'−') c = L'-';
    }
    return out;
}
inline View Trim(View s) {
    while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
    while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
    return s;
}
inline std::wstring Canonical(View s) {
    auto t = FoldWidth(s);
    for (auto& c : t) if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
    return t;
}
struct Unit { View name, symbol, group; double factor, offset; };
inline constexpr Unit units[] = {
    {L"km", L"km", L"distance", 1000, 0},
    {L"公里", L"km", L"distance", 1000, 0},
    {L"千米", L"km", L"distance", 1000, 0},
    {L"m", L"m", L"distance", 1, 0},
    {L"米", L"m", L"distance", 1, 0},
    {L"公尺", L"m", L"distance", 1, 0},
    {L"cm", L"cm", L"distance", 0.01, 0},
    {L"厘米", L"cm", L"distance", 0.01, 0},
    {L"公分", L"cm", L"distance", 0.01, 0},
    {L"mm", L"mm", L"distance", 0.001, 0},
    {L"毫米", L"mm", L"distance", 0.001, 0},
    {L"mi", L"mi", L"distance", 1609.344, 0},
    {L"英里", L"mi", L"distance", 1609.344, 0},
    {L"mile", L"mi", L"distance", 1609.344, 0},
    {L"miles", L"mi", L"distance", 1609.344, 0},
    {L"ft", L"ft", L"distance", 0.3048, 0},
    {L"英尺", L"ft", L"distance", 0.3048, 0},
    {L"foot", L"ft", L"distance", 0.3048, 0},
    {L"feet", L"ft", L"distance", 0.3048, 0},
    {L"in", L"in", L"distance", 0.0254, 0},
    {L"英寸", L"in", L"distance", 0.0254, 0},
    {L"inch", L"in", L"distance", 0.0254, 0},
    {L"inches", L"in", L"distance", 0.0254, 0},
    {L"yd", L"yd", L"distance", 0.9144, 0},
    {L"码", L"yd", L"distance", 0.9144, 0},
    {L"kg", L"kg", L"mass", 1, 0},
    {L"千克", L"kg", L"mass", 1, 0},
    {L"公斤", L"kg", L"mass", 1, 0},
    {L"g", L"g", L"mass", 0.001, 0},
    {L"克", L"g", L"mass", 0.001, 0},
    {L"mg", L"mg", L"mass", 0.000001, 0},
    {L"毫克", L"mg", L"mass", 0.000001, 0},
    {L"lb", L"lb", L"mass", 0.45359237, 0},
    {L"磅", L"lb", L"mass", 0.45359237, 0},
    {L"英磅", L"lb", L"mass", 0.45359237, 0},
    {L"lbs", L"lb", L"mass", 0.45359237, 0},
    {L"斤", L"斤", L"mass", 0.5, 0},
    {L"市斤", L"斤", L"mass", 0.5, 0},
    {L"oz", L"oz", L"mass", 0.028349523125, 0},
    {L"盎司", L"oz", L"mass", 0.028349523125, 0},
    {L"ms", L"ms", L"time", 0.001, 0},
    {L"毫秒", L"ms", L"time", 0.001, 0},
    {L"s", L"s", L"time", 1, 0},
    {L"秒", L"s", L"time", 1, 0},
    {L"秒钟", L"s", L"time", 1, 0},
    {L"sec", L"s", L"time", 1, 0},
    {L"min", L"min", L"time", 60, 0},
    {L"分", L"min", L"time", 60, 0},
    {L"分钟", L"min", L"time", 60, 0},
    {L"h", L"h", L"time", 3600, 0},
    {L"小时", L"h", L"time", 3600, 0},
    {L"时", L"h", L"time", 3600, 0},
    {L"hr", L"h", L"time", 3600, 0},
    {L"d", L"d", L"time", 86400, 0},
    {L"天", L"d", L"time", 86400, 0},
    {L"日", L"d", L"time", 86400, 0},
    {L"ml", L"mL", L"volume", 0.001, 0},
    {L"毫升", L"mL", L"volume", 0.001, 0},
    {L"l", L"L", L"volume", 1, 0},
    {L"升", L"L", L"volume", 1, 0},
    {L"公升", L"L", L"volume", 1, 0},
    {L"m²", L"m²", L"area", 1, 0},
    {L"m2", L"m²", L"area", 1, 0},
    {L"平方米", L"m²", L"area", 1, 0},
    {L"平米", L"m²", L"area", 1, 0},
    {L"km²", L"km²", L"area", 1000000, 0},
    {L"km2", L"km²", L"area", 1000000, 0},
    {L"平方公里", L"km²", L"area", 1000000, 0},
    {L"平方千米", L"km²", L"area", 1000000, 0},
    {L"ft²", L"ft²", L"area", 0.09290304, 0},
    {L"ft2", L"ft²", L"area", 0.09290304, 0},
    {L"平方英尺", L"ft²", L"area", 0.09290304, 0},
    {L"ha", L"ha", L"area", 10000, 0},
    {L"公顷", L"ha", L"area", 10000, 0},
    {L"km/h", L"km/h", L"speed", 1 / 3.6, 0},
    {L"千米/小时", L"km/h", L"speed", 1 / 3.6, 0},
    {L"公里/小时", L"km/h", L"speed", 1 / 3.6, 0},
    {L"kph", L"km/h", L"speed", 1 / 3.6, 0},
    {L"m/s", L"m/s", L"speed", 1, 0},
    {L"米/秒", L"m/s", L"speed", 1, 0},
    {L"mph", L"mph", L"speed", 0.44704, 0},
    {L"英里/小时", L"mph", L"speed", 0.44704, 0},
    {L"°c", L"°C", L"temperature", 1, 0},
    {L"c", L"°C", L"temperature", 1, 0},
    {L"摄氏度", L"°C", L"temperature", 1, 0},
    {L"摄氏", L"°C", L"temperature", 1, 0},
    {L"℃", L"°C", L"temperature", 1, 0},
    {L"°f", L"°F", L"temperature", 5.0 / 9, -32.0 * 5 / 9},
    {L"f", L"°F", L"temperature", 5.0 / 9, -32.0 * 5 / 9},
    {L"华氏度", L"°F", L"temperature", 5.0 / 9, -32.0 * 5 / 9},
    {L"华氏", L"°F", L"temperature", 5.0 / 9, -32.0 * 5 / 9},
    {L"℉", L"°F", L"temperature", 5.0 / 9, -32.0 * 5 / 9},
    {L"k", L"K", L"temperature", 1, -273.15},
    {L"开尔文", L"K", L"temperature", 1, -273.15},
    {L"b", L"B", L"size", 1.0, 0},
    {L"字节", L"B", L"size", 1.0, 0},
    {L"kb", L"KB", L"size", 1000.0, 0},
    {L"mb", L"MB", L"size", 1000000.0, 0},
    {L"gb", L"GB", L"size", 1000000000.0, 0},
    {L"tb", L"TB", L"size", 1000000000000.0, 0},
    {L"kib", L"KiB", L"size", 1024.0, 0},
    {L"mib", L"MiB", L"size", 1048576.0, 0},
    {L"gib", L"GiB", L"size", 1073741824.0, 0},
    {L"tib", L"TiB", L"size", 1099511627776.0, 0},
};
inline const Unit* Lookup(View word) {
    for (const auto& u : units) if (word == u.name) return &u;
    return nullptr;
}
struct Conversion { std::wstring source, result; double value; };
inline std::optional<Conversion> Convert(View input) {
    if (input.empty() || input.size() > 110) return {};
    const auto normalized = Canonical(input);
    auto q = Trim(normalized);
    size_t n = q.starts_with(L"+") || q.starts_with(L"-") ? 1 : 0;
    bool decimal = false;
    for (; n < q.size(); ++n) {
        if (q[n] >= L'0' && q[n] <= L'9') continue;
        if (q[n] != L'.' || decimal) break;
        decimal = true;
    }
    if (!n || n == q.size()) return {};
    std::string num;
    num.reserve(n);
    // The scan above accepts only an ASCII sign, digits and a decimal point.
    for (const auto c : q.substr(0,n)) num.push_back(static_cast<char>(c));
    double x = 0;
    const auto end = num.data()+num.size();
    auto parsed = std::from_chars(num.data()+(num.front()=='+'), end, x, std::chars_format::fixed);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
    q = Trim(q.substr(n));
    for (View sep : {L"换算成",L"转换为",L"转成",L"换成",L"转为",L"转",L"到",L"=",L"→",L"to",L"in"}) {
        for (size_t pos=q.find(sep,1); pos!=View::npos; pos=q.find(sep,pos+1)) {
            const auto a = Lookup(Trim(q.substr(0,pos))), b = Lookup(Trim(q.substr(pos+sep.size())));
            if (!a || !b || a->group != b->group) continue;
            double y = a->symbol == b->symbol ? x : (x*a->factor+a->offset-b->offset)/b->factor;
            if (!std::isfinite(y) || std::abs(y)>1e20) return {};
            // Only snap exact temperature zero points. A blanket epsilon erases real tiny measurements.
            if (a->group==L"temperature" && a->symbol!=b->symbol) {
                if ((b->symbol==L"K" && ((a->symbol==L"°F" && x==-459.67) || (a->symbol==L"°C" && x==-273.15))) ||
                    (b->symbol==L"°C" && ((a->symbol==L"°F" && x==32) || (a->symbol==L"K" && x==273.15)))) y=0;
            }
            const auto formatted=math_eval::FormatCopyValue(y);
            if (formatted.empty()) return {};
            return Conversion{math_eval::FormatCopyValue(x)+L" "+std::wstring(a->symbol),
                              formatted+L" "+std::wstring(b->symbol), y};
        }
    }
    return {};
}
enum class Action { Timer, Volume };
struct Command { Action type; int value; };
inline std::optional<Command> Quick(View input) {
    if (input.empty() || input.size()>50) return {};
    const auto normalized = Canonical(input);
    auto text = Trim(normalized);
    auto eat = [&](View prefix) {
        if (!text.starts_with(prefix)) return false;
        text = Trim(text.substr(prefix.size()));
        return true;
    };
    const bool volume = eat(L"音量") || eat(L"volume");
    const bool timer = !volume && (eat(L"专注") || eat(L"倒计时") || eat(L"计时") || eat(L"timer"));
    int n=0;
    size_t i=0;
    for (; i<text.size() && text[i]>=L'0' && text[i]<=L'9'; ++i) {
        if (i==3) return {};
        n=n*10+text[i]-L'0';
    }
    if (!i) return {};
    text = Trim(text.substr(i));
    if (volume) {
        eat(L"%");
        if (text.empty() && n<=100) return Command{Action::Volume,n};
    } else {
        bool minutes=eat(L"分钟") || eat(L"分") || eat(L"minutes") || eat(L"minute") || eat(L"mins") || eat(L"min");
        if (minutes) { if (!eat(L"专注") && !eat(L"倒计时")) eat(L"计时"); }
        if ((minutes || timer) && text.empty() && n>=1 && n<=180) return Command{Action::Timer,n};
    }
    return {};
}
} // namespace veyrell
