#pragma once

#if defined(NEKOMOTE_HAS_VULKAN)

#include <nekomote/abi.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <string_view>

namespace nekomote::win32
{

// 基于 Vulkan 1.4 外部显存/双单向时间轴信号量 + D3D11.4 + 独立控件层与双档无闪烁角色层 DirectComposition 视觉树的异步呈现器：
// 1. bg_visual (IDCompositionSurface): 静态背景 0 FPS 驻留，消除每帧全屏 4K 壁纸重采样与跨卡传输；
// 2. char_visual (稳态紧凑不透明底图内联 <-> 拖拽期锚定紧凑透明整数偏移):
//    稳态档终生不调用 SetOffsetX/Y，开启 DWM 前向遮挡剔除；拖拽档保持紧凑尺寸透明表面并纯整数 SetOffsetX/Y，
//    纯拖拽平移零重绘、零全屏 PCIe 拷贝、零壁纸扭曲、零角色抽动；档位切换采用先 Present(0,0) 后单事务 Commit 无闪烁交接；
// 3. ui_visuals[3] (FPS浮层 / 浮动开关图标 / 侧边控制面板 三个独立紧贴 IDCompositionSurface):
//    彻底消除单张全屏透明虚拟表面覆盖角色造成的 DWM 过绘制，且拖动侧边栏/图标时 0 重绘 0 拷贝仅整数 SetOffsetX/Y。
class DCompVkPresenter
{
  public:
    DCompVkPresenter();
    ~DCompVkPresenter() noexcept;

    DCompVkPresenter(const DCompVkPresenter&) = delete;
    DCompVkPresenter& operator=(const DCompVkPresenter&) = delete;

    void init(HWND hwnd, std::string_view pci_selector, bool transparent_alpha);
    void destroy() noexcept;

    // 当 explorer.exe 重启重建桌面子窗口时，无损将现有三层 DirectComposition 视觉树重新挂载至新窗口。
    bool replace_window(HWND new_hwnd) noexcept;

    bool wait_ready() noexcept;

    // 传统整帧接口（用于离屏 --capture 截图诊断与单元验证测试）。
    bool begin_frame(int width, int height, bool present, nekomote_vk_target* out_target) noexcept;
    int present() noexcept;
    bool capture(int width, int height, std::uint8_t* pixels) noexcept;

    // 三层 DirectComposition 增量合成接口（正式壁纸与桌宠高刷低功耗路径）。
    int poll_async_status() noexcept;
    bool begin_layered_frame(int width, int height, const nekomote_vk_layer_plan& plan,
                             nekomote_vk_target* out_target) noexcept;
    void record_bg_blit() noexcept;
    void record_clear_rect(nekomote_vk_rect screen_rect) noexcept;
    void record_prepare_char_backdrop(nekomote_vk_rect backdrop_rect) noexcept;
    void record_char_blit(nekomote_vk_rect char_surface_rect,
                          nekomote_vk_rect char_dirty_rect) noexcept;
    void record_ui_layer_blit(std::size_t layer_index, nekomote_vk_rect layer_rect) noexcept;
    int present_layered(const nekomote_vk_layer_plan& plan) noexcept;

    VkInstance instance() const noexcept;
    VkPhysicalDevice physical_device() const noexcept;
    VkDevice device() const noexcept;
    VkQueue graphics_queue() const noexcept;
    std::uint32_t graphics_family() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nekomote::win32

#endif // NEKOMOTE_HAS_VULKAN
