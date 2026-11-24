#include <nekomote/render_vk/renderer.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "spirv_shaders.hpp"
#include "vk_util.hpp"

namespace nekomote::render_vk
{
namespace
{

struct PushConstants
{
    float output_size[2]{};
    float origin_x{0}, origin_y{0}, scale{1};
    std::int32_t flip_x{0};
    float projection[2]{};
    std::int32_t premultiply{0};
    std::int32_t protection_pass{0};
    std::int32_t mask_write{0};
    std::int32_t use_mask{0};
    float mask_output_size[2]{};
    float global_alpha{1};
    float padding{0};
    std::array<float, 4> atlas_texels{1, 1, 0, 0};
};
static_assert(offsetof(PushConstants, atlas_texels) == 64, "atlas UV layout mismatch");
static_assert(sizeof(PushConstants) == 80, "push constant layout mismatch");

enum PipelineIndex
{
    kPremultipliedOver = 0,
    kStraightOver,
    kProtectionPass,
    kMultiply,
    kMaskWriteR,
    kMaskWriteG,
    kMaskWriteB,
    kBlit,
    kPipelineCount
};

VkPipelineLayout create_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout)
{
    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(PushConstants);
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set_layout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pc_range;
    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create pipeline layout");
    return layout;
}

VkPipelineLayout create_blit_pipeline_layout(VkDevice device, VkDescriptorSetLayout set_layout)
{
    VkPushConstantRange pc_range{};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pc_range.offset = 0;
    pc_range.size = sizeof(float);
    VkPipelineLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.setLayoutCount = 1;
    info.pSetLayouts = &set_layout;
    info.pushConstantRangeCount = 1;
    info.pPushConstantRanges = &pc_range;
    VkPipelineLayout layout;
    if (vkCreatePipelineLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create blit pipeline layout");
    return layout;
}

VkDescriptorSetLayout create_descriptor_set_layout(VkDevice device)
{
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    info.bindingCount = static_cast<std::uint32_t>(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout;
    if (vkCreateDescriptorSetLayout(device, &info, nullptr, &layout) != VK_SUCCESS)
        throw std::runtime_error("failed to create descriptor set layout");
    return layout;
}

VkPipeline create_pipeline(VkDevice device, VkFormat color_format, VkPipelineLayout layout,
                           VkShaderModule vert, VkShaderModule frag, VkBlendFactor src_factor,
                           VkBlendFactor dst_factor, VkBlendFactor src_alpha,
                           VkBlendFactor dst_alpha, bool no_vertex_input,
                           VkColorComponentFlags write_mask =
                               VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT)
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
    binding.stride = sizeof(RenderVertex);
    binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    std::array<VkVertexInputAttributeDescription, 3> attrs{};
    attrs[0].location = 0;
    attrs[0].binding = 0;
    attrs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[0].offset = offsetof(RenderVertex, x);
    attrs[1].location = 1;
    attrs[1].binding = 0;
    attrs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attrs[1].offset = offsetof(RenderVertex, u);
    attrs[2].location = 2;
    attrs[2].binding = 0;
    attrs[2].format = VK_FORMAT_R32G32B32A32_SFLOAT;
    attrs[2].offset = offsetof(RenderVertex, color);

    VkPipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    if (!no_vertex_input)
    {
        vertex_input.vertexBindingDescriptionCount = 1;
        vertex_input.pVertexBindingDescriptions = &binding;
        vertex_input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attrs.size());
        vertex_input.pVertexAttributeDescriptions = attrs.data();
    }

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport viewport{};
    viewport.x = 0;
    viewport.y = 0;
    viewport.width = 1;
    viewport.height = 1;
    viewport.minDepth = 0;
    viewport.maxDepth = 1;
    VkRect2D scissor{};
    scissor.offset.x = 0;
    scissor.offset.y = 0;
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
    attachment.srcAlphaBlendFactor = src_alpha;
    attachment.dstAlphaBlendFactor = dst_alpha;
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = write_mask;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;

    std::array<VkDynamicState, 2> dynamic_states{VK_DYNAMIC_STATE_VIEWPORT,
                                                 VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();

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
        throw std::runtime_error("failed to create pipeline");
    return pipeline;
}

struct Bounds
{
    float left{std::numeric_limits<float>::infinity()};
    float top{std::numeric_limits<float>::infinity()};
    float right{-std::numeric_limits<float>::infinity()};
    float bottom{-std::numeric_limits<float>::infinity()};
    void include(float x, float y) noexcept
    {
        left = std::min(left, x);
        right = std::max(right, x);
        top = std::min(top, y);
        bottom = std::max(bottom, y);
    }
};

struct Clip
{
    int x{0}, y{0}, width{0}, height{0};
};

struct MaskBounds
{
    Bounds source, content;
};

struct VertexSpan
{
    std::uint32_t begin{0};
    std::uint32_t count{0};
    bool contiguous{false};
};

bool is_finite_float(float v) noexcept
{
    return (std::bit_cast<std::uint32_t>(v) & 0x7f800000u) != 0x7f800000u;
}

bool is_finite_vertex(const RenderVertex& v) noexcept
{
    return is_finite_float(v.x) && is_finite_float(v.y) && is_finite_float(v.u) &&
           is_finite_float(v.v) && is_finite_float(v.color[0]) && is_finite_float(v.color[1]) &&
           is_finite_float(v.color[2]) && is_finite_float(v.color[3]);
}

Clip clip(const Bounds& bounds, const Target& target, const View& view) noexcept
{
    if (!std::isfinite(bounds.left))
        return {};
    constexpr float kMaskBorderPixels = 2;
    const auto integer_bound = [](float value, int maximum)
    { return static_cast<int>(std::clamp(value, 0.0f, static_cast<float>(maximum))); };
    const int x = integer_bound(
        std::floor(bounds.left * view.scale + view.origin_x) - kMaskBorderPixels, target.width);
    const int y = integer_bound(
        std::floor(bounds.top * view.scale + view.origin_y) - kMaskBorderPixels, target.height);
    const int right = integer_bound(
        std::ceil(bounds.right * view.scale + view.origin_x) + kMaskBorderPixels, target.width);
    const int bottom = integer_bound(
        std::ceil(bounds.bottom * view.scale + view.origin_y) + kMaskBorderPixels, target.height);
    int clip_x = x, clip_right = right;
    if (view.flip_x)
    {
        clip_x = target.width - right;
        clip_right = target.width - x;
    }
    return {clip_x, target.height - bottom, std::max(0, clip_right - clip_x),
            std::max(0, bottom - y)};
}

Clip intersect(Clip a, Clip b) noexcept
{
    const int x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0, std::min(a.x + a.width, b.x + b.width) - x),
            std::max(0, std::min(a.y + a.height, b.y + b.height) - y)};
}

