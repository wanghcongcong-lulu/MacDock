<div align="center">

<img src="website/assets/v4-hero-studio.jpg" alt="MacDock v4.0.2 旗舰封面" width="100%" />

# MacDock v4.0.2 — Windows 原生高刷液态玻璃 macOS 桌面套件

**纯原生 C++20 · Direct3D 11 · Direct2D 1.1 · Windows.UI.Composition · 零 Electron · 主程序 ~4.8 MB · 低静默开销**

[![Release](https://img.shields.io/badge/Version-v4.0.2-0A84FF?style=for-the-badge)](https://github.com/wanghcongcong-lulu/MacDock/releases/latest)
[![Stars](https://img.shields.io/github/stars/wanghcongcong-lulu/MacDock?style=for-the-badge&color=FF9F0A)](https://github.com/wanghcongcong-lulu/MacDock/stargazers)
[![Platform](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-5E5CE6?style=for-the-badge)](https://macdock-win.pages.dev)
[![Binary Size](https://img.shields.io/badge/Core-4.8%20MB-30D158?style=for-the-badge)](#为什么选择-macdock)
[![License](https://img.shields.io/badge/License-MIT-BF5AF2?style=for-the-badge)](LICENSE)

[🌐 官方主页与高速直连](https://macdock-win.pages.dev) · [⬇️ GitHub Releases](https://github.com/wanghcongcong-lulu/MacDock/releases/latest) · [📋 v4.0.2 更新日志](changelogs/CHANGELOG-v4.0.2.md) · [🎬 观看旗舰宣传片](https://macdock-win.pages.dev/#promo-video) · [English](README_EN.md)

> 独立开发与版权署名：**爱运动的Cc**

</div>

---

## ✨ 为什么选择 MacDock？

市面上的桌面美化软件动辄上百 MB，套壳浏览器吃内存、玩游戏掉帧，甚至修改系统底层文件引发兼容问题。

**MacDock v4.0.2** 核心主程序全链路采用 **原生 C++20 + Win32 + Direct3D 11 + Direct2D 1.1 + Windows.UI.Composition** 与静态 CRT（`/MT` + `/guard:cf`）编译，**主程序 `MacDock.exe` 仅 ~4.8 MB（官方旗舰安装包包含 44 款高清壁纸索引、独立灵动岛与双生态无线镜像工具仅 ~20 MB）**，原生适配 **60Hz / 120Hz / 144Hz / 240Hz** 高刷新率屏幕，内置自宿主防砖守护与笔记本独显 `D3` 休眠零唤醒保护，不修改任何系统文件，退出即无损还原 Windows 原貌。

---

## 🆕 v4.0.2 正式版核心升级

- 💎 **纯液态玻璃主题 (`lume_liquid`) & 极简 Apple 光学安装向导**：复刻物理光学无雾折射玻璃边框、桌面小组件纯透明悬浮模式；安装器默认用户态 `asInvoker` 免 UAC 弹窗（按需提权），覆盖升级 100% 无损保留个人配置。
- 📌 **原生拖拽直固脱敏 & 热更新兼容引擎 (`compat_rules.json`)**：直接向程序坞拖入桌面 `.lnk` 或 UWP 应用实时让位固定，并自动解析底层真实程序路径与启动参数（事后删除桌面快捷方式也不失效）；国产软件兼容规则独立外置热加载。
- 🛡️ **自宿主防砖守护 (`--watchdog`) & 独显 `D3` 休眠保护**：主进程若异常退出秒级无条件还原原生任务栏与工作区，并自动保存 `.dmp` + 最近 200 行日志快照；双显卡笔记本 `D2/D3` 休眠态零 PCIe 唤醒，大面板隐藏 12s 自动释放显存缓存。
- 🏝️ **贴顶灵动岛 · Finder 实时流量排行 · 12 款空间小组件 · 多屏独立程序坞**：支持音乐频谱与桌面双语逐字歌词、微信免打扰精准过滤、顶栏网速点击查看进程流量排行、桌面分区收纳筐及多显示器独立 Dock。
- 🔒 **全系 `/guard:cf` 安全加固 & 开箱零热键冲突**：`MacDock.exe`、`MacDockIsland.exe` 与安装器全系启用 Control Flow Guard；开箱默认 `0` 全局热键与 `0` 底层钩子占用，所有快捷键均可在设置页按需开启并自由录制。

- 🧩 **统一通知中心 · 小组件中心（开发分支）**：通知按应用堆叠，点组头展开；下方双列网格放置小/中/大号小组件，底部「编辑小组件」支持拖动重排、移除与改尺寸。新增原生小组件图库，可搜索、预览尺寸并选择添加到通知中心或桌面；第三方应用可按 [基础卡片 v1 文档](docs/widget-providers.md) 发布 `summary` / `list` 卡片，无需重编 MacDock。

---

## 📦 下载安装（Windows 10 1903+ / Windows 11 x64）

| 版本 | 文件名 | 大小 | SHA-256 |
|---|---|---|---|
| **官方旗舰安装版（推荐）** | `MacDock-Setup-4.0.2-x64.exe` | `20.16 MB` | `3450DD1418D519EAB4556F941557381731E2C4E8BAD44DEDB5251D3703365760` |
| **绿色免安装便携版** | `MacDock-v4.0.2-win64-portable.zip` | `19.04 MB` | `A4052FFEF547644548726564DE2AC470EE495AD8F1C186A4C75E6705C521D018` |

- 🌐 **官方网站高速直连**：[https://macdock-win.pages.dev/#download](https://macdock-win.pages.dev/#download)
- 📦 **GitHub Releases**：[https://github.com/wanghcongcong-lulu/MacDock/releases/tag/v4.0.2](https://github.com/wanghcongcong-lulu/MacDock/releases/tag/v4.0.2)
- ☁️ **夸克网盘镜像（免提取码）**：[https://pan.quark.cn/s/5cda6f6ae11d](https://pan.quark.cn/s/5cda6f6ae11d)
- ☁️ **百度网盘镜像（提取码 `985q`）**：[https://pan.baidu.com/s/17rabgHIWMRt87PayMdm5WA?pwd=985q](https://pan.baidu.com/s/17rabgHIWMRt87PayMdm5WA?pwd=985q)

---

## OneDrive 配置备份（源码版）

在 **偏好设置 → 启动台与快捷键 → OneDrive 配置备份** 中打开 **自动备份到 OneDrive** 开关（默认关闭）。选择 OneDrive 客户端实际同步的文件夹；MacDock 在配置保存后自动将本机最新快照写入 `MacDock\Backups`，每台设备独立保存。开关下方直接显示备份文件夹、本机名称和最近一次本地写入时间（或错误），可用 **更换 OneDrive 文件夹** 改目录；云端传输进度请看 OneDrive 客户端。开关和目录只保存在本机，不写入 `config.json`。

换机或重装后，直接点击 **从 OneDrive 恢复**，选择来源设备和备份时间，确认后配置立即生效，无需先开启自动备份。备份包含布局、固定应用、便笺等主配置，不包含 API Key、邮箱授权码、壁纸/图标文件、插件或剪贴板历史。不同设备上的路径可能要重新选择；缺少的凭据需要重新填写。只恢复来自可信设备的备份。

## 🖼️ 核心界面一览

| iOS 26 液态玻璃程序坞与鱼眼放大 | 全彩后台托盘收纳与液态玻璃控制中心 |
| :---: | :---: |
| ![Hero Desktop](docs/images/hero-desktop.jpg) | ![Control Center & Tray](docs/images/control-center-tray.jpg) |

| 双形态灵动岛与右上角通知接管 | 无边框 3D 台前调度与丝滑神奇漏斗 |
| :---: | :---: |
| ![Dynamic Island](docs/images/dynamic-island-notif.jpg) | ![3D Stage Manager](docs/images/stage-manager-3d.jpg) |

---

## ⌨️ 效率快捷键（开箱默认零占用，可在偏好设置一键开启或自由录制）

| 预设组合键 | 功能 |
|---|---|
| `Alt + Space` | 打开丝滑启动台（中英文 / 拼音首字母与全拼搜索、右键定位/卸载） |
| `Alt + Q` | 打开 Spotlight 聚焦搜索（集成 Everything 极速全盘秒搜与实时计算器） |
| `双击 Ctrl` | 呼出快捷全盘搜索与剪贴板历史面板 |
| `Ctrl + Alt + ↑` | 打开调度中心（Mission Control 多窗口鸟瞰） |
| `Ctrl + Alt + S` | 开关 3D 台前调度（Stage Manager 多屏隔离工作组） |
| `Ctrl + Alt + C` | 打开液态玻璃控制中心 |
| `Ctrl + Alt + N` | 打开右上角通知中心 |
| `Ctrl + Alt + T` | 临时显示 / 隐藏 Windows 原生任务栏 |

---

## ⚡ 原生架构与目录结构

![原生 C++20 性能指标](docs/images/native-cpp-specs.jpg)

- **技术栈**：C++20 · Win32 API · Direct3D 11 · Direct2D 1.1 · DirectWrite · Windows.UI.Composition · Static CRT (`/MT` + `/guard:cf`)
- **目录结构**：
  - `src/app/` & `src/core/`：配置持久化、弹簧物理引擎、热键录制、SMTC 媒体会话与双引擎歌词核心
  - `src/ui/`：液态玻璃 Dock（主屏+副屏）、顶部 Finder 菜单栏、控制中心、3D 台前调度、Genie 神奇漏斗、12 款桌面小组件、统一通知中心与小组件图库、桌面收纳筐、启动台与聚焦搜索
  - `src/widgets/`：小组件目录/网格/共享卡片几何、通知中心面板布局、第三方基础卡片清单与数据存储
  - `src/shell/`：原生任务栏管理、自宿主 `--watchdog` 防砖守护、外置 `compat_rules.json` 兼容引擎、全量托盘桥接、通知中心接管与在线更新校验
  - `tools/DynamicIsland/`：独立居中灵动岛常驻子进程源码
  - `installer/`：Apple 光学液态玻璃单文件安装/卸载程序源码
  - `website/`：官方主页与在线交互演示舞台源码

---

## 🛠️ 从源码编译

### 环境要求
- Windows 10 / 11 (x64)
- Visual Studio 2022（或 Visual Studio 2022 Build Tools，含「使用 C++ 的桌面开发」与 Windows 10/11 SDK）
- CMake 3.24+ & Ninja

### 一键编译与打包
```powershell
# 清理并编译 Release 版本（生成 dist\MacDock.exe 并自动运行全套单元测试）
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clean

# 打包官方旗舰安装包（自动执行回归单测、CFG/PE 导入表安全审计与清单哈希生成）
powershell -ExecutionPolicy Bypass -File .\package_release.ps1 -Version 4.0.2 -Clean
```

---

## 📄 开源协议与第三方声明

核心主程序基于 [MIT License](LICENSE) 开源发布；随包附带的独立子进程投屏辅助工具许可边界详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。  
如果 **MacDock** 让你的 Windows 桌面更加赏心悦目，欢迎点亮右上角的 **⭐ Star** 并分享给更多朋友！

> 开发者与版权署名：**爱运动的Cc** · 官方网站：[https://macdock-win.pages.dev](https://macdock-win.pages.dev)
