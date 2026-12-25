> 历史源码对照，不是本轮运行、下载或校验入口。请按源码根目录中的本版指南操作。

<div align="center">

<img src="website/assets/v4-hero-studio.jpg" alt="MacDock v4.1.4 旗舰封面" width="100%" />

# MacDock v4.1.4 — Windows 原生高刷液态玻璃 macOS 桌面套件

**纯原生 C++20 · Direct3D 11 · Direct2D 1.1 · Windows.UI.Composition · 零 Electron · 主程序 ~4.9 MB · 低静默开销**

[![Release](https://img.shields.io/badge/Version-v4.1.4-0A84FF?style=for-the-badge)](https://github.com/wanghcongcong-lulu/MacDock/releases/latest)
[![Stars](https://img.shields.io/github/stars/wanghcongcong-lulu/MacDock?style=for-the-badge&color=FF9F0A)](https://github.com/wanghcongcong-lulu/MacDock/stargazers)
[![Platform](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-5E5CE6?style=for-the-badge)](https://macdock-win.pages.dev)
[![Binary Size](https://img.shields.io/badge/Core-4.9%20MB-30D158?style=for-the-badge)](#为什么选择-macdock)
[![License](https://img.shields.io/badge/License-MIT-BF5AF2?style=for-the-badge)](LICENSE)

[🌐 官方主页与高速直连](https://macdock-win.pages.dev) · [⬇️ GitHub Releases](https://github.com/wanghcongcong-lulu/MacDock/releases/latest) · [📋 v4.1.4 更新日志](changelogs/CHANGELOG-v4.1.4.md) · [🎬 观看旗舰宣传片](https://macdock-win.pages.dev/#promo-video) · [English](README_EN.md)

> 独立开发与版权署名：**爱运动的Cc**

</div>

---

## ✨ 为什么选择 MacDock？

市面上的桌面美化软件动辄上百 MB，套壳浏览器吃内存、玩游戏掉帧，甚至修改系统底层文件引发兼容问题。

**MacDock v4.1.4** 核心主程序全链路采用 **原生 C++20 + Win32 + Direct3D 11 + Direct2D 1.1 + Windows.UI.Composition** 与静态 CRT（`/MT` + `/guard:cf`）编译，**主程序 `MacDock.exe` 仅 ~4.9 MB（官方旗舰安装包内置 `miniz` 纯内存同步解压与独立轻量卸载器）**，原生适配 **60Hz / 120Hz / 144Hz / 240Hz** 高刷新率屏幕，内置自宿主防砖守护与笔记本独显 `D3` 休眠零唤醒保护，不修改任何系统文件，退出即无损还原 Windows 原貌。

---

## 🆕 v4.0.7 正式版核心升级

- 🕒 **Finder 时间自定义、灵动岛音乐红心收藏 & 手机投屏电脑打字**：Finder 右上角支持自定义日期/星期/秒数及格式模板；灵动岛音乐面板新增红心收藏按钮一键标记主流播放器喜欢歌曲；iPhone / 安卓屏幕镜像支持电脑物理键盘直接输入与粘贴。
- 🖥️ **浏览器视频全屏、低分游戏恢复、Win10 LTSC 任务栏与截图穿透全面修复**：修复网页视频全屏/`F11` 自动隐藏、低分辨率全屏游戏退出后工作区留白、Win10 IoT LTSC 任务栏隐藏、临时任务栏重叠点击穿透，并在截图工具激活时自动退让置顶遮挡。
- 🛡️ **高权窗口 UIPI 唤醒、最小化零双闪 & 热门软件防重图标**：修复管理员运行的 LOL 客户端/任务管理器最小化后点击程序坞唤醒，消除最小化双重动画，根治 WeGame、v2rayN、ToDesk、MuMu 模拟器、千牛等托盘唤醒异常与重复图标。
- ⚡ **异步丝滑音量滑块、快捷键剪贴板保护与桌面组件精修**：控制中心音量滑块升级后台异步平滑提交零卡顿；修复 `Win+数字键` 剪贴板干扰；启动台新增右键「移至分类」、桌面收纳筐支持贴边自动折叠、修复小组件层级与桌面新图片即时刷新，并强化音乐封面与歌词毫秒级同步。

---

## 📦 下载安装（Windows 10 1903+ / Windows 11 x64）

以下校验值仅对应上游 4.1.4 安装包。此源码修订版尚未发布安装包，请以本次实际构建结果为准。

源码包随附的 `website/` 是独立的历史站点快照。其 Windows 清单为 4.1.1，Linux 版本独立维护。发布前请在 Windows 运行 `.\package_release.ps1`，使用生成的安装包同步站点。指定 `-SkipWebsiteSync` 会保留原站点。可单独运行 `.\verify_website.ps1`，只读核对 `dist/` 安装包、站点副本、清单和更新日志。请另行确认网盘镜像已更新。

| 版本 | 文件名 | 大小 | SHA-256 |
|---|---|---|---|
| **官方旗舰安装版（推荐）** | `MacDock-Setup-4.1.4-x64.exe` | `21.81 MB` | `2ACAA087AA0EB407BDE23F032812DF8E8268EB43DCC0962E57BB5D9D293CAC9D` |

- 🌐 **官方网站高速直连**：[https://macdock-win.pages.dev/#download](https://macdock-win.pages.dev/#download)
- 📦 **GitHub Releases**：[https://github.com/wanghcongcong-lulu/MacDock/releases/latest](https://github.com/wanghcongcong-lulu/MacDock/releases/latest)
- ☁️ **夸克网盘镜像（免提取码）**：[https://pan.quark.cn/s/3068cdb57280](https://pan.quark.cn/s/3068cdb57280)
- ☁️ **百度网盘镜像（提取码 `rk5d`）**：[https://pan.baidu.com/s/1LyFKrpF9-8mihYcC0FM8Jw?pwd=rk5d](https://pan.baidu.com/s/1LyFKrpF9-8mihYcC0FM8Jw?pwd=rk5d)

---

## 🖼️ 核心界面一览

| iOS 26 液态玻璃程序坞与鱼眼放大 | 全彩后台托盘收纳与液态玻璃控制中心 |
| :---: | :---: |
| ![Hero Desktop](docs/images/hero-desktop.jpg) | ![Control Center & Tray](docs/images/control-center-tray.jpg) |

| 双形态灵动岛与右上角通知接管 | 无边框 3D 台前调度与丝滑神奇漏斗 |
| :---: | :---: |
| ![Dynamic Island](docs/images/dynamic-island-notif.jpg) | ![3D Stage Manager](docs/images/stage-manager-3d.jpg) |

---

## ⌨️ 效率快捷键（开箱默认全关零占用，可在偏好设置一键开启或自由录制）

| 预设组合键（开启后生效） | 功能 |
|---|---|
| `Ctrl + Alt + L` | 打开丝滑启动台（中英文 / 拼音首字母与全拼搜索、右键定位/卸载） |
| `Ctrl + Alt + F` | 打开 Spotlight 聚焦搜索（应用检索与实时算式计算） |
| `双击 Ctrl`（可自定义） | 呼出全盘文件搜索、智能剪贴板历史与算式计算（默认关闭，开启后懒加载建索引） |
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
  - `src/ui/`：液态玻璃 Dock（主屏+副屏）、顶部 Finder 菜单栏、控制中心、3D 台前调度、Genie 神奇漏斗、12 款桌面小组件、桌面收纳筐、启动台与聚焦搜索
  - `src/shell/`：原生任务栏管理、自宿主 `--watchdog` 防砖守护、外置 `compat_rules.json` 兼容引擎、全量托盘桥接、通知中心接管与在线更新校验
  - `tools/DynamicIsland/`：独立居中灵动岛常驻子进程源码
  - `installer/`：Apple 光学液态玻璃单文件安装/卸载程序源码
  - `website/`：官方主页与在线交互演示舞台源码

---

## 🛠️ 从源码编译

### 环境要求
- Windows 10 / 11 (x64)
- Visual Studio 2022（或 Visual Studio 2022 Build Tools，含「使用 C++ 的桌面开发」与 Windows 10/11 SDK）
- CMake 3.25+ & Ninja

### 一键编译与打包
```powershell
# 清理并编译 Release 版本（生成 dist\MacDock.exe 并自动运行全套单元测试）
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clean

# 打包官方旗舰安装包（自动执行回归单测、CFG/PE 导入表安全审计与清单哈希生成）
powershell -ExecutionPolicy Bypass -File .\package_release.ps1 -Version 4.1.4 -Clean
```

---

## 📄 开源协议与第三方声明

核心主程序基于 [MIT License](LICENSE) 开源发布；随包附带的独立子进程投屏辅助工具许可边界详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。  
如果 **MacDock** 让你的 Windows 桌面更加赏心悦目，欢迎点亮右上角的 **⭐ Star** 并分享给更多朋友！

> 开发者与版权署名：**爱运动的Cc** · 官方网站：[https://macdock-win.pages.dev](https://macdock-win.pages.dev)
