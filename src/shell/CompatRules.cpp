#include "pch.h"
#include "core/AtomicFile.h"

#include "shell/CompatRules.h"

#include <winrt/Windows.Data.Json.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>

#include "core/Log.h"
#include "core/StringUtil.h"
#include "shell/AppResolver.h"
#include "shell/WorkAreaLogic.h"

namespace {

using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::JsonValueType;

std::wstring ToLowerTrim(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        else if (c == L'/') c = L'\\';
    }
    return s;
}

std::wstring ExtractFileNameLower(const std::wstring& pathOrName) {
    const std::wstring low = ToLowerTrim(pathOrName);
    const size_t pos = low.find_last_of(L'\\');
    return (pos == std::wstring::npos) ? low : low.substr(pos + 1);
}

bool MatchClassPattern(const std::wstring& clsLower, const std::wstring& patLower) {
    if (clsLower.empty() || patLower.empty()) return false;
    if (patLower == L"*") return true;
    const bool leadWild = patLower.front() == L'*';
    const bool trailWild = patLower.size() > 1 && patLower.back() == L'*';
    if (leadWild && trailWild) {
        const std::wstring inner = patLower.substr(1, patLower.size() - 2);
        return !inner.empty() && clsLower.find(inner) != std::wstring::npos;
    }
    if (leadWild) {
        const std::wstring suf = patLower.substr(1);
        return clsLower.size() >= suf.size() &&
               clsLower.compare(clsLower.size() - suf.size(), suf.size(), suf) == 0;
    }
    if (trailWild) {
        const std::wstring pre = patLower.substr(0, patLower.size() - 1);
        return clsLower.rfind(pre, 0) == 0;
    }
    return clsLower == patLower;
}

std::vector<CompatRuleEntry> BuiltinDefaultRules() {
    return {
        {L"qq_tim",
         {L"qq.exe", L"tim.exe"},
         {},
         {L"qq", L"tim"},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false},
        {L"wechat_pc",
         {L"weixin.exe", L"wechat.exe"},
         {L"wechatmainwndforpc"},
         {L"wechat"},
         /*bypassGenieMin=*/false,
         /*bypassGenieRestore=*/false,
         /*preferScRestore=*/true,
         /*ignoreFloating=*/false},
        {L"pdd_merchant",
         {L"pddworkbench.exe", L"pddim.exe"},
         {},
         {L"pddworkbench"},
         /*bypassGenieMin=*/false,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/true,
         /*ignoreFloating=*/false},
        {L"wps_office",
         {},
         {L"kso*", L"*wps*"},
         {L"wps"},
         /*bypassGenieMin=*/false,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false},
        {L"feishu_lark",
         {L"feishu.exe", L"lark.exe"},
         {},
         {L"feishu"},
         /*bypassGenieMin=*/false,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false},
        {L"chatgpt_desktop",
         {L"chatgpt.exe"},
         {},
         {L"chatgpt"},
         /*bypassGenieMin=*/false,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false},
        {L"doubao_desktop",
         {L"doubao.exe", L"doubaowork.exe"},
         {},
         {L"doubao", L"doubaowork"},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false},
        {L"lol_client",
         {L"leagueclientux.exe", L"leagueclient.exe"},
         {L"rclient"},
         {L"leagueoflegends_client"},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/true,
         /*ignoreFloating=*/false},
        {L"wegame_client",
         {L"wegame.exe"},
         {L"ceftopwindow"},
         {L"wegame"},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/true,
         /*ignoreFloating=*/false},
        {L"tray_helper_ghosts",
         {},
         {L"*wxtrayiconmessagewindowclass*", L"orpheus_trayicon_window"},
         {},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/true,
         /*stageCompanion=*/true},
        {L"ole_equation_companions",
         {L"mathtype.exe", L"eqnedt32.exe", L"splwow64.exe", L"prevhost.exe", L"msoadfsb.exe"},
         {L"eqnwinclass*", L"*mathtype*", L"olemainthreadwndclass*", L"bosa_sdm_*", L"nuidialog"},
         {L"mathtype"},
         /*bypassGenieMin=*/true,
         /*bypassGenieRestore=*/true,
         /*preferScRestore=*/false,
         /*ignoreFloating=*/false,
         /*stageCompanion=*/true},
    };
}

