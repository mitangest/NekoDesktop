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
constexpr std::size_t kSwapBufferCount = 3;
constexpr std::size_t kDirtyHistoryCount = kSwapBufferCount - 1;

template <typename T>
void safe_release(T*& ptr) noexcept
{
    if (ptr)
    {
        ptr->Release();
        ptr = nullptr;
    }
}

bool rect_nonempty(const RECT& r) noexcept
{
    return r.right > r.left && r.bottom > r.top;
}

RECT clamp_win_rect(nekomote_vk_rect r, int max_w, int max_h) noexcept
{
    const LONG l = static_cast<LONG>(std::clamp<int>(r.left, 0, max_w));
    const LONG t = static_cast<LONG>(std::clamp<int>(r.top, 0, max_h));
    const LONG ri = static_cast<LONG>(std::clamp<int>(r.right, 0, max_w));
    const LONG b = static_cast<LONG>(std::clamp<int>(r.bottom, 0, max_h));
    if (ri <= l || b <= t)
        return {0, 0, 0, 0};
    return {l, t, ri, b};
}

RECT union_win_rect(const RECT& a, const RECT& b) noexcept
{
    if (!rect_nonempty(a))
        return b;
    if (!rect_nonempty(b))
        return a;
    return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right),
            std::max(a.bottom, b.bottom)};
}

bool is_device_lost_hr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG;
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
    if (!raw_open)
        raw_open = ::GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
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

