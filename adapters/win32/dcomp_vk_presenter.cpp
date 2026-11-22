#include "dcomp_vk_presenter.hpp"

#if defined(NEKOMOTE_HAS_VULKAN)

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <d3d11_4.h>
#include <dcomp.h>
#include <dxgi1_5.h>
#include <vulkan/vulkan_win32.h>
#pragma GCC diagnostic pop

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace nekomote::win32
{
namespace
{

constexpr std::uint64_t kGpuWaitNs = 5'000'000'000ULL;
constexpr std::size_t kSharedSlotCount = 4;

template <typename T>
void safe_release(T*& ptr) noexcept
{
    if (ptr)
    {
        ptr->Release();
        ptr = nullptr;
    }
}

using NekomoteD3dkmtHandle = UINT;
struct NekomoteD3dkmtOpenAdapterFromLuid
{
    LUID adapter_luid;
    NekomoteD3dkmtHandle adapter;
};
struct NekomoteD3dkmtCloseAdapter
{
    NekomoteD3dkmtHandle adapter;
};
struct NekomoteD3dkmtQueryAdapterInfo
{
    NekomoteD3dkmtHandle adapter;
    UINT type;
    void* private_driver_data;
    UINT private_driver_data_size;
};
struct NekomoteD3dkmtAdapterAddress
{
    UINT bus_number;
    UINT device_number;
    UINT function_number;
};
using PfnD3dkmtOpenAdapterFromLuid = LONG(WINAPI*)(NekomoteD3dkmtOpenAdapterFromLuid*);
using PfnD3dkmtQueryAdapterInfo = LONG(WINAPI*)(const NekomoteD3dkmtQueryAdapterInfo*);
using PfnD3dkmtCloseAdapter = LONG(WINAPI*)(const NekomoteD3dkmtCloseAdapter*);

bool read_luid_pci(const LUID& luid, char out[32]) noexcept
{
    HMODULE gdi = ::GetModuleHandleW(L"gdi32.dll");
    if (!gdi)
        gdi = ::LoadLibraryW(L"gdi32.dll");
    if (!gdi)
        return false;

    PfnD3dkmtOpenAdapterFromLuid open_fn = nullptr;
    PfnD3dkmtQueryAdapterInfo query_fn = nullptr;
    PfnD3dkmtCloseAdapter close_fn = nullptr;
    FARPROC raw_open = ::GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
    FARPROC raw_query = ::GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    FARPROC raw_close = ::GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!raw_open || !raw_query || !raw_close)
        return false;
    std::memcpy(&open_fn, &raw_open, sizeof(open_fn));
    std::memcpy(&query_fn, &raw_query, sizeof(query_fn));
    std::memcpy(&close_fn, &raw_close, sizeof(close_fn));

    NekomoteD3dkmtOpenAdapterFromLuid open_req{};
    open_req.adapter_luid = luid;
    if (open_fn(&open_req) != 0)
        return false;

    NekomoteD3dkmtAdapterAddress addr{};
    NekomoteD3dkmtQueryAdapterInfo qinfo{};
    qinfo.adapter = open_req.adapter;
    qinfo.type = 6U; // KMTQAITYPE_ADAPTERADDRESS
    qinfo.private_driver_data = &addr;
    qinfo.private_driver_data_size = sizeof(addr);
    const LONG qstatus = query_fn(&qinfo);

    NekomoteD3dkmtCloseAdapter close_req{open_req.adapter};
    (void)close_fn(&close_req);

    if (qstatus != 0 || addr.device_number > 31U || addr.function_number > 7U)
        return false;
    const unsigned domain = (addr.bus_number >> 8U) & 0xffffU;
    const unsigned bus = addr.bus_number & 0xffU;
    std::snprintf(out, 32, "pci:%04x:%02x:%02x.%x", domain, bus, addr.device_number,
                  addr.function_number);
    return true;
}

bool read_vk_pci_and_luid(VkPhysicalDevice pd, bool has_pci_ext, char out_pci[32], LUID& out_luid,
                          bool& out_luid_valid) noexcept
{
    VkPhysicalDeviceIDProperties id_props{};
    id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci_props{};
    pci_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
    if (has_pci_ext)
        id_props.pNext = &pci_props;

    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &id_props;
    vkGetPhysicalDeviceProperties2(pd, &props2);

    out_luid_valid = (id_props.deviceLUIDValid == VK_TRUE);
    if (out_luid_valid)
        std::memcpy(&out_luid, id_props.deviceLUID, sizeof(LUID));

    if (has_pci_ext)
    {
        std::snprintf(out_pci, 32, "pci:%04x:%02x:%02x.%x", pci_props.pciDomain, pci_props.pciBus,
                      pci_props.pciDevice, pci_props.pciFunction);
        return true;
    }
    if (out_luid_valid)
        return read_luid_pci(out_luid, out_pci);
    return false;
}

std::uint32_t find_vk_memory_type(VkPhysicalDevice pd, std::uint32_t filter,
                                  VkMemoryPropertyFlags flags) noexcept
{
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    for (std::uint32_t i = 0; i < mem.memoryTypeCount; ++i)
    {
        if ((filter & (1U << i)) != 0 && (mem.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    return 0xFFFFFFFFU;
}

void record_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_l, VkImageLayout new_l,
                    VkPipelineStageFlags2 extra_src_stage = VK_PIPELINE_STAGE_2_NONE) noexcept
{
    VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_NONE;
    VkPipelineStageFlags2 dst_stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 src_access = VK_ACCESS_2_NONE;
    VkAccessFlags2 dst_access = VK_ACCESS_2_NONE;

    switch (old_l)
    {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            src_access =
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            src_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            src_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            src_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:
            src_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            break;
        default:
            break;
    }
    switch (new_l)
    {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            dst_access =
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            dst_access = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            dst_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            dst_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:
            dst_stage = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            break;
        default:
            break;
    }

    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.srcStageMask = src_stage | extra_src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;

    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

} // namespace

struct DCompVkPresenter::Impl
{
    struct SharedSlot
    {
        ID3D11Texture2D* d3d_tex = nullptr;
        HANDLE nt_handle = nullptr;
        VkImage vk_image = VK_NULL_HANDLE;
        VkDeviceMemory vk_memory = VK_NULL_HANDLE;
        std::uint64_t d3d_done_value = 0;
        bool busy_in_present = false;
    };

    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    std::atomic<std::uint32_t> validation_errors{0};
    std::atomic<std::uint32_t> validation_warnings{0};

    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue graphics_queue = VK_NULL_HANDLE;
    std::uint32_t graphics_family = 0;
    LUID adapter_luid{};

    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence cpu_fence = VK_NULL_HANDLE;
    VkSemaphore vk_to_d3d_sem = VK_NULL_HANDLE;
    VkSemaphore d3d_to_vk_sem = VK_NULL_HANDLE;

    VkImage output_image = VK_NULL_HANDLE;
    VkDeviceMemory output_memory = VK_NULL_HANDLE;
    VkImageView output_view = VK_NULL_HANDLE;
    VkImageLayout output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    int output_w = 0;
    int output_h = 0;

    HWND hwnd = nullptr;
    bool transparent_alpha = false;
    bool allow_tearing = false;
    UINT present_flags = 0;

    IDXGIFactory5* dxgi_factory = nullptr;
    IDXGIAdapter1* dxgi_adapter = nullptr;
    ID3D11Device* d3d_device = nullptr;
    ID3D11DeviceContext* d3d_ctx = nullptr;
    ID3D11Device5* d3d_device5 = nullptr;
    ID3D11DeviceContext4* d3d_ctx4 = nullptr;
    ID3D11Fence* vk_to_d3d_fence = nullptr;
    HANDLE vk_to_d3d_nt = nullptr;
    ID3D11Fence* d3d_to_vk_fence = nullptr;
    HANDLE d3d_to_vk_nt = nullptr;
    HANDLE d3d_idle_event = nullptr;

    IDCompositionDevice* dcomp_device = nullptr;
    IDCompositionTarget* dcomp_target = nullptr;
    IDCompositionVisual* dcomp_visual = nullptr;
    IDXGISwapChain1* swapchain = nullptr;

    std::array<SharedSlot, kSharedSlotCount> slots{};
    int swap_w = 0;
    int swap_h = 0;
    std::size_t next_slot = 0;
    std::uint64_t vk_timeline_value = 0;
    std::uint64_t d3d_timeline_value = 0;

    // 独立异步 D3D11/DXGI 呈现工作线程：将跨卡 CopyResource 与 swapchain->Present() 彻底移出 Vulkan 渲染主线程，
    // 消除鼠标跨窗口边界改光标、划过桌面图标或 DWM 合成波动时 DXGI Present 阻塞渲染锁相环导致的瞬时掉帧。
    std::mutex present_mutex_;
    std::condition_variable present_cv_;
    std::condition_variable present_idle_cv_;
    std::thread present_worker_;
    int queued_slot = -1;
    std::uint64_t queued_vk_done = 0;
    bool present_worker_started = false;
    bool present_stopping = false;
    bool present_busy = false;
    std::atomic<int> async_present_status{0};

    bool pending = false;
    bool recording = false;
    bool present_frame = false;

    static VKAPI_ATTR VkBool32 VKAPI_CALL validation_callback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
        const VkDebugUtilsMessengerCallbackDataEXT* data, void* userdata) noexcept
    {
        auto* self = static_cast<Impl*>(userdata);
        if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
            self->validation_errors.fetch_add(1U, std::memory_order_relaxed);
        else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0)
            self->validation_warnings.fetch_add(1U, std::memory_order_relaxed);
        std::fprintf(stderr, "[dcomp_vk][validation] %s: %s\n",
                     (data && data->pMessageIdName) ? data->pMessageIdName : "vulkan",
                     (data && data->pMessage) ? data->pMessage : "");
        return VK_FALSE;
    }

    void start_present_worker()
    {
        std::lock_guard<std::mutex> lock(present_mutex_);
        if (present_worker_started)
            return;
        present_stopping = false;
        present_busy = false;
        queued_slot = -1;
        queued_vk_done = 0;
        async_present_status.store(0, std::memory_order_relaxed);
        present_worker_started = true;
        present_worker_ = std::thread([this] { present_thread_main(); });
    }

    void drain_present_worker() noexcept
    {
        std::unique_lock<std::mutex> lock(present_mutex_);
        if (!present_worker_started)
            return;
        if (queued_slot >= 0)
        {
            slots[static_cast<std::size_t>(queued_slot)].busy_in_present = false;
            queued_slot = -1;
            queued_vk_done = 0;
        }
        present_idle_cv_.wait(lock, [this] { return queued_slot < 0 && !present_busy; });
    }

    void stop_present_worker() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(present_mutex_);
            if (!present_worker_started)
                return;
            if (queued_slot >= 0)
            {
                slots[static_cast<std::size_t>(queued_slot)].busy_in_present = false;
                queued_slot = -1;
                queued_vk_done = 0;
            }
            present_stopping = true;
        }
        present_cv_.notify_all();
        if (present_worker_.joinable())
            present_worker_.join();
        std::lock_guard<std::mutex> lock(present_mutex_);
        present_worker_started = false;
        present_stopping = false;
        present_busy = false;
    }

    void present_thread_main() noexcept
    {
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        for (;;)
        {
            std::size_t slot_idx = 0;
            std::uint64_t vk_done_val = 0;
            {
                std::unique_lock<std::mutex> lock(present_mutex_);
                present_cv_.wait(lock, [this] { return present_stopping || queued_slot >= 0; });
                if (present_stopping)
                {
                    present_busy = false;
                    present_idle_cv_.notify_all();
                    break;
                }
                slot_idx = static_cast<std::size_t>(queued_slot);
                vk_done_val = queued_vk_done;
                queued_slot = -1;
                queued_vk_done = 0;
                present_busy = true;
            }

            int frame_rc = 0;
            std::uint64_t d3d_done = 0;
            SharedSlot& slot = slots[slot_idx];
            if (!swapchain || !d3d_ctx || !d3d_ctx4 || !vk_to_d3d_fence || !d3d_to_vk_fence ||
                !slot.d3d_tex)
            {
                frame_rc = -1;
            }
            else if (FAILED(d3d_ctx4->Wait(vk_to_d3d_fence, vk_done_val)))
            {
                frame_rc = -1;
            }
            else
            {
                ID3D11Texture2D* backbuf = nullptr;
                if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                                reinterpret_cast<void**>(&backbuf))) ||
                    !backbuf)
                {
                    frame_rc = -1;
                }
                else
                {
                    d3d_ctx->CopyResource(backbuf, slot.d3d_tex);
                    backbuf->Release();
                    d3d_done = ++d3d_timeline_value;
                    if (FAILED(d3d_ctx4->Signal(d3d_to_vk_fence, d3d_done)))
                        frame_rc = -1;
                }
            }

            if (frame_rc == 0)
            {
                const HRESULT hr = swapchain->Present(0, present_flags);
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG)
                {
                    std::fprintf(stderr, "[dcomp_vk] DXGI Present device lost: 0x%08lx\n",
                                 static_cast<unsigned long>(hr));
                    frame_rc = -1;
                }
                else if (FAILED(hr))
                {
                    std::fprintf(stderr, "[dcomp_vk] DXGI Present transient warning: 0x%08lx\n",
                                 static_cast<unsigned long>(hr));
                    frame_rc = 1;
                }
            }

            if (frame_rc != 0)
                async_present_status.store(frame_rc, std::memory_order_release);

            {
                std::lock_guard<std::mutex> lock(present_mutex_);
                if (d3d_done > 0)
                    slot.d3d_done_value = d3d_done;
                slot.busy_in_present = false;
                present_busy = false;
            }
            present_idle_cv_.notify_all();
        }
    }

    void wait_d3d_idle() noexcept
    {
        drain_present_worker();
        if (d3d_to_vk_fence && d3d_idle_event && d3d_timeline_value > 0)
        {
            if (d3d_to_vk_fence->GetCompletedValue() < d3d_timeline_value)
            {
                if (SUCCEEDED(
                        d3d_to_vk_fence->SetEventOnCompletion(d3d_timeline_value, d3d_idle_event)))
                    (void)::WaitForSingleObject(d3d_idle_event, 2000);
            }
        }
    }

    void destroy_shared_slots() noexcept
    {
        for (auto& s : slots)
        {
            if (s.vk_image && device)
                vkDestroyImage(device, s.vk_image, nullptr);
            if (s.vk_memory && device)
                vkFreeMemory(device, s.vk_memory, nullptr);
            if (s.nt_handle)
                ::CloseHandle(s.nt_handle);
            safe_release(s.d3d_tex);
            s = SharedSlot{};
        }
    }

    void destroy_swap_resources() noexcept
    {
        drain_present_worker();
        if (device)
            (void)vkDeviceWaitIdle(device);
        wait_d3d_idle();
        pending = false;
        recording = false;
        present_frame = false;
        async_present_status.store(0, std::memory_order_relaxed);

        destroy_shared_slots();
        if (dcomp_visual)
            (void)dcomp_visual->SetContent(nullptr);
        if (dcomp_device)
            (void)dcomp_device->Commit();
        safe_release(swapchain);
        swap_w = 0;
        swap_h = 0;
    }

    void destroy_all() noexcept
    {
        stop_present_worker();
        destroy_swap_resources();

        if (output_view && device)
            vkDestroyImageView(device, output_view, nullptr);
        if (output_image && device)
            vkDestroyImage(device, output_image, nullptr);
        if (output_memory && device)
            vkFreeMemory(device, output_memory, nullptr);
        output_view = VK_NULL_HANDLE;
        output_image = VK_NULL_HANDLE;
        output_memory = VK_NULL_HANDLE;
        output_w = output_h = 0;

        if (vk_to_d3d_sem && device)
            vkDestroySemaphore(device, vk_to_d3d_sem, nullptr);
        vk_to_d3d_sem = VK_NULL_HANDLE;
        if (d3d_to_vk_sem && device)
            vkDestroySemaphore(device, d3d_to_vk_sem, nullptr);
        d3d_to_vk_sem = VK_NULL_HANDLE;
        if (cpu_fence && device)
            vkDestroyFence(device, cpu_fence, nullptr);
        cpu_fence = VK_NULL_HANDLE;
        if (command_pool && device)
            vkDestroyCommandPool(device, command_pool, nullptr);
        command_pool = VK_NULL_HANDLE;
        commands = VK_NULL_HANDLE;

        if (device)
            vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;

        if (dcomp_target)
            (void)dcomp_target->SetRoot(nullptr);
        if (dcomp_device)
            (void)dcomp_device->Commit();
        safe_release(dcomp_visual);
        safe_release(dcomp_target);
        safe_release(dcomp_device);

        if (vk_to_d3d_nt)
        {
            ::CloseHandle(vk_to_d3d_nt);
            vk_to_d3d_nt = nullptr;
        }
        if (d3d_to_vk_nt)
        {
            ::CloseHandle(d3d_to_vk_nt);
            d3d_to_vk_nt = nullptr;
        }
        if (d3d_idle_event)
        {
            ::CloseHandle(d3d_idle_event);
            d3d_idle_event = nullptr;
        }
        safe_release(vk_to_d3d_fence);
        safe_release(d3d_to_vk_fence);
        safe_release(d3d_ctx4);
        safe_release(d3d_device5);
        safe_release(d3d_ctx);
        safe_release(d3d_device);
        safe_release(dxgi_adapter);
        safe_release(dxgi_factory);

        if (debug_messenger && instance)
        {
            auto destroy_fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
            if (destroy_fn)
                destroy_fn(instance, debug_messenger, nullptr);
            debug_messenger = VK_NULL_HANDLE;
            std::fprintf(stderr, "[dcomp_vk] validation errors=%u warnings=%u\n",
                         validation_errors.load(), validation_warnings.load());
        }
        if (instance)
            vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
        physical_device = VK_NULL_HANDLE;
        graphics_queue = VK_NULL_HANDLE;
        hwnd = nullptr;
    }

    bool ensure_output_image(int w, int h) noexcept
    {
        if (w == output_w && h == output_h && output_image != VK_NULL_HANDLE)
            return true;
        if (device)
            (void)vkDeviceWaitIdle(device);
        if (output_view)
            vkDestroyImageView(device, output_view, nullptr);
        if (output_image)
            vkDestroyImage(device, output_image, nullptr);
        if (output_memory)
            vkFreeMemory(device, output_memory, nullptr);
        output_view = VK_NULL_HANDLE;
        output_image = VK_NULL_HANDLE;
        output_memory = VK_NULL_HANDLE;

        VkImageCreateInfo img{};
        img.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img.imageType = VK_IMAGE_TYPE_2D;
        img.format = VK_FORMAT_R8G8B8A8_UNORM;
        img.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1U};
        img.mipLevels = 1;
        img.arrayLayers = 1;
        img.samples = VK_SAMPLE_COUNT_1_BIT;
        img.tiling = VK_IMAGE_TILING_OPTIMAL;
        img.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        img.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &img, nullptr, &output_image) != VK_SUCCESS)
            return false;

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, output_image, &req);
        const std::uint32_t mt =
            find_vk_memory_type(physical_device, req.memoryTypeBits,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == 0xFFFFFFFFU)
            return false;
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = mt;
        if (vkAllocateMemory(device, &alloc, nullptr, &output_memory) != VK_SUCCESS ||
            vkBindImageMemory(device, output_image, output_memory, 0) != VK_SUCCESS)
            return false;

        VkImageViewCreateInfo view{};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = output_image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(device, &view, nullptr, &output_view) != VK_SUCCESS)
            return false;

        output_w = w;
        output_h = h;
        output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
    }

    bool bind_dcomp_window(HWND target_hwnd) noexcept
    {
        if (!dcomp_device || !target_hwnd || !::IsWindow(target_hwnd))
            return false;
        if (dcomp_target)
        {
            (void)dcomp_target->SetRoot(nullptr);
            safe_release(dcomp_target);
        }
        if (!dcomp_visual)
        {
            if (FAILED(dcomp_device->CreateVisual(&dcomp_visual)) || !dcomp_visual)
                return false;
        }
        if (FAILED(dcomp_device->CreateTargetForHwnd(target_hwnd, TRUE, &dcomp_target)) ||
            !dcomp_target)
            return false;
        if (swapchain)
            (void)dcomp_visual->SetContent(swapchain);
        if (FAILED(dcomp_target->SetRoot(dcomp_visual)) || FAILED(dcomp_device->Commit()))
            return false;
        hwnd = target_hwnd;
        return true;
    }

    bool ensure_swapchain_and_slots(int w, int h) noexcept
    {
        if (w == swap_w && h == swap_h && swapchain != nullptr && slots[0].vk_image != VK_NULL_HANDLE)
            return true;
        if (!d3d_device || !dxgi_factory || !dcomp_device || !dcomp_visual)
            return false;

        destroy_swap_resources();

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = static_cast<UINT>(w);
        scd.Height = static_cast<UINT>(h);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 4;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        // 统一使用 PREMULTIPLIED 模式（壁纸不透明模式下输出 Alpha 恒为 1.0 视觉完全等价），
        // 使混合显卡跨适配器呈现稳定锁定在零拷贝 Composed: Flip 路径，彻底规避鼠标跨窗口边界或移至桌面时
        // DWM 在 Independent Flip (MPO 硬件叠加平面) 与 Composed 之间反复升降级引发的 15-30ms 掉帧。
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        scd.Flags = 0U;

        const HRESULT hr = dxgi_factory->CreateSwapChainForComposition(d3d_device, &scd, nullptr,
                                                                       &swapchain);
        if (FAILED(hr) || !swapchain)
        {
            std::fprintf(stderr, "[dcomp_vk] CreateSwapChainForComposition failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            return false;
        }
        present_flags = 0U;

        for (auto& slot : slots)
        {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
            if (FAILED(d3d_device->CreateTexture2D(&td, nullptr, &slot.d3d_tex)) || !slot.d3d_tex)
            {
                destroy_swap_resources();
                return false;
            }
            IDXGIResource1* res1 = nullptr;
            if (FAILED(slot.d3d_tex->QueryInterface(__uuidof(IDXGIResource1),
                                                    reinterpret_cast<void**>(&res1))) ||
                !res1)
            {
                destroy_swap_resources();
                return false;
            }
            const HRESULT hr_sh = res1->CreateSharedHandle(
                nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                &slot.nt_handle);
            res1->Release();
            if (FAILED(hr_sh) || !slot.nt_handle)
            {
                destroy_swap_resources();
                return false;
            }

            VkExternalMemoryImageCreateInfo ext_img{};
            ext_img.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
            ext_img.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

            VkImageCreateInfo img_ci{};
            img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            img_ci.pNext = &ext_img;
            img_ci.imageType = VK_IMAGE_TYPE_2D;
            img_ci.format = VK_FORMAT_B8G8R8A8_UNORM;
            img_ci.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1U};
            img_ci.mipLevels = 1;
            img_ci.arrayLayers = 1;
            img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
            img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            img_ci.usage =
                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(device, &img_ci, nullptr, &slot.vk_image) != VK_SUCCESS)
            {
                destroy_swap_resources();
                return false;
            }

            VkMemoryRequirements mreq{};
            vkGetImageMemoryRequirements(device, slot.vk_image, &mreq);
            const std::uint32_t mt = find_vk_memory_type(
                physical_device, mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt == 0xFFFFFFFFU)
            {
                destroy_swap_resources();
                return false;
            }

            VkMemoryDedicatedAllocateInfo ded{};
            ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            ded.image = slot.vk_image;

            VkImportMemoryWin32HandleInfoKHR imp{};
            imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
            imp.pNext = &ded;
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
            imp.handle = slot.nt_handle;

            VkMemoryAllocateInfo mai{};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.pNext = &imp;
            mai.allocationSize = mreq.size;
            mai.memoryTypeIndex = mt;
            if (vkAllocateMemory(device, &mai, nullptr, &slot.vk_memory) != VK_SUCCESS ||
                vkBindImageMemory(device, slot.vk_image, slot.vk_memory, 0) != VK_SUCCESS)
            {
                destroy_swap_resources();
                return false;
            }
            slot.d3d_done_value = 0;
        }

        if (FAILED(dcomp_visual->SetContent(swapchain)) || FAILED(dcomp_device->Commit()))
        {
            destroy_swap_resources();
            return false;
        }

        swap_w = w;
        swap_h = h;
        next_slot = 0;
        return true;
    }

    bool submit_recorded_frame(std::size_t* out_slot_index,
                               std::uint64_t* out_vk_signal_value) noexcept
    {
        if (out_slot_index)
            *out_slot_index = 0;
        if (out_vk_signal_value)
            *out_vk_signal_value = 0;
        if (!recording)
            return true;

        SharedSlot* active_slot = nullptr;
        std::size_t active_idx = 0;
        std::uint64_t wait_d3d_val = 0;
        if (present_frame)
        {
            {
                std::lock_guard<std::mutex> lock(present_mutex_);
                for (std::size_t attempt = 0; attempt < kSharedSlotCount; ++attempt)
                {
                    const std::size_t cand = (next_slot + attempt) % kSharedSlotCount;
                    if (!slots[cand].busy_in_present)
                    {
                        active_idx = cand;
                        next_slot = (cand + 1U) % kSharedSlotCount;
                        active_slot = &slots[cand];
                        wait_d3d_val = active_slot->d3d_done_value;
                        break;
                    }
                }
            }
            if (!active_slot)
            {
                drain_present_worker();
                std::lock_guard<std::mutex> lock(present_mutex_);
                active_idx = next_slot % kSharedSlotCount;
                next_slot = (active_idx + 1U) % kSharedSlotCount;
                active_slot = &slots[active_idx];
                wait_d3d_val = active_slot->d3d_done_value;
            }

            record_barrier(commands, output_image, output_layout,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            record_barrier(commands, active_slot->vk_image, VK_IMAGE_LAYOUT_UNDEFINED,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);

            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[0] = {0, output_h, 0};
            blit.srcOffsets[1] = {output_w, 0, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstOffsets[1] = {swap_w, swap_h, 1};
            vkCmdBlitImage(commands, output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           active_slot->vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_NEAREST);

            record_barrier(commands, active_slot->vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_GENERAL);
            record_barrier(commands, output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }

        if (vkEndCommandBuffer(commands) != VK_SUCCESS)
            return false;
        if (vkResetFences(device, 1, &cpu_fence) != VK_SUCCESS)
            return false;

        VkCommandBufferSubmitInfo cmd_info{};
        cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cmd_info.commandBuffer = commands;

        VkSemaphoreSubmitInfo wait_sem{};
        VkSemaphoreSubmitInfo signal_sem{};
        VkSubmitInfo2 si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cmd_info;

        std::uint64_t vk_done_val = 0;
        if (active_slot)
        {
            vk_done_val = ++vk_timeline_value;
            if (wait_d3d_val > 0)
            {
                wait_sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
                wait_sem.semaphore = d3d_to_vk_sem;
                wait_sem.value = wait_d3d_val;
                wait_sem.stageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
                si.waitSemaphoreInfoCount = 1;
                si.pWaitSemaphoreInfos = &wait_sem;
            }
            signal_sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            signal_sem.semaphore = vk_to_d3d_sem;
            signal_sem.value = vk_done_val;
            signal_sem.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            si.signalSemaphoreInfoCount = 1;
            si.pSignalSemaphoreInfos = &signal_sem;
        }

        if (vkQueueSubmit2(graphics_queue, 1, &si, cpu_fence) != VK_SUCCESS)
            return false;

        recording = false;
        pending = true;
        if (out_slot_index)
            *out_slot_index = active_idx;
        if (out_vk_signal_value)
            *out_vk_signal_value = vk_done_val;
        return true;
    }
};

DCompVkPresenter::DCompVkPresenter() : impl_(std::make_unique<Impl>())
{
}

DCompVkPresenter::~DCompVkPresenter() noexcept
{
    destroy();
}

void DCompVkPresenter::destroy() noexcept
{
    if (impl_)
        impl_->destroy_all();
}

void DCompVkPresenter::init(HWND hwnd, std::string_view pci_selector, bool transparent_alpha)
{
    destroy();
    auto& p = *impl_;
    p.transparent_alpha = transparent_alpha;

    const char* validation_env = std::getenv("NEKOMOTE_VK_VALIDATION");
    const bool enable_validation = validation_env && std::strcmp(validation_env, "1") == 0;

    std::uint32_t loader_version = 0;
    if (vkEnumerateInstanceVersion(&loader_version) != VK_SUCCESS ||
        loader_version < VK_API_VERSION_1_4)
        throw std::runtime_error("Vulkan 1.4 loader required");

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "NekoDesktop";
    app.pEngineName = "NekoDesktop";
    app.apiVersion = VK_API_VERSION_1_4;

    VkDebugUtilsMessengerCreateInfoEXT messenger{};
    messenger.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    messenger.pfnUserCallback = &Impl::validation_callback;
    messenger.pUserData = &p;

    const char* layer = "VK_LAYER_KHRONOS_validation";
    std::vector<const char*> iexts;
    if (enable_validation)
        iexts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<std::uint32_t>(iexts.size());
    ici.ppEnabledExtensionNames = iexts.empty() ? nullptr : iexts.data();
    if (enable_validation)
    {
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &layer;
        ici.pNext = &messenger;
    }

    if (vkCreateInstance(&ici, nullptr, &p.instance) != VK_SUCCESS)
        throw std::runtime_error("cannot create Vulkan 1.4 instance");

    try
    {
        if (enable_validation)
        {
            auto create_msg = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(p.instance, "vkCreateDebugUtilsMessengerEXT"));
            if (!create_msg ||
                create_msg(p.instance, &messenger, nullptr, &p.debug_messenger) != VK_SUCCESS)
                throw std::runtime_error("cannot create Vulkan validation messenger");
        }

        std::uint32_t pd_count = 0;
        if (vkEnumeratePhysicalDevices(p.instance, &pd_count, nullptr) != VK_SUCCESS || !pd_count)
            throw std::runtime_error("no Vulkan physical devices found");
        std::vector<VkPhysicalDevice> pds(pd_count);
        if (vkEnumeratePhysicalDevices(p.instance, &pd_count, pds.data()) != VK_SUCCESS)
            throw std::runtime_error("cannot enumerate Vulkan physical devices");

        const bool need_dcomp = (hwnd != nullptr);
        int best_score = -1;
        char chosen_pci[32] = "unavailable";

        for (VkPhysicalDevice candidate : pds)
        {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(candidate, &props);
            if (props.apiVersion < VK_API_VERSION_1_4)
                continue;

            std::uint32_t ext_count = 0;
            if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &ext_count, nullptr) !=
                    VK_SUCCESS ||
                !ext_count)
                continue;
            std::vector<VkExtensionProperties> exts(ext_count);
            if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &ext_count, exts.data()) !=
                VK_SUCCESS)
                continue;

            bool has_pci_ext = false;
            bool has_ext_mem = false;
            bool has_ext_sem = false;
            for (const auto& ext : exts)
            {
                if (std::strcmp(ext.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0)
                    has_pci_ext = true;
                else if (std::strcmp(ext.extensionName,
                                     VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) == 0)
                    has_ext_mem = true;
                else if (std::strcmp(ext.extensionName,
                                     VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) == 0)
                    has_ext_sem = true;
            }
            if (need_dcomp && (!has_ext_mem || !has_ext_sem))
                continue;

            VkPhysicalDeviceVulkan14Features q14{};
            q14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
            VkPhysicalDeviceVulkan13Features q13{};
            q13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            q13.pNext = &q14;
            VkPhysicalDeviceVulkan12Features q12{};
            q12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            q12.pNext = &q13;
            VkPhysicalDeviceFeatures2 qf{};
            qf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            qf.pNext = &q12;
            vkGetPhysicalDeviceFeatures2(candidate, &qf);
            if (!q14.pushDescriptor || !q13.dynamicRendering || !q13.synchronization2 ||
                !q13.shaderDemoteToHelperInvocation || !q12.timelineSemaphore)
                continue;

            char pci_buf[32]{};
            LUID cand_luid{};
            bool luid_ok = false;
            const bool pci_ok =
                read_vk_pci_and_luid(candidate, has_pci_ext, pci_buf, cand_luid, luid_ok);
            if (need_dcomp && !luid_ok)
                continue;

            if (!pci_selector.empty())
            {
                if (!pci_ok || pci_selector != pci_buf)
                    continue;
            }

            std::uint32_t q_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &q_count, nullptr);
            if (!q_count)
                continue;
            std::vector<VkQueueFamilyProperties> queues(q_count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &q_count, queues.data());
            std::uint32_t found_q = 0xFFFFFFFFU;
            for (std::uint32_t qi = 0; qi < q_count; ++qi)
            {
                if ((queues[qi].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
                {
                    found_q = qi;
                    break;
                }
            }
            if (found_q == 0xFFFFFFFFU)
                continue;

            int score = 1;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                score = 4;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                score = 3;

            if (!pci_selector.empty() || score > best_score)
            {
                best_score = score;
                p.physical_device = candidate;
                p.graphics_family = found_q;
                p.adapter_luid = cand_luid;
                if (pci_ok)
                    std::memcpy(chosen_pci, pci_buf, sizeof(chosen_pci));
                if (!pci_selector.empty())
                    break;
            }
        }

        if (p.physical_device == VK_NULL_HANDLE)
            throw std::runtime_error("no compatible Vulkan 1.4 GPU found for requested selector");

        VkPhysicalDeviceProperties chosen_props{};
        vkGetPhysicalDeviceProperties(p.physical_device, &chosen_props);
        std::fprintf(stderr, "[dcomp_vk] Vulkan 1.4 + DirectComposition Flip device=%s id=%s\n",
                     chosen_props.deviceName, chosen_pci);

        float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = p.graphics_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;

        std::vector<const char*> dexts;
        if (need_dcomp)
        {
            dexts.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
            dexts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
        }

        VkPhysicalDeviceVulkan14Features f14{};
        f14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        f14.pushDescriptor = VK_TRUE;

        VkPhysicalDeviceVulkan13Features f13{};
        f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        f13.pNext = &f14;
        f13.synchronization2 = VK_TRUE;
        f13.dynamicRendering = VK_TRUE;
        f13.shaderDemoteToHelperInvocation = VK_TRUE;

        VkPhysicalDeviceVulkan12Features f12{};
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f12.pNext = &f13;
        f12.timelineSemaphore = VK_TRUE;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &f12;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<std::uint32_t>(dexts.size());
        dci.ppEnabledExtensionNames = dexts.empty() ? nullptr : dexts.data();
        if (vkCreateDevice(p.physical_device, &dci, nullptr, &p.device) != VK_SUCCESS)
            throw std::runtime_error("cannot create Vulkan logical device");

        vkGetDeviceQueue(p.device, p.graphics_family, 0, &p.graphics_queue);

        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = p.graphics_family;
        if (vkCreateCommandPool(p.device, &pci, nullptr, &p.command_pool) != VK_SUCCESS)
            throw std::runtime_error("cannot create Vulkan command pool");

        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = p.command_pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(p.device, &cai, &p.commands) != VK_SUCCESS)
            throw std::runtime_error("cannot allocate Vulkan command buffer");

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(p.device, &fci, nullptr, &p.cpu_fence) != VK_SUCCESS)
            throw std::runtime_error("cannot create Vulkan CPU fence");

        if (need_dcomp)
        {
            if (FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory5),
                                            reinterpret_cast<void**>(&p.dxgi_factory))) ||
                !p.dxgi_factory)
                throw std::runtime_error("cannot create IDXGIFactory5");

            BOOL tearing = FALSE;
            if (SUCCEEDED(p.dxgi_factory->CheckFeatureSupport(
                    DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
                p.allow_tearing = (tearing != FALSE);

            for (UINT idx = 0;; ++idx)
            {
                IDXGIAdapter1* ad = nullptr;
                if (p.dxgi_factory->EnumAdapters1(idx, &ad) != S_OK)
                    break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(ad->GetDesc1(&desc)) &&
                    desc.AdapterLuid.LowPart == p.adapter_luid.LowPart &&
                    desc.AdapterLuid.HighPart == p.adapter_luid.HighPart)
                {
                    p.dxgi_adapter = ad;
                    break;
                }
                ad->Release();
            }
            if (!p.dxgi_adapter)
                throw std::runtime_error("cannot match IDXGIAdapter1 by Vulkan LUID");

            const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
            if (FAILED(::D3D11CreateDevice(p.dxgi_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                           D3D11_SDK_VERSION, &p.d3d_device, nullptr,
                                           &p.d3d_ctx)) ||
                !p.d3d_device || !p.d3d_ctx)
                throw std::runtime_error("cannot create D3D11.1 device on selected GPU");

            if (FAILED(p.d3d_device->QueryInterface(__uuidof(ID3D11Device5),
                                                    reinterpret_cast<void**>(&p.d3d_device5))) ||
                FAILED(p.d3d_ctx->QueryInterface(__uuidof(ID3D11DeviceContext4),
                                                 reinterpret_cast<void**>(&p.d3d_ctx4))) ||
                !p.d3d_device5 || !p.d3d_ctx4)
                throw std::runtime_error("cannot query ID3D11Device5 / ID3D11DeviceContext4");

            IDXGIDevice1* dxgi_dev1 = nullptr;
            if (SUCCEEDED(p.d3d_device->QueryInterface(__uuidof(IDXGIDevice1),
                                                       reinterpret_cast<void**>(&dxgi_dev1))) &&
                dxgi_dev1)
            {
                (void)dxgi_dev1->SetMaximumFrameLatency(3);
                dxgi_dev1->Release();
            }

            if (FAILED(p.d3d_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                                  __uuidof(ID3D11Fence),
                                                  reinterpret_cast<void**>(&p.vk_to_d3d_fence))) ||
                !p.vk_to_d3d_fence ||
                FAILED(p.vk_to_d3d_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                             &p.vk_to_d3d_nt)) ||
                !p.vk_to_d3d_nt ||
                FAILED(p.d3d_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                                  __uuidof(ID3D11Fence),
                                                  reinterpret_cast<void**>(&p.d3d_to_vk_fence))) ||
                !p.d3d_to_vk_fence ||
                FAILED(p.d3d_to_vk_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                             &p.d3d_to_vk_nt)) ||
                !p.d3d_to_vk_nt)
                throw std::runtime_error("cannot create bidirectional shared D3D11 fences");

            p.d3d_idle_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

            VkSemaphoreTypeCreateInfo stci{};
            stci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            stci.initialValue = 0;

            VkSemaphoreCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            smci.pNext = &stci;
            if (vkCreateSemaphore(p.device, &smci, nullptr, &p.vk_to_d3d_sem) != VK_SUCCESS ||
                vkCreateSemaphore(p.device, &smci, nullptr, &p.d3d_to_vk_sem) != VK_SUCCESS)
                throw std::runtime_error("cannot create Vulkan timeline semaphores");

            auto import_sem = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
                vkGetDeviceProcAddr(p.device, "vkImportSemaphoreWin32HandleKHR"));
            if (!import_sem)
                throw std::runtime_error("vkImportSemaphoreWin32HandleKHR unavailable");

            VkImportSemaphoreWin32HandleInfoKHR ishi{};
            ishi.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
            ishi.semaphore = p.vk_to_d3d_sem;
            ishi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE_BIT;
            ishi.handle = p.vk_to_d3d_nt;
            if (import_sem(p.device, &ishi) != VK_SUCCESS)
                throw std::runtime_error("cannot import vk_to_d3d D3D11 fence into Vulkan");

            ishi.semaphore = p.d3d_to_vk_sem;
            ishi.handle = p.d3d_to_vk_nt;
            if (import_sem(p.device, &ishi) != VK_SUCCESS)
                throw std::runtime_error("cannot import d3d_to_vk D3D11 fence into Vulkan");

            if (FAILED(::DCompositionCreateDevice(nullptr, __uuidof(IDCompositionDevice),
                                                  reinterpret_cast<void**>(&p.dcomp_device))) ||
                !p.dcomp_device)
                throw std::runtime_error("cannot create DirectComposition device");

            if (!p.bind_dcomp_window(hwnd))
                throw std::runtime_error("cannot bind DirectComposition visual target to HWND");

            p.start_present_worker();
        }
    }
    catch (...)
    {
        destroy();
        throw;
    }
}

