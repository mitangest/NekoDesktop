# 系统架构与核心技术设计

本文档阐述 **NekoDesktop** 的模块分层结构、Windows 11 桌面层融合方案、跨进程防死锁与自愈机制，以及 Vulkan 1.4 Core 渲染与低功耗优化原理。

---

## 1. 模块分层总览

引擎严格遵循单向依赖分层设计，核心运行时与渲染器不直接耦合窗口系统，通过纯 C ABI（`include/nekomote/abi.h`）向原生 Win32 壁纸宿主暴露服务：

```mermaid
flowchart TD
    Win32Host["adapters/win32 (Windows 11 原生壁纸宿主 + DCompVkPresenter)"]
    HostGPU["src/host_gpu (SetupAPI & WDDM LUID 显卡枚举)"]
    HostSession["src/host_session (WTS 锁屏 / 休眠 / 息屏监听)"]
    ABI["src/abi (C ABI 封装 WallpaperInstance)"]
    App["src/application (AssetCatalog / WallpaperController / 原子配置)"]
    UI["src/ui (DirectWrite 字库 / 自绘圆角侧边栏 / FPS 浮层)"]
    Audio["src/audio (WASAPI + MMCSS Pro Audio 播放 & 口型 RMS)"]
    RenderVK["src/render_vk (Vulkan 1.4 Core 模型与 UI 渲染器)"]
    RenderGL["src/render_gl (OpenGL 3.3 Core 备用与参考后端)"]
    AssetIO["src/asset_io (.nkm 容器 / PNG 裁剪加载 / 内存 FLAC 解码)"]
    Runtime["src/runtime (贝塞尔网格变形 / 弹簧物理 / 时间轴混合)"]
    Model["src/model (基础场景与网格数据结构)"]

    Win32Host --> ABI
    Win32Host --> HostGPU
    Win32Host --> HostSession

    ABI --> App
    ABI --> UI
    ABI --> Audio
    ABI --> RenderVK
    ABI --> RenderGL

    App --> AssetIO
    App --> Runtime
    Audio --> AssetIO
    RenderVK --> Runtime
    RenderGL --> Runtime
    AssetIO --> Model
    Runtime --> Model
```

---

## 2. Windows 11 桌面层融合与交互架构

### 2.1 双代桌面窗口挂载与 DirectComposition 零重定向合成

`adapters/win32/host.cpp` 中的 `try_resolve_desktop_target()` 自动探测当前系统的桌面窗口树结构：
1. 向 `Progman` 发送 `0x052C`（带 `SMTO_NORMAL | SMTO_ABORTIFHUNG` 超时保护）触发桌面静态壁纸层拆分。
2. **Windows 11 24H2 / 26H2+ 分层桌面**：`Progman` 带有 `WS_EX_NOREDIRECTIONBITMAP`，且同时直接持有子窗口 `SHELLDLL_DefView`（桌面图标层）与 `WorkerW`（静态壁纸层）。Vulkan 后端下渲染窗口 `hwnd_` 配置为 **`WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY`**（不启用传统 `WS_EX_LAYERED` / `SetLayeredWindowAttributes` GDI 精灵重定向，避免 1000Hz 鼠标硬件光标锁争用与跨进程 `WM_NCHITTEST`），直接通过 `IDCompositionDevice::CreateTargetForHwnd` 挂载硬件翻转交换链，精确插入在 **`SHELLDLL_DefView` 紧后方、`WorkerW` 前方**。
3. **传统桌面回退（Win10 / Win11 23H2）**：将 `hwnd_` 挂载至顶层 `WorkerW` 兄弟窗口之下。

### 2.2 `InputShieldWorker` 独立线程 DirectComposition `256×256` 输入拦截层

为解决桌面壁纸领域常见的“拖拽角色时桌面出现蓝色框选框、连带拖走重合位置的桌面图标”难题，同时彻底消除高刷（`120Hz / 180Hz`）互动期间鼠标事件对渲染主线程的干扰，宿主通过独立工作线程 `InputShieldWorker` 管理一个 `256×256` 像素、`WS_POPUP | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE` + DirectComposition `1/255` Alpha 表面的顶层零重定向窗口：

