#include <nekomote/asset_io/image.hpp>

#include <bc7enc.h>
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
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace nekomote::asset_io
{
namespace
{
constexpr std::array<std::uint8_t, 8> kBc7ContainerMagic = {'N', 'K',  'B',  'C',
                                                            '7', 0x01, '\r', '\n'};
std::once_flag g_bc7enc_init_flag;

void ensure_bc7enc_initialized()
{
    std::call_once(g_bc7enc_init_flag, [] { bc7enc_compress_block_init(); });
}

void write_le32(std::uint8_t* p, std::uint32_t v) noexcept
{
    p[0] = static_cast<std::uint8_t>(v & 0xffu);
    p[1] = static_cast<std::uint8_t>((v >> 8u) & 0xffu);
    p[2] = static_cast<std::uint8_t>((v >> 16u) & 0xffu);
    p[3] = static_cast<std::uint8_t>((v >> 24u) & 0xffu);
}

std::FILE* open_bc7_wb(const std::filesystem::path& path)
{
#ifdef _WIN32
    return ::_wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

std::uint32_t crc32_span(std::uint32_t crc, const std::uint8_t* data, std::size_t size) noexcept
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

bool deflate_buffer(const std::uint8_t* src, std::size_t src_size,
                    std::vector<std::uint8_t>& out) noexcept
{
    z_stream zs{};
    if (deflateInit(&zs, 6) != Z_OK)
        return false;

    out.clear();
    out.resize(std::max<std::size_t>(1024u, src_size / 2u + 256u));

    std::size_t in_offset = 0;
    std::size_t out_offset = 0;
    int ret = Z_OK;
    while (ret == Z_OK)
    {
        if (zs.avail_in == 0 && in_offset < src_size)
        {
            const std::size_t chunk = std::min<std::size_t>(src_size - in_offset, 1u << 26u);
            zs.next_in = const_cast<Bytef*>(src + in_offset);
            zs.avail_in = static_cast<uInt>(chunk);
            in_offset += chunk;
        }
        if (out_offset == out.size())
            out.resize(out.size() + std::max<std::size_t>(65536u, out.size() / 2u));
        const std::size_t out_chunk = std::min<std::size_t>(out.size() - out_offset, 1u << 26u);
        zs.next_out = out.data() + out_offset;
        zs.avail_out = static_cast<uInt>(out_chunk);

        const int flush = (in_offset == src_size && zs.avail_in == 0) ? Z_FINISH : Z_NO_FLUSH;
        ret = deflate(&zs, flush);
        out_offset += out_chunk - static_cast<std::size_t>(zs.avail_out);
        if (ret != Z_OK && ret != Z_STREAM_END)
        {
            deflateEnd(&zs);
            return false;
        }
    }
    deflateEnd(&zs);
    out.resize(out_offset);
    return ret == Z_STREAM_END;
}

bool publish_file_atomic(const std::filesystem::path& temp_path,
                         const std::filesystem::path& destination) noexcept
{
#ifdef _WIN32
    return ::MoveFileExW(temp_path.c_str(), destination.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(temp_path, destination, ec);
    return !ec;
#endif
}

} // namespace

std::string encode_png_to_bc7(const std::filesystem::path& source,
                              const std::filesystem::path& destination, bool crop_atlas,
                              unsigned worker_threads)
{
    ensure_bc7enc_initialized();
    if (destination.empty())
        return "empty BC7 destination path";

    ImageResult src = crop_atlas ? load_cropped_png(source) : load_png(source);
    if (!src.ok)
        return src.error;

    const int orig_w = src.region.source_width > 0 ? src.region.source_width : src.image.width;
    const int orig_h = src.region.source_height > 0 ? src.region.source_height : src.image.height;
    const int raw_left = src.region.source_width > 0 ? src.region.left : 0;
    const int raw_top = src.region.source_height > 0 ? src.region.top : 0;

    // 计算整张原始图集空间的 8×8 非零 Alpha 占用位图（用于子网格空三角形剔除）。
    const AlphaOccupancyGrid alpha_grid =
        build_alpha_occupancy_grid(src.image, {orig_w, orig_h, raw_left, raw_top});
    if (!alpha_grid.valid())
        return source.string() + ": failed to build alpha occupancy grid";

    // 对齐裁剪框至 4×4 BC7 纹素块边界，保留线性过滤透明保护边与右/下边缘钳制行为。
    const int align_left = crop_atlas ? (raw_left & ~3) : 0;
    const int align_top = crop_atlas ? (raw_top & ~3) : 0;
    const int raw_right = raw_left + src.image.width;
    const int raw_bottom = raw_top + src.image.height;
    const int align_right = std::max(align_left + 4, (raw_right + 3) & ~3);
    const int align_bottom = std::max(align_top + 4, (raw_bottom + 3) & ~3);
    const int bc7_w = align_right - align_left;
    const int bc7_h = align_bottom - align_top;

    const int blocks_x = bc7_w / 4;
    const int blocks_y = bc7_h / 4;
    const std::size_t raw_bc7_bytes =
        static_cast<std::size_t>(blocks_x) * static_cast<std::size_t>(blocks_y) * 16u;
    const std::size_t grid_bytes = alpha_grid.bits.size();

    std::pmr::vector<std::uint8_t> payload(grid_bytes + raw_bc7_bytes,
                                           decoded_pixel_memory_resource());
    std::memcpy(payload.data(), alpha_grid.bits.data(), grid_bytes);
    std::uint8_t* bc7_dst = payload.data() + grid_bytes;

    // 针对直通 Alpha（Straight Alpha）图层与不透明图层分别配置最优 BC7 编码参数：
    // - 含半透明/透明纹素的块使用线性 RGBA 权重（保留 alpha=0 邻域的 RGB 过渡色，杜绝双线性采样黑边）并启用 Mode 5 + Mode 7 + Mode 6；
    // - 完全不透明块使用感知色差与 Mode 1（64 分区 2 子集）+ Mode 6，兼顾锐利赛璐璐线条与平滑肤色渐变。
    bc7enc_compress_block_params alpha_params{};
    bc7enc_compress_block_params_init(&alpha_params);
    bc7enc_compress_block_params_init_linear_weights(&alpha_params);
    alpha_params.m_weights[0] = 1;
    alpha_params.m_weights[1] = 1;
    alpha_params.m_weights[2] = 1;
    alpha_params.m_weights[3] = 2;
    alpha_params.m_uber_level = 1;
    alpha_params.m_use_mode5_for_alpha = BC7ENC_TRUE;
    alpha_params.m_use_mode7_for_alpha = BC7ENC_TRUE;
    alpha_params.m_try_least_squares = BC7ENC_TRUE;

    bc7enc_compress_block_params opaque_params{};
    bc7enc_compress_block_params_init(&opaque_params);
    opaque_params.m_uber_level = 1;
    opaque_params.m_max_partitions_mode = BC7ENC_MAX_PARTITIONS1;
    opaque_params.m_try_least_squares = BC7ENC_TRUE;
    opaque_params.m_mode_partition_estimation_filterbank = BC7ENC_TRUE;

    const unsigned hw_threads = std::max(1u, std::thread::hardware_concurrency());
    const unsigned num_threads =
        std::min<unsigned>(worker_threads > 0 ? worker_threads : hw_threads,
                           static_cast<unsigned>(std::max(1, blocks_y)));

    std::atomic<int> next_row{0};
    const auto encode_worker = [&]()
    {
        std::array<std::uint8_t, 64> block_rgba{};
        for (;;)
        {
            const int by = next_row.fetch_add(1, std::memory_order_relaxed);
            if (by >= blocks_y)
                break;

            for (int bx = 0; bx < blocks_x; ++bx)
            {
                bool all_zero = true;
                bool any_translucent = false;
                for (int ty = 0; ty < 4; ++ty)
                {
                    const int atlas_y = align_top + by * 4 + ty;
                    for (int tx = 0; tx < 4; ++tx)
                    {
                        const int atlas_x = align_left + bx * 4 + tx;
                        std::uint8_t* px =
                            block_rgba.data() + static_cast<std::size_t>(ty * 4 + tx) * 4u;

                        int sx = atlas_x - raw_left;
                        int sy = atlas_y - raw_top;
                        if (!crop_atlas)
                        {
                            // 全幅背景图在右/下补齐至 4 的倍数时重复最外侧边缘纹素，精确等价于 CLAMP_TO_EDGE。
                            sx = std::clamp(sx, 0, src.image.width - 1);
                            sy = std::clamp(sy, 0, src.image.height - 1);
                        }

                        if (sx >= 0 && sx < src.image.width && sy >= 0 && sy < src.image.height)
                        {
                            const std::uint8_t* src_px =
                                src.image.pixels.data() +
                                (static_cast<std::size_t>(sy) *
                                     static_cast<std::size_t>(src.image.width) +
                                 static_cast<std::size_t>(sx)) *
                                    4u;
                            std::memcpy(px, src_px, 4u);
                        }
                        else
                        {
                            px[0] = px[1] = px[2] = px[3] = 0u;
                        }

                        if ((px[0] | px[1] | px[2] | px[3]) != 0u)
                            all_zero = false;
                        if (px[3] < 255u)
                            any_translucent = true;
                    }
                }

                std::uint8_t* out_block =
                    bc7_dst + (static_cast<std::size_t>(by) * static_cast<std::size_t>(blocks_x) +
                               static_cast<std::size_t>(bx)) *
                                  16u;
                if (all_zero)
                {
                    // 全零块使用 Mode 6 零端点零索引，硬件解压严格输出精确 (0, 0, 0, 0)。
                    std::memset(out_block, 0, 16u);
                    out_block[0] = 0x40u;
                }
                else
                {
                    bc7enc_compress_block(out_block, block_rgba.data(),
                                          any_translucent ? &alpha_params : &opaque_params);
                }
            }
        }
    };

    if (num_threads <= 1)
    {
        encode_worker();
    }
    else
    {
        std::vector<std::thread> pool;
        pool.reserve(num_threads);
        for (unsigned t = 0; t < num_threads; ++t)
            pool.emplace_back(encode_worker);
        for (auto& th : pool)
            th.join();
    }

    // 释放源 RGBA8 像素页，随后压缩负载并写入临时文件校验。
    src.image = {};

    const std::uint32_t crc =
        crc32_span(static_cast<std::uint32_t>(::crc32(0L, Z_NULL, 0)), payload.data(),
                   payload.size());
    std::vector<std::uint8_t> compressed;
    if (!deflate_buffer(payload.data(), payload.size(), compressed))
        return source.string() + ": failed to deflate BC7 payload";
    payload = std::pmr::vector<std::uint8_t>(decoded_pixel_memory_resource());

    std::error_code dir_ec;
    if (!destination.parent_path().empty())
        std::filesystem::create_directories(destination.parent_path(), dir_ec);

    static std::atomic<std::uint64_t> tmp_seq{0};
    const auto stamp =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path temp_path =
        destination.string() + ".tmp-" + std::to_string(stamp) + "-" +
        std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed));

    std::array<std::uint8_t, 52> hdr{};
    std::memcpy(hdr.data(), kBc7ContainerMagic.data(), kBc7ContainerMagic.size());
    write_le32(hdr.data() + 8, static_cast<std::uint32_t>(orig_w));
    write_le32(hdr.data() + 12, static_cast<std::uint32_t>(orig_h));
    write_le32(hdr.data() + 16, static_cast<std::uint32_t>(align_left));
    write_le32(hdr.data() + 20, static_cast<std::uint32_t>(align_top));
    write_le32(hdr.data() + 24, static_cast<std::uint32_t>(bc7_w));
    write_le32(hdr.data() + 28, static_cast<std::uint32_t>(bc7_h));
    write_le32(hdr.data() + 32, static_cast<std::uint32_t>(alpha_grid.cols));
    write_le32(hdr.data() + 36, static_cast<std::uint32_t>(alpha_grid.rows));
    write_le32(hdr.data() + 40, static_cast<std::uint32_t>(raw_bc7_bytes));
    write_le32(hdr.data() + 44, static_cast<std::uint32_t>(compressed.size()));
    write_le32(hdr.data() + 48, crc);

    {
        std::FILE* wf = open_bc7_wb(temp_path);
        if (!wf)
            return temp_path.string() + ": cannot open temporary BC7 output";
        const bool ok_hdr = std::fwrite(hdr.data(), 1, hdr.size(), wf) == hdr.size();
        const bool ok_body =
            std::fwrite(compressed.data(), 1, compressed.size(), wf) == compressed.size();
        const bool ok_flush = std::fflush(wf) == 0;
        std::fclose(wf);
        if (!ok_hdr || !ok_body || !ok_flush)
        {
            std::error_code rm_ec;
            std::filesystem::remove(temp_path, rm_ec);
            return temp_path.string() + ": failed writing BC7 output";
        }
    }

    // 原子发布前完整重读并验证 CRC32 与头元数据。
    const Bc7Result verify = load_bc7(temp_path);
    if (!verify.ok || verify.image.width != bc7_w || verify.image.height != bc7_h)
    {
        std::error_code rm_ec;
        std::filesystem::remove(temp_path, rm_ec);
        return verify.ok ? (temp_path.string() + ": BC7 roundtrip dimension mismatch")
                         : verify.error;
    }

    if (!publish_file_atomic(temp_path, destination))
    {
        std::error_code rm_ec;
        std::filesystem::remove(temp_path, rm_ec);
        return destination.string() + ": cannot publish BC7 file";
    }
    return {};
}

} // namespace nekomote::asset_io
