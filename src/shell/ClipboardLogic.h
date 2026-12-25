#pragma once

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

namespace clipboard_logic {

enum class ClipboardCategory : int {
    All = 0,
    Text = 1,
    Link = 2,
    Image = 3,
    File = 4,
    Video = 5,
};

struct ClipboardItem {
    std::wstring id;
    ClipboardCategory category = ClipboardCategory::Text;
    std::wstring text;                    // 文字内容或链接 URL
    std::vector<std::wstring> filePaths;  // 文件 / 视频 / 图片文件路径列表
    std::wstring imageCachePath;          // 位图截图落盘 PNG 路径（用于预览与回写剪贴板）
    std::wstring title;                   // 列表主标题
    std::wstring subtitle;                // 分类/大小/时间等副标题
    std::wstring signature;               // 去重指纹
    bool pinned = false;
    uint64_t timestampMs = 0;
    size_t originalFileCount = 0; // 旧记录缺失时为 0，实际可回写项数以 filePaths 为准
};

inline std::wstring ToLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return out;
}

inline std::wstring TrimCopy(const std::wstring& s) {
    size_t b = 0;
    while (b < s.size() && iswspace(s[b])) ++b;
    size_t e = s.size();
    while (e > b && iswspace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

inline std::wstring ExtractExtensionLower(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return {};
    }
    return ToLowerCopy(path.substr(dot));
}

inline bool IsVideoExtension(const std::wstring& extLower) {
    static constexpr const wchar_t* kVideoExts[] = {
        L".mp4", L".mkv", L".mov", L".avi", L".webm", L".flv",
        L".wmv", L".m4v", L".ts",  L".m2ts", L".mpg", L".mpeg",
        L".rmvb", L".3gp",
    };
    for (const wchar_t* e : kVideoExts) {
        if (extLower == e) return true;
    }
    return false;
}

inline bool IsImageExtension(const std::wstring& extLower) {
    static constexpr const wchar_t* kImgExts[] = {
        L".png", L".jpg", L".jpeg", L".webp", L".gif",
        L".bmp", L".ico", L".heic", L".tif",  L".tiff", L".svg",
    };
    for (const wchar_t* e : kImgExts) {
        if (extLower == e) return true;
    }
    return false;
}

inline ClipboardCategory ClassifyTextCategory(const std::wstring& rawText) {
    const std::wstring trimmed = TrimCopy(rawText);
    if (trimmed.empty()) return ClipboardCategory::Text;
    // 多行文本只要不是纯单行 URL 就归类为文字
    if (trimmed.find(L'\n') != std::wstring::npos || trimmed.find(L'\r') != std::wstring::npos) {
        return ClipboardCategory::Text;
    }
    if (trimmed.find(L' ') != std::wstring::npos || trimmed.find(L'\t') != std::wstring::npos) {
        return ClipboardCategory::Text;
    }
    const std::wstring low = ToLowerCopy(trimmed);
    if (low.rfind(L"https://", 0) == 0 || low.rfind(L"http://", 0) == 0 ||
        low.rfind(L"ftp://", 0) == 0 || low.rfind(L"www.", 0) == 0 ||
        low.rfind(L"mailto:", 0) == 0 || low.rfind(L"magnet:?", 0) == 0) {
        return ClipboardCategory::Link;
    }
    return ClipboardCategory::Text;
}

inline ClipboardCategory ClassifyFilesCategory(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return ClipboardCategory::File;
    bool allVideo = true;
    bool allImage = true;
    for (const auto& p : paths) {
        const std::wstring ext = ExtractExtensionLower(p);
        if (!IsVideoExtension(ext)) allVideo = false;
        if (!IsImageExtension(ext)) allImage = false;
    }
    if (allVideo) return ClipboardCategory::Video;
    if (allImage) return ClipboardCategory::Image;
    return ClipboardCategory::File;
}

inline const wchar_t* CategoryLabel(ClipboardCategory cat) {
    switch (cat) {
        case ClipboardCategory::All:   return L"全部";
        case ClipboardCategory::Text:  return L"文字";
        case ClipboardCategory::Link:  return L"链接";
        case ClipboardCategory::Image: return L"图片";
        case ClipboardCategory::File:  return L"文件";
        case ClipboardCategory::Video: return L"视频";
    }
    return L"全部";
}

inline std::wstring CategoryKey(ClipboardCategory cat) {
    switch (cat) {
        case ClipboardCategory::Text:  return L"text";
        case ClipboardCategory::Link:  return L"link";
        case ClipboardCategory::Image: return L"image";
        case ClipboardCategory::File:  return L"file";
        case ClipboardCategory::Video: return L"video";
        default:                       return L"all";
    }
}

inline ClipboardCategory ParseCategoryKey(const std::wstring& key) {
    const std::wstring low = ToLowerCopy(key);
    if (low == L"text") return ClipboardCategory::Text;
    if (low == L"link") return ClipboardCategory::Link;
    if (low == L"image") return ClipboardCategory::Image;
    if (low == L"file") return ClipboardCategory::File;
    if (low == L"video") return ClipboardCategory::Video;
    return ClipboardCategory::All;
}

// 把不完整的数量放在标题开头，窄列表截断文件名时仍能看到提示。
inline std::wstring FileSelectionTitle(const std::wstring& firstName, size_t stored, size_t total) {
    if (stored < total) {
        return L"已截取 " + std::to_wstring(stored) + L"/" + std::to_wstring(total) + L" 项 · " + firstName;
    }
    return stored == 1 ? firstName : firstName + L" 等 " + std::to_wstring(stored) + L" 项";
}

// 插入/去重（若同指纹条目已存在，保留置顶状态并更新时间戳置顶到非置顶区首部），并保持置顶项优先排序。
// 返回被去重替换或因超出 maxItems 被淘汰的旧条目列表，供调用方清理孤儿 PNG 与缩略图缓存。
inline std::vector<ClipboardItem> UpsertClipboardItem(std::vector<ClipboardItem>& items,
                                                      ClipboardItem incoming,
                                                      size_t maxItems = 80) {
    std::vector<ClipboardItem> evicted;
    if (!incoming.signature.empty()) {
        for (auto it = items.begin(); it != items.end(); ++it) {
            // 兼容旧版按 TrimCopy 生成的指纹。正文仍须逐字相等，不能替换不同缩进的置顶内容。
            if (it->signature == incoming.signature && it->category == incoming.category &&
                it->text == incoming.text) {
                incoming.pinned = incoming.pinned || it->pinned;
                if (incoming.imageCachePath.empty() && !it->imageCachePath.empty()) {
                    incoming.imageCachePath = it->imageCachePath;
                    ClipboardItem replaced = std::move(*it);
                    replaced.imageCachePath.clear();
                    evicted.push_back(std::move(replaced));
                } else {
                    evicted.push_back(std::move(*it));
                }
                items.erase(it);
                break;
            }
        }
    }

    items.insert(items.begin(), std::move(incoming));

    std::stable_sort(items.begin(), items.end(), [](const ClipboardItem& a, const ClipboardItem& b) {
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        return a.timestampMs > b.timestampMs;
    });

    while (items.size() > maxItems) {
        // 优先淘汰末尾最旧的非置顶项
        auto victim = items.end();
        for (auto it = items.end(); it != items.begin();) {
            --it;
            if (!it->pinned) {
                victim = it;
                break;
            }
        }
        if (victim != items.end()) {
            evicted.push_back(std::move(*victim));
            items.erase(victim);
        } else {
            evicted.push_back(std::move(items.back()));
            items.pop_back();
        }
    }
    return evicted;
}

inline std::vector<ClipboardItem> FilterClipboardItems(const std::vector<ClipboardItem>& items,
                                                       ClipboardCategory cat) {
    if (cat == ClipboardCategory::All) return items;
    std::vector<ClipboardItem> out;
    out.reserve(items.size());
    for (const auto& it : items) {
        if (it.category == cat) out.push_back(it);
    }
    return out;
}

}  // namespace clipboard_logic
