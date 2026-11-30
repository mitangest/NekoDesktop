# NekoDesktop 文档中心

欢迎查阅 **NekoDesktop** 技术与维护文档。本项目是面向现代 Windows 11 设备与 Vulkan 1.4 Core + DirectComposition 架构的原生轻量 2D 动态壁纸与桌宠引擎，所有文档均与当前源码实现保持同步。

- **主程序仓库**：https://github.com/mitangest/NekoDesktop.git
- **外置资源仓库**：https://github.com/mitangest/NekoDesktop-Assets.git

---

## 按使用场景快速查阅

- **克隆部署或日常更新外置角色与背景资源**
  - 阅读 **[外置资源仓库与更新指南 (assets-guide.md)](assets-guide.md)**：了解 `assets/` 标准目录结构、`names.json` 与 `meta.json` 字段规范、主程序 `v<主>.<次>.<修订>` 对应 `v<主>.<次>.x` 资源包的版本规则，以及如何导入新的自定义 E-mote 模型。
- **从源码编译构建或在新电脑搭建开发环境**
  - 阅读 **[编译构建与打包部署指南 (building.md)](building.md)**：查看 MinGW-w64 + Vulkan SDK 1.4 + CMake 环境配置、`win32-release` / `win32-portable` / `win32-dev` 三套预设用法、Vulkan 验证层压测命令与部署步骤。
- **调整启动参数、桌宠模式或排查运行配置**
  - 阅读 **[运行配置与命令行参考 (configuration.md)](configuration.md)**：了解便携模式路径自动发现规则、`win32.panel.json` 与 `win32.json` 键值说明、桌宠悬浮模式（`--mode mascot`）及托盘交互方式。
- **深入理解桌面合成架构、性能优化或二次开发**
  - 阅读 **[系统架构与核心技术设计 (architecture.md)](architecture.md)**：掌握模块分层、Win11 24H2+ `Progman` 挂载与 DirectComposition 零重定向输入拦截、`explorer.exe` 跨进程防死锁与自愈机制、Vulkan 1.4 Core 增量呈现管线与低功耗策略。
- **使用离线资源转换与审计工具**
  - 阅读 **[离线资源处理与诊断工具集 (../tools/README.md)](../tools/README.md)**：查阅 `nekomote_import.exe`、`nekomote_bc7_convert.exe` 等工具与批处理脚本说明。
- **扩展宿主功能或查阅底层引擎接口**
  - 阅读 **[C ABI 接口契约规范 (abi-contract.md)](abi-contract.md)**：查阅 `include/nekomote/abi.h` 中会话引擎、壁纸实例、多层 DirectComposition 借用接口与线程同步契约。

---

## 文档文件列表

| 文件路径 | 主题 |
| :--- | :--- |
| [../README.md](../README.md) | 项目概览、背景与致谢、硬件要求、双仓库快速开始与代码目录导航 |
| [../CHANGELOG.md](../CHANGELOG.md) | 版本演进与架构优化详细记录 |
| [building.md](building.md) | 编译环境搭建、CMake 预设、自动化测试与打包部署指南 |
| [assets-guide.md](assets-guide.md) | 外置 `assets` 资源包结构规范、配置说明与自定义模型导入手册 |
| [configuration.md](configuration.md) | 配置文件格式、便携模式规则、CLI 参数表与开机自启设置 |
| [architecture.md](architecture.md) | 模块架构图、Win32 桌面交互、防死锁自愈、Vulkan 1.4 与能效优化设计 |
| [abi-contract.md](abi-contract.md) | `nekomote` C ABI（`v0.10.1`）接口定义、错误码与线程/GPU 同步契约 |
| [../tools/README.md](../tools/README.md) | 离线导入器、硬件 BC7 压缩器与运行时诊断探针参考 |
