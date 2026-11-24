#include <nekomote/asset_io/image.hpp>

#include <bc7decomp.h>
#include <zlib.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>

namespace nekomote::asset_io
{
namespace
{
constexpr std::array<std::uint8_t, 8> kBc7ContainerMagic = {'N', 'K',  'B',  'C',
                                                            '7', 0x01, '\r', '\n'};
constexpr std::size_t kBc7HeaderSize = 52;

std::FILE* open_bc7_rb(const std::filesystem::path& path)
{
#ifdef _WIN32
    return ::_wfopen(path.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

std::uint32_t read_le32(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) | (static_cast<std::uint32_t>(p[3]) << 24u);
}

bool has_bc7_extension(const std::filesystem::path& path)
{
    const std::string ext = path.extension().string();
    return ext == ".bc7" || ext == ".BC7";
}

bool inflate_exact(const std::uint8_t* compressed, std::size_t compressed_size, std::uint8_t* dst,
                   std::size_t dst_size) noexcept
{
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK)
        return false;

    std::size_t in_offset = 0;
    std::size_t out_offset = 0;
    int ret = Z_OK;
    while (ret == Z_OK)
    {
        if (zs.avail_in == 0 && in_offset < compressed_size)
        {
            const std::size_t chunk = std::min<std::size_t>(compressed_size - in_offset, 1u << 26u);
            zs.next_in = const_cast<Bytef*>(compressed + in_offset);
            zs.avail_in = static_cast<uInt>(chunk);
            in_offset += chunk;
        }
        if (zs.avail_out == 0 && out_offset < dst_size)
        {
            const std::size_t chunk = std::min<std::size_t>(dst_size - out_offset, 1u << 26u);
            zs.next_out = dst + out_offset;
            zs.avail_out = static_cast<uInt>(chunk);
            out_offset += chunk;
        }
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END)
        {
            inflateEnd(&zs);
            return false;
        }
        if (ret == Z_OK && zs.avail_in == 0 && in_offset == compressed_size && zs.avail_out > 0)
        {
            inflateEnd(&zs);
            return false;
        }
    }
    const std::size_t produced = out_offset - static_cast<std::size_t>(zs.avail_out);
    const bool consumed_all = (in_offset == compressed_size && zs.avail_in == 0);
    inflateEnd(&zs);
    return ret == Z_STREAM_END && produced == dst_size && consumed_all;
}

std::uint32_t compute_crc32_span(std::uint32_t crc, const std::uint8_t* data,
                                 std::size_t size) noexcept
{
    std::size_t offset = 0;
    while (offset < size)
    {
        const std::size_t chunk = std::min<std::size_t>(size - offset, 1u << 26u);
        crc = static_cast<std::uint32_t>(
            ::crc32(crc, reinterpret_cast<const Bytef*>(data + offset), static_cast<uInt>(chunk)));
        offset += chunk;
    }
    return crc;
}
} // namespace

DecodedBc7Image::DecodedBc7Image() : blocks(decoded_pixel_memory_resource())
{
}

AlphaOccupancyGrid build_alpha_occupancy_grid(ImageViewRgba8 image, TextureRegion region)
{
    AlphaOccupancyGrid grid;
    if (image.width <= 0 || image.height <= 0 ||
        image.pixels.size() !=
            static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4u)
        return grid;

    const int src_w = region.source_width > 0 ? region.source_width : image.width;
    const int src_h = region.source_height > 0 ? region.source_height : image.height;
    const int off_x = region.source_width > 0 ? region.left : 0;
    const int off_y = region.source_height > 0 ? region.top : 0;
    if (src_w <= 0 || src_h <= 0 || src_w > 32768 || src_h > 32768)
        return grid;

    grid.source_width = src_w;
    grid.source_height = src_h;
    grid.cols = (src_w + AlphaOccupancyGrid::kCellSize - 1) / AlphaOccupancyGrid::kCellSize;
    grid.rows = (src_h + AlphaOccupancyGrid::kCellSize - 1) / AlphaOccupancyGrid::kCellSize;
    const std::size_t total_cells =
        static_cast<std::size_t>(grid.cols) * static_cast<std::size_t>(grid.rows);
    grid.bits.assign((total_cells + 7u) / 8u, 0u);

    for (int y = 0; y < image.height; ++y)
    {
        const int sy = y + off_y;
        if (sy < 0 || sy >= src_h)
            continue;
        const int cy = sy / AlphaOccupancyGrid::kCellSize;
        const std::uint8_t* row =
            image.pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) * 4u;
        for (int x = 0; x < image.width; ++x)
        {
            if (row[static_cast<std::size_t>(x) * 4u + 3u] == 0u)
                continue;
            const int sx = x + off_x;
            if (sx < 0 || sx >= src_w)
                continue;
            const int cx = sx / AlphaOccupancyGrid::kCellSize;
            const std::size_t cell_idx =
                static_cast<std::size_t>(cy) * static_cast<std::size_t>(grid.cols) +
                static_cast<std::size_t>(cx);
            grid.bits[cell_idx >> 3u] |= static_cast<std::uint8_t>(1u << (cell_idx & 7u));
        }
    }
    return grid;
}