std::string SerializeRulesJson(const std::vector<CompatRuleEntry>& rules) {
    JsonObject root;
    root.Insert(L"schemaVersion", JsonValue::CreateNumberValue(7));
    JsonArray arr;
    for (const auto& r : rules) {
        JsonObject item;
        item.Insert(L"id", JsonValue::CreateStringValue(r.id));
        auto toJsonArr = [](const std::vector<std::wstring>& vec) {
            JsonArray a;
            for (const auto& s : vec) a.Append(JsonValue::CreateStringValue(s));
            return a;
        };
        item.Insert(L"exeNames", toJsonArr(r.exeNames));
        item.Insert(L"windowClasses", toJsonArr(r.windowClasses));
        item.Insert(L"appKeys", toJsonArr(r.appKeys));
        item.Insert(L"bypassGenieMinimize", JsonValue::CreateBooleanValue(r.bypassGenieMinimize));
        item.Insert(L"bypassGenieRestore", JsonValue::CreateBooleanValue(r.bypassGenieRestore));
        item.Insert(L"preferScRestore", JsonValue::CreateBooleanValue(r.preferScRestore));
        item.Insert(L"ignoreFloatingWindow", JsonValue::CreateBooleanValue(r.ignoreFloatingWindow));
        item.Insert(L"stageCompanion", JsonValue::CreateBooleanValue(r.stageCompanion));
        arr.Append(item);
    }
    root.Insert(L"rules", arr);
    return Str::ToUtf8(std::wstring(root.Stringify()));
}

bool ParseRulesJson(const std::string& rawUtf8, std::vector<CompatRuleEntry>& outOverlay,
                    int* outSchemaVersion = nullptr) {
    outOverlay.clear();
    if (outSchemaVersion) *outSchemaVersion = 1;
    std::string clean = rawUtf8;
    if (clean.size() >= 3 && static_cast<uint8_t>(clean[0]) == 0xEF &&
        static_cast<uint8_t>(clean[1]) == 0xBB && static_cast<uint8_t>(clean[2]) == 0xBF) {
        clean.erase(0, 3);
    }
    if (clean.size() < 6) return false;

    JsonObject root{nullptr};
    if (!JsonObject::TryParse(Str::FromUtf8(clean), root) || root == nullptr) return false;
    if (outSchemaVersion && root.HasKey(L"schemaVersion")) {
        const auto sv = root.Lookup(L"schemaVersion");
        if (sv.ValueType() == JsonValueType::Number) {
            *outSchemaVersion = static_cast<int>(sv.GetNumber());
        }
    }
    if (!root.HasKey(L"rules")) return false;
    const auto rulesVal = root.Lookup(L"rules");
    if (rulesVal.ValueType() != JsonValueType::Array) return false;

    auto readStrVec = [](const JsonObject& obj, const wchar_t* key) {
        std::vector<std::wstring> out;
        if (!obj.HasKey(key)) return out;
        const auto v = obj.Lookup(key);
        if (v.ValueType() != JsonValueType::Array) return out;
        for (const auto& el : v.GetArray()) {
            if (el.ValueType() == JsonValueType::String) {
                std::wstring s = ToLowerTrim(std::wstring(el.GetString()));
                if (!s.empty()) out.push_back(std::move(s));
            }
        }
        return out;
    };
    auto readBool = [](const JsonObject& obj, const wchar_t* key, bool defVal) {
        if (!obj.HasKey(key)) return defVal;
        const auto v = obj.Lookup(key);
        return v.ValueType() == JsonValueType::Boolean ? v.GetBoolean() : defVal;
    };

    for (const auto& elem : rulesVal.GetArray()) {
        if (elem.ValueType() != JsonValueType::Object) continue;
        const JsonObject item = elem.GetObject();
        CompatRuleEntry e;
        if (item.HasKey(L"id") && item.Lookup(L"id").ValueType() == JsonValueType::String) {
            e.id = ToLowerTrim(std::wstring(item.Lookup(L"id").GetString()));
        }
        e.exeNames = readStrVec(item, L"exeNames");
        e.windowClasses = readStrVec(item, L"windowClasses");
        e.appKeys = readStrVec(item, L"appKeys");
        if (e.exeNames.empty() && e.windowClasses.empty() && e.appKeys.empty()) continue;
        e.bypassGenieMinimize = readBool(item, L"bypassGenieMinimize", false);
        e.bypassGenieRestore = readBool(item, L"bypassGenieRestore", false);
        e.preferScRestore = readBool(item, L"preferScRestore", false);
        e.ignoreFloatingWindow = readBool(item, L"ignoreFloatingWindow", false);
        e.stageCompanion = readBool(item, L"stageCompanion", false);
        outOverlay.push_back(std::move(e));
    }
    return true;
}

