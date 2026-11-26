# NekoDesktop

**NekoDesktop** 是面向 **Windows 11 + Vulkan 1.4 Core** 深度定制的原生轻量 2D 动态壁纸与桌宠引擎。项目使用纯 C++20 / C 编写，无浏览器内核、无 Qt/Electron 运行时依赖，编译产物为约 **2.75 MB** 的单文件便携式可执行程序 `NekoMote.exe`，配合外置 `assets` 资源目录即可一键运行。

---

## 核心特性

- **原生 Windows 11 桌面层无缝融合**
  - 原生兼容 **Windows 11 24H2 / 26H2+** 新版分层 `Progman`（`WS_EX_NOREDIRECTIONBITMAP`）架构，同时向下兼容传统 `WorkerW` 桌面层级。
  - **零干扰桌面交互**：采用 `96×96`（`Alpha = 1/255`）动态透明输入拦截窗口，平时完全隐藏零系统调用开销，鼠标框选空白桌面、双击桌面图标丝滑无阻；仅当光标悬停于角色或控制面板时通过纯内存窗口几何遍历显现拦截层，彻底杜绝拖拽角色时连带框选桌面图标或触发跨进程 `WM_NCHITTEST` 阻塞。
  - **零唤醒风暴全局目光跟随**：按目标帧率节奏同步采样一次全局光标坐标，屏蔽 `QS_MOUSEMOVE` 提前唤醒帧定时器，即使使用 1000Hz–8000Hz 电竞鼠标快速滑动，依然零内核抢占平滑跟随视线。
  - **跨进程防死锁与桌面崩溃自愈**：系统托盘通信运行于独立后台线程（`TrayIconWorker`），挂载桌面后自动解绑跨进程 `AttachThreadInput`，彻底杜绝 `explorer.exe` 同步消息死锁；当资源管理器重启时，自动等待 `SHELLDLL_DefView` 就绪并毫秒级无损重新挂载 DirectComposition 视觉树恢复壁纸。
- **Vulkan 1.4 Core + DirectComposition 现代渲染与呈现管线**
  - 全面采用 **Dynamic Rendering**（无 `VkRenderPass`/`VkFramebuffer`）、**Push Descriptors**（零描述符池分配）与 **Synchronization2**（`vkCmdPipelineBarrier2` / `vkQueueSubmit2`），SPIR-V 1.6 着色器编译期嵌入二进制。
  - **WDDM 硬件跨卡翻转呈现（`DCompVkPresenter`）**：通过 `VK_KHR_external_memory_win32` 与共享硬件时间轴围栏直通 `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `DirectComposition`（配合 `WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT` 零 GDI 重定向窗口），在混合显卡笔记本上直接启用 WDDM 硬件跨适配器扫描输出（CASO），根治独显滑动鼠标卡顿。
- **极致低占用与智能遮挡暂停**
  - **全屏/最大化应用自动暂停**：基于低频系统级 `SetWinEventHook` + `DWMWA_CLOAKED` + `SHQueryUserNotificationState` 监测目标屏幕遮挡，全屏游戏或最大化窗口遮挡桌面时自动降至 **0 GPU / 0 CPU** 暂停渲染并切入 Windows 11 `EcoQoS` 能效模式，任务栏托盘菜单等系统局部弹层不误停；最小化或 `Win+D` 回到桌面瞬间零延迟恢复。
  - **高刷新率（120Hz / 180Hz）稳帧锁相与亚帧插值**：针对 Windows 11 对非前台壁纸进程默认启用 `PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION` 导致 `> 60 FPS` 被合并至 `64 Hz` 的系统限制，活跃渲染时显式解除时钟节流并结合 E-mote 余数保相算法、末尾 `350 µs` 精确锁相与 DXGI `SetMaximumFrameLatency(1)` 稳定锁帧；`> 60 FPS` 模式下自动启用 60Hz 作者帧亚帧顶点插值，零额外网格变形开销呈现真高刷丝滑动作。
  - **按需内存语音解码与实时音频保护**：角色语音库常驻保留压缩态内存 FLAC 字节流与预计算口型 RMS，由注册了 Windows MMCSS（`Pro Audio`）实时优先级的原生 `WASAPI` 事件驱动线程在播放时零磁盘 I/O 按需解码、播完即释，降低约 `45–60 MB` 常驻内存并杜绝音频破音卡顿。
- **内置纯中文交互面板与系统托盘**
  - 顶层固定收敛为「角色选择 / 背景选择 / 设置」紧凑抽屉，内部按作品或模型大类（如 `nekopara` 及自制模型大类）二级折叠，支持跨大类混搭角色与背景、平滑跨角色淡入淡出、静态与分时段动态背景切换、音量与静音调节、位置锁定、自适应最低帧率滑块（`15~120 FPS`）、帧率监测浮层、**多显示器实时切换**、**多显卡（核显/独显）实时热切换**、按需 DeBUG 日志采集及一键优雅退出。
  - 原生支持 `VK_FORMAT_BC7_UNORM_BLOCK` 硬件块压缩纹理（`.bc7` 与 `.png` 双格式兼容），采用「主程序 `v<主>.<次>.<修订>` 对应外置资源包 `v<主>.<次>.x`（如 `v0.9.3` / `v0.9.55` 通用 `v0.9.x` 资源包）」规范化版本校验，兼顾日常程序热修复免动资源与跨代资源防呆保护。

---

## 运行目录结构（双私有仓库：代码库 + 外置资源库）

> [!IMPORTANT]
> 本代码仓库**不包含** `assets` 资源文件夹（已在 `.gitignore` 中排除）。`assets` 资源目录托管于**独立的 GitHub 私有仓库**，部署时直接克隆至 `NekoMote.exe` 同级的 `assets` 目录即可自动识别，实现代码与大体积素材解耦维护。

标准部署目录（例如 `D:\MFiles\NekoDesktop`）结构如下：

```text
NekoDesktop/
├── NekoMote.exe              # 编译产出的单文件主程序（双击一键启动，无黑框）
├── assets/                   # 外置资源目录（独立 Git 私有仓库，支持直接 git pull / git push 更新资源）
│   ├── characters/           # 角色模型 (.nkm)、会话配置 (.nks.json) 与语音 (.flac)
│   ├── backgrounds/          # 静态背景 (.png) 与分时段动态背景 (dynamic/)
│   └── icons/                # 浮动控制按钮与托盘图标 (toggle.png)
└── config/                   # 首次保存设置时自动生成的本地便携配置目录
    ├── win32.json            # 启动级宿主配置（可选）
    └── win32.panel.json      # 面板偏好持久化（当前角色、背景、位置缩放、音量、屏幕、显卡等）
