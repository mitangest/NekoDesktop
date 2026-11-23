#include <nekomote/render_vk/renderer.hpp>
#include <nekomote/render_vk/ui_renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

#include "spirv_shaders.hpp"
#include "vk_util.hpp"

namespace nekomote::render_vk
{
namespace
{

struct RectPC
{
    float params0[4]{};
    float params1[4]{};
    float params2[4]{};
    float params3[4]{};
};

VkDescriptorSetLayout create_ui_set_layout(VkDevice device)
{
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    info.bindingCount = 1;
    info.pBindings = &binding;
    VkDescriptorSetLayout layout;
    if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create UI descriptor set layout");
    return layout;
}

VkPipelineLayout create_ui_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout,
                                           std::uint32_t pc_size)
{
    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = pc_size;
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set_layout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pc_range;
    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create UI pipeline layout");
    return layout;
}

VkPipeline create_ui_pipeline(VkDevice device, VkFormat color_format, VkPipelineLayout layout,
                              VkShaderModule vert, VkShaderModule frag, bool has_uv,
                              VkPrimitiveTopology topology, VkBlendFactor src_factor,
                              VkBlendFactor dst_factor)
{
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.binding = 0;
    binding.stride = 16u;
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::array<VkVertexInputAttributeDescription, 2> attrs{};
    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = 0;
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[1].offset = 8;

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = 2u;
    (void)has_uv;
    vertex_input.pVertexAttributeDescriptions = attrs.data();

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = topology;

    VkViewport viewport{};
    viewport.width = 1;
    viewport.height = 1;
    viewport.maxDepth = 1;
    VkRect2D scissor{};
    scissor.extent.width = 1;
    scissor.extent.height = 1;
    VkPipelineViewportStateCreateInfo viewport_state{};
    viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport_state.viewportCount = 1;
    viewport_state.pViewports = &viewport;
    viewport_state.scissorCount = 1;
    viewport_state.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.lineWidth = 1;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = VK_TRUE;
    attachment.srcColorBlendFactor = src_factor;
    attachment.dstColorBlendFactor = dst_factor;
    attachment.colorBlendOp = VK_BLEND_OP_ADD;
    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;

    std::array<VkDynamicState, 2> dyn{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(dyn.size());
    dynamic.pDynamicStates = dyn.data();

    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;

    VkGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport_state;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    VkPipeline pipeline;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
        VK_SUCCESS)
        throw std::runtime_error("failed to create UI pipeline");
    return pipeline;
}

} // namespace

struct UiRenderer::Impl
{
    struct Vertex
    {
        float x, y, u, v;
    };
    enum class Kind
    {
        Rect,
        Text,
        Icon,
        Solid
    };
    struct Draw
    {
        Kind kind;
        std::uint32_t first, count;
        RectPC constants;
        VkRect2D clip;
        VkImageView icon_view{VK_NULL_HANDLE};
        std::uint8_t layer{0};
    };
    struct SlotCache
    {
        bool valid{false};
        bool visible{false};
        int vw{0}, vh{0};
        ScreenRect screen_rect{};
        std::vector<Vertex> vertices;
        std::vector<Draw> draws;
    };
    struct Icon
    {
        Image image;
    };

    DeviceContext ctx{};
    Target target{};
    VkCommandPool upload_pool{VK_NULL_HANDLE};
    VkDescriptorSetLayout set_layout{VK_NULL_HANDLE};
    VkSampler sampler{VK_NULL_HANDLE};
    VkPipelineLayout layout{VK_NULL_HANDLE};
    std::array<VkPipeline, 4> pipelines{};
    std::array<VkShaderModule, 5> shaders{};
    Buffer vbo;
    std::vector<Vertex> vertices;
    std::vector<Draw> draws;
    std::vector<VkRect2D> clips;
    std::vector<float> text_vertices, text_uvs;
    nekomote::ui::FontMetrics font_metrics;
    Image font_image;
    std::vector<unsigned char> atlas_pixels;
    int atlas_width{0}, atlas_height{0};
    bool atlas_dirty{false}, rerasterizing{false}, font_ready{false}, initialized{false};
    std::vector<Icon> icons;
    int width{0}, height{0};
    float alpha{1};
    std::size_t draw_call_count{0};
    bool defer_recording{false};
    bool vbo_uploaded_this_frame{false};
    std::uint8_t current_layer{0};
    std::array<SlotCache, UiRenderer::kLayeredSlotCount> slot_caches{};

    ~Impl()
    {
        const auto device = ctx.device;
        if (!device)
            return;
        vbo.reset();
        font_image.reset();
        for (auto& icon : icons)
            icon.image.reset();
        for (auto pipeline : pipelines)
            if (pipeline)
                vkDestroyPipeline(device, pipeline, nullptr);
        for (auto shader : shaders)
            if (shader)
                vkDestroyShaderModule(device, shader, nullptr);
        if (layout)
            vkDestroyPipelineLayout(device, layout, nullptr);
        if (sampler)
            vkDestroySampler(device, sampler, nullptr);
        if (set_layout)
            vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        if (upload_pool)
            vkDestroyCommandPool(device, upload_pool, nullptr);
    }

