# 运行配置与命令行参考

本文档说明 **NekoDesktop**（`NekoMote.exe`）的便携模式路径自动发现规则、JSON 配置文件结构、全部命令行参数以及桌面/托盘操作方式。

---

## 1. 便携模式与配置文件路径优先级

`NekoMote.exe` 专为便携式单目录部署设计，启动时按以下顺序解析资源与配置路径：

1. **命令行显式参数优先**：若启动时传入 `--config`、`--state` 或 `--assets`，优先使用命令行指定路径。
2. **同级外置 `assets` 便携模式（默认推荐）**：
   - 当检测到 `NekoMote.exe` 所在目录存在同级 `assets\` 文件夹（例如 `D:\MFiles\NekoDesktop\assets`）时，自动进入**纯本地便携模式**：
     - 资源目录自动设为 `<exe所在目录>\assets`
     - 启动配置文件路径设为 `<exe所在目录>\config\win32.json`（无需预先创建，不存在时自动采用默认 Vulkan + 交互式壁纸参数）
     - 面板状态持久化文件设为 `<exe所在目录>\config\win32.panel.json`（首次切换角色、调整位置或修改设置时自动原子创建）
3. **系统用户目录回退**：当未传入参数且同级无 `assets\` 时，回退读取 `%APPDATA%\nekomote\win32.json` 与 `%APPDATA%\nekomote\win32.panel.json`；若仍未配置资源路径，则弹出中文提示框引导将 `assets` 放入同级目录。

> [!NOTE]
> **单实例防重开机制**：正常壁纸运行模式下程序持有命名互斥锁 `Local\NekoMoteWin32SingleInstance`。若壁纸已在后台运行，再次双击 `NekoMote.exe` 不会重复启动第二个进程，而是自动向已有实例发送消息展开桌面侧边控制面板。

---

## 2. 配置文件字段说明

### 2.1 面板偏好状态文件（`config/win32.panel.json`）

该文件由用户在侧边控制面板或托盘菜单中的操作自动维护，使用临时文件 + NTFS `MoveFileExW` 原子替换写入：

```json
{
  "version": 1,
  "character": "chocola/maid",
  "background": "bakery_front",
  "min_fps": 45,
  "fit": true,
  "show_fps": false,
  "background_fade_seconds": 0.4,
  "volume": 0.5,
  "mute": false,
  "lock_transform": false,
  "debug_log": false,
  "preferred_output": "\\\\.\\DISPLAY1",
  "preferred_gpu": "pci:0000:01:00.0",
  "transform_saved": true,
  "origin_x": 0.0,
  "origin_y": -120.0,
  "scale": 0.85,
  "ui_saved": true,
  "icon_x": 24.0,
  "icon_y": 24.0,
  "sidebar_x": 80.0,
  "sidebar_y": 24.0,
  "sidebar_free": false
}
```

| 字段名 | 类型 | 含义 |
| :--- | :--- | :--- |
| `version` | `int` | 配置文件版本号（固定为 `1`） |
| `character` | `string` | 当前选中角色路径（`<分组ID>/<变体ID>`） |
| `background` | `string` | 当前选中背景 ID（空字符串 `""` 表示无背景） |
| `min_fps` | `int` | 自适应帧率下限（`15 ~ 120`，默认 `45`；日常低负载时自动对齐目标屏幕物理刷新率如 `180 Hz`，拖拽外部窗口或高 GPU 负载时平滑降帧至该下限并保留视线跟随） |
| `fit` | `bool` | 切换角色时是否自动按屏幕尺寸适配缩放 |
| `show_fps` | `bool` | 是否在屏幕左上角显示实时 FPS 监测浮层 |
| `volume` / `mute` | `float` / `bool` | 语音音量（`0.0 ~ 1.0`）与静音开关 |
| `lock_transform` | `bool` | 锁定角色位置与缩放（锁定后左键拖拽与滚轮不再移动/缩放角色，目光仍跟随） |
| `debug_log` | `bool` | DeBUG 调试日志开关（默认 `false` 不产生任何日志；开启后将全部运行日志与每 5 秒性能心跳实时写入 `<exe所在目录>\logs\nekomote_YYYYMMDD_HHMMSS.log`，最多保留最近 10 份） |
| `preferred_output` | `string` | 显示壁纸的目标显示器设备名（如 `\\.\DISPLAY1`） |
| `preferred_gpu` | `string` | 指定 Vulkan 渲染显卡 PCI 选择器（如 `pci:0000:01:00.0`，空串为自动选择） |
| `origin_x`, `origin_y`, `scale` | `float` | 当前角色手动拖拽/滚轮调整后的中心偏移与缩放倍率 |
| `icon_x`, `icon_y`, `sidebar_*` | `float` / `bool` | 控制面板入口按钮与侧边栏的自定义停靠坐标 |

### 2.2 启动级配置文件（`config/win32.json`，可选）

正常便携模式下**无需**手动创建此文件；仅当需要将 `assets` 放在其他磁盘路径并固定启动方式时可使用 `--save-config` 生成：

```json
{
  "version": 1,
  "assets_dir": "E:/SharedAssets/NekoAssets",
  "model_path": "",
  "session_path": "",
  "output": "",
  "backend": "vulkan",
  "input": "interactive",
  "state_path": "D:/MFiles/NekoDesktop/config/win32.panel.json"
}
```

---

## 3. 命令行参数完整参考

```powershell
NekoMote.exe [选项]
```

| 参数 | 说明 |
| :--- | :--- |
| `--assets <DIR>` | 显式指定外置 `assets` 资源根目录 |
| `--mode <wallpaper\|mascot>` | 运行模式：默认 `wallpaper`（挂载至系统桌面图标层下方）；`mascot` 为顶层无边框透明桌宠悬浮模式（空白处鼠标穿透） |
| `--backend <vulkan\|opengl>` | 图形渲染后端：默认 `vulkan`（Vulkan 1.4 Core）；`opengl` 为 OpenGL 3.3 Core 备用后端 |
| `--gpu <pci:DDDD:BB:DD.F>` | 临时指定本次运行使用的物理显卡 PCI 地址（可通过 `--list-gpus` 查询） |
| `--output <DISPLAY>` | 临时指定目标显示器名称（如 `\\.\DISPLAY1`，可通过 `--list-outputs` 查询） |
| `--input <interactive\|passthrough>` | 输入模式：默认 `interactive`（支持触摸角色、拖拽缩放与面板控制）；`passthrough` 完全禁止点击交互 |
| `--ui-open` | 启动后立即展开侧边控制面板 |
| `--mute` | 启动时强制静音 |
| `--no-tray` | 不创建右下角任务栏系统托盘图标 |
| `--no-session-pause` | 禁用锁屏、睡眠与息屏时的会话自动暂停 |
| `--no-save` | 只读模式运行，所有面板与角色调整不写回 `panel.json` |
| `--config <FILE>` / `--state <FILE>` | 显式指定启动配置文件与面板状态文件路径（两者不可指向同一文件） |
| `--save-config` | 将本次命令行传入的路径与模式校验后保存至 `win32.json` 并退出 |
| `--frames <N>` | 诊断/基准模式：渲染指定帧数 `N` 后自动退出（自动静音且不写配置） |
| `--capture <FILE.ppm>` | 配合 `--frames <N>` 在最后一帧导出帧缓冲像素为未压缩 PPM 图像 |
| `--list-gpus` / `--list-outputs` | 在标准输出打印检测到的物理显卡或显示器列表后退出（GUI 子系统下需通过管道接收输出，例如 `.\NekoMote.exe --list-gpus \| Out-String`） |

---

## 4. 鼠标与托盘交互速查

- **桌面角色交互（未开启“锁定位置”时）**：
  - **单击角色触摸区（头/脸/身体等）**：触发对应动作与角色语音。
  - **按住左键满 300ms 后拖动**：自由平移角色位置（松开后自动保存坐标）。
  - **在角色身上滚动鼠标滚轮**：以光标为中心无级缩放角色大小。
- **控制面板拖拽**：
  - 按住左上角浮动小图标拖动可调整按钮位置；单击展开/收起侧边控制栏。
  - 按住侧边控制栏顶部标题区可将其拖离默认联动位置，成为自由浮动面板。
- **系统托盘图标（任务栏右下角）**：
  - **左键单击**：快速展开/收起桌面控制面板。
  - **右键单击**：打开原生系统菜单（支持展开面板、暂停/恢复、静音、快速切换角色/背景、切换显示屏幕与渲染显卡、适配屏幕、重置状态及退出程序）。
