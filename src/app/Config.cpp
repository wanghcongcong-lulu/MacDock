#include "pch.h"

#include <wincrypt.h>

#include "app/Config.h"
#include "core/Log.h"
#include "core/MathUtil.h"
#include "core/StringUtil.h"
#include "dock/DockHideAndMonitorLogic.h"
#include "shell/HotkeyManager.h"
#include "widgets/WidgetGallery.h"

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;

namespace {

constexpr std::wstring_view kDpapiPrefix = L"dpapi:";

std::wstring ProtectSecretForSave(const std::wstring& plain, const std::wstring& preservedRawDpapi) {
    if (plain.empty()) {
        if (!preservedRawDpapi.empty() && preservedRawDpapi.rfind(kDpapiPrefix, 0) == 0) {
            return DockConfig::ProtectSecret(preservedRawDpapi, true);
        }
        return {};
    }
    return DockConfig::ProtectSecret(plain, false);
}

using winrt::Windows::Data::Json::IJsonValue;
using winrt::Windows::Data::Json::JsonValueType;

struct ConfigReader {
    bool portable;

    bool IsType(const IJsonValue& value, JsonValueType type) const {
        if (value.ValueType() == type) return true;
        if (portable) throw std::invalid_argument("Invalid configuration field type");
        return false;
    }

    std::wstring ReadStringOr(const JsonObject& obj, std::wstring_view key, const std::wstring& def) const;
    float ReadFloatOr(const JsonObject& obj, std::wstring_view key, float def, float lo, float hi) const;
    double ReadDoubleOr(const JsonObject& obj, std::wstring_view key, double def, double lo, double hi) const;
    int ReadIntOr(const JsonObject& obj, std::wstring_view key, int def) const;
    bool ReadBoolOr(const JsonObject& obj, std::wstring_view key, bool def) const;
    std::vector<WidgetConfig> ReadPanelWidgets(const JsonObject& root, bool* outPresent) const;
    DockConfig Parse(const JsonObject& root, bool& needsSave) const;
};

std::wstring ConfigReader::ReadStringOr(const JsonObject& obj, std::wstring_view key, const std::wstring& def) const {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (IsType(val, JsonValueType::String)) {
        return std::wstring(val.GetString());
    }
    return def;
}

float ConfigReader::ReadFloatOr(const JsonObject& obj, std::wstring_view key, float def, float lo, float hi) const {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (IsType(val, JsonValueType::Number)) {
        return mathx::Clamp(static_cast<float>(val.GetNumber()), lo, hi);
    }
    return def;
}

double ConfigReader::ReadDoubleOr(const JsonObject& obj, std::wstring_view key, double def, double lo, double hi) const {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (IsType(val, JsonValueType::Number)) {
        return std::clamp(val.GetNumber(), lo, hi);
    }
    return def;
}

int ConfigReader::ReadIntOr(const JsonObject& obj, std::wstring_view key, int def) const {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (IsType(val, JsonValueType::Number)) {
        const double number = val.GetNumber();
        if (portable && (number < INT_MIN || number > INT_MAX || std::floor(number) != number))
            throw std::invalid_argument("Invalid integer setting");
        return static_cast<int>(std::lround(number));
    }
    return def;
}

bool ConfigReader::ReadBoolOr(const JsonObject& obj, std::wstring_view key, bool def) const {
    if (!obj.HasKey(key)) return def;
    const auto val = obj.Lookup(key);
    if (IsType(val, JsonValueType::Boolean)) {
        return val.GetBoolean();
    }
    return def;
}

// 桌面实例：尺寸为空 = 旧原生尺寸；非法或该内置类型不支持的尺寸回退为原生，不迁移坐标/堆叠
std::wstring NormalizeDesktopWidgetSize(const std::wstring& type, const std::wstring& provider,
                                        const std::wstring& size) {
    widget_gallery::WidgetSize s = widget_gallery::Small;
    if (size.empty() || !widget_gallery::ParseSizeToken(size, &s)) return L"";
    if (provider.empty()) {
        const auto* d = widget_gallery::FindBuiltin(type);
        if (!d || !widget_gallery::Supports(*d, s)) return L"";
    } else if (!widget_gallery::SafeToken(provider)) {
        return L"";
    }
    return size;
}

// 通知中心布局：字段缺失（或类型错误）才由调用方回落默认；显式空数组保持为空。
// 逐条校验：空/重复 ID、未知内置类型、非法提供方 ID 丢弃；不支持的尺寸归一为首个可用尺寸。
std::vector<WidgetConfig> ConfigReader::ReadPanelWidgets(const JsonObject& root, bool* outPresent) const {
    using winrt::Windows::Data::Json::JsonValueType;
    std::vector<WidgetConfig> out;
    *outPresent = false;
    if (!root.HasKey(L"panelWidgets")) return out;
    const auto val = root.Lookup(L"panelWidgets");
    if (!IsType(val, JsonValueType::Array)) return out;
    *outPresent = true;
    for (const auto& elem : val.GetArray()) {
        if (!IsType(elem, JsonValueType::Object)) continue;
        const JsonObject o = elem.GetObject();
        WidgetConfig wc;
        wc.id = ReadStringOr(o, L"id", L"");
        wc.type = ReadStringOr(o, L"type", L"");
        wc.provider = ReadStringOr(o, L"provider", L"");
        const std::wstring sizeTok = ReadStringOr(o, L"size", L"");
        if (wc.id.empty() || wc.type.empty()) continue;
        bool duplicate = false;
        for (const auto& existing : out) {
            if (existing.id == wc.id) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        widget_gallery::WidgetSize s = widget_gallery::Small;
        const bool sizeOk = widget_gallery::ParseSizeToken(sizeTok, &s);
        if (wc.provider.empty()) {
            const auto* d = widget_gallery::FindBuiltin(wc.type);
            if (!d || d->sizes.empty()) continue;
            if (!sizeOk || !widget_gallery::Supports(*d, s)) s = d->sizes.front();
        } else {
            if (!widget_gallery::SafeToken(wc.provider) || !widget_gallery::SafeToken(wc.type)) continue;
            if (!sizeOk) s = widget_gallery::Small;
        }
        wc.size = std::wstring(widget_gallery::SizeToken(s));
        wc.enabled = true;
        out.push_back(std::move(wc));
    }
    return out;
}

std::wstring ResolveDynamicIslandExeForConfig() {
    return Str::ResolveBundledPath(L"tools\\DynamicIsland\\MacDockIsland.exe");
}

void AppendIfValid(std::vector<DockItemConfig>& list, const std::wstring& name, const std::wstring& target,
                   const std::wstring& args = L"") {
    const std::wstring expanded = Str::ExpandEnv(target);
    const bool isProtocol = expanded.find(L':') != std::wstring::npos &&
                            (expanded.size() < 2 || expanded[1] != L':');
    if (isProtocol || GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
        list.push_back({name, target, args, L""});
    }
}

std::wstring DefaultQuickNote() {
    return
        std::wstring(L"欢迎使用 MacDock v") + kMacDockVersionStr + L"（开发者：爱运动的Cc）\n"
        L"• 144–240Hz 液态玻璃 Dock · 贴顶黑曜石灵动岛 · 航空仪表盘与 12 款空间小组件\n"
        L"• 全局秒搜算式直出 · 44 款 4K 动态壁纸 · Finder 网速排行与双生态无线镜像";
}

DockConfig CreateDefaultConfig() {
    DockConfig cfg;
    cfg.quickNote = DefaultQuickNote();
    cfg.widgets = DockConfig::DefaultWidgets();
    cfg.panelWidgets = DockConfig::DefaultPanelWidgets();
    cfg.aiProviders = DockConfig::DefaultAiProviders();

    AppendIfValid(cfg.pinned, L"访达 (资源管理器)", L"%WINDIR%\\explorer.exe");
    AppendIfValid(cfg.pinned, L"Microsoft Edge",
                  L"%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe");
    AppendIfValid(cfg.pinned, L"Google Chrome",
                  L"%ProgramFiles%\\Google\\Chrome\\Application\\chrome.exe");
    AppendIfValid(cfg.pinned, L"终端", L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\wt.exe");
    AppendIfValid(cfg.pinned, L"备忘录 (记事本)", L"%WINDIR%\\System32\\notepad.exe");
    AppendIfValid(cfg.pinned, L"计算器", L"shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App");
    AppendIfValid(cfg.pinned, L"系统设置", L"ms-settings:");
    if (const std::wstring islandExe = ResolveDynamicIslandExeForConfig(); !islandExe.empty()) {
        AppendIfValid(cfg.pinned, L"灵动岛", islandExe);
    }

    if (cfg.pinned.empty()) {
        cfg.pinned.push_back({L"访达 (资源管理器)", L"%WINDIR%\\explorer.exe", L"", L""});
        cfg.pinned.push_back({L"备忘录 (记事本)", L"%WINDIR%\\System32\\notepad.exe", L"", L""});
    }
    DockConfig::ApplyMandatoryUpdateDefaults(cfg, false);
    cfg.lastAppliedAppVersion = kMacDockVersionStr;
    return cfg;
}

}  // namespace

// 使用当前 Windows 用户 DPAPI 加密敏感凭据（API Key / 邮箱授权码），杜绝 config.json 明文落盘（BUG-P0-15）
std::wstring DockConfig::ProtectSecret(const std::wstring& plain, bool preserveExistingDpapi) {
    if (plain.empty()) return {};
    if (preserveExistingDpapi && plain.rfind(kDpapiPrefix, 0) == 0) {
        return plain;
    }
    std::string utf8 = Str::ToUtf8(plain);
    if (utf8.empty()) return {};

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(utf8.data());
    inBlob.cbData = static_cast<DWORD>(utf8.size());
    DATA_BLOB outBlob{};
    const BOOL ok = CryptProtectData(&inBlob, L"MacDockSecret", nullptr, nullptr, nullptr,
                                     CRYPTPROTECT_UI_FORBIDDEN, &outBlob);
    SecureZeroMemory(utf8.data(), utf8.size());
    if (!ok) {
        LOG(L"ProtectSecret: CryptProtectData failed (err=%lu), refusing plaintext fallback.", GetLastError());
        return {};
    }

    DWORD b64Len = 0;
    std::wstring encoded;
    if (CryptBinaryToStringW(outBlob.pbData, outBlob.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                             nullptr, &b64Len) &&
        b64Len > 1) {
        encoded.resize(b64Len);
        if (CryptBinaryToStringW(outBlob.pbData, outBlob.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                                 encoded.data(), &b64Len)) {
            encoded.resize(b64Len);
            while (!encoded.empty() && encoded.back() == L'\0') encoded.pop_back();
        } else {
            LOG(L"ProtectSecret: CryptBinaryToStringW encode failed (err=%lu), refusing plaintext fallback.",
                GetLastError());
            encoded.clear();
        }
    } else {
        LOG(L"ProtectSecret: CryptBinaryToStringW sizing failed (err=%lu), refusing plaintext fallback.",
            GetLastError());
    }
    if (outBlob.pbData) {
        SecureZeroMemory(outBlob.pbData, outBlob.cbData);
        LocalFree(outBlob.pbData);
    }
    if (encoded.empty()) {
        return {};
    }
    return std::wstring(kDpapiPrefix) + encoded;
}

// 兼容读取 DPAPI 密文与历史明文凭据；解密失败时通过 outDecryptFailed 通知调用方保留原密文
std::wstring DockConfig::UnprotectSecret(const std::wstring& stored, bool* outDecryptFailed) {
    if (outDecryptFailed) *outDecryptFailed = false;
    if (stored.empty() || stored.rfind(kDpapiPrefix, 0) != 0) return stored;
    const std::wstring b64 = stored.substr(kDpapiPrefix.size());
    if (b64.empty()) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }

    DWORD binLen = 0;
    if (!CryptStringToBinaryW(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr,
                              &binLen, nullptr, nullptr) ||
        binLen == 0) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }
    std::vector<BYTE> bin(binLen);
    if (!CryptStringToBinaryW(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, bin.data(),
                              &binLen, nullptr, nullptr)) {
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }

