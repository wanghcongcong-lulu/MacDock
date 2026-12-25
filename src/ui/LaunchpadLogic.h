#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace launchpad_logic {

// 未显式选中时只打开当前页结果，左侧常用项不会截走回车。
template<class Cell>
size_t EnterTarget(const std::vector<Cell>& visible, int focused) {
    if (focused >= 0 && static_cast<size_t>(focused) < visible.size()) return visible[focused].appIndex;
    for (const auto& cell : visible) if (!cell.isFrequentPane) return cell.appIndex;
    return SIZE_MAX;
}


// 判断后台图标加载完成通知是否真的影响当前可见页（仅当当前页存在“数据已就绪但尚未上传 GPU”的图标时才重绘），
// 彻底消除后台扫描 480 个应用时产生的数十次无意义整屏重绘闪烁！
inline bool NeedsRedrawForVisiblePage(const std::vector<size_t>& visibleAppIndices,
                                      const std::vector<bool>& iconReady,
                                      const std::vector<bool>& gpuUploaded) {
    for (size_t idx : visibleAppIndices) {
        if (idx < iconReady.size() && idx < gpuUploaded.size()) {
            if (iconReady[idx] && !gpuUploaded[idx]) {
                return true;
            }
        }
    }
    return false;
}

// 判断搜索框光标定时器是否需要触发顶栏轻量化重绘（RedrawChromeOnly 绝不重绘图标网格，零闪烁）：
// 无论搜索词是否为空，只要窗口可见、搜索框聚焦且非过渡动画期，均允许光标清晰闪烁。
inline bool ShouldBlinkCaretRedraw(bool visible, bool searchFocused, bool /*hasQueryText*/,
                                   bool transitionAnimating) {
    return visible && searchFocused && !transitionAnimating;
}

// ----------------------------------------------------------------------------
// 启动台智能应用分类（全部 / 社交 / 办公 / 开发 / 影音 / 游戏 / 工具）+ 自定义覆盖
// ----------------------------------------------------------------------------

inline constexpr const wchar_t* kCatAll = L"all";
inline constexpr const wchar_t* kCatSocial = L"social";
inline constexpr const wchar_t* kCatOffice = L"office";
inline constexpr const wchar_t* kCatDev = L"dev";
inline constexpr const wchar_t* kCatMedia = L"media";
inline constexpr const wchar_t* kCatGame = L"game";
inline constexpr const wchar_t* kCatSystem = L"system";

inline std::wstring ClassifyAppCategory(
    const std::wstring& nameLower, const std::wstring& targetLower,
    const std::unordered_map<std::wstring, std::wstring>& customOverrides = {}) {
    if (!customOverrides.empty()) {
        auto it = customOverrides.find(targetLower);
        if (it != customOverrides.end() && !it->second.empty()) return it->second;
    }

    // 明确应用名先于 qq、obs 等短词。只对文件名做精确匹配，不让父目录抢先命中。
    const auto slash = targetLower.find_last_of(L"\\/");
    const auto leaf = std::wstring_view(targetLower).substr(slash == std::wstring::npos ? 0 : slash + 1);
    if (leaf == L"qqmusic.exe" || nameLower == L"qqmusic" || nameLower == L"qq音乐") return kCatMedia;
    if (leaf == L"obsidian.exe" || nameLower == L"obsidian") return kCatOffice;

    auto hasAny = [&](std::initializer_list<const wchar_t*> keys) {
        for (const wchar_t* k : keys) {
            if (nameLower.find(k) != std::wstring::npos || targetLower.find(k) != std::wstring::npos) {
                return true;
            }
        }
        return false;
    };

    if (hasAny({L"微信", L"wechat", L"weixin", L"qq", L"tim", L"telegram", L"discord", L"slack", L"飞书",
                L"feishu", L"lark", L"钉钉", L"dingtalk", L"zoom", L"腾讯会议", L"wemeet", L"skype",
                L"whatsapp"})) {
        return kCatSocial;
    }
    if (hasAny({L"vscode", L"visual studio", L"cursor", L"windsurf", L"antigravity", L"trae", L"pycharm",
                L"intellij", L"webstorm", L"clion", L"goland", L"android studio", L"git", L"docker",
                L"terminal", L"powershell", L"cmd", L"wsl", L"python", L"node", L"postman", L"apifox",
                L"navicat", L"dbeaver", L"xshell", L"mobaxterm", L"workbuddy", L"codex"})) {
        return kCatDev;
    }
    if (hasAny({L"音乐", L"music", L"cloudmusic", L"qqmusic", L"kugou", L"kuwo", L"spotify", L"bilibili",
                L"哔哩", L"抖音", L"douyin", L"potplayer", L"vlc", L"mpv", L"爱奇艺", L"腾讯视频", L"优酷",
                L"剪映", L"jianying", L"capcut", L"premiere", L"photoshop", L"obs", L"audition"})) {
        return kCatMedia;
    }
    if (hasAny({L"steam", L"epic", L"wegame", L"riot", L"battle.net", L"ubisoft", L"ea app", L"原神",
                L"genshin", L"星穹铁道", L"鸣潮", L"绝区零", L"黑神话", L"minecraft", L"xbox", L"uu加速",
                L"雷神加速"})) {
        return kCatGame;
    }
    if (hasAny({L"word", L"excel", L"powerpoint", L"outlook", L"onenote", L"wps", L"office", L"notion",
                L"obsidian", L"typora", L"语雀", L"有道云", L"印象笔记", L"xmind", L"pdf", L"acrobat",
                L"邮箱", L"mail", L"thunderbird", L"chatgpt", L"claude", L"deepseek", L"豆包", L"doubao",
                L"kimi", L"gemini"})) {
        return kCatOffice;
    }
    return kCatSystem;
}