uint64_t QueryFileMtimeTicks(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
           static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
}

struct State {
    std::mutex mu;
    bool initialized = false;
    std::wstring loadedPath;
    uint64_t lastMtime = 0;
    ULONGLONG lastStatTickMs = 0;
    std::vector<CompatRuleEntry> mergedRules;
};

State& GetState() {
    static State s;
    return s;
}

// Item 19 修复：将所有磁盘读写与 JSON 解析移出 st.mu 锁外执行，避免后台热更线程与 UI 线程持锁争抢卡顿！
void LoadRulesFromDiskUnlocked(const std::wstring& filePath, std::vector<CompatRuleEntry>& outMerged,
                               uint64_t& outMtime) {
    std::vector<CompatRuleEntry> merged = BuiltinDefaultRules();

    uint64_t mtime = QueryFileMtimeTicks(filePath);
    if (mtime == 0) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(filePath).parent_path(), ec);
        const std::string defaultJson = SerializeRulesJson(merged);
        if (atomic_file::Write(filePath, defaultJson)) {
            mtime = QueryFileMtimeTicks(filePath);
        }
    } else {
        std::ifstream ifs(std::filesystem::path(filePath), std::ios::binary);
        if (ifs.is_open()) {
            const std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            ifs.close();  // 迁移时替换同一文件，先释放读取句柄。
            std::vector<CompatRuleEntry> overlay;
            int schemaVer = 1;
            if (ParseRulesJson(raw, overlay, &schemaVer)) {
                bool migratedWechat = false;
                for (auto& ov : overlay) {
                    // Item 2 无损升级迁移：将旧版 schemaVersion=1 默认生成的 wechat_pc.bypassGenieRestore=true 迁为 false
                    if (schemaVer < 2 && ov.id == L"wechat_pc" && ov.bypassGenieRestore) {
                        ov.bypassGenieRestore = false;
                        migratedWechat = true;
                    }
                    // P0-14 无损升级迁移：从旧版 pdd_merchant 移除误加的微信 4.x 主窗类名 mmui::mainwindow
                    if (schemaVer < 4 && ov.id == L"pdd_merchant") {
                        auto itRm = std::remove_if(ov.windowClasses.begin(), ov.windowClasses.end(),
                                                   [](const std::wstring& c) {
                                                       return Str::ToLower(c) == L"mmui::mainwindow";
                                                   });
                        if (itRm != ov.windowClasses.end()) {
                            ov.windowClasses.erase(itRm, ov.windowClasses.end());
                            migratedWechat = true;
                        }
                    }
                    if (schemaVer < 7 && ov.id == L"wegame_client" && !ov.bypassGenieMinimize) {
                        ov.bypassGenieMinimize = true;
                        migratedWechat = true;
                    }
                    bool replaced = false;
                    if (!ov.id.empty()) {
                        for (auto& base : merged) {
                            if (base.id == ov.id) {
                                base = std::move(ov);
                                replaced = true;
                                break;
                            }
                        }
                    }
                    if (!replaced) {
                        merged.push_back(std::move(ov));
                    }
                }
                if (migratedWechat || schemaVer < 7) {
                    const std::string updatedJson = SerializeRulesJson(merged);
                    if (atomic_file::Write(filePath, updatedJson)) {
                        mtime = QueryFileMtimeTicks(filePath);
                    }
                }
            }
        }
    }

    outMerged = std::move(merged);
    outMtime = mtime;
}

}  // namespace

