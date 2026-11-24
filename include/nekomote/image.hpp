#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace nekomote
{
// Borrows RGBA bytes for the duration of a synchronous upload/export call.
struct ImageViewRgba8
{
    int width{0}, height{0};
    std::span<const std::uint8_t> pixels;
};
// Row-major, top-left origin, RGBA8 straight alpha, encoded colour values.
struct ImageRgba8
{
    int width{0}, height{0};
    std::vector<std::uint8_t> pixels;
    operator ImageViewRgba8() const noexcept
    {
        return {width, height, pixels};
    }
};

// 借用 4×4 块对齐的 BC7 (VK_FORMAT_BC7_UNORM_BLOCK) 压缩字节视图（每块 16 字节，合计 1 byte/px）。
struct Bc7ImageView
{
    int width{0}, height{0};
    std::span<const std::uint8_t> blocks;
};

// 8×8 纹素粒度的非零 Alpha 占用位图，用于在网格拓扑生成阶段零误差剔除全透明子格三角形。
struct AlphaOccupancyGrid
{
    static constexpr int kCellSize = 8;
    int source_width{0}, source_height{0};
    int cols{0}, rows{0};
    std::vector<std::uint8_t> bits{};

    [[nodiscard]] bool valid() const noexcept
    {
        if (source_width <= 0 || source_height <= 0 || cols <= 0 || rows <= 0)
            return false;
        const std::size_t needed = (static_cast<std::size_t>(cols) *
                                        static_cast<std::size_t>(rows) +
                                    7u) /
                                   8u;
        return bits.size() == needed;
    }

    [[nodiscard]] bool cell_occupied(int cx, int cy) const noexcept
    {
        if (cx < 0 || cy < 0 || cx >= cols || cy >= rows)
            return false;
        const std::size_t idx =
            static_cast<std::size_t>(cy) * static_cast<std::size_t>(cols) +
            static_cast<std::size_t>(cx);
        return (bits[idx >> 3u] & static_cast<std::uint8_t>(1u << (idx & 7u))) != 0u;
    }

    // 检查原始图集纹素区间 [min_x, max_x] × [min_y, max_y]（外扩 1px 双线性采样边界）是否包含任何 alpha != 0 的纹素。
    [[nodiscard]] bool any_alpha_in_texel_rect(float min_x, float min_y, float max_x,
                                               float max_y) const noexcept
    {
        if (!valid())
            return true;
        if (!(min_x <= max_x && min_y <= max_y))
            return true;
        const int x0 =
            std::clamp(static_cast<int>(std::floor(min_x - 1.5f)), 0, source_width - 1);
        const int y0 =
            std::clamp(static_cast<int>(std::floor(min_y - 1.5f)), 0, source_height - 1);
        const int x1 = std::clamp(static_cast<int>(std::ceil(max_x + 1.5f)), 1, source_width);
        const int y1 = std::clamp(static_cast<int>(std::ceil(max_y + 1.5f)), 1, source_height);
        const int cx0 = x0 / kCellSize;
        const int cy0 = y0 / kCellSize;
        const int cx1 = std::min(cols - 1, (x1 - 1) / kCellSize);
        const int cy1 = std::min(rows - 1, (y1 - 1) / kCellSize);
        for (int cy = cy0; cy <= cy1; ++cy)
            for (int cx = cx0; cx <= cx1; ++cx)
                if (cell_occupied(cx, cy))
                    return true;
        return false;
    }
};

// Uploaded image is a rectangle of the original atlas. RenderFrame UVs remain
// in that original atlas space. Zero dimensions mean an uncropped image.
// Cropping must retain a zero RGBA texel around discarded edges for GL_LINEAR
// / Vulkan linear filtering with CLAMP_TO_EDGE (no mipmaps or anisotropy).
struct TextureRegion
{
    int source_width{0}, source_height{0}, left{0}, top{0};

    bool valid_for(int width, int height) const noexcept
    {
        if (source_width == 0 && source_height == 0)
            return left == 0 && top == 0;
        return source_width > 0 && source_width <= 32768 && source_height > 0 &&
               source_height <= 32768 && width > 0 && height > 0 && left >= 0 && top >= 0 &&
               width <= source_width && height <= source_height && left <= source_width - width &&
               top <= source_height - height;
    }

    bool valid_for_bc7(int width, int height) const noexcept
    {
        if (width <= 0 || height <= 0 || (width % 4) != 0 || (height % 4) != 0)
            return false;
        if (source_width == 0 && source_height == 0)
            return left == 0 && top == 0;
        const int padded_src_w = (source_width + 3) & ~3;
        const int padded_src_h = (source_height + 3) & ~3;
        return source_width > 0 && source_width <= 32768 && source_height > 0 &&
               source_height <= 32768 && left >= 0 && top >= 0 && width <= padded_src_w &&
               height <= padded_src_h && left <= padded_src_w - width &&
               top <= padded_src_h - height;
    }

    // Original normalized UV -> uploaded texel coordinates. Pixel-space
    // sampling avoids crop-size-dependent normalized coordinate rounding.
    // Call only after image dimensions and valid_for() have been checked.
    std::array<float, 4> texel_transform(int width, int height) const noexcept
    {
        if (source_width == 0 && source_height == 0)
            return {static_cast<float>(width), static_cast<float>(height), 0, 0};
        return {static_cast<float>(source_width), static_cast<float>(source_height),
                -static_cast<float>(left), -static_cast<float>(top)};
    }

    // 供硬件压缩纹理（BC7 规范要求归一化采样器坐标）将原始图集 UV 直接映射至裁剪后 BC7 纹理的 [0, 1] 区间。
    std::array<float, 4> normalized_transform(int width, int height) const noexcept
    {
        const float inv_w = 1.0f / static_cast<float>(width);
        const float inv_h = 1.0f / static_cast<float>(height);
        if (source_width == 0 && source_height == 0)
            return {1.0f, 1.0f, 0.0f, 0.0f};
        return {static_cast<float>(source_width) * inv_w,
                static_cast<float>(source_height) * inv_h,
                -static_cast<float>(left) * inv_w, -static_cast<float>(top) * inv_h};
    }
};
} // namespace nekomote