bool DCompVkPresenter::replace_window(HWND new_hwnd) noexcept
{
    auto& p = *impl_;
    if (p.recording || !p.device || !new_hwnd || !::IsWindow(new_hwnd))
        return false;
    p.drain_present_worker();
    return p.bind_dcomp_window(new_hwnd);
}

bool DCompVkPresenter::wait_ready() noexcept
{
    auto& p = *impl_;
    if (!p.pending)
        return true;
    if (!p.device || !p.cpu_fence)
        return false;

    VkResult r = vkWaitForFences(p.device, 1, &p.cpu_fence, VK_TRUE, kGpuWaitNs);
    while (r == VK_TIMEOUT)
        r = vkWaitForFences(p.device, 1, &p.cpu_fence, VK_TRUE, kGpuWaitNs);
    if (r != VK_SUCCESS)
    {
        std::fprintf(stderr, "[dcomp_vk] vkWaitForFences failed: %d\n", static_cast<int>(r));
        return false;
    }
    p.pending = false;
    return true;
}

bool DCompVkPresenter::begin_frame(int width, int height, bool present,
                                   nekomote_vk_target* out_target) noexcept
{
    auto& p = *impl_;
    if (!out_target || width <= 0 || height <= 0 || p.recording || !p.device)
        return false;
    if (!wait_ready())
        return false;
    if (!p.ensure_output_image(width, height))
        return false;
    if (present && !p.ensure_swapchain_and_slots(width, height))
        return false;

    if (vkResetCommandBuffer(p.commands, 0) != VK_SUCCESS)
        return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(p.commands, &bi) != VK_SUCCESS)
        return false;

    record_barrier(p.commands, p.output_image, p.output_layout,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    p.present_frame = present;
    p.recording = true;

    out_target->commands = p.commands;
    out_target->image_view = p.output_view;
    out_target->width = width;
    out_target->height = height;
    return true;
}

