#include <nekomote/host_vulkan/host.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_CHECK(op, msg)                                                                          \
    do                                                                                             \
    {                                                                                              \
        VkResult _r = (op);                                                                        \
        if (_r != VK_SUCCESS)                                                                      \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", msg, (int)_r);                      \
            return -1;                                                                             \
        }                                                                                          \
    } while (0)

static const uint64_t GPU_WAIT_NS = 5000000000ULL;

static uint32_t find_memory_type(VkPhysicalDevice pd, uint32_t filter, VkMemoryPropertyFlags props)
{
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((filter & (1u << i)) && (mem.memoryTypes[i].propertyFlags & props) == props)
            return i;
    fprintf(stderr, "[host_vulkan] no suitable memory type\n");
    return 0xFFFFFFFF;
}

static void record_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_l,
                           VkImageLayout new_l, VkPipelineStageFlags2 extra_src_stage)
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
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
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
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            break;
        default:
            break;
    }
    VkImageMemoryBarrier2 b = {0};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.srcStageMask = src_stage | extra_src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    VkDependencyInfo dep = {0};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

static int create_output_image(VkHostC* h, int w, int hgt)
{
    if (h->output_view)
        vkDestroyImageView(h->device, h->output_view, NULL);
    if (h->output_image)
        vkDestroyImage(h->device, h->output_image, NULL);
    if (h->output_memory)
        vkFreeMemory(h->device, h->output_memory, NULL);
    h->output_view = VK_NULL_HANDLE;
    h->output_image = VK_NULL_HANDLE;
    h->output_memory = VK_NULL_HANDLE;

    VkImageCreateInfo img = {0};
    img.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img.imageType = VK_IMAGE_TYPE_2D;
    img.format = VK_FORMAT_R8G8B8A8_UNORM;
    img.extent.width = (uint32_t)w;
    img.extent.height = (uint32_t)hgt;
    img.extent.depth = 1;
    img.mipLevels = 1;
    img.arrayLayers = 1;
    img.samples = VK_SAMPLE_COUNT_1_BIT;
    img.tiling = VK_IMAGE_TILING_OPTIMAL;
    img.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    img.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(h->device, &img, NULL, &h->output_image), "create output image");

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(h->device, h->output_image, &req);
    uint32_t mt = find_memory_type(h->physical_device, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF)
        return -1;
    VkMemoryAllocateInfo alloc = {0};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = mt;
    VK_CHECK(vkAllocateMemory(h->device, &alloc, NULL, &h->output_memory), "alloc output memory");
    if (h->pageable_memory && h->set_memory_priority)
    {
        const float prio = h->memory_priority > 0.0f ? h->memory_priority : 0.75f;
        h->set_memory_priority(h->device, h->output_memory, prio);
    }
    VK_CHECK(vkBindImageMemory(h->device, h->output_image, h->output_memory, 0), "bind output");

    VkImageViewCreateInfo view = {0};
    view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = h->output_image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = VK_FORMAT_R8G8B8A8_UNORM;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view.subresourceRange.levelCount = 1;
    view.subresourceRange.layerCount = 1;
    VK_CHECK(vkCreateImageView(h->device, &view, NULL, &h->output_view), "create output view");

    h->output_w = w;
    h->output_h = hgt;
    h->output_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 0;
}

static void destroy_swapchain(VkHostC* h)
{
    for (uint32_t i = 0; i < h->swap_image_count; ++i)
        if (h->swap_finished[i])
            vkDestroySemaphore(h->device, h->swap_finished[i], NULL);
    free(h->swap_finished);
    h->swap_finished = NULL;
    free(h->swap_images);
    h->swap_images = NULL;
    h->swap_image_count = 0;
    if (h->swapchain)
        vkDestroySwapchainKHR(h->device, h->swapchain, NULL);
    h->swapchain = VK_NULL_HANDLE;
}