Bc7Result load_bc7(const std::filesystem::path& path)
{
    Bc7Result out;
    std::FILE* f = open_bc7_rb(path);
    if (!f)
    {
        out.error = path.string() + ": cannot open BC7 texture";
        return out;
    }

    std::array<std::uint8_t, kBc7HeaderSize> hdr{};
    if (std::fread(hdr.data(), 1, hdr.size(), f) != hdr.size())
    {
        std::fclose(f);
        out.error = path.string() + ": truncated BC7 header";
        return out;
    }

    if (!std::equal(kBc7ContainerMagic.begin(), kBc7ContainerMagic.end(), hdr.begin()))
    {
        std::fclose(f);
        out.error = path.string() + ": invalid BC7 container magic";
        return out;
    }

    const std::uint32_t src_w = read_le32(hdr.data() + 8);
    const std::uint32_t src_h = read_le32(hdr.data() + 12);
    const std::uint32_t crop_left = read_le32(hdr.data() + 16);
    const std::uint32_t crop_top = read_le32(hdr.data() + 20);
    const std::uint32_t crop_w = read_le32(hdr.data() + 24);
    const std::uint32_t crop_h = read_le32(hdr.data() + 28);
    const std::uint32_t grid_cols = read_le32(hdr.data() + 32);
    const std::uint32_t grid_rows = read_le32(hdr.data() + 36);
    const std::uint32_t raw_bc7_bytes = read_le32(hdr.data() + 40);
    const std::uint32_t compressed_bytes = read_le32(hdr.data() + 44);
    const std::uint32_t expected_crc = read_le32(hdr.data() + 48);

    if (src_w == 0 || src_h == 0 || src_w > 32768u || src_h > 32768u || crop_w == 0 ||
        crop_h == 0 || (crop_w % 4u) != 0u || (crop_h % 4u) != 0u || compressed_bytes == 0 ||
        compressed_bytes > (256u * 1024u * 1024u))
    {
        std::fclose(f);
        out.error = path.string() + ": invalid BC7 header dimensions";
        return out;
    }

    const std::uint64_t expected_bc7 =
        static_cast<std::uint64_t>(crop_w / 4u) * static_cast<std::uint64_t>(crop_h / 4u) * 16ull;
    const std::uint32_t expected_cols =
        (src_w + static_cast<std::uint32_t>(AlphaOccupancyGrid::kCellSize) - 1u) /
        static_cast<std::uint32_t>(AlphaOccupancyGrid::kCellSize);
    const std::uint32_t expected_rows =
        (src_h + static_cast<std::uint32_t>(AlphaOccupancyGrid::kCellSize) - 1u) /
        static_cast<std::uint32_t>(AlphaOccupancyGrid::kCellSize);
    if (expected_bc7 != raw_bc7_bytes ||
        (grid_cols != 0u && grid_cols != expected_cols) ||
        (grid_rows != 0u && grid_rows != expected_rows))
    {
        std::fclose(f);
        out.error = path.string() + ": corrupt BC7 block or occupancy grid size";
        return out;
    }

    TextureRegion region{static_cast<int>(src_w), static_cast<int>(src_h),
                         static_cast<int>(crop_left), static_cast<int>(crop_top)};
    if (!region.valid_for_bc7(static_cast<int>(crop_w), static_cast<int>(crop_h)))
    {
        std::fclose(f);
        out.error = path.string() + ": invalid BC7 crop region";
        return out;
    }

    std::pmr::vector<std::uint8_t> comp_buf(compressed_bytes, decoded_pixel_memory_resource());
    if (std::fread(comp_buf.data(), 1, compressed_bytes, f) != compressed_bytes ||
        std::fgetc(f) != EOF)
    {
        std::fclose(f);
        out.error = path.string() + ": truncated or trailing BC7 payload";
        return out;
    }
    std::fclose(f);

    const std::size_t grid_bytes =
        (grid_cols > 0u && grid_rows > 0u)
            ? ((static_cast<std::size_t>(grid_cols) * static_cast<std::size_t>(grid_rows) + 7u) /
               8u)
            : 0u;
    const std::size_t total_uncompressed = grid_bytes + static_cast<std::size_t>(raw_bc7_bytes);
    std::pmr::vector<std::uint8_t> payload(total_uncompressed, decoded_pixel_memory_resource());
    if (!inflate_exact(comp_buf.data(), comp_buf.size(), payload.data(), payload.size()))
    {
        out.error = path.string() + ": failed to decompress BC7 payload";
        return out;
    }
    comp_buf = std::pmr::vector<std::uint8_t>(decoded_pixel_memory_resource());

    const std::uint32_t actual_crc =
        compute_crc32_span(static_cast<std::uint32_t>(::crc32(0L, Z_NULL, 0)), payload.data(),
                           payload.size());
    if (actual_crc != expected_crc)
    {
        out.error = path.string() + ": BC7 CRC32 checksum mismatch";
        return out;
    }

    if (grid_bytes > 0u)
    {
        out.alpha_grid.source_width = static_cast<int>(src_w);
        out.alpha_grid.source_height = static_cast<int>(src_h);
        out.alpha_grid.cols = static_cast<int>(grid_cols);
        out.alpha_grid.rows = static_cast<int>(grid_rows);
        out.alpha_grid.bits.assign(payload.begin(),
                                   payload.begin() + static_cast<std::ptrdiff_t>(grid_bytes));
    }

    out.image.width = static_cast<int>(crop_w);
    out.image.height = static_cast<int>(crop_h);
    out.image.blocks.resize(raw_bc7_bytes);
    std::memcpy(out.image.blocks.data(), payload.data() + grid_bytes, raw_bc7_bytes);
    if (src_w == crop_w && src_h == crop_h && crop_left == 0u && crop_top == 0u)
        out.region = {static_cast<int>(src_w), static_cast<int>(src_h), 0, 0};
    else
        out.region = region;
    out.ok = true;
    return out;
}

