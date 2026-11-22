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

// 基于 Vulkan 1.4 外部显存/双单向时间轴信号量 + D3D11.4 + 双档无闪烁三层 DirectComposition 视觉树的异步呈现器：
// 1. bg_visual (IDCompositionSurface): 静态背景 0 FPS 驻留，消除每帧全屏 4K 壁纸重采样与跨卡传输；
// 2. char_visual (稳态整数对齐紧凑 IGNORE 底图内联 <-> 拖拽期全画布 (0,0) 原子切换 + Present1 非重叠脏瓦片):
//    任意已绑定交换链在其生命周期内永不调用 SetOffsetX/Y（彻底根治 DXGI 与 DComp 跨通道异步引发的背景扭曲与角色抽动），
//    档位切换通过先 Present(0,0) 后单事务 Commit(SetOffset+SetContent) 实现零闪烁原子交接；
// 3. ui_visual (双槽异步 IDCompositionVirtualSurface + 交互期免 Trim 滞回裁剪):
//    控件平时 0 FPS / 4 Hz 极小脏块驻留，拖动侧边栏期间零同步等待且免除逐帧虚拟页表 Trim 抖动。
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