void record_color_write_barrier(VkCommandBuffer cmd) noexcept
{
    VkMemoryBarrier2 mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    mb.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    mb.dstAccessMask =
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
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
        int width = 0;
        int height = 0;
        std::uint64_t d3d_done_value = 0;
        bool busy_in_present = false;
    };

    struct PresentJob
    {
        bool valid = false;
        std::uint64_t vk_done_val = 0;

        bool has_bg = false;
        bool bg_transparent_empty = false;

        bool has_char = false;
        bool char_visible = false;
        int char_slot = -1;
        RECT char_surface_rect{};
        RECT char_dirty_rect{};
        std::size_t char_dirty_rect_count = 0;
        std::array<RECT, NEKOMOTE_VK_MAX_DIRTY_RECTS> char_dirty_rects{};

        bool has_ui = false;
        bool ui_visible = false;
        RECT ui_dirty_rect{};
        RECT ui_live_bounds{};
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
    VkImage bg_cache_image = VK_NULL_HANDLE;
    VkDeviceMemory bg_cache_memory = VK_NULL_HANDLE;
    VkImageLayout bg_cache_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool bg_cache_valid = false;
    int output_w = 0;
    int output_h = 0;

    HWND hwnd = nullptr;
    bool transparent_alpha = false;
    bool opaque_char_backdrop = false;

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
    IDCompositionVisual* root_visual = nullptr;
    IDCompositionVisual* bg_visual = nullptr;
    IDCompositionVisual* char_visual = nullptr;
    IDCompositionVisual* ui_visual = nullptr;

    IDCompositionSurface* bg_surface = nullptr;
    int bg_surf_w = 0;
    int bg_surf_h = 0;
    bool bg_visual_attached = false;

    IDCompositionVirtualSurface* ui_surface = nullptr;
    int ui_surf_w = 0;
    int ui_surf_h = 0;
    bool ui_visual_attached = false;
    bool ui_clip_valid = false;
    RECT applied_ui_clip{};

    IDXGISwapChain1* char_swapchain = nullptr;
    int char_swap_w = 0;
    int char_swap_h = 0;
    int applied_char_x = 0;
    int applied_char_y = 0;
    bool char_visual_attached = false;
    std::size_t char_warmup_frames = 0;
    std::array<RECT, kDirtyHistoryCount> char_recent_dirty{};
    std::size_t char_recent_head = 0;

    SharedSlot bg_slot{};
    SharedSlot ui_slot{};
    std::array<SharedSlot, kSharedSlotCount> char_slots{};
    std::size_t next_char_slot = 0;
    std::uint64_t vk_timeline_value = 0;
    std::uint64_t d3d_timeline_value = 0;

    // 当前帧录制上下文
    bool pending = false;
    bool recording = false;
    bool legacy_present_frame = false;
    bool layered_recording = false;
    bool frame_used_bg_slot = false;
    bool frame_used_char_slot = false;
    bool frame_used_ui_slot = false;
    std::size_t frame_char_slot_idx = 0;

    // 独立异步 D3D11/DirectComposition 呈现工作线程
    std::mutex present_mutex_;
    std::condition_variable present_cv_;
    std::condition_variable present_idle_cv_;
    std::thread present_worker_;
    PresentJob queued_job_{};
    bool present_worker_started = false;
    bool present_stopping = false;
    bool present_busy = false;
    std::atomic<int> async_present_status{0};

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

    void clear_queued_job_locked() noexcept
    {
        if (!queued_job_.valid)
            return;
        if (queued_job_.has_bg && !queued_job_.bg_transparent_empty)
            bg_slot.busy_in_present = false;
        if (queued_job_.has_char && queued_job_.char_visible && queued_job_.char_slot >= 0)
            char_slots[static_cast<std::size_t>(queued_job_.char_slot)].busy_in_present = false;
        if (queued_job_.has_ui && queued_job_.ui_visible)
            ui_slot.busy_in_present = false;
        queued_job_ = PresentJob{};
    }

    void start_present_worker()
    {
        std::lock_guard<std::mutex> lock(present_mutex_);
        if (present_worker_started)
            return;
        present_stopping = false;
        present_busy = false;
        queued_job_ = PresentJob{};
        async_present_status.store(0, std::memory_order_relaxed);
        present_worker_started = true;
        present_worker_ = std::thread([this] { present_thread_main(); });
    }

    void drain_present_worker() noexcept
    {
        std::unique_lock<std::mutex> lock(present_mutex_);
        if (!present_worker_started)
            return;
        clear_queued_job_locked();
        present_idle_cv_.wait(lock, [this] { return !queued_job_.valid && !present_busy; });
    }

    void stop_present_worker() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(present_mutex_);
            if (!present_worker_started)
                return;
            clear_queued_job_locked();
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

    bool ensure_bg_surface_on_worker(int w, int h) noexcept
    {
        if (bg_surface && bg_surf_w == w && bg_surf_h == h)
            return true;
        if (!dcomp_device || w <= 0 || h <= 0)
            return false;
        if (bg_visual)
            (void)bg_visual->SetContent(nullptr);
        bg_visual_attached = false;
        safe_release(bg_surface);
        const DXGI_ALPHA_MODE alpha =
            transparent_alpha ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(dcomp_device->CreateSurface(static_cast<UINT>(w), static_cast<UINT>(h),
                                               DXGI_FORMAT_B8G8R8A8_UNORM, alpha, &bg_surface)) ||
            !bg_surface)
            return false;
        bg_surf_w = w;
        bg_surf_h = h;
        return true;
    }

    bool ensure_ui_surface_on_worker(int w, int h) noexcept
    {
        if (ui_surface && ui_surf_w == w && ui_surf_h == h)
            return true;
        if (!dcomp_device || w <= 0 || h <= 0)
            return false;
        if (ui_surface)
        {
            if (SUCCEEDED(ui_surface->Resize(static_cast<UINT>(w), static_cast<UINT>(h))))
            {
                ui_surf_w = w;
                ui_surf_h = h;
                return true;
            }
            if (ui_visual)
                (void)ui_visual->SetContent(nullptr);
            ui_visual_attached = false;
            safe_release(ui_surface);
        }
        if (FAILED(dcomp_device->CreateVirtualSurface(
                static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_B8G8R8A8_UNORM,
                DXGI_ALPHA_MODE_PREMULTIPLIED, &ui_surface)) ||
            !ui_surface)
            return false;
        ui_surf_w = w;
        ui_surf_h = h;
        return true;
    }

    void present_thread_main() noexcept
    {
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        for (;;)
        {
            PresentJob job{};
            {
                std::unique_lock<std::mutex> lock(present_mutex_);
                present_cv_.wait(lock, [this] { return present_stopping || queued_job_.valid; });
                if (present_stopping)
                {
                    present_busy = false;
                    present_idle_cv_.notify_all();
                    break;
                }
                job = queued_job_;
                queued_job_ = PresentJob{};
                present_busy = true;
            }

            int frame_rc = 0;
            bool need_dcomp_commit = false;
            bool touched_d3d_shared = false;

            if (job.vk_done_val > 0)
            {
                if (!d3d_ctx4 || !vk_to_d3d_fence ||
                    FAILED(d3d_ctx4->Wait(vk_to_d3d_fence, job.vk_done_val)))
                {
                    frame_rc = -1;
                }
            }

            // 1. 静态/渐变背景表面更新（稳态下 0 FPS，不进入此分支）。
            if (frame_rc == 0 && job.has_bg && bg_visual)
            {
                if (job.bg_transparent_empty)
                {
                    if (bg_visual_attached)
                    {
                        (void)bg_visual->SetContent(nullptr);
                        bg_visual_attached = false;
                        need_dcomp_commit = true;
                    }
                }
                else if (bg_slot.d3d_tex && bg_slot.width > 0 && bg_slot.height > 0)
                {
                    if (!ensure_bg_surface_on_worker(bg_slot.width, bg_slot.height))
                    {
                        frame_rc = 1;
                    }
                    else
                    {
                        ID3D11Texture2D* surf_tex = nullptr;
                        POINT surf_off{};
                        const HRESULT hr = bg_surface->BeginDraw(
                            nullptr, __uuidof(ID3D11Texture2D),
                            reinterpret_cast<void**>(&surf_tex), &surf_off);
                        if (is_device_lost_hr(hr))
                        {
                            frame_rc = -1;
                        }
                        else if (FAILED(hr) || !surf_tex)
                        {
                            frame_rc = 1;
                        }
                        else
                        {
                            const D3D11_BOX box{0U,
                                                0U,
                                                0U,
                                                static_cast<UINT>(bg_slot.width),
                                                static_cast<UINT>(bg_slot.height),
                                                1U};
                            d3d_ctx->CopySubresourceRegion(
                                surf_tex, 0U, static_cast<UINT>(surf_off.x),
                                static_cast<UINT>(surf_off.y), 0U, bg_slot.d3d_tex, 0U, &box);
                            surf_tex->Release();
                            const HRESULT end_hr = bg_surface->EndDraw();
                            touched_d3d_shared = true;
                            if (is_device_lost_hr(end_hr))
                                frame_rc = -1;
                            else if (FAILED(end_hr))
                                frame_rc = 1;
                            else if (!bg_visual_attached)
                            {
                                (void)bg_visual->SetContent(bg_surface);
                                bg_visual_attached = true;
                            }
                            need_dcomp_commit = true;
                        }
                    }
                }
            }

            // 2. 紧凑角色层 FLIP_SEQUENTIAL + Present1 增量运动脏区呈现。
            if (frame_rc == 0 && job.has_char && char_visual)
            {
                if (!job.char_visible)
                {
                    if (char_visual_attached)
                    {
                        (void)char_visual->SetContent(nullptr);
                        char_visual_attached = false;
                        need_dcomp_commit = true;
                    }
                }
                else if (char_swapchain && job.char_slot >= 0 &&
                         static_cast<std::size_t>(job.char_slot) < kSharedSlotCount)
                {
                    SharedSlot& slot = char_slots[static_cast<std::size_t>(job.char_slot)];
                    if (job.char_surface_rect.left != applied_char_x ||
                        job.char_surface_rect.top != applied_char_y)
                    {
                        applied_char_x = static_cast<int>(job.char_surface_rect.left);
                        applied_char_y = static_cast<int>(job.char_surface_rect.top);
                        (void)char_visual->SetOffsetX(static_cast<float>(applied_char_x));
                        (void)char_visual->SetOffsetY(static_cast<float>(applied_char_y));
                        char_warmup_frames = 0;
                        need_dcomp_commit = true;
                    }
                    if (!char_visual_attached)
                    {
                        (void)char_visual->SetContent(char_swapchain);
                        char_visual_attached = true;
                        char_warmup_frames = 0;
                        need_dcomp_commit = true;
                    }

                    ID3D11Texture2D* backbuf = nullptr;
                    const HRESULT gb_hr = char_swapchain->GetBuffer(
                        0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
                    if (is_device_lost_hr(gb_hr))
                    {
                        frame_rc = -1;
                    }
                    else if (FAILED(gb_hr) || !backbuf || !slot.d3d_tex)
                    {
                        safe_release(backbuf);
                        frame_rc = 1;
                    }
                    else
                    {
                        const RECT full_rc{0, 0, static_cast<LONG>(char_swap_w),
                                           static_cast<LONG>(char_swap_h)};
                        std::array<RECT, NEKOMOTE_VK_MAX_DIRTY_RECTS> present_rects{};
                        std::size_t present_count = 0;
                        RECT present_union{};
                        const std::size_t raw_count =
                            std::min(job.char_dirty_rect_count, present_rects.size());
                        for (std::size_t ri = 0; ri < raw_count; ++ri)
                        {
                            RECT r = job.char_dirty_rects[ri];
                            r.left = std::clamp<LONG>(r.left, 0, full_rc.right);
                            r.top = std::clamp<LONG>(r.top, 0, full_rc.bottom);
                            r.right = std::clamp<LONG>(r.right, 0, full_rc.right);
                            r.bottom = std::clamp<LONG>(r.bottom, 0, full_rc.bottom);
                            if (rect_nonempty(r))
                            {
                                present_rects[present_count++] = r;
                                present_union = union_win_rect(present_union, r);
                            }
                        }
                        if (present_count == 0)
                        {
                            RECT fallback = job.char_dirty_rect;
                            fallback.left = std::clamp<LONG>(fallback.left, 0, full_rc.right);
                            fallback.top = std::clamp<LONG>(fallback.top, 0, full_rc.bottom);
                            fallback.right = std::clamp<LONG>(fallback.right, 0, full_rc.right);
                            fallback.bottom = std::clamp<LONG>(fallback.bottom, 0, full_rc.bottom);
                            if (!rect_nonempty(fallback))
                                fallback = full_rc;
                            present_rects[0] = fallback;
                            present_count = 1;
                            present_union = fallback;
                        }

                        const bool warmup = (char_warmup_frames < kSwapBufferCount);
                        RECT copy_rc = warmup ? full_rc : present_union;
                        if (!warmup)
                        {
                            for (const RECT& hist : char_recent_dirty)
                                copy_rc = union_win_rect(copy_rc, hist);
                            copy_rc.left = std::clamp<LONG>(copy_rc.left, 0, full_rc.right);
                            copy_rc.top = std::clamp<LONG>(copy_rc.top, 0, full_rc.bottom);
                            copy_rc.right = std::clamp<LONG>(copy_rc.right, 0, full_rc.right);
                            copy_rc.bottom = std::clamp<LONG>(copy_rc.bottom, 0, full_rc.bottom);
                        }

                        if (copy_rc.left == 0 && copy_rc.top == 0 &&
                            copy_rc.right == full_rc.right && copy_rc.bottom == full_rc.bottom)
                        {
                            d3d_ctx->CopyResource(backbuf, slot.d3d_tex);
                        }
                        else
                        {
                            const D3D11_BOX box{static_cast<UINT>(copy_rc.left),
                                                static_cast<UINT>(copy_rc.top),
                                                0U,
                                                static_cast<UINT>(copy_rc.right),
                                                static_cast<UINT>(copy_rc.bottom),
                                                1U};
                            d3d_ctx->CopySubresourceRegion(
                                backbuf, 0U, static_cast<UINT>(copy_rc.left),
                                static_cast<UINT>(copy_rc.top), 0U, slot.d3d_tex, 0U, &box);
                        }
                        backbuf->Release();
                        touched_d3d_shared = true;

                        char_recent_dirty[char_recent_head] = present_union;
                        char_recent_head = (char_recent_head + 1U) % kDirtyHistoryCount;
                        if (char_warmup_frames < kSwapBufferCount)
                            ++char_warmup_frames;

                        HRESULT phr = S_OK;
                        const bool is_full_present =
                            warmup ||
                            (present_count == 1U && present_rects[0].left == 0 &&
                             present_rects[0].top == 0 && present_rects[0].right == full_rc.right &&
                             present_rects[0].bottom == full_rc.bottom);
                        if (is_full_present)
                        {
                            phr = char_swapchain->Present(0, 0);
                        }
                        else
                        {
                            DXGI_PRESENT_PARAMETERS pp{};
                            pp.DirtyRectsCount = static_cast<UINT>(present_count);
                            pp.pDirtyRects = present_rects.data();
                            phr = char_swapchain->Present1(0, 0, &pp);
                        }

                        if (is_device_lost_hr(phr))
                        {
                            std::fprintf(stderr, "[dcomp_vk] DXGI Present device lost: 0x%08lx\n",
                                         static_cast<unsigned long>(phr));
                            frame_rc = -1;
                        }
                        else if (FAILED(phr))
                        {
                            std::fprintf(stderr,
                                         "[dcomp_vk] DXGI Present transient warning: 0x%08lx\n",
                                         static_cast<unsigned long>(phr));
                            frame_rc = 1;
                        }
                    }
                }
            }

            // 3. UI 虚拟表面按需增量更新、硬件矩形裁剪（SetClip）与稀疏块裁剪（Trim）。
            if (frame_rc == 0 && job.has_ui && ui_visual)
            {
                if (!job.ui_visible)
                {
                    if (ui_visual_attached)
                    {
                        (void)ui_visual->SetContent(nullptr);
                        (void)ui_visual->SetClip(static_cast<IDCompositionClip*>(nullptr));
                        ui_visual_attached = false;
                        ui_clip_valid = false;
                        applied_ui_clip = {};
                        need_dcomp_commit = true;
                    }
                }
                else if (ui_slot.d3d_tex && ui_slot.width > 0 && ui_slot.height > 0)
                {
                    if (!ensure_ui_surface_on_worker(ui_slot.width, ui_slot.height))
                    {
                        frame_rc = 1;
                    }
                    else
                    {
                        RECT ur = job.ui_dirty_rect;
                        ur.left = std::clamp<LONG>(ur.left, 0, ui_slot.width);
                        ur.top = std::clamp<LONG>(ur.top, 0, ui_slot.height);
                        ur.right = std::clamp<LONG>(ur.right, 0, ui_slot.width);
                        ur.bottom = std::clamp<LONG>(ur.bottom, 0, ui_slot.height);
                        if (rect_nonempty(ur))
                        {
                            ID3D11Texture2D* surf_tex = nullptr;
                            POINT surf_off{};
                            const HRESULT hr = ui_surface->BeginDraw(
                                &ur, __uuidof(ID3D11Texture2D),
                                reinterpret_cast<void**>(&surf_tex), &surf_off);
                            if (is_device_lost_hr(hr))
                            {
                                frame_rc = -1;
                            }
                            else if (FAILED(hr) || !surf_tex)
                            {
                                frame_rc = 1;
                            }
                            else
                            {
                                const D3D11_BOX box{static_cast<UINT>(ur.left),
                                                    static_cast<UINT>(ur.top),
                                                    0U,
                                                    static_cast<UINT>(ur.right),
                                                    static_cast<UINT>(ur.bottom),
                                                    1U};
                                d3d_ctx->CopySubresourceRegion(
                                    surf_tex, 0U, static_cast<UINT>(surf_off.x),
                                    static_cast<UINT>(surf_off.y), 0U, ui_slot.d3d_tex, 0U, &box);
                                surf_tex->Release();
                                const HRESULT end_hr = ui_surface->EndDraw();
                                touched_d3d_shared = true;
                                if (is_device_lost_hr(end_hr))
                                {
                                    frame_rc = -1;
                                }
                                else if (FAILED(end_hr))
                                {
                                    frame_rc = 1;
                                }
                                else
                                {
                                    RECT keep = job.ui_live_bounds;
                                    keep.left = std::clamp<LONG>((keep.left / 32) * 32, 0,
                                                                 ui_slot.width);
                                    keep.top = std::clamp<LONG>((keep.top / 32) * 32, 0,
                                                                ui_slot.height);
                                    keep.right = std::clamp<LONG>(((keep.right + 31) / 32) * 32, 0,
                                                                  ui_slot.width);
                                    keep.bottom = std::clamp<LONG>(((keep.bottom + 31) / 32) * 32,
                                                                   0, ui_slot.height);
                                    const bool clip_changed =
                                        !ui_clip_valid || keep.left != applied_ui_clip.left ||
                                        keep.top != applied_ui_clip.top ||
                                        keep.right != applied_ui_clip.right ||
                                        keep.bottom != applied_ui_clip.bottom;
                                    if (rect_nonempty(keep) && clip_changed)
                                    {
                                        (void)ui_surface->Trim(&keep, 1U);
                                        const D2D_RECT_F clip_f{static_cast<float>(keep.left),
                                                                static_cast<float>(keep.top),
                                                                static_cast<float>(keep.right),
                                                                static_cast<float>(keep.bottom)};
                                        (void)ui_visual->SetClip(clip_f);
                                        applied_ui_clip = keep;
                                        ui_clip_valid = true;
                                    }
                                    if (!ui_visual_attached)
                                    {
                                        (void)ui_visual->SetContent(ui_surface);
                                        ui_visual_attached = true;
                                    }
                                    need_dcomp_commit = true;
                                }
                            }
                        }
                    }
                }
            }

            std::uint64_t d3d_done = 0;
            if (touched_d3d_shared && d3d_ctx4 && d3d_to_vk_fence)
            {
                d3d_done = ++d3d_timeline_value;
                if (FAILED(d3d_ctx4->Signal(d3d_to_vk_fence, d3d_done)) && frame_rc == 0)
                    frame_rc = -1;
            }

            if (frame_rc == 0 && need_dcomp_commit && dcomp_device)
            {
                const HRESULT chr = dcomp_device->Commit();
                if (is_device_lost_hr(chr))
                    frame_rc = -1;
                else if (FAILED(chr))
                    frame_rc = 1;
            }

            if (frame_rc != 0)
                async_present_status.store(frame_rc, std::memory_order_release);

            {
                std::lock_guard<std::mutex> lock(present_mutex_);
                if (job.has_bg && !job.bg_transparent_empty)
                {
                    if (d3d_done > 0)
                        bg_slot.d3d_done_value = d3d_done;
                    bg_slot.busy_in_present = false;
                }
                if (job.has_char && job.char_visible && job.char_slot >= 0 &&
                    static_cast<std::size_t>(job.char_slot) < kSharedSlotCount)
                {
                    SharedSlot& cs = char_slots[static_cast<std::size_t>(job.char_slot)];
                    if (d3d_done > 0)
                        cs.d3d_done_value = d3d_done;
                    cs.busy_in_present = false;
                }
                if (job.has_ui && job.ui_visible)
                {
                    if (d3d_done > 0)
                        ui_slot.d3d_done_value = d3d_done;
                    ui_slot.busy_in_present = false;
                }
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

    void destroy_single_slot(SharedSlot& s) noexcept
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

    bool ensure_single_slot(SharedSlot& slot, int w, int h) noexcept
    {
        if (w <= 0 || h <= 0 || !d3d_device || !device)
            return false;
        if (slot.width == w && slot.height == h && slot.vk_image != VK_NULL_HANDLE &&
            slot.d3d_tex != nullptr)
            return true;

        drain_present_worker();
        (void)vkDeviceWaitIdle(device);
        wait_d3d_idle();
        destroy_single_slot(slot);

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
            destroy_single_slot(slot);
            return false;
        }
        IDXGIResource1* res1 = nullptr;
        if (FAILED(slot.d3d_tex->QueryInterface(__uuidof(IDXGIResource1),
                                                reinterpret_cast<void**>(&res1))) ||
            !res1)
        {
            destroy_single_slot(slot);
            return false;
        }
        const HRESULT hr_sh = res1->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
            &slot.nt_handle);
        res1->Release();
        if (FAILED(hr_sh) || !slot.nt_handle)
        {
            destroy_single_slot(slot);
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
        img_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &img_ci, nullptr, &slot.vk_image) != VK_SUCCESS)
        {
            destroy_single_slot(slot);
            return false;
        }

        VkMemoryRequirements mreq{};
        vkGetImageMemoryRequirements(device, slot.vk_image, &mreq);
        const std::uint32_t mt = find_vk_memory_type(
            physical_device, mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == 0xFFFFFFFFU)
        {
            destroy_single_slot(slot);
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
            destroy_single_slot(slot);
            return false;
        }

        slot.width = w;
        slot.height = h;
        slot.d3d_done_value = 0;
        slot.busy_in_present = false;
        return true;
    }

    void destroy_char_swap_resources() noexcept
    {
        drain_present_worker();
        if (device)
            (void)vkDeviceWaitIdle(device);
        wait_d3d_idle();
        for (auto& s : char_slots)
            destroy_single_slot(s);
        if (char_visual)
            (void)char_visual->SetContent(nullptr);
        char_visual_attached = false;
        if (dcomp_device)
            (void)dcomp_device->Commit();
        safe_release(char_swapchain);
        char_swap_w = 0;
        char_swap_h = 0;
        char_warmup_frames = 0;
        char_recent_dirty = {};
        char_recent_head = 0;
        next_char_slot = 0;
    }

    void destroy_swap_resources() noexcept
    {
        destroy_char_swap_resources();
        destroy_single_slot(bg_slot);
        destroy_single_slot(ui_slot);
        if (bg_visual)
            (void)bg_visual->SetContent(nullptr);
        bg_visual_attached = false;
        safe_release(bg_surface);
        bg_surf_w = bg_surf_h = 0;
        if (ui_visual)
        {
            (void)ui_visual->SetContent(nullptr);
            (void)ui_visual->SetClip(static_cast<IDCompositionClip*>(nullptr));
        }
        ui_visual_attached = false;
        ui_clip_valid = false;
        applied_ui_clip = {};
        safe_release(ui_surface);
        ui_surf_w = ui_surf_h = 0;
        if (dcomp_device)
            (void)dcomp_device->Commit();
        pending = false;
        recording = false;
        legacy_present_frame = false;
        layered_recording = false;
        async_present_status.store(0, std::memory_order_relaxed);
    }

    void destroy_all() noexcept
    {
        stop_present_worker();
        destroy_swap_resources();

        if (bg_cache_image && device)
            vkDestroyImage(device, bg_cache_image, nullptr);
        if (bg_cache_memory && device)
            vkFreeMemory(device, bg_cache_memory, nullptr);
        bg_cache_image = VK_NULL_HANDLE;
        bg_cache_memory = VK_NULL_HANDLE;
        bg_cache_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        bg_cache_valid = false;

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

        if (root_visual)
            (void)root_visual->RemoveAllVisuals();
        if (dcomp_target)
            (void)dcomp_target->SetRoot(nullptr);
        if (dcomp_device)
            (void)dcomp_device->Commit();
        safe_release(ui_visual);
        safe_release(char_visual);
        safe_release(bg_visual);
        safe_release(root_visual);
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
        if (w == output_w && h == output_h && output_image != VK_NULL_HANDLE &&
            (!opaque_char_backdrop || bg_cache_image != VK_NULL_HANDLE))
            return true;
        if (device)
            (void)vkDeviceWaitIdle(device);
        if (bg_cache_image)
            vkDestroyImage(device, bg_cache_image, nullptr);
        if (bg_cache_memory)
            vkFreeMemory(device, bg_cache_memory, nullptr);
        bg_cache_image = VK_NULL_HANDLE;
        bg_cache_memory = VK_NULL_HANDLE;
        bg_cache_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        bg_cache_valid = false;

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
        img.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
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

        if (opaque_char_backdrop)
        {
            VkImageCreateInfo bg_ci = img;
            bg_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if (vkCreateImage(device, &bg_ci, nullptr, &bg_cache_image) != VK_SUCCESS)
                return false;
            VkMemoryRequirements bg_req{};
            vkGetImageMemoryRequirements(device, bg_cache_image, &bg_req);
            const std::uint32_t bg_mt = find_vk_memory_type(
                physical_device, bg_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (bg_mt == 0xFFFFFFFFU)
                return false;
            VkMemoryAllocateInfo bg_alloc{};
            bg_alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            bg_alloc.allocationSize = bg_req.size;
            bg_alloc.memoryTypeIndex = bg_mt;
            if (vkAllocateMemory(device, &bg_alloc, nullptr, &bg_cache_memory) != VK_SUCCESS ||
                vkBindImageMemory(device, bg_cache_image, bg_cache_memory, 0) != VK_SUCCESS)
                return false;
        }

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
        if (!root_visual && (FAILED(dcomp_device->CreateVisual(&root_visual)) || !root_visual))
            return false;
        if (!bg_visual && (FAILED(dcomp_device->CreateVisual(&bg_visual)) || !bg_visual))
            return false;
        if (!char_visual && (FAILED(dcomp_device->CreateVisual(&char_visual)) || !char_visual))
            return false;
        if (!ui_visual && (FAILED(dcomp_device->CreateVisual(&ui_visual)) || !ui_visual))
            return false;

        (void)root_visual->RemoveAllVisuals();
        if (FAILED(root_visual->AddVisual(bg_visual, FALSE, nullptr)) ||
            FAILED(root_visual->AddVisual(char_visual, TRUE, bg_visual)) ||
            FAILED(root_visual->AddVisual(ui_visual, TRUE, char_visual)))
            return false;

        (void)char_visual->SetOffsetX(static_cast<float>(applied_char_x));
        (void)char_visual->SetOffsetY(static_cast<float>(applied_char_y));
        if (bg_surface && bg_visual_attached)
            (void)bg_visual->SetContent(bg_surface);
        if (char_swapchain && char_visual_attached)
            (void)char_visual->SetContent(char_swapchain);
        if (ui_surface && ui_visual_attached)
        {
            (void)ui_visual->SetContent(ui_surface);
            if (ui_clip_valid && rect_nonempty(applied_ui_clip))
            {
                const D2D_RECT_F clip_f{static_cast<float>(applied_ui_clip.left),
                                        static_cast<float>(applied_ui_clip.top),
                                        static_cast<float>(applied_ui_clip.right),
                                        static_cast<float>(applied_ui_clip.bottom)};
                (void)ui_visual->SetClip(clip_f);
            }
        }

        if (FAILED(dcomp_device->CreateTargetForHwnd(target_hwnd, TRUE, &dcomp_target)) ||
            !dcomp_target)
            return false;
        if (FAILED(dcomp_target->SetRoot(root_visual)) || FAILED(dcomp_device->Commit()))
            return false;
        hwnd = target_hwnd;
        return true;
    }

    bool ensure_char_swapchain_and_slots(int w, int h) noexcept
    {
        if (w == char_swap_w && h == char_swap_h && char_swapchain != nullptr &&
            char_slots[0].vk_image != VK_NULL_HANDLE)
            return true;
        if (w <= 0 || h <= 0 || !d3d_device || !dxgi_factory || !dcomp_device || !char_visual)
            return false;

        destroy_char_swap_resources();

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = static_cast<UINT>(w);
        scd.Height = static_cast<UINT>(h);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = static_cast<UINT>(kSwapBufferCount);
        scd.Scaling = DXGI_SCALING_STRETCH;
        // 壁纸模式下采用 DXGI_ALPHA_MODE_IGNORE（由独显预先贴入静态背景底图），触发 DWM 不透明遮挡剔除，
        // 免除核显每帧采样底层 bg_visual 与 Alpha 混合；透明桌宠模式使用 DXGI_ALPHA_MODE_PREMULTIPLIED。
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scd.AlphaMode =
            opaque_char_backdrop ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
        scd.Flags = 0U;

        const HRESULT hr =
            dxgi_factory->CreateSwapChainForComposition(d3d_device, &scd, nullptr, &char_swapchain);
        if (FAILED(hr) || !char_swapchain)
        {
            std::fprintf(stderr, "[dcomp_vk] CreateSwapChainForComposition failed: 0x%08lx\n",
                         static_cast<unsigned long>(hr));
            return false;
        }

        for (auto& slot : char_slots)
        {
            if (!ensure_single_slot(slot, w, h))
            {
                destroy_char_swap_resources();
                return false;
            }
        }

        char_swap_w = w;
        char_swap_h = h;
        char_warmup_frames = 0;
        char_recent_dirty = {};
        char_recent_head = 0;
        next_char_slot = 0;
        return true;
    }

    std::size_t acquire_free_char_slot() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(present_mutex_);
            for (std::size_t attempt = 0; attempt < kSharedSlotCount; ++attempt)
            {
                const std::size_t cand = (next_char_slot + attempt) % kSharedSlotCount;
                if (!char_slots[cand].busy_in_present)
                {
                    next_char_slot = (cand + 1U) % kSharedSlotCount;
                    return cand;
                }
            }
        }
        drain_present_worker();
        std::lock_guard<std::mutex> lock(present_mutex_);
        const std::size_t idx = next_char_slot % kSharedSlotCount;
        next_char_slot = (idx + 1U) % kSharedSlotCount;
        return idx;
    }

    bool submit_recorded_commands(bool signal_d3d_bridge, std::uint64_t wait_d3d_val,
                                  std::uint64_t* out_vk_signal_value) noexcept
    {
        if (out_vk_signal_value)
            *out_vk_signal_value = 0;
        if (!recording)
            return true;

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
        if (signal_d3d_bridge)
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
        layered_recording = false;
        pending = true;
        if (out_vk_signal_value)
            *out_vk_signal_value = vk_done_val;
        return true;
    }
};