// 双栏布局左侧「常用应用」排序筛选：优先按真实启动频次降序，频次不足时自动用 Dock 固定应用补齐
struct FrequentCandidate {
    size_t appIndex = 0;
    int launchCount = 0;
    bool isPinned = false;
};

inline std::vector<size_t> SelectFrequentApps(std::vector<FrequentCandidate> candidates, size_t maxCount) {
    if (maxCount == 0 || candidates.empty()) return {};
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const FrequentCandidate& a, const FrequentCandidate& b) {
                         if (a.launchCount != b.launchCount) return a.launchCount > b.launchCount;
                         if (a.isPinned != b.isPinned) return a.isPinned > b.isPinned;
                         return a.appIndex < b.appIndex;
                     });
    std::vector<size_t> out;
    out.reserve(std::min(maxCount, candidates.size()));
    for (const auto& c : candidates) {
        if (c.launchCount > 0 || c.isPinned || out.size() < std::min<size_t>(6, maxCount)) {
            out.push_back(c.appIndex);
            if (out.size() >= maxCount) break;
        }
    }
    return out;
}

// 顶部菜单栏颜色感知：先转换为线性光域计算 WCAG 相对亮度，再决定白字或深邃黑字
inline float SrgbChannelToLinear(uint8_t c) {
    const float s = static_cast<float>(c) / 255.0f;
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

inline float ComputeRelativeLuminance(uint8_t r, uint8_t g, uint8_t b) {
    return 0.2126f * SrgbChannelToLinear(r) + 0.7152f * SrgbChannelToLinear(g) +
           0.0722f * SrgbChannelToLinear(b);
}

inline void CompositeTintOverBackground(uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                        uint8_t tintR, uint8_t tintG, uint8_t tintB,
                                        float alpha01,
                                        uint8_t& outR, uint8_t& outG, uint8_t& outB) {
    const float a = std::clamp(alpha01, 0.0f, 1.0f);
    const float inv = 1.0f - a;
    outR = static_cast<uint8_t>(std::clamp(std::lround(bgR * inv + tintR * a), 0L, 255L));
    outG = static_cast<uint8_t>(std::clamp(std::lround(bgG * inv + tintG * a), 0L, 255L));
    outB = static_cast<uint8_t>(std::clamp(std::lround(bgB * inv + tintB * a), 0L, 255L));
}

inline bool ShouldUseWhiteMenuBarForeground(uint8_t r, uint8_t g, uint8_t b, bool pureTransparentOverDesktop) {
    const float lum = ComputeRelativeLuminance(r, g, b);
    // 桌面全透时保持 macOS 原生纯白带微阴影文字质感，仅在极亮白壁纸 (>=0.62) 或亮白实底标题栏 (>=0.50) 时切换深炭黑字
    return pureTransparentOverDesktop ? (lum < 0.62f) : (lum < 0.50f);
}

inline float ComputeWcagContrastRatio(float lumA, float lumB) {
    const float hi = std::max(lumA, lumB);
    const float lo = std::min(lumA, lumB);
    return (hi + 0.05f) / (lo + 0.05f);
}

inline uint8_t LinearLuminanceToSrgbByte(float lin) {
    const float clamped = std::clamp(lin, 0.0f, 1.0f);
    const float srgb = (clamped <= 0.0031308f)
                           ? (clamped * 12.92f)
                           : (1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp(std::lround(srgb * 255.0f), 0L, 255L));
}

struct ClearGlassResolveResult {
    bool dark = true;
    uint8_t tintR = 16;
    uint8_t tintG = 22;
    uint8_t tintB = 34;
    uint8_t tintA = 112;
    float effectiveAlpha = 0.44f;
};

// Item 15：iOS 26 清透液态玻璃（及极光/水晶/柔雾模式）背景与白色前景文字自适应对比度解算器：
// 根治浅色系统主题或 lume_liquid 冰晶浅白底色叠加白色文字造成的「白底白字」对比度灾难，
// 根据背景壁纸相对亮度平滑抬升冷烟熏液态玻璃着底浓度，在保留通透毛玻璃质感的同时保证 >= 4.5:1 WCAG 对比度。
inline ClearGlassResolveResult ResolveClearGlassSurface(const std::wstring& glassStyle,
                                                        bool baseDark,
                                                        uint8_t baseTintR, uint8_t baseTintG, uint8_t baseTintB,
                                                        float effAlpha,
                                                        bool preferLightFrost,
                                                        bool hasBgLum,
                                                        float bgLum) {
    ClearGlassResolveResult out{};
    const float clampedUserAlpha = std::clamp(effAlpha, 0.0f, 0.92f);
    const float effectiveBgLum = hasBgLum ? std::clamp(bgLum, 0.0f, 1.0f) : 0.78f;
    const uint8_t bgGray = LinearLuminanceToSrgbByte(effectiveBgLum);

    auto solveMinAlphaForWhiteText = [&](uint8_t tr, uint8_t tg, uint8_t tb,
                                         float minFloor, float maxCap, float targetContrast) -> float {
        constexpr float kWhiteTextLum = 0.962f;  // #FAFBFD
        float solved = minFloor;
        for (float a = minFloor; a <= maxCap + 0.001f; a += 0.02f) {
            const float ca = std::min(a, maxCap);
            uint8_t cr = 0, cg = 0, cb = 0;
            CompositeTintOverBackground(bgGray, bgGray, bgGray, tr, tg, tb, ca, cr, cg, cb);
            const float compLum = ComputeRelativeLuminance(cr, cg, cb);
            solved = ca;
            if (ComputeWcagContrastRatio(compLum, kWhiteTextLum) >= targetContrast) {
                break;
            }
        }
        return solved;
    };

    if (glassStyle == L"zero_pure") {
        out.dark = true;
        out.tintR = 14;
        out.tintG = 18;
        out.tintB = 28;
        const float minFloor = (clampedUserAlpha < 0.02f) ? 0.06f : 0.24f;
        const float maxCap = (clampedUserAlpha < 0.02f) ? 0.44f : 0.56f;
        const float needA = (effectiveBgLum > 0.34f)
                                ? solveMinAlphaForWhiteText(out.tintR, out.tintG, out.tintB, minFloor, maxCap, 4.2f)
                                : minFloor;
        out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, needA), minFloor, 0.86f);
    } else if (glassStyle == L"aurora_prism") {
        out.dark = true;
        out.tintR = 18;
        out.tintG = 28;
        out.tintB = 52;
        const float needA = solveMinAlphaForWhiteText(out.tintR, out.tintG, out.tintB, 0.28f, 0.62f, 4.8f);
        out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, needA), 0.28f, 0.92f);
    } else if (glassStyle == L"frosted_silk") {
        out.dark = (clampedUserAlpha < 0.44f) ? true : baseDark;
        if (out.dark) {
            const float baseLum = ComputeRelativeLuminance(baseTintR, baseTintG, baseTintB);
            if (baseLum > 0.08f) {
                out.tintR = 18;
                out.tintG = 24;
                out.tintB = 36;
            } else {
                out.tintR = baseTintR;
                out.tintG = baseTintG;
                out.tintB = baseTintB;
            }
            const float needA = solveMinAlphaForWhiteText(out.tintR, out.tintG, out.tintB, 0.30f, 0.62f, 4.8f);
            out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, needA), 0.30f, 0.92f);
        } else {
            out.tintR = baseTintR;
            out.tintG = baseTintG;
            out.tintB = baseTintB;
            out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, 0.66f), 0.66f, 0.92f);
        }
    } else {
        // 默认 "ios26_clear" 与 "sync_dock"
        const bool explicitLightFrost = (glassStyle == L"sync_dock")
                                            ? (!baseDark && clampedUserAlpha >= 0.42f)
                                            : (preferLightFrost && clampedUserAlpha >= 0.50f);
        out.dark = !explicitLightFrost;
        if (out.dark) {
            const float baseLum = ComputeRelativeLuminance(baseTintR, baseTintG, baseTintB);
            if (glassStyle == L"ios26_clear" || baseLum > 0.08f) {
                // 采用冷调烟熏液态深玻璃基底，绝不在白字模式下残留亮白冰晶底色
                out.tintR = 16;
                out.tintG = 22;
                out.tintB = 34;
            } else {
                out.tintR = baseTintR;
                out.tintG = baseTintG;
                out.tintB = baseTintB;
            }
            const float needA = solveMinAlphaForWhiteText(out.tintR, out.tintG, out.tintB, 0.28f, 0.62f, 4.8f);
            out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, needA), 0.28f, 0.92f);
        } else {
            out.tintR = (ComputeRelativeLuminance(baseTintR, baseTintG, baseTintB) < 0.65f) ? 244 : baseTintR;
            out.tintG = (ComputeRelativeLuminance(baseTintR, baseTintG, baseTintB) < 0.65f) ? 248 : baseTintG;
            out.tintB = (ComputeRelativeLuminance(baseTintR, baseTintG, baseTintB) < 0.65f) ? 254 : baseTintB;
            out.effectiveAlpha = std::clamp(std::max(clampedUserAlpha, 0.68f), 0.68f, 0.92f);
        }
    }

    out.tintA = static_cast<uint8_t>(std::clamp(std::lround(out.effectiveAlpha * 255.0f), 0L, 238L));
    return out;
}