- **全进程零 `WS_EX_LAYERED` GDI 精灵**：拦截窗同样采用 `DirectComposition` 零重定向表面，彻底消除悬停角色/控件时 `SetLayeredWindowAttributes` 触发的 `win32k` GDI 精灵锁争用。
- **渲染主线程零消息唤醒与零 DWM IPC**：互动期间 1000Hz 鼠标触发的 `WM_NCHITTEST`、`WM_SETCURSOR`、`WM_MOUSEMOVE`、`SetWindowPos` 以及 `DwmGetWindowAttribute` 顶层遮挡窗口枚举 100% 运行在 `InputShieldWorker` 线程；渲染主线程仅读取纯内存缓存矩形并按精确帧节拍批量消费按键/滚轮事件，使互动时的帧定时精度与静置状态完全一致。
- **空白桌面透传与屏幕外无抖动驻留**：未命中角色或控件时拦截窗平移驻留至屏幕外 `(-32000, -32000)`（首次显示后不再反复调用 `SW_HIDE` / `SWP_SHOWWINDOW`，避免触发 DWM 顶层视觉树重建与混合显卡 MPO 硬件叠加层降级抖动），鼠标事件 100% 原生直达 `SysListView32`；若左键最初是在空白桌面按下的（正在框选桌面），即使滑过角色也保持在屏幕外绝不中途抢夺焦点。

### 2.3 零内核唤醒风暴的全局目光跟随

- 严禁注册 `RIDEV_INPUTSINK`（`WM_INPUT`）或对象级 `EVENT_OBJECT_LOCATIONCHANGE` 全局钩子——否则 1000Hz–8000Hz 电竞鼠标每次移动都会触发上千次 `win32k` 内核跨进程回调与 `dwm.exe` 合成锁抢占。
- **宿主按目标帧率周期精准控帧**：活跃渲染期间显式关闭 Windows 11 非前台 GUI 进程的 `PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION`（防止系统将 `> 64 Hz` 定时器强行合并至 `15.625 ms` 节拍），配合 `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` + 末尾 `350 µs` 轻量自旋卡点与 E-mote 余数保相算法（`finished_now - (behind % period) + period`），在帧推进前同步调用一次 `GetCursorPos` 更新视线与命中测试（“无限制”档位自动对齐目标屏幕物理刷新率，如 `180 Hz`）；当帧率设为 `> 60 FPS` 时，自动启用 60Hz 作者帧亚帧顶点线性插值（离散贴图 UV 跳变自动吸附），零额外贝塞尔求值开销呈现真 120Hz/180Hz 丝滑动画并消除奇偶帧耗时抖动。

---

## 3. 跨进程防死锁与 `explorer.exe` 崩溃自愈设计

跨进程挂载在 `explorer.exe`（`Progman`）下的子窗口极易因双向同步消息引发 `AppHangXProcB1`（`0x08000020`）死锁。`NekoDesktop` 从四个层面彻底消除了该隐患：

```mermaid
sequenceDiagram
    participant UI as NekoDesktop 主渲染线程 (hwnd_)
    participant Tray as TrayIconWorker 独立后台线程
    participant Audio as 后台异步音频回收任务
    participant Exp as explorer.exe (Progman / Shell_TrayWnd)

    Note over UI,Exp: 挂载阶段：SetParent 后立即 AttachThreadInput(..., FALSE) 解绑输入队列
    UI->>UI: 异步候选角色 CPU 加载完成 (poll_candidate)
    UI->>UI: Vulkan 单次批量命令缓冲上传全部新角色纹理
    UI->>Audio: 移交旧角色 WASAPI 设备异步停流与线程 join
    UI->>Tray: 无锁/微秒级投递新角色托盘提示文本
    Tray->>Exp: 独立无窗口线程调用 Shell_NotifyIconW (绝不阻塞主线程)
    Exp-->>UI: 任意时刻发送桌面子窗口消息均可立即响应返回
```

