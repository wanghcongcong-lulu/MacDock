#pragma once
// 小组件图库的纯逻辑：尺寸规格、网格排列、内置目录、第三方提供方 ID 校验。
// 不依赖窗口、GPU 或配置文件，供通知中心、桌面宿主与图库窗口共用，也便于单测。

#include <array>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace widget_gallery {

// 小号 1×1、中号 2×1、大号 2×2（以网格单元计）。
enum WidgetSize : int { Small = 0, Medium = 1, Large = 2 };

struct GridRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// 双列网格：两张小卡加间距与一张中卡等宽；大卡高度 = 两行 + 间距。
// 中/大卡总是从新行开始；未填满的小卡行会被关闭。坐标单位为 DIP，原点为网格左上角。
inline std::vector<GridRect> Grid(const std::vector<WidgetSize>& sizes, int width, int gap) {
    std::vector<GridRect> out;
    out.reserve(sizes.size());
    const int cell = (width - gap) / 2;
    int y = 0;
    bool halfRowOpen = false;
    for (WidgetSize size : sizes) {
        if (size == Small) {
            if (!halfRowOpen) {
                out.push_back({0, y, cell, cell});
                halfRowOpen = true;
            } else {
                out.push_back({cell + gap, y, width - (cell + gap), cell});
                y += cell + gap;
                halfRowOpen = false;
            }
            continue;
        }
        if (halfRowOpen) {
            y += cell + gap;
            halfRowOpen = false;
        }
        const int h = (size == Large) ? cell * 2 + gap : cell;
        out.push_back({0, y, width, h});
        y += h + gap;
    }
    return out;
}

// 图库中的一种组件定义（不是放置实例）。typeId 与 WidgetConfig::type 对应。
struct WidgetDescriptor {
    std::wstring_view providerId;  // 内置为 L"macdock"
    std::wstring_view typeId;
    std::wstring_view name;
    std::vector<WidgetSize> sizes;
};

inline const std::vector<WidgetDescriptor>& Builtins() {
    static const std::vector<WidgetDescriptor> kBuiltins = {
        {L"macdock", L"clock", L"时钟", {Small, Medium}},
        {L"macdock", L"weather", L"天气", {Small, Medium, Large}},
        {L"macdock", L"calendar", L"农历日历", {Small, Medium, Large}},
        {L"macdock", L"sysmon", L"系统监视", {Small, Medium}},
        {L"macdock", L"note", L"便签", {Small, Medium, Large}},
        {L"macdock", L"battery", L"电池", {Small, Medium}},
        {L"macdock", L"music", L"音乐", {Small, Medium}},
        {L"macdock", L"pomodoro", L"番茄钟", {Medium}},  // 小号放不下环形倒计时+开始按钮，不声明
        {L"macdock", L"ai", L"AI 助手", {Medium, Large}},
        {L"macdock", L"docs", L"文稿", {Medium, Large}},
        {L"macdock", L"clipboard", L"剪贴板", {Medium, Large}},
        {L"macdock", L"aviation", L"航班", {Large}},
    };
    return kBuiltins;
}

inline std::wstring_view SizeToken(WidgetSize size) {
    switch (size) {
        case Medium: return L"medium";
        case Large: return L"large";
        default: return L"small";
    }
}

inline bool ParseSizeToken(std::wstring_view token, WidgetSize* out) {
    if (token == L"small") { *out = Small; return true; }
    if (token == L"medium") { *out = Medium; return true; }
    if (token == L"large") { *out = Large; return true; }
    return false;
}

inline const WidgetDescriptor* FindBuiltin(std::wstring_view typeId) {
    for (const auto& d : Builtins()) {
        if (d.typeId == typeId) return &d;
    }
    return nullptr;
}

inline bool Supports(const WidgetDescriptor& d, WidgetSize size) {
    for (WidgetSize s : d.sizes) {
        if (s == size) return true;
    }
    return false;
}

// 键盘改尺寸：在声明尺寸中循环到下一个；当前尺寸不受支持时落到首个声明尺寸；无声明则保持不变。
inline WidgetSize NextSize(const std::vector<WidgetSize>& supported, WidgetSize current) {
    if (supported.empty()) return current;
    for (size_t i = 0; i < supported.size(); ++i) {
        if (supported[i] == current) return supported[(i + 1) % supported.size()];
    }
    return supported.front();
}

// 第三方提供方/组件 ID 只能作为单级目录名使用：
// 仅允许 [A-Za-z0-9._-]，1..64 字符，不能以 '.' 开头或结尾，
// 且不能是 Windows 保留设备名（含 "CON.txt" 这类带扩展名的形式）。
inline bool SafeToken(std::wstring_view token) {
    if (token.empty() || token.size() > 64) return false;
    if (token.front() == L'.' || token.back() == L'.') return false;
    for (wchar_t c : token) {
        const bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                        (c >= L'0' && c <= L'9') || c == L'.' || c == L'_' || c == L'-';
        if (!ok) return false;
    }
    std::wstring_view stem = token.substr(0, token.find(L'.'));
    std::wstring upper;
    upper.reserve(stem.size());
    for (wchar_t c : stem) upper.push_back(static_cast<wchar_t>(std::towupper(c)));
    static const std::array<std::wstring_view, 4> kPlain = {L"CON", L"PRN", L"AUX", L"NUL"};
    for (auto name : kPlain) {
        if (upper == name) return false;
    }
    if (upper.size() == 4 && (upper.starts_with(L"COM") || upper.starts_with(L"LPT")) &&
        upper[3] >= L'1' && upper[3] <= L'9') {
        return false;
    }
    return true;
}

}  // namespace widget_gallery
