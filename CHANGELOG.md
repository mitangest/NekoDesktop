# 更新日志 (CHANGELOG)

本文档记录 **NekoDesktop** 的关键版本演进、架构升级与稳定性修复历史，便于后续迭代维护时回溯设计决策。

---

## [0.10.1] - 2026-11-30

### 规范开源代码框架、统一主程序名称为 `NekoDesktop.exe` 并完善公开文档
- **主程序输出与 Win32 宿主标识统一为 `NekoDesktop`（[adapters/win32/CMakeLists.txt](adapters/win32/CMakeLists.txt)、[nekodesktop.rc](adapters/win32/nekodesktop.rc)、[host.cpp](adapters/win32/host.cpp)、[debug_log.cpp](adapters/win32/debug_log.cpp)）**：
  - 将 Win32 壁纸主程序编译产物与版本资源 `OriginalFilename` 统一为 **`NekoDesktop.exe`**，同步重命名资源清单（`nekodesktop.rc` / `nekodesktop.manifest` / `nekodesktop.ico`）、桌面宿主窗口类名、单实例互斥锁（`Local\NekoDesktopSingleInstance`）、命令行 `--help` 用法及调试日志前缀（`nekodesktop_YYYYMMDD_HHMMSS.log`，同时向下兼容清理旧日志）。
- **规范化顶层构建脚本与离线工具目录框架（[CMakeLists.txt](CMakeLists.txt)、[src/asset_io/CMakeLists.txt](src/asset_io/CMakeLists.txt)、[tools/README.md](tools/README.md)）**：
  - 按核心引擎层、平台宿主层、离线资源工具与测试套件重构顶层 `CMakeLists.txt` 分区结构，将全部离线转换可执行文件与 `nekomote_importer` 静态库严格纳入 `NEKOMOTE_BUILD_TOOLS` / `NEKOMOTE_BUILD_TESTS` 门控，使 `win32-release` 预设纯净仅编译 `NekoDesktop.exe`，并新增 `tools/README.md` 索引说明。
- **公开仓库文档重构与版本推进至 `v0.10.1`（[README.md](README.md)、[docs/](docs/)、[catalog.hpp](include/nekomote/application/catalog.hpp)）**：
  - 编写面向公开仓库（`https://github.com/mitangest/NekoDesktop.git` 与 `https://github.com/mitangest/NekoDesktop-Assets.git`）的全新 `README.md` 与 `docs/` 文档集，补充项目背景、对上游思路原作者 `Chocola-X` 的致谢以及现代新硬件要求说明。
  - 主程序版本号推进至 **`v0.10.1`**，继续无缝兼容 **`v0.10.x`** 外置 `assets` 资源包。

---

## [0.10.0] - 2026-11-26

### 外置 `assets` 动态壁纸切换时间统一提取配置（`v0.10.0` / `v0.10.x`）
- **集中管理分时段动态壁纸切换时刻（[catalog.cpp](src/application/catalog.cpp)、[docs/assets-guide.md](docs/assets-guide.md)）**：
  - 将原先分散在全部 35 个动态壁纸子目录（`backgrounds/nekopara/dynamic/BG_*/config.json`）中的重复切换时间表提取合并至根级 `assets/names.json` 的统一 `"dynamic_schedule"` 配置项（同时支持按大类 `categories.<大类>.dynamic_schedule` 覆盖与单目录特例覆盖），并删除全部 35 份冗余 `config.json` 文件。
  - 时段图片引用升级为免扩展名匹配（如 `"image": "A"` 自动优先加载 `A.bc7`，不存在时回退 `A.png`），后续修改全局早/傍晚/夜间切换时刻仅需编辑一处，新增动态壁纸目录也无需再创建 `config.json`。
  - 因 `assets` 资源包结构升级，遵循双仓版本映射规范将主程序推进至 **`v0.10.0`**、外置资源包推进至 **`v0.10.x`**。

---

## [0.9.4] - 2026-11-26

