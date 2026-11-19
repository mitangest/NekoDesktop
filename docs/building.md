# 编译构建与打包部署指南

本文档说明如何在 Windows 11 上从零配置 **NekoDesktop** 编译环境、使用 `CMakePresets.json` 构建不同目标版本、运行自动化测试套件，以及将产物部署到实际运行目录。

---

## 1. 开发环境与工具链要求

| 组件 | 最低版本要求 | 用途说明 |
| :--- | :--- | :--- |
| **操作系统** | Windows 11 x64（推荐 22H2 / 24H2 / 26H2+） | 原生支持新版分层 `Progman`、`EcoQoS` 与高精度等待定时器 |
| **C/C++ 编译器** | MinGW-w64 GCC 13+（支持 C++20，推荐 GCC 14–16） | 编译引擎核心并静态链接 `libstdc++` / `libgcc` / 线程库 |
| **CMake** | 3.25 或更高版本 | 解析 `CMakePresets.json`（v6）并驱动 `FetchContent` 依赖构建 |
| **Vulkan SDK** | LunarG Vulkan SDK **1.4.x**（如 `1.4.363.1`） | 提供 Vulkan 1.4 头文件、`vulkan-1` 导入库、`glslangValidator`（编译 SPIR-V 1.6 着色器）及验证层 |
| **Python 3** | Python 3.10+（需安装 `jinja2` 包） | 构建期供 `glad 2.0.8` 生成可重现的 OpenGL 3.3 加载器源码 |
| **Git** | Git 2.30+ | 首次 CMake 配置时按固定 Tag/Commit 拉取第三方静态依赖 |

### 在新电脑上初始化环境变量与 Python 依赖

如果更换电脑或重装系统，安装好 MinGW-w64、CMake、Vulkan SDK 与 Python 后：

1. 安装 `glad` 代码生成所需的轻量级 Python 模板库：
   ```powershell
   pip install jinja2 markupsafe
   ```
2. 确保系统环境变量包含 `VULKAN_SDK`，且 `g++.exe`、`mingw32-make.exe`、`cmake.exe`、`glslangValidator.exe`、`python.exe` 均在 `PATH` 中（可在当前 PowerShell 会话中临时设置）：
   ```powershell
   $env:VULKAN_SDK = "D:\code\path\VulkanSDK\1.4.363.1"
   $env:Path = "D:\code\path\mingw64\bin;$env:VULKAN_SDK\Bin;D:\Program Files\CMake\bin;$env:Path"
   ```

> [!NOTE]
> 首次执行 `cmake --preset ...` 时需保持网络畅通，CMake `FetchContent` 会自动从 GitHub 拉取锁定版本的源码依赖（`nlohmann/json v3.11.3`、`fast_float v6.1.6`、`stb`、`zlib v1.3.1`、`libpng v1.6.43`、`libFLAC 1.4.3`、`glad v2.0.8`；开启测试时额外拉取 `Catch2 v3.5.3` 与 `GLFW 3.4`）并缓存于 `build/<preset>/_deps/`，后续增量编译无需联网。

---

## 2. CMake 构建预设详解

仓库根目录的 `CMakePresets.json` 提供了三套开箱即用的 Windows 预设：

| 预设名称 | 构建类型 | 适用场景 | 关键特性与产出物 |
| :--- | :--- | :--- | :--- |
| **`win32-release`** | `Release` | **日常自用主力发布版（推荐）** | 开启本机微架构指令集优化（`NEKOMOTE_NATIVE_CPU=ON`：`-march=native -mno-avx512f -mtune=native`）、全程序跨模块 LTO（`CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON`）与自动符号表剥离（`-s`），仅编译壁纸主程序 `build/win32-release/bin/NekoMote.exe`（约 `2.75 MB`） |
| **`win32-portable`** | `Release` | **跨电脑便携发布版 + 离线资源工具** | 开启通用现代 x64 指令集（`NEKOMOTE_PORTABLE_AVX2=ON`：`-march=x86-64-v3`，兼容 Intel Haswell / AMD Zen 及以后所有处理器）、全程序 LTO、自动剥离符号表，同时编译 `NekoMote.exe` 及全部离线资源导入转换工具 |
| **`win32-dev`** | `Debug` | **功能开发、调试与回归测试** | 开启严格 `-Werror` 编译检查，完整构建 `NekoMote.exe`、独立窗口播放器 `nekomote_player.exe`、预览器 `nekomote_preview.exe`、离线工具集及全部单元测试与 Vulkan/OpenGL 渲染一致性测试 |