int DCompVkPresenter::present() noexcept
{
    auto& p = *impl_;
    const int prev_err = p.async_present_status.exchange(0, std::memory_order_acq_rel);
    if (prev_err < 0)
    {
        p.recording = false;
        p.present_frame = false;
        return -1;
    }
    if (prev_err > 0)
    {
        p.swap_w = 0;
        p.swap_h = 0;
    }

    std::size_t slot_idx = 0;
    std::uint64_t vk_done_val = 0;
    const bool want_present = p.present_frame;
    if (!p.submit_recorded_frame(&slot_idx, &vk_done_val))
        return -1;
    p.present_frame = false;
    if (!want_present || vk_done_val == 0)
        return 0;

    {
        std::lock_guard<std::mutex> lock(p.present_mutex_);
        if (p.queued_slot >= 0)
            p.slots[static_cast<std::size_t>(p.queued_slot)].busy_in_present = false;
        p.slots[slot_idx].busy_in_present = true;
        p.queued_slot = static_cast<int>(slot_idx);
        p.queued_vk_done = vk_done_val;
    }
    p.present_cv_.notify_one();
    return prev_err > 0 ? 1 : 0;
}

bool DCompVkPresenter::capture(int width, int height, std::uint8_t* pixels) noexcept
{
    auto& p = *impl_;
    if (!pixels || width <= 0 || height <= 0 || width != p.output_w || height != p.output_h ||
        static_cast<std::size_t>(width) >
            std::numeric_limits<std::size_t>::max() / 4U / static_cast<std::size_t>(height))
        return false;

    if (!p.submit_recorded_frame(nullptr, nullptr) || !wait_ready())
        return false;

    const std::size_t size =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
    bool ok = false;

    do
    {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(p.device, &bi, nullptr, &buffer) != VK_SUCCESS)
            break;

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(p.device, buffer, &req);
        const std::uint32_t mt = find_vk_memory_type(
            p.physical_device, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == 0xFFFFFFFFU)
            break;

        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mt;
        if (vkAllocateMemory(p.device, &ai, nullptr, &mem) != VK_SUCCESS ||
            vkBindBufferMemory(p.device, buffer, mem, 0) != VK_SUCCESS)
            break;

        VkCommandBufferAllocateInfo ca{};
        ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ca.commandPool = p.command_pool;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(p.device, &ca, &cmd) != VK_SUCCESS)
            break;

        VkCommandBufferBeginInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd, &cb) != VK_SUCCESS)
            break;

        record_barrier(cmd, p.output_image, p.output_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                            1U};
        vkCmdCopyImageToBuffer(cmd, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                               &copy);
        record_barrier(cmd, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
            break;

        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(p.device, &fi, nullptr, &fence) != VK_SUCCESS)
            break;

        VkCommandBufferSubmitInfo csi{};
        csi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        csi.commandBuffer = cmd;
        VkSubmitInfo2 si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &csi;
        if (vkQueueSubmit2(p.graphics_queue, 1, &si, fence) != VK_SUCCESS)
            break;
        submitted = true;
        if (vkWaitForFences(p.device, 1, &fence, VK_TRUE, kGpuWaitNs) != VK_SUCCESS)
            break;
        submitted = false;
        p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        void* mapped = nullptr;
        if (vkMapMemory(p.device, mem, 0, size, 0, &mapped) != VK_SUCCESS)
            break;
        const std::size_t stride = static_cast<std::size_t>(width) * 4U;
        const auto* src_bytes = static_cast<const std::uint8_t*>(mapped);
        for (int y = 0; y < height; ++y)
        {
            std::memcpy(pixels + static_cast<std::size_t>(y) * stride,
                        src_bytes + static_cast<std::size_t>(height - 1 - y) * stride, stride);
        }
        vkUnmapMemory(p.device, mem);

        for (std::size_t i = 0; i < size; i += 4U)
        {
            const std::uint8_t a = pixels[i + 3];
            if (a != 0)
            {
                for (std::size_t c = 0; c < 3U; ++c)
                {
                    unsigned v = static_cast<unsigned>(pixels[i + c]) * 255U + a / 2U;
                    v /= a;
                    pixels[i + c] = static_cast<std::uint8_t>(v > 255U ? 255U : v);
                }
            }
        }
        ok = true;
    } while (false);

    if (submitted)
        (void)vkDeviceWaitIdle(p.device);
    if (fence)
        vkDestroyFence(p.device, fence, nullptr);
    if (cmd)
        vkFreeCommandBuffers(p.device, p.command_pool, 1, &cmd);
    if (buffer)
        vkDestroyBuffer(p.device, buffer, nullptr);
    if (mem)
        vkFreeMemory(p.device, mem, nullptr);
    return ok;
}

VkInstance DCompVkPresenter::instance() const noexcept
{
    return impl_->instance;
}
VkPhysicalDevice DCompVkPresenter::physical_device() const noexcept
{
    return impl_->physical_device;
}
VkDevice DCompVkPresenter::device() const noexcept
{
    return impl_->device;
}
VkQueue DCompVkPresenter::graphics_queue() const noexcept
{
    return impl_->graphics_queue;
}
std::uint32_t DCompVkPresenter::graphics_family() const noexcept
{
    return impl_->graphics_family;
}

} // namespace nekomote::win32

#endif // NEKOMOTE_HAS_VULKAN