    DATA_BLOB inBlob{binLen, bin.data()};
    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &outBlob)) {
        LOG(L"UnprotectSecret: CryptUnprotectData failed (err=%lu), preserving original ciphertext.",
            GetLastError());
        if (outDecryptFailed) *outDecryptFailed = true;
        return {};
    }
    std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    std::wstring plain = Str::FromUtf8(utf8);
    if (!utf8.empty()) SecureZeroMemory(utf8.data(), utf8.size());
    return plain;
}

std::vector<WidgetConfig> DockConfig::DefaultWidgets() {
    // 统一组件宽度 280 DIP + 16 DIP 间距 = 296 DIP 列步长，零重叠
    return {
        {L"clock_1", L"clock", 36.0f, 52.0f, true, false, L"", 0},
        {L"weather_1", L"weather", 332.0f, 52.0f, true, false, L"", 0},
        {L"ai_1", L"ai", 628.0f, 52.0f, true, false, L"", 0},
        {L"docs_1", L"docs", 924.0f, 52.0f, true, false, L"", 0},
        {L"clipboard_1", L"clipboard", 924.0f, 304.0f, false, false, L"", 0},
        {L"calendar_1", L"calendar", 36.0f, 202.0f, false, false, L"", 0},
        {L"sysmon_1", L"sysmon", 332.0f, 226.0f, true, false, L"", 0},
        {L"note_1", L"note", 36.0f, 432.0f, true, false, L"", 0},
        {L"battery_1", L"battery", 332.0f, 394.0f, false, false, L"", 0},
        {L"music_1", L"music", 628.0f, 252.0f, false, false, L"", 0},
        {L"pomodoro_1", L"pomodoro", 628.0f, 412.0f, false, false, L"", 0},
        {L"aviation_1", L"aviation", 628.0f, 52.0f, false, false, L"", 0},
    };
}

std::vector<WidgetConfig> DockConfig::DefaultPanelWidgets() {
    // 通知中心首次布局：小号时钟 + 小号农历日历并排，下接中号音乐
    std::vector<WidgetConfig> out(3);
    out[0].id = L"panel_clock_1";
    out[0].type = L"clock";
    out[0].size = L"small";
    out[1].id = L"panel_calendar_1";
    out[1].type = L"calendar";
    out[1].size = L"small";
    out[2].id = L"panel_music_1";
    out[2].type = L"music";
    out[2].size = L"medium";
    return out;
}

std::vector<AiQuotaProviderConfig> DockConfig::DefaultAiProviders() {
    return {
        {L"doubao", L"豆包", L"https://ark.cn-beijing.volces.com/api/v3", L"", 100.0, 0.0, L"¥", false},
        {L"chatgpt", L"ChatGPT", L"https://api.openai.com", L"", 20.0, 0.0, L"$", false},
        {L"deepseek", L"DeepSeek", L"https://api.deepseek.com", L"", 50.0, 0.0, L"¥", false},
        {L"workbuddy", L"WorkBuddy", L"", L"", 50.0, 0.0, L"$", false},
        {L"codex", L"CodeX", L"https://api.openai.com", L"", 50.0, 0.0, L"$", false},
        {L"claude", L"Claude", L"https://api.anthropic.com", L"", 25.0, 0.0, L"$", false},
        {L"gemini", L"Gemini", L"https://generativelanguage.googleapis.com", L"", 20.0, 0.0, L"$", false},
    };
}

std::wstring DockConfig::ConfigPath() {
    return Str::RoamingDataDir() + L"\\config.json";
}

namespace {

std::wstring LocalConfigShadowBackupPath() {
    if (const std::wstring overrideDir = Str::EnvVar(L"MACDOCK_DATA_DIR"); !overrideDir.empty()) {
        return overrideDir + L"\\local_shadow\\config.backup.json";
    }
    return Str::LocalDataDir() + L"\\config.backup.json";
}

bool TryReadJsonObjectFile(const std::wstring& filePath, JsonObject& outRoot) {
    outRoot = JsonObject{nullptr};
    std::ifstream ifs(std::filesystem::path(filePath), std::ios::binary);
    if (!ifs.is_open()) return false;
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();
    if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
        static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    if (raw.size() < 8) return false;
    return JsonObject::TryParse(Str::FromUtf8(raw), outRoot) && outRoot != nullptr;
}

}  // namespace

std::wstring DockConfig::ShadowBackupPath() {
    return LocalConfigShadowBackupPath();
}

void DockConfig::ApplyMandatoryUpdateDefaults(DockConfig& cfg, bool migrateLegacyPrimaryMonitor) {
    // 每次用户全新下载安装或版本更新后自动默认开启：
    // 1) Finder 顶部栏（menuBarEnabled = true, menuBarAutoHide = false）
    // 2) Finder 栏与程序坞工作区预留（menuBarReserveTop = true, dockReserveWorkArea = true，并清除阻塞工作区预留的常驻隐藏开关）
    // 3) 程序坞在应用全屏时自动隐藏（hideOnFullscreen = true）
    cfg.menuBarEnabled = true;
    cfg.menuBarAutoHide = false;
    cfg.menuBarReserveTop = true;
    cfg.dockReserveWorkArea = true;
    cfg.smartHide = false;
    cfg.alwaysAutoHide = false;
    cfg.hideOnMaximized = false;
    cfg.dockHideOnMaximized = false;
    cfg.hideOnFullscreen = true;
    if (migrateLegacyPrimaryMonitor && cfg.dockMonitorMode == L"primary") {
        cfg.dockMonitorMode = L"all";
    }
}

DockConfig DockConfig::ResetToDefault() {
    DockConfig cfg = CreateDefaultConfig();
    if (!cfg.Save()) {
        LOG(L"DockConfig::ResetToDefault: Save() failed while overwriting config and backups.");
    }
    return cfg;
}

DockConfig DockConfig::LoadOrCreateDefault() {
    const std::wstring path = ConfigPath();
    const std::wstring bakPath = path + L".bak";
    const std::wstring shadowPath = LocalConfigShadowBackupPath();

    JsonObject root{nullptr};
    bool loadedFromBackup = false;
    if (!TryReadJsonObjectFile(path, root)) {
        // 关键防丢保护：若升级强退、断电或重装导致主 config.json 缺失/截断损坏，自动依次从 .bak 与 LocalAppData 影子备份无损恢复！
        if (TryReadJsonObjectFile(bakPath, root) || TryReadJsonObjectFile(shadowPath, root)) {
            LOG(L"Recovered user DockConfig seamlessly from backup snapshot.");
            loadedFromBackup = true;
        } else {
            DockConfig cfg = CreateDefaultConfig();
            cfg.Save();
            return cfg;
        }
    }

    bool needsSave = false;
    DockConfig cfg = ParseJson(root, false, needsSave);
    if (loadedFromBackup || needsSave) cfg.Save();
    return cfg;
}

DockConfig DockConfig::ParseJson(const JsonObject& root, bool portable, bool& needsSave) {
    return ConfigReader{portable}.Parse(root, needsSave);
}