> [!TIP]
> 为什么本机 GCC 优化要额外加 `-mno-avx512f -Wa,-muse-unaligned-vector-move`？
> Windows x64 SEH ABI 仅保证线程栈帧按 16 字节对齐，而 MinGW GCC 在开启 AVX-512 时可能生成 32/64 字节对齐栈访问指令（`vmovdqa`）导致运行时 `0xC0000005` 异常。`CMakeLists.txt` 已内置该防护参数，请勿移除，也不要开启会破坏网格坐标确定性精度的 `-ffast-math`。

---

## 3. 编译命令速查

### 构建本机极速发布版（`win32-release`）

```powershell
cmake --preset win32-release
cmake --build --preset win32-release
```

编译完成后，单文件可执行程序直接位于：
`build\win32-release\bin\NekoMote.exe`

### 构建跨电脑通用版与离线资源工具（`win32-portable`）

```powershell
cmake --preset win32-portable
cmake --build --preset win32-portable
```

除 `NekoMote.exe` 外，`build\win32-portable\bin\` 下还会生成 `nekomote_import.exe`、`nekomote_model_convert.exe`、`nekomote_audio_convert.exe`、`nekomote_png_recompress.exe` 等资源处理工具。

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

`NekoMote.exe` 为全静态链接单文件程序（仅依赖 Windows 系统自带的 `user32.dll`、`gdi32.dll`、`shell32.dll`、`dwmapi.dll`、`ole32.dll`、`opengl32.dll` 与显卡驱动安装的 `vulkan-1.dll`，无需拷贝任何 MinGW DLL）。

### 首次部署到新目录（如 `D:\MFiles\NekoDesktop`）

1. 创建目录 `D:\MFiles\NekoDesktop`。
2. 将编译产出的 `build\win32-release\bin\NekoMote.exe` 复制到 `D:\MFiles\NekoDesktop\NekoMote.exe`。
3. 将单独备份/打包的 `assets` 文件夹解压至 `D:\MFiles\NekoDesktop\assets`。
4. 双击 `D:\MFiles\NekoDesktop\NekoMote.exe` 即可一键启动动态壁纸（首次调整设置后会自动生成 `D:\MFiles\NekoDesktop\config\win32.panel.json`）。

### 日常修改代码后的热更新步骤

1. 在桌面侧边控制面板底部点击 **“退出程序”**（或右键任务栏托盘图标点击 **“退出 NekoDesktop”**）。
2. 执行构建与覆盖复制命令：
   ```powershell
   cmake --build --preset win32-release
   Copy-Item .\build\win32-release\bin\NekoMote.exe D:\MFiles\NekoDesktop\NekoMote.exe -Force
   ```
3. 重新双击 `D:\MFiles\NekoDesktop\NekoMote.exe` 启动即可，原有的 `assets/` 与 `config/win32.panel.json` 用户设置完全保留。

### 配置 Windows 开机自动启动（可选）

1. 按 `Win + R` 输入 `shell:startup` 回车，打开当前用户的“启动”文件夹。
2. 右键 `D:\MFiles\NekoDesktop\NekoMote.exe` → **创建快捷方式**，将生成的快捷方式移入该“启动”文件夹即可（程序内置最多 3 秒的开机 `Progman` / `SHELLDLL_DefView` 就绪等待与防多开单实例锁）。
