# 更新日志 (CHANGELOG)

本文档记录 **NekoDesktop** 个人定制版的关键版本演进、架构升级与稳定性修复历史，便于后续迭代维护时回溯设计决策。

---

## [0.7.1] - 2026-11-22

### 独显跨卡呈现与鼠标移动防卡顿专项修复
- **切换 Win32 Vulkan 交换链为 `IMMEDIATE` 四缓冲模式**：解决混合显卡（NVIDIA Optimus 独显渲染 -> AMD 核显主屏 DWM 合成 + 多刷新率屏幕）下，NVIDIA 驱动软件模拟 `MAILBOX` 在高帧率移动鼠标时退化锁定至副屏半刷新率（~30 FPS）并引发 `nvlddmkm.sys` 内核 DPC 延迟尖峰导致系统音频同步卡顿的问题。
- **移除高频鼠标内核钩子与 `WM_INPUT` 唤醒风暴**：移除会随硬件光标移动（`OBJID_CURSOR`）每秒触发上千次跨进程回调的对象级 `SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE)` 及 `RIDEV_INPUTSINK` 原始鼠标输入注册，改为严格随帧率周期调用一次 `GetCursorPos` 驱动全局目光跟随（待机降频期间每 `40 ms` 低频采样）。
- **修复 Windows 11 跨 `Z-Band` 输入拦截窗重排风暴**：将透明输入拦截块扩展为 `64×64`，仅在隐藏转显现瞬间锚定一次 Z 序，移除跨 `ZBID_DEFAULT` / `ZBID_DESKTOP` 恒不成立的 `GW_HWNDNEXT` 邻接判定，并仅在光标靠近边缘 `12px` 时低频平移窗口，大幅削减鼠标划过角色时的 DWM 分层合成锁竞争。
- **无限制帧率对齐屏幕物理刷新率与固定设备显存**：枚举显示器真实物理刷新率（`dmDisplayFrequency`，如 `180 Hz`），在壁纸设置“无限制”帧率时自动对齐目标屏幕刷新率上限，避免无意义超频渲染打满 PCIe 跨卡复制带宽；停用 WDDM `VK_EXT_pageable_device_local_memory` 逐次提交驻留性校验。
- **`WASAPI` 实时音频线程保护**：为音频播放线程接入 Windows `avrt.dll` MMCSS（`Pro Audio`）实时多媒体调度优先级，彻底隔离显卡驱动与桌面合成负载对语音播放的影响。

---

## [0.7.0] - 2026-11-19

### 架构与平台定制
- **纯 Windows 11 原生单平台精简**：移除全部非 Windows 平台代码（X11、Wayland Layer-Shell、KDE Plasma 5/6、Qt Quick、PulseAudio、Fontconfig、D-Bus、GLX/EGL 及相关容器脚本），代码库精简逾两万行。
- **纯简体中文单语言化**：移除多语言切换枚举与冗余翻译字典，收敛 DirectWrite 字库图集构建与侧边栏设置界面，外置资源字典直读简体中文名称并向下兼容旧版配置文件。
- **定制品牌与便携式单文件形态**：切换至原生 `WIN32` GUI 子系统（无控制台黑框），静态链接全部 MinGW 运行时库，内嵌多尺寸应用图标、DPI 感知清单（`PER_MONITOR_AWARE_V2`）与版本信息；面板底部定制为 `NekoDesktop · mitang`，支持同级外置 `assets/` 与 `config/` 零参数自动发现及面板内一键退出。

### 渲染管线升级（Vulkan 1.4 Core）
- **全面升级至 Vulkan 1.4 Core + SPIR-V 1.6**：
  - 使用 **Dynamic Rendering**（`vkCmdBeginRendering` / `vkCmdEndRendering`）彻底替代传统 `VkRenderPass` 与 `VkFramebuffer`。
  - 使用 **Push Descriptors**（`vkCmdPushDescriptorSet`）彻底移除 `VkDescriptorPool` 与描述符集分配管理。
  - 使用 **Synchronization2**（`vkCmdPipelineBarrier2` / `vkQueueSubmit2`）统一图像布局转换与颜色附件跨通道内存屏障。
- **双显卡选择与热切换**：支持通过 SetupAPI 与 WDDM LUID 识别核显与独显（兼容无 `VK_EXT_pci_bus_info` 扩展的 AMD Windows Vulkan 驱动），支持在控制面板与托盘菜单中免重启实时热切换屏幕与渲染显卡。

