# 编译构建与打包部署指南

本文档说明如何在 Windows 11 上从零配置 **NekoDesktop** 编译环境、使用 `CMakePresets.json` 构建不同目标版本、运行自动化测试套件，以及将编译产物 `NekoDesktop.exe` 部署到运行目录。

---

## 1. 开发环境与工具链要求

| 组件 | 最低版本要求 | 用途说明 |
| :--- | :--- | :--- |
| **操作系统** | Windows 11 x64（推荐 24H2 / 26H2+） | 原生支持新版分层 `Progman`、DirectComposition、`EcoQoS` 与高精度等待定时器 |
| **C/C++ 编译器** | MinGW-w64 GCC 13+（支持 C++20，推荐 GCC 14–16） | 编译引擎核心并全静态链接 `libstdc++` / `libgcc` / 线程库 |
| **CMake** | 3.25 或更高版本 | 解析 `CMakePresets.json`（v6）并驱动 `FetchContent` 依赖构建 |
| **Vulkan SDK** | LunarG Vulkan SDK **1.4.x**（如 `1.4.363.1`） | 提供 Vulkan 1.4 头文件、`vulkan-1` 导入库、`glslangValidator`（编译 SPIR-V 1.6 着色器）及验证层 |
| **Python 3** | Python 3.10+（需安装 `jinja2` 与 `markupsafe`） | 构建期供 `glad 2.0.8` 生成可重现的 OpenGL 3.3 加载器源码 |
| **Git** | Git 2.30+ | 首次 CMake 配置时按锁定 Tag/Commit 拉取第三方静态源码依赖 |

### 初始化环境变量与 Python 依赖

安装好 MinGW-w64、CMake、Vulkan SDK 与 Python 后：

1. 安装 `glad` 代码生成所需的 Python 模板库：
   ```powershell
   pip install jinja2 markupsafe
   ```
2. 确保系统环境变量包含 `VULKAN_SDK`，且 `g++.exe`、`mingw32-make.exe`、`cmake.exe`、`glslangValidator.exe`、`python.exe` 均在 `PATH` 中（可在 PowerShell 会话中设置）：
   ```powershell
   $env:VULKAN_SDK = "C:\VulkanSDK\1.4.363.1"
   $env:Path = "C:\mingw64\bin;$env:VULKAN_SDK\Bin;C:\Program Files\CMake\bin;$env:Path"
   ```

> [!NOTE]
> 首次执行 `cmake --preset ...` 时需保持网络畅通，CMake `FetchContent` 会自动从 GitHub 拉取锁定版本的源码依赖（`nlohmann/json v3.11.3`、`fast_float v6.1.6`、`stb`、`zlib v1.3.1`、`libpng v1.6.43`、`libFLAC 1.4.3`、`bc7enc`、`glad v2.0.8`；开启测试时额外拉取 `Catch2 v3.5.3` 与 `GLFW 3.4`）并缓存于 `build/<preset>/_deps/`，后续增量编译无需联网。

---

## 2. CMake 构建预设详解

仓库根目录的 `CMakePresets.json` 提供了三套开箱即用的 Windows 预设：

| 预设名称 | 构建类型 | 适用场景 | 关键特性与产出物 |
| :--- | :--- | :--- | :--- |
| **`win32-release`** | `Release` | **本机原生极速发布版** | 开启宿主机微架构指令集优化（`NEKOMOTE_NATIVE_CPU=ON`：`-march=native -mno-avx512f -mtune=native`）、全程序跨模块 LTO（`CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON`）与自动符号表剥离（`-s`），仅编译纯净单文件主程序 `build/win32-release/bin/NekoDesktop.exe` |
| **`win32-portable`** | `Release` | **跨现代电脑通用发布版 + 离线工具集（公开分发推荐）** | 开启现代 x64 通用指令集（`NEKOMOTE_PORTABLE_AVX2=ON`：`-march=x86-64-v3`，支持 Intel Haswell / AMD Zen 及更新处理器）、全程序 LTO、自动剥离符号表，同时编译 `NekoDesktop.exe` 及全部离线资源导入与转换工具 |
| **`win32-dev`** | `Debug` | **功能开发、调试与回归测试** | 开启严格 `-Werror` 编译检查，完整构建 `NekoDesktop.exe`、独立窗口播放器 `nekomote_player.exe`、预览器 `nekomote_preview.exe`、离线工具集及全部单元测试与 Vulkan/OpenGL 渲染一致性测试 |