DockConfig ConfigReader::Parse(const JsonObject& root, bool& needsSave) const {
    DockConfig cfg;
    const int fileVer = static_cast<int>(ReadFloatOr(root, L"configVersion", 9.0f, 1.0f, 100.0f));
    cfg.configVersion = 11;

    cfg.iconSize = ReadFloatOr(root, L"iconSize", cfg.iconSize, 28.0f, 96.0f);
    cfg.magnification = ReadFloatOr(root, L"magnification", cfg.magnification, 1.0f, 2.5f);
    cfg.sigmaIcons = ReadFloatOr(root, L"sigmaIcons", cfg.sigmaIcons, 0.8f, 3.0f);
    cfg.iconSpacing = ReadFloatOr(root, L"iconSpacing", cfg.iconSpacing, 2.0f, 24.0f);
    cfg.paddingX = ReadFloatOr(root, L"paddingX", cfg.paddingX, 4.0f, 32.0f);
    cfg.paddingY = ReadFloatOr(root, L"paddingY", cfg.paddingY, 4.0f, 24.0f);
    cfg.bottomMargin = ReadFloatOr(root, L"bottomMargin", cfg.bottomMargin, 0.0f, 64.0f);
    cfg.cornerRadius = ReadFloatOr(root, L"cornerRadius", cfg.cornerRadius, 4.0f, 36.0f);
    cfg.blurRadius = ReadFloatOr(root, L"blurRadius", cfg.blurRadius, 6.0f, 48.0f);
    cfg.glassOpacity = ReadFloatOr(root, L"glassOpacity", cfg.glassOpacity, 0.00f, 0.92f);
    cfg.springResponse = ReadFloatOr(root, L"springResponse", cfg.springResponse, 0.06f, 0.60f);
    cfg.springDamping = ReadFloatOr(root, L"springDamping", cfg.springDamping, 0.40f, 1.30f);
    cfg.separatorWidth = ReadFloatOr(root, L"separatorWidth", cfg.separatorWidth, 8.0f, 28.0f);
    cfg.tooltipDelayMs = ReadFloatOr(root, L"tooltipDelayMs", cfg.tooltipDelayMs, 0.0f, 800.0f);
    cfg.hideRevealDelayMs = ReadFloatOr(root, L"hideRevealDelayMs", cfg.hideRevealDelayMs, 0.0f, 1000.0f);

    cfg.dockGlassEnabled = ReadBoolOr(root, L"dockGlassEnabled", true);
    cfg.dockTheme = ReadStringOr(root, L"dockTheme", cfg.dockTheme);
    if (cfg.dockTheme != L"sequoia_glass" && cfg.dockTheme != L"lume_liquid" &&
        cfg.dockTheme != L"obsidian_noir" && cfg.dockTheme != L"pearl_frost" &&
        cfg.dockTheme != L"aurora_neon" && cfg.dockTheme != L"minimal_float") {
        cfg.dockTheme = L"sequoia_glass";
    }
    cfg.dockTintStyle = ReadStringOr(root, L"dockTintStyle", L"ice_crystal");
    if (cfg.dockTintStyle != L"ice_crystal" && cfg.dockTintStyle != L"auto" &&
        cfg.dockTintStyle != L"frost_white" && cfg.dockTintStyle != L"ocean_cyan" &&
        cfg.dockTintStyle != L"rose_quartz" && cfg.dockTintStyle != L"obsidian_dark") {
        cfg.dockTintStyle = L"ice_crystal";
    }
    cfg.indicatorStyle = ReadStringOr(root, L"indicatorStyle", cfg.indicatorStyle);
    if (cfg.indicatorStyle != L"dot" && cfg.indicatorStyle != L"pill" && cfg.indicatorStyle != L"none") {
        cfg.indicatorStyle = L"dot";
    }
    cfg.useMacSystemIcons = ReadBoolOr(root, L"useMacSystemIcons", cfg.useMacSystemIcons);

    cfg.dockPosition = ReadStringOr(root, L"dockPosition", cfg.dockPosition);
    if (cfg.dockPosition != L"bottom" && cfg.dockPosition != L"top" &&
        cfg.dockPosition != L"left" && cfg.dockPosition != L"right") {
        cfg.dockPosition = L"bottom";
    }
    cfg.followMouseMonitor = ReadBoolOr(root, L"followMouseMonitor", cfg.followMouseMonitor);
    if (root.HasKey(L"dockMonitorMode")) {
        cfg.dockMonitorMode = multi_monitor_logic::NormalizeDockMonitorMode(
            ReadStringOr(root, L"dockMonitorMode", L"all"), false);
    } else {
        cfg.dockMonitorMode =
            multi_monitor_logic::NormalizeDockMonitorMode(L"", cfg.followMouseMonitor);
    }
    cfg.followMouseMonitor = false;
    cfg.taskbarMode = ReadStringOr(root, L"taskbarMode", cfg.taskbarMode);
    if (cfg.taskbarMode != L"keep" && cfg.taskbarMode != L"hide" && cfg.taskbarMode != L"appbar") {
        cfg.taskbarMode = L"hide";
    }
    cfg.dockReserveWorkArea = ReadBoolOr(root, L"dockReserveWorkArea", true);

    cfg.showLaunchpadIcon = ReadBoolOr(root, L"showLaunchpadIcon", cfg.showLaunchpadIcon);
    cfg.showDockMusic = ReadBoolOr(root, L"showDockMusic", cfg.showDockMusic);
    cfg.preferredMusicApp = ReadStringOr(root, L"preferredMusicApp", L"");
    cfg.preferredMusicAppName = ReadStringOr(root, L"preferredMusicAppName", L"");

    cfg.musicSkin = ReadStringOr(root, L"musicSkin", L"frosted_glass");
    if (cfg.musicSkin != L"frosted_glass" && cfg.musicSkin != L"obsidian" &&
        cfg.musicSkin != L"album_tint" && cfg.musicSkin != L"aurora" &&
        cfg.musicSkin != L"minimal_icon") {
        cfg.musicSkin = L"frosted_glass";
    }
    cfg.musicAccent = ReadStringOr(root, L"musicAccent", L"cyan");
    if (cfg.musicAccent != L"cyan" && cfg.musicAccent != L"emerald" && cfg.musicAccent != L"pink" &&
        cfg.musicAccent != L"gold" && cfg.musicAccent != L"white") {
        cfg.musicAccent = L"cyan";
    }
    cfg.musicSizeMode = ReadStringOr(root, L"musicSizeMode", L"standard");
    if (cfg.musicSizeMode != L"compact" && cfg.musicSizeMode != L"standard" && cfg.musicSizeMode != L"wide") {
        cfg.musicSizeMode = L"standard";
    }
    cfg.musicShowLyrics = ReadBoolOr(root, L"musicShowLyrics", true);
    cfg.musicShowEqualizer = ReadBoolOr(root, L"musicShowEqualizer", true);

    cfg.showDockIPhoneMirror = ReadBoolOr(root, L"showDockIPhoneMirror", cfg.showDockIPhoneMirror);
    cfg.showDockTray = ReadBoolOr(root, L"showDockTray", cfg.showDockTray);
    cfg.showDockPower = ReadBoolOr(root, L"showDockPower", cfg.showDockPower);
    cfg.showDockClock = ReadBoolOr(root, L"showDockClock", cfg.showDockClock);
    cfg.showRecycleBin = ReadBoolOr(root, L"showRecycleBin", cfg.showRecycleBin);
    cfg.showDownloadsStack = ReadBoolOr(root, L"showDownloadsStack", cfg.showDownloadsStack);
    cfg.downloadsStackPath = ReadStringOr(root, L"downloadsStackPath", L"");
    cfg.downloadsStackName = ReadStringOr(root, L"downloadsStackName", L"");
    if (root.HasKey(L"rightModules")) {
        const auto val = root.Lookup(L"rightModules");
        if (IsType(val, JsonValueType::Array)) {
            std::vector<std::wstring> parsed;
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                const std::wstring id(elem.GetString());
                if ((id == L"music" || id == L"iphone" || id == L"downloads" || id == L"tray" ||
                     id == L"power" || id == L"clock" || id == L"trash") &&
                    std::find(parsed.begin(), parsed.end(), id) == parsed.end()) {
                    parsed.push_back(id);
                }
            }
            for (const wchar_t* defId : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
                if (std::find(parsed.begin(), parsed.end(), defId) == parsed.end()) {
                    parsed.push_back(defId);
                }
            }
            if (!parsed.empty()) cfg.rightModules = std::move(parsed);
        }
    }
    if (root.HasKey(L"moduleCustomIcons")) {
        const auto val = root.Lookup(L"moduleCustomIcons");
        if (IsType(val, JsonValueType::Object)) {
            const JsonObject obj = val.GetObject();
            for (const wchar_t* id : {L"music", L"iphone", L"downloads", L"tray", L"power", L"clock", L"trash"}) {
                const std::wstring pathStr = ReadStringOr(obj, id, L"");
                if (!pathStr.empty()) cfg.moduleCustomIcons[id] = pathStr;
            }
        }
    }
    cfg.showRunningUnpinned =
        (fileVer < 9) ? true : ReadBoolOr(root, L"showRunningUnpinned", true);
    cfg.enableIconReflections = ReadBoolOr(root, L"enableIconReflections", cfg.enableIconReflections);
    cfg.enableBounce = ReadBoolOr(root, L"enableBounce", cfg.enableBounce);
    // v10 起默认恢复来消息轻巧跳动提醒（配合右上角持久数字角标），同时允许用户在偏好设置随时开关
    cfg.attentionBounce = (fileVer < 10) ? true : ReadBoolOr(root, L"attentionBounce", true);
    cfg.enableTooltip = ReadBoolOr(root, L"enableTooltip", cfg.enableTooltip);
    cfg.enableWindowPreview = ReadBoolOr(root, L"enableWindowPreview", cfg.enableWindowPreview);
    cfg.enableMinimizeAnim = ReadBoolOr(root, L"enableMinimizeAnim", cfg.enableMinimizeAnim);
    cfg.enableRestoreAnim = ReadBoolOr(root, L"enableRestoreAnim", cfg.enableRestoreAnim);
    // v11 起默认开启「将窗口最小化到应用程序图标」，彻底消除最小化后程序坞重复图标
    cfg.minimizeToAppIcon = (fileVer < 11) ? true : ReadBoolOr(root, L"minimizeToAppIcon", true);
    cfg.genieDurationSec = ReadFloatOr(root, L"genieDurationSec", cfg.genieDurationSec, 0.20f, 1.20f);
    cfg.smartHide = ReadBoolOr(root, L"smartHide", cfg.smartHide);
    cfg.alwaysAutoHide = ReadBoolOr(root, L"alwaysAutoHide", false);
    cfg.hideOnMaximized = ReadBoolOr(root, L"hideOnMaximized", false);
    cfg.dockHideOnMaximized = ReadBoolOr(root, L"dockHideOnMaximized", false);
    if (cfg.dockHideOnMaximized && cfg.hideOnMaximized) {
        cfg.hideOnMaximized = false;
    }
    if (fileVer < 5 && cfg.dockReserveWorkArea) {
        cfg.smartHide = false;
    }
    cfg.hideOnFullscreen = ReadBoolOr(root, L"hideOnFullscreen", cfg.hideOnFullscreen);

    // ---- 独立子进程版灵动岛与 7 大 AI / 多邮箱 / 微信后台提醒 ----
    cfg.dynamicIslandEnabled = ReadBoolOr(root, L"dynamicIslandEnabled", cfg.dynamicIslandEnabled);
    cfg.islandStyle = ReadStringOr(root, L"islandStyle", cfg.islandStyle);
    if (cfg.islandStyle != L"capsule" && cfg.islandStyle != L"notch") {
        cfg.islandStyle = L"capsule";
    }
    cfg.islandNotifications = ReadBoolOr(root, L"islandNotifications", cfg.islandNotifications);
    cfg.islandAutoCollapse = ReadBoolOr(root, L"islandAutoCollapse", cfg.islandAutoCollapse);
    cfg.islandAutoLineMode = ReadBoolOr(root, L"islandAutoLineMode", cfg.islandAutoLineMode);
    cfg.islandIdleCollapseSec = ReadFloatOr(root, L"islandIdleCollapseSec", 5.0f, 2.0f, 30.0f);
    cfg.islandWeChatAlert = ReadBoolOr(root, L"islandWeChatAlert", cfg.islandWeChatAlert);
    cfg.aiLowQuotaWarnPct = ReadFloatOr(root, L"aiLowQuotaWarnPct", 15.0f, 3.0f, 50.0f);

    if (root.HasKey(L"aiProviders")) {
        const auto val = root.Lookup(L"aiProviders");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject o = elem.GetObject();
                AiQuotaProviderConfig p;
                p.id = ReadStringOr(o, L"id", L"custom");
                p.name = ReadStringOr(o, L"name", p.id);
                if (p.id == L"doubao" && p.name == L"豆包 Doubao") p.name = L"豆包";
                if (p.id == L"chatgpt" && p.name == L"ChatGPT / OpenAI") p.name = L"ChatGPT";
                if (p.id == L"deepseek" && p.name == L"DeepSeek 深度求索") p.name = L"DeepSeek";
                p.endpoint = ReadStringOr(o, L"endpoint", L"");
                {
                    const std::wstring rawKey = ReadStringOr(o, L"apiKey", L"");
                    bool decryptFailed = false;
                    p.apiKey = DockConfig::UnprotectSecret(rawKey, &decryptFailed);
                    if (decryptFailed) p.apiKeyRawDpapi = rawKey;
                }
                p.totalQuota = ReadDoubleOr(o, L"totalQuota", 100.0, 0.0, 10000000.0);
                p.usedQuota = ReadDoubleOr(o, L"usedQuota", 0.0, 0.0, 10000000.0);
                p.unit = ReadStringOr(o, L"unit", L"$");
                p.enabled = ReadBoolOr(o, L"enabled", false);
                cfg.aiProviders.push_back(std::move(p));
            }
        }
    }
    if (cfg.aiProviders.empty()) {
        cfg.aiProviders = DockConfig::DefaultAiProviders();
    } else {
        for (const auto& defP : DockConfig::DefaultAiProviders()) {
            bool found = false;
            for (const auto& cur : cfg.aiProviders) {
                if (cur.id == defP.id) {
                    found = true;
                    break;
                }
            }
            if (!found) cfg.aiProviders.push_back(defP);
        }
    }

    cfg.emailEnabled = ReadBoolOr(root, L"emailEnabled", false);
    cfg.emailAddress = ReadStringOr(root, L"emailAddress", L"");
    cfg.emailImapHost = ReadStringOr(root, L"emailImapHost", L"");
    cfg.emailImapPort = static_cast<int>(ReadFloatOr(root, L"emailImapPort", 993.0f, 1.0f, 65535.0f));
    {
        const std::wstring rawLegacyAuth = ReadStringOr(root, L"emailAuthCode", L"");
        bool decryptFailed = false;
        cfg.emailAuthCode = DockConfig::UnprotectSecret(rawLegacyAuth, &decryptFailed);
        if (decryptFailed) cfg.emailAuthCodeRawDpapi = rawLegacyAuth;
    }

    if (root.HasKey(L"emailAccounts")) {
        const auto val = root.Lookup(L"emailAccounts");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject o = elem.GetObject();
                EmailAccountConfig acc;
                acc.id = ReadStringOr(o, L"id", L"");
                acc.address = ReadStringOr(o, L"address", L"");
                acc.imapHost = ReadStringOr(o, L"imapHost", L"");
                acc.imapPort = static_cast<int>(ReadFloatOr(o, L"imapPort", 993.0f, 1.0f, 65535.0f));
                {
                    const std::wstring rawAuth = ReadStringOr(o, L"authCode", L"");
                    bool decryptFailed = false;
                    acc.authCode = DockConfig::UnprotectSecret(rawAuth, &decryptFailed);
                    if (decryptFailed) acc.authCodeRawDpapi = rawAuth;
                }
                acc.enabled = ReadBoolOr(o, L"enabled", true);
                acc.confirmed = ReadBoolOr(o, L"confirmed", true);
                if (!acc.address.empty()) {
                    if (acc.id.empty()) {
                        acc.id = L"mail_" + std::to_wstring(cfg.emailAccounts.size() + 1);
                    }
                    cfg.emailAccounts.push_back(std::move(acc));
                }
            }
        }
    }
    // 无缝迁移旧版单邮箱配置到多邮箱列表
    if (cfg.emailAccounts.empty() && !cfg.emailAddress.empty() &&
        (!cfg.emailAuthCode.empty() || !cfg.emailAuthCodeRawDpapi.empty())) {
        EmailAccountConfig migrated;
        migrated.id = L"mail_1";
        migrated.address = cfg.emailAddress;
        migrated.imapHost = cfg.emailImapHost;
        migrated.imapPort = cfg.emailImapPort;
        migrated.authCode = cfg.emailAuthCode;
        migrated.authCodeRawDpapi = cfg.emailAuthCodeRawDpapi;
        migrated.enabled = true;
        migrated.confirmed = true;
        cfg.emailAccounts.push_back(std::move(migrated));
    }
    // 无有效已绑定邮箱账号时，自动归零 emailEnabled，防止空账号残留标记
    if (cfg.emailEnabled && cfg.emailAccounts.empty() &&
        (cfg.emailAddress.empty() || (cfg.emailAuthCode.empty() && cfg.emailAuthCodeRawDpapi.empty()))) {
        cfg.emailEnabled = false;
    }

    // ---- 台前调度（静默忽略已下线的旧版 macWindowTrafficLights 字段）----
    cfg.stageManagerEnabled = ReadBoolOr(root, L"stageManagerEnabled", cfg.stageManagerEnabled);
    cfg.stageManagerAutoHide = ReadBoolOr(root, L"stageManagerAutoHide", cfg.stageManagerAutoHide);
    cfg.stageManagerMaxGroups =
        static_cast<int>(ReadFloatOr(root, L"stageManagerMaxGroups", 5.0f, 3.0f, 7.0f));
    cfg.replaceAltTabWithStage =
        (fileVer < 11) ? false : ReadBoolOr(root, L"replaceAltTabWithStage", cfg.replaceAltTabWithStage);
    cfg.stageSwitcherHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"stageSwitcherHotkey", cfg.stageSwitcherHotkey), L"alt+tab");

    // ---- Finder 菜单栏（支持全透明 / 自动跟色 / 自动隐藏 / 尺寸缩放 / 上左右贴边）与通知 ----
    cfg.menuBarEnabled = ReadBoolOr(root, L"menuBarEnabled", cfg.menuBarEnabled);
    cfg.menuBarAutoHide = ReadBoolOr(root, L"menuBarAutoHide", false);
    cfg.menuBarReserveTop = ReadBoolOr(root, L"menuBarReserveTop", true);
    cfg.menuBarStyle = ReadStringOr(root, L"menuBarStyle", L"adaptive");
    if (cfg.menuBarStyle != L"adaptive" && cfg.menuBarStyle != L"transparent" &&
        cfg.menuBarStyle != L"glass") {
        cfg.menuBarStyle = L"adaptive";
    }
    cfg.menuBarOpacity = ReadFloatOr(root, L"menuBarOpacity", 0.16f, 0.00f, 0.85f);
    cfg.menuBarScale = ReadFloatOr(root, L"menuBarScale", 1.0f, 0.80f, 1.45f);
    cfg.menuBarPosition = ReadStringOr(root, L"menuBarPosition", L"top");
    if (cfg.menuBarPosition != L"top" && cfg.menuBarPosition != L"left" && cfg.menuBarPosition != L"right") {
        cfg.menuBarPosition = L"top";
    }
    cfg.menuBarTrayCollapsed = ReadBoolOr(root, L"menuBarTrayCollapsed", cfg.menuBarTrayCollapsed);
    if (root.HasKey(L"pinnedTrayApps")) {
        const auto val = root.Lookup(L"pinnedTrayApps");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() && std::find(cfg.pinnedTrayApps.begin(), cfg.pinnedTrayApps.end(), s) ==
                                      cfg.pinnedTrayApps.end()) {
                    cfg.pinnedTrayApps.push_back(s);
                }
            }
        }
    }
    cfg.pinnedTrayApps.reserve(16);
    if (root.HasKey(L"menuBarHiddenItems")) {
        const auto val = root.Lookup(L"menuBarHiddenItems");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() && std::find(cfg.menuBarHiddenItems.begin(), cfg.menuBarHiddenItems.end(), s) ==
                                      cfg.menuBarHiddenItems.end()) {
                    cfg.menuBarHiddenItems.push_back(s);
                }
            }
        }
    }
    cfg.showNotificationBanners = ReadBoolOr(root, L"showNotificationBanners", cfg.showNotificationBanners);
    cfg.suppressNativeToast = ReadBoolOr(root, L"suppressNativeToast", cfg.suppressNativeToast);
    cfg.relocateThirdPartyPopups = ReadBoolOr(root, L"relocateThirdPartyPopups", true);
    cfg.notificationDndEnabled = ReadBoolOr(root, L"notificationDndEnabled", false);
    cfg.notificationQuietHoursEnabled = ReadBoolOr(root, L"notificationQuietHoursEnabled", false);
    cfg.notificationQuietStartMin =
        std::clamp(ReadIntOr(root, L"notificationQuietStartMin", 22 * 60), 0, 1439);
    cfg.notificationQuietEndMin =
        std::clamp(ReadIntOr(root, L"notificationQuietEndMin", 8 * 60), 0, 1439);
    if (root.HasKey(L"notificationMutedApps")) {
        const auto val = root.Lookup(L"notificationMutedApps");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                std::wstring s = Str::Trim(std::wstring(elem.GetString()));
                if (s.empty()) continue;
                const std::wstring low = Str::ToLower(s);
                bool dup = false;
                for (const auto& ex : cfg.notificationMutedApps) {
                    if (Str::ToLower(ex) == low) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) cfg.notificationMutedApps.push_back(std::move(s));
            }
        }
    }
    cfg.gameModeAutoDetect = ReadBoolOr(root, L"gameModeAutoDetect", true);
    if (root.HasKey(L"gameModeApps")) {
        const auto val = root.Lookup(L"gameModeApps");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                std::wstring s = Str::Trim(std::wstring(elem.GetString()));
                if (s.empty()) continue;
                const std::wstring low = Str::ToLower(s);
                bool dup = false;
                for (const auto& ex : cfg.gameModeApps) {
                    if (Str::ToLower(ex) == low) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) cfg.gameModeApps.push_back(std::move(s));
            }
        }
    }

    // ---- 壁纸引擎 ----
    cfg.wallpaperMode = ReadStringOr(root, L"wallpaperMode", L"off");
    if (cfg.wallpaperMode != L"off" && cfg.wallpaperMode != L"fixed" && cfg.wallpaperMode != L"rotate") {
        cfg.wallpaperMode = L"off";
    }
    cfg.wallpaperIndex = static_cast<int>(ReadFloatOr(root, L"wallpaperIndex", 0.0f, 0.0f, 999.0f));
    cfg.fixedWallpaperPath = ReadStringOr(root, L"fixedWallpaperPath", L"");
    cfg.wallpaperRotateMinutes =
        static_cast<int>(ReadFloatOr(root, L"wallpaperRotateMinutes", 30.0f, 1.0f, 10080.0f));
    cfg.customWallpaperDir = ReadStringOr(root, L"customWallpaperDir", L"");
    cfg.wallpaperRotateSelectionCustom = ReadBoolOr(root, L"wallpaperRotateSelectionCustom", false);
    if (root.HasKey(L"wallpaperRotateSelectedIds")) {
        const auto val = root.Lookup(L"wallpaperRotateSelectedIds");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty() &&
                    std::find(cfg.wallpaperRotateSelectedIds.begin(), cfg.wallpaperRotateSelectedIds.end(), s) ==
                        cfg.wallpaperRotateSelectedIds.end()) {
                    cfg.wallpaperRotateSelectedIds.push_back(s);
                }
            }
        }
    }

    // ---- 三生态手机镜像（iPhone + 安卓 + 鸿蒙 HarmonyOS 手机镜像）----
    cfg.phoneMirrorTab = ReadStringOr(root, L"phoneMirrorTab", L"iphone");
    if (cfg.phoneMirrorTab != L"iphone" && cfg.phoneMirrorTab != L"android" &&
        cfg.phoneMirrorTab != L"harmony") {
        cfg.phoneMirrorTab = L"iphone";
    }
    cfg.iphoneMirrorName = ReadStringOr(root, L"iphoneMirrorName", L"MacDock AirPlay");
    if (cfg.iphoneMirrorName.empty()) cfg.iphoneMirrorName = L"MacDock AirPlay";
    cfg.iphoneMirrorMode = ReadStringOr(root, L"iphoneMirrorMode", L"quality");
    if (cfg.iphoneMirrorMode != L"quality" && cfg.iphoneMirrorMode != L"balanced" &&
        cfg.iphoneMirrorMode != L"performance") {
        cfg.iphoneMirrorMode = L"quality";
    }
    cfg.iphoneMirrorAutoCrop = ReadBoolOr(root, L"iphoneMirrorAutoCrop", false);
    cfg.iphoneMirrorAutoFold = ReadBoolOr(root, L"iphoneMirrorAutoFold", true);
    cfg.androidMirrorMode = ReadStringOr(root, L"androidMirrorMode", L"quality");
    if (cfg.androidMirrorMode != L"quality" && cfg.androidMirrorMode != L"balanced" &&
        cfg.androidMirrorMode != L"performance") {
        cfg.androidMirrorMode = L"quality";
    }
    cfg.androidWirelessAddr = ReadStringOr(root, L"androidWirelessAddr", L"");
    cfg.androidTurnScreenOff = ReadBoolOr(root, L"androidTurnScreenOff", false);
    cfg.androidStayOnTop = ReadBoolOr(root, L"androidStayOnTop", false);

    cfg.harmonyMirrorMode = ReadStringOr(root, L"harmonyMirrorMode", L"quality");
    if (cfg.harmonyMirrorMode != L"quality" && cfg.harmonyMirrorMode != L"balanced" &&
        cfg.harmonyMirrorMode != L"performance") {
        cfg.harmonyMirrorMode = L"quality";
    }
    cfg.harmonyWirelessAddr = ReadStringOr(root, L"harmonyWirelessAddr", L"");
    cfg.harmonyTurnScreenOff = ReadBoolOr(root, L"harmonyTurnScreenOff", false);
    cfg.harmonyStayOnTop = ReadBoolOr(root, L"harmonyStayOnTop", false);
    cfg.hideDesktopIcons = ReadBoolOr(root, L"hideDesktopIcons", false);

    // ---- 小组件（含透明显示、AI 用量小组件）与桌面文件夹收纳框 ----
    cfg.desktopWidgetsEnabled = ReadBoolOr(root, L"desktopWidgetsEnabled", cfg.desktopWidgetsEnabled);
    cfg.widgetTransparent = ReadBoolOr(root, L"widgetTransparent", false);
    cfg.widgetOpacity = ReadFloatOr(root, L"widgetOpacity", 0.36f, 0.00f, 0.85f);
    cfg.desktopBoxesEnabled = ReadBoolOr(root, L"desktopBoxesEnabled", false);
    cfg.weatherCity = ReadStringOr(root, L"weatherCity", L"");
    cfg.quickNote = ReadStringOr(root, L"quickNote", DefaultQuickNote());
    cfg.docWidgetFolderPath = ReadStringOr(root, L"docWidgetFolderPath", L"");

    if (root.HasKey(L"desktopBoxes")) {
        const auto val = root.Lookup(L"desktopBoxes");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject b = elem.GetObject();
                DesktopBoxConfig bc;
                bc.id = ReadStringOr(b, L"id", L"");
                bc.title = ReadStringOr(b, L"title", L"工作收纳框");
                bc.accent = ReadStringOr(b, L"accent", L"auto");
                bc.x = ReadFloatOr(b, L"x", 76.0f, -7680.0f, 7680.0f);
                bc.y = ReadFloatOr(b, L"y", 68.0f, -4320.0f, 4320.0f);
                bc.width = ReadFloatOr(b, L"width", 280.0f, 180.0f, 1200.0f);
                bc.height = ReadFloatOr(b, L"height", 236.0f, 116.0f, 960.0f);
                bc.collapsed = ReadBoolOr(b, L"collapsed", false);
                bc.enabled = ReadBoolOr(b, L"enabled", true);
                if (!bc.id.empty() && !bc.title.empty()) cfg.desktopBoxes.push_back(std::move(bc));
            }
        }
    }

    if (root.HasKey(L"widgets")) {
        const auto val = root.Lookup(L"widgets");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject w = elem.GetObject();
                WidgetConfig wc;
                wc.id = ReadStringOr(w, L"id", L"");
                wc.type = ReadStringOr(w, L"type", L"clock");
                wc.x = ReadFloatOr(w, L"x", 40.0f, 0.0f, 7680.0f);
                wc.y = ReadFloatOr(w, L"y", 56.0f, 0.0f, 4320.0f);
                wc.enabled = ReadBoolOr(w, L"enabled", true);
                wc.transparent = ReadBoolOr(w, L"transparent", false);
                wc.stackId = ReadStringOr(w, L"stackId", L"");
                wc.stackOrder = static_cast<int>(ReadFloatOr(w, L"stackOrder", 0.0f, 0.0f, 99.0f));
                wc.provider = ReadStringOr(w, L"provider", L"");
                wc.size = NormalizeDesktopWidgetSize(wc.type, wc.provider, ReadStringOr(w, L"size", L""));
                if (!wc.provider.empty() && !widget_gallery::SafeToken(wc.provider)) continue;
                if (!wc.id.empty()) cfg.widgets.push_back(std::move(wc));
            }
        }
    }
    if (cfg.widgets.empty()) {
        cfg.widgets = DockConfig::DefaultWidgets();
    } else {
        for (const auto& defW : DockConfig::DefaultWidgets()) {
            bool hasType = false;
            for (const auto& cur : cfg.widgets) {
                if (cur.provider.empty() && cur.type == defW.type) {
                    hasType = true;
                    break;
                }
            }
            if (!hasType) {
                WidgetConfig extra = defW;
                extra.enabled = false;
                cfg.widgets.push_back(std::move(extra));
            }
        }
    }

    // 通知中心布局独立于桌面：仅字段缺失时初始化默认，显式空数组保持为空
    {
        bool panelPresent = false;
        cfg.panelWidgets = ReadPanelWidgets(root, &panelPresent);
        if (!panelPresent) cfg.panelWidgets = DockConfig::DefaultPanelWidgets();
        cfg.panelWidgetsVersion = 1;
    }

    // ---- 启动台（iOS 26 透明液态玻璃框 / 双栏 / 分类 / 自定义移除图标）、苹果字体引擎、快捷键与官网版本推送 ----
    cfg.launchpadWindowed = ReadBoolOr(root, L"launchpadWindowed", true);
    cfg.launchpadDualPane = ReadBoolOr(root, L"launchpadDualPane", false);
    cfg.launchpadHideAppNames = ReadBoolOr(root, L"launchpadHideAppNames", false);
    cfg.launchpadGlassStyle = ReadStringOr(root, L"launchpadGlassStyle", L"ios26_clear");
    if (cfg.launchpadGlassStyle != L"ios26_clear" && cfg.launchpadGlassStyle != L"zero_pure" &&
        cfg.launchpadGlassStyle != L"aurora_prism" && cfg.launchpadGlassStyle != L"frosted_silk" &&
        cfg.launchpadGlassStyle != L"sync_dock") {
        cfg.launchpadGlassStyle = L"ios26_clear";
    }
    cfg.launchpadGlassOpacity = ReadFloatOr(root, L"launchpadGlassOpacity", 0.22f, 0.00f, 0.92f);
    cfg.launchpadBlurRadius = ReadFloatOr(root, L"launchpadBlurRadius", 15.0f, 0.0f, 44.0f);
    cfg.launchpadWidthDip = ReadFloatOr(root, L"launchpadWidthDip", 1080.0f, 760.0f, 1680.0f);
    cfg.launchpadHeightDip = ReadFloatOr(root, L"launchpadHeightDip", 684.0f, 480.0f, 1080.0f);
    if (root.HasKey(L"launchpadCustomApps")) {
        const auto val = root.Lookup(L"launchpadCustomApps");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject item = elem.GetObject();
                const std::wstring target = ReadStringOr(item, L"target", L"");
                if (target.empty()) {
                    if (portable) throw std::invalid_argument("Missing application target");
                    continue;
                }
                DockItemConfig entry;
                entry.name = ReadStringOr(item, L"name", target);
                entry.target = target;
                entry.args = ReadStringOr(item, L"args", L"");
                entry.customIcon = ReadStringOr(item, L"customIcon", L"");
                cfg.launchpadCustomApps.push_back(std::move(entry));
            }
        }
    }
    if (root.HasKey(L"launchpadHiddenApps")) {
        const auto val = root.Lookup(L"launchpadHiddenApps");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::String)) continue;
                const std::wstring s(elem.GetString());
                if (!s.empty()) cfg.launchpadHiddenApps.push_back(s);
            }
        }
    }
    if (root.HasKey(L"launchpadAppCategories")) {
        const auto val = root.Lookup(L"launchpadAppCategories");
        if (IsType(val, JsonValueType::Object)) {
            for (const auto& kv : val.GetObject()) {
                if (IsType(kv.Value(), JsonValueType::String)) {
                    cfg.launchpadAppCategories[std::wstring(kv.Key())] =
                        std::wstring(kv.Value().GetString());
                }
            }
        }
    }
    if (root.HasKey(L"launchpadUseCounts")) {
        const auto val = root.Lookup(L"launchpadUseCounts");
        if (IsType(val, JsonValueType::Object)) {
            for (const auto& kv : val.GetObject()) {
                if (IsType(kv.Value(), JsonValueType::Number)) {
                    const double count = kv.Value().GetNumber();
                    if (portable && (count < 0 || count > INT_MAX || std::floor(count) != count))
                        throw std::invalid_argument("Invalid launch count");
                    cfg.launchpadUseCounts[std::wstring(kv.Key())] = std::max(0, static_cast<int>(count));
                }
            }
        }
    }
    cfg.useAppleFont = ReadBoolOr(root, L"useAppleFont", true);
    cfg.syncSystemAppleFont = ReadBoolOr(root, L"syncSystemAppleFont", false);
    // v11 一次性无侵入迁移：默认关闭全部全局快捷键与底层键鼠钩子，彻底释放被占用的系统热键；
    // 迁移保存至 configVersion=11 后，若用户在设置页主动重新开启或自定义任意热键，后续版本将永久尊重用户选择！
    if (fileVer < 11) {
        cfg.enableGlobalHotkeys = false;
        cfg.enableWinDigitHotkeys = false;
        cfg.enableMouseSideSnap = false;
        cfg.enableSnapHotkeys = false;
    } else {
        cfg.enableGlobalHotkeys = ReadBoolOr(root, L"enableGlobalHotkeys", false);
        cfg.enableWinDigitHotkeys = ReadBoolOr(root, L"enableWinDigitHotkeys", false);
        cfg.enableMouseSideSnap = ReadBoolOr(root, L"enableMouseSideSnap", false);
        cfg.enableSnapHotkeys = ReadBoolOr(root, L"enableSnapHotkeys", false);
    }
    cfg.enableDoubleCtrlSearch = ReadBoolOr(root, L"enableDoubleCtrlSearch", true);
    {
        const std::wstring rawQsHk = ReadStringOr(root, L"quickSearchHotkey", L"double_ctrl");
        std::wstring lowQs;
        for (wchar_t ch : rawQsHk) {
            if (!iswspace(ch)) lowQs.push_back(static_cast<wchar_t>(towlower(ch)));
        }
        if (lowQs.empty() || lowQs == L"double_ctrl") {
            cfg.quickSearchHotkey = L"double_ctrl";
        } else if (hotkey_logic::IsShortcutDisabled(lowQs)) {
            cfg.quickSearchHotkey = L"off";
        } else {
            cfg.quickSearchHotkey = hotkey_logic::NormalizeShortcutString(rawQsHk, L"double_ctrl");
        }
    }
    cfg.launchpadHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"launchpadHotkey", cfg.launchpadHotkey), L"off");
    cfg.spotlightHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"spotlightHotkey", cfg.spotlightHotkey), L"off");
    cfg.missionControlHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"missionControlHotkey", cfg.missionControlHotkey), L"off");
    cfg.stageManagerHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"stageManagerHotkey", cfg.stageManagerHotkey), L"off");
    cfg.controlCenterHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"controlCenterHotkey", cfg.controlCenterHotkey), L"off");
    cfg.notificationCenterHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"notificationCenterHotkey", cfg.notificationCenterHotkey), L"off");
    cfg.toggleTaskbarHotkey = hotkey_logic::NormalizeShortcutString(
        ReadStringOr(root, L"toggleTaskbarHotkey", cfg.toggleTaskbarHotkey), L"off");
    cfg.enableHotCorners = ReadBoolOr(root, L"enableHotCorners", cfg.enableHotCorners);

    cfg.autoCheckUpdates = ReadBoolOr(root, L"autoCheckUpdates", true);
    cfg.ignoredUpdateVersion = ReadStringOr(root, L"ignoredUpdateVersion", L"");
    cfg.lastAppliedAppVersion = ReadStringOr(root, L"lastAppliedAppVersion", L"");

    const bool versionUpdatedOrFirstApply = (cfg.lastAppliedAppVersion != kMacDockVersionStr);
    if (versionUpdatedOrFirstApply) {
        const bool hadPriorVersionStamp = !cfg.lastAppliedAppVersion.empty();
        DockConfig::ApplyMandatoryUpdateDefaults(cfg, !hadPriorVersionStamp);
        cfg.lastAppliedAppVersion = kMacDockVersionStr;
    }

    const bool hasPinnedKey = root.HasKey(L"pinned");
    if (hasPinnedKey) {
        const auto val = root.Lookup(L"pinned");
        if (IsType(val, JsonValueType::Array)) {
            for (const auto& elem : val.GetArray()) {
                if (!IsType(elem, JsonValueType::Object)) continue;
                const JsonObject item = elem.GetObject();
                const std::wstring target = ReadStringOr(item, L"target", L"");
                if (target.empty()) {
                    if (portable) throw std::invalid_argument("Missing application target");
                    continue;
                }
                DockItemConfig entry;
                entry.name = ReadStringOr(item, L"name", target);
                entry.target = target;
                entry.args = ReadStringOr(item, L"args", L"");
                entry.customIcon = ReadStringOr(item, L"customIcon", L"");
                cfg.pinned.push_back(std::move(entry));
            }
        }
    } else {
        cfg.pinned = CreateDefaultConfig().pinned;
    }

    const bool healedBundledPath = !portable && cfg.HealBundledPaths();

    needsSave = healedBundledPath || fileVer < 11 || versionUpdatedOrFirstApply;
    return cfg;
}

