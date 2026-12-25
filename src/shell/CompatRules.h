#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct CompatRuleEntry {
    std::wstring id;
    std::vector<std::wstring> exeNames;       // 小写文件名（如 "qq.exe"）
    std::vector<std::wstring> windowClasses;  // 精确类名或带 '*' 前后缀通配（如 "KSO*", "*WPS*"）
    std::vector<std::wstring> appKeys;        // AppResolver::CanonicalAppKey（如 "wechat", "wps"）
    bool bypassGenieMinimize = false;
    bool bypassGenieRestore = false;
    bool preferScRestore = false;
    bool ignoreFloatingWindow = false;
    bool stageCompanion = false;              // 台前调度伴生/OLE嵌入编辑进程（如 MathType.exe）：启动时不自动收起原前台宿主应用
};

struct CompatDecision {
    bool matched = false;
    bool bypassGenieMinimize = false;
    bool bypassGenieRestore = false;
    bool preferScRestore = false;
    bool ignoreFloatingWindow = false;
    bool stageCompanion = false;
};

class CompatRules {
public:
    // 返回当前生效的 compat_rules.json 路径（自动遵循 MACDOCK_DATA_DIR 沙箱隔离）
    static std::wstring RulesFilePath();

    // 确保磁盘上生成默认规则表（若不存在则写出内置基线），并按修改时间热重载
    static void EnsureLoaded(bool forceReload = false);

    // 应用远程热更新 JSON（校验合法后原子落盘并立即热重载）
    static bool ApplyRemoteJson(const std::string& utf8Json);

    // 纯内存 O(N) 查询（内置 3000ms 文件时间戳节流热更新，热路径零阻塞）
    static CompatDecision Evaluate(const std::wstring& exeNameOrPath,
                                   const std::wstring& windowClass,
                                   const std::wstring& appKey = L"");

#ifdef _WIN32
    static CompatDecision EvaluateHwnd(struct HWND__* hwnd, const std::wstring& appKey = L"");
#endif

    // 供单元测试重置内存状态
    static void ResetForTesting();
};
