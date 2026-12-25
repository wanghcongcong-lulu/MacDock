#include "pch.h"

#include "app/Theme.h"

namespace {

bool TryReadPersonalizeDword(const wchar_t* name, bool& outVal) {
    DWORD val = 0;
    DWORD size = sizeof(val);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        name,
        RRF_RT_REG_DWORD,
        nullptr,
        &val,
        &size);
    if (st != ERROR_SUCCESS) return false;
    outVal = (val != 0);
    return true;
}

bool ReadPersonalizeDword(const wchar_t* name, DWORD fallback) {
    bool v = (fallback != 0);
    if (TryReadPersonalizeDword(name, v)) return v;
    return fallback != 0;
}

// P3-17：注册表 AppsUseLightTheme 不可读时，基于 DWM 主题色感知亮度推断明暗兜底
bool InferLightThemeFromDwmColor(bool fallback) {
    DWORD argb = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&argb, &opaque))) {
        const float r = static_cast<float>((argb >> 16) & 0xFF);
        const float g = static_cast<float>((argb >> 8) & 0xFF);
        const float b = static_cast<float>(argb & 0xFF);
        const float luma = 0.299f * r + 0.587f * g + 0.114f * b;
        return luma >= 145.0f;
    }
    return fallback;
}

bool IsHighContrastActive() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
           (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

bool IsEnergySaverActive() {
    SYSTEM_POWER_STATUS sps{};
    return GetSystemPowerStatus(&sps) && (sps.SystemStatusFlag != 0);
}

RgbaColor BlendRgb(const RgbaColor& a, const RgbaColor& b, float t, uint8_t alpha) {
    const float k = std::clamp(t, 0.0f, 1.0f);
    const auto lerpU8 = [&](uint8_t u, uint8_t v) -> uint8_t {
        return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(u * (1.0f - k) + v * k)), 0, 255));
    };
    return RgbaColor{lerpU8(a.r, b.r), lerpU8(a.g, b.g), lerpU8(a.b, b.b), alpha};
}

}  // namespace

Theme Theme::Dark(bool transparency) {
    Theme t;
    t.dark = true;
    t.transparency = transparency;
    // iOS 26 / macOS Tahoe 液态玻璃（暗色）：低浊度冰透着底 + 明亮折射高光，彻底摒弃死板黑线
    t.tint = {20, 24, 34, 82};
    t.solidTint = {28, 30, 38, 232};
    t.outerBorder = {255, 255, 255, 42};
    t.innerTop = {255, 255, 255, 132};
    t.innerBottom = {210, 228, 255, 58};
    t.separator = {255, 255, 255, 76};
    t.indicator = {255, 255, 255, 235};
    t.tooltipTint = {26, 30, 42, 132};
    t.tooltipSolidTint = {34, 38, 48, 238};
    t.tooltipBorder = {255, 255, 255, 86};
    t.tooltipText = {248, 250, 255, 255};
    t.noiseOpacity = transparency ? 0.012f : 0.008f;
    t.shadowOpacity = 0.34f;
    return t;
}

Theme Theme::Light(bool transparency) {
    Theme t;
    t.dark = false;
    t.transparency = transparency;
    // iOS 26 / macOS Tahoe 液态玻璃（浅色）：晶莹雪白光学着底 + 强折射白边
    t.tint = {244, 248, 255, 96};
    t.solidTint = {242, 246, 252, 236};
    t.outerBorder = {255, 255, 255, 138};
    t.innerTop = {255, 255, 255, 238};
    t.innerBottom = {235, 244, 255, 138};
    t.separator = {18, 24, 38, 52};
    t.indicator = {24, 28, 36, 220};
    t.tooltipTint = {248, 250, 255, 146};
    t.tooltipSolidTint = {244, 247, 252, 240};
    t.tooltipBorder = {255, 255, 255, 160};
    t.tooltipText = {20, 22, 28, 255};
    t.noiseOpacity = transparency ? 0.010f : 0.006f;
    t.shadowOpacity = 0.22f;
    return t;
}

