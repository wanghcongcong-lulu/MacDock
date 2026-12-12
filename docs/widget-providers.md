# MacDock 第三方小组件（基础卡片 v1）

MacDock 的小组件中心允许其他应用**不改主程序源码**提供自己的基础卡片：应用把清单与数据写成 JSON，MacDock 用内置的 `summary` / `list` 模板绘制。宿主机不执行脚本、DLL、命令或远程内容。

## 目录约定

```
%LOCALAPPDATA%\MacDock\WidgetProviders\<providerId>\
  manifest.json      提供方清单（协议版本、应用名、组件列表）
  data.json          组件数据（由你的应用自行更新，文件名可自定义）
  ...                可选的本地图片（PNG/JPG 等，WIC 可解码的格式）
```

- `<providerId>` 必须与清单里的 `providerId` 完全一致。
- `providerId` 与组件 `id` 只能包含 `A-Z a-z 0-9 . _ -`，1–64 字符，不能以 `.` 开头或结尾，不能使用 Windows 保留设备名。
- `macdock` 是内置组件保留命名空间，第三方不能使用。
- 目录名、清单或数据不合法时，该包会被跳过；其他包不受影响。

## manifest.json

```json
{
  "protocol": 1,
  "providerId": "org.example.tasks",
  "appName": "示例待办",
  "widgets": [
    {
      "id": "today",
      "name": "今日待办",
      "template": "list",
      "sizes": ["small", "medium", "large"],
      "data": "data.json"
    }
  ]
}
```

| 字段 | 说明 |
|---|---|
| `protocol` | 固定为 `1`；未知版本拒绝加载 |
| `providerId` | 必须与目录名一致 |
| `appName` | 在小组件中心展示的应用名 |
| `widgets[].id` | 组件 ID，同一提供方内唯一；放置实例用它定位 |
| `widgets[].name` | 组件显示名 |
| `widgets[].template` | `summary`（摘要）或 `list`（列表） |
| `widgets[].sizes` | 支持的尺寸：`small`（1×1）、`medium`（2×1）、`large`（2×2）；未知值会被忽略 |
| `widgets[].data` | 相对本提供方目录的数据文件路径 |

## data.json

```json
{
  "title": "今日待办",
  "subtitle": "3 项未完成",
  "value": "3",
  "caption": "更新于 09:41",
  "image": "icon.png",
  "items": [
    { "label": "写周报", "value": "10:00" },
    { "label": "回复邮件", "value": "" }
  ]
}
```

- `summary` 模板展示 `title`、大号 `value`、`subtitle`、`caption`。
- `list` 模板展示 `title` 与 `items`（每项左侧 `label`、右侧 `value`），`caption` 固定在底部。
- `image` 是相对路径；解析后必须仍位于提供方目录内。图片会显示为卡片右上角缩略图。
- 所有字段可选；缺少的字段不绘制。

## 限制

| 项目 | 上限 |
|---|---|
| 清单大小 | 64 KiB |
| 单个数据文件 | 256 KiB |
| 图片大小 | 1 MiB |
| 每个提供方的组件数 | 16 |
| 列表条目数 | 8 |
| 单段文本 | 120 字符（`value` 32 字符） |
| 相对路径长度 | 160 字符 |

超过限制的文件会被拒绝；已有有效快照时继续显示最近一次成功读取的内容，并标注「离线快照」。

## 安全与容错

- 数据路径拒绝绝对路径、盘符、UNC、`..` 段；解析后必须仍在提供方目录内。
- 路径上存在重解析点（junction/symlink）时拒绝读取，防止目录逃逸。
- 清单/数据采用「整份读取、校验后替换」：半写入或超限文件不会破坏上一次有效快照。
- 应用卸载或清单损坏时，已放置的实例保留为**可移除的缺失占位**（「组件不可用」），不会导致其他组件崩溃。
- 宿主机不执行任何包内代码，也不访问网络。

## 发现与刷新

- 打开「小组件中心」时扫描 `WidgetProviders` 下的目录，发现新包。
- 已放置的第三方卡片低频（约 5 秒）读取一次数据；文件未变化时只做轻量比较，不重绘。
- 冷启动按配置中保存的 `provider` / `type` 直接加载清单，不需要先打开图库。
- 同一提供方可以声明多个组件与不同尺寸；图库会按尺寸过滤。

## 试用示例

1. 把 `examples/widgets/org.example.tasks/` 整个目录复制到 `%LOCALAPPDATA%\MacDock\WidgetProviders\`。
2. 打开 MacDock「小组件中心」（通知中心底部「添加小组件」，或设置 → 收纳框与小组件）。
3. 搜索「示例待办」，选择尺寸并添加。
4. 修改对应目录里的 `data.json`，约 5 秒后卡片内容更新；无需重启 MacDock。

MacDock 当前提供 `summary` 与 `list` 两种基础模板。自定义代码插件、在线商店与 WidgetKit 兼容协议不在 v1 范围内。