bool DockConfig::HealBundledPaths() {
    // 100% 尊重并保留用户升级前的全部 Dock 固定项与顺序（绝不篡改用户已删或自定义的图标）；
    // 仅当用户更换了重装目录导致内置组件（如灵动岛 MacDockIsland.exe）旧路径失效时，无损重映射到新安装目录！
    const std::wstring islandExePath = ResolveDynamicIslandExeForConfig();
    if (islandExePath.empty() || GetFileAttributesW(islandExePath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    bool healed = false;
    for (auto& p : pinned) {
        const std::wstring lowT = Str::ToLower(p.target);
        if ((lowT.find(L"macdockisland.exe") != std::wstring::npos || p.target == L"builtin:dynamic_island") &&
            GetFileAttributesW(p.target.c_str()) == INVALID_FILE_ATTRIBUTES) {
            p.target = islandExePath;
            healed = true;
        }
    }
    return healed;
}

namespace {
bool WriteConfigAndBackups(const std::wstring& path, const std::string& utf8);
}

bool DockConfig::Save() const {
    const std::wstring path = ConfigPath();
    const std::wstring dir = Str::ParentDirectory(path);
    if (!dir.empty()) SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);

    const std::string utf8 = ToJsonUtf8();
    if (utf8.size() < 16) return false;

    return WithFileLock([&] { return WriteConfigAndBackups(path, utf8); });
}

std::string DockConfig::ToJsonUtf8() const {
    JsonObject root;
    root.Insert(L"configVersion", JsonValue::CreateNumberValue(11));
    root.Insert(L"iconSize", JsonValue::CreateNumberValue(iconSize));
    root.Insert(L"magnification", JsonValue::CreateNumberValue(magnification));
    root.Insert(L"sigmaIcons", JsonValue::CreateNumberValue(sigmaIcons));
    root.Insert(L"iconSpacing", JsonValue::CreateNumberValue(iconSpacing));
    root.Insert(L"paddingX", JsonValue::CreateNumberValue(paddingX));
    root.Insert(L"paddingY", JsonValue::CreateNumberValue(paddingY));
    root.Insert(L"bottomMargin", JsonValue::CreateNumberValue(bottomMargin));
    root.Insert(L"cornerRadius", JsonValue::CreateNumberValue(cornerRadius));
    root.Insert(L"blurRadius", JsonValue::CreateNumberValue(blurRadius));
    root.Insert(L"glassOpacity", JsonValue::CreateNumberValue(glassOpacity));
    root.Insert(L"springResponse", JsonValue::CreateNumberValue(springResponse));
    root.Insert(L"springDamping", JsonValue::CreateNumberValue(springDamping));
    root.Insert(L"separatorWidth", JsonValue::CreateNumberValue(separatorWidth));
    root.Insert(L"tooltipDelayMs", JsonValue::CreateNumberValue(tooltipDelayMs));
    root.Insert(L"hideRevealDelayMs", JsonValue::CreateNumberValue(hideRevealDelayMs));

    root.Insert(L"dockGlassEnabled", JsonValue::CreateBooleanValue(dockGlassEnabled));
    root.Insert(L"dockTheme", JsonValue::CreateStringValue(dockTheme));
    root.Insert(L"dockTintStyle", JsonValue::CreateStringValue(dockTintStyle));
    root.Insert(L"indicatorStyle", JsonValue::CreateStringValue(indicatorStyle));
    root.Insert(L"useMacSystemIcons", JsonValue::CreateBooleanValue(useMacSystemIcons));

    root.Insert(L"dockPosition", JsonValue::CreateStringValue(dockPosition));
    root.Insert(L"dockMonitorMode", JsonValue::CreateStringValue(
        multi_monitor_logic::NormalizeDockMonitorMode(dockMonitorMode, followMouseMonitor)));
    root.Insert(L"followMouseMonitor", JsonValue::CreateBooleanValue(false));
    root.Insert(L"taskbarMode", JsonValue::CreateStringValue(taskbarMode));
    root.Insert(L"dockReserveWorkArea", JsonValue::CreateBooleanValue(dockReserveWorkArea));

    root.Insert(L"showLaunchpadIcon", JsonValue::CreateBooleanValue(showLaunchpadIcon));
    root.Insert(L"showDockMusic", JsonValue::CreateBooleanValue(showDockMusic));
    root.Insert(L"preferredMusicApp", JsonValue::CreateStringValue(preferredMusicApp));
    root.Insert(L"preferredMusicAppName", JsonValue::CreateStringValue(preferredMusicAppName));
    root.Insert(L"musicSkin", JsonValue::CreateStringValue(musicSkin));
    root.Insert(L"musicAccent", JsonValue::CreateStringValue(musicAccent));
    root.Insert(L"musicSizeMode", JsonValue::CreateStringValue(musicSizeMode));
    root.Insert(L"musicShowLyrics", JsonValue::CreateBooleanValue(musicShowLyrics));
    root.Insert(L"musicShowEqualizer", JsonValue::CreateBooleanValue(musicShowEqualizer));

    root.Insert(L"showDockIPhoneMirror", JsonValue::CreateBooleanValue(showDockIPhoneMirror));
    root.Insert(L"showDockTray", JsonValue::CreateBooleanValue(showDockTray));
    root.Insert(L"showDockPower", JsonValue::CreateBooleanValue(showDockPower));
    root.Insert(L"showDockClock", JsonValue::CreateBooleanValue(showDockClock));
    root.Insert(L"showRecycleBin", JsonValue::CreateBooleanValue(showRecycleBin));
    root.Insert(L"showDownloadsStack", JsonValue::CreateBooleanValue(showDownloadsStack));
    if (!downloadsStackPath.empty()) {
        root.Insert(L"downloadsStackPath", JsonValue::CreateStringValue(downloadsStackPath));
    }
    if (!downloadsStackName.empty()) {
        root.Insert(L"downloadsStackName", JsonValue::CreateStringValue(downloadsStackName));
    }
    {
        JsonArray rmArr;
        for (const auto& id : rightModules) {
            rmArr.Append(JsonValue::CreateStringValue(id));
        }
        root.Insert(L"rightModules", rmArr);
    }
    if (!moduleCustomIcons.empty()) {
        JsonObject icoObj;
        for (const auto& kv : moduleCustomIcons) {
            if (!kv.second.empty()) icoObj.Insert(kv.first, JsonValue::CreateStringValue(kv.second));
        }
        root.Insert(L"moduleCustomIcons", icoObj);
    }
    root.Insert(L"showRunningUnpinned", JsonValue::CreateBooleanValue(showRunningUnpinned));
    root.Insert(L"enableIconReflections", JsonValue::CreateBooleanValue(enableIconReflections));
    root.Insert(L"enableBounce", JsonValue::CreateBooleanValue(enableBounce));
    root.Insert(L"attentionBounce", JsonValue::CreateBooleanValue(attentionBounce));
    root.Insert(L"enableTooltip", JsonValue::CreateBooleanValue(enableTooltip));
    root.Insert(L"enableWindowPreview", JsonValue::CreateBooleanValue(enableWindowPreview));
    root.Insert(L"enableMinimizeAnim", JsonValue::CreateBooleanValue(enableMinimizeAnim));
    root.Insert(L"enableRestoreAnim", JsonValue::CreateBooleanValue(enableRestoreAnim));
    root.Insert(L"minimizeToAppIcon", JsonValue::CreateBooleanValue(minimizeToAppIcon));
    root.Insert(L"genieDurationSec", JsonValue::CreateNumberValue(genieDurationSec));
    root.Insert(L"smartHide", JsonValue::CreateBooleanValue(smartHide));
    root.Insert(L"alwaysAutoHide", JsonValue::CreateBooleanValue(alwaysAutoHide));
    root.Insert(L"hideOnMaximized", JsonValue::CreateBooleanValue(hideOnMaximized));
    root.Insert(L"dockHideOnMaximized", JsonValue::CreateBooleanValue(dockHideOnMaximized));
    root.Insert(L"hideOnFullscreen", JsonValue::CreateBooleanValue(hideOnFullscreen));

    root.Insert(L"dynamicIslandEnabled", JsonValue::CreateBooleanValue(dynamicIslandEnabled));
    root.Insert(L"islandStyle", JsonValue::CreateStringValue(islandStyle));
    root.Insert(L"islandNotifications", JsonValue::CreateBooleanValue(islandNotifications));
    root.Insert(L"islandAutoCollapse", JsonValue::CreateBooleanValue(islandAutoCollapse));
    root.Insert(L"islandAutoLineMode", JsonValue::CreateBooleanValue(islandAutoLineMode));
    root.Insert(L"islandIdleCollapseSec", JsonValue::CreateNumberValue(islandIdleCollapseSec));
    root.Insert(L"islandWeChatAlert", JsonValue::CreateBooleanValue(islandWeChatAlert));
    root.Insert(L"aiLowQuotaWarnPct", JsonValue::CreateNumberValue(aiLowQuotaWarnPct));
    {
        JsonArray aiArr;
        for (const auto& p : aiProviders) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(p.id));
            o.Insert(L"name", JsonValue::CreateStringValue(p.name));
            o.Insert(L"endpoint", JsonValue::CreateStringValue(p.endpoint));
            o.Insert(L"apiKey", JsonValue::CreateStringValue(ProtectSecretForSave(p.apiKey, p.apiKeyRawDpapi)));
            o.Insert(L"totalQuota", JsonValue::CreateNumberValue(p.totalQuota));
            o.Insert(L"usedQuota", JsonValue::CreateNumberValue(p.usedQuota));
            o.Insert(L"unit", JsonValue::CreateStringValue(p.unit));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(p.enabled));
            aiArr.Append(o);
        }
        root.Insert(L"aiProviders", aiArr);
    }

    root.Insert(L"emailEnabled", JsonValue::CreateBooleanValue(emailEnabled));
    {
        JsonArray emArr;
        for (const auto& acc : emailAccounts) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(acc.id));
            o.Insert(L"address", JsonValue::CreateStringValue(acc.address));
            o.Insert(L"imapHost", JsonValue::CreateStringValue(acc.imapHost));
            o.Insert(L"imapPort", JsonValue::CreateNumberValue(acc.imapPort));
            o.Insert(L"authCode",
                     JsonValue::CreateStringValue(ProtectSecretForSave(acc.authCode, acc.authCodeRawDpapi)));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(acc.enabled));
            o.Insert(L"confirmed", JsonValue::CreateBooleanValue(acc.confirmed));
            emArr.Append(o);
        }
        root.Insert(L"emailAccounts", emArr);
    }
    root.Insert(L"emailAddress", JsonValue::CreateStringValue(emailAddress));
    root.Insert(L"emailImapHost", JsonValue::CreateStringValue(emailImapHost));
    root.Insert(L"emailImapPort", JsonValue::CreateNumberValue(emailImapPort));
    root.Insert(L"emailAuthCode",
                JsonValue::CreateStringValue(ProtectSecretForSave(emailAuthCode, emailAuthCodeRawDpapi)));

    root.Insert(L"stageManagerEnabled", JsonValue::CreateBooleanValue(stageManagerEnabled));
    root.Insert(L"stageManagerAutoHide", JsonValue::CreateBooleanValue(stageManagerAutoHide));
    root.Insert(L"stageManagerMaxGroups", JsonValue::CreateNumberValue(stageManagerMaxGroups));
    root.Insert(L"replaceAltTabWithStage", JsonValue::CreateBooleanValue(replaceAltTabWithStage));
    root.Insert(L"stageSwitcherHotkey", JsonValue::CreateStringValue(stageSwitcherHotkey));

    root.Insert(L"menuBarEnabled", JsonValue::CreateBooleanValue(menuBarEnabled));
    root.Insert(L"menuBarAutoHide", JsonValue::CreateBooleanValue(menuBarAutoHide));
    root.Insert(L"menuBarReserveTop", JsonValue::CreateBooleanValue(menuBarReserveTop));
    root.Insert(L"menuBarStyle", JsonValue::CreateStringValue(menuBarStyle));
    root.Insert(L"menuBarOpacity", JsonValue::CreateNumberValue(menuBarOpacity));
    root.Insert(L"menuBarScale", JsonValue::CreateNumberValue(menuBarScale));
    root.Insert(L"menuBarPosition", JsonValue::CreateStringValue(menuBarPosition));
    root.Insert(L"menuBarTrayCollapsed", JsonValue::CreateBooleanValue(menuBarTrayCollapsed));
    {
        JsonArray ptArr;
        for (const auto& p : pinnedTrayApps) {
            if (!p.empty()) ptArr.Append(JsonValue::CreateStringValue(p));
        }
        root.Insert(L"pinnedTrayApps", ptArr);
    }
    {
        JsonArray mhArr;
        for (const auto& k : menuBarHiddenItems) {
            if (!k.empty()) mhArr.Append(JsonValue::CreateStringValue(k));
        }
        root.Insert(L"menuBarHiddenItems", mhArr);
    }
    root.Insert(L"showNotificationBanners", JsonValue::CreateBooleanValue(showNotificationBanners));
    root.Insert(L"suppressNativeToast", JsonValue::CreateBooleanValue(suppressNativeToast));
    root.Insert(L"relocateThirdPartyPopups", JsonValue::CreateBooleanValue(relocateThirdPartyPopups));
    root.Insert(L"notificationDndEnabled", JsonValue::CreateBooleanValue(notificationDndEnabled));
    root.Insert(L"notificationQuietHoursEnabled",
                JsonValue::CreateBooleanValue(notificationQuietHoursEnabled));
    root.Insert(L"notificationQuietStartMin",
                JsonValue::CreateNumberValue(std::clamp(notificationQuietStartMin, 0, 1439)));
    root.Insert(L"notificationQuietEndMin",
                JsonValue::CreateNumberValue(std::clamp(notificationQuietEndMin, 0, 1439)));
    {
        JsonArray nmArr;
        for (const auto& m : notificationMutedApps) {
            if (!m.empty()) nmArr.Append(JsonValue::CreateStringValue(m));
        }
        root.Insert(L"notificationMutedApps", nmArr);
    }
    root.Insert(L"gameModeAutoDetect", JsonValue::CreateBooleanValue(gameModeAutoDetect));
    {
        JsonArray gmArr;
        for (const auto& g : gameModeApps) {
            if (!g.empty()) gmArr.Append(JsonValue::CreateStringValue(g));
        }
        root.Insert(L"gameModeApps", gmArr);
    }

    root.Insert(L"wallpaperMode", JsonValue::CreateStringValue(wallpaperMode));
    root.Insert(L"wallpaperIndex", JsonValue::CreateNumberValue(wallpaperIndex));
    root.Insert(L"fixedWallpaperPath", JsonValue::CreateStringValue(fixedWallpaperPath));
    root.Insert(L"wallpaperRotateMinutes", JsonValue::CreateNumberValue(wallpaperRotateMinutes));
    root.Insert(L"customWallpaperDir", JsonValue::CreateStringValue(customWallpaperDir));
    root.Insert(L"wallpaperRotateSelectionCustom", JsonValue::CreateBooleanValue(wallpaperRotateSelectionCustom));
    {
        JsonArray wrArr;
        for (const auto& wid : wallpaperRotateSelectedIds) {
            if (!wid.empty()) wrArr.Append(JsonValue::CreateStringValue(wid));
        }
        root.Insert(L"wallpaperRotateSelectedIds", wrArr);
    }

    root.Insert(L"phoneMirrorTab", JsonValue::CreateStringValue(phoneMirrorTab));
    root.Insert(L"iphoneMirrorName", JsonValue::CreateStringValue(iphoneMirrorName));
    root.Insert(L"iphoneMirrorMode", JsonValue::CreateStringValue(iphoneMirrorMode));
    root.Insert(L"iphoneMirrorAutoCrop", JsonValue::CreateBooleanValue(iphoneMirrorAutoCrop));
    root.Insert(L"iphoneMirrorAutoFold", JsonValue::CreateBooleanValue(iphoneMirrorAutoFold));
    root.Insert(L"androidMirrorMode", JsonValue::CreateStringValue(androidMirrorMode));
    root.Insert(L"androidWirelessAddr", JsonValue::CreateStringValue(androidWirelessAddr));
    root.Insert(L"androidTurnScreenOff", JsonValue::CreateBooleanValue(androidTurnScreenOff));
    root.Insert(L"androidStayOnTop", JsonValue::CreateBooleanValue(androidStayOnTop));
    root.Insert(L"harmonyMirrorMode", JsonValue::CreateStringValue(harmonyMirrorMode));
    root.Insert(L"harmonyWirelessAddr", JsonValue::CreateStringValue(harmonyWirelessAddr));
    root.Insert(L"harmonyTurnScreenOff", JsonValue::CreateBooleanValue(harmonyTurnScreenOff));
    root.Insert(L"harmonyStayOnTop", JsonValue::CreateBooleanValue(harmonyStayOnTop));
    root.Insert(L"hideDesktopIcons", JsonValue::CreateBooleanValue(hideDesktopIcons));

    root.Insert(L"desktopWidgetsEnabled", JsonValue::CreateBooleanValue(desktopWidgetsEnabled));
    root.Insert(L"widgetTransparent", JsonValue::CreateBooleanValue(widgetTransparent));
    root.Insert(L"widgetOpacity", JsonValue::CreateNumberValue(widgetOpacity));
    root.Insert(L"desktopBoxesEnabled", JsonValue::CreateBooleanValue(desktopBoxesEnabled));
    {
        JsonArray bArr;
        for (const auto& b : desktopBoxes) {
            JsonObject o;
            o.Insert(L"id", JsonValue::CreateStringValue(b.id));
            o.Insert(L"title", JsonValue::CreateStringValue(b.title));
            o.Insert(L"accent", JsonValue::CreateStringValue(b.accent));
            o.Insert(L"x", JsonValue::CreateNumberValue(b.x));
            o.Insert(L"y", JsonValue::CreateNumberValue(b.y));
            o.Insert(L"width", JsonValue::CreateNumberValue(b.width));
            o.Insert(L"height", JsonValue::CreateNumberValue(b.height));
            o.Insert(L"collapsed", JsonValue::CreateBooleanValue(b.collapsed));
            o.Insert(L"enabled", JsonValue::CreateBooleanValue(b.enabled));
            bArr.Append(o);
        }
        root.Insert(L"desktopBoxes", bArr);
    }
    root.Insert(L"weatherCity", JsonValue::CreateStringValue(weatherCity));
    root.Insert(L"quickNote", JsonValue::CreateStringValue(quickNote));
    root.Insert(L"docWidgetFolderPath", JsonValue::CreateStringValue(docWidgetFolderPath));

    JsonArray wArr;
    for (const auto& w : widgets) {
        JsonObject o;
        o.Insert(L"id", JsonValue::CreateStringValue(w.id));
        o.Insert(L"type", JsonValue::CreateStringValue(w.type));
        o.Insert(L"x", JsonValue::CreateNumberValue(w.x));
        o.Insert(L"y", JsonValue::CreateNumberValue(w.y));
        o.Insert(L"enabled", JsonValue::CreateBooleanValue(w.enabled));
        if (w.transparent) {
            o.Insert(L"transparent", JsonValue::CreateBooleanValue(true));
        }
        if (!w.stackId.empty()) {
            o.Insert(L"stackId", JsonValue::CreateStringValue(w.stackId));
            o.Insert(L"stackOrder", JsonValue::CreateNumberValue(w.stackOrder));
        }
        if (!w.size.empty()) {
            o.Insert(L"size", JsonValue::CreateStringValue(w.size));
        }
        if (!w.provider.empty()) {
            o.Insert(L"provider", JsonValue::CreateStringValue(w.provider));
        }
        wArr.Append(o);
    }
    root.Insert(L"widgets", wArr);

    // 通知中心布局：始终写出（空数组即用户移空，重启不回填）
    JsonArray pArr;
    for (const auto& w : panelWidgets) {
        JsonObject o;
        o.Insert(L"id", JsonValue::CreateStringValue(w.id));
        o.Insert(L"type", JsonValue::CreateStringValue(w.type));
        o.Insert(L"size", JsonValue::CreateStringValue(w.size.empty() ? std::wstring(L"small") : w.size));
        if (!w.provider.empty()) {
            o.Insert(L"provider", JsonValue::CreateStringValue(w.provider));
        }
        pArr.Append(o);
    }
    root.Insert(L"panelWidgetsVersion", JsonValue::CreateNumberValue(panelWidgetsVersion));
    root.Insert(L"panelWidgets", pArr);

    root.Insert(L"launchpadWindowed", JsonValue::CreateBooleanValue(launchpadWindowed));
    root.Insert(L"launchpadDualPane", JsonValue::CreateBooleanValue(launchpadDualPane));
    root.Insert(L"launchpadHideAppNames", JsonValue::CreateBooleanValue(launchpadHideAppNames));
    root.Insert(L"launchpadGlassStyle", JsonValue::CreateStringValue(launchpadGlassStyle));
    root.Insert(L"launchpadGlassOpacity", JsonValue::CreateNumberValue(launchpadGlassOpacity));
    root.Insert(L"launchpadBlurRadius", JsonValue::CreateNumberValue(launchpadBlurRadius));
    root.Insert(L"launchpadWidthDip", JsonValue::CreateNumberValue(launchpadWidthDip));
    root.Insert(L"launchpadHeightDip", JsonValue::CreateNumberValue(launchpadHeightDip));
    if (!launchpadCustomApps.empty()) {
        JsonArray lpArr;
        for (const auto& ca : launchpadCustomApps) {
            if (ca.target.empty()) continue;
            JsonObject item;
            item.Insert(L"name", JsonValue::CreateStringValue(ca.name));
            item.Insert(L"target", JsonValue::CreateStringValue(ca.target));
            if (!ca.args.empty()) item.Insert(L"args", JsonValue::CreateStringValue(ca.args));
            if (!ca.customIcon.empty()) item.Insert(L"customIcon", JsonValue::CreateStringValue(ca.customIcon));
            lpArr.Append(item);
        }
        root.Insert(L"launchpadCustomApps", lpArr);
    }
    {
        JsonArray hidArr;
        for (const auto& h : launchpadHiddenApps) {
            if (!h.empty()) hidArr.Append(JsonValue::CreateStringValue(h));
        }
        root.Insert(L"launchpadHiddenApps", hidArr);
    }
    if (!launchpadAppCategories.empty()) {
        JsonObject catObj;
        for (const auto& kv : launchpadAppCategories) {
            if (!kv.first.empty() && !kv.second.empty()) {
                catObj.Insert(kv.first, JsonValue::CreateStringValue(kv.second));
            }
        }
        root.Insert(L"launchpadAppCategories", catObj);
    }
    if (!launchpadUseCounts.empty()) {
        JsonObject cntObj;
        for (const auto& kv : launchpadUseCounts) {
            if (!kv.first.empty() && kv.second > 0) {
                cntObj.Insert(kv.first, JsonValue::CreateNumberValue(kv.second));
            }
        }
        root.Insert(L"launchpadUseCounts", cntObj);
    }
    root.Insert(L"useAppleFont", JsonValue::CreateBooleanValue(useAppleFont));
    root.Insert(L"syncSystemAppleFont", JsonValue::CreateBooleanValue(syncSystemAppleFont));
    root.Insert(L"enableGlobalHotkeys", JsonValue::CreateBooleanValue(enableGlobalHotkeys));
    root.Insert(L"enableWinDigitHotkeys", JsonValue::CreateBooleanValue(enableWinDigitHotkeys));
    root.Insert(L"enableMouseSideSnap", JsonValue::CreateBooleanValue(enableMouseSideSnap));
    root.Insert(L"enableSnapHotkeys", JsonValue::CreateBooleanValue(enableSnapHotkeys));
    root.Insert(L"enableDoubleCtrlSearch", JsonValue::CreateBooleanValue(enableDoubleCtrlSearch));
    root.Insert(L"quickSearchHotkey", JsonValue::CreateStringValue(quickSearchHotkey));
    root.Insert(L"launchpadHotkey", JsonValue::CreateStringValue(launchpadHotkey));
    root.Insert(L"spotlightHotkey", JsonValue::CreateStringValue(spotlightHotkey));
    root.Insert(L"missionControlHotkey", JsonValue::CreateStringValue(missionControlHotkey));
    root.Insert(L"stageManagerHotkey", JsonValue::CreateStringValue(stageManagerHotkey));
    root.Insert(L"controlCenterHotkey", JsonValue::CreateStringValue(controlCenterHotkey));
    root.Insert(L"notificationCenterHotkey", JsonValue::CreateStringValue(notificationCenterHotkey));
    root.Insert(L"toggleTaskbarHotkey", JsonValue::CreateStringValue(toggleTaskbarHotkey));
    root.Insert(L"enableHotCorners", JsonValue::CreateBooleanValue(enableHotCorners));

    root.Insert(L"autoCheckUpdates", JsonValue::CreateBooleanValue(autoCheckUpdates));
    root.Insert(L"ignoredUpdateVersion", JsonValue::CreateStringValue(ignoredUpdateVersion));
    root.Insert(L"lastAppliedAppVersion",
                JsonValue::CreateStringValue(lastAppliedAppVersion.empty() ? std::wstring(kMacDockVersionStr)
                                                                           : lastAppliedAppVersion));

    JsonArray arr;
    for (const auto& p : pinned) {
        JsonObject item;
        item.Insert(L"name", JsonValue::CreateStringValue(p.name));
        item.Insert(L"target", JsonValue::CreateStringValue(p.target));
        if (!p.args.empty()) item.Insert(L"args", JsonValue::CreateStringValue(p.args));
        if (!p.customIcon.empty()) item.Insert(L"customIcon", JsonValue::CreateStringValue(p.customIcon));
        arr.Append(item);
    }
    root.Insert(L"pinned", arr);

    return Str::ToUtf8(root.Stringify());
}