Theme Theme::Detect() {
    bool lightApps = true;
    if (!TryReadPersonalizeDword(L"AppsUseLightTheme", lightApps)) {
        lightApps = InferLightThemeFromDwmColor(true);
    }
    bool transparency = ReadPersonalizeDword(L"EnableTransparency", 1);
    // 关键修复（Windows 11 节能模式防纯黑）：开启节能模式时 DWM 会直接切断 HostBackdropBrush 采样并输出纯黑 (0,0,0,255)，
    // 但不会修改注册表 EnableTransparency！必须主动检测 SystemStatusFlag 走优雅半透明玻璃降级。
    if (IsHighContrastActive() || IsEnergySaverActive()) transparency = false;
    return lightApps ? Light(transparency) : Dark(transparency);
}

Theme Theme::WithGlassOpacity(float opacity) const {
    Theme copy = *this;
    const float clamped = std::clamp(opacity, 0.00f, 0.92f);
    copy.tint.a = static_cast<uint8_t>(std::lround(clamped * 255.0f));
    return copy;
}

Theme Theme::ResolveDockStyle(const std::wstring& stylePreset, const std::wstring& tintStyle,
                              float glassOpacity) const {
    Theme t = WithGlassOpacity(glassOpacity);
    const uint8_t baseA = t.tint.a;

    // 1. 先按「色调倾向 (tintStyle)」确定基础色相、文字明暗与初始底色浓度（不再被 stylePreset 提前 return 屏蔽！）
    if (tintStyle == L"ice_crystal") {
        t.dark = false;
        t.tint = {216, 230, 250, baseA};
        t.solidTint = {224, 234, 248, 218};
        t.outerBorder = {255, 255, 255, 150};
        t.innerTop = {255, 255, 255, 232};
        t.innerBottom = {220, 238, 255, 136};
        t.tooltipText = {20, 24, 32, 255};
        t.shadowOpacity = 0.28f;
    } else if (tintStyle == L"frost_white") {
        t.dark = false;
        const uint8_t whiteA = (baseA == 0) ? 0 : static_cast<uint8_t>(std::min(255, static_cast<int>(baseA) + 18));
        t.tint = {248, 251, 255, whiteA};
        t.solidTint = {246, 249, 254, 234};
        t.outerBorder = {255, 255, 255, 180};
        t.innerTop = {255, 255, 255, 245};
        t.innerBottom = {240, 246, 255, 160};
        t.tooltipText = {20, 22, 28, 255};
        t.shadowOpacity = 0.24f;
    } else if (tintStyle == L"ocean_cyan") {
        t.dark = false;
        t.tint = {128, 208, 255, baseA};
        t.solidTint = {152, 214, 250, 220};
        t.outerBorder = {160, 232, 255, 168};
        t.innerTop = {225, 248, 255, 235};
        t.innerBottom = {145, 215, 255, 138};
        t.tooltipText = {16, 24, 34, 255};
        t.shadowOpacity = 0.30f;
    } else if (tintStyle == L"rose_quartz") {
        t.dark = false;
        t.tint = {255, 186, 218, baseA};
        t.solidTint = {248, 202, 226, 220};
        t.outerBorder = {255, 218, 238, 168};
        t.innerTop = {255, 242, 250, 235};
        t.innerBottom = {255, 198, 226, 138};
        t.tooltipText = {28, 18, 26, 255};
        t.shadowOpacity = 0.28f;
    } else if (tintStyle == L"obsidian_dark") {
        t.dark = true;
        const uint8_t darkA = (baseA == 0) ? 0 : static_cast<uint8_t>(std::max(24, static_cast<int>(baseA)));
        t.tint = {16, 20, 30, darkA};
        t.solidTint = {24, 28, 38, 228};
        t.outerBorder = {255, 255, 255, 68};
        t.innerTop = {210, 228, 255, 148};
        t.innerBottom = {160, 190, 240, 64};
        t.tooltipText = {248, 250, 255, 255};
        t.shadowOpacity = 0.42f;
    } else {
        if (t.dark) {
            t.tint = {44, 54, 74, baseA};
            t.solidTint = {48, 58, 78, 216};
        } else {
            t.tint = {244, 248, 255, baseA};
            t.solidTint = {242, 246, 252, 234};
        }
        t.innerTop.a = static_cast<uint8_t>(std::min(255, static_cast<int>(t.innerTop.a) + 46));
        t.innerBottom.a = static_cast<uint8_t>(std::min(255, static_cast<int>(t.innerBottom.a) + 22));
    }

    // 2. 再按「底托样式 (stylePreset)」正交叠加材质质感、高光边框与阴影对比度（同时完整保留用户所选色调色相！）
    if (stylePreset == L"lume_liquid") {
        // 参考开源项目 Lumedesktop 纯液态玻璃（Pure Liquid Glass）：
        // 中心水滴级零白雾极净折射（超低着底浓度 + 零颗粒噪点）+ 高饱和光学折射 + 棱镜焦散弯月面高光边缘
        const int scaledWaterA = static_cast<int>(std::lround(static_cast<float>(baseA) * 0.16f));
        const uint8_t waterAlpha = static_cast<uint8_t>(std::clamp(scaledWaterA, 6, 34));
        t.tint = BlendRgb(t.tint, t.dark ? RgbaColor{180, 225, 255, waterAlpha} : RgbaColor{245, 251, 255, waterAlpha},
                          0.45f, waterAlpha);
        t.solidTint = t.dark ? RgbaColor{22, 30, 44, 152} : RgbaColor{236, 245, 255, 168};
        t.outerBorder = {255, 255, 255, 224};
        t.innerTop = {255, 255, 255, 250};
        t.innerBottom = {168, 232, 255, 192};
        t.indicator = t.dark ? RgbaColor{255, 255, 255, 245} : RgbaColor{24, 30, 42, 230};
        t.separator = t.dark ? RgbaColor{255, 255, 255, 96} : RgbaColor{24, 32, 48, 64};
        t.noiseOpacity = 0.0f;
        t.shadowOpacity = t.dark ? 0.34f : 0.20f;
    } else if (stylePreset == L"obsidian_noir") {
        const uint8_t alpha = (baseA == 0) ? 0 : static_cast<uint8_t>(std::clamp(static_cast<int>(t.tint.a) + 22, 26, 242));
        t.dark = true;
        t.tint = BlendRgb(t.tint, RgbaColor{12, 15, 24, alpha}, 0.56f, alpha);
        t.solidTint = BlendRgb(t.solidTint, RgbaColor{20, 24, 34, 234}, 0.62f, 234);
        t.outerBorder = {255, 255, 255, 76};
        t.innerTop = {195, 220, 255, 144};
        t.innerBottom = {130, 165, 235, 56};
        t.indicator = {255, 255, 255, 238};
        t.separator = {255, 255, 255, 80};
        t.tooltipText = {248, 250, 255, 255};
        t.shadowOpacity = 0.46f;
    } else if (stylePreset == L"pearl_frost") {
        const uint8_t alpha = (baseA == 0) ? 0 : static_cast<uint8_t>(std::clamp(static_cast<int>(t.tint.a) + 16, 22, 238));
        t.dark = false;
        t.tint = BlendRgb(t.tint, RgbaColor{248, 251, 255, alpha}, 0.50f, alpha);
        t.solidTint = BlendRgb(t.solidTint, RgbaColor{246, 249, 254, 236}, 0.55f, 236);
        t.outerBorder = {255, 255, 255, 176};
        t.innerTop = {255, 255, 255, 244};
        t.innerBottom = {255, 255, 255, 156};
        t.indicator = {24, 28, 36, 220};
        t.separator = {18, 24, 38, 56};
        t.tooltipText = {20, 22, 28, 255};
        t.shadowOpacity = 0.25f;
    } else if (stylePreset == L"aurora_neon") {
        const uint8_t alpha = (baseA == 0) ? 0 : static_cast<uint8_t>(std::clamp(static_cast<int>(t.tint.a) + 12, 20, 230));
        t.dark = true;
        t.tint = BlendRgb(t.tint, RgbaColor{34, 52, 98, alpha}, 0.42f, alpha);
        t.solidTint = BlendRgb(t.solidTint, RgbaColor{32, 44, 80, 228}, 0.50f, 228);
        t.outerBorder = {32, 210, 255, 182};
        t.innerTop = {120, 236, 255, 215};
        t.innerBottom = {236, 110, 255, 176};
        t.indicator = {225, 248, 255, 242};
        t.separator = {140, 224, 255, 96};
        t.tooltipText = {248, 250, 255, 255};
        t.shadowOpacity = 0.40f;
    } else {
        // sequoia_glass / minimal_float：确保指示点与分隔线与明暗一致
        t.indicator = t.dark ? RgbaColor{255, 255, 255, 235} : RgbaColor{24, 28, 36, 220};
        t.separator = t.dark ? RgbaColor{255, 255, 255, 76} : RgbaColor{18, 24, 38, 52};
    }

    return t;
}