### 修复切换背景时仅刷新角色周围区域、需移动鼠标才更新全屏桌面的问题
- **背景表面 `EndDraw` 后立即提交 DirectComposition 事务并单次完整更新背景（[dcomp_vk_presenter.cpp](adapters/win32/dcomp_vk_presenter.cpp)、[controller.cpp](src/application/controller.cpp)、[wallpaper_instance.cpp](src/abi/wallpaper_instance.cpp)）**：
  - 修复 `DCompVkPresenter::present_thread_main` 在 `bg_visual` 已绑定状态下完成 `bg_surface->EndDraw()` 后漏设 `need_dcomp_commit = true` 的缺陷，使每次背景绘制完成后当帧立即调用 `dcomp_device->Commit()` 同步提交整张桌面背景至 DWM，无需移动鼠标唤醒 UI 层即可完整生效。
  - 用户手动切换背景时直接执行一次完整桌面背景与角色内联底图同步更新（`fade_duration = 0`），省去重复解码旧图与连续多帧全屏表面分配（仅分时段动态背景自动跨时段保留平滑淡入）；同时保留 `draw_ui` 阶段产生的待处理背景请求标记，确保暂停状态下点击切换背景同样即时生效。
  - 主程序修订版本号推进至 **`v0.9.4`**，继续无缝使用 `v0.9.x` 外置 `assets` 资源包。

---

## [0.9.3] - 2026-11-26

### 规范化主程序与外置 `assets` 双仓库版本号映射体系
- **确立 `v<主>.<次>.<修订>` 对应 `v<主>.<次>.x` 版本规范（[catalog.hpp](include/nekomote/application/catalog.hpp)、[catalog.cpp](src/application/catalog.cpp)、[host.cpp](adapters/win32/host.cpp)）**：
  - 主程序版本号规范为三段式 `v<主版本>.<次版本>.<修订号>`（当前推进为 **`v0.9.3`**）：前两段 `<主版本>.<次版本>` 对应外置 `assets` 资源包版本系列，第三段 `<修订号>` 专用于程序小改动与错误修复（不再使用前导零形式）。
  - 外置 `assets` 版本号统一变更为 **`v<主版本>.<次版本>.x`** 形式（如 `v0.9.x`、`v1.0.x`、`v1.2.x`）：同一主/次版本下的任意修订主程序（如 `v0.9.3`、`v0.9.55`、`v0.9.999` 对应 `v0.9.x`；`v1.0.0`、`v1.0.11` 对应 `v1.0.x`）均可直接共用同一套外置资源包，并由编译期 `static_assert` 保证引擎常量与目标资源系列严格一致。
  - 同步将外置资源仓 `assets/names.json` 更新为 `"assets_version": "v0.9.x"`，并更新离线导入工具 `nekomote_import`、单元测试与双仓说明文档。

---

## [0.9.02] - 2026-11-25

### 根治拖拽角色、点击桌面空白处及指针移入角色时的画面闪动问题
- **锁定 `Composed: Flip` 合成路径并接入 DXGI 帧统计防覆盖合并（[dcomp_vk_presenter.cpp](adapters/win32/dcomp_vk_presenter.cpp)）**：
  - 移除角色交换链 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` 标志与 `SyncInterval = 1`，恢复 4 共享槽 + 3 缓冲交换链并以 `SyncInterval = 0`（`Present(0, 0)` / `Present1(0, 0)`）呈现，使不透明 `DXGI_ALPHA_MODE_IGNORE` 角色交换链在原生显示核显（如 `AMD Radeon 610M`）上 100% 锁定 `Composed: Flip` 合成路径，彻底根除鼠标从外部窗口移入角色（`InputShield` 半透明层覆盖）或点击桌面空白处（`Progman` 焦点/框选层刷新）触发硬件 MPO 叠加平面频繁升降级导致的瞬时闪动。
  - 接入 `IDXGISwapChain::GetFrameStatistics` 与 `GetLastPresentCount` 实时追踪未完成 DWM 翻转的突发提交，在同一 VBlank 内连续提交时自动无损合并 `pDirtyRects` 并维护多帧同卡拷贝历史，兼顾静置 `12` 路非重叠瓦片低占用与拖拽突发帧零撕裂、零残影。
- **消除双档交换链切换首帧 GPU/CPU 异步 `Commit()` 竞态与 RDNA2 缓存可见性隐患（[dcomp_vk_presenter.cpp](adapters/win32/dcomp_vk_presenter.cpp)）**：
  - 在稳态档（Gear 1）与拖拽档（Gear 2）切换建立新交换链首帧时，先在后台呈现线程信号量冲刷并等待 GPU 完成首帧渲染拷贝与 `Present(0, 0)` 后，再向 DComp 提交 `SetOffsetX/Y + SetContent + Commit()` 事务，并在退役旧交换链前调用 `WaitForCommitCompletion()`，彻底消除切档瞬间 DWM 提前采样未翻转空缓冲导致的角色消失闪动；同时补齐 `VK_IMAGE_LAYOUT_GENERAL` 全命令阶段读写可见性屏障以保证 RDNA2 共享纹理缓存一致性。
- **消除输入拦截窗与 `Progman` 子窗口无谓 Z 序重排（[host.cpp](adapters/win32/host.cpp)）**：
  - `InputShieldWorker` 从屏外停泊位恢复至角色上方时，若已紧邻桌面锚点正上方则附加 `SWP_NOZORDER` 仅做坐标平移；`Progman` 子窗口层级自检改为遍历校验位于 `SHELLDLL_DefView` 之后且早于 `WorkerW`，避免点击桌面时与 `explorer.exe` 内部辅助子窗口争抢 Z 序。
- **程序版本推进至 `0.9.02`（[catalog.hpp](include/nekomote/application/catalog.hpp)、[abi.cpp](src/abi/abi.cpp)、[menu.cpp](src/ui/menu.cpp)）**：
  - 将主程序、C ABI、Win32 版本信息与控制面板页脚推进至 `v0.9.02`，无缝兼容 `0.9.0` 系列外置 `assets` 资源包并避免远端 Git 标签冲突。

---

## [0.9.01] - 2026-11-25

### 修复开始拖拽、指针回桌面、拖动窗口与互动时的偶发撕裂及抽搐问题
- **三缓冲 VSync 队列令牌同步与突发帧无损合并（[dcomp_vk_presenter.cpp](adapters/win32/dcomp_vk_presenter.cpp)）**：
  - 将角色交换链与跨 API 共享槽恢复为 `3` 缓冲，并在 `present_thread_main` 出队前先等待 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` 令牌后以 `SyncInterval = 1` 提交；等待期间释放队列锁使主线程突发唤醒的多帧自动合并完整 `char_dirty_union` 与 `char_copy_union`，彻底消除 `SyncInterval = 0` 在 DXGI 翻转队列覆盖未合成帧导致的瓦片脏区丢失与局部画面撕裂。
  - 将 `retired_char_swapchain` 延迟至新交换链完成至少一拍 DWM VBlank（`char_warmup_frames >= 2`）后再释放，补齐 `d3d_to_vk_sem` 全传输阶段等待掩码、`d3d_ctx->Flush()` 即时冲刷以及完整 `blit_rc` 脏区记录。