bool DockConfig::WithFileLock(const std::function<bool()>& operation) {
    // 进程内串行锁 + 跨进程命名互斥锁，彻底杜绝 MacDock 主进程与 MacDockIsland 子进程并发写盘互相覆盖/截断
    static std::mutex s_saveMutex;
    std::lock_guard<std::mutex> inProcLock(s_saveMutex);
    HANDLE hFileMutex = CreateMutexW(nullptr, FALSE, L"Local\\MacDockConfigFileMutex");
    if (!hFileMutex) {
        LOG(L"DockConfig::WithFileLock: CreateMutexW failed (err=%lu).", GetLastError());
        return false;
    }
    const DWORD waitRes = WaitForSingleObject(hFileMutex, 1800);
    const bool locked = (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_ABANDONED);
    struct ScopedMutexRelease {
        HANDLE h = nullptr;
        bool owned = false;
        ~ScopedMutexRelease() {
            if (h) {
                if (owned) ReleaseMutex(h);
                CloseHandle(h);
            }
        }
    } releaseGuard{hFileMutex, locked};
    if (!locked) {
        LOG(L"DockConfig::WithFileLock: WaitForSingleObject timed out/failed (res=%lu, err=%lu).",
            waitRes, GetLastError());
        return false;
    }

    return operation();
}

namespace {
bool WriteConfigAndBackups(const std::wstring& path, const std::string& utf8) {
    // 原子落盘 + 双重容灾快照：先写入 PID+TID 唯一 .tmp 刷盘，再原子替换，彻底杜绝并发冲突与升级强退配置丢失！
    const std::wstring tmpPath = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                                 std::to_wstring(GetCurrentThreadId()) + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            DeleteFileW(tmpPath.c_str());
            return false;
        }
    }

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        bool fallbackOk = false;
        {
            std::ofstream fallback(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
            if (fallback.is_open()) {
                fallback.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
                fallback.flush();
                fallbackOk = fallback.good();
            }
        }
        DeleteFileW(tmpPath.c_str());
        if (!fallbackOk) return false;
    }

    // 同步刷新最新已校验配置至同目录 .bak 与 LocalAppData 独立影子备份，确保卸载/异常截断均可 100% 恢复最新状态
    CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);

    const std::wstring shadowPath = LocalConfigShadowBackupPath();
    if (!shadowPath.empty()) {
        SHCreateDirectoryExW(nullptr, Str::ParentDirectory(shadowPath).c_str(), nullptr);
        CopyFileW(path.c_str(), shadowPath.c_str(), FALSE);
    }
    return true;
}
}  // namespace
