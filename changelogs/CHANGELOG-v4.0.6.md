# MacDock v4.0.6 正式版更新日志

> **发布日期**：2026-12-09  
> **开发者与版权署名**：`爱运动的Cc`

---

## 全模块深度审计修复、豆包防卡死专项与 Finder 描边默认归零

### 1. 根治部分电脑打开豆包 / 豆包工作卡死与跨进程互锁
- **豆包单实例安全唤醒与架构级防护**：将 `Doubao.exe` / `DoubaoWork.exe` 纳入原生单实例安全唤醒并自动解析字节双层引导器；在 `TrayBridge` 架构层彻底禁止对任何 Chromium/Electron 隐藏壳窗（`Chrome_WidgetWin_0/1/2`）执行跨进程 `SC_RESTORE` + `SW_SHOW` + 同步 `RedrawWindow(RDW_UPDATENOW)`。
- **消除全库 8 处跨进程 `AttachThreadInput` 死锁**：对所有挂起窗口及 Chromium/Electron/Qt/UWP/Office 等现代 GPU 窗口统一禁止跨进程合并输入队列；管理员权限运行 MacDock 时冷启动常规软件自动经 Explorer COM 降权至中完整性，杜绝 Chromium 沙箱与单实例管道 UIPI 互锁。
- **跳过豆包跨进程 UIA 探测与兼容规则升级**：双击 `Ctrl` 上下文识别对豆包豁免跨进程 `IUIAutomation::GetFocusedElement`（避免触发 Chromium 147 全量无障碍树死锁）；内置 `compat_rules.json` 自动无损升级至 `schemaVersion: 5` 并新增 `doubao_desktop` 双绕过保护。

### 2. Finder 顶部菜单栏与胶囊描边对比度默认调至 0%
- **更通透无边框视觉默认**：将 `menuBarBorderOpacity`（Finder 栏与胶囊描边对比度）默认值由 `10%` 调整为 `0%`，老版本升级（`configVersion 11 → 12`）与全新安装用户均自动生效，设置页仍可随时自由调节 `0%–100%`。

### 3. 全链路安全性、稳定性与内存/帧率架构加固（P0 级缺陷清零）
- **核心渲染与窗口管理加固**：统一 `App.cpp` D3D11/DirectComposition 设备丢失全局自愈链路；修复神奇沙漏 `rcNormalPosition` 坐标系转换与多窗 64MB 快照配额上限；修复台前调度主屏唯一最小化窗口失踪与多屏越界。
- **系统控制与数据安全防线**：移除安装/降权路径中易触发杀软误报的 `DuplicateTokenEx` / `CreateProcessWithTokenW`（改用标准 Explorer COM）；`UpdateChecker` 强化 HTTPS 白名单与 CNG ECDSA P-256 验签能力；桌面收纳筐与小组件引入 `DesktopFileOps` 跨卷无损拷贝与符号链接自环防护；日志升级 5MB 轮转与历史归档，剪贴板历史写入全异步化。
- **跨模块体验精修**：优化安卓无线投屏过滤 VPN 虚拟网卡提取真局域网 IP；通知静默名单升级 token 边界精准匹配防 `QQ` 误杀 `QQ音乐/QQ浏览器`；壁纸亮度计算对齐 D2D sRGB 合成曲线并加入滞回防闪烁；灵动岛全面切换双向 NDJSON Named Pipe IPC 并补齐义乌/昆山/朝阳区精准天气地名解析。
