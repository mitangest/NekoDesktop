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

// 基于 Vulkan 1.4 外部显存/时间轴信号量 + D3D11.4 + DirectComposition (DXGI_SWAP_EFFECT_FLIP_DISCARD)
// 的零 GDI 重定向呈现器：彻底绕开 NVIDIA Optimus 下 VK_KHR_win32_surface 与 WS_EX_LAYERED 在滑动鼠标时的
// 跨显卡合成锁争用与掉帧卡顿，利用 WDDM 3.x 硬件跨适配器扫描输出 (CASO) 实现丝滑呈现。
class DCompVkPresenter
{
public:
    DCompVkPresenter();
    ~DCompVkPresenter() noexcept;

    DCompVkPresenter(const DCompVkPresenter&) = delete;
    DCompVkPresenter& operator=(const DCompVkPresenter&) = delete;

    void init(HWND hwnd, std::string_view pci_selector, bool transparent_alpha);
    void destroy() noexcept;

    // 当 explorer.exe 重启重建桌面子窗口时，无损将现有 DirectComposition 视觉树重新挂载至新窗口。
    bool replace_window(HWND new_hwnd) noexcept;

    bool wait_ready() noexcept;
    bool begin_frame(int width, int height, bool present, nekomote_vk_target* out_target) noexcept;
    // 返回 0: 成功, 1: 需稍后重试, -1: 设备丢失/致命错误需重建
    int present() noexcept;
    bool capture(int width, int height, std::uint8_t* pixels) noexcept;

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