DCompVkPresenter::DCompVkPresenter() : impl_(std::make_unique<Impl>()) {}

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
    p.opaque_char_backdrop = !transparent_alpha;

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
            {
                safe_release(dxgi_dev1);
                throw std::runtime_error("cannot create bidirectional shared D3D11 fences");
            }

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
            {
                safe_release(dxgi_dev1);
                throw std::runtime_error("cannot create Vulkan timeline semaphores");
            }

            auto import_sem = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
                vkGetDeviceProcAddr(p.device, "vkImportSemaphoreWin32HandleKHR"));
            if (!import_sem)
            {
                safe_release(dxgi_dev1);
                throw std::runtime_error("vkImportSemaphoreWin32HandleKHR unavailable");
            }

            VkImportSemaphoreWin32HandleInfoKHR ishi{};
            ishi.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
            ishi.semaphore = p.vk_to_d3d_sem;
            ishi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE_BIT;
            ishi.handle = p.vk_to_d3d_nt;
            if (import_sem(p.device, &ishi) != VK_SUCCESS)
            {
                safe_release(dxgi_dev1);
                throw std::runtime_error("cannot import vk_to_d3d D3D11 fence into Vulkan");
            }

            ishi.semaphore = p.d3d_to_vk_sem;
            ishi.handle = p.d3d_to_vk_nt;
            if (import_sem(p.device, &ishi) != VK_SUCCESS)
            {
                safe_release(dxgi_dev1);
                throw std::runtime_error("cannot import d3d_to_vk D3D11 fence into Vulkan");
            }

            // 绑定同卡 IDXGIDevice 以原生支持 CreateSurface (静态背景) 与 CreateVirtualSurface (按需 UI)。
            const HRESULT dcomp_hr = ::DCompositionCreateDevice(
                dxgi_dev1, __uuidof(IDCompositionDevice),
                reinterpret_cast<void**>(&p.dcomp_device));
            safe_release(dxgi_dev1);
            if (FAILED(dcomp_hr) || !p.dcomp_device)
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