1. **独立后台托盘通信线程（`TrayIconWorker`）**：`Shell_NotifyIconW` 内部会向 `Shell_TrayWnd` 发送带 `SMTO_BLOCK` 的同步消息；将其移至不拥有任何窗口的独立后台线程后，主 UI 线程永不等待 `explorer.exe`。
2. **输入队列与父通知隔离**：`SetParent` 后立即调用 `AttachThreadInput(self_tid, parent_tid, FALSE)` 解绑内核隐式耦合的输入队列，并为 `hwnd_` 设置 `WS_EX_NOPARENTNOTIFY`、`SWP_NOSENDCHANGING` 及 `WM_NCHITTEST -> HTTRANSPARENT`。
3. **切换角色主线程去阻塞**：旧角色 `WASAPI` 音频线程停流销毁移交 `std::async` 后台回收；新角色全部纹理合并为单次 Vulkan 围栏提交；配置原子替换移除同步硬件磁盘缓存刷写。
4. **`explorer.exe` 重启无损视觉树自愈**：监听 `TaskbarCreated` 与桌面窗口存活状态。当 `explorer.exe` 重启时，保留已加载的 Vulkan 设备、D3D11 翻转交换链与角色实例不销毁，每 `500 ms` 无阻塞探测直至新 `Progman` 下的 **`SHELLDLL_DefView` 创建完毕**后再重建窗口并调用 `DCompVkPresenter::replace_window` 毫秒级重新绑定 DirectComposition 视觉根；同时每秒校验一次 `Progman` 子窗口 Z 序，防止系统切换主题时 `WorkerW` 上浮遮挡动态壁纸。

---

## 4. Vulkan 1.4 Core 渲染管线与能效优化

### 4.1 纯 Vulkan 1.4 Core 特性链
- **Dynamic Rendering**：全部离屏角色合成、5-bit 线性过滤蒙版通道与最终目标呈现均直接通过 `vkCmdBeginRendering` 在 `VkImageView` 上执行，零 `VkRenderPass` / `VkFramebuffer` 对象开销。
- **Push Descriptors**：每条绘制命令通过 `vkCmdPushDescriptorSet` 直接推送图集与蒙版采样器，零描述符池分配。
- **Synchronization2**：统一使用 `VkImageMemoryBarrier2`、`VkMemoryBarrier2` 与 `vkQueueSubmit2` 管理跨通道读写依赖。
- **包围盒精确裁剪**：在 CPU 准备阶段通过连续顶点区间（`VertexSpan`）快速计算角色与 UI 脏区域包围盒，缩小 `renderArea` 与 `scissor`，大幅降低 2K/4K 高分屏下的透明像素填充带宽。