> [!TIP]
> 为什么本机 GCC 优化要额外加 `-mno-avx512f -Wa,-muse-unaligned-vector-move`？
> Windows x64 SEH ABI 仅保证线程栈帧按 16 字节对齐，而 MinGW GCC 在开启 AVX-512 时可能生成 32/64 字节对齐栈访问指令（`vmovdqa`）导致运行时 `0xC0000005` 异常。`CMakeLists.txt` 已内置该防护参数，请勿移除，也不要开启会破坏网格坐标确定性精度的 `-ffast-math`。

---

## 3. 编译命令速查

### 构建跨设备通用版与离线资源工具（`win32-portable`）

```powershell
cmake --preset win32-portable
cmake --build --preset win32-portable
```

除 `build\win32-portable\bin\NekoDesktop.exe` 外，还会生成 `nekomote_import.exe`、`nekomote_bc7_convert.exe`、`nekomote_model_convert.exe`、`nekomote_audio_convert.exe`、`nekomote_png_recompress.exe` 等离线资源工具。

### 构建本机极速单文件发布版（`win32-release`）

```powershell
cmake --preset win32-release
cmake --build --preset win32-release
```

编译完成后，单文件可执行程序位于：`build\win32-release\bin\NekoDesktop.exe`。

### 构建开发版并运行全量测试套件（`win32-dev`）

```powershell
cmake --preset win32-dev
cmake --build --preset win32-dev

# 运行 CTest 注册的全部单元、ABI 边界、音频、OpenGL 与 Vulkan 测试
ctest --preset win32-dev
```

在修改 Vulkan 渲染器或跨角色切换逻辑后，建议显式开启 **Khronos Vulkan 验证层 + 同步验证（Sync Validation）** 单独执行 GPU 测试：

```powershell
$env:NEKOMOTE_VK_VALIDATION = "1"
$env:VK_LAYER_VALIDATE_SYNC = "1"
.\build\win32-dev\bin\nekomote_vk_tests.exe
```

---

## 4. 部署与更新运行目录

`NekoDesktop.exe` 为全静态链接单文件程序（仅依赖 Windows 系统自带组件与显卡驱动安装的 `vulkan-1.dll`，无需附带任何 MinGW 运行时 DLL）。

### 首次部署到新目录

1. 新建部署文件夹（例如 `D:\Apps\NekoDesktop`），将编译产出的 `NekoDesktop.exe` 复制进去。
2. 将外置资源仓库克隆到同级的 `assets` 目录：
   ```powershell
   git clone --depth 1 https://github.com/mitangest/NekoDesktop-Assets.git D:\Apps\NekoDesktop\assets
   ```
3. 双击 `NekoDesktop.exe` 即可一键启动动态壁纸（首次调整设置后会自动生成 `config\win32.panel.json`）。

### 日常重新编译后的热更新步骤

1. 在桌面侧边控制面板底部点击 **“退出程序”**（或右键任务栏托盘图标点击 **“退出 NekoDesktop”**）。
2. 将新编译的 `NekoDesktop.exe` 覆盖复制到部署目录。
3. 重新双击 `NekoDesktop.exe` 启动即可，原有的 `assets/` 与 `config/win32.panel.json` 用户设置完全保留。

### 配置 Windows 开机自动启动（可选）

1. 按 `Win + R` 输入 `shell:startup` 回车，打开当前用户的“启动”文件夹。
2. 右键部署目录中的 `NekoDesktop.exe` → **创建快捷方式**，将生成的快捷方式移入该“启动”文件夹即可（程序内置开机 `Progman` / `SHELLDLL_DefView` 就绪等待与防多开单实例锁）。
