# NekoDesktop 文档中心

欢迎查阅 **NekoDesktop** 技术与维护文档。本项目为面向 Windows 11 与 Vulkan 1.4 Core 的个人定制动态壁纸工程，所有文档均按实际代码实现编写，方便后续日常更新、迁移环境与扩展功能。

---

## 按使用场景快速查阅

- **日常更新外置角色或背景资源**
  - 阅读 **[外置资源目录与更新指南 (assets-guide.md)](assets-guide.md)**：了解 `assets/` 标准目录结构、`meta.json` / `characters.json` / `background.json` 字段规范，以及如何使用离线转换工具导入新角色与压缩纹理/音频。
- **修改代码后重新编译或在新电脑搭建环境**
  - 阅读 **[编译构建与打包指南 (building.md)](building.md)**：查看 MinGW-w64 + Vulkan SDK 1.4 + CMake 环境配置、`win32-release` / `win32-portable` / `win32-dev` 三套预设用法、Vulkan 验证层压测命令与一键部署步骤。
- **调整启动参数、桌宠模式或排查配置问题**
  - 阅读 **[运行配置与命令行参考 (configuration.md)](configuration.md)**：了解便携模式路径自动发现规则、`win32.panel.json` 与 `win32.json` 完整键值说明、桌宠透明叠加模式（`--mode mascot`）及故障排查方法。
- **深入理解桌面挂载、性能优化或二次开发功能**
  - 阅读 **[系统架构与核心技术设计 (architecture.md)](architecture.md)**：掌握模块分层、Win11 24H2+ `Progman` 挂载与动态透明输入拦截原理、`explorer.exe` 跨进程防死锁与自愈机制、Vulkan 1.4 Core 动态渲染管线与内存按需解码机制。
- **扩展宿主功能或查阅底层引擎接口**
  - 阅读 **[C ABI 接口契约规范 (abi-contract.md)](abi-contract.md)**：查阅 `include/nekomote/abi.h` 中会话引擎、壁纸实例、Vulkan 目标借用与线程/内存所有权规则。

---

## 文档文件列表

| 文件路径 | 主题 |
| :--- | :--- |
| [../README.md](../README.md) | 项目概览、核心特性、快速编译部署与 GitHub 私有仓库同步指南 |
| [../CHANGELOG.md](../CHANGELOG.md) | 版本演进与定制优化详细记录 |
| [building.md](building.md) | 编译环境搭建、CMake 预设、单元测试与打包部署指南 |
| [assets-guide.md](assets-guide.md) | 外置 `assets` 资源包结构规范、手动更新与离线转换工具说明 |
| [architecture.md](architecture.md) | 模块架构图、Win32 桌面交互、防死锁自愈、Vulkan 1.4 与能效优化设计 |
| [configuration.md](configuration.md) | 配置文件格式、便携模式规则、CLI 参数表与开机自启设置 |
| [abi-contract.md](abi-contract.md) | `nekomote` C ABI（v0.7.0）接口定义、错误码与线程/GPU 同步契约 |