```

详细资源包规范、独立资源库克隆同步与新增角色/背景流程请参阅 **[外置资源目录与更新指南](docs/assets-guide.md)**。

---

## 快速编译与更新部署

环境要求：Windows 11 x64、MinGW-w64（GCC 13+）、Vulkan SDK（1.4+）、CMake（3.25+）。完整环境搭建步骤见 **[编译构建与打包指南](docs/building.md)**。

在仓库根目录下打开 PowerShell，执行以下命令即可一键编译本机 AVX2 + LTO 优化且自动剥离符号表的 `NekoMote.exe`：

```powershell
# 1. 配置本机优化发布预设（首次执行会自动拉取固定的第三方源码依赖）
cmake --preset win32-release

# 2. 多线程编译（直接产出 build/win32-release/bin/NekoMote.exe）
cmake --build --preset win32-release

# 3. 覆盖更新至本地运行目录（更新前请先在控件或托盘菜单退出正在运行的 NekoDesktop）
Copy-Item .\build\win32-release\bin\NekoMote.exe D:\MFiles\NekoDesktop\NekoMote.exe -Force
```

若需编译可在其他现代 Windows 11 电脑上直接运行的通用版本，将预设名替换为 `win32-portable` 即可。

---

## GitHub 私有仓库推送与日常更新速查

### 首次上传至 GitHub 私有仓库

1. 在 GitHub 网页端新建一个空的 **Private（私有）** 仓库（不要勾选初始化 `README` 或 `.gitignore`）。
2. 在本仓库根目录执行：

```powershell
git remote add origin https://github.com/<你的用户名>/<私有仓库名>.git
git branch -M main
git push -u origin main
```

### 后续修改代码并同步更新

```powershell
# 查看修改状态
git status

# 暂存并提交（遵循中文 Commit 规范）
git add -A
git commit -m "feat: 描述本次新增功能或优化内容"

# 推送至 GitHub 私有仓库备份
git push
```

---

## 文档导航

| 文档 | 内容说明 |
| :--- | :--- |
| [docs/README.md](docs/README.md) | 文档总目录与按场景阅读指引 |
| [docs/building.md](docs/building.md) | 工具链配置、CMake 预设详解、开发测试与打包部署流程 |
| [docs/assets-guide.md](docs/assets-guide.md) | 外置 `assets/` 目录结构、元数据格式、更新资源与离线转换工具手册 |
| [docs/architecture.md](docs/architecture.md) | 系统分层架构、Win32 桌面层交互、防死锁自愈机制与 Vulkan 1.4 管线设计 |
| [docs/configuration.md](docs/configuration.md) | 便携模式配置优先级、`win32.panel.json` 字段说明与命令行参数完整参考 |
| [docs/abi-contract.md](docs/abi-contract.md) | 核心引擎与桌面宿主之间的 `nekomote` C ABI 边界契约与生命周期规范 |
| [CHANGELOG.md](CHANGELOG.md) | 版本演进历史与核心定制优化记录 |

---

## 许可说明

本项目代码基于 [LICENSE](LICENSE) 许可证保留供个人定制维护使用；外置 `assets` 角色与背景素材版权归各自原作者与发行方所有，请勿公开分发受版权保护的资源文件。