static int create_swapchain(VkHostC* h, int w, int hgt)
{
    VK_CHECK(vkDeviceWaitIdle(h->device), "wait swapchain rebuild");
    h->pending = 0;

    destroy_swapchain(h);

    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(h->physical_device, h->surface, &caps),
             "query surface caps");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
    {
        fprintf(stderr, "[host_vulkan] surface cannot accept blit\n");
        return -1;
    }
    h->extent = caps.currentExtent;
    if (h->extent.width == 0xFFFFFFFF || h->extent.height == 0xFFFFFFFF)
    {
        uint32_t cw = (uint32_t)w;
        uint32_t ch = (uint32_t)hgt;
        if (h->extent.width == 0xFFFFFFFF)
            h->extent.width = cw < caps.minImageExtent.width   ? caps.minImageExtent.width
                              : cw > caps.maxImageExtent.width ? caps.maxImageExtent.width
                                                               : cw;
        if (h->extent.height == 0xFFFFFFFF)
            h->extent.height = ch < caps.minImageExtent.height   ? caps.minImageExtent.height
                               : ch > caps.maxImageExtent.height ? caps.maxImageExtent.height
                                                                 : ch;
    }
    if (!h->extent.width || !h->extent.height)
    {
        fprintf(stderr, "[host_vulkan] surface unavailable\n");
        return -1;
    }

    uint32_t n = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(h->physical_device, h->surface, &n, NULL),
             "query surface formats");
    if (!n)
    {
        fprintf(stderr, "[host_vulkan] no surface formats\n");
        return -1;
    }
    VkSurfaceFormatKHR* formats = malloc(sizeof(VkSurfaceFormatKHR) * n);
    if (!formats)
    {
        fprintf(stderr, "[host_vulkan] alloc failed: surface formats\n");
        return -1;
    }
    const VkResult read_formats =
        vkGetPhysicalDeviceSurfaceFormatsKHR(h->physical_device, h->surface, &n, formats);
    if (read_formats != VK_SUCCESS)
    {
        free(formats);
        fprintf(stderr, "[host_vulkan] read surface formats: VkResult %d\n", (int)read_formats);
        return -1;
    }
    VkSurfaceFormatKHR selected = formats[0];
    for (uint32_t i = 0; i < n; ++i)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM)
        {
            selected = formats[i];
            break;
        }
    free(formats);
    if (selected.format == VK_FORMAT_UNDEFINED)
        selected.format = VK_FORMAT_B8G8R8A8_UNORM;
    if (selected.format != VK_FORMAT_B8G8R8A8_UNORM && selected.format != VK_FORMAT_R8G8B8A8_UNORM)
    {
        fprintf(stderr, "[host_vulkan] no UNORM presentation format\n");
        return -1;
    }
    VkFormatProperties source_props, dest_props;
    vkGetPhysicalDeviceFormatProperties(h->physical_device, VK_FORMAT_R8G8B8A8_UNORM,
                                        &source_props);
    vkGetPhysicalDeviceFormatProperties(h->physical_device, selected.format, &dest_props);
    if (!(source_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        !(dest_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
    {
        fprintf(stderr, "[host_vulkan] no GPU presentation blit support\n");
        return -1;
    }
    h->surface_format = selected.format;

    VkPresentModeKHR chosen_present_mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t min_desired_images = 2;
#ifdef _WIN32
    /* Windows DWM 下 Progman 子窗口被前台窗口完全遮挡时，FIFO 交换链可能暂停翻转回收导致围栏超时；
     * 宿主循环已自行按目标 FPS 定时节流，优先选用无阻塞的 MAILBOX 或 IMMEDIATE 呈现模式。 */
    {
        uint32_t pm_count = 0;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(h->physical_device, h->surface, &pm_count,
                                                      NULL) == VK_SUCCESS &&
            pm_count > 0)
        {
            VkPresentModeKHR* modes = calloc(pm_count, sizeof(*modes));
            if (modes)
            {
                if (vkGetPhysicalDeviceSurfacePresentModesKHR(h->physical_device, h->surface,
                                                              &pm_count, modes) == VK_SUCCESS)
                {
                    int has_mailbox = 0;
                    int has_immediate = 0;
                    for (uint32_t i = 0; i < pm_count; ++i)
                    {
                        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
                            has_mailbox = 1;
                        else if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
                            has_immediate = 1;
                    }
                    if (has_mailbox)
                    {
                        chosen_present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                        min_desired_images = 3;
                    }
                    else if (has_immediate)
                    {
                        chosen_present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                    }
                }
                free(modes);
            }
        }
    }
#endif
    uint32_t image_count =
        caps.minImageCount < min_desired_images ? min_desired_images : caps.minImageCount;
    if (caps.maxImageCount)
        image_count = image_count > caps.maxImageCount ? caps.maxImageCount : image_count;

    VkSwapchainCreateInfoKHR info = {0};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = h->surface;
    info.minImageCount = image_count;
    info.imageFormat = selected.format;
    info.imageColorSpace = selected.colorSpace;
    info.imageExtent = h->extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    const VkCompositeAlphaFlagBitsKHR opaque_modes[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR};
    const VkCompositeAlphaFlagBitsKHR transparent_modes[] = {
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR};
    const VkCompositeAlphaFlagBitsKHR* alpha_modes =
        h->prefer_transparent_alpha ? transparent_modes : opaque_modes;
    for (size_t i = 0; i < sizeof(opaque_modes) / sizeof(opaque_modes[0]); ++i)
        if (caps.supportedCompositeAlpha & alpha_modes[i])
        {
            info.compositeAlpha = alpha_modes[i];
            break;
        }
    info.presentMode = chosen_present_mode;
    info.clipped = VK_TRUE;
    VK_CHECK(vkCreateSwapchainKHR(h->device, &info, NULL, &h->swapchain), "create swapchain");

    VK_CHECK(vkGetSwapchainImagesKHR(h->device, h->swapchain, &n, NULL), "query swap images");
    if (!n)
    {
        fprintf(stderr, "[host_vulkan] swapchain returned zero images\n");
        return -1;
    }
    h->swap_images = malloc(sizeof(VkImage) * n);
    if (!h->swap_images)
    {
        fprintf(stderr, "[host_vulkan] alloc failed: swapchain images\n");
        return -1;
    }
    VK_CHECK(vkGetSwapchainImagesKHR(h->device, h->swapchain, &n, h->swap_images),
             "read swap images");
    h->swap_finished = calloc(n, sizeof(VkSemaphore));
    if (!h->swap_finished)
    {
        fprintf(stderr, "[host_vulkan] alloc failed: swap semaphores\n");
        free(h->swap_images);
        h->swap_images = NULL;
        return -1;
    }
    h->swap_image_count = n;
    for (uint32_t i = 0; i < n; ++i)
    {
        VkSemaphoreCreateInfo sem = {0};
        sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VK_CHECK(vkCreateSemaphore(h->device, &sem, NULL, &h->swap_finished[i]),
                 "create swap semaphore");
    }
    h->requested_w = w;
    h->requested_h = hgt;
    h->recreate = 0;
    return 0;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL
validation_messenger(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                     VkDebugUtilsMessageTypeFlagsEXT types,
                     const VkDebugUtilsMessengerCallbackDataEXT* data, void* userdata)
{
    (void)types;
    VkHostC* h = userdata;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        __atomic_fetch_add(&h->validation_errors, 1U, __ATOMIC_RELAXED);
    else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        __atomic_fetch_add(&h->validation_warnings, 1U, __ATOMIC_RELAXED);
    fprintf(stderr, "[host_vulkan][validation] %s: %s\n",
            (data && data->pMessageIdName) ? data->pMessageIdName : "vulkan",
            (data && data->pMessage) ? data->pMessage : "");
    return VK_FALSE;
}

#ifdef _WIN32
/* Windows 部分厂商驱动（如 AMD 专有 Vulkan ICD）不暴露 VK_EXT_pci_bus_info，
 * 但 Vulkan 1.1+ 核心支持 VkPhysicalDeviceIDProperties 的设备 LUID；可通过内核 WDDM 接口查询真实 PCI 地址。 */
typedef UINT NekomoteD3dkmtHandle;
typedef struct NekomoteD3dkmtOpenAdapterFromLuid
{
    LUID adapter_luid;
    NekomoteD3dkmtHandle adapter;
} NekomoteD3dkmtOpenAdapterFromLuid;
typedef struct NekomoteD3dkmtCloseAdapter
{
    NekomoteD3dkmtHandle adapter;
} NekomoteD3dkmtCloseAdapter;
typedef struct NekomoteD3dkmtQueryAdapterInfo
{
    NekomoteD3dkmtHandle adapter;
    UINT type;
    void* private_driver_data;
    UINT private_driver_data_size;
} NekomoteD3dkmtQueryAdapterInfo;
typedef struct NekomoteD3dkmtAdapterAddress
{
    UINT bus_number;
    UINT device_number;
    UINT function_number;
} NekomoteD3dkmtAdapterAddress;
typedef LONG(WINAPI* PfnD3dkmtOpenAdapterFromLuid)(NekomoteD3dkmtOpenAdapterFromLuid*);
typedef LONG(WINAPI* PfnD3dkmtQueryAdapterInfo)(const NekomoteD3dkmtQueryAdapterInfo*);
typedef LONG(WINAPI* PfnD3dkmtCloseAdapter)(const NekomoteD3dkmtCloseAdapter*);

static int read_win32_luid_pci(VkPhysicalDevice device, char out[32])
{
    VkPhysicalDeviceIDProperties id_props = {0};
    id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 properties = {0};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &id_props;
    vkGetPhysicalDeviceProperties2(device, &properties);
    if (!id_props.deviceLUIDValid)
        return 0;

    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi)
        gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi)
        return 0;
    PfnD3dkmtOpenAdapterFromLuid open_fn =
        (PfnD3dkmtOpenAdapterFromLuid)(void (*)(void))GetProcAddress(
            gdi, "D3DKMTOpenAdapterFromLuid");
    PfnD3dkmtQueryAdapterInfo query_fn =
        (PfnD3dkmtQueryAdapterInfo)(void (*)(void))GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    PfnD3dkmtCloseAdapter close_fn =
        (PfnD3dkmtCloseAdapter)(void (*)(void))GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!open_fn || !query_fn || !close_fn)
        return 0;

    NekomoteD3dkmtOpenAdapterFromLuid open_req = {0};
    memcpy(&open_req.adapter_luid, id_props.deviceLUID, sizeof(LUID));
    if (open_fn(&open_req) != 0)
        return 0;

    NekomoteD3dkmtAdapterAddress addr = {0};
    NekomoteD3dkmtQueryAdapterInfo qinfo = {0};
    qinfo.adapter = open_req.adapter;
    qinfo.type = 6U; /* KMTQAITYPE_ADAPTERADDRESS */
    qinfo.private_driver_data = &addr;
    qinfo.private_driver_data_size = sizeof(addr);
    const LONG qstatus = query_fn(&qinfo);

    NekomoteD3dkmtCloseAdapter close_req = {open_req.adapter};
    (void)close_fn(&close_req);

    if (qstatus != 0 || addr.device_number > 31U || addr.function_number > 7U)
        return 0;
    const unsigned domain = (addr.bus_number >> 8U) & 0xffffU;
    const unsigned bus = addr.bus_number & 0xffU;
    if (domain > 0xffffU)
        return 0;
    snprintf(out, 32, "pci:%04x:%02x:%02x.%x", domain, bus, addr.device_number,
             addr.function_number);
    return 1;
}
#endif

