# MacDock v4.0.9 稳定版更新日志

> **发布日期**：2026-12-11  
> **开发者与版权署名**：`爱运动的Cc`

---

## 修复点击「隐藏 Windows 原生任务栏」无响应与开机期任务栏漏隐藏问题

### 1. 「隐藏 Windows 原生任务栏 (Ctrl+Alt+T)」全模式一键生效
- **彻底修复非隐藏模式下按钮点击无效**：当用户处于「保留原任务栏 (`keep`) / 共存模式 (`appbar`)」或曾执行过「永久恢复系统任务栏」后，托盘弹窗底部与快捷入口仍显示「隐藏 Windows 原生任务栏 (Ctrl+Alt+T)」但点击被跳过无反应的问题；现已改为自动切换 `taskbarMode = "hide"`、持久化同步设置页并立即隐藏原生任务栏与校准工作区。
- **恢复隐藏同步工作区自愈**：从临时显示原生任务栏切回隐藏态时同步刷新 `ApplyTaskbarMode()` 与工作区修复计数，消除底部残留空隙。

### 2. 开机期任务栏自动隐藏补齐与 UIPI 诊断增强
- **开机期 Explorer 尚未就绪自动补齐 `ABS_AUTOHIDE`**：修复开机启动瞬间 `Shell_TrayWnd` 尚未响应导致 `SetExplorerAutoHideState(true)` 被跳过后不再补发的问题，在 `EnforceHidden()` 巡检中自动补齐。
- **UIPI 权限拦截一次化日志诊断**：当系统 `explorer.exe` 以高完整性级别运行而 `MacDock` 处于中完整性级别触发 `ERROR_ACCESS_DENIED` 时，在 `macdock.log` 精准记录一次性诊断日志，便于快速定位权限不匹配问题。