DecodedImageRgba8 decode_bc7_to_rgba8(Bc7ImageView bc7)
{
    DecodedImageRgba8 out;
    if (bc7.width <= 0 || bc7.height <= 0 || (bc7.width % 4) != 0 || (bc7.height % 4) != 0)
        return out;
    const int bx_count = bc7.width / 4;
    const int by_count = bc7.height / 4;
    const std::size_t expected_bytes =
        static_cast<std::size_t>(bx_count) * static_cast<std::size_t>(by_count) * 16u;
    if (bc7.blocks.size() != expected_bytes)
        return out;

    out.width = bc7.width;
    out.height = bc7.height;
    out.pixels.resize(static_cast<std::size_t>(bc7.width) * static_cast<std::size_t>(bc7.height) *
                      4u);
    std::array<bc7decomp::color_rgba, 16> tile{};
    for (int by = 0; by < by_count; ++by)
    {
        for (int bx = 0; bx < bx_count; ++bx)
        {
            const std::size_t block_offset =
                (static_cast<std::size_t>(by) * static_cast<std::size_t>(bx_count) +
                 static_cast<std::size_t>(bx)) *
                16u;
            bc7decomp::unpack_bc7(bc7.blocks.data() + block_offset, tile.data());
            for (int ty = 0; ty < 4; ++ty)
            {
                std::uint8_t* dst_row =
                    out.pixels.data() +
                    (static_cast<std::size_t>(by * 4 + ty) * static_cast<std::size_t>(bc7.width) +
                     static_cast<std::size_t>(bx * 4)) *
                        4u;
                std::memcpy(dst_row, &tile[static_cast<std::size_t>(ty) * 4u], 16u);
            }
        }
    }
    return out;
}

TextureAssetResult load_model_texture(const std::filesystem::path& path)
{
    TextureAssetResult res;
    std::filesystem::path bc7_candidate = path;
    if (!has_bc7_extension(bc7_candidate))
        bc7_candidate.replace_extension(".bc7");

    std::error_code ec;
    if (has_bc7_extension(path) || std::filesystem::exists(bc7_candidate, ec))
    {
        auto b = load_bc7(has_bc7_extension(path) ? path : bc7_candidate);
        if (!b.ok)
        {
            res.error = std::move(b.error);
            return res;
        }
        res.is_bc7 = true;
        res.bc7 = std::move(b.image);
        res.region = b.region;
        res.alpha_grid = std::move(b.alpha_grid);
        res.ok = true;
        return res;
    }

    auto png = load_cropped_png(path);
    if (!png.ok)
    {
        res.error = std::move(png.error);
        return res;
    }
    res.is_bc7 = false;
    res.alpha_grid = build_alpha_occupancy_grid(png.image, png.region);
    res.rgba = std::move(png.image);
    res.region = png.region;
    res.ok = true;
    return res;
}

TextureAssetResult load_background_texture(const std::filesystem::path& path)
{
    TextureAssetResult res;
    std::filesystem::path bc7_candidate = path;
    if (!has_bc7_extension(bc7_candidate))
        bc7_candidate.replace_extension(".bc7");

    std::error_code ec;
    if (has_bc7_extension(path) || std::filesystem::exists(bc7_candidate, ec))
    {
        auto b = load_bc7(has_bc7_extension(path) ? path : bc7_candidate);
        if (!b.ok)
        {
            res.error = std::move(b.error);
            return res;
        }
        res.is_bc7 = true;
        res.bc7 = std::move(b.image);
        res.region = b.region;
        res.alpha_grid = std::move(b.alpha_grid);
        res.ok = true;
        return res;
    }

    auto png = load_png(path);
    if (!png.ok)
    {
        res.error = std::move(png.error);
        return res;
    }
    res.is_bc7 = false;
    res.region = {png.image.width, png.image.height, 0, 0};
    res.rgba = std::move(png.image);
    res.ok = true;
    return res;
}

} // namespace nekomote::asset_io