Clip expand_clip(Clip rect, int pad, Clip limit) noexcept
{
    if (rect.width <= 0 || rect.height <= 0)
        return {};
    const int x0 = std::max(limit.x, rect.x - pad);
    const int y0 = std::max(limit.y, rect.y - pad);
    const int x1 = std::min(limit.x + limit.width, rect.x + rect.width + pad);
    const int y1 = std::min(limit.y + limit.height, rect.y + rect.height + pad);
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

bool clips_overlap(Clip a, Clip b) noexcept
{
    if (a.width <= 0 || a.height <= 0 || b.width <= 0 || b.height <= 0)
        return false;
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
           b.y < a.y + a.height;
}

Clip union_clip(Clip a, Clip b) noexcept
{
    if (a.width <= 0 || a.height <= 0)
        return b;
    if (b.width <= 0 || b.height <= 0)
        return a;
    const int x0 = std::min(a.x, b.x);
    const int y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + a.width, b.x + b.width);
    const int y1 = std::max(a.y + a.height, b.y + b.height);
    return {x0, y0, x1 - x0, y1 - y0};
}

struct ScheduledMask
{
    MaskId id{};
    int channel{1}; // 0=R, 1=G, 2=B
    Clip cmd_clip{};
    Clip mask_clipped{};
    Clip mask_area{};
};

int floor_power_two(int value) noexcept
{
    int result = 1;
    while (result <= value / 2)
        result *= 2;
    return result;
}

} // namespace