// 启动台网格鱼眼弹簧放大计算（#3 复刻 Dock 栏丝滑弹簧鱼眼缩放 + 上浮 + 邻位微推开效果）
struct GridFisheyeTarget {
    float scale = 1.0f;
    float liftY = 0.0f;
    float pushX = 0.0f;
    float pushY = 0.0f;
};

inline GridFisheyeTarget ComputeGridFisheyeTarget(float slotCenterX, float slotCenterY, float pointerX,
                                                  float pointerY, bool pointerActive,
                                                  float sigmaDip = 88.0f, float maxExtraScale = 0.34f) {
    GridFisheyeTarget out{};
    if (!pointerActive || sigmaDip <= 1.0f) return out;

    const float dx = slotCenterX - pointerX;
    const float dy = slotCenterY - pointerY;
    const float distSq = dx * dx + dy * dy;
    const float cutoff = sigmaDip * 2.55f;
    if (distSq >= cutoff * cutoff) return out;

    const float dist = std::sqrt(distSq);
    const float gaussian = std::exp(-0.5f * (distSq / (sigmaDip * sigmaDip)));
    out.scale = 1.0f + maxExtraScale * gaussian;
    out.liftY = -9.0f * gaussian;

    // 邻近图标随中心图标放大产生柔和径向弹性礼让推开，避免大图标遮挡相邻图标
    if (dist > 4.0f) {
        const float normD = dist / sigmaDip;
        const float pushMag = 9.5f * normD * std::exp(-0.55f * normD * normD);
        out.pushX = (dx / dist) * pushMag;
        out.pushY = (dy / dist) * pushMag * 0.65f;
    }
    return out;
}