- **常驻全视口容量共享槽零阻塞复用与稳态安全边距扩展（[dcomp_vk_presenter.cpp](adapters/win32/dcomp_vk_presenter.cpp)、[wallpaper_instance.cpp](src/abi/wallpaper_instance.cpp)）**：
  - 稳态档（Gear 1）与拖拽档（Gear 2）切换或包围盒扩增时常驻复用跨 API `SHARED_NTHANDLE` 纹理槽，消除开始/结束拖拽瞬间同步 `vkDeviceWaitIdle` 与重导入句柄造成的 `25~50 ms` 卡顿跳帧；稳态边距扩充至 `96 px`（`64 px` 桶对齐）并在拖拽松手后等待弹簧余震平息再切回稳态档。
- **按场景节点 `NodeId` 独立亚帧插值、跨关键帧网格细分桥接与遮挡恢复平滑视线过渡（[wallpaper_instance.cpp](src/abi/wallpaper_instance.cpp)、[geometry_scene.cpp](src/runtime/geometry_scene.cpp)、[host.cpp](adapters/win32/host.cpp)）**：
  - `SubtickInterpolator` 改为按 `NodeId` 独立匹配前后作者帧顶点段，并对同一精灵在刚体 `2×2` 关键帧（`mesh = false`，`4` 顶点）与曲面变形段（`(nx+1)×(ny+1)` 顶点）之间切换时进行双线性/四角同 UV 桥接插值，彻底解决眨眼/口型切换触发 `BC7` Alpha 网格重建索引（`index_revision` 递增）、局部图层显隐或转头跨越 `0°` 中心关键帧时单层瞬移与全身 `16.6 ms` 突跳抽搐；同时在窗口遮挡暂停时重置 `pointer_leave`，返回桌面时平滑启用三次方视线回归曲线。
- **程序版本推进至 `0.9.01` 并无缝兼容 `0.9.0` 系列外置资源包（[catalog.hpp](include/nekomote/application/catalog.hpp)、[catalog.cpp](src/application/catalog.cpp)）**：
  - 将引擎、C ABI、Win32 版本信息与侧边栏底部标识统一推进至 `v0.9.01`，同时保持对 `0.9.0` 系列外置 `assets` 资源包的无缝兼容（严格拒绝 `0.8.0` 及更早异构资源包）。

---

## [0.9.0] - 2026-11-25