struct Renderer::Impl
{
    struct Pipelines
    {
        DeviceContext ctx;
        VkFormat mask_format{VK_FORMAT_UNDEFINED};
        VkDescriptorSetLayout set_layout{VK_NULL_HANDLE};
        VkPipelineLayout pipeline_layout{VK_NULL_HANDLE}, blit_pipeline_layout{VK_NULL_HANDLE};
        VkPipeline pipelines[kPipelineCount]{};
        VkShaderModule model_vert{VK_NULL_HANDLE}, model_frag{VK_NULL_HANDLE};
        VkShaderModule blit_vert{VK_NULL_HANDLE}, blit_frag{VK_NULL_HANDLE};
        VkSampler sampler{VK_NULL_HANDLE}, atlas_sampler{VK_NULL_HANDLE};
        std::uint32_t max_texture_size{0};
        bool bc7_supported{false};
        std::string device_name;
        ~Pipelines();
    };
    DeviceContext ctx;
    // Last peer destroys pipelines only after its private images.
    std::shared_ptr<Pipelines> shared;
    Impl(const DeviceContext& context, std::shared_ptr<Pipelines> pipelines)
        : ctx(context), shared(std::move(pipelines))
    {
    }
    VkCommandPool upload_pool{VK_NULL_HANDLE};
    VkCommandBuffer batch_cmd{VK_NULL_HANDLE};
    std::vector<Buffer> batch_staging;
    Buffer vbo, ebo;
    Image dummy;
    struct Texture
    {
        TextureId id;
        Image image;
        std::array<float, 4> texel_transform;
        bool normalized_sampler{false};
    };
    std::vector<Texture> textures;
    std::vector<DrawCommand> commands, mask_commands;
    std::vector<std::size_t> command_textures, mask_command_textures;
    std::vector<VertexSpan> command_spans, mask_command_spans;
    std::vector<std::uint8_t> span_seen_scratch;
    std::vector<MaskDefinition> masks;
    std::vector<MaskBounds> mask_bounds;
    std::vector<ScheduledMask> scheduled_masks;
    std::vector<int> command_mask_slots;
    Bounds frame_bounds{};
    std::size_t vertex_capacity{0}, index_capacity{0}, command_capacity{0}, texture_capacity{0};
    std::size_t mask_command_capacity{0}, mask_capacity{0};
    bool has_reserved{false};
    std::uint64_t prepared_revision{0};
    std::uint64_t prepared_index_revision{0};
    std::size_t prepared_index_count{0};
    std::shared_ptr<const FrameProducer> prepared_producer;
    bool has_prepared_frame{false};
    ColorComposition composition{ColorComposition::PremultipliedOver};
    Image color_target, mask_target;
    VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED}, mask_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    int output_width{0}, output_height{0};

    // The host has completed the preceding submission before destruction or
    // resource mutation. The backend neither owns nor waits on host fences.
    ~Impl()
    {
        abort_batch();
        if (upload_pool)
            vkDestroyCommandPool(ctx.device, upload_pool, nullptr);
    }

    void abort_batch() noexcept
    {
        if (batch_cmd)
        {
            (void)vkEndCommandBuffer(batch_cmd);
            vkFreeCommandBuffers(ctx.device, upload_pool, 1, &batch_cmd);
            batch_cmd = VK_NULL_HANDLE;
        }
        batch_staging.clear();
    }

    void initialize_uploads()
    {
        VkCommandPoolCreateInfo pool_info{};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.queueFamilyIndex = ctx.graphics_queue_family;
        pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        check_vk(vkCreateCommandPool(ctx.device, &pool_info, nullptr, &upload_pool),
                 "create upload pool");
        ImageRgba8 white;
        white.width = white.height = 1;
        white.pixels = {255, 255, 255, 255};
        dummy = upload_image(white);
    }

    void push_descriptors(VkCommandBuffer cmd, VkPipelineLayout layout, VkImageView atlas,
                          VkImageView mask, VkSampler image_sampler) const
    {
        const std::array<VkDescriptorImageInfo, 2> images{{
            {image_sampler, atlas, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {shared->sampler, mask, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        }};
        std::array<VkWriteDescriptorSet, 2> writes{};
        for (std::size_t i = 0; i < writes.size(); ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = VK_NULL_HANDLE;
            writes[i].dstBinding = static_cast<std::uint32_t>(i);
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                               static_cast<std::uint32_t>(writes.size()), writes.data());
    }

    const Texture* find_texture(TextureId id) const
    {
        const auto it = std::find_if(textures.begin(), textures.end(),
                                     [id](const Texture& t) { return t.id == id; });
        return it == textures.end() ? nullptr : &*it;
    }

    Image upload_image(ImageViewRgba8 image)
    {
        if (image.width <= 0 || image.height <= 0 ||
            static_cast<std::uint32_t>(image.width) > shared->max_texture_size ||
            static_cast<std::uint32_t>(image.height) > shared->max_texture_size ||
            static_cast<std::size_t>(image.width) > std::numeric_limits<std::size_t>::max() / 4 /
                                                        static_cast<std::size_t>(image.height) ||
            image.pixels.size() !=
                static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4)
            throw std::runtime_error("invalid or unsupported texture dimensions");
        auto staging = create_mapped_buffer(ctx.device, ctx.physical_device, image.pixels.size(),
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(staging.mapped_data, image.pixels.data(), image.pixels.size());
        auto result = create_image(ctx.device, ctx.physical_device, image.width, image.height,
                                   VK_FORMAT_R8G8B8A8_UNORM,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        const VkCommandBuffer upload_commands =
            batch_cmd ? batch_cmd : begin_one_time_commands(ctx.device, upload_pool);
        record_image_barrier(upload_commands, result.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {static_cast<std::uint32_t>(image.width),
                            static_cast<std::uint32_t>(image.height), 1};
        vkCmdCopyBufferToImage(upload_commands, staging.handle, result.handle,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        record_image_barrier(upload_commands, result.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (batch_cmd)
            batch_staging.push_back(std::move(staging));
        else
            end_one_time_commands(ctx.device, ctx.graphics_queue, upload_pool, upload_commands);
        return result;
    }

    Image upload_bc7_image(Bc7ImageView bc7)
    {
        if (!shared->bc7_supported)
            throw std::runtime_error("BC7 texture compression is unsupported on this Vulkan device");
        if (bc7.width <= 0 || bc7.height <= 0 || (bc7.width % 4) != 0 || (bc7.height % 4) != 0 ||
            static_cast<std::uint32_t>(bc7.width) > shared->max_texture_size ||
            static_cast<std::uint32_t>(bc7.height) > shared->max_texture_size)
            throw std::runtime_error("invalid or unsupported BC7 texture dimensions");
        const std::size_t expected_bytes =
            static_cast<std::size_t>(bc7.width / 4) * static_cast<std::size_t>(bc7.height / 4) * 16u;
        if (bc7.blocks.size() != expected_bytes)
            throw std::runtime_error("BC7 block byte count disagrees with dimensions");

        auto staging = create_mapped_buffer(ctx.device, ctx.physical_device, bc7.blocks.size(),
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(staging.mapped_data, bc7.blocks.data(), bc7.blocks.size());
        auto result = create_image(ctx.device, ctx.physical_device, bc7.width, bc7.height,
                                   VK_FORMAT_BC7_UNORM_BLOCK,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        const VkCommandBuffer upload_commands =
            batch_cmd ? batch_cmd : begin_one_time_commands(ctx.device, upload_pool);
        record_image_barrier(upload_commands, result.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {static_cast<std::uint32_t>(bc7.width),
                            static_cast<std::uint32_t>(bc7.height), 1};
        vkCmdCopyBufferToImage(upload_commands, staging.handle, result.handle,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        record_image_barrier(upload_commands, result.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (batch_cmd)
            batch_staging.push_back(std::move(staging));
        else
            end_one_time_commands(ctx.device, ctx.graphics_queue, upload_pool, upload_commands);
        return result;
    }
};

Renderer::Impl::Pipelines::~Pipelines()
{
    const auto dev = ctx.device;
    for (auto pipeline : pipelines)
        if (pipeline)
            vkDestroyPipeline(dev, pipeline, nullptr);
    if (blit_pipeline_layout)
        vkDestroyPipelineLayout(dev, blit_pipeline_layout, nullptr);
    if (pipeline_layout)
        vkDestroyPipelineLayout(dev, pipeline_layout, nullptr);
    if (set_layout)
        vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
    if (atlas_sampler)
        vkDestroySampler(dev, atlas_sampler, nullptr);
    if (sampler)
        vkDestroySampler(dev, sampler, nullptr);
    if (model_vert)
        vkDestroyShaderModule(dev, model_vert, nullptr);
    if (model_frag)
        vkDestroyShaderModule(dev, model_frag, nullptr);
    if (blit_vert)
        vkDestroyShaderModule(dev, blit_vert, nullptr);
    if (blit_frag)
        vkDestroyShaderModule(dev, blit_frag, nullptr);
}

Renderer::Renderer(const DeviceContext& ctx)
    : impl_(std::make_unique<Impl>(ctx, std::make_shared<Impl::Pipelines>()))
{
    auto& p = *impl_;
    p.shared->ctx = ctx;
    if (!ctx.device || !ctx.physical_device || !ctx.graphics_queue)
        throw std::runtime_error("invalid Vulkan device context");
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx.physical_device, &props);
    p.shared->device_name = props.deviceName;
    p.shared->max_texture_size = props.limits.maxImageDimension2D;
    VkPhysicalDeviceFeatures pd_feats{};
    vkGetPhysicalDeviceFeatures(ctx.physical_device, &pd_feats);
    if (pd_feats.textureCompressionBC == VK_TRUE)
    {
        VkFormatProperties bc7_props{};
        vkGetPhysicalDeviceFormatProperties(ctx.physical_device, VK_FORMAT_BC7_UNORM_BLOCK,
                                            &bc7_props);
        constexpr VkFormatFeatureFlags kBc7Features =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        p.shared->bc7_supported =
            (bc7_props.optimalTilingFeatures & kBc7Features) == kBc7Features;
    }
    const VkFormatFeatureFlags mask_features =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    // The reference stores coverage in a five-bit green channel. An eight-bit
    // attachment is a semantic change, not an acceptable unsupported-format fallback.
    for (auto format : {VK_FORMAT_R5G5B5A1_UNORM_PACK16, VK_FORMAT_B5G5R5A1_UNORM_PACK16,
                        VK_FORMAT_A1R5G5B5_UNORM_PACK16})
    {
        VkFormatProperties support{};
        vkGetPhysicalDeviceFormatProperties(ctx.physical_device, format, &support);
        if ((support.optimalTilingFeatures & mask_features) == mask_features)
        {
            p.shared->mask_format = format;
            break;
        }
    }
    if (p.shared->mask_format == VK_FORMAT_UNDEFINED)
        throw std::runtime_error("five-bit linearly filtered mask coverage unsupported");
    p.shared->set_layout = create_descriptor_set_layout(ctx.device);
    p.shared->sampler = create_sampler(ctx.device);
    p.shared->atlas_sampler = create_sampler(ctx.device, SamplerCoordinates::Texels);
    p.shared->model_vert = create_shader_module(ctx.device, model_vert_spv, model_vert_size);
    p.shared->model_frag = create_shader_module(ctx.device, model_frag_spv, model_frag_size);
    p.shared->blit_vert = create_shader_module(ctx.device, blit_vert_spv, blit_vert_size);
    p.shared->blit_frag = create_shader_module(ctx.device, blit_frag_spv, blit_frag_size);
    p.shared->pipeline_layout = create_pipeline_layout(ctx.device, p.shared->set_layout);
    p.shared->blit_pipeline_layout = create_blit_pipeline_layout(ctx.device, p.shared->set_layout);
    p.shared->pipelines[kPremultipliedOver] = create_pipeline(
        ctx.device, ctx.color_format, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false);
    p.shared->pipelines[kStraightOver] = create_pipeline(
        ctx.device, VK_FORMAT_R8G8B8A8_UNORM, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, false);
    p.shared->pipelines[kProtectionPass] = create_pipeline(
        ctx.device, VK_FORMAT_R8G8B8A8_UNORM, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kMultiply] = create_pipeline(
        ctx.device, VK_FORMAT_R8G8B8A8_UNORM, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false);
    p.shared->pipelines[kMaskWriteR] = create_pipeline(
        ctx.device, p.shared->mask_format, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false, VK_COLOR_COMPONENT_R_BIT);
    p.shared->pipelines[kMaskWriteG] = create_pipeline(
        ctx.device, p.shared->mask_format, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false, VK_COLOR_COMPONENT_G_BIT);
    p.shared->pipelines[kMaskWriteB] = create_pipeline(
        ctx.device, p.shared->mask_format, p.shared->pipeline_layout, p.shared->model_vert,
        p.shared->model_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, false, VK_COLOR_COMPONENT_B_BIT);
    p.shared->pipelines[kBlit] = create_pipeline(
        ctx.device, ctx.color_format, p.shared->blit_pipeline_layout, p.shared->blit_vert,
        p.shared->blit_frag, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, true);
    p.initialize_uploads();
}

Renderer::~Renderer() = default;
Renderer::Renderer(Renderer&&) noexcept = default;
Renderer& Renderer::operator=(Renderer&&) noexcept = default;
Renderer::Renderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl))
{
}
Renderer Renderer::create_peer() const
{
    auto peer = std::make_unique<Impl>(impl_->ctx, impl_->shared);
    peer->initialize_uploads();
    return Renderer(std::move(peer));
}

void Renderer::reserve(Capacity capacity)
{
    auto& p = *impl_;
    if (capacity.vertices > std::numeric_limits<std::size_t>::max() / sizeof(RenderVertex) ||
        capacity.indices > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t) ||
        capacity.textures > (std::numeric_limits<std::uint32_t>::max() - 2U) / 4U)
        throw std::runtime_error("GPU capacity exceeds representable range");
    auto vbo = capacity.vertices ? create_mapped_buffer(p.ctx.device, p.ctx.physical_device,
                                                        capacity.vertices * sizeof(RenderVertex),
                                                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
                                 : Buffer{};
    auto ebo = capacity.indices ? create_mapped_buffer(p.ctx.device, p.ctx.physical_device,
                                                       capacity.indices * sizeof(std::uint32_t),
                                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
                                : Buffer{};
    p.mask_bounds.reserve(capacity.masks);
    p.mask_commands.reserve(capacity.mask_commands);
    p.mask_command_textures.reserve(capacity.mask_commands);
    p.mask_command_spans.reserve(capacity.mask_commands);
    p.masks.reserve(capacity.masks);
    p.commands.reserve(capacity.commands);
    p.command_textures.reserve(capacity.commands);
    p.command_spans.reserve(capacity.commands);
    p.textures.reserve(capacity.textures);
    p.vbo = std::move(vbo);
    p.ebo = std::move(ebo);
    p.vertex_capacity = capacity.vertices;
    p.index_capacity = capacity.indices;
    p.command_capacity = capacity.commands;
    p.texture_capacity = capacity.textures;
    p.mask_command_capacity = capacity.mask_commands;
    p.mask_capacity = capacity.masks;
    p.has_reserved = true;
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
}

void Renderer::begin_upload_batch()
{
    auto& p = *impl_;
    if (p.batch_cmd)
        return;
    p.batch_cmd = begin_one_time_commands(p.ctx.device, p.upload_pool);
}

void Renderer::end_upload_batch()
{
    auto& p = *impl_;
    if (!p.batch_cmd)
        return;
    VkCommandBuffer cmd = p.batch_cmd;
    p.batch_cmd = VK_NULL_HANDLE;
    try
    {
        end_one_time_commands(p.ctx.device, p.ctx.graphics_queue, p.upload_pool, cmd);
        p.batch_staging.clear();
    }
    catch (...)
    {
        p.batch_staging.clear();
        throw;
    }
}

void Renderer::abort_upload_batch() noexcept
{
    impl_->abort_batch();
}

bool Renderer::supports_bc7() const noexcept
{
    return impl_ && impl_->shared && impl_->shared->bc7_supported;
}

void Renderer::upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region)
{
    auto& p = *impl_;
    if (!id.valid() || p.find_texture(id) || p.textures.size() >= p.texture_capacity)
        throw std::runtime_error("invalid, duplicate or excessive texture ID");
    if (!region.valid_for(image.width, image.height))
        throw std::runtime_error("invalid texture crop region");
    Impl::Texture texture;
    texture.id = id;
    texture.texel_transform = region.texel_transform(image.width, image.height);
    texture.normalized_sampler = false;
    texture.image = p.upload_image(image);
    p.textures.push_back(std::move(texture));
}

void Renderer::upload_bc7_texture(TextureId id, Bc7ImageView image, TextureRegion region)
{
    auto& p = *impl_;
    if (!id.valid() || p.find_texture(id) || p.textures.size() >= p.texture_capacity)
        throw std::runtime_error("invalid, duplicate or excessive texture ID");
    if (!region.valid_for_bc7(image.width, image.height))
        throw std::runtime_error("invalid BC7 texture crop region");
    Impl::Texture texture;
    texture.id = id;
    texture.texel_transform = region.normalized_transform(image.width, image.height);
    texture.normalized_sampler = true;
    texture.image = p.upload_bc7_image(image);
    p.textures.push_back(std::move(texture));
}

void Renderer::prepare(RenderFrame frame)
{
    auto& p = *impl_;
    if (p.has_prepared_frame && frame.producer && frame.producer == p.prepared_producer &&
        frame.revision != 0 && frame.revision == p.prepared_revision)
        return;
    const bool reuse_indices = p.has_prepared_frame && frame.producer &&
                               frame.producer == p.prepared_producer && frame.revision != 0 &&
                               frame.index_revision != 0 &&
                               frame.index_revision == p.prepared_index_revision &&
                               frame.indices.size() == p.prepared_index_count;
    const auto same_ranges = [](std::span<const DrawCommand> a, std::span<const DrawCommand> b)
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (a[i].first_index != b[i].first_index || a[i].index_count != b[i].index_count)
                return false;
        return true;
    };
    const bool reuse_spans = reuse_indices && p.command_spans.size() == p.commands.size() &&
                             p.mask_command_spans.size() == p.mask_commands.size() &&
                             same_ranges(frame.commands, p.commands) &&
                             same_ranges(frame.mask_commands, p.mask_commands);
    // A failed upload may have changed buffers before reporting its error.
    // Never let the last successful token authorize reuse after that failure.
    p.prepared_producer.reset();
    p.prepared_revision = 0;
    p.has_prepared_frame = false;
    if (frame.composition != ColorComposition::PremultipliedOver &&
        frame.composition != ColorComposition::ProtectedStraight)
        throw std::runtime_error("unsupported color composition");
    if (frame.vertices.size() > p.vertex_capacity || frame.indices.size() > p.index_capacity ||
        frame.commands.size() > p.command_capacity ||
        frame.mask_commands.size() > p.mask_command_capacity ||
        frame.masks.size() > p.mask_capacity)
        throw std::runtime_error("frame exceeds reserved capacity");
    for (const auto& vertex : frame.vertices)
        if (!is_finite_vertex(vertex))
            throw std::runtime_error("nonfinite vertex");
    const auto vertex_count = static_cast<std::uint32_t>(frame.vertices.size());
    for (auto index : frame.indices)
        if (index >= vertex_count)
            throw std::runtime_error("frame vertex index out of range");
    const auto find_texture_index = [&p](TextureId id) -> std::size_t
    {
        for (std::size_t i = 0; i < p.textures.size(); ++i)
            if (p.textures[i].id == id)
                return i;
        return std::numeric_limits<std::size_t>::max();
    };
    const auto validate = [&](const DrawCommand& command) -> std::size_t
    {
        const std::size_t tex_idx = find_texture_index(command.texture);
        if (tex_idx == std::numeric_limits<std::size_t>::max() ||
            command.first_index > frame.indices.size() ||
            command.index_count > frame.indices.size() - command.first_index)
            throw std::runtime_error("invalid draw command");
        if (command.protection != ColorProtection::None &&
            (command.protection != ColorProtection::PreserveTranslucent ||
             frame.composition != ColorComposition::ProtectedStraight))
            throw std::runtime_error("color protection requires straight composition");
        if (command.blend != BlendMode::Over &&
            (command.blend != BlendMode::Multiply ||
             frame.composition != ColorComposition::ProtectedStraight ||
             command.protection != ColorProtection::None))
            throw std::runtime_error("unsupported blend mode");
        if (command.mask.valid() && (command.mask.value > frame.masks.size() ||
                                     frame.composition != ColorComposition::ProtectedStraight))
            throw std::runtime_error("invalid mask reference");
        return tex_idx;
    };
    p.command_textures.clear();
    p.mask_command_textures.clear();
    for (const auto& command : frame.commands)
        p.command_textures.push_back(validate(command));
    for (const auto& command : frame.mask_commands)
    {
        p.mask_command_textures.push_back(validate(command));
        if (command.mask.valid() || command.protection != ColorProtection::None ||
            command.blend != BlendMode::Over)
            throw std::runtime_error("nested mask commands are unverified");
    }
    for (const auto& mask : frame.masks)
        if (mask.first_command > frame.mask_commands.size() ||
            mask.command_count > frame.mask_commands.size() - mask.first_command)
            throw std::runtime_error("invalid mask command range");

    if (!reuse_spans)
    {
        // 在网格拓扑或绘制列表变更时预计算每条绘制命令的连续顶点区间；稳态帧直接顺序扫描紧凑顶点段，消除 6 倍重复间接索引寻址。
        const auto build_span = [&p, &frame](const DrawCommand& command) -> VertexSpan
        {
            if (command.index_count == 0)
                return {0, 0, true};
            std::uint32_t min_v = std::numeric_limits<std::uint32_t>::max();
            std::uint32_t max_v = 0;
            const auto* idx_ptr = frame.indices.data() + command.first_index;
            for (std::uint32_t i = 0; i < command.index_count; ++i)
            {
                const std::uint32_t v = idx_ptr[i];
                min_v = std::min(min_v, v);
                max_v = std::max(max_v, v);
            }
            const std::size_t span_len = static_cast<std::size_t>(max_v - min_v) + 1u;
            if (span_len > command.index_count ||
                span_len > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
                return {0, 0, false};
            p.span_seen_scratch.assign(span_len, 0);
            for (std::uint32_t i = 0; i < command.index_count; ++i)
                p.span_seen_scratch[idx_ptr[i] - min_v] = 1;
            const bool all_covered =
                std::all_of(p.span_seen_scratch.begin(), p.span_seen_scratch.end(),
                            [](std::uint8_t seen) { return seen != 0; });
            if (!all_covered)
                return {0, 0, false};
            return {min_v, static_cast<std::uint32_t>(span_len), true};
        };
        p.command_spans.clear();
        for (const auto& command : frame.commands)
            p.command_spans.push_back(build_span(command));
        p.mask_command_spans.clear();
        for (const auto& command : frame.mask_commands)
            p.mask_command_spans.push_back(build_span(command));
    }

    const auto bounds = [&frame](const DrawCommand& command, const VertexSpan& span)
    {
        Bounds result;
        if (span.contiguous)
        {
            const auto* verts = frame.vertices.data() + span.begin;
            for (std::uint32_t i = 0; i < span.count; ++i)
                result.include(verts[i].x, verts[i].y);
            return result;
        }
        for (std::uint32_t i = 0; i < command.index_count; ++i)
        {
            const auto& vertex = frame.vertices[frame.indices[command.first_index + i]];
            result.include(vertex.x, vertex.y);
        }
        return result;
    };
    p.mask_bounds.clear();
    for (const auto& mask : frame.masks)
    {
        Bounds result;
        for (std::uint32_t i = 0; i < mask.command_count; ++i)
        {
            const std::size_t m_idx = mask.first_command + i;
            const auto bound = bounds(frame.mask_commands[m_idx], p.mask_command_spans[m_idx]);
            if (std::isfinite(bound.left))
            {
                result.include(bound.left, bound.top);
                result.include(bound.right, bound.bottom);
            }
        }
        p.mask_bounds.push_back({result, {}});
    }
    p.frame_bounds = {};
    for (std::size_t cmd_i = 0; cmd_i < frame.commands.size(); ++cmd_i)
    {
        const auto& command = frame.commands[cmd_i];
        if (!command.index_count)
            continue;
        const auto b = bounds(command, p.command_spans[cmd_i]);
        if (std::isfinite(b.left))
        {
            p.frame_bounds.include(b.left, b.top);
            p.frame_bounds.include(b.right, b.bottom);
            if (command.mask.valid())
            {
                auto& content = p.mask_bounds[command.mask.value - 1].content;
                content.include(b.left, b.top);
                content.include(b.right, b.bottom);
            }
        }
    }

    const auto upload = [](Buffer& buffer, const void* bytes, std::size_t size)
    {
        if (!size)
            return;
        std::memcpy(buffer.mapped_data, bytes, size);
    };
    upload(p.vbo, frame.vertices.data(), frame.vertices.size() * sizeof(RenderVertex));
    if (!reuse_indices)
        upload(p.ebo, frame.indices.data(), frame.indices.size() * sizeof(std::uint32_t));
    p.commands.assign(frame.commands.begin(), frame.commands.end());
    p.mask_commands.assign(frame.mask_commands.begin(), frame.mask_commands.end());
    p.masks.assign(frame.masks.begin(), frame.masks.end());
    p.composition = frame.composition;
    p.prepared_producer = frame.producer;
    p.prepared_revision = frame.revision;
    p.prepared_index_revision = frame.index_revision;
    p.prepared_index_count = frame.indices.size();
    p.has_prepared_frame = true;
}

std::size_t Renderer::release_unused_textures()
{
    auto& p = *impl_;
    std::size_t released = 0;
    for (auto texture = p.textures.begin(); texture != p.textures.end();)
    {
        const auto referenced = [id = texture->id](const DrawCommand& command)
        { return command.texture == id; };
        if (std::any_of(p.commands.begin(), p.commands.end(), referenced) ||
            std::any_of(p.mask_commands.begin(), p.mask_commands.end(), referenced))
        {
            ++texture;
            continue;
        }
        texture = p.textures.erase(texture);
        ++released;
    }
    if (released > 0)
    {
        const auto rebind = [&p](const std::vector<DrawCommand>& cmds,
                                 std::vector<std::size_t>& indices)
        {
            indices.resize(cmds.size());
            for (std::size_t i = 0; i < cmds.size(); ++i)
            {
                indices[i] = 0;
                for (std::size_t t = 0; t < p.textures.size(); ++t)
                    if (p.textures[t].id == cmds[i].texture)
                    {
                        indices[i] = t;
                        break;
                    }
            }
        };
        rebind(p.commands, p.command_textures);
        rebind(p.mask_commands, p.mask_command_textures);
    }
    return released;
}
void Renderer::resize_output(int width, int height)
{
    auto& p = *impl_;
    if (p.composition == ColorComposition::PremultipliedOver || width <= 0 || height <= 0)
        return;
    if (width == p.output_width && height == p.output_height && p.color_target.handle)
        return;
    if (!p.has_reserved)
        throw std::runtime_error("reserve resources before protected output resize");
    if (static_cast<std::uint32_t>(width) > p.shared->max_texture_size ||
        static_cast<std::uint32_t>(height) > p.shared->max_texture_size)
        throw std::runtime_error("output exceeds GPU texture dimensions");
    auto color =
        create_image(p.ctx.device, p.ctx.physical_device, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    auto mask = create_image(p.ctx.device, p.ctx.physical_device, floor_power_two(width),
                             floor_power_two(height), p.shared->mask_format,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    p.color_target = std::move(color);
    p.mask_target = std::move(mask);
    p.color_layout = p.mask_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    p.output_width = width;
    p.output_height = height;
}

ScreenRect Renderer::prepared_screen_bounds(int width, int height, const View& view) const noexcept
{
    if (width <= 0 || height <= 0 || !impl_ || !impl_->has_prepared_frame)
        return {};
    const Clip full{0, 0, width, height};
    const Target dummy_target{VK_NULL_HANDLE, VK_NULL_HANDLE, width, height};
    const Clip gl_rect =
        expand_clip(intersect(clip(impl_->frame_bounds, dummy_target, view), full), 2, full);
    if (gl_rect.width <= 0 || gl_rect.height <= 0)
        return {};
    const int top = height - (gl_rect.y + gl_rect.height);
    const int bottom = height - gl_rect.y;
    return {gl_rect.x, top, gl_rect.x + gl_rect.width, bottom};
}

void Renderer::render(Target target, const View& view, TargetContents contents)
{
    if (contents != TargetContents::Clear && contents != TargetContents::Preserve)
        throw std::runtime_error("invalid target contents policy");
    if (target.width <= 0 || target.height <= 0)
        return;
    if (!target.commands || !target.image_view)
        throw std::runtime_error("invalid Vulkan output target");
    if (!std::isfinite(view.origin_x) || !std::isfinite(view.origin_y) ||
        !std::isfinite(view.scale) || view.scale <= 0 || !std::isfinite(view.alpha) ||
        view.alpha < 0 || view.alpha > 1 ||
        std::any_of(view.clear.begin(), view.clear.end(),
                    [](float v) { return !std::isfinite(v); }))
        throw std::runtime_error("invalid output view");
    auto& p = *impl_;
    const bool straight = p.composition == ColorComposition::ProtectedStraight;
    if (straight && (!p.color_target.handle || p.output_width != target.width ||
                     p.output_height != target.height))
        throw std::runtime_error("protected composition requires explicit output resize");
    const auto cmd = target.commands;
    const Clip full{0, 0, target.width, target.height};
    const auto set_scissor = [cmd](Clip clip)
    {
        VkRect2D rect{
            {clip.x, clip.y},
            {static_cast<std::uint32_t>(clip.width), static_cast<std::uint32_t>(clip.height)}};
        vkCmdSetScissor(cmd, 0, 1, &rect);
    };
    const auto begin_area = [&](VkImageView attachment_view, int full_width, int full_height,
                                Clip area, bool clear, std::array<float, 4> rgba,
                                bool sync_attachment)
    {
        if (sync_attachment)
            record_color_attachment_barrier(cmd);
        VkRenderingAttachmentInfo attachment{};
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attachment.imageView = attachment_view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (clear)
            std::copy(rgba.begin(), rgba.end(), attachment.clearValue.color.float32);
        VkRenderingInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        info.renderArea.offset = {area.x, area.y};
        info.renderArea.extent = {static_cast<std::uint32_t>(area.width),
                                  static_cast<std::uint32_t>(area.height)};
        info.layerCount = 1;
        info.colorAttachmentCount = 1;
        info.pColorAttachments = &attachment;
        vkCmdBeginRendering(cmd, &info);
        VkViewport viewport{};
        viewport.width = static_cast<float>(full_width);
        viewport.height = static_cast<float>(full_height);
        viewport.maxDepth = 1;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        set_scissor(area);
    };

    // 针对直通受保护合成计算角色紧凑裁剪区，将颜色附件清空、蒙版清空与合成采样限制在角色包围盒内，消除大面积空白区域显存带宽浪费。
    const Clip char_clip =
        straight ? expand_clip(intersect(clip(p.frame_bounds, target, view), full), 2, full) : full;
    if (straight && (char_clip.width <= 0 || char_clip.height <= 0))
    {
        if (contents == TargetContents::Clear)
        {
            begin_area(target.image_view, target.width, target.height, full, true, view.clear,
                       true);
            vkCmdEndRendering(cmd);
        }
        return;
    }

    const auto bind_geometry = [&]()
    {
        if (p.vbo.handle && p.ebo.handle)
        {
            const VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &p.vbo.handle, &offset);
            vkCmdBindIndexBuffer(cmd, p.ebo.handle, 0, VK_INDEX_TYPE_UINT32);
        }
    };
    PushConstants pc{};
    pc.output_size[0] = static_cast<float>(target.width);
    pc.output_size[1] = static_cast<float>(target.height);
    pc.origin_x = view.origin_x;
    pc.origin_y = view.origin_y;
    pc.scale = view.scale;
    pc.flip_x = view.flip_x ? 1 : 0;
    pc.projection[0] = 2 / static_cast<float>(target.width);
    pc.projection[1] = -2 / static_cast<float>(target.height);
    pc.mask_output_size[0] = static_cast<float>(target.width);
    pc.mask_output_size[1] = static_cast<float>(target.height);
    pc.global_alpha = straight ? 1 : view.alpha;
    const auto push = [&]()
    {
        vkCmdPushConstants(cmd, p.shared->pipeline_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                           &pc);
    };
    VkPipeline current_pipeline = VK_NULL_HANDLE;
    const auto bind_pipeline = [&](VkPipeline pipe)
    {
        if (pipe != current_pipeline)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            current_pipeline = pipe;
        }
    };

    if (!straight)
    {
        begin_area(target.image_view, target.width, target.height, full,
                   contents == TargetContents::Clear, view.clear, true);
        bind_geometry();
        pc.mask_write = 0;
        pc.use_mask = 0;
        pc.protection_pass = 0;
        pc.premultiply = 1;
        for (std::size_t cmd_idx = 0; cmd_idx < p.commands.size(); ++cmd_idx)
        {
            const auto& command = p.commands[cmd_idx];
            if (!command.index_count)
                continue;
            set_scissor(char_clip);
            const auto tex_idx = p.command_textures[cmd_idx];
            if (tex_idx >= p.textures.size())
                throw std::runtime_error("prepared draw texture is unavailable");
            const auto& texture = p.textures[tex_idx];
            pc.atlas_texels = texture.texel_transform;
            p.push_descriptors(cmd, p.shared->pipeline_layout, texture.image.view, p.dummy.view,
                               texture.normalized_sampler ? p.shared->sampler
                                                          : p.shared->atlas_sampler);
            bind_pipeline(p.shared->pipelines[kPremultipliedOver]);
            push();
            vkCmdDrawIndexed(cmd, command.index_count, 1, command.first_index, 0, 0);
        }
        vkCmdEndRendering(cmd);
        return;
    }

    // 借鉴 Live2D CubismClippingManager：将帧内不交或最多 3 路空间重叠蒙版批量打包至 5-bit R5G5B5 三个独立通道，
    // 在进入主颜色渲染通道前一次性完成全部蒙版预渲染，彻底消除帧中反复打断动态渲染通道与图像内存屏障。
    const Clip mask_full{0, 0, p.mask_target.width, p.mask_target.height};
    const auto scaled_mask_coord = [](int value, int size, int original)
    { return static_cast<int>(static_cast<std::int64_t>(value) * size / original); };

    p.command_mask_slots.assign(p.commands.size(), -1);
    std::size_t batch_start = 0;
    bool color_cleared = false;
    while (batch_start < p.commands.size())
    {
        p.scheduled_masks.clear();
        Clip union_mask_area{};
        std::size_t batch_end = batch_start;
        for (; batch_end < p.commands.size(); ++batch_end)
        {
            const auto& command = p.commands[batch_end];
            if (!command.index_count || !command.mask.valid())
                continue;

            int existing_slot = -1;
            for (std::size_t s = 0; s < p.scheduled_masks.size(); ++s)
            {
                if (p.scheduled_masks[s].id == command.mask)
                {
                    existing_slot = static_cast<int>(s);
                    break;
                }
            }
            if (existing_slot >= 0)
            {
                p.command_mask_slots[batch_end] = existing_slot;
                continue;
            }

            const auto& bounds = p.mask_bounds[command.mask.value - 1];
            const Clip cmd_clip = intersect(
                intersect(clip(bounds.source, target, view), clip(bounds.content, target, view)),
                char_clip);
            if (cmd_clip.width <= 0 || cmd_clip.height <= 0)
            {
                p.command_mask_slots[batch_end] = -2;
                continue;
            }
            const Clip mask_scissor{
                scaled_mask_coord(cmd_clip.x, p.mask_target.width, target.width),
                scaled_mask_coord(cmd_clip.y, p.mask_target.height, target.height),
                scaled_mask_coord(cmd_clip.width, p.mask_target.width, target.width),
                scaled_mask_coord(cmd_clip.height, p.mask_target.height, target.height)};
            const Clip mask_clipped = intersect(mask_scissor, mask_full);
            if (mask_clipped.width <= 0 || mask_clipped.height <= 0)
            {
                p.command_mask_slots[batch_end] = -2;
                continue;
            }
            const Clip mask_area = expand_clip(mask_clipped, 2, mask_full);

            // 优先分配至 G(1) 通道（与单通道基准完全一致），若区域重叠则依次分配至 R(0) 或 B(2) 5-bit 通道。
            int chosen_channel = -1;
            for (int candidate_ch : {1, 0, 2})
            {
                bool conflict = false;
                for (const auto& sm : p.scheduled_masks)
                {
                    if (sm.channel == candidate_ch && clips_overlap(sm.mask_area, mask_area))
                    {
                        conflict = true;
                        break;
                    }
                }
                if (!conflict)
                {
                    chosen_channel = candidate_ch;
                    break;
                }
            }
            if (chosen_channel < 0)
                break;

            const int slot = static_cast<int>(p.scheduled_masks.size());
            p.scheduled_masks.push_back(
                {command.mask, chosen_channel, cmd_clip, mask_clipped, mask_area});
            p.command_mask_slots[batch_end] = slot;
            union_mask_area = union_clip(union_mask_area, mask_area);
        }

        if (!p.scheduled_masks.empty())
        {
            record_image_barrier(cmd, p.mask_target.handle, p.mask_layout,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            p.mask_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            begin_area(p.mask_target.view, p.mask_target.width, p.mask_target.height,
                       union_mask_area, true, {}, false);
            bind_geometry();
            current_pipeline = VK_NULL_HANDLE;
            pc.use_mask = 0;
            pc.protection_pass = 0;
            for (const auto& sm : p.scheduled_masks)
            {
                set_scissor(sm.mask_clipped);
                const PipelineIndex mask_pipe =
                    sm.channel == 0 ? kMaskWriteR : (sm.channel == 1 ? kMaskWriteG : kMaskWriteB);
                bind_pipeline(p.shared->pipelines[mask_pipe]);
                pc.mask_write = sm.channel + 1;
                const auto& definition = p.masks[sm.id.value - 1];
                for (std::uint32_t i = 0; i < definition.command_count; ++i)
                {
                    const std::size_t m_idx = definition.first_command + i;
                    const auto& draw = p.mask_commands[m_idx];
                    if (!draw.index_count)
                        continue;
                    const auto m_tex_idx = p.mask_command_textures[m_idx];
                    if (m_tex_idx >= p.textures.size())
                        throw std::runtime_error("prepared mask texture is unavailable");
                    const auto& texture = p.textures[m_tex_idx];
                    pc.atlas_texels = texture.texel_transform;
                    push();
                    p.push_descriptors(cmd, p.shared->pipeline_layout, texture.image.view,
                                       p.dummy.view,
                                       texture.normalized_sampler ? p.shared->sampler
                                                                  : p.shared->atlas_sampler);
                    vkCmdDrawIndexed(cmd, draw.index_count, 1, draw.first_index, 0, 0);
                }
            }
            vkCmdEndRendering(cmd);
            record_image_barrier(cmd, p.mask_target.handle, p.mask_layout,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            p.mask_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        if (!color_cleared)
        {
            record_image_barrier(cmd, p.color_target.handle, p.color_layout,
                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            p.color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            begin_area(p.color_target.view, target.width, target.height, char_clip, true, {},
                       false);
            color_cleared = true;
        }
        else
        {
            begin_area(p.color_target.view, target.width, target.height, char_clip, false, {},
                       true);
        }

        bind_geometry();
        current_pipeline = VK_NULL_HANDLE;
        pc.mask_write = 0;
        for (std::size_t cmd_idx = batch_start; cmd_idx < batch_end; ++cmd_idx)
        {
            const auto& command = p.commands[cmd_idx];
            if (!command.index_count)
                continue;
            if (command.mask.valid())
            {
                const int m_slot = p.command_mask_slots[cmd_idx];
                if (m_slot < 0)
                    continue;
                const auto& sm = p.scheduled_masks[static_cast<std::size_t>(m_slot)];
                set_scissor(sm.cmd_clip);
                pc.use_mask = sm.channel + 1;
            }
            else
            {
                set_scissor(char_clip);
                pc.use_mask = 0;
            }
            const auto tex_idx = p.command_textures[cmd_idx];
            if (tex_idx >= p.textures.size())
                throw std::runtime_error("prepared draw texture is unavailable");
            const auto& texture = p.textures[tex_idx];
            pc.atlas_texels = texture.texel_transform;
            p.push_descriptors(cmd, p.shared->pipeline_layout, texture.image.view,
                               command.mask.valid() ? p.mask_target.view : p.dummy.view,
                               texture.normalized_sampler ? p.shared->sampler
                                                          : p.shared->atlas_sampler);
            if (command.protection == ColorProtection::PreserveTranslucent)
            {
                bind_pipeline(p.shared->pipelines[kProtectionPass]);
                pc.protection_pass = 1;
                pc.premultiply = 0;
                push();
                vkCmdDrawIndexed(cmd, command.index_count, 1, command.first_index, 0, 0);
                pc.protection_pass = 0;
            }
            const auto pipe = command.blend == BlendMode::Multiply ? kMultiply : kStraightOver;
            pc.premultiply = command.blend == BlendMode::Multiply ? 1 : 0;
            bind_pipeline(p.shared->pipelines[pipe]);
            push();
            vkCmdDrawIndexed(cmd, command.index_count, 1, command.first_index, 0, 0);
        }
        vkCmdEndRendering(cmd);
        batch_start = batch_end;
    }

    if (!color_cleared)
    {
        record_image_barrier(cmd, p.color_target.handle, p.color_layout,
                             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        p.color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        begin_area(p.color_target.view, target.width, target.height, char_clip, true, {}, false);
        vkCmdEndRendering(cmd);
    }
    if (straight)
    {
        record_image_barrier(cmd, p.color_target.handle, p.color_layout,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        p.color_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const Clip blit_area = (contents == TargetContents::Clear) ? full : char_clip;
        begin_area(target.image_view, target.width, target.height, blit_area,
                   contents == TargetContents::Clear, view.clear, true);
        set_scissor(char_clip);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.shared->pipelines[kBlit]);
        p.push_descriptors(cmd, p.shared->blit_pipeline_layout, p.color_target.view, p.dummy.view,
                           p.shared->sampler);
        vkCmdPushConstants(cmd, p.shared->blit_pipeline_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(float), &view.alpha);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
    }
}

std::string Renderer::diagnostics() const
{
    return "Vulkan 1.4 | " + impl_->shared->device_name;
}

} // namespace nekomote::render_vk
