#pragma once

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace message_preview {
// Qt/mmui 候选只用于通过了位置、尺寸、进程和样式检查的无激活弹窗。
inline bool IsCard(const std::wstring& cls, bool passivePopup) {
    if (cls == L"ToastWnd" || cls == L"WeChatNotifyWndForPC") return true;
    if (!passivePopup || cls.find(L"MainWindow") != std::wstring::npos ||
        cls.find(L"Shadow") != std::wstring::npos || cls.find(L"Tray") != std::wstring::npos ||
        cls.find(L"QWindowPopupSaveBits") != std::wstring::npos) return false;
    return cls.rfind(L"Qt", 0) == 0 || cls.rfind(L"mmui::", 0) == 0;
}

inline bool IsFallback(const std::wstring& body) {
    return body.empty() || body == L"点击查看最新消息" || body == L"点击灵动岛查看最新消息" ||
           body == L"点击灵动岛立即打开查看" || body == L"收到新的微信消息，点击立即打开回复" ||
           body == L"微信未提供消息预览，点击查看" ||
           (body.rfind(L"您有 ", 0) == 0 && body.find(L" 条未读微信消息，点击立即查看") != std::wstring::npos);
}

inline bool Parse(const std::vector<std::wstring>& controls, std::wstring& title, std::wstring& body) {
    title.clear();
    body.clear();
    std::vector<std::wstring> lines;
    for (const auto& text : controls) {
        for (size_t start = 0; start < text.size() && lines.size() < 8;) {
            const auto stop = text.find_first_of(L"\r\n", start);
            auto line = text.substr(start, stop - start);
            start = stop == std::wstring::npos ? text.size() : stop + 1;
            while (!line.empty() && iswspace(line.back())) line.pop_back();
            auto first = std::find_if_not(line.begin(), line.end(), [](wchar_t c) { return iswspace(c); });
            line.erase(line.begin(), first);
            if (line.empty() || line == L"关闭" || line == L"查看" || line == L"设置" || line == L"忽略" ||
                line == L"回复" || line == L"不再提示" || line == L"微信" || line == L"WeChat" ||
                line == L"Weixin" || (!lines.empty() && lines.back() == line)) continue;
            lines.push_back(std::move(line));
        }
    }
    if (lines.empty()) return false;
    if (lines.size() > 1) title = lines.front();
    for (size_t i = title.empty() ? 0 : 1; i < lines.size(); ++i) {
        if (!body.empty()) body += L" · ";
        body += lines[i];
    }
    for (auto* value : {&title, &body}) {
        if (value->size() <= 512) continue;
        value->resize(512);
        if (value->back() >= 0xD800 && value->back() <= 0xDBFF) value->pop_back();
        *value += L"…";
    }
    return !body.empty();
}
}  // namespace message_preview
