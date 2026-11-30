# NekoDesktop

**NekoDesktop** 是面向 **Windows 11 + Vulkan 1.4 Core + DirectComposition** 现代硬件平台构建的原生轻量 2D 动态壁纸与桌宠引擎。项目使用纯 C++20 / C 编写，无浏览器内核、无 Electron/Qt 运行时依赖，编译产物为单文件便携式可执行程序 **`NekoDesktop.exe`**，配合外置 `assets` 资源目录即可双击一键运行。

- **主程序开源仓库**：https://github.com/mitangest/NekoDesktop.git
- **外置 `assets` 资源仓库**：https://github.com/mitangest/NekoDesktop-Assets.git

---

## 项目背景与致谢

本项目借鉴了 **[Chocola-X (Chocola)](https://github.com/Chocola-X)** 的开源项目 **[NekoMote](https://github.com/Chocola-X/NekoMote.git)** 的思路。原作者在 Linux 发行版上实现了轻量化动态桌面，并且对老旧设备十分友好。

我本人是一名大学生，主要学习与从事**嵌入式和通信**方向，日常使用的很多专业软件只支持 Windows 平台；加之希望充分利用现代 Windows 11 新设备的图形与显示硬件能力（Vulkan 1.4 Core、DirectComposition 多层翻转合成、高刷新率屏幕、混合显卡直通与硬件 `BC7` 纹理压缩），因此开发了这个**仅支持现代新设备**的 Windows 原生项目。目前本项目在底层渲染管线、桌面合成架构与资源格式上已完全偏离原项目路线独立演进。

在此衷心感谢原作者 **[Chocola-X (Chocola)](https://github.com/Chocola-X)** 提供的宝贵思路！如果你的主力环境是 Linux 发行版，或者希望在老旧设备上运行动态桌面，推荐前往支持原项目 [Chocola-X/NekoMote](https://github.com/Chocola-X/NekoMote.git)。

---

## 系统与硬件要求（仅支持新设备）

本项目针对现代硬件架构激进优化，**不支持老旧设备或旧版系统**：

| 组件 | 最低要求 | 说明 |
| :--- | :--- | :--- |
| **操作系统** | **Windows 11 x64**（推荐 24H2 / 26H2+） | 依赖新版分层 `Progman`（`WS_EX_NOREDIRECTIONBITMAP`）、DirectComposition 视觉树与 `EcoQoS` 电源管理 |
| **处理器 (CPU)** | 支持 **`x86-64-v3`（`AVX2` + `FMA`）** 的现代 x64 处理器 | 便携版默认启用 `-march=x86-64-v3`（Intel 第 4 代酷睿 Haswell / AMD 锐龙 Zen 及更新架构） |
| **显卡 (GPU)** | 支持 **Vulkan 1.4 Core** 与 **`BC7` 硬件块压缩纹理** | 需安装支持 Vulkan 1.4 的现代核显/独显驱动（原生适配核显+独显混合输出笔记本与 120Hz/180Hz+ 高刷屏） |

---

## 核心特性

- **原生 Windows 11 桌面层无缝融合**
  - 原生适配 **Windows 11 24H2 / 26H2+** 分层 `Progman` 架构（兼容传统 `WorkerW`），将 DirectComposition 硬件翻转视觉树精确挂载于桌面图标层（`SHELLDLL_DefView`）下方、系统壁纸层上方。
  - **零干扰桌面交互（`InputShieldWorker`）**：独立线程驱动零 GDI 重定向的 DirectComposition `1/255` Alpha 输入拦截窗。光标位于空白桌面时完全驻留屏外，框选桌面、双击图标 100% 原生直达；仅当光标悬停于角色或面板时无感拦截，杜绝拖拽角色时连带框选桌面图标或阻塞渲染主线程。
  - **高回报率鼠标零唤醒风暴**：按目标帧节拍同步采样全局光标位置驱动视线跟随，不挂载全局钩子或 `WM_INPUT`，使用 1000Hz–8000Hz 鼠标滑动依然零内核抢占。
  - **跨进程防死锁与资源管理器崩溃自愈**：托盘通信运行于独立后台线程（`TrayIconWorker`），挂载桌面后立即解绑 `AttachThreadInput`；当 `explorer.exe` 重启时自动探测新桌面就绪并毫秒级无损恢复壁纸。
- **Vulkan 1.4 Core + DirectComposition 多层增量呈现（`DCompVkPresenter`）**
  - 纯 **Vulkan 1.4 Core** 管线：全面采用 `Dynamic Rendering`、`Push Descriptors` 与 `Synchronization2`，编译期内置 SPIR-V 1.6 着色器。
  - **5 层 DirectComposition 异步跨卡合成**：通过 `VK_KHR_external_memory_win32` 与双单向硬件时间轴围栏连接 Vulkan 与 D3D11/DXGI 翻转交换链，将静态背景（稳态 `0 FPS`）、双档角色增量脏区层与 3 个独立紧贴 UI 控件层分离合成，在混合显卡笔记本上彻底消除全屏透明过绘制与跨卡拷贝卡顿。
  - **硬件 `BC7` 块压缩纹理（`.bc7`）**：支持 `VK_FORMAT_BC7_UNORM_BLOCK` 硬件直传采样（向下兼容 `.png`），大幅降低 81% 以上的 GPU 显存与采样带宽占用。
- **高刷丝滑插值与极致低功耗**
  - **120Hz / 180Hz+ 亚帧插值与负载自适应帧率**：自动对齐显示器物理刷新率并对 60Hz 关键帧执行零变形开销的亚帧顶点插值；检测到系统 GPU 高负载或拖拽外部窗口时平滑降帧至用户设定的最低帧率（默认 `45 FPS`）。
  - **全屏遮挡零占用暂停**：全屏游戏或最大化窗口遮挡目标显示器时，自动暂停动画推进、GPU 渲染与音频流（**0 GPU / 0 CPU**），并切入 Windows 11 `EcoQoS` 能效模式；切回桌面瞬间零延迟恢复。
  - **按需内存 FLAC 解码**：常驻仅保留压缩态 FLAC 字节流与预计算口型同步 RMS 包络，触发语音时由 `WASAPI` + `MMCSS (Pro Audio)` 实时线程在内存中按需解码、播完即释。
- **内置纯中文交互面板与系统托盘**
  - 支持按作品/模型大类（如 `nekopara` 及自制模型分类）折叠管理角色与背景、分时段动态壁纸自动切换、音量与静音调节、角色位置缩放锁定、多显示器与多显卡实时热切换、按需 DeBUG 日志采集及一键退出。

---

## 快速开始

### 1. 部署运行目录（主程序 + 外置资源仓库）

本代码仓库仅包含引擎源码，运行所需的角色与背景素材托管于独立的外置资源仓库 **[NekoDesktop-Assets](https://github.com/mitangest/NekoDesktop-Assets.git)**。

将编译产出的（或 Release 发布的）`NekoDesktop.exe` 放入任意目录，并将资源仓库克隆为同级的 `assets` 文件夹即可自动进入便携模式：

```powershell
mkdir NekoDesktop
cd NekoDesktop

# 克隆配套外置资源仓库到同级 assets 目录
git clone --depth 1 https://github.com/mitangest/NekoDesktop-Assets.git assets
```

标准便携运行目录结构如下：

```text
NekoDesktop/
├── NekoDesktop.exe           # 单文件便携主程序（双击一键启动，无控制台黑框）
├── assets/                   # 外置资源仓库 (NekoDesktop-Assets)
│   ├── names.json            # 统一中文名称、动态壁纸切换时间表与版本校验 (v0.10.x)
│   ├── characters/           # 按大类/角色组织的 .nkm 模型、.bc7 图集与 .flac 语音
│   ├── backgrounds/          # 静态背景与分时段动态背景 (dynamic/)
│   └── icons/                # 浮动开关按钮与系统托盘图标 (toggle.png)
└── config/                   # 首次调整设置后自动生成的本地配置目录
    └── win32.panel.json      # 面板状态持久化（角色、背景、位置缩放、音量、屏幕、显卡等）
```

> [!NOTE]
> **主程序与外置 `assets` 版本映射规则**：
> 主程序采用 `v<主版本>.<次版本>.<修订号>`（当前为 **`v0.10.1`**），外置资源包采用 `v<主版本>.<次版本>.x`（当前为 **`v0.10.x`**）。前两段相同的任意修订版主程序（例如 `v0.10.0`、`v0.10.1`、`v0.10.99`）均可直接共用同一套 `v0.10.x` 资源包；跨次版本升级资源结构时启动会自动校验提示。

### 2. 从源码编译

编译环境需准备：Windows 11 x64、MinGW-w64（GCC 13+，支持 C++20）、LunarG Vulkan SDK（1.4+）、CMake（3.25+）以及 Python 3.10+（`pip install jinja2 markupsafe`）。详细环境配置请参阅 **[编译构建与打包指南](docs/building.md)**。

```powershell
# 克隆主程序仓库
git clone https://github.com/mitangest/NekoDesktop.git
cd NekoDesktop

# 方式 A：构建跨机器通用便携发布版（x86-64-v3 AVX2 + LTO + 离线资源工具集）
cmake --preset win32-portable
cmake --build --preset win32-portable
# 产物位于 build/win32-portable/bin/NekoDesktop.exe

# 方式 B：构建针对当前电脑 CPU 微架构优化的纯净单文件版（仅编译 NekoDesktop.exe）
cmake --preset win32-release
cmake --build --preset win32-release
# 产物位于 build/win32-release/bin/NekoDesktop.exe
```

---

## 代码框架与目录结构

项目遵循严格的单向分层架构，核心引擎与平台窗口系统通过纯 C ABI 解耦（内部引擎命名空间保留 `nekomote` 以维持底层模块与测试契约稳定）：

```text
NekoDesktop/
├── include/nekomote/         # 公共头文件与纯 C ABI 边界契约 (abi.h)
├── src/                      # 核心引擎分层实现
│   ├── model/                # 基础场景图、网格与动画曲线数据结构
│   ├── runtime/              # E-mote 贝塞尔变形、弹簧/摆动物理与时间轴混合器
│   ├── asset_io/             # .nkm 容器读取、BC7/PNG 纹理解析、内存 FLAC 解码与离线导入库
│   ├── application/          # 资源目录扫描 (AssetCatalog)、壁纸控制器与原子配置持久化
│   ├── ui/                   # DirectWrite 字库光栅化、自绘圆角抽屉控制面板与 FPS 浮层
│   ├── audio/                # 原生 WASAPI + MMCSS Pro Audio 音频输出与实时口型包络
│   ├── render_vk/            # Vulkan 1.4 Core 模型与分层 UI 渲染后端（内置 SPIR-V 1.6）
│   ├── render_gl/            # OpenGL 3.3 Core 备用与参考对比渲染后端
│   ├── host_gpu/             # SetupAPI / DXGI 显卡枚举与 WDDM LUID 匹配
│   ├── host_session/         # Windows 锁屏、睡眠与显示器电源状态监听
│   ├── host_vulkan/          # 通用 Vulkan 1.4 实例/设备引导辅助层
│   └── abi/                  # 封装 WallpaperInstance 生命周期与亚帧插值器的 C ABI 实现
├── adapters/
│   └── win32/                # Windows 11 原生壁纸宿主与 DCompVkPresenter 合成器 -> 产出 NekoDesktop.exe
├── tools/                    # 离线模型导入 (nekomote_import)、BC7 转换与运行时审计工具集
├── apps/                     # 开发调试用独立窗口播放器 (player) 与预览器 (preview)
├── tests/                    # Catch2 单元测试、C ABI 边界测试与 Vulkan/OpenGL 渲染一致性测试
├── cmake/                    # 第三方静态依赖版本锁定管理 (Dependencies.cmake)
└── docs/                     # 架构设计、构建部署、资源制作与命令行完整技术文档
```

---

## 文档导航

| 文档 | 内容说明 |
| :--- | :--- |
| [docs/README.md](docs/README.md) | 文档总目录与按场景查阅指引 |
| [docs/building.md](docs/building.md) | 工具链配置、CMake 预设详解、自动化测试与打包部署流程 |
| [docs/assets-guide.md](docs/assets-guide.md) | 外置 `assets` 目录规范、`names.json` 配置与自定义模型导入手册 |
| [docs/configuration.md](docs/configuration.md) | 便携模式路径规则、配置文件字段说明、CLI 参数表与托盘操作速查 |
| [docs/architecture.md](docs/architecture.md) | 模块分层架构、Win11 桌面挂载、防死锁自愈与 Vulkan 1.4 + DComp 设计 |
| [docs/abi-contract.md](docs/abi-contract.md) | 核心引擎与宿主之间的 C ABI（`v0.10.1`）边界契约与线程规范 |
| [tools/README.md](tools/README.md) | 离线资源导入、BC7 纹理压缩与诊断探针工具说明 |
| [CHANGELOG.md](CHANGELOG.md) | 版本演进历史与架构优化记录 |

---

## 开源许可与版权说明

- **引擎源码**：本项目继承自上游并遵循 **[GNU Affero General Public License v3.0 (AGPL-3.0)](LICENSE)** 开源许可证发布。
- **外置资源**：外置资源仓库中的官方游戏角色立绘、网格模型、背景图像与角色语音版权均归各自原作品权利人与发行方所有，仅供个人学习与研究交流，请勿用于任何商业用途。
