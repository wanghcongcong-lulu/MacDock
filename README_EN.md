<div align="center">

<img src="website/assets/v4-hero-studio.jpg" alt="MacDock v4.3.1 Banner" width="100%" />

# MacDock v4.3.1 — Native C++20 Liquid Glass macOS Desktop Suite for Windows

**Zero Electron · Zero WebView · Native Win32/D3D11/D2D1 · Static CRT (`/MT` + `/guard:cf`) · 60–240 Hz Physical Springs**

[![Version](https://img.shields.io/badge/Release-v4.3.1-0A84FF?style=for-the-badge)](https://github.com/wanghcongcong-lulu/MacDock/releases/latest)
[![Stars](https://img.shields.io/github/stars/wanghcongcong-lulu/MacDock?style=for-the-badge&color=FF9F0A)](https://github.com/wanghcongcong-lulu/MacDock/stargazers)
[![OS](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-5E5CE6?style=for-the-badge)](https://macdock-win.pages.dev)
[![License](https://img.shields.io/badge/License-MIT-BF5AF2?style=for-the-badge)](LICENSE)

[🌐 Official Website & Promo](https://macdock-win.pages.dev) · [⬇️ GitHub Releases](https://github.com/wanghcongcong-lulu/MacDock/releases/latest) · [📋 v4.3.1 Changelog](changelogs/CHANGELOG-v4.3.1.md) · [简体中文](README.md)

> Created & maintained by **爱运动的Cc**

</div>

---

## ✨ What is MacDock?

Most desktop dock utilities for Windows are bloated Electron/WebView wrappers consuming hundreds of megabytes of RAM, causing micro-stutters in games, or patching risky system files.

**MacDock v4.3.1** is written from the ground up in **pure native C++20** targeting **Win32, Direct3D 11, Direct2D 1.1, DirectWrite, and Windows.UI.Composition** with a static CRT (`/MT` + `/guard:cf`). It has zero external runtime dependencies, adapts natively to **60–240 Hz** displays, protects laptop dGPU `D3` sleep states, includes a self-hosted `--watchdog` anti-brick guard, and restores your Windows desktop **100% cleanly** upon exit.

---

## 🚀 Highlights in v4.3.1

- **Dock Looks, Live Divider Resize & Undo Unpin**: Switch between *Dawn*, *Night*, and *Focus* dock looks with instant undo; drag the main Dock divider to resize (`32–76 DIP`, double-click to reset to `48`); right-click within 6 seconds to restore an accidentally unpinned item with its original order, launch arguments, and custom icon.
- **Settings Instant Search & Keyboard Navigation**: Press `Ctrl+F` inside Preferences to jump directly to taskbar, mail, mirror, changelog, or any setting; navigate with arrow keys, `Enter`, `Alt+Left/Right`, and `Ctrl+Tab`.
- **Spotlight & Quick Search Upgrades**: Full unit/currency/temperature conversion (`36 km/h to m/s`, `32℉ 转 ℃`, `1 GiB = MB`), executable commands (`音量 30%`, `专注 15 分钟`), launch-argument-aware duplicate disambiguation, full-width alphanumeric search, and safer clipboard auto-paste verification.
- **Dynamic Island Focus Timer & 16-Item File Shelf**: Custom `1–180 min` focus timer with millisecond precision, pause/resume/+1 min/reset, plus an ordered 16-item file shelf with atomic state preservation.
- **Multi-Monitor Mixed-DPI & Tray/Installer Reliability**: Clean work-area handoff across mixed-DPI displays, fixed Microsoft Pinyin pre-edit rendering, verified tray wake/exit flows, and zero default global hotkeys or low-level hooks out of the box.

---

## 📦 Download (Windows 10 1903+ / Windows 11 x64)

| Edition | File | Size | SHA-256 |
|---|---|---|---|
| **Official Windows Installer (Recommended)** | `MacDock-Setup-4.3.1-x64.exe` | `22.08 MB` | `A2E9F495F7517371A8CCBD2A3B89CEDA46321E3EA0A6D3370BC5B7AF9940A2FF` |

- 🌐 **Official Fast Mirror**: [https://macdock-win.pages.dev/#download](https://macdock-win.pages.dev/#download)
- 📦 **GitHub Releases**: [https://github.com/wanghcongcong-lulu/MacDock/releases/latest](https://github.com/wanghcongcong-lulu/MacDock/releases/latest)
- ☁️ **Quark Cloud Mirror**: [https://pan.quark.cn/s/0ad379d5001c](https://pan.quark.cn/s/0ad379d5001c)
- ☁️ **Baidu Netdisk Mirror (Code `6yhe`)**: [https://pan.baidu.com/s/1L8-0u0ly9YJyd0B-lbi1iA?pwd=6yhe](https://pan.baidu.com/s/1L8-0u0ly9YJyd0B-lbi1iA?pwd=6yhe)

---

## 🖼️ Showcase

| Liquid Glass Dock & Fisheye Magnification | Full-Color Collapsible Tray & Liquid Glass Control Center |
| :---: | :---: |
| ![Hero Desktop](docs/images/hero-desktop.jpg) | ![Control Center & Tray](docs/images/control-center-tray.jpg) |

| Dual-Form Dynamic Island & Top-Right Notifications | Borderless 3D Stage Manager & Smooth Genie Minimize |
| :---: | :---: |
| ![Dynamic Island](docs/images/dynamic-island-notif.jpg) | ![3D Stage Manager](docs/images/stage-manager-3d.jpg) |

---

## ⚡ Architecture & Performance

![Native C++20 Specs](docs/images/native-cpp-specs.jpg)

- **Stack**: `C++20` · `Win32` · `Direct3D 11` · `Direct2D 1.1` · `DirectWrite` · `Windows.UI.Composition` · Static CRT (`/MT` + `/guard:cf`)
- **Zero external runtime DLLs** — runs immediately on stock Windows 10 (1903+) and Windows 11 x64.

---

## 🛠️ Building from Source

Requirements: Windows 10/11 x64, Visual Studio 2022 (or Build Tools with Desktop C++ & Windows SDK), CMake 3.25+, Ninja.

```powershell
# Clean Release build + full unit test suite -> dist\MacDock.exe
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clean

# Build official installer + CFG/PE security audit -> dist\
python -I -B tools/verify_release.py --source .
```

---

## 📄 License & Third-Party Notices

Core application released under the [MIT License](LICENSE); bundled standalone mirror helper tool licenses are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Copyright © 2026 **爱运动的Cc**.
