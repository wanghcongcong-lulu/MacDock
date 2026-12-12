#pragma once
// 第三方「基础卡片」提供方 v1。
// 约定目录：%LOCALAPPDATA%\MacDock\WidgetProviders\<providerId>\
//   manifest.json —— 协议版本、提供方 ID（与目录名一致）、应用名、组件列表（ID/名称/模板/尺寸/相对数据文件）
//   <data>.json   —— 由应用自行更新的标题、数值、列表与可选本地图像
// 宿主只用内置模板（summary/list）渲染，不执行脚本、DLL、命令，不加载远程内容。

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "widgets/WidgetGallery.h"

namespace widget_providers {

constexpr int kProtocolVersion = 1;
constexpr std::size_t kMaxManifestBytes = 64 * 1024;
constexpr std::size_t kMaxDataBytes = 256 * 1024;
constexpr std::size_t kMaxImageBytes = 1024 * 1024;
// 像素尺寸上限：小文件也可能是高压缩比的巨图，按文件头拒绝，避免 UI 线程全分辨率解码。
constexpr std::uint32_t kMaxImageSidePx = 1024;
constexpr std::size_t kMaxImageHeaderScanBytes = 256 * 1024;
constexpr std::size_t kMaxWidgetsPerProvider = 16;
constexpr std::size_t kMaxListItems = 8;
constexpr std::size_t kMaxTextChars = 120;
constexpr std::size_t kMaxPathChars = 160;

// 从 PNG（IHDR）或 JPEG（SOF0..SOF15）文件头读出像素尺寸；无法识别、截断或尺寸为零返回 false。
bool ImageHeaderSize(std::string_view bytes, std::uint32_t* width, std::uint32_t* height);

struct ProviderWidget {
    std::wstring id;
    std::wstring name;
    std::wstring templateKind;  // "summary" | "list"
    std::wstring dataFile;      // 相对提供方目录，已做语法校验
    std::vector<widget_gallery::WidgetSize> sizes;  // 去重并按 small→large 排序
};

struct ProviderManifest {
    std::wstring providerId;
    std::wstring appName;
    std::vector<ProviderWidget> widgets;
};

struct CardItem {
    std::wstring label;
    std::wstring value;
};

struct CardData {
    std::wstring title;
    std::wstring subtitle;
    std::wstring value;
    std::wstring caption;
    std::wstring image;      // 原始相对路径（ParseCardData 输出）
    std::wstring imagePath;  // 已校验的绝对路径；为空表示无图或被拒绝（ProviderStore 输出）
    std::vector<CardItem> items;
};

// 纯解析：dirName 为提供方目录名，必须与清单 providerId 一致。无可用组件视为无效。
bool ParseManifest(std::wstring_view dirName, std::string_view utf8Json, ProviderManifest* out, std::wstring* error);
bool ParseCardData(std::string_view utf8Json, CardData* out, std::wstring* error);

// 相对路径语法校验：拒绝空、绝对路径、盘符/冒号、UNC、".." 段与过长路径。
bool IsSafeRelativePath(std::wstring_view relative);

// 把相对路径解析到 baseDir 内：语法校验 + 规范化后必须仍在 baseDir 之下，且路径上不得有重解析点。
bool ResolveInside(const std::wstring& baseDir, std::wstring_view relative, std::wstring* outAbs);

std::wstring DefaultProvidersRoot();

class ProviderStore {
public:
    explicit ProviderStore(std::wstring root = DefaultProvidersRoot());

    // 发现全部有效提供方；坏包、超限或非法目录名直接跳过，不影响其他包。
    std::vector<ProviderManifest> Scan() const;
    // 冷启动按已保存实例的 provider ID 直接加载清单，不需要先打开图库。
    bool LoadManifest(const std::wstring& providerId, ProviderManifest* out) const;
    // 读取卡片数据。读取/解析失败时若有最近有效快照，返回 true 且 *stale = true。
    bool ReadCard(const std::wstring& providerId, const std::wstring& widgetId, CardData* out, bool* stale);

    const std::wstring& Root() const { return m_root; }

private:
    std::wstring m_root;
    std::mutex m_mutex;
    std::map<std::wstring, CardData> m_lastGood;
};

}  // namespace widget_providers
