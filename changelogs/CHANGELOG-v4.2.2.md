# MacDock v4.2.2 正式更新日志

发布日期：2026-12-19

## 本次核心修复与系统性加固

- **彻底修复现代 Tauri / WRY 托盘应用（Oink 等）唤醒与右键菜单**：支持 `tray_icon_app` 显式双击与 Dock 单击自动双击补发（消除「请求已发出，结果尚未确认」弹窗），并兼容 `WM_RBUTTONUP` 与 `NOTIFYICON_VERSION_4` `WM_CONTEXTMENU` 双协议弹出原生 `#32768` 菜单；同时修复 `#32768` 菜单忽略 `WM_CANCELMODE` 导致关闭失败的问题。
- **彻底修复抖音 8.8.1 与 Steam 托盘交互**：精准过滤抖音辅助窗并适配 `TRAY_CLASS` 弹出 `LynxContextMenu`；归并 `steam.exe` 与 `steamwebhelper.exe` 重复图标并过滤空壳 `Chrome_StatusTrayWindow`。
- **全量审计修复 30+ 项 P0/P1 核心缺陷**：
  - 修复灵动岛歌曲收藏异步线程悬垂指针崩溃（UAF），修正邮箱网页直达配置读取、全屏隐藏停采音频、DPI 切换画布重算及 XML 反转义顺序。
  - 恢复神奇沙漏看门狗超时兜底并修复副屏最大化恢复、截屏覆盖与切换竞争；修复主副屏切换工作区偏移与多屏任务栏残留区域。
  - 收紧托盘退出安全性（保护文档编辑器进程免误杀、延长隐藏窗口等待窗口并支持自定义弹窗识别）；抽屉红叉直接退出、修复 `IsElevatedWindow` 拒访误判与 `Poll` 超时状态竞态。
  - 修复 `MediaSession::RequestRefresh(false)` 首次后永久失效、通知中心非活动页空转动画、剪贴板空 `CF_HDROP` 回退与缩略图负缓存、桌面收纳筐跨屏刷新及只读目录删除。
  - 加固静默安装弹窗抑制、解压失败残留清理、更新器重定向域名与 `Content-Range` 校验、原子写盘 `FlushFileBuffers`、日志重试退避及 D3D 设备丢失自愈。
- **完整回归验证**：全套 23 组 CTest 自动化回归测试 100% 通过，安装包通过 PE 导入表（零 `Ordinal 345`）、控制流防护（`/guard:cf`）与非零 CheckSum 审计。