std::wstring CompatRules::RulesFilePath() {
    return Str::RoamingDataDir() + L"\\compat_rules.json";
}

void CompatRules::EnsureLoaded(bool forceReload) {
    auto& st = GetState();
    const std::wstring path = RulesFilePath();
    const ULONGLONG now = GetTickCount64();
    uint64_t prevMtime = 0;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (!forceReload && st.initialized && st.loadedPath == path) {
            // Item 19 修复：将磁盘 stat 节流从 3 秒放宽至 30 秒，降低 UI 线程同步 GetFileAttributesExW 频率
            if ((now - st.lastStatTickMs) < 30000ULL) return;
            st.lastStatTickMs = now;
            prevMtime = st.lastMtime;
        }
    }
    if (!forceReload && prevMtime != 0) {
        const uint64_t curMtime = QueryFileMtimeTicks(path);
        if (curMtime == prevMtime) return;
    }

    std::vector<CompatRuleEntry> merged;
    uint64_t newMtime = 0;
    LoadRulesFromDiskUnlocked(path, merged, newMtime);

    std::lock_guard<std::mutex> lk(st.mu);
    st.initialized = true;
    st.loadedPath = path;
    st.lastMtime = newMtime;
    st.lastStatTickMs = GetTickCount64();
    st.mergedRules = std::move(merged);
}

bool CompatRules::ApplyRemoteJson(const std::string& utf8Json) {
    std::vector<CompatRuleEntry> parsed;
    if (!ParseRulesJson(utf8Json, parsed)) return false;

    const std::wstring path = RulesFilePath();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec || !atomic_file::Write(path, utf8Json)) return false;
    EnsureLoaded(true);
    return true;
}

CompatDecision CompatRules::Evaluate(const std::wstring& exeNameOrPath,
                                     const std::wstring& windowClass,
                                     const std::wstring& appKey) {
    EnsureLoaded(false);
    const std::wstring exeLow = ExtractFileNameLower(exeNameOrPath);
    const std::wstring clsLow = ToLowerTrim(windowClass);
    const std::wstring keyLow = appKey.empty()
                                    ? (exeLow.empty() ? std::wstring{} : AppResolver::CanonicalAppKey(exeLow))
                                    : ToLowerTrim(appKey);

    CompatDecision out{};
    auto& st = GetState();
    std::lock_guard<std::mutex> lk(st.mu);
    for (const auto& r : st.mergedRules) {
        bool hit = false;
        if (!exeLow.empty()) {
            for (const auto& ex : r.exeNames) {
                if (exeLow == ex) {
                    hit = true;
                    break;
                }
            }
        }
        if (!hit && !clsLow.empty()) {
            for (const auto& pat : r.windowClasses) {
                if (MatchClassPattern(clsLow, pat)) {
                    hit = true;
                    break;
                }
            }
        }
        if (!hit && !keyLow.empty()) {
            for (const auto& ak : r.appKeys) {
                if (keyLow == ak) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            out.matched = true;
            out.bypassGenieMinimize = out.bypassGenieMinimize || r.bypassGenieMinimize;
            out.bypassGenieRestore = out.bypassGenieRestore || r.bypassGenieRestore;
            out.preferScRestore = out.preferScRestore || r.preferScRestore;
            out.ignoreFloatingWindow = out.ignoreFloatingWindow || r.ignoreFloatingWindow;
            out.stageCompanion = out.stageCompanion || r.stageCompanion;
        }
    }
    return out;
}

CompatDecision CompatRules::EvaluateHwnd(HWND hwnd, const std::wstring& appKey) {
    if (!hwnd || !IsWindow(hwnd)) return {};
    wchar_t cls[96]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    std::wstring exeName;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0) {
        exeName = workarea_logic::QueryProcessExeNameSafe(pid);
    }
    return Evaluate(exeName, cls, appKey);
}

void CompatRules::ResetForTesting() {
    auto& st = GetState();
    std::lock_guard<std::mutex> lk(st.mu);
    st.initialized = false;
    st.loadedPath.clear();
    st.lastMtime = 0;
    st.lastStatTickMs = 0;
    st.mergedRules.clear();
}
