# MacDock v4.0.8 紧急稳定版更新日志

> **发布日期**：2026-12-11  
> **开发者与版权署名**：`爱运动的Cc`

---

## 紧急根治更新 v4.0.7 后程序坞卡死无响应与安装包进度卡停问题

### 1. 程序坞假死、无响应与鼠标点击穿透锁死根治
- **彻底修复截图穿透误判锁死全栏**：严格收敛 `IsLiveScreenshotOverlayWindow` 判定规则，屏蔽透明 `alpha <= 8` 隐藏窗、空区域 (`NULLREGION`) 辅助窗、Snipaste 桌面贴图/非全屏浮窗以及护眼滤镜、GameBar、NVIDIA 等三方置顶浮层，杜绝主程序坞、Finder 菜单栏与灵动岛被误加 `WS_EX_TRANSPARENT` 导致画面正常但完全无法点击的问题；并按显示器隔离多屏截图探测。
- **消除与 Explorer 的跨进程同步隐藏死锁**：`TaskbarController::SuppressSingleTaskbar` 全链路恢复非阻塞异步 `ShowWindowAsync` + `SWP_ASYNCWINDOWPOS`，彻底消除在 `explorer.exe` 忙碌或系统事件回调期间引发的 UI 线程假死。
- **多屏 AppBar 防风暴与桌面 Z 序扫描限流**：收紧桌面层 Z 序扫描上限（`2048` 步）并限制单次跨进程 `DwmGetWindowAttribute` 查询预算（`<= 32` 次）；为副屏菜单栏工作区自愈补齐 `secWorkLost` 判定与 3 次重试上限；GPU 表面连续异常时停止高刷空转重绘。

### 2. 安装包进度条卡停（12% / 20%）与覆盖升级无响应彻底修复
- **UAC 提权子进程实时进度直传**：新增基于具名共享内存（`Local\MacDockSetupProg_<pid>` + `/progress-pid=`）的跨权限实时进度回传通道，普通 UAC 用户在提权部署受保护目录或迁移旧版计划任务时进度条全程实时推进并透传准确状态与报错信息，不再静默冻结在 `20%`。
- **定向安全终止旧进程，杜绝 Restart Manager 卡死与误碰 Explorer**：升级安装先缩短优雅退出超时至 `1500ms`，超时直接定向终止无响应的旧版 `MacDock` / 灵动岛进程；通过 `RmGetList` 精确过滤占用列表，**严禁对 `explorer.exe`（`RmExplorer`）或关键系统进程调用 `RmShutdown`**，仅清理 `MacDock.exe`（含无窗口 `--watchdog`）、`MacDockIsland.exe`、`mirror_dock.exe`、`scrcpy.exe`、`adb.exe` 文件锁；若部署失败自动异步还原任务栏。
- **杀软瞬间扫描退避与 UI 异常闭环**：文件原子部署对 `ERROR_SHARING_VIOLATION` / `ERROR_ACCESS_DENIED` 增加短退避重试，安装线程补全异常捕获保证状态机稳定结束。