### 大类目录整合与二级折叠控件、全量 BC7 硬件压缩纹理及 Vulkan/AVX2 深度性能优化
- **版本号升级至 `0.9.0` 与程序/资源版本强绑定防呆校验**：
  - `NekoMote.exe`、C ABI（`nekomote_version()`）、Win32 资源信息与侧边栏底部标识统一升级为 **`0.9.0`**；外置 `assets/names.json` 升级为 `version: 2` 并写入 `"assets_version": "0.9.0"`，启动时强制校验主程序与资源包版本号一致，防止误用旧版或错版资源包。
- **按作品/模型大类（`nekopara`）整合目录结构与侧边栏二级折叠菜单**：
  - 外置资源目录重组为 `assets/characters/<大类>/...` 与 `assets/backgrounds/<大类>/...`（同时支持三级多服装角色与二级单套自制模型，以及大类局部 `names.json` 扩展），平滑兼容旧版 `panel.json` 无大类前缀配置。
  - 侧边栏顶层固定收敛为「**角色选择 / 背景选择 / 设置**」（及独立宿主「退出程序」），点开角色或背景后按大类（如 `nekopara`）二级折叠，支持跨大类混搭角色与背景，彻底解决后续新增模型导致面板过长的问题。
- **离线 `BC7` 硬件块压缩纹理管线（`NKBC7` 容器）与全量资源转换**：
  - 新增 `VK_FORMAT_BC7_UNORM_BLOCK` 原生上传路径与跨平台参考解码回退，内置 4×4 块对齐紧凑裁剪、`8×8` 非零 Alpha 占用位图预烘焙、`zlib` 载荷压缩与 `CRC32` 完整性校验；全量转换 323 张角色与背景贴图后，外置贴图磁盘体积由 `764.9 MB` 降至 **`501.9 MB`**，全库贴图总显存与采样带宽占用由 `6962.1 MB` 直降至 **`1310.9 MB`（-81.2%）**。
