#pragma once

#include <nekomote/image.hpp>
#include <nekomote/render_frame.hpp>

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace nekomote::render_vk
{

// Vulkan device context created and owned by the host. The renderer does not
// create or destroy instance/device; it only records commands and manages GPU
// resources on the provided device. Targets Vulkan 1.4 core (dynamic rendering,
// push descriptors, synchronization2).
struct DeviceContext
{
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue graphics_queue{VK_NULL_HANDLE};
    std::uint32_t graphics_queue_family{0};
    VkFormat color_format{VK_FORMAT_R8G8B8A8_UNORM};
};

// Host owns a single in-flight submission. Before prepare/resource mutation it
// waits for the preceding submission. render only records into commands; it
// never submits or owns presentation synchronization. The target is already in
// COLOR_ATTACHMENT_OPTIMAL; dynamic rendering LOAD/STORE passes are recorded directly
// on image_view. Storage follows GL-compatible lower-left logical row order to preserve
// raster rounding. The host flips rows once at presentation/diagnostic capture.
// All renderer resources must be destroyed before the host device.
struct Target
{
    VkCommandBuffer commands{VK_NULL_HANDLE};
    VkImageView image_view{VK_NULL_HANDLE};
    int width{0}, height{0};
};

struct View
{
    float origin_x{0}, origin_y{0}, scale{1};
    std::array<float, 4> clear{0, 0, 0, 0};
    float alpha{1};
    bool flip_x{false};
};

enum class TargetContents
{
    Clear,
    Preserve
};

struct Capacity
{
    std::size_t vertices{0}, indices{0}, commands{0}, textures{0};
    std::size_t mask_commands{0}, masks{0};
};

// 屏幕左上角为原点、Y 轴向下的物理像素整数包围盒（半开区间 [left, right) × [top, bottom)）。
struct ScreenRect
{
    int left{0}, top{0}, right{0}, bottom{0};
    [[nodiscard]] constexpr bool empty() const noexcept
    {
        return right <= left || bottom <= top;
    }
    [[nodiscard]] constexpr int width() const noexcept
    {
        return right > left ? right - left : 0;
    }
    [[nodiscard]] constexpr int height() const noexcept
    {
        return bottom > top ? bottom - top : 0;
    }
};

class Renderer
{
  public:
    explicit Renderer(const DeviceContext& ctx);
    ~Renderer();
    Renderer(Renderer&&) noexcept;
    Renderer& operator=(Renderer&&) noexcept;
    // Creates an empty renderer sharing only this context/device's programs and
    // fixed pipeline state. Textures, geometry, descriptors and intermediates
    // remain independent. All peers use the same serial graphics thread and
    // completion contract; the source may die first. The final peer must be
    // destroyed before its context/device. No global or cross-context cache.
    Renderer create_peer() const;
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void reserve(Capacity capacity);
    void begin_upload_batch();
    void end_upload_batch();
    void abort_upload_batch() noexcept;
    [[nodiscard]] bool supports_bc7() const noexcept;
    void upload_texture(TextureId id, ImageViewRgba8 image, TextureRegion region = {});
    void upload_bc7_texture(TextureId id, Bc7ImageView image, TextureRegion region = {});
    void prepare(RenderFrame frame);
    // Explicit resource-retirement boundary after a successful prepare, before
    // render. Keeps textures referenced by normal or mask commands in that
    // prepared frame; releases every other uploaded texture without reuploading
    // retained pixels. Uses the same context/thread and host-completion contract
    // as prepare. No per-frame allocation; returns the number released.
    std::size_t release_unused_textures();
    void resize_output(int width, int height);
    [[nodiscard]] ScreenRect prepared_screen_bounds(int width, int height,
                                                    const View& view) const noexcept;
    void render(Target target, const View& view, TargetContents contents = TargetContents::Clear);
    std::string diagnostics() const;

  private:
    struct Impl;
    explicit Renderer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace nekomote::render_vk