### 4.2 Vulkan 1.4 -> DirectComposition 零重定向跨卡呈现、全屏遮挡暂停与实时音频保护
- **多层 DirectComposition 异步增量跨卡呈现（`DCompVkPresenter`）**：在混合显卡笔记本（如 NVIDIA Optimus 独显渲染、AMD 核显驱动高刷主屏 DWM）场景下，摒弃传统 `VK_KHR_win32_surface` 与 `WS_EX_LAYERED` 重定向表面，通过 `VK_KHR_external_memory_win32` + 双单向硬件时间轴围栏（`vk_to_d3d` / `d3d_to_vk`）与独立 `PresentWorker` 线程驱动 5 视觉节点 DirectComposition 视觉树：
  1. `bg_visual`（`IDCompositionSurface` + 双槽异步缓冲）：静态壁纸背景仅在首次加载或切换渐变时上传，稳态 **`0 FPS`** 驻留，零 Vulkan 重采样与零 PCIe 传输；
  2. `char_visual`（**双档无闪烁原子交换链**：稳态 `64px` 整数对齐紧凑 `DXGI_ALPHA_MODE_IGNORE` 底图内联 <-> 拖拽期**固定全视口原点 `(0, 0)` 透明增量脏区 `DXGI_ALPHA_MODE_PREMULTIPLIED`**）：全局严格遵守“已绑定交换链终生永不调用 `SetOffsetX/Y`”铁律；稳态档开启 DWM 前向遮挡剔除；拖拽期固定全视口原点 `(0, 0)` 零重锚定、零交换链重建与零 `Commit()`，无论半身超视口模型（`cutoff_y`）或任意倍率缩放/四向拖拽均实现 **0 像素裁切、0 像素抽搐与 0 壁纸扭曲**，并通过 O(1) 前后包围盒并集脏矩形（实测 `vanilla/pajama` 平均仅 `~48%` 屏面）将 Vulkan 清空/渲染/Blit、`CopySubresourceRegion` 与 `Present1` 严格限制在角色移动区；档位切换通过 `retired_char_swapchain` 先完成新交换链 `Present(0, 0)` 再在单次 `Commit()` 中原子交接。共享槽池采用最小 `stale_rect` 面积优先复用策略，配合施密特双阈值同相复位门控（角色近期互动/反应/语音期 `0.20 px`，静置待机 `0.50 px`，侧边栏常驻打开不锁死高精度）与 `32×32` 瓦片网格游程合并（最多 12 个严格两两不重叠脏矩形提交至 `Present1`）；
  3. `ui_layers[3]`（`0 = FPS 浮层`、`1 = 浮动开关图标`、`2 = 侧边控制面板`，三个独立紧贴双槽异步 `IDCompositionSurface`）：彻底淘汰单张全屏 `IDCompositionVirtualSurface` 与 `Trim()` 抖动，消除侧边栏展开时与角色区域重叠的透明像素过绘制；`UiRenderer::check_layered_slots` 支持平移不变检测，拖动侧边栏或开关图标期间实现 **0 Vulkan 绘制、0 显存拷贝、0 `BeginDraw/EndDraw`**（仅整数 `SetOffsetX/Y` + `Commit()`）；并内置**系统负载感知自适应帧率控制器（`GpuLoadSampler`）**：移除固定 FPS 档位选项与 `30 FPS` 硬锁节流，平时静置或未发生高 GPU 占用时自动对齐目标显示器物理刷新率（如 `180 Hz`，静止帧自动零开销跳过），拖拽外部窗口（全程保留角色视线实时跟随）或检测到系统 3D 引擎高负载时按非对称指数滤波平滑降低帧率，最低保持在用户可配置的 `min_fps`（`15 ~ 120 FPS`，默认 `45 FPS`）。
- **智能遮挡暂停**：结合低频系统级 `SetWinEventHook`（仅监听焦点切换、拖拽结束与最小化起止 `EVENT_SYSTEM_MINIMIZESTART`）+ `300 ms` 轻量轮询、`DWMWA_CLOAKED`（排除虚拟桌面或后台 UWP 挂起窗口）与 `SHQueryUserNotificationState`（识别独占全屏 D3D/Vulkan 游戏），并白名单排除任务栏托盘菜单与系统飞出层。一旦目标屏幕被完全遮挡：
  1. 立即暂停动画推进、GPU 渲染与 `WASAPI` 音频流（CPU / GPU 占用归零）；
  2. 开启主线程 Windows 11 `EcoQoS`（`ThreadPowerThrottling`）能效模式；当遮挡窗口最小化或切回桌面瞬间零防抖立即恢复。
- **按需内存 FLAC 语音解码与 MMCSS 保护**：角色加载阶段仅预计算口型同步 RMS 包络并保留原始内存 FLAC 压缩字节流，立即释放数十 MB 的未压缩 `float` PCM 数组；触发点击/待机语音时由注册了 Windows MMCSS（`Pro Audio`）实时优先级的 `WASAPI` 工作线程在内存中实时解码当前单条语音，播放完毕立即释放。