int DCompVkPresenter::poll_async_status() noexcept
{
    return impl_->async_present_status.exchange(0, std::memory_order_acq_rel);
}

bool DCompVkPresenter::begin_layered_frame(int width, int height,
                                           const nekomote_vk_layer_plan& plan,
                                           nekomote_vk_target* out_target) noexcept
{
    auto& p = *impl_;
    if (!out_target || width <= 0 || height <= 0 || p.recording || !p.device)
        return false;
    if (!wait_ready())
        return false;
    if (!p.ensure_output_image(width, height))
        return false;

    const bool need_bg_gpu = (plan.bg_dirty != 0 && plan.bg_transparent_empty == 0);
    const bool need_char_gpu = (plan.char_dirty != 0 && plan.char_visible != 0);
    const bool need_ui_gpu = (plan.ui_dirty != 0 && plan.ui_visible != 0);

    if (need_bg_gpu)
    {
        bool bg_busy = false;
        {
            std::lock_guard<std::mutex> lock(p.present_mutex_);
            bg_busy = p.bg_slot.busy_in_present;
        }
        if (bg_busy)
            p.drain_present_worker();
        if (!p.ensure_single_slot(p.bg_slot, width, height))
            return false;
    }

    if (need_char_gpu)
    {
        const int cw = plan.char_surface_rect.right - plan.char_surface_rect.left;
        const int ch = plan.char_surface_rect.bottom - plan.char_surface_rect.top;
        if (cw <= 0 || ch <= 0 || !p.ensure_char_swapchain_and_slots(cw, ch))
            return false;
        p.frame_char_slot_idx = p.acquire_free_char_slot();
    }

    if (need_ui_gpu)
    {
        bool ui_busy = false;
        {
            std::lock_guard<std::mutex> lock(p.present_mutex_);
            ui_busy = p.ui_slot.busy_in_present;
        }
        if (ui_busy)
            p.drain_present_worker();
        if (!p.ensure_single_slot(p.ui_slot, width, height))
            return false;
    }

    p.frame_used_bg_slot = false;
    p.frame_used_char_slot = false;
    p.frame_used_ui_slot = false;

    if (!need_bg_gpu && !need_char_gpu && !need_ui_gpu)
    {
        out_target->commands = VK_NULL_HANDLE;
        out_target->image_view = VK_NULL_HANDLE;
        out_target->width = width;
        out_target->height = height;
        return true;
    }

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
    p.recording = true;
    p.layered_recording = true;
    p.legacy_present_frame = false;

    out_target->commands = p.commands;
    out_target->image_view = p.output_view;
    out_target->width = width;
    out_target->height = height;
    return true;
}