// 批量移除与图标回收站集合操作辅助（供单元测试覆盖多选/单选恢复与批量移入回收站）
inline void BatchAddHiddenTargets(std::unordered_set<std::wstring>& hiddenSet,
                                  const std::vector<std::wstring>& toHide) {
    for (const auto& t : toHide) {
        if (!t.empty()) hiddenSet.insert(t);
    }
}

inline size_t BatchRestoreHiddenTargets(std::unordered_set<std::wstring>& hiddenSet,
                                        const std::vector<std::wstring>& toRestore) {
    size_t restored = 0;
    for (const auto& t : toRestore) {
        if (!t.empty()) restored += hiddenSet.erase(t);
    }
    return restored;
}

// ----------------------------------------------------------------------------
// 启动台翻页交互布局与命中测试（左右“<”“>”按钮 + 底部页码指示器点击翻页 + 首末页/当前页状态）
// ----------------------------------------------------------------------------

enum class PaginationHitKind {
    None = 0,
    SidePrev,
    SideNext,
    BottomPrev,
    BottomNext,
    PageDot,
};

struct PaginationHitResult {
    PaginationHitKind kind = PaginationHitKind::None;
    int targetPage = -1;
    bool enabled = false;
};

struct PaginationLayoutDip {
    int currentPage = 0;
    int totalPages = 1;
    bool canPrev = false;
    bool canNext = false;