### 性能、显存与内存深度优化
- **混合显卡防卡顿与高精度帧率锁相**：
  - 移除鼠标输入与消息循环顶部的同步 `vkWaitForFences` 等待，使上一帧 GPU 渲染/跨显卡复制与当前帧 CPU 逻辑完全并行。
  - 引入 `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` 亚毫秒级等待定时器与 `MAILBOX` 三缓冲交换链；合并高回报率鼠标 `WM_INPUT` 事件，并将拖拽控件/角色时的 `WM_MOUSEMOVE` 采样严格对齐目标帧率上限，杜绝拖拽拉爆帧率。
- **GPU 像素填充率与批量上传优化**：
  - 为角色 `ProtectedStraight` 通道、蒙版清空通道及 UI 渲染通道计算精确包围盒 `renderArea` 与 `scissor` 裁剪矩形。
  - 角色切换时将全部候选图集纹理合并至单次 Vulkan 命令缓冲提交（`begin_upload_batch` / `end_upload_batch`），消除多纹理串行 WDDM 围栏往返开销。
  - 接入 `VK_EXT_memory_priority` 与 `VK_EXT_pageable_device_local_memory`，在桌面遮挡暂停时自动下调显存优先级，允许前台大型游戏按需换出壁纸显存。
- **CPU SIMD 与顶点热路径优化**：
  - 新增 `NEKOMOTE_NATIVE_CPU` 与 `NEKOMOTE_PORTABLE_AVX2` 构建选项及全程序 LTO（跨模块内联优化），使用 `-Wa,-muse-unaligned-vector-move` 规避 Win64 SEH 16 字节栈对齐陷阱。
  - `Renderer::prepare` 采用位级有限数校验与连续顶点区间预计算，消除稳态帧 6 倍重复索引间接寻址；为桌面 `hit_test` 增加帧级 AABB `O(1)` 快速预筛。
- **常驻内存削减（节省约 50–65 MB）**：
  - 角色语音由常驻未压缩浮点 PCM 改为仅保留轻量级内存 FLAC 压缩流与预计算口型 RMS，由 `WASAPI` 播放线程按需内存解码并在播放结束后立即回收。
  - UI 字库图集按需光栅化并在上传至 GPU 后立即释放 CPU 端像素镜像缓冲。
- **全屏/最大化遮挡零占用自动暂停**：
  - 基于 `SetWinEventHook`、`DWMWA_CLOAKED` 与 `SHQueryUserNotificationState` 精确检测目标显示器被最大化窗口或独占全屏游戏完全遮挡，自动暂停渲染与音频并开启线程 `EcoQoS` 能效调度；排除任务栏托盘菜单、飞出面板等局部系统窗口误判，为托盘右键菜单模态循环补充 `WM_TIMER` 保活渲染。

### 桌面交互与跨进程稳定性加固
- **动态透明输入拦截层**：在桌面图标层上方按需跟随光标显现 `24×24`（`Alpha = 1/255`）透明拦截窗口，平时隐藏透传给系统桌面框选与图标，悬停角色/面板时独占交互事件。
- **根治切换角色触发 `explorer.exe` 跨进程死锁（`AppHangXProcB1`）**：
  - 新增 `TrayIconWorker` 独立后台托盘线程，将内部带 `SMTO_BLOCK` 的 `Shell_NotifyIconW` 调用彻底移出挂载为 `Progman` 子窗口的主 UI 线程。
  - 在 `SetParent` 后立即调用 `AttachThreadInput(..., FALSE)` 解绑跨进程输入队列，补充 `WS_EX_NOPARENTNOTIFY` 与 `WM_NCHITTEST -> HTTRANSPARENT`。
  - 将旧角色 `WASAPI` 音频设备停流与线程回收改为后台异步执行，移除配置文件原子替换中的同步硬件缓存刷写阻塞。
- **`explorer.exe` 重启无损自愈**：强制等待新桌面壳层创建 `SHELLDLL_DefView` 后再执行挂载与 `VkSurfaceKHR` 无损替换，并每秒自检 `Progman` 子窗口 Z 序，防止静态壁纸层 `WorkerW` 遮盖动态壁纸。