void DCompVkPresenter::record_bg_blit() noexcept
{
    auto& p = *impl_;
    if (!p.recording || !p.layered_recording || p.bg_slot.vk_image == VK_NULL_HANDLE)
        return;

    record_barrier(p.commands, p.output_image, p.output_layout,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    record_barrier(p.commands, p.bg_slot.vk_image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, p.output_h, 0};
    blit.srcOffsets[1] = {p.output_w, 0, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {p.bg_slot.width, p.bg_slot.height, 1};
    vkCmdBlitImage(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   p.bg_slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   VK_FILTER_NEAREST);

    if (p.opaque_char_backdrop && p.bg_cache_image != VK_NULL_HANDLE)
    {
        record_barrier(p.commands, p.bg_cache_image, p.bg_cache_layout,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy_region{};
        copy_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy_region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy_region.extent = {static_cast<std::uint32_t>(p.output_w),
                              static_cast<std::uint32_t>(p.output_h), 1U};
        vkCmdCopyImage(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       p.bg_cache_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
        record_barrier(p.commands, p.bg_cache_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        p.bg_cache_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        p.bg_cache_valid = true;
    }

    record_barrier(p.commands, p.bg_slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_GENERAL);
    record_barrier(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    p.frame_used_bg_slot = true;
}

void DCompVkPresenter::record_prepare_char_backdrop(nekomote_vk_rect char_surface_rect) noexcept
{
    auto& p = *impl_;
    if (!p.recording || !p.layered_recording)
        return;
    if (!p.opaque_char_backdrop || !p.bg_cache_valid || p.bg_cache_image == VK_NULL_HANDLE)
    {
        record_clear_rect(char_surface_rect);
        return;
    }

    const int x0 = std::clamp<int>(char_surface_rect.left, 0, p.output_w);
    const int x1 = std::clamp<int>(char_surface_rect.right, 0, p.output_w);
    const int y0 = std::clamp<int>(p.output_h - char_surface_rect.bottom, 0, p.output_h);
    const int y1 = std::clamp<int>(p.output_h - char_surface_rect.top, 0, p.output_h);
    if (x1 <= x0 || y1 <= y0)
        return;

    record_barrier(p.commands, p.output_image, p.output_layout,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy_region{};
    copy_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy_region.srcOffset = {x0, y0, 0};
    copy_region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy_region.dstOffset = {x0, y0, 0};
    copy_region.extent = {static_cast<std::uint32_t>(x1 - x0),
                          static_cast<std::uint32_t>(y1 - y0), 1U};
    vkCmdCopyImage(p.commands, p.bg_cache_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   p.output_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
    record_barrier(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

void DCompVkPresenter::record_clear_rect(nekomote_vk_rect screen_rect) noexcept
{
    auto& p = *impl_;
    if (!p.recording || !p.layered_recording)
        return;

    const int x0 = std::clamp<int>(screen_rect.left, 0, p.output_w);
    const int x1 = std::clamp<int>(screen_rect.right, 0, p.output_w);
    const int y0 = std::clamp<int>(p.output_h - screen_rect.bottom, 0, p.output_h);
    const int y1 = std::clamp<int>(p.output_h - screen_rect.top, 0, p.output_h);
    if (x1 <= x0 || y1 <= y0)
        return;

    record_color_write_barrier(p.commands);
    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = p.output_view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.offset = {x0, y0};
    ri.renderArea.extent = {static_cast<std::uint32_t>(x1 - x0),
                            static_cast<std::uint32_t>(y1 - y0)};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    vkCmdBeginRendering(p.commands, &ri);
    vkCmdEndRendering(p.commands);
}

void DCompVkPresenter::record_char_blit(nekomote_vk_rect char_surface_rect) noexcept
{
    auto& p = *impl_;
    if (!p.recording || !p.layered_recording || p.frame_char_slot_idx >= kSharedSlotCount)
        return;

    Impl::SharedSlot& slot = p.char_slots[p.frame_char_slot_idx];
    const RECT sr = clamp_win_rect(char_surface_rect, p.output_w, p.output_h);
    if (!rect_nonempty(sr) || slot.vk_image == VK_NULL_HANDLE ||
        (sr.right - sr.left) != slot.width || (sr.bottom - sr.top) != slot.height)
        return;

    record_barrier(p.commands, p.output_image, p.output_layout,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    record_barrier(p.commands, slot.vk_image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {static_cast<std::int32_t>(sr.left),
                          static_cast<std::int32_t>(p.output_h - sr.top), 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(sr.right),
                          static_cast<std::int32_t>(p.output_h - sr.bottom), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstOffsets[1] = {slot.width, slot.height, 1};
    vkCmdBlitImage(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.vk_image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);

    record_barrier(p.commands, slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_GENERAL);
    record_barrier(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    p.frame_used_char_slot = true;
}

void DCompVkPresenter::record_ui_blit(nekomote_vk_rect ui_dirty_rect) noexcept
{
    auto& p = *impl_;
    if (!p.recording || !p.layered_recording || p.ui_slot.vk_image == VK_NULL_HANDLE)
        return;

    const RECT ur = clamp_win_rect(ui_dirty_rect, p.output_w, p.output_h);
    if (!rect_nonempty(ur))
        return;

    record_barrier(p.commands, p.output_image, p.output_layout,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    record_barrier(p.commands, p.ui_slot.vk_image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {static_cast<std::int32_t>(ur.left),
                          static_cast<std::int32_t>(p.output_h - ur.top), 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(ur.right),
                          static_cast<std::int32_t>(p.output_h - ur.bottom), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {static_cast<std::int32_t>(ur.left), static_cast<std::int32_t>(ur.top), 0};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(ur.right),
                          static_cast<std::int32_t>(ur.bottom), 1};
    vkCmdBlitImage(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   p.ui_slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   VK_FILTER_NEAREST);

    record_barrier(p.commands, p.ui_slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_GENERAL);
    record_barrier(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    p.frame_used_ui_slot = true;
}

int DCompVkPresenter::present_layered(const nekomote_vk_layer_plan& plan) noexcept
{
    auto& p = *impl_;
    const bool any_dcomp_action =
        (plan.bg_dirty != 0 || plan.char_dirty != 0 || plan.ui_dirty != 0);
    if (!any_dcomp_action && !p.recording)
        return 0;

    std::uint64_t wait_d3d_val = 0;
    const bool signal_bridge =
        (p.frame_used_bg_slot || p.frame_used_char_slot || p.frame_used_ui_slot);
    if (signal_bridge)
    {
        std::lock_guard<std::mutex> lock(p.present_mutex_);
        if (p.frame_used_bg_slot)
            wait_d3d_val = std::max(wait_d3d_val, p.bg_slot.d3d_done_value);
        if (p.frame_used_char_slot)
            wait_d3d_val =
                std::max(wait_d3d_val, p.char_slots[p.frame_char_slot_idx].d3d_done_value);
        if (p.frame_used_ui_slot)
            wait_d3d_val = std::max(wait_d3d_val, p.ui_slot.d3d_done_value);
    }

    std::uint64_t vk_done_val = 0;
    if (p.recording)
    {
        if (!p.submit_recorded_commands(signal_bridge, wait_d3d_val, &vk_done_val))
            return -1;
    }

    if (!any_dcomp_action || !p.present_worker_started)
        return 0;

    {
        std::lock_guard<std::mutex> lock(p.present_mutex_);
        Impl::PresentJob& q = p.queued_job_;
        if (plan.bg_dirty != 0)
        {
            if (q.valid && q.has_bg && !q.bg_transparent_empty && plan.bg_transparent_empty != 0)
                p.bg_slot.busy_in_present = false;
            q.has_bg = true;
            q.bg_transparent_empty = (plan.bg_transparent_empty != 0);
            if (!q.bg_transparent_empty && p.frame_used_bg_slot)
                p.bg_slot.busy_in_present = true;
        }

        if (plan.char_dirty != 0)
        {
            const bool coalescing_prev = (q.valid && q.has_char && q.char_visible);
            const RECT prev_dirty = coalescing_prev ? q.char_dirty_rect : RECT{0, 0, 0, 0};
            if (coalescing_prev && q.char_slot >= 0)
                p.char_slots[static_cast<std::size_t>(q.char_slot)].busy_in_present = false;

            q.has_char = true;
            q.char_visible = (plan.char_visible != 0 && p.frame_used_char_slot);
            if (q.char_visible)
            {
                p.char_slots[p.frame_char_slot_idx].busy_in_present = true;
                q.char_slot = static_cast<int>(p.frame_char_slot_idx);
                q.char_surface_rect = clamp_win_rect(plan.char_surface_rect, p.output_w, p.output_h);
                const int cw = q.char_surface_rect.right - q.char_surface_rect.left;
                const int ch = q.char_surface_rect.bottom - q.char_surface_rect.top;
                const RECT cur_union = clamp_win_rect(plan.char_dirty_rect, cw, ch);
                q.char_dirty_rect = union_win_rect(prev_dirty, cur_union);
                if (coalescing_prev)
                {
                    // 若前一帧尚未被工作线程消费，合并为单个外接矩形以严格保证 Present1 不重叠不变量。
                    q.char_dirty_rects[0] = q.char_dirty_rect;
                    q.char_dirty_rect_count = 1U;
                }
                else
                {
                    std::size_t out_n = 0;
                    const int32_t in_n = std::clamp<int32_t>(
                        plan.char_dirty_rect_count, 0, NEKOMOTE_VK_MAX_DIRTY_RECTS);
                    for (int32_t ri = 0; ri < in_n; ++ri)
                    {
                        const RECT cr = clamp_win_rect(plan.char_dirty_rects[ri], cw, ch);
                        if (rect_nonempty(cr))
                            q.char_dirty_rects[out_n++] = cr;
                    }
                    if (out_n == 0)
                    {
                        q.char_dirty_rects[0] = q.char_dirty_rect;
                        out_n = 1U;
                    }
                    q.char_dirty_rect_count = out_n;
                }
            }
            else
            {
                q.char_slot = -1;
                q.char_dirty_rect = {};
                q.char_dirty_rect_count = 0;
            }
        }

        if (plan.ui_dirty != 0)
        {
            if (q.valid && q.has_ui && q.ui_visible && plan.ui_visible == 0)
                p.ui_slot.busy_in_present = false;
            const RECT prev_ui_dirty =
                (q.valid && q.has_ui && q.ui_visible) ? q.ui_dirty_rect : RECT{0, 0, 0, 0};
            q.has_ui = true;
            q.ui_visible = (plan.ui_visible != 0 && p.frame_used_ui_slot);
            if (q.ui_visible)
            {
                p.ui_slot.busy_in_present = true;
                q.ui_dirty_rect = union_win_rect(
                    prev_ui_dirty, clamp_win_rect(plan.ui_dirty_rect, p.output_w, p.output_h));
                q.ui_live_bounds = clamp_win_rect(plan.ui_live_bounds, p.output_w, p.output_h);
            }
            else
            {
                q.ui_dirty_rect = {};
                q.ui_live_bounds = {};
            }
        }

        q.vk_done_val = std::max(q.vk_done_val, vk_done_val);
        q.valid = true;
    }
    p.present_cv_.notify_one();
    return 0;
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
    if (present && !p.ensure_char_swapchain_and_slots(width, height))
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
    p.legacy_present_frame = present;
    p.layered_recording = false;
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
        p.legacy_present_frame = false;
        return -1;
    }

    const bool want_present = p.legacy_present_frame;
    p.legacy_present_frame = false;
    std::size_t slot_idx = 0;
    std::uint64_t wait_d3d_val = 0;
    if (want_present && p.recording)
    {
        slot_idx = p.acquire_free_char_slot();
        Impl::SharedSlot& slot = p.char_slots[slot_idx];
        {
            std::lock_guard<std::mutex> lock(p.present_mutex_);
            wait_d3d_val = slot.d3d_done_value;
        }
        record_barrier(p.commands, p.output_image, p.output_layout,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        record_barrier(p.commands, slot.vk_image, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);

        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[0] = {0, p.output_h, 0};
        blit.srcOffsets[1] = {p.output_w, 0, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {slot.width, slot.height, 1};
        vkCmdBlitImage(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_NEAREST);

        record_barrier(p.commands, slot.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_GENERAL);
        record_barrier(p.commands, p.output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        p.output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }

    std::uint64_t vk_done_val = 0;
    if (!p.submit_recorded_commands(want_present, wait_d3d_val, &vk_done_val))
        return -1;
    if (!want_present || vk_done_val == 0)
        return 0;

    {
        std::lock_guard<std::mutex> lock(p.present_mutex_);
        p.clear_queued_job_locked();
        p.char_slots[slot_idx].busy_in_present = true;
        p.queued_job_.valid = true;
        p.queued_job_.vk_done_val = vk_done_val;
        p.queued_job_.has_char = true;
        p.queued_job_.char_visible = true;
        p.queued_job_.char_slot = static_cast<int>(slot_idx);
        p.queued_job_.char_surface_rect = {0, 0, static_cast<LONG>(p.char_swap_w),
                                           static_cast<LONG>(p.char_swap_h)};
        p.queued_job_.char_dirty_rect = p.queued_job_.char_surface_rect;
        p.queued_job_.char_dirty_rects[0] = p.queued_job_.char_surface_rect;
        p.queued_job_.char_dirty_rect_count = 1U;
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

    if (!p.submit_recorded_commands(false, 0, nullptr) || !wait_ready())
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
