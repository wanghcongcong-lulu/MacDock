#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct StageStripCluster {
    std::wstring primaryKey;
    std::vector<std::wstring> memberKeys;
};

// 纯逻辑状态机（无 UI/WinRT 依赖，便于单元测试）：
// 管理台前调度当前舞台应用集合、分组切换、新开窗口宽限防误收起、伴生进程（如 MathType）同台免收起、
// 点击桌面空白处多窗口自动编组收纳与 Shift+点击多应用同屏合并（支持跨切换记忆多应用工作组）。
struct StageSelectionLogic {
    std::vector<std::wstring> activeKeys;
    std::vector<std::wstring> recentOrder;
    std::vector<std::vector<std::wstring>> savedGroups;
    std::vector<std::wstring> lastStashedGroup;
    std::unordered_set<std::wstring> transientCompanions;
    // P0-7：伴生窗绑定所属宿主键（companionKey -> hostKey），切向第 3 应用后自动解绑防止伴生窗隐身失踪
    std::unordered_map<std::wstring, std::wstring> companionHostMap;
    std::unordered_map<std::wstring, uint64_t> firstSeenTickMs;
    bool hasInitializedBaseline = false;
    bool desktopRevealed = false;

    static constexpr uint64_t kNewWindowGraceMs = 1200ULL;

    void ResetTracking() {
        firstSeenTickMs.clear();
        transientCompanions.clear();
        companionHostMap.clear();
        lastStashedGroup.clear();
        hasInitializedBaseline = false;
        desktopRevealed = false;
    }

    void ReconcileCompanions() {
        for (auto it = companionHostMap.begin(); it != companionHostMap.end();) {
            if (!IsActive(it->second)) {
                transientCompanions.erase(it->first);
                it = companionHostMap.erase(it);
            } else {
                ++it;
            }
        }
        // 兜底：任何处于非活跃态的键绝不允许滞留在 transientCompanions 中（防止既不在活跃组也不在左栏）
        for (auto it = transientCompanions.begin(); it != transientCompanions.end();) {
            if (!IsActive(*it)) {
                companionHostMap.erase(*it);
                it = transientCompanions.erase(it);
            } else {
                ++it;
            }
        }
    }

    // 判定新打开窗口是否仍处于激活宽限期（BUG 2 防线：刚打开的应用在获得前台焦点前绝不可被自动最小化收回！）
    bool IsProtectedNewWindow(const std::wstring& key, uint64_t nowMs) const {
        if (nowMs == 0 || key.empty()) return false;
        auto it = firstSeenTickMs.find(key);
        if (it == firstSeenTickMs.end() || it->second == 0) return false;
        return (nowMs >= it->second) && ((nowMs - it->second) < kNewWindowGraceMs);
    }

    void PruneSavedGroups(const std::unordered_set<std::wstring>& alive) {
        for (auto& g : savedGroups) {
            g.erase(std::remove_if(g.begin(), g.end(),
                                   [&](const std::wstring& k) { return alive.count(k) == 0; }),
                    g.end());
        }
        savedGroups.erase(std::remove_if(savedGroups.begin(), savedGroups.end(),
                                         [](const std::vector<std::wstring>& g) { return g.size() < 2; }),
                          savedGroups.end());
        lastStashedGroup.erase(std::remove_if(lastStashedGroup.begin(), lastStashedGroup.end(),
                                              [&](const std::wstring& k) { return alive.count(k) == 0; }),
                               lastStashedGroup.end());
    }

    void RememberGroupKeys(const std::vector<std::wstring>& groupKeys) {
        std::vector<std::wstring> realKeys;
        realKeys.reserve(groupKeys.size());
        for (const auto& k : groupKeys) {
            if (!k.empty() && transientCompanions.count(k) == 0 &&
                std::find(realKeys.begin(), realKeys.end(), k) == realKeys.end()) {
                realKeys.push_back(k);
            }
        }
        if (realKeys.size() < 2) return;
        for (auto& g : savedGroups) {
            g.erase(std::remove_if(g.begin(), g.end(),
                                   [&](const std::wstring& k) {
                                       return std::find(realKeys.begin(), realKeys.end(), k) != realKeys.end();
                                   }),
                    g.end());
        }
        savedGroups.erase(std::remove_if(savedGroups.begin(), savedGroups.end(),
                                         [](const std::vector<std::wstring>& g) { return g.size() < 2; }),
                          savedGroups.end());
        savedGroups.push_back(std::move(realKeys));
    }

    void RememberCurrentActiveGroup() {
        RememberGroupKeys(activeKeys);
    }