    Image upload_pixels(int image_width, int image_height, VkFormat format,
                        const unsigned char* pixels, std::size_t bytes)
    {
        auto image =
            create_image(ctx.device, ctx.physical_device, image_width, image_height, format,
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        auto staging = create_mapped_buffer(ctx.device, ctx.physical_device, bytes,
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(staging.mapped_data, pixels, bytes);
        const auto commands = begin_one_time_commands(ctx.device, upload_pool);
        record_image_barrier(commands, image.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1;
        copy.imageExtent = {static_cast<std::uint32_t>(image_width),
                            static_cast<std::uint32_t>(image_height), 1};
        vkCmdCopyBufferToImage(commands, staging.handle, image.handle,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        record_image_barrier(commands, image.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        end_one_time_commands(ctx.device, ctx.graphics_queue, upload_pool, commands);
        return image;
    }

    void resize_atlas(int new_width, int new_height)
    {
        // All prior text draws retain their locations when the atlas grows.
        // Normalize their UVs to the new texture size without reordering draws.
        for (const auto& draw : draws)
        {
            if (draw.kind != Kind::Text)
                continue;
            for (std::uint32_t i = draw.first; i < draw.first + draw.count; ++i)
            {
                vertices[i].u *= static_cast<float>(atlas_width) / static_cast<float>(new_width);
                vertices[i].v *= static_cast<float>(atlas_height) / static_cast<float>(new_height);
            }
        }
        atlas_width = new_width;
        atlas_height = new_height;
        atlas_pixels.assign(
            static_cast<std::size_t>(new_width) * static_cast<std::size_t>(new_height), 0);
        atlas_dirty = true;
    }

    void upload_glyph(const nekomote::ui::Glyph& glyph, const unsigned char* bitmap)
    {
        if (!bitmap || glyph.atlas_x < 0 || glyph.atlas_y < 0 || glyph.atlas_w < 0 ||
            glyph.atlas_h < 0 || glyph.atlas_x + glyph.atlas_w > atlas_width ||
            glyph.atlas_y + glyph.atlas_h > atlas_height)
            throw std::runtime_error("UI glyph outside atlas");
        if (atlas_pixels.empty())
        {
            atlas_pixels.assign(
                static_cast<std::size_t>(atlas_width) * static_cast<std::size_t>(atlas_height), 0);
            if (!rerasterizing)
            {
                rerasterizing = true;
                font_metrics.rerasterize_cached_glyphs();
                rerasterizing = false;
            }
        }
        for (int row = 0; row < glyph.atlas_h; ++row)
        {
            const auto offset = static_cast<std::size_t>(glyph.atlas_y + row) *
                                    static_cast<std::size_t>(atlas_width) +
                                static_cast<std::size_t>(glyph.atlas_x);
            std::memcpy(atlas_pixels.data() + offset,
                        bitmap +
                            static_cast<std::size_t>(row) * static_cast<std::size_t>(glyph.atlas_w),
                        static_cast<std::size_t>(glyph.atlas_w));
        }
        atlas_dirty = true;
    }

    VkRect2D current_clip() const
    {
        if (!clips.empty())
            return clips.back();
        return {{0, 0}, {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)}};
    }

    RectPC constants(nekomote::ui::Color fill) const
    {
        RectPC pc{};
        pc.params0[0] = static_cast<float>(width);
        pc.params0[1] = static_cast<float>(height);
        pc.params1[0] = fill.r;
        pc.params1[1] = fill.g;
        pc.params1[2] = fill.b;
        pc.params1[3] = fill.a * alpha;
        return pc;
    }

    void add_quad(float x, float y, float w, float h)
    {
        vertices.insert(vertices.end(), {{x, y, 0, 0},
                                         {x + w, y, 1, 0},
                                         {x + w, y + h, 1, 1},
                                         {x, y, 0, 0},
                                         {x + w, y + h, 1, 1},
                                         {x, y + h, 0, 1}});
    }

    void record(Kind kind, std::uint32_t first, RectPC pc,
                VkImageView icon_view = VK_NULL_HANDLE)
    {
        const auto count = static_cast<std::uint32_t>(vertices.size()) - first;
        if (!count)
            return;
        const auto clip = current_clip();
        if (!draws.empty())
        {
            auto& prev = draws.back();
            if (prev.layer == current_layer && prev.kind == kind && prev.icon_view == icon_view &&
                prev.clip.offset.x == clip.offset.x && prev.clip.offset.y == clip.offset.y &&
                prev.clip.extent.width == clip.extent.width &&
                prev.clip.extent.height == clip.extent.height &&
                std::memcmp(&prev.constants, &pc, sizeof(RectPC)) == 0 &&
                prev.first + prev.count == first)
            {
                prev.count += count;
                return;
            }
        }
        draws.push_back({kind, first, count, pc, clip, icon_view, current_layer});
    }

    void ensure_vertex_buffer(std::size_t required)
    {
        if (required <= vbo.size)
            return;
        const std::size_t next_size =
            std::max(required, std::max<std::size_t>(vbo.size * 2, std::size_t{65536}));
        vbo = create_mapped_buffer(ctx.device, ctx.physical_device, next_size,
                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    }
};

UiRenderer::UiRenderer() = default;
UiRenderer::~UiRenderer() = default;

void UiRenderer::reset()
{
    impl_.reset();
}

bool UiRenderer::init(const DeviceContext& ctx, int viewport_width, int viewport_height)
{
    reset();
    if (!ctx.device || !ctx.physical_device || !ctx.graphics_queue || viewport_width <= 0 ||
        viewport_height <= 0)
        return false;
    auto candidate = std::make_unique<Impl>();
    auto& p = *candidate;
    p.ctx = ctx;
    p.width = viewport_width;
    p.height = viewport_height;
    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool.queueFamilyIndex = ctx.graphics_queue_family;
    check_vk(vkCreateCommandPool(ctx.device, &pool, nullptr, &p.upload_pool),
             "create UI upload pool");
    p.set_layout = create_ui_set_layout(ctx.device);
    p.sampler = create_sampler(ctx.device);
    p.layout = create_ui_pipeline_layout(ctx.device, p.set_layout, sizeof(RectPC));
    p.shaders[0] = create_shader_module(ctx.device, ui_vert_spv, ui_vert_size);
    p.shaders[1] = create_shader_module(ctx.device, rect_frag_spv, rect_frag_size);
    p.shaders[2] = create_shader_module(ctx.device, text_frag_spv, text_frag_size);
    p.shaders[3] = create_shader_module(ctx.device, icon_frag_spv, icon_frag_size);
    p.shaders[4] = create_shader_module(ctx.device, tri_frag_spv, tri_frag_size);
    for (std::size_t i = 0; i < p.pipelines.size(); ++i)
        p.pipelines[i] =
            create_ui_pipeline(ctx.device, ctx.color_format, p.layout, p.shaders[0],
                               p.shaders[i + 1], true, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                               VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
    // 按实际 UI 规模预留紧凑初始容量（侧边栏收起仅需 6 个顶点，展开亦不足 2048 个顶点），减少常驻内存。
    p.vertices.reserve(2048);
    p.draws.reserve(256);
    p.clips.reserve(16);
    p.text_vertices.reserve(1024);
    p.text_uvs.reserve(1024);
    p.ensure_vertex_buffer(4096 * sizeof(Impl::Vertex));
    p.initialized = true;
    impl_ = std::move(candidate);
    return true;
}

void UiRenderer::resize(int viewport_width, int viewport_height)
{
    if (impl_ && viewport_width > 0 && viewport_height > 0)
    {
        if (impl_->width != viewport_width || impl_->height != viewport_height)
            invalidate_layered_cache();
        impl_->width = viewport_width;
        impl_->height = viewport_height;
    }
}

void UiRenderer::set_render_target(Target target)
{
    if (!impl_)
        return;
    if (!target.commands || !target.image_view || target.width <= 0 || target.height <= 0)
        throw std::runtime_error("invalid Vulkan UI target");
    impl_->target = target;
    resize(target.width, target.height);
}

bool UiRenderer::init_font(const std::string& font_path, float pixel_height)
{
    if (!impl_ || !impl_->initialized || !std::isfinite(pixel_height) || pixel_height <= 0)
        return false;
    auto& p = *impl_;
    p.font_ready = false;
    if (!p.font_metrics.init(font_path, pixel_height))
        return false;
    p.resize_atlas(p.font_metrics.texture_width(), p.font_metrics.texture_height());
    p.font_metrics.on_atlas_resized = [&p](int w, int h) { p.resize_atlas(w, h); };
    p.font_metrics.on_glyph_added =
        [&p](const nekomote::ui::Glyph& glyph, const unsigned char* bitmap)
    { p.upload_glyph(glyph, bitmap); };
    p.font_ready = true;
    return true;
}

std::uint32_t UiRenderer::upload_icon(ImageViewRgba8 image)
{
    if (!impl_ || !impl_->initialized || image.width <= 0 || image.height <= 0)
        return 0;
    const auto expected =
        static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4;
    if (image.pixels.size() != expected)
        throw std::runtime_error("invalid UI icon pixels");
    auto& p = *impl_;
    Impl::Icon icon{};
    icon.image = p.upload_pixels(image.width, image.height, VK_FORMAT_R8G8B8A8_UNORM,
                                 image.pixels.data(), expected);
    p.icons.push_back(std::move(icon));
    return static_cast<std::uint32_t>(p.icons.size());
}

void UiRenderer::destroy_icon(std::uint32_t id)
{
    if (!impl_ || !id || id > impl_->icons.size())
        return;
    impl_->icons[id - 1].image.reset();
}

void UiRenderer::begin_frame()
{
    if (!impl_)
        return;
    impl_->alpha = 1;
    impl_->vertices.clear();
    impl_->draws.clear();
    impl_->clips.clear();
    impl_->draw_call_count = 0;
    impl_->vbo_uploaded_this_frame = false;
    impl_->current_layer = 0;
}

void UiRenderer::end_frame()
{
    if (!impl_ || !impl_->initialized)
        return;
    auto& p = *impl_;
    if (p.defer_recording)
    {
        p.alpha = 1;
        return;
    }
    if (p.draws.empty() || p.vertices.empty())
    {
        p.alpha = 1;
        return;
    }
    if (!p.target.commands || !p.target.image_view)
        throw std::runtime_error("Vulkan UI target not set");
    // Glyph preparation is an explicit content-change boundary. No uploads,
    // descriptor allocation or heap growth occur for a warmed unchanged frame.
    if (p.atlas_dirty && p.font_ready)
    {
        auto image = p.upload_pixels(p.atlas_width, p.atlas_height, VK_FORMAT_R8_UNORM,
                                     p.atlas_pixels.data(), p.atlas_pixels.size());
        p.font_image = std::move(image);
        p.atlas_dirty = false;
        // 字库纹理上传至 GPU 显存后立即释放常驻 CPU 端影子缓冲（节省 1–4 MB 私有内存）。
        std::vector<unsigned char>().swap(p.atlas_pixels);
    }
    p.ensure_vertex_buffer(p.vertices.size() * sizeof(Impl::Vertex));
    std::memcpy(p.vbo.mapped_data, p.vertices.data(), p.vertices.size() * sizeof(Impl::Vertex));

    // 计算本帧所有 UI 顶点的紧凑屏幕包围盒，避免侧边栏收起时每帧对全屏附件做大范围动态渲染读写。
    float vx_min = static_cast<float>(p.width);
    float vy_min = static_cast<float>(p.height);
    float vx_max = 0.0f;
    float vy_max = 0.0f;
    for (const auto& v : p.vertices)
    {
        vx_min = std::min(vx_min, v.x);
        vy_min = std::min(vy_min, v.y);
        vx_max = std::max(vx_max, v.x);
        vy_max = std::max(vy_max, v.y);
    }
    const int area_left =
        std::clamp(static_cast<int>(std::floor(vx_min)) - 2, 0, p.width);
    const int area_right =
        std::clamp(static_cast<int>(std::ceil(vx_max)) + 2, 0, p.width);
    const int ui_top =
        std::clamp(static_cast<int>(std::floor(vy_min)) - 2, 0, p.height);
    const int ui_bottom =
        std::clamp(static_cast<int>(std::ceil(vy_max)) + 2, 0, p.height);
    const int area_top = p.height - ui_bottom;
    const int area_bottom = p.height - ui_top;
    if (area_right <= area_left || area_bottom <= area_top)
    {
        p.alpha = 1;
        return;
    }
    const VkRect2D render_area{{area_left, area_top},
                               {static_cast<std::uint32_t>(area_right - area_left),
                                static_cast<std::uint32_t>(area_bottom - area_top)}};

    const auto commands = p.target.commands;
    record_color_attachment_barrier(commands);
    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = p.target.image_view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea = render_area;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(commands, &rendering);
    const VkViewport viewport{0, 0, static_cast<float>(p.width), static_cast<float>(p.height),
                              0, 1};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &p.vbo.handle, &offset);
    VkPipeline last_pipeline = VK_NULL_HANDLE;
    VkImageView last_view = VK_NULL_HANDLE;
    // Transparency requires exact painter order. Never group by primitive type.
    for (const auto& draw : p.draws)
    {
        if (!draw.clip.extent.width || !draw.clip.extent.height)
            continue;
        const VkImageView view =
            draw.kind == Impl::Kind::Text ? p.font_image.view : draw.icon_view;
        if ((draw.kind == Impl::Kind::Text || draw.kind == Impl::Kind::Icon) && !view)
            continue;
        const int cy0 = p.height - draw.clip.offset.y - static_cast<int>(draw.clip.extent.height);
        const int cy1 = cy0 + static_cast<int>(draw.clip.extent.height);
        const int cx0 = draw.clip.offset.x;
        const int cx1 = cx0 + static_cast<int>(draw.clip.extent.width);
        const int sx0 = std::max(cx0, area_left);
        const int sy0 = std::max(cy0, area_top);
        const int sx1 = std::min(cx1, area_right);
        const int sy1 = std::min(cy1, area_bottom);
        if (sx1 <= sx0 || sy1 <= sy0)
            continue;
        const VkRect2D clip{{sx0, sy0},
                            {static_cast<std::uint32_t>(sx1 - sx0),
                             static_cast<std::uint32_t>(sy1 - sy0)}};
        vkCmdSetScissor(commands, 0, 1, &clip);
        const VkPipeline pipe = p.pipelines[static_cast<std::size_t>(draw.kind)];
        if (pipe != last_pipeline)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            last_pipeline = pipe;
        }
        vkCmdPushConstants(commands, p.layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(RectPC), &draw.constants);
        if (view != VK_NULL_HANDLE && view != last_view)
        {
            const VkDescriptorImageInfo image_info{p.sampler, view,
                                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = VK_NULL_HANDLE;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &image_info;
            vkCmdPushDescriptorSet(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 1,
                                   &write);
            last_view = view;
        }
        vkCmdDraw(commands, draw.count, 1, draw.first, 0);
        ++p.draw_call_count;
    }
    vkCmdEndRendering(commands);
    p.alpha = 1;
}

void UiRenderer::draw_rounded_rect(float x, float y, float w, float h, float radius,
                                   nekomote::ui::Color fill, nekomote::ui::Color border,
                                   float border_width)
{
    if (!impl_ || !impl_->initialized || w <= 0 || h <= 0)
        return;
    auto& p = *impl_;
    if (!p.clips.empty())
    {
        const auto& c = p.clips.back();
        const float c_left = static_cast<float>(c.offset.x);
        const float c_top = static_cast<float>(c.offset.y);
        const float c_right = c_left + static_cast<float>(c.extent.width);
        const float c_bottom = c_top + static_cast<float>(c.extent.height);
        if (x + w <= c_left || x >= c_right || y + h <= c_top || y >= c_bottom)
            return;
    }
    const auto first = static_cast<std::uint32_t>(p.vertices.size());
    auto pc = p.constants(fill);
    pc.params0[2] = w;
    pc.params0[3] = h;
    pc.params2[0] = border.r;
    pc.params2[1] = border.g;
    pc.params2[2] = border.b;
    pc.params2[3] = border.a * p.alpha;
    pc.params3[0] = std::max(0.0f, border_width);
    pc.params3[1] = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
    pc.params3[2] = 1;
    p.add_quad(x, y, w, h);
    p.record(Impl::Kind::Rect, first, pc);
}

void UiRenderer::draw_text(float x, float y, const char* text, float size,
                           nekomote::ui::Color color)
{
    if (!impl_ || !impl_->initialized || !impl_->font_ready || !text || size <= 0)
        return;
    auto& p = *impl_;
    if (!p.clips.empty())
    {
        const auto& c = p.clips.back();
        const float c_top = static_cast<float>(c.offset.y);
        const float c_bottom = c_top + static_cast<float>(c.extent.height);
        const float c_right = static_cast<float>(c.offset.x) + static_cast<float>(c.extent.width);
        if (y + size * 2.0f < c_top || y - size > c_bottom || x >= c_right)
            return;
    }
    p.text_vertices.clear();
    p.text_uvs.clear();
    p.font_metrics.draw_text(p.text_vertices, p.text_uvs, x, y, text, size);
    const auto first = static_cast<std::uint32_t>(p.vertices.size());
    for (std::size_t i = 0; i < p.text_vertices.size(); i += 2)
        p.vertices.push_back(
            {p.text_vertices[i], p.text_vertices[i + 1], p.text_uvs[i], p.text_uvs[i + 1]});
    p.record(Impl::Kind::Text, first, p.constants(color));
}

void UiRenderer::draw_icon(float x, float y, float w, float h, std::uint32_t texture_id,
                           nekomote::ui::Color tint)
{
    if (!impl_ || !impl_->initialized || !texture_id || texture_id > impl_->icons.size() ||
        w <= 0 || h <= 0)
        return;
    auto& p = *impl_;
    const auto& icon = p.icons[texture_id - 1];
    if (!icon.image.view)
        return;
    const auto first = static_cast<std::uint32_t>(p.vertices.size());
    p.add_quad(x, y, w, h);
    p.record(Impl::Kind::Icon, first, p.constants(tint), icon.image.view);
}

void UiRenderer::draw_circle(float cx, float cy, float radius, nekomote::ui::Color fill,
                             nekomote::ui::Color border, float border_width)
{
    draw_rounded_rect(cx - radius, cy - radius, radius * 2, radius * 2, radius, fill, border,
                      border_width);
}

void UiRenderer::draw_solid_rect(float x, float y, float w, float h, nekomote::ui::Color color)
{
    if (!impl_ || !impl_->initialized || w <= 0 || h <= 0)
        return;
    auto& p = *impl_;
    if (!p.clips.empty())
    {
        const auto& c = p.clips.back();
        const float c_left = static_cast<float>(c.offset.x);
        const float c_top = static_cast<float>(c.offset.y);
        const float c_right = c_left + static_cast<float>(c.extent.width);
        const float c_bottom = c_top + static_cast<float>(c.extent.height);
        if (x + w <= c_left || x >= c_right || y + h <= c_top || y >= c_bottom)
            return;
    }
    const auto first = static_cast<std::uint32_t>(p.vertices.size());
    p.add_quad(x, y, w, h);
    p.record(Impl::Kind::Solid, first, p.constants(color));
}

void UiRenderer::draw_arrow(float cx, float cy, float size, bool points_up,
                            nekomote::ui::Color fill)
{
    if (!impl_ || !impl_->initialized || size <= 0)
        return;
    auto& p = *impl_;
    if (!p.clips.empty())
    {
        const auto& c = p.clips.back();
        const float c_left = static_cast<float>(c.offset.x);
        const float c_top = static_cast<float>(c.offset.y);
        const float c_right = c_left + static_cast<float>(c.extent.width);
        const float c_bottom = c_top + static_cast<float>(c.extent.height);
        if (cx + size <= c_left || cx - size >= c_right || cy + size <= c_top ||
            cy - size >= c_bottom)
            return;
    }
    const auto first = static_cast<std::uint32_t>(p.vertices.size());
    const float edge = points_up ? size * 0.5f : -size * 0.5f;
    p.vertices.insert(
        p.vertices.end(),
        {{cx - size, cy + edge, 0, 0}, {cx + size, cy + edge, 0, 0}, {cx, cy - edge, 0, 0}});
    p.record(Impl::Kind::Solid, first, p.constants(fill));
}

void UiRenderer::push_clip_rect(float x, float y, float w, float h)
{
    if (!impl_ || !impl_->initialized)
        return;
    auto& p = *impl_;
    const auto previous = p.current_clip();
    const float left = std::clamp(x, static_cast<float>(previous.offset.x),
                                  static_cast<float>(previous.offset.x) +
                                      static_cast<float>(previous.extent.width));
    const float top = std::clamp(y, static_cast<float>(previous.offset.y),
                                 static_cast<float>(previous.offset.y) +
                                     static_cast<float>(previous.extent.height));
    const float right = std::clamp(x + std::max(0.0f, w), left,
                                   static_cast<float>(previous.offset.x) +
                                       static_cast<float>(previous.extent.width));
    const float bottom = std::clamp(y + std::max(0.0f, h), top,
                                    static_cast<float>(previous.offset.y) +
                                        static_cast<float>(previous.extent.height));
    const auto ix = static_cast<std::int32_t>(left);
    const auto iy = static_cast<std::int32_t>(top);
    p.clips.push_back({{ix, iy},
                       {static_cast<std::uint32_t>(right) - static_cast<std::uint32_t>(ix),
                        static_cast<std::uint32_t>(bottom) - static_cast<std::uint32_t>(iy)}});
}

void UiRenderer::pop_clip_rect()
{
    if (impl_ && !impl_->clips.empty())
        impl_->clips.pop_back();
}

void UiRenderer::set_global_alpha(float alpha)
{
    if (impl_)
        impl_->alpha = std::isfinite(alpha) ? std::clamp(alpha, 0.0f, 1.0f) : 0;
}

float UiRenderer::global_alpha() const
{
    return impl_ ? impl_->alpha : 1;
}

int UiRenderer::viewport_width() const
{
    return impl_ ? impl_->width : 0;
}

int UiRenderer::viewport_height() const
{
    return impl_ ? impl_->height : 0;
}

nekomote::ui::FontMetrics* UiRenderer::font()
{
    return impl_ ? &impl_->font_metrics : nullptr;
}

bool UiRenderer::is_initialized() const
{
    return impl_ && impl_->initialized;
}

std::size_t UiRenderer::draw_call_count() const
{
    return impl_ ? impl_->draw_call_count : 0;
}

void UiRenderer::reset_draw_call_count()
{
    if (impl_)
        impl_->draw_call_count = 0;
}

void UiRenderer::set_defer_recording(bool defer) noexcept
{
    if (impl_)
        impl_->defer_recording = defer;
}

void UiRenderer::mark_layer(std::size_t layer_index) noexcept
{
    if (impl_)
        impl_->current_layer =
            static_cast<std::uint8_t>(std::min(layer_index, kLayeredSlotCount - 1U));
}

void UiRenderer::invalidate_layered_cache() noexcept
{
    if (!impl_)
        return;
    for (auto& c : impl_->slot_caches)
    {
        c.valid = false;
        c.visible = false;
        c.vw = c.vh = 0;
        c.screen_rect = {};
        c.vertices.clear();
        c.draws.clear();
    }
}

void UiRenderer::check_layered_slots(bool force_full,
                                     std::array<LayeredSlotPlan, kLayeredSlotCount>& out_slots)
{
    out_slots = {};
    if (!impl_ || !impl_->initialized || impl_->width <= 0 || impl_->height <= 0)
        return;
    auto& p = *impl_;

    bool atlas_changed = false;
    if (p.atlas_dirty && p.font_ready)
    {
        auto image = p.upload_pixels(p.atlas_width, p.atlas_height, VK_FORMAT_R8_UNORM,
                                     p.atlas_pixels.data(), p.atlas_pixels.size());
        p.font_image = std::move(image);
        p.atlas_dirty = false;
        std::vector<unsigned char>().swap(p.atlas_pixels);
        atlas_changed = true;
    }

    const auto union_screen = [](ScreenRect a, ScreenRect b) noexcept -> ScreenRect
    {
        if (a.empty())
            return b;
        if (b.empty())
            return a;
        return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right),
                std::max(a.bottom, b.bottom)};
    };

    const auto draw_screen_bounds = [](const Impl::Draw& d, const std::vector<Impl::Vertex>& verts,
                                       int vw, int vh) noexcept -> ScreenRect
    {
        if (d.count == 0 || d.first + d.count > verts.size() || d.clip.extent.width == 0 ||
            d.clip.extent.height == 0)
            return {};
        float x0 = static_cast<float>(vw);
        float y0 = static_cast<float>(vh);
        float x1 = 0.0f;
        float y1 = 0.0f;
        for (std::uint32_t i = d.first; i < d.first + d.count; ++i)
        {
            x0 = std::min(x0, verts[i].x);
            y0 = std::min(y0, verts[i].y);
            x1 = std::max(x1, verts[i].x);
            y1 = std::max(y1, verts[i].y);
        }
        const int clip_r = d.clip.offset.x + static_cast<int>(d.clip.extent.width);
        const int clip_b = d.clip.offset.y + static_cast<int>(d.clip.extent.height);
        const int left = std::clamp(std::max(static_cast<int>(std::floor(x0)) - 2, d.clip.offset.x),
                                    0, vw);
        const int top = std::clamp(std::max(static_cast<int>(std::floor(y0)) - 2, d.clip.offset.y),
                                   0, vh);
        const int right =
            std::clamp(std::min(static_cast<int>(std::ceil(x1)) + 2, clip_r), 0, vw);
        const int bottom =
            std::clamp(std::min(static_cast<int>(std::ceil(y1)) + 2, clip_b), 0, vh);
        if (right <= left || bottom <= top)
            return {};
        return {left, top, right, bottom};
    };

    const auto is_full_clip = [](const VkRect2D& c, int vw, int vh) noexcept -> bool
    {
        return c.offset.x == 0 && c.offset.y == 0 &&
               static_cast<int>(c.extent.width) == vw &&
               static_cast<int>(c.extent.height) == vh;
    };

    for (std::size_t k = 0; k < kLayeredSlotCount; ++k)
    {
        auto& cache = p.slot_caches[k];
        auto& out = out_slots[k];

        ScreenRect bounds{};
        std::size_t layer_draw_count = 0;
        for (const auto& d : p.draws)
        {
            if (d.layer != k)
                continue;
            ++layer_draw_count;
            bounds = union_screen(bounds, draw_screen_bounds(d, p.vertices, p.width, p.height));
        }

        if (bounds.empty() || layer_draw_count == 0)
        {
            out.visible = false;
            out.content_dirty = force_full || cache.visible;
            out.offset_dirty = false;
            out.screen_rect = {};
            cache.valid = true;
            cache.visible = false;
            cache.vw = p.width;
            cache.vh = p.height;
            cache.screen_rect = {};
            cache.draws.clear();
            cache.vertices.clear();
            continue;
        }

        out.visible = true;
        out.screen_rect = bounds;

        const bool can_compare = !force_full && !atlas_changed && cache.valid && cache.visible &&
                                 cache.vw == p.width && cache.vh == p.height &&
                                 cache.screen_rect.width() == bounds.width() &&
                                 cache.screen_rect.height() == bounds.height() &&
                                 cache.draws.size() == layer_draw_count;

        const int dx = bounds.left - cache.screen_rect.left;
        const int dy = bounds.top - cache.screen_rect.top;
        bool same_under_translation = can_compare;

        if (same_under_translation)
        {
            std::size_t ci = 0;
            for (const auto& a : p.draws)
            {
                if (a.layer != k)
                    continue;
                const auto& b = cache.draws[ci++];
                if (a.kind != b.kind || a.count != b.count || a.icon_view != b.icon_view ||
                    std::memcmp(&a.constants, &b.constants, sizeof(RectPC)) != 0)
                {
                    same_under_translation = false;
                    break;
                }
                const bool a_full = is_full_clip(a.clip, p.width, p.height);
                const bool b_full = is_full_clip(b.clip, cache.vw, cache.vh);
                if (a_full != b_full)
                {
                    same_under_translation = false;
                    break;
                }
                if (!a_full &&
                    (a.clip.offset.x - b.clip.offset.x != dx ||
                     a.clip.offset.y - b.clip.offset.y != dy ||
                     a.clip.extent.width != b.clip.extent.width ||
                     a.clip.extent.height != b.clip.extent.height))
                {
                    same_under_translation = false;
                    break;
                }
                if (a.first + a.count > p.vertices.size() ||
                    b.first + b.count > cache.vertices.size())
                {
                    same_under_translation = false;
                    break;
                }
                const float fdx = static_cast<float>(dx);
                const float fdy = static_cast<float>(dy);
                for (std::uint32_t vi = 0; vi < a.count; ++vi)
                {
                    const auto& va = p.vertices[a.first + vi];
                    const auto& vb = cache.vertices[b.first + vi];
                    if (std::abs((va.x - vb.x) - fdx) > 0.02f ||
                        std::abs((va.y - vb.y) - fdy) > 0.02f || va.u != vb.u || va.v != vb.v)
                    {
                        same_under_translation = false;
                        break;
                    }
                }
                if (!same_under_translation)
                    break;
            }
        }

        if (same_under_translation)
        {
            out.content_dirty = false;
            out.offset_dirty = (dx != 0 || dy != 0);
            if (out.offset_dirty)
            {
                cache.screen_rect = bounds;
                const float fdx = static_cast<float>(dx);
                const float fdy = static_cast<float>(dy);
                for (auto& v : cache.vertices)
                {
                    v.x += fdx;
                    v.y += fdy;
                }
                for (auto& d : cache.draws)
                {
                    if (!is_full_clip(d.clip, cache.vw, cache.vh))
                    {
                        d.clip.offset.x += dx;
                        d.clip.offset.y += dy;
                    }
                }
            }
        }
        else
        {
            out.content_dirty = true;
            out.offset_dirty = (!cache.valid || !cache.visible || dx != 0 || dy != 0);
        }
    }
}

void UiRenderer::record_deferred_layer(Target target, std::size_t layer_index,
                                       ScreenRect layer_rect)
{
    if (!impl_ || !impl_->initialized || layer_index >= kLayeredSlotCount || layer_rect.empty())
        return;
    auto& p = *impl_;
    if (p.draws.empty() || p.vertices.empty())
        return;
    if (!target.commands || !target.image_view || target.width != p.width ||
        target.height != p.height)
        throw std::runtime_error("invalid deferred Vulkan UI target");

    if (!p.vbo_uploaded_this_frame)
    {
        p.ensure_vertex_buffer(p.vertices.size() * sizeof(Impl::Vertex));
        std::memcpy(p.vbo.mapped_data, p.vertices.data(),
                    p.vertices.size() * sizeof(Impl::Vertex));
        p.vbo_uploaded_this_frame = true;
    }

    const int area_left = std::clamp(layer_rect.left, 0, p.width);
    const int area_right = std::clamp(layer_rect.right, 0, p.width);
    const int area_top = std::clamp(p.height - layer_rect.bottom, 0, p.height);
    const int area_bottom = std::clamp(p.height - layer_rect.top, 0, p.height);
    if (area_right <= area_left || area_bottom <= area_top)
        return;

    const VkRect2D render_area{{area_left, area_top},
                               {static_cast<std::uint32_t>(area_right - area_left),
                                static_cast<std::uint32_t>(area_bottom - area_top)}};
    const auto commands = target.commands;
    record_color_attachment_barrier(commands);
    VkRenderingAttachmentInfo attachment{};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target.image_view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea = render_area;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(commands, &rendering);
    const VkViewport viewport{0, 0, static_cast<float>(p.width), static_cast<float>(p.height), 0,
                              1};
    vkCmdSetViewport(commands, 0, 1, &viewport);
    const VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(commands, 0, 1, &p.vbo.handle, &offset);
    VkPipeline last_pipeline = VK_NULL_HANDLE;
    VkImageView last_view = VK_NULL_HANDLE;

    auto& cache = p.slot_caches[layer_index];
    cache.draws.clear();
    cache.vertices.clear();
    for (const auto& draw : p.draws)
    {
        if (draw.layer != layer_index)
            continue;
        Impl::Draw cached_draw = draw;
        cached_draw.first = static_cast<std::uint32_t>(cache.vertices.size());
        if (draw.count > 0 && draw.first + draw.count <= p.vertices.size())
        {
            cache.vertices.insert(cache.vertices.end(), p.vertices.begin() + draw.first,
                                  p.vertices.begin() + draw.first + draw.count);
        }
        cache.draws.push_back(cached_draw);

        if (!draw.clip.extent.width || !draw.clip.extent.height)
            continue;
        const VkImageView view =
            draw.kind == Impl::Kind::Text ? p.font_image.view : draw.icon_view;
        if ((draw.kind == Impl::Kind::Text || draw.kind == Impl::Kind::Icon) && !view)
            continue;
        const int cy0 = p.height - draw.clip.offset.y - static_cast<int>(draw.clip.extent.height);
        const int cy1 = cy0 + static_cast<int>(draw.clip.extent.height);
        const int cx0 = draw.clip.offset.x;
        const int cx1 = cx0 + static_cast<int>(draw.clip.extent.width);
        const int sx0 = std::max(cx0, area_left);
        const int sy0 = std::max(cy0, area_top);
        const int sx1 = std::min(cx1, area_right);
        const int sy1 = std::min(cy1, area_bottom);
        if (sx1 <= sx0 || sy1 <= sy0)
            continue;
        const VkRect2D clip{{sx0, sy0},
                            {static_cast<std::uint32_t>(sx1 - sx0),
                             static_cast<std::uint32_t>(sy1 - sy0)}};
        vkCmdSetScissor(commands, 0, 1, &clip);
        const VkPipeline pipe = p.pipelines[static_cast<std::size_t>(draw.kind)];
        if (pipe != last_pipeline)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            last_pipeline = pipe;
        }
        vkCmdPushConstants(commands, p.layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(RectPC), &draw.constants);
        if (view != VK_NULL_HANDLE && view != last_view)
        {
            const VkDescriptorImageInfo image_info{p.sampler, view,
                                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = VK_NULL_HANDLE;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &image_info;
            vkCmdPushDescriptorSet(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 1,
                                   &write);
            last_view = view;
        }
        vkCmdDraw(commands, draw.count, 1, draw.first, 0);
        ++p.draw_call_count;
    }
    vkCmdEndRendering(commands);

    cache.valid = true;
    cache.visible = true;
    cache.vw = p.width;
    cache.vh = p.height;
    cache.screen_rect = layer_rect;
}

} // namespace nekomote::render_vk
