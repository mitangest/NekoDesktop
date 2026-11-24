#pragma once

#include <nekomote/image.hpp>

#include <cstdint>
#include <filesystem>
#include <memory_resource>
#include <string>
#include <vector>

namespace nekomote::asset_io
{
// 返回直接向操作系统申请/归还页内存的无状态 PMR 分配器，确保临时贴图字节上传显存后立即归还物理页。
std::pmr::memory_resource* decoded_pixel_memory_resource() noexcept;

// Owns decoded PNG bytes. Allocation/release belongs to asset_io; large
// temporary pixels must return to the OS after upload rather than remain in
// malloc arenas. Move this owner between loader and graphics threads; views
// borrow it only while it remains alive. No graphics objects are owned here.
struct DecodedImageRgba8
{
    DecodedImageRgba8();
    DecodedImageRgba8(DecodedImageRgba8&&) noexcept = default;
    DecodedImageRgba8& operator=(DecodedImageRgba8&&) noexcept = default;
    DecodedImageRgba8(const DecodedImageRgba8&) = delete;
    DecodedImageRgba8& operator=(const DecodedImageRgba8&) = delete;
    int width{0}, height{0};
    std::pmr::vector<std::uint8_t> pixels;
    operator ImageViewRgba8() const noexcept
    {
        return {width, height, pixels};
    }
};

// 拥有从 .bc7 容器解压出的硬件块压缩字节流；采用相同的操作系统页级 PMR 回收机制。
struct DecodedBc7Image
{
    DecodedBc7Image();
    DecodedBc7Image(DecodedBc7Image&&) noexcept = default;
    DecodedBc7Image& operator=(DecodedBc7Image&&) noexcept = default;
    DecodedBc7Image(const DecodedBc7Image&) = delete;
    DecodedBc7Image& operator=(const DecodedBc7Image&) = delete;
    int width{0}, height{0};
    std::pmr::vector<std::uint8_t> blocks;
    operator Bc7ImageView() const noexcept
    {
        return {width, height, blocks};
    }
};

struct ImageResult
{
    DecodedImageRgba8 image;
    TextureRegion region;
    std::string error;
    bool ok{false};
};

struct Bc7Result
{
    DecodedBc7Image image;
    TextureRegion region;
    AlphaOccupancyGrid alpha_grid;
    std::string error;
    bool ok{false};
};

// 统一运行时纹理加载结果：优先加载同名或显式 .bc7 硬件块压缩纹理，无缝兼容 .png。
struct TextureAssetResult
{
    bool is_bc7{false};
    DecodedBc7Image bc7;
    DecodedImageRgba8 rgba;
    TextureRegion region;
    AlphaOccupancyGrid alpha_grid;
    std::string error;
    bool ok{false};
};

AlphaOccupancyGrid build_alpha_occupancy_grid(ImageViewRgba8 image, TextureRegion region = {});

ImageResult load_png(const std::filesystem::path& path);
// Model atlases only: exact nonzero-RGBA bounds plus one filtering texel.
// Preserves transparent RGB, original UV space and source files. Noninterlaced
// PNGs use two streaming passes, retaining only the crop and one decoded row.
ImageResult load_cropped_png(const std::filesystem::path& path);

Bc7Result load_bc7(const std::filesystem::path& path);
DecodedImageRgba8 decode_bc7_to_rgba8(Bc7ImageView bc7);

// 自动解析模型图集（若请求 textures/0.png 且存在 textures/0.bc7 则直通加载 BC7）与静态/动态背景纹理。
TextureAssetResult load_model_texture(const std::filesystem::path& path);
TextureAssetResult load_background_texture(const std::filesystem::path& path);

// Diagnostic/export only. Returns an empty error string on success.
std::string write_png(const std::filesystem::path& path, ImageViewRgba8 image);
// Offline import/migration only. Losslessly re-encodes the source PNG with
// per-row greedy filter selection and zlib level 9, dropping every non-pixel
// chunk. Accepts 8-bit RGB/RGBA, interlaced or not; the output is always
// non-interlaced. Decodes the result and compares every pixel byte before
// publishing. Returns an empty error string on success.
std::string recompress_png(const std::filesystem::path& source,
                           const std::filesystem::path& destination);
// Offline import/migration only. Strips metadata chunks (iTXt/tEXt/zTXt/iCCP/
// gAMA/sRGB/pHYs and similar); IHDR/PLTE/tRNS/IDAT/IEND bytes are copied
// verbatim, so pixel data is untouched. Validates chunk CRCs and re-reads the
// output before publishing. Returns an empty error string on success.
std::string strip_png_metadata(const std::filesystem::path& source,
                               const std::filesystem::path& destination);

// 离线工具专用（位于 nekomote_importer）：将 PNG 离线编码为带 4×4 对齐裁剪、Alpha 占用网格与 CRC32 校验的 .bc7 容器。
std::string encode_png_to_bc7(const std::filesystem::path& source,
                              const std::filesystem::path& destination, bool crop_atlas,
                              unsigned worker_threads = 0);
} // namespace nekomote::asset_io