- **Vulkan 5-bit 三通道蒙版单 Pass 预渲染 + DComp 共享槽瘦身 + CPU 网格求解加速**：
  - 借鉴 Live2D `CubismClippingManager`，将帧内不交或最多 3 路重叠蒙版打包至 `R5G5B5` 三通道并在主颜色通道前单 Pass 批量预渲染，消除帧中动态渲染通道反复打断与内存屏障；`DCompVkPresenter` 角色共享槽缩减为双缓冲并启用 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`（最大帧延迟 `1`）。
  - 新增基于 `AlphaOccupancyGrid` 的全透明子网格索引零误差剔除、跨 4 顶点 `AVX2` 行主序双三次 Bernstein 向量化（`evaluate_precise_4`）以及静止图层顶点段 O(1) 缓存复用；同步升级 `nekomote_import` 与新增 `nekomote_bc7_convert` 工具链，支持一键导入注册新建 E-mote 模型。

---

## [0.7.6] - 2026-11-23

### 升级为系统刷新率与负载自适应帧率架构（可配置最低帧率 `15~120 FPS`，默认 `45`）
- **移除固定 FPS 选项与 `30 FPS` 硬节流，新增可配置最低帧率滑块**：
  - 移除侧边栏“设置”抽屉中的固定帧率单选项（无上限 / 30 / 60 / 120 / 180 / 240 FPS），替换为**“自适应帧率 → 最低帧率”整数滑块**（范围 `15 ~ 120 FPS`，默认 **`45 FPS`**），持久化至 `panel.json` 字段 `min_fps`（向下兼容已有配置文件）并暴露 C ABI `nekomote_wallpaper_min_fps`；拖拽滑块期间自动防抖合并落盘。
- **GPU 负载感知与窗口拖动平滑自适应帧率调节器（`GpuLoadSampler` + 非对称指数滤波）**：
  - 正常静置或未发生高 GPU 占用时，壁纸自动对齐目标屏幕物理刷新率（如 `180 Hz`），全帧段启用 `SubtickInterpolator` 亚帧插值，静止帧保持零 GPU 提交跳过，且日常桌面/应用窗口被动鼠标移动保持 `0.50 px` 亚像素门控避免唤醒静止躯干微颤。
  - 新增后台低频（`250 ms`、`EcoQoS`、遮挡暂停时零唤醒休眠）WDDM 3D 引擎负载采样器 `GpuLoadSampler`：在拖拽外部桌面窗口（全程保留角色视线实时跟随，彻底移除旧 `30 FPS` 硬截断）或检测到系统显卡高占用时，按快降慢升非对称指数滤波（下探 `τ = 80 ms`，回升 `τ = 250 ms`）平滑自适应降低帧率，最低严格保持在配置的 `min_fps`（默认 `45 FPS`）。

---

## [0.7.5] - 2026-11-23

### 根治拖拽角色抽搐与半身超视口模型被裁切问题
- **借助新上线的 DeBUG 运行日志精确定位双根因**：
  - 全部 195/195 个 `cutoff_y` 半身 E-mote 模型（如 `vanilla/pajama`）在默认适配缩放下未裁剪几何高度均超出视口（如 `~2160 px > 1600 px`）。旧版 Gear 2 锚定紧凑拖拽档在 `ch` 被钳制到视口高度 `h` 后，仍按未裁剪中心计算 `drag_base_top = (top + bottom - ch) / 2`（实测高达 `+281` 至 `+943`），直接把角色头部及侧边推出 `output_image` 之外导致**画面被削掉一大块**；
  - 同时因 `raw_unclamped` 始终超出 `drag_surf_h`，导致 `need_reanchor` 在 **100% 拖拽帧持续触发**：宽度未跨 64px 档时在已绑定交换链上原地同时修改内部像素偏移（DXGI Flip 队列）与 `SetOffsetX/Y`（DComp 提交队列）引发跨通道**剧烈抽搐**，物理摆动跨越 64px 边界时更造成 29 秒内 39 次交换链抖动重建。
- **拖拽档（Gear 2）架构加固为“固定全视口原点 `(0, 0)` 透明增量脏区 + 全局禁止已绑定交换链平移”**：
  - `WallpaperInstance::prepare_vk_layers` / `record_vk_char`：Gear 2 固定使用 `{0, 0, w, h}` 透明 `PREMULTIPLIED` 交换链且原点恒为 `(0, 0)`，零重锚定、零拖拽中交换链重建、零 `SetOffsetX/Y` / `Commit()`；刚体原点移动时走 O(1) 前后包围盒并集脏区快路径（实测 `2560×1600` 下 `vanilla/pajama` 平均脏区仅 `47.9%`），光标停顿与松手余震期自动恢复精细 `32×32` 瓦片差分，松手 `350 ms` 后无闪烁原子收缩回紧凑 `IGNORE` 稳态档（Gear 1）。
  - `DCompVkPresenter`：在 `ensure_char_swapchain_and_slots` 与 `present_thread_main` 层面强制执行“已绑定交换链终生永不二次调用 `SetOffsetX/Y`”硬不变量；并同步修复透明角色档期间动态背景切换更新 `output_image` 后未标记全屏透明清理的潜在串色缺陷。
  - **完整验证**：新增超视口半身模型四方向拖拽逐像素基准对比测试（`nekomote_vk_tests` 22 用例 / 2,260 断言全过），并在真实 `vanilla/pajama` (`2560×1600` AMD 610M) 四向大幅拖拽下验证 `diff_px=0 / max_diff=0`（0 像素裁切、0 次重锚定、0 次多余偏移提交），双显卡 Khronos Vulkan 1.4 同步验证 `errors=0 warnings=0`。

---

## [0.7.4] - 2026-11-23

### 控件设置新增 DeBUG 运行日志开关与统一外置资源中文名配置
- **设置面板“调试 → 开启 DeBUG 日志”开关与零开销按需日志采集（`DebugLogManager`）**：
  - 在 `WallpaperConfig` 新增持久化布尔字段 `debug_log`（默认 `false`），并在侧边栏“设置”抽屉底部新增“调试 → 开启 DeBUG 日志”开关及 C ABI 查询/启动预读接口（`nekomote_wallpaper_debug_log`、`nekomote_read_panel_debug_log`）。
  - **关闭态零开销**：关闭时不创建 `logs/` 目录与日志文件、不重定向 `stderr`、不启动后台线程，零磁盘 I/O。
  - **开启态全链路日志采集**：开启瞬间（含启动前已开启及运行中热切换）在 `<exe_dir>/logs/nekomote_YYYYMMDD_HHMMSS.log` 创建带毫秒级时间戳的 UTF-8 日志文件（自动轮转保留最近 10 份），通过匿名管道无阻塞接管全局 `stderr`（覆盖 Vulkan / DComp / WASAPI / 会话监听 / 控制器），并记录硬件与角色状态快照、角色/背景/显示/显卡热切换、遮挡与外部窗口拖动事件、Gear 1/2 交换链切换、未处理崩溃异常与每 5 秒性能心跳（实际 FPS、各分层脏帧计数、跳过帧数、内存工作集与音频状态）。
- **统一外置资源中文名配置文件（`assets/names.json`）**：
  - 在 `AssetCatalog::scan` 中引入统一根目录配置文件 `assets/names.json`，集中外置 `character_groups`（打破原硬编码限制，新增角色分组无需重编程序）、`characters`、`backgrounds`（同时支持带 `.png` 与不带 `.png` 键名）与 `dynamic_backgrounds` 的简体中文名称；自动兼容 Windows 记事本 UTF-8 BOM 并完全向下兼容旧版分散字典文件与 `meta.json`。
  - 已为外置资源目录 `D:\MFiles\NekoDesktop\assets\names.json` 生成全量中文名称映射（覆盖全部 8 个角色分组、195 个角色变体、16 张静态背景与 35 组动态背景）。

---

## [0.7.3] - 2026-11-23

### 互动期 GPU 占用根治重构（多控件独立视觉层 + 锚定紧凑拖拽档）与外部窗口拖拽视线跟随恢复
- **三方实机压测与五大根因精确定位**（对比 11 月 19 日 `3df5ec9` 基准、旧版 `ed53b1f` 与新架构，`2560×1600 @ 180Hz` RTX 5060 + AMD 610M）：
  - 实测证实 DirectComposition 分层架构方向正确（稳态 DWM 占用比 19 日原生 `VK_KHR_win32_surface` 低 3×–7×），互动期进程与 DWM 占用暴增源于五个具体实现缺陷：（1）`panel_.sidebar.open` 将角色亚像素门控永久锁死在 `0.04 px` 满刷；（2）单一全屏 `ui_visual` 在侧边栏展开时裁剪包络跨度达 `1.78M` 透明像素直接覆盖角色，导致 DWM 每帧重度 Alpha 混合；（3）拖动侧边栏逐帧重绘并上传整张 `2560×1600` 虚拟表面；（4）拖拽角色档（Gear 2）创建 `2560×1600` 全屏交换链触发 WDDM CASO 16.4 MB 跨卡整帧拷贝；（5）角色 4 槽轮询导致脏区膨胀为 4 帧历史并集，且外部窗口拖拽时提前 `return` 阻断了视线跟随。
- **独立三控件视觉层与平移不变零拷贝拖动（`UiRenderer` + `DCompVkPresenter`）**：
  - 彻底移除全屏 `IDCompositionVirtualSurface` 与 `Trim()` 抖动，将 UI 拆分为 3 个独立紧贴 `IDCompositionSurface` 视觉层：`0 = FPS 浮层 (~128×64)`、`1 = 浮动开关图标 (~64×64)`、`2 = 侧边控制面板 (~320×928)`（省去约 30 MB 显存，与角色区域零透明重叠）。
  - 在 `UiRenderer::check_layered_slots` 中实现**平移不变比对**：拖动侧边栏或开关图标期间 `content_dirty == 0 && offset_dirty == 1`，主进程与渲染管线实现 **0 次 Vulkan 绘制、0 次 Blit、0 次 `BeginDraw/EndDraw`**，仅提交精确整数 `SetOffsetX/Y` + `Commit()`。
- **角色拖拽档升级为“锚定紧凑整数偏移 `PREMULTIPLIED` 交换链”与最小脏区槽复用**：
  - Gear 2 不再升级为 `2560×1600` 全屏交换链，而是保持 `+128 px` 余量、`64 px` 对齐的紧凑透明交换链锚定在 `(0, 0)`，将角色刚体拖拽位移 `(dx, dy)` 从本地顶点剥离到视觉层精确整数 `SetOffsetX/Y`：在保证 `0.000 px` 零壁纸扭曲、零抽动、零双线性滤波的同时，将拖拽档显存与跨卡带宽压缩 4×，且纯拖拽平移亚帧达到 **`char_dirty == 0`**（0 绘制 0 拷贝）。
  - 解除 `sidebar.open` 对角色门控的锁定（互动 `0.20 px` / `250 ms` 窗口，静置 `0.50 px`），将共享槽获取策略改为优先复用 `stale_rect` 面积最小的空闲槽（避免 4 帧脏区膨胀）。
- **恢复拖动外部窗口时的实时视线跟随**：
  - 在 `Host::Impl::flush_coalesced_pointer` 中保留外部窗口拖拽隐藏输入盾逻辑的同时，始终转发 `forward_gaze_position(pt)` 保持角色眼睛平滑追踪窗口拖动光标，并将外部窗口拖拽期帧率上限设为 `30 FPS` 兼顾跟手顺滑与低占用。
- **实机 A/B 验证结果（`2560×1600`、`--ui-open` 开启侧边栏、RTX 5060）**：
  - `60 FPS`：`DWM_AMD` 由 `22.7%–23.2%`（19 日版）/ `11.2%–11.8%`（旧版）降至 **`5.5%–5.8%`**；`Neko_NV3D` 降至 **`3.7%–7.2%`**，独显驻留 `P8 (337–435 MHz, 5.3–6.6 W)`。
  - `180 FPS`：`DWM_AMD` 在悬停/拖拽角色/拖拽侧边栏期间由 `37.0%–41.4%` 骤降至 **`11.1%–12.3%`**（降幅 **3.0×–3.6×**）；`Neko_NV3D` 由 `16.4%–17.2%` 降至 **`6.6%–9.8%`**，`Neko_AMD` 由 `14.3%–15.5%` 降至 **`4.3%–6.6%`**，拖动侧边栏整卡功耗降至 **`6.85 W`**。

---

## [0.7.2] - 2026-11-22

### 角色拖拽画面零扭曲重构与窗口拖拽 GPU 降载优化
- **双档无闪烁原子交换链架构（根治拖拽角色时周围壁纸扭曲与角色抽动）**：
  - 定位根因：旧版紧凑 `DXGI_ALPHA_MODE_IGNORE`（含内联壁纸底图）交换链在拖拽角色时每隔 `64px` 离散跳变表面坐标，且主线程 `char_visual->SetOffsetX/Y` + `Commit()` 与异步 `Present1()` 存在跨通道时序竞争，导致内联底图框超前错位引发周围壁纸剪切扭曲与角色回弹抽动；同时实测纯全屏单层交换链会触发 WDDM CASO 整屏跨卡拷贝，连续亚像素浮点 `SetOffsetX/Y` 会迫使核显 DWM 退回 4-tap 双线性滤波。
  - **严格不变量**：任意已绑定至 `char_visual` 的交换链在其整个生命周期内**永不二次调用 `SetOffsetX/Y`**（彻底清零 DXGI 与 DComp 跨通道异步错位）。
  - **稳态紧凑档（Gear 1）<-> 拖拽全画布档（Gear 2）无闪烁原子交接**：平时 99.9% 时间运行于整数对齐紧凑 `DXGI_ALPHA_MODE_IGNORE` 交换链；触发角色拖拽瞬间（及松手后 `350 ms` 缓冲期）保留旧交换链句柄直至新全画布 `{0, 0, w, h}` 交换链完成首帧 `Present(0, 0)`，随后在单次 DComp 事务中原子提交 `SetOffset(0, 0) + SetContent(new_sc)`，拖拽全程零 `Commit()`、局部恢复底图 `char_backdrop_rect` 并配合施密特双阈值同相复位门控（触发阈值 `0.50 px` / 收纳阈值 `0.04 px`）与每槽独立 `stale_rect` 追踪。
- **外部桌面窗口与内部 UI 侧边栏拖拽 GPU 异常高占用治理**：
  - **外部窗口拖拽避让**：在壁纸与桌宠双模式下监听 `EVENT_SYSTEM_MOVESIZESTART / END`（含窗口销毁与松键超时自愈），外部窗口拖拽或按住鼠标按键框选桌面期间暂停无效后台视线重绘并将帧率平滑节流至 `20 FPS`，同时将 `InputShieldWorker` 的 `1/255` Alpha 命中表面固定创建在原生显示核显上（消除跨卡共享表面开销）。实测 `180 Hz` 下拖拽外部窗口时 `RTX 5060` 稳定驻留最低功耗 **`P8（405 MHz，~5.5 W）`**。
  - **内部控制面板拖拽双槽异步化与免 `Trim` 滞回裁剪**：将 `ui_slots` 与 `bg_slots` 升级为双缓冲异步槽池，消除主线程 `drain_present_worker()` 同步排空停顿；UI 拖动或展开动画期间采用 `256px` 桶 `+128px` 滞回 `SetClip` 并暂停调用 `IDCompositionVirtualSurface::Trim` 虚拟页表回收，静止收敛后再按需裁剪回收。

---

## [0.7.1] - 2026-11-22

### 独显跨卡呈现与鼠标移动防卡顿架构重构
- **新增 `DCompVkPresenter` 三层 DirectComposition 增量跨卡呈现架构（大幅降低独显与 DWM GPU 占用并根治边界掉帧）**：
  - 彻底弃用 NVIDIA Optimus 下不支持硬件翻转且与鼠标光标精灵锁冲突的原生 `VK_KHR_win32_surface` + `WS_EX_LAYERED`（`SetLayeredWindowAttributes` GDI 重定向表面），改用 `VK_KHR_external_memory_win32` + 双单向 `VK_KHR_external_semaphore_win32` 硬件时间轴信号量与独立异步 `Present` 工作线程，将壁纸窗口切换为 `WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT` + `WS_DISABLED`。
  - **三层视觉树拆分、不透明遮挡剔除与时空自适应多瓦片合成**：
    1. 将全屏壁纸拆分为 `bg_visual`（`IDCompositionSurface` 静态背景层，稳态 `0 FPS`，消除每帧全屏 4K 壁纸重采样与跨卡传输）、`char_visual`（`64px` 档位紧凑 3 缓冲 `DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL` 交换链）与 `ui_visual`（`IDCompositionVirtualSurface` 稀疏虚拟表面 + `IDCompositionVisual::SetClip` 32px 对齐硬件裁剪框 + 按需 `Trim`，消除全屏透明层与角色区域重叠过绘制）；
    2. **借鉴 Chromium `SwapChainPresenter` 不透明底图内联（Opaque Backdrop Inlining）**：壁纸模式下在独显端维护静态背景缓存（`bg_cache_image`），绘制角色前微秒级贴入对应矩形底图，使 `char_visual` 启用 `DXGI_ALPHA_MODE_IGNORE` 触发 DWM 前向不透明遮挡剔除，免除核显每帧采样底层壁纸与 Alpha 混合；
    3. **借鉴 WebRender / Pixman 瓦片网格非重叠多脏矩形合并（`Present1` `pDirtyRects`）与感知亚像素门控**：将角色表面划分为最多 `32×32` 瓦片网格并合并生成最多 12 个严格两两不重叠（Zero-Overlap）的脏矩形提交至 `Present1`，按独立 `MaskId` 追踪蒙版脏状态；互动/触摸反应/语音口型期启用 `0.04 px` 满 `180 Hz` 零延迟呈现，非互动静置待机期对比上次呈现顶点启用 `0.50 px` 半像素感知门控，消除呼吸亚像素微颤引发的跨卡唤醒风暴。实测 `2560×1600 @ 180Hz` 混合显卡下 `dwm.exe` 核显 3D 占用由最初 `74.27%` 进一步降至 `~10.6%–11.8%`（仅比 Windows 空载桌面基线高 `~3.6%–4.7%`），独显整卡功耗与空载持平。
- **独立线程 DirectComposition 输入拦截层与屏外停泊（根治高刷互动帧率抖动）**：移除对象级 `SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE)` 与 `RIDEV_INPUTSINK`（`WM_INPUT`）；新增 `InputShieldWorker` 独立输入工作线程与 `256×256` `WS_EX_NOREDIRECTIONBITMAP` DirectComposition `1/255` Alpha 拦截窗，未悬停角色时采用屏外停泊（`-32000, -32000`）替代反复 `SW_HIDE / SWP_SHOWWINDOW` 重建 DWM 视觉树，将互动期间 1000Hz 鼠标消息与事件驱动遮挡扫描 100% 隔离出 Vulkan 渲染主线程，并对高刷拖拽平移差值补偿与滚轮/滑块配置落盘做防抖合并。
- **高刷（`> 60 FPS`）稳帧锁相与 E-mote 亚帧平滑插值**：
  - 显式关闭活跃壁纸进程的 Windows 11 `PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION`（`0x4`）与后台降频（遮挡暂停时自动恢复 `EcoQoS`），解决非前台 GUI 窗口在设置超过 60 帧时被内核强制合并至 `15.625 ms`（`64 Hz`）造成帧率剧烈跳变的问题。
  - 引入 E-mote（`emoteplayer.js`）同款余数保相节流算法（`finished_now - (behind % period) + period`）、单次武装 `SetWaitableTimer` + 末尾 `350 µs` 精确卡点，消除单帧微超时被腰斩至半帧率或中途消息重设定时器的抖动。
  - 在 `> 60 FPS` 实时壁纸模式下新增 60Hz 作者帧亚帧顶点平滑插值（`SubtickInterpolator`），对连续网格顶点按亚帧进度插值、离散贴图切换自动吸附、用户拖拽零延迟对齐，兼顾真 120Hz/180Hz 顺滑观感与均匀帧耗时。
- **无限制帧率对齐屏幕物理刷新率与实时音频保护**：枚举显示器真实物理刷新率（`dmDisplayFrequency`，如 `180 Hz`）为“无限制”档位自动封顶，停用 WDDM 可分页显存逐次提交驻留性校验，并为 `WASAPI` 播放线程接入 Windows MMCSS（`Pro Audio`）实时调度优先级。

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