static int read_pci(VkInstance instance, VkPhysicalDevice device, int supported, char out[32])
{
    if (!instance)
        return 0;
    if (supported)
    {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci = {0};
        pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 properties = {0};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &pci;
        vkGetPhysicalDeviceProperties2(device, &properties);
        snprintf(out, 32, "pci:%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice,
                 pci.pciFunction);
        return 1;
    }
#ifdef _WIN32
    return read_win32_luid_pci(device, out);
#else
    return 0;
#endif
}

static int valid_pci(const char* selector)
{
    unsigned domain, bus, device, function;
    char normalized[32];
    if (strlen(selector) != 16 ||
        sscanf(selector, "pci:%4x:%2x:%2x.%1x", &domain, &bus, &device, &function) != 4 ||
        domain > 0xffff || bus > 0xff || device > 31 || function > 7)
        return 0;
    snprintf(normalized, sizeof(normalized), "pci:%04x:%02x:%02x.%x", domain, bus, device,
             function);
    return !strcmp(selector, normalized);
}

int vk_host_c_create_instance(VkHostC* h, const char** extensions, uint32_t ext_count)
{
    const char* validation = getenv("NEKOMOTE_VK_VALIDATION");
    const int enable_validation = validation && strcmp(validation, "1") == 0;
    if (!h || h->instance || (ext_count && !extensions) || ext_count > UINT32_MAX - 1 ||
        (validation && *validation && strcmp(validation, "0") && !enable_validation))
    {
        fprintf(stderr, "[host_vulkan] invalid instance input or NEKOMOTE_VK_VALIDATION (0|1)\n");
        return -1;
    }
    uint32_t loader_version = 0;
    VK_CHECK(vkEnumerateInstanceVersion(&loader_version), "enumerate instance version");
    if (loader_version < VK_API_VERSION_1_4)
    {
        fprintf(stderr, "[host_vulkan] Vulkan 1.4 loader required (found %u.%u)\n",
                VK_API_VERSION_MAJOR(loader_version), VK_API_VERSION_MINOR(loader_version));
        return -1;
    }
    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "NekoMote";
    app.pEngineName = "NekoMote";
    app.apiVersion = VK_API_VERSION_1_4;

    VkDebugUtilsMessengerCreateInfoEXT messenger = {0};
    messenger.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    messenger.pfnUserCallback = validation_messenger;
    messenger.pUserData = h;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    VkInstanceCreateInfo info = {0};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    const char** enabled_extensions = calloc((size_t)ext_count + 1, sizeof(*enabled_extensions));
    if (!enabled_extensions)
        return -1;
    if (ext_count)
        memcpy(enabled_extensions, extensions, (size_t)ext_count * sizeof(*extensions));
    info.enabledExtensionCount = ext_count;
    info.ppEnabledExtensionNames = enabled_extensions;
    if (enable_validation)
    {
        enabled_extensions[info.enabledExtensionCount++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        info.enabledLayerCount = 1;
        info.ppEnabledLayerNames = &layer;
        info.pNext = &messenger;
    }
    const VkResult result = vkCreateInstance(&info, NULL, &h->instance);
    free(enabled_extensions);
    if (result != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] create instance: VkResult %d%s\n", (int)result,
                enable_validation ? " (Khronos validation required)" : "");
        return -1;
    }
    if (enable_validation)
    {
        PFN_vkCreateDebugUtilsMessengerEXT create_messenger =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
                h->instance, "vkCreateDebugUtilsMessengerEXT");
        if (!create_messenger)
        {
            fprintf(stderr, "[host_vulkan] validation messenger unavailable\n");
            return -1;
        }
        VK_CHECK(create_messenger(h->instance, &messenger, NULL, &h->debug_messenger),
                 "create validation messenger");
        fprintf(stderr, "[host_vulkan] Khronos validation enabled\n");
    }
    return 0;
}

