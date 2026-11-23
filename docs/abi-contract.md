# C ABI 接口契约规范 (`abi.h` v0.7.0)

本文档定义 `include/nekomote/abi.h` 的二进制与源码边界规范。`adapters/win32`、`apps/player`、`apps/preview` 等全部宿主均严格通过该纯 C 接口驱动引擎，确保核心运行时、资源管理与窗口平台完全解耦。

---

## 1. 核心边界准则

1. **零 C++ ABI 跨越**：边界上不传递任何 STL 容器、C++ 异常或类布局；所有对象均以不透明句柄（Opaque Pointer）表示，由配对的 `*_destroy` 释放。
2. **统一错误处理**：
   - 可能失败的操作统一返回 `nekomote_error`（`int32_t`，成功为 `NEKOMOTE_OK = 0`）；创建句柄的函数失败时返回 `NULL`。
   - 诊断信息为**线程局部（Thread-Local）**状态：失败后可在同一线程调用 `nekomote_last_error()` 与 `nekomote_error_message()` 获取 UTF-8 详情字符串（有效期至同线程下一次 ABI 调用）。
   - 超出枚举声明范围的参数一律拒绝并返回 `NEKOMOTE_ERROR_INVALID_INPUT`，绝不静默截断。
3. **非拥有视图生命周期**：
   - `nekomote_session_frame()` 与 `nekomote_session_background_frame()` 返回的顶点/索引/命令指针借用自会话内部缓冲，在下次变更该会话状态（如 `advance`、`prepare_frame`、`reset`、`pointer_*`）前有效。
   - `nekomote_wallpaper_character_name()` 等目录查询返回的 `const char*` 有效至同一 `nekomote_wallpaper` 实例上的下一次名称查询调用。

---

## 2. 线程模型与 GPU 围栏同步契约

### 2.1 单线程串行所有权
- 每个 `nekomote_wallpaper` 或 `nekomote_session` 实例由**单一宿主线程（图形/UI 线程）串行调用**。
- 引擎内部的异步工作（候选角色 CPU 模型/纹理预加载线程、后台 `WASAPI` 音频播放线程、旧音频设备异步回收任务）完全封装在实例内部，由 `nekomote_wallpaper_advance()` 在宿主线程安全轮询合并。

### 2.2 Vulkan 1.4 借用设备与帧目标契约
使用 `nekomote_wallpaper_create_vk(nekomote_vk_device_context)` 时：
1. **设备生命周期**：宿主负责创建并持有 `VkInstance`、`VkPhysicalDevice`、`VkDevice`、`VkQueue` 与交换链；销毁顺序必须保证**先调用 `nekomote_wallpaper_destroy(wp)` 释放全部纹理/缓冲/管线，再销毁宿主的 `VkDevice`**。
2. **帧间围栏等待责任**：宿主自行管理帧提交围栏（`VkFence`）。在调用任何可能修改或释放 GPU 资源的接口（包括每帧的 `nekomote_wallpaper_advance`、`set_output_size`、`set_output_available`、`switch_*` 及 `destroy`）之前，**宿主必须已确保上一帧提交的命令缓冲执行完毕**（例如 `vk_host_c_wait_ready`）。
3. **单帧目标绑定**：
   - `nekomote_wallpaper_advance()` 会清空上一帧的目标绑定并推进角色切换/批量纹理上传。
   - 宿主随后调用 `vkBeginCommandBuffer`，将目标颜色附件（`VK_FORMAT_R8G8B8A8_UNORM`，采样数 `1`）转换至 `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`（位于动态渲染通道外部），并通过 `nekomote_wallpaper_set_vk_target()` 传入当前帧的 `VkCommandBuffer` 与 `VkImageView`。
   - 紧接着依次调用 `nekomote_wallpaper_render_frame()` 与 `nekomote_wallpaper_render_ui()` 向同一命令缓冲录制 Dynamic Rendering 绘制指令，最后由宿主结束命令缓冲并提交呈现。

---

## 3. 高阶壁纸实例 (`nekomote_wallpaper`) 典型调用时序