    float sidePrevX = 0.0f, sidePrevY = 0.0f, sidePrevW = 30.0f, sidePrevH = 56.0f;
    float sideNextX = 0.0f, sideNextY = 0.0f, sideNextW = 30.0f, sideNextH = 56.0f;

    float barX = 0.0f, barY = 0.0f, barW = 0.0f, barH = 24.0f;
    float botPrevX = 0.0f, botPrevW = 28.0f;
    float botNextX = 0.0f, botNextW = 28.0f;
    float dotsStartX = 0.0f;
    float dotCenterY = 0.0f;
    float dotSlotW = 18.0f;
    int dotFirstPage = 0;
    int dotVisibleCount = 1;
};

inline PaginationLayoutDip ComputePaginationLayout(float widthDip, float heightDip, bool windowed,
                                                   int currentPage, int totalPages) {
    PaginationLayoutDip lay{};
    lay.totalPages = std::max(1, totalPages);
    lay.currentPage = std::clamp(currentPage, 0, lay.totalPages - 1);
    lay.canPrev = (lay.currentPage > 0);
    lay.canNext = (lay.currentPage + 1 < lay.totalPages);

    const float topBase = windowed ? 104.0f : 124.0f;
    const float bottomPad = windowed ? 66.0f : 86.0f;
    const float midY = topBase + std::max(200.0f, heightDip - topBase - bottomPad) * 0.5f;

    lay.sidePrevW = 30.0f;
    lay.sidePrevH = 56.0f;
    lay.sidePrevX = windowed ? 6.0f : 22.0f;
    lay.sidePrevY = midY - lay.sidePrevH * 0.5f;

    lay.sideNextW = 30.0f;
    lay.sideNextH = 56.0f;
    lay.sideNextX = widthDip - (windowed ? 36.0f : 52.0f);
    lay.sideNextY = midY - lay.sideNextH * 0.5f;

    lay.dotCenterY = heightDip - (windowed ? 45.0f : 56.0f);
    lay.barH = 24.0f;
    lay.barY = lay.dotCenterY - lay.barH * 0.5f;
    lay.dotSlotW = 18.0f;
    lay.botPrevW = 28.0f;
    lay.botNextW = 28.0f;

    // 32+ 页在窄窗口下自动滑动窗口折叠圆点，确保页码胶囊绝不溢出窗口左右边界
    const float availBarW = std::max(150.0f, widthDip - 240.0f);
    const int maxDotsByWidth =
        std::clamp(static_cast<int>(std::floor((availBarW - lay.botPrevW - lay.botNextW - 12.0f) / lay.dotSlotW)),
                   5, 15);
    lay.dotVisibleCount = std::min(lay.totalPages, maxDotsByWidth);
    if (lay.totalPages <= lay.dotVisibleCount) {
        lay.dotFirstPage = 0;
    } else {
        lay.dotFirstPage =
            std::clamp(lay.currentPage - lay.dotVisibleCount / 2, 0, lay.totalPages - lay.dotVisibleCount);
    }

    const float dotsTotalW = static_cast<float>(lay.dotVisibleCount) * lay.dotSlotW;
    lay.barW = lay.botPrevW + dotsTotalW + lay.botNextW + 12.0f;
    lay.barX = (widthDip - lay.barW) * 0.5f;
    lay.botPrevX = lay.barX + 2.0f;
    lay.dotsStartX = lay.botPrevX + lay.botPrevW + 4.0f;
    lay.botNextX = lay.dotsStartX + dotsTotalW + 4.0f;
    return lay;
}

