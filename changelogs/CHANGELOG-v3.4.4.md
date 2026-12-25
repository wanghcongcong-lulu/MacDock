# MacDock v3.4.4 更新日志（2026-11-26）

> **开发者与软件署名**：爱运动的Cc  
> **官方主页与唯一更新源**：https://macdock-win.pages.dev

## macOS 原生液态玻璃 UI 升级（参考 EasyUI / Uiverse 组件规范）
- **程序坞悬浮气泡 Tooltip 升级**（[DockTooltip.cpp](src/dock/DockTooltip.cpp)）：在原有带小三角磨砂气泡基础上新增顶部曲面镜面高光与 45° 对角线菲涅耳折射亮边，消除硬线条感。
- **控制中心视觉与触感重塑**（[ControlCenterWindow.cpp](src/ui/ControlCenterWindow.cpp)）：
  - 亮度与声音胶囊滑块增加柔和渐层高光填充与圆钮底层投影；
  - 所有信息卡片统一升级 45° 对角线折射光边；
  - 底部 4 枚控制圆球按钮接入 `LiquidGlass::DrawGlassOrb` 立体玻璃球与悬停高亮。
- **偏好设置窗控件升级**（[SettingsWindow.cpp](src/ui/SettingsWindow.cpp)）：
  - 开关控件全面升级为 `LiquidGlass::DrawGlassSwitch`（内置顶部高光、悬停微光与白钮投影）；
  - 侧边栏导航标签接入液态玻璃胶囊渲染，设置滑块增加悬停光晕与软阴影，鼠标悬停控件时所在玻璃卡片同步微亮描边。
- **240Hz 独立灵动岛展开媒体卡片精修**（[tools/DynamicIsland/main.cpp](tools/DynamicIsland/main.cpp)）：在展开面板内新增 Uiverse 磨砂内层卡片基底与实时播放进度微条。