int vk_host_c_select_device(VkHostC* h, VkSurfaceKHR surface, const char* pci_selector)
{
    if (!h)
        return -1;
    h->surface = surface;
    h->physical_device = VK_NULL_HANDLE;
    if (pci_selector && *pci_selector && !valid_pci(pci_selector))
    {
        fprintf(stderr, "[host_vulkan] invalid PCI selector: %s\n", pci_selector);
        return -1;
    }
    const int explicit_pci = pci_selector && *pci_selector;
    char selected_pci[32] = "unavailable";
    uint32_t count = 0;
    VkPhysicalDevice* devices = NULL;
    VkExtensionProperties* extensions = NULL;
    VkQueueFamilyProperties* queues = NULL;
    int result = -1;
#define SELECT_CHECK(op, message)                                                                  \
    do                                                                                             \
    {                                                                                              \
        const VkResult status = (op);                                                              \
        if (status != VK_SUCCESS)                                                                  \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", message, (int)status);              \
            goto cleanup;                                                                          \
        }                                                                                          \
    } while (0)
    SELECT_CHECK(vkEnumeratePhysicalDevices(h->instance, &count, NULL), "enumerate devices");
    if (!count)
        goto cleanup;
    devices = calloc(count, sizeof(*devices));
    if (!devices)
        goto cleanup;
    SELECT_CHECK(vkEnumeratePhysicalDevices(h->instance, &count, devices), "read devices");
    int best = -1;
    for (uint32_t d = 0; d < count; ++d)
    {
        uint32_t n = 0;
        SELECT_CHECK(vkEnumerateDeviceExtensionProperties(devices[d], NULL, &n, NULL),
                     "enumerate device extensions");
        if (!n)
            continue;
        extensions = calloc(n, sizeof(*extensions));
        if (!extensions)
            goto cleanup;
        SELECT_CHECK(vkEnumerateDeviceExtensionProperties(devices[d], NULL, &n, extensions),
                     "read device extensions");
        int has_swapchain = 0;
        int has_pci = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            if (strcmp(extensions[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                has_swapchain = 1;
            if (!strcmp(extensions[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME))
                has_pci = 1;
        }
        free(extensions);
        extensions = NULL;
        if (!has_swapchain)
            continue;
        char candidate_pci[32] = "unavailable";
        const int identified = read_pci(h->instance, devices[d], has_pci, candidate_pci);
        if (explicit_pci && (!identified || strcmp(pci_selector, candidate_pci)))
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[d], &n, NULL);
        if (!n)
            continue;
        queues = calloc(n, sizeof(*queues));
        if (!queues)
            goto cleanup;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[d], &n, queues);
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(devices[d], &properties);
        if (properties.apiVersion < VK_API_VERSION_1_4)
        {
            free(queues);
            queues = NULL;
            continue;
        }
        VkPhysicalDeviceVulkan14Features features14 = {0};
        features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        VkPhysicalDeviceVulkan13Features features13 = {0};
        features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        features13.pNext = &features14;
        VkPhysicalDeviceFeatures2 features2 = {0};
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features2.pNext = &features13;
        vkGetPhysicalDeviceFeatures2(devices[d], &features2);
        if (!features13.dynamicRendering || !features13.synchronization2 ||
            !features13.shaderDemoteToHelperInvocation || !features14.pushDescriptor)
        {
            free(queues);
            queues = NULL;
            continue;
        }
        const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                          : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                                                                                            : 1;
        for (uint32_t i = 0; i < n; ++i)
        {
            VkBool32 present = VK_FALSE;
            SELECT_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(devices[d], i, surface, &present),
                         "query presentation queue");
            if ((queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present && score > best)
            {
                best = score;
                h->physical_device = devices[d];
                h->graphics_family = i;
                memcpy(selected_pci, candidate_pci, sizeof(selected_pci));
            }
        }
        free(queues);
        queues = NULL;
    }
    if (h->physical_device)
    {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(h->physical_device, &properties);
        fprintf(stderr, "[host_vulkan] Vulkan 1.4 device=%s id=%s\n", properties.deviceName,
                selected_pci);
        result = 0;
    }
cleanup:
    free(queues);
    free(extensions);
    free(devices);
    if (result)
    {
        h->physical_device = VK_NULL_HANDLE;
        fprintf(stderr, "[host_vulkan] cannot select graphics/present device%s%s%s\n",
                explicit_pci ? " for " : "", explicit_pci ? pci_selector : "",
                explicit_pci ? " (requires PCI identification and target surface support)" : "");
    }
#undef SELECT_CHECK
    return result;
}

int vk_host_c_create_device(VkHostC* h)
{
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {0};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = h->graphics_family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;

    /* 检测驱动是否支持显存优先级与可分页设备本地显存（WDDM 下允许前台全屏游戏按需换出壁纸显存）。 */
    int has_mem_prio_ext = 0;
    int has_pageable_ext = 0;
    uint32_t dev_ext_count = 0;
    if (vkEnumerateDeviceExtensionProperties(h->physical_device, NULL, &dev_ext_count, NULL) ==
            VK_SUCCESS &&
        dev_ext_count > 0)
    {
        VkExtensionProperties* dev_exts = calloc(dev_ext_count, sizeof(*dev_exts));
        if (dev_exts)
        {
            if (vkEnumerateDeviceExtensionProperties(h->physical_device, NULL, &dev_ext_count,
                                                     dev_exts) == VK_SUCCESS)
            {
                for (uint32_t i = 0; i < dev_ext_count; ++i)
                {
                    if (strcmp(dev_exts[i].extensionName, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME) ==
                        0)
                        has_mem_prio_ext = 1;
                    else if (strcmp(dev_exts[i].extensionName,
                                    VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME) == 0)
                        has_pageable_ext = 1;
                }
            }
            free(dev_exts);
        }
    }

    int enable_pageable = 0;
    if (has_mem_prio_ext && has_pageable_ext)
    {
        VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT q_pageable = {0};
        q_pageable.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT;
        VkPhysicalDeviceMemoryPriorityFeaturesEXT q_prio = {0};
        q_prio.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT;
        q_prio.pNext = &q_pageable;
        VkPhysicalDeviceFeatures2 q_f2 = {0};
        q_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        q_f2.pNext = &q_prio;
        vkGetPhysicalDeviceFeatures2(h->physical_device, &q_f2);
        if (q_prio.memoryPriority && q_pageable.pageableDeviceLocalMemory)
            enable_pageable = 1;
    }

    const char* enabled_exts[3];
    uint32_t enabled_ext_count = 0;
    enabled_exts[enabled_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;

    VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable_feat = {0};
    pageable_feat.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT;
    pageable_feat.pageableDeviceLocalMemory = VK_TRUE;
    VkPhysicalDeviceMemoryPriorityFeaturesEXT mem_prio_feat = {0};
    mem_prio_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT;
    mem_prio_feat.pNext = &pageable_feat;
    mem_prio_feat.memoryPriority = VK_TRUE;

    VkPhysicalDeviceVulkan14Features features14 = {0};
    features14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
    features14.pushDescriptor = VK_TRUE;
    if (enable_pageable)
    {
        enabled_exts[enabled_ext_count++] = VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME;
        enabled_exts[enabled_ext_count++] = VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME;
        features14.pNext = &mem_prio_feat;
    }

    VkPhysicalDeviceVulkan13Features features13 = {0};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.pNext = &features14;
    features13.synchronization2 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    features13.shaderDemoteToHelperInvocation = VK_TRUE;
    VkDeviceCreateInfo info = {0};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.pNext = &features13;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = enabled_ext_count;
    info.ppEnabledExtensionNames = enabled_exts;
    VK_CHECK(vkCreateDevice(h->physical_device, &info, NULL, &h->device), "create device");
    vkGetDeviceQueue(h->device, h->graphics_family, 0, &h->graphics_queue);
    h->memory_priority = 0.75f;
    if (enable_pageable)
    {
        h->set_memory_priority = (PFN_vkSetDeviceMemoryPriorityEXT)vkGetDeviceProcAddr(
            h->device, "vkSetDeviceMemoryPriorityEXT");
        h->pageable_memory = h->set_memory_priority != NULL;
    }

    VkCommandPoolCreateInfo pool = {0};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = h->graphics_family;
    VK_CHECK(vkCreateCommandPool(h->device, &pool, NULL, &h->command_pool), "create command pool");

    VkCommandBufferAllocateInfo cmd = {0};
    cmd.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmd.commandPool = h->command_pool;
    cmd.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(h->device, &cmd, &h->commands), "alloc commands");

    VkFenceCreateInfo fence = {0};
    fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VK_CHECK(vkCreateFence(h->device, &fence, NULL, &h->fence), "create fence");

    VkSemaphoreCreateInfo sem = {0};
    sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VK_CHECK(vkCreateSemaphore(h->device, &sem, NULL, &h->acquired), "create acquire semaphore");
    return 0;
}

int vk_host_c_replace_surface(VkHostC* h, VkSurfaceKHR replacement)
{
    if (h->recording || !h->device || (replacement && replacement == h->surface))
    {
        fprintf(stderr, "[host_vulkan] replace surface requires an initialized, idle host\n");
        if (replacement && replacement != h->surface)
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
        return -1;
    }
    if (replacement)
    {
        VkBool32 supported = VK_FALSE;
        const VkResult result = vkGetPhysicalDeviceSurfaceSupportKHR(
            h->physical_device, h->graphics_family, replacement, &supported);
        if (result != VK_SUCCESS || !supported)
        {
            fprintf(stderr, "[host_vulkan] replacement surface cannot use selected queue: %d\n",
                    (int)result);
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
            return -1;
        }
    }
    const VkResult result = vkDeviceWaitIdle(h->device);
    if (result != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] wait for surface replacement: %d\n", (int)result);
        if (replacement)
            vkDestroySurfaceKHR(h->instance, replacement, NULL);
        return -1;
    }
    h->pending = 0;
    destroy_swapchain(h);
    if (h->surface)
        vkDestroySurfaceKHR(h->instance, h->surface, NULL);
    h->surface = replacement;
    h->recreate = 1;
    h->present_frame = 0;
    return 0;
}

int vk_host_c_wait_ready(VkHostC* h)
{
    if (h->pending)
    {
#ifdef _WIN32
        VkResult r = vkWaitForFences(h->device, 1, &h->fence, VK_TRUE, GPU_WAIT_NS);
        while (r == VK_TIMEOUT)
            r = vkWaitForFences(h->device, 1, &h->fence, VK_TRUE, GPU_WAIT_NS);
        if (r != VK_SUCCESS)
        {
            fprintf(stderr, "[host_vulkan] wait frame: VkResult %d\n", (int)r);
            return -1;
        }
#else
        VK_CHECK(vkWaitForFences(h->device, 1, &h->fence, VK_TRUE, GPU_WAIT_NS), "wait frame");
#endif
        h->pending = 0;
    }
    return 0;
}

int vk_host_c_begin_frame(VkHostC* h, int w, int hgt, int present, nekomote_vk_target* out_target)
{
    if (vk_host_c_wait_ready(h) != 0)
        return -1;
    if (h->recording)
    {
        fprintf(stderr, "[host_vulkan] frame already recording\n");
        return -1;
    }
    if (!out_target || w <= 0 || hgt <= 0 || (present && !h->surface))
    {
        fprintf(stderr, "[host_vulkan] invalid frame size\n");
        return -1;
    }
    if (present && (h->recreate || !h->swapchain || w != h->requested_w || hgt != h->requested_h))
    {
        if (create_swapchain(h, w, hgt) != 0)
            return -1;
    }
    if (h->output_w != w || h->output_h != hgt)
    {
        if (create_output_image(h, w, hgt) != 0)
            return -1;
    }
    h->present_frame = present;
    if (present)
    {
        VkResult r = vkAcquireNextImageKHR(h->device, h->swapchain, GPU_WAIT_NS, h->acquired,
                                           VK_NULL_HANDLE, &h->image_index);
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
        {
            if (create_swapchain(h, w, hgt) != 0)
                return -1;
            r = vkAcquireNextImageKHR(h->device, h->swapchain, GPU_WAIT_NS, h->acquired,
                                      VK_NULL_HANDLE, &h->image_index);
        }
        if (r == VK_SUBOPTIMAL_KHR)
            h->recreate = 1;
        else if (r != VK_SUCCESS)
        {
            fprintf(stderr, "[host_vulkan] acquire: VkResult %d\n", (int)r);
            return -1;
        }
    }
    VK_CHECK(vkResetCommandBuffer(h->commands, 0), "reset commands");
    VkCommandBufferBeginInfo begin = {0};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(h->commands, &begin), "begin commands");
    record_barrier(h->commands, h->output_image, h->output_layout,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE);
    h->output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    h->recording = 1;

    out_target->commands = h->commands;
    out_target->image_view = h->output_view;
    out_target->width = w;
    out_target->height = hgt;
    return 0;
}

