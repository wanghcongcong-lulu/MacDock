# MacDock v4.1.0 旗舰正式版更新日志

> **发布日期**：2026-12-11  
> **开发者与版权署名**：`爱运动的Cc`

---

## 全新「黑曜棱镜光刃」旗舰图标焕新与高权限窗口/神奇效果/歌词体验专项修复

### 1. 全新「黑曜棱镜光刃」旗舰品牌图标全栈焕新
- **全新工业级轻奢视觉标识**：全面启用全新设计的「黑曜棱镜光刃」图标（丝绒曜黑微虹彩钢边 + 交错切割烟熏水晶棱镜 `M` + 冰蓝光学折光与极简程序坞光条），同步覆盖主程序 `MacDock.exe`、独立灵动岛 `MacDockIsland.exe`、官方旗舰安装/卸载程序及官网全套 `16px–512px` 多分辨率资源，在深浅桌面与任务栏小尺寸下均具备极高辨识度。

### 2. Win10 / 高权限应用（FlClash / Steam / WeGame）点击唤醒彻底修复
- **UIA 零遮挡精准唤醒**：修复 Win10 隐藏任务栏后，管理员权限运行的 `FlClash`、`Steam`、`WeGame` 等最小化/后台窗口因 `MacDock` 遮挡原生任务栏按钮导致点击无响应的问题；优先调用 `UIA LegacyIAccessible::DoDefaultAction()` 免遮挡直唤，并对 `Steam` 补充 `steam://open/main` 零 UAC 兜底与非阻塞 `WM_SYSCOMMAND` 恢复。
- **跨品牌防串扰匹配**：引入 `ScoreTaskbarButtonForElevatedWindow` 严格隔离 `WeGame`、`Steam`、`FlClash` 等同源/简称窗口，杜绝点击 A 应用误唤醒 B 应用。

### 3. 神奇效果最小化看门狗防卡屏与 WeGame 专属直通
- **绝对时钟看门狗防卡死**：为 `GenieMinimizeOverlay` 增加 120ms 硬看门狗定时器，即使系统高负载或后台切屏丢帧，也能自动步进收尾并强制释放覆盖层与目标窗口，彻底杜绝神奇效果定格卡屏。
- **WeGame 兼容性规则升级（`schemaVersion 7`）**：为 `wegame_client` 默认启用 `bypassGenieMinimize = true` 直通原生最小化，规避 WeGame 自绘无边框窗口卡动画问题。

### 4. QQ 音乐桌面歌词过滤杂讯窗口
- **精准识别真实歌词**：在 `UniversalLyricsEngine` 中过滤 `QQMusic_MolePlugIn`、`QQMusic_*` 内部插件标识符、播放队列/播放列表弹窗、工具窗及零尺寸隐藏窗，彻底杜绝灵动岛与程序坞误把插件名当歌名显示。