    void SyncRunningKeys(const std::vector<std::wstring>& runningKeys, const std::wstring& foregroundKey,
                         uint64_t nowMs = 0, bool foregroundIsCompanion = false) {
        std::unordered_set<std::wstring> alive(runningKeys.begin(), runningKeys.end());

        activeKeys.erase(std::remove_if(activeKeys.begin(), activeKeys.end(),
                                        [&](const std::wstring& k) { return alive.count(k) == 0; }),
                         activeKeys.end());
        recentOrder.erase(std::remove_if(recentOrder.begin(), recentOrder.end(),
                                         [&](const std::wstring& k) { return alive.count(k) == 0; }),
                          recentOrder.end());
        for (auto it = transientCompanions.begin(); it != transientCompanions.end();) {
            if (alive.count(*it) == 0) {
                companionHostMap.erase(*it);
                it = transientCompanions.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = companionHostMap.begin(); it != companionHostMap.end();) {
            if (alive.count(it->first) == 0 || alive.count(it->second) == 0) {
                transientCompanions.erase(it->first);
                it = companionHostMap.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = firstSeenTickMs.begin(); it != firstSeenTickMs.end();) {
            if (alive.count(it->first) == 0) it = firstSeenTickMs.erase(it);
            else ++it;
        }
        PruneSavedGroups(alive);

        for (const auto& k : runningKeys) {
            if (std::find(recentOrder.begin(), recentOrder.end(), k) == recentOrder.end()) {
                recentOrder.push_back(k);
                // 非首次基线初始化后新出现的窗口记录首次观测时刻，赋予 1200ms 激活宽限期防止刚打开就被台前调度秒收回！
                if (hasInitializedBaseline && nowMs > 0) {
                    firstSeenTickMs[k] = nowMs;
                }
            }
        }
        hasInitializedBaseline = true;

        if (!foregroundKey.empty() && alive.count(foregroundKey) > 0) {
            firstSeenTickMs.erase(foregroundKey);
            desktopRevealed = false;
            // Item 1 & P0-7：OLE 嵌入编辑 / 关联伴生进程绑定当前活跃宿主键，切走宿主后自动解绑不隐身
            if (foregroundIsCompanion && !activeKeys.empty()) {
                std::wstring hostKey;
                for (const auto& ak : activeKeys) {
                    if (transientCompanions.count(ak) == 0) {
                        hostKey = ak;
                        break;
                    }
                }
                if (hostKey.empty()) hostKey = activeKeys.front();
                transientCompanions.insert(foregroundKey);
                companionHostMap[foregroundKey] = hostKey;
                if (!IsActive(foregroundKey)) {
                    activeKeys.push_back(foregroundKey);
                }
            } else if (!IsActive(foregroundKey)) {
                ActivateGroup(foregroundKey, false);
            }
        } else if (!desktopRevealed && activeKeys.empty() && !recentOrder.empty()) {
            ActivateGroup(recentOrder.front(), false);
        }
        ReconcileCompanions();
    }

    // Item 13：点击桌面空白处时，将当前桌面上同时可见的应用窗口自动编组并整组收纳至左侧台前调度条
    bool StashVisibleToDesktopGroup(const std::vector<std::wstring>& visibleOnDesktopKeys) {
        std::vector<std::wstring> clean;
        for (const auto& k : visibleOnDesktopKeys) {
            if (!k.empty() && std::find(clean.begin(), clean.end(), k) == clean.end()) {
                clean.push_back(k);
            }
        }
        if (clean.empty()) return false;
        if (clean.size() >= 2) {
            RememberGroupKeys(clean);
        }
        lastStashedGroup = clean;
        for (auto it = clean.rbegin(); it != clean.rend(); ++it) {
            recentOrder.erase(std::remove(recentOrder.begin(), recentOrder.end(), *it), recentOrder.end());
            recentOrder.insert(recentOrder.begin(), *it);
        }
        activeKeys.clear();
        transientCompanions.clear();
        companionHostMap.clear();
        desktopRevealed = true;
        return true;
    }

    bool RestoreLastStashedDesktopGroup() {
        if (!desktopRevealed || lastStashedGroup.empty()) return false;
        desktopRevealed = false;
        activeKeys = lastStashedGroup;
        for (auto it = lastStashedGroup.rbegin(); it != lastStashedGroup.rend(); ++it) {
            recentOrder.erase(std::remove(recentOrder.begin(), recentOrder.end(), *it), recentOrder.end());
            recentOrder.insert(recentOrder.begin(), *it);
        }
        return true;
    }

    void ActivateGroup(const std::wstring& targetKey, bool merge) {
        if (targetKey.empty()) return;
        desktopRevealed = false;
        transientCompanions.erase(targetKey);
        companionHostMap.erase(targetKey);
        if (merge) {
            if (!IsActive(targetKey)) activeKeys.push_back(targetKey);
            RememberCurrentActiveGroup();
        } else {
            // UX-08 & Item 13：若目标应用属于用户通过 Shift+点击或点击桌面空白处编组的记忆工作组，切回时整组一起恢复到舞台！
            activeKeys.clear();
            bool restoredGroup = false;
            for (const auto& g : savedGroups) {
                if (std::find(g.begin(), g.end(), targetKey) != g.end()) {
                    activeKeys = g;
                    restoredGroup = true;
                    break;
                }
            }
            if (!restoredGroup) {
                activeKeys.push_back(targetKey);
            }
            ReconcileCompanions();
        }
        recentOrder.erase(std::remove(recentOrder.begin(), recentOrder.end(), targetKey), recentOrder.end());
        recentOrder.insert(recentOrder.begin(), targetKey);
    }

    void RemoveFromGroup(const std::wstring& key) {
        if (key.empty()) return;
        for (auto& g : savedGroups) {
            g.erase(std::remove(g.begin(), g.end(), key), g.end());
        }
        savedGroups.erase(std::remove_if(savedGroups.begin(), savedGroups.end(),
                                         [](const std::vector<std::wstring>& g) { return g.size() < 2; }),
                          savedGroups.end());
    }

    bool IsActive(const std::wstring& key) const {
        return std::find(activeKeys.begin(), activeKeys.end(), key) != activeKeys.end();
    }

    std::vector<std::wstring> InactiveGroups(int maxGroups) const {
        std::vector<std::wstring> out;
        const int limit = std::clamp(maxGroups, 1, 8);
        for (const auto& k : recentOrder) {
            if (!IsActive(k) && transientCompanions.count(k) == 0) {
                out.push_back(k);
                if (static_cast<int>(out.size()) >= limit) break;
            }
        }
        return out;
    }

    // Item 13：将同属一个 savedGroups 的非活跃应用聚合为单张分组缩略卡片
    std::vector<StageStripCluster> InactiveGroupClusters(int maxGroups) const {
        std::vector<StageStripCluster> out;
        const int limit = std::clamp(maxGroups, 1, 8);
        std::unordered_set<std::wstring> emitted;
        for (const auto& k : recentOrder) {
            if (IsActive(k) || transientCompanions.count(k) > 0 || emitted.count(k) > 0) continue;

            StageStripCluster cluster;
            cluster.primaryKey = k;
            bool matchedSaved = false;
            for (const auto& g : savedGroups) {
                if (std::find(g.begin(), g.end(), k) == g.end()) continue;
                bool allInactive = true;
                for (const auto& mk : g) {
                    if (IsActive(mk)) {
                        allInactive = false;
                        break;
                    }
                }
                if (!allInactive) continue;
                cluster.memberKeys.push_back(k);
                emitted.insert(k);
                for (const auto& rk : recentOrder) {
                    if (rk != k && std::find(g.begin(), g.end(), rk) != g.end() && !IsActive(rk) &&
                        emitted.count(rk) == 0) {
                        cluster.memberKeys.push_back(rk);
                        emitted.insert(rk);
                    }
                }
                for (const auto& mk : g) {
                    if (!IsActive(mk) && emitted.count(mk) == 0) {
                        cluster.memberKeys.push_back(mk);
                        emitted.insert(mk);
                    }
                }
                matchedSaved = true;
                break;
            }
            if (!matchedSaved) {
                cluster.memberKeys.push_back(k);
                emitted.insert(k);
            }
            out.push_back(std::move(cluster));
            if (static_cast<int>(out.size()) >= limit) break;
        }
        return out;
    }
};

struct StageRectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};

// 纯几何辅助：将 WINDOWPLACEMENT 工作区坐标/最大化标志精准换算为显示器相对像素矩形，避免台前调度飞入落点错位闪跳
inline StageRectF ResolveStageMonitorTargetRect(bool isMaximized,
                                                long normalLeft, long normalTop, long normalRight, long normalBottom,
                                                long monLeft, long monTop, long monRight, long monBottom,
                                                long workLeft, long workTop, long workRight, long workBottom,
                                                float dpiScale) {
    const float flyW = static_cast<float>(std::max<long>(320, monRight - monLeft));
    const float flyH = static_cast<float>(std::max<long>(240, monBottom - monTop));
    if (isMaximized) {
        return {
            static_cast<float>(workLeft - monLeft),
            static_cast<float>(workTop - monTop),
            static_cast<float>(workRight - monLeft),
            static_cast<float>(workBottom - monTop),
        };
    }
    const long nw = normalRight - normalLeft;
    const long nh = normalBottom - normalTop;
    if (nw > 180 && nh > 120) {
        // WINDOWPLACEMENT::rcNormalPosition 为工作区坐标，转换为显示器相对屏幕像素坐标时需叠加 work - mon 偏移
        const float relLeft = static_cast<float>(normalLeft + (workLeft - monLeft) - monLeft);
        const float relTop = static_cast<float>(normalTop + (workTop - monTop) - monTop);
        const float clampedLeft = std::clamp(relLeft, 0.0f, std::max(0.0f, flyW - 120.0f));
        const float clampedTop = std::clamp(relTop, 0.0f, std::max(0.0f, flyH - 90.0f));
        return {
            clampedLeft,
            clampedTop,
            std::min(flyW, clampedLeft + static_cast<float>(nw)),
            std::min(flyH, clampedTop + static_cast<float>(nh)),
        };
    }
    return {
        210.0f * dpiScale,
        68.0f * dpiScale,
        std::max(360.0f, flyW - 90.0f * dpiScale),
        std::max(260.0f, flyH - 96.0f * dpiScale),
    };
}