static int submit(VkHostC* h)
{
    if (!h->recording)
        return 0;
    VkSemaphore finished = VK_NULL_HANDLE;
    if (h->present_frame)
    {
        finished = h->swap_finished[h->image_index];
        record_barrier(h->commands, h->output_image, h->output_layout,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_NONE);
        VkImage swap_image = h->swap_images[h->image_index];
        record_barrier(h->commands, swap_image, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
        VkImageBlit blit = {0};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.layerCount = 1;
        blit.srcOffsets[0].x = 0;
        blit.srcOffsets[0].y = h->output_h;
        blit.srcOffsets[1].x = h->output_w;
        blit.srcOffsets[1].y = 0;
        blit.srcOffsets[1].z = 1;
        blit.dstOffsets[1].x = (int32_t)h->extent.width;
        blit.dstOffsets[1].y = (int32_t)h->extent.height;
        blit.dstOffsets[1].z = 1;
        vkCmdBlitImage(h->commands, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_NEAREST);
        record_barrier(h->commands, swap_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_NONE);
        record_barrier(h->commands, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE);
    }
    VK_CHECK(vkEndCommandBuffer(h->commands), "end commands");
    VkCommandBufferSubmitInfo cmd_info = {0};
    cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmd_info.commandBuffer = h->commands;
    VkSemaphoreSubmitInfo wait_sem = {0};
    VkSemaphoreSubmitInfo signal_sem = {0};
    VkSubmitInfo2 si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cmd_info;
    if (h->present_frame)
    {
        wait_sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait_sem.semaphore = h->acquired;
        wait_sem.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        signal_sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signal_sem.semaphore = finished;
        signal_sem.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        si.waitSemaphoreInfoCount = 1;
        si.pWaitSemaphoreInfos = &wait_sem;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &signal_sem;
    }
    VK_CHECK(vkResetFences(h->device, 1, &h->fence), "reset fence");
    VK_CHECK(vkQueueSubmit2(h->graphics_queue, 1, &si, h->fence), "submit");
    h->recording = 0;
    h->pending = 1;
    return 0;
}

int vk_host_c_present(VkHostC* h)
{
    if (submit(h) != 0)
        return -1;
    if (!h->present_frame)
        return 0;
    VkSemaphore finished = h->swap_finished[h->image_index];
    VkPresentInfoKHR pi = {0};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &finished;
    pi.swapchainCount = 1;
    pi.pSwapchains = &h->swapchain;
    pi.pImageIndices = &h->image_index;
    VkResult r = vkQueuePresentKHR(h->graphics_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
    {
        h->recreate = 1;
        h->present_frame = 0;
        return 1;
    }
    if (r == VK_SUBOPTIMAL_KHR)
        h->recreate = 1;
    else if (r != VK_SUCCESS)
    {
        fprintf(stderr, "[host_vulkan] present: VkResult %d\n", (int)r);
        return -1;
    }
    h->present_frame = 0;
    return 0;
}

int vk_host_c_capture(VkHostC* h, int w, int hgt, uint8_t* pixels)
{
    if (!pixels || w <= 0 || hgt <= 0 || (size_t)w > SIZE_MAX / 4 / (size_t)hgt ||
        w != h->output_w || hgt != h->output_h)
    {
        fprintf(stderr, "[host_vulkan] capture size mismatch\n");
        return -1;
    }
    if (submit(h) != 0)
        return -1;
    if (vk_host_c_wait_ready(h) != 0)
        return -1;

    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int submitted = 0;
    int result = -1;
#define CAPTURE_CHECK(op, msg)                                                                     \
    do                                                                                             \
    {                                                                                              \
        VkResult capture_result = (op);                                                            \
        if (capture_result != VK_SUCCESS)                                                          \
        {                                                                                          \
            fprintf(stderr, "[host_vulkan] %s: VkResult %d\n", msg, (int)capture_result);          \
            goto cleanup;                                                                          \
        }                                                                                          \
    } while (0)
    size_t size = (size_t)w * (size_t)hgt * 4;
    VkBufferCreateInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CAPTURE_CHECK(vkCreateBuffer(h->device, &bi, NULL, &buffer), "create capture buffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(h->device, buffer, &req);
    uint32_t mt = find_memory_type(h->physical_device, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == 0xFFFFFFFF)
        goto cleanup;
    VkMemoryAllocateInfo ai = {0};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    CAPTURE_CHECK(vkAllocateMemory(h->device, &ai, NULL, &mem), "alloc capture memory");
    CAPTURE_CHECK(vkBindBufferMemory(h->device, buffer, mem, 0), "bind capture buffer");

    VkCommandBufferAllocateInfo ca = {0};
    ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ca.commandPool = h->command_pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    CAPTURE_CHECK(vkAllocateCommandBuffers(h->device, &ca, &cmd), "alloc capture commands");
    VkCommandBufferBeginInfo cb = {0};
    cb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CAPTURE_CHECK(vkBeginCommandBuffer(cmd, &cb), "begin capture commands");
    record_barrier(cmd, h->output_image, h->output_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_2_NONE);
    VkBufferImageCopy copy = {0};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent.width = (uint32_t)w;
    copy.imageExtent.height = (uint32_t)hgt;
    copy.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                           &copy);
    record_barrier(cmd, h->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE);
    CAPTURE_CHECK(vkEndCommandBuffer(cmd), "end capture commands");
    VkCommandBufferSubmitInfo cmd_info = {0};
    cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmd_info.commandBuffer = cmd;
    VkSubmitInfo2 si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cmd_info;
    VkFenceCreateInfo fi = {0};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    CAPTURE_CHECK(vkCreateFence(h->device, &fi, NULL, &fence), "create capture fence");
    CAPTURE_CHECK(vkQueueSubmit2(h->graphics_queue, 1, &si, fence), "submit capture");
    submitted = 1;
    CAPTURE_CHECK(vkWaitForFences(h->device, 1, &fence, VK_TRUE, GPU_WAIT_NS), "wait capture");
    submitted = 0;

    void* mapped = NULL;
    CAPTURE_CHECK(vkMapMemory(h->device, mem, 0, size, 0, &mapped), "map capture");
    size_t stride = (size_t)w * 4;
    for (int y = 0; y < hgt; ++y)
        memcpy(pixels + (size_t)y * stride, (const uint8_t*)mapped + (size_t)(hgt - 1 - y) * stride,
               stride);
    vkUnmapMemory(h->device, mem);
    h->output_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    /* Unpremultiply alpha to match GL's PNG contract */
    for (size_t i = 0; i < size; i += 4)
    {
        uint8_t a = pixels[i + 3];
        if (a)
            for (size_t c = 0; c < 3; ++c)
            {
                unsigned v = (unsigned)pixels[i + c] * 255U + a / 2U;
                v /= a;
                pixels[i + c] = (uint8_t)(v > 255U ? 255U : v);
            }
    }

    result = 0;
cleanup:
    // A timed out copy may still reference these resources. Stop their device
    // work before freeing them; do not treat timeout as completed submission.
    if (submitted)
        vkDeviceWaitIdle(h->device);
    if (fence)
        vkDestroyFence(h->device, fence, NULL);
    if (cmd)
        vkFreeCommandBuffers(h->device, h->command_pool, 1, &cmd);
    if (buffer)
        vkDestroyBuffer(h->device, buffer, NULL);
    if (mem)
        vkFreeMemory(h->device, mem, NULL);
#undef CAPTURE_CHECK
    return result;
}

void vk_host_c_set_memory_priority(VkHostC* h, float priority)
{
    if (!h)
        return;
    if (priority < 0.0f)
        priority = 0.0f;
    else if (priority > 1.0f)
        priority = 1.0f;
    h->memory_priority = priority;
    if (h->device && h->pageable_memory && h->set_memory_priority && h->output_memory)
        h->set_memory_priority(h->device, h->output_memory, priority);
}

void vk_host_c_destroy(VkHostC* h)
{
    if (h->device)
        vkDeviceWaitIdle(h->device);
    h->pending = 0;
    if (h->output_view)
        vkDestroyImageView(h->device, h->output_view, NULL);
    if (h->output_image)
        vkDestroyImage(h->device, h->output_image, NULL);
    if (h->output_memory)
        vkFreeMemory(h->device, h->output_memory, NULL);
    destroy_swapchain(h);
    if (h->acquired)
        vkDestroySemaphore(h->device, h->acquired, NULL);
    if (h->fence)
        vkDestroyFence(h->device, h->fence, NULL);
    if (h->command_pool)
        vkDestroyCommandPool(h->device, h->command_pool, NULL);
    if (h->device)
        vkDestroyDevice(h->device, NULL);
    if (h->surface)
        vkDestroySurfaceKHR(h->instance, h->surface, NULL);
    if (h->debug_messenger)
    {
        PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
                h->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (destroy_messenger)
            destroy_messenger(h->instance, h->debug_messenger, NULL);
        fprintf(stderr, "[host_vulkan] validation errors=%u warnings=%u\n", h->validation_errors,
                h->validation_warnings);
    }
    if (h->instance)
        vkDestroyInstance(h->instance, NULL);
    memset(h, 0, sizeof(*h));
}