```c
/* 1. 初始化 */
nekomote_wallpaper* wp = nekomote_wallpaper_create_vk(vk_ctx);
nekomote_wallpaper_set_config_path(wp, "D:/MFiles/NekoDesktop/config/win32.panel.json");
nekomote_wallpaper_set_output_size(wp, width, height);
nekomote_wallpaper_set_assets_dir(wp, "D:/MFiles/NekoDesktop/assets");
nekomote_wallpaper_set_exit_enabled(wp, 1);
nekomote_wallpaper_load_initial(wp);

/* 2. 主循环每帧渲染 */
vk_host_c_wait_ready(&vk_host);                  /* 确保上一帧 GPU 命令已完成 */
nekomote_wallpaper_advance(wp, dt);              /* 推进动画、轮询异步角色切换与音频同步 */

nekomote_vk_target target;
if (vk_host_c_begin_frame(&vk_host, width, height, 1, &target) == 0) {
    nekomote_wallpaper_set_vk_target(wp, target);
    nekomote_wallpaper_render_frame(wp);         /* 录制背景与角色（含跨角色淡入淡出） */
    nekomote_wallpaper_render_ui(wp, (float)dt); /* 录制浮动按钮、侧边控制面板与 FPS 浮层 */
    vk_host_c_present(&vk_host);                 /* 提交队列并呈现至交换链 */
}

/* 3. 退出清理 */
vkDeviceWaitIdle(vk_host.device);
nekomote_wallpaper_destroy(wp);
vk_host_c_destroy(&vk_host);
```

---

## 4. 桌面宿主专用扩展接口速查

| 函数名 | 用途 |
| :--- | :--- |
| `nekomote_wallpaper_hit_test(wp, x, y)` | 无副作用命中检测，返回 `NEKOMOTE_HIT_NONE`、`NEKOMOTE_HIT_CHARACTER` 或 `NEKOMOTE_HIT_UI`，供桌面透明输入拦截层与桌宠鼠标穿透判断 |
| `nekomote_wallpaper_set_output_available(wp, available)` | 通知宿主屏幕可用性（锁屏、休眠、显示器断开或被全屏应用遮挡时传 `0`，恢复可见时传 `1`），独立于用户的手动暂停状态 |
| `nekomote_wallpaper_needs_render(wp)` | 查询暂停期间是否有未呈现的 UI 动画或画面变更，允许宿主在静态暂停态进入低频休眠等待 |
| `nekomote_wallpaper_set_transparent_background(wp, 1)` | 开启无背景时的全透明清屏（`{0,0,0,0}` 预乘 Alpha），供 `--mode mascot` 桌宠悬浮层使用 |
| `nekomote_wallpaper_set_host_outputs` / `set_host_gpus` | 向侧边栏设置抽屉注入宿主枚举到的物理显示器与 Vulkan 显卡列表 |
| `nekomote_wallpaper_poll_output_selection` / `poll_gpu_selection` | 轮询用户在设置面板中点击切换的新屏幕或显卡索引 |
| `nekomote_wallpaper_get_ui_view` / `set_ui_view` | 在热切换显卡重建实例前后保存与无感恢复侧边栏展开抽屉与滚动条位置 |
| `nekomote_read_panel_host_preferences` | 在宿主创建窗口与 Vulkan 设备之前，提前从 `panel.json` 读取用户上次保存的目标屏幕与显卡选择器 |
| `nekomote_wallpaper_set_exit_enabled` / `poll_exit_request` | 在侧边栏底部启用“退出程序”按钮，并在主循环轮询用户触发的安全退出信号 |
| `nekomote_wallpaper_min_fps(wp)` | 查询用户在控制面板设置抽屉中配置的自适应最低帧率下限（`15 ~ 120`，默认 `45`） |
| `nekomote_wallpaper_debug_log` / `nekomote_read_panel_debug_log` | 查询实时 DeBUG 运行日志开关状态，及启动创建显卡设备前预读 `panel.json` 中持久化的 `debug_log` 开关 |
| `nekomote_wallpaper_prepare_vk_layers` / `record_vk_*` | 多层 DirectComposition 增量合成接口：输出 `nekomote_vk_layer_plan`（含双档角色模式 `char_drag_mode`、角色表面矩形 `char_surface_rect`、绑定时整数偏移 `char_visual_x/y`、`char_offset_dirty`、局部底图恢复区 `char_backdrop_rect`、非重叠脏瓦片数组 `char_dirty_rects` 及 3 个独立 UI 控件层 `ui_layers[3]`），按需录制静态背景层、角色增量脏区层与各独立 UI 层（`nekomote_wallpaper_record_vk_ui_layer`）绘制命令 |