inline PaginationHitResult HitTestPagination(const PaginationLayoutDip& lay, float dipX, float dipY) {
    PaginationHitResult res{};
    if (dipX >= lay.sidePrevX && dipX <= lay.sidePrevX + lay.sidePrevW &&
        dipY >= lay.sidePrevY && dipY <= lay.sidePrevY + lay.sidePrevH) {
        res.kind = PaginationHitKind::SidePrev;
        res.enabled = lay.canPrev;
        res.targetPage = lay.canPrev ? (lay.currentPage - 1) : lay.currentPage;
        return res;
    }
    if (dipX >= lay.sideNextX && dipX <= lay.sideNextX + lay.sideNextW &&
        dipY >= lay.sideNextY && dipY <= lay.sideNextY + lay.sideNextH) {
        res.kind = PaginationHitKind::SideNext;
        res.enabled = lay.canNext;
        res.targetPage = lay.canNext ? (lay.currentPage + 1) : lay.currentPage;
        return res;
    }
    if (dipX >= lay.barX - 4.0f && dipX <= lay.barX + lay.barW + 4.0f &&
        dipY >= lay.barY - 3.0f && dipY <= lay.barY + lay.barH + 3.0f) {
        if (dipX < lay.dotsStartX) {
            res.kind = PaginationHitKind::BottomPrev;
            res.enabled = lay.canPrev;
            res.targetPage = lay.canPrev ? (lay.currentPage - 1) : lay.currentPage;
            return res;
        }
        if (dipX >= lay.botNextX - 2.0f) {
            res.kind = PaginationHitKind::BottomNext;
            res.enabled = lay.canNext;
            res.targetPage = lay.canNext ? (lay.currentPage + 1) : lay.currentPage;
            return res;
        }
        const int localIdx = std::clamp(static_cast<int>((dipX - lay.dotsStartX) / lay.dotSlotW), 0,
                                        std::max(0, lay.dotVisibleCount - 1));
        const int dotPage = std::clamp(lay.dotFirstPage + localIdx, 0, lay.totalPages - 1);
        res.kind = PaginationHitKind::PageDot;
        if (lay.totalPages > 1) {
            res.enabled = true;
            res.targetPage = (dotPage != lay.currentPage) ? dotPage : ((lay.currentPage + 1) % lay.totalPages);
        } else {
            res.enabled = false;
            res.targetPage = 0;
        }
        return res;
    }
    return res;
}

// 启动台动画暂停闸门：只有启动台真实可见且处于动画期时才允许短暂暂停 Dock 后台定时器；
// 隐藏态（含 Hide() 后延迟到达的 WM_MOUSELEAVE）绝不允许返回 true 导致 Dock 自动隐藏与窗口同步停摆！
inline bool IsLaunchpadAnimationActive(bool visible, bool animating, bool fisheyeAnimating) {
    return visible && (animating || fisheyeAnimating);
}

}  // namespace launchpad_logic
