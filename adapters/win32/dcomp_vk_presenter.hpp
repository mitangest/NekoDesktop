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

// 基于 Vulkan 1.4 外部显存/双单向时间轴信号量 + D3D11.4 + 三层 DirectComposition 视觉树的异步呈现器：
// 1. bg_visual (IDCompositionSurface): 静态背景 0 FPS 驻留，消除每帧全屏 4K 壁纸重采样与跨卡传输；
// 2. char_visual (FLIP_SEQUENTIAL + Present1 运动脏区): 紧凑角色表面 + 异步呈现线程，根治混合显卡 DWM 高占用与 MPO 掉帧；
// 3. ui_visual (IDCompositionVirtualSurface): 控件与 FPS 浮层仅在内容跳变时局部更新（空闲 0 FPS / FPS 计数 4 Hz）。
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

    // 传统单层帧接口（用于离屏 --capture 截图诊断与单元验证测试）。
    bool begin_frame(int width, int height, bool present, nekomote_vk_target* out_target) noexcept;
    int present() noexcept;
    bool capture(int width, int height, std::uint8_t* pixels) noexcept;

    // 三层 DirectComposition 增量合成接口（正式壁纸与桌宠高刷低功耗路径）。
    int poll_async_status() noexcept;
    bool begin_layered_frame(int width, int height, const nekomote_vk_layer_plan& plan,
                             nekomote_vk_target* out_target) noexcept;
    void record_bg_blit() noexcept;
    void record_clear_rect(nekomote_vk_rect screen_rect) noexcept;
    void record_prepare_char_backdrop(nekomote_vk_rect char_surface_rect) noexcept;
    void record_char_blit(nekomote_vk_rect char_surface_rect) noexcept;
    void record_ui_blit(nekomote_vk_rect ui_dirty_rect) noexcept;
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
