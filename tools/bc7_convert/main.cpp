#include <nekomote/asset_io/image.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct Task
{
    fs::path source_png;
    fs::path dest_bc7;
    bool crop_atlas{false};
};

bool is_png_file(const fs::path& p)
{
    const std::string ext = p.extension().string();
    return ext == ".png" || ext == ".PNG";
}

bool update_dynamic_bg_configs(const fs::path& backgrounds_dir)
{
    if (!fs::exists(backgrounds_dir))
        return true;
    for (const auto& entry : fs::recursive_directory_iterator(backgrounds_dir))
    {
        if (!entry.is_regular_file() || entry.path().filename() != "config.json")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        if (!in)
            return false;
        Json j;
        try
        {
            in >> j;
        }
        catch (...)
        {
            return false;
        }
        in.close();
        if (!j.is_object() || !j.contains("phases") || !j["phases"].is_array())
            continue;

        bool changed = false;
        for (auto& phase : j["phases"])
        {
            if (!phase.is_object() || !phase.contains("image") || !phase["image"].is_string())
                continue;
            fs::path rel_img = phase["image"].get<std::string>();
            if (is_png_file(rel_img))
            {
                fs::path bc7_rel = rel_img;
                bc7_rel.replace_extension(".bc7");
                if (fs::exists(entry.path().parent_path() / bc7_rel))
                {
                    phase["image"] = bc7_rel.generic_string();
                    changed = true;
                }
            }
        }
        if (changed)
        {
            std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
            if (!out)
                return false;
            out << j.dump(2) << '\n';
            if (!out.good())
                return false;
        }
    }
    return true;
}

int run_migrate_assets(const fs::path& assets_dir, bool delete_png)
{
    if (!fs::exists(assets_dir) || !fs::is_directory(assets_dir))
    {
        std::fprintf(stderr, "assets directory does not exist: %s\n", assets_dir.string().c_str());
        return 1;
    }

    std::vector<Task> tasks;
    const fs::path chars_dir = assets_dir / "characters";
    if (fs::exists(chars_dir))
    {
        for (const auto& entry : fs::recursive_directory_iterator(chars_dir))
        {
            if (!entry.is_regular_file() || !is_png_file(entry.path()))
                continue;
            fs::path dst = entry.path();
            dst.replace_extension(".bc7");
            tasks.push_back({entry.path(), std::move(dst), true});
        }
    }

    const fs::path bgs_dir = assets_dir / "backgrounds";
    if (fs::exists(bgs_dir))
    {
        for (const auto& entry : fs::recursive_directory_iterator(bgs_dir))
        {
            if (!entry.is_regular_file() || !is_png_file(entry.path()))
                continue;
            fs::path dst = entry.path();
            dst.replace_extension(".bc7");
            tasks.push_back({entry.path(), std::move(dst), false});
        }
    }

    std::sort(tasks.begin(), tasks.end(),
              [](const Task& a, const Task& b) { return a.source_png < b.source_png; });

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t total_png_bytes = 0;
    std::uint64_t total_bc7_bytes = 0;
    std::uint64_t total_vram_rgba_bytes = 0;
    std::uint64_t total_vram_bc7_bytes = 0;

    std::printf("Converting %zu textures in %s to hardware BC7...\n", tasks.size(),
                assets_dir.string().c_str());
    std::fflush(stdout);

    for (std::size_t i = 0; i < tasks.size(); ++i)
    {
        const auto& task = tasks[i];
        std::error_code ec;
        const auto png_size = fs::file_size(task.source_png, ec);
        const std::string err =
            nekomote::asset_io::encode_png_to_bc7(task.source_png, task.dest_bc7, task.crop_atlas);
        if (!err.empty())
        {
            std::fprintf(stderr, "[%zu/%zu] FAILED %s: %s\n", i + 1, tasks.size(),
                         task.source_png.string().c_str(), err.c_str());
            return 1;
        }
        const auto bc7_info = nekomote::asset_io::load_bc7(task.dest_bc7);
        if (!bc7_info.ok)
        {
            std::fprintf(stderr, "[%zu/%zu] VERIFY FAILED %s: %s\n", i + 1, tasks.size(),
                         task.dest_bc7.string().c_str(), bc7_info.error.c_str());
            return 1;
        }
        const auto bc7_file_size = fs::file_size(task.dest_bc7, ec);
        total_png_bytes += png_size;
        total_bc7_bytes += bc7_file_size;
        const std::uint64_t orig_w = static_cast<std::uint64_t>(
            bc7_info.region.source_width > 0 ? bc7_info.region.source_width : bc7_info.image.width);
        const std::uint64_t orig_h = static_cast<std::uint64_t>(
            bc7_info.region.source_height > 0 ? bc7_info.region.source_height
                                              : bc7_info.image.height);
        total_vram_rgba_bytes += orig_w * orig_h * 4ull;
        total_vram_bc7_bytes += bc7_info.image.blocks.size();

        if (delete_png)
        {
            fs::remove(task.source_png, ec);
            if (ec)
            {
                std::fprintf(stderr, "Failed to remove source PNG %s: %s\n",
                             task.source_png.string().c_str(), ec.message().c_str());
                return 1;
            }
        }

        if ((i + 1) % 25 == 0 || i + 1 == tasks.size())
        {
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("[%zu/%zu] %.1fs | Disk: %.1f MB -> %.1f MB | GPU VRAM: %.1f MB -> %.1f MB\n",
                        i + 1, tasks.size(), elapsed,
                        static_cast<double>(total_png_bytes) / (1024.0 * 1024.0),
                        static_cast<double>(total_bc7_bytes) / (1024.0 * 1024.0),
                        static_cast<double>(total_vram_rgba_bytes) / (1024.0 * 1024.0),
                        static_cast<double>(total_vram_bc7_bytes) / (1024.0 * 1024.0));
            std::fflush(stdout);
        }
    }

    if (!update_dynamic_bg_configs(bgs_dir))
    {
        std::fprintf(stderr, "Failed updating dynamic background config.json files\n");
        return 1;
    }
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    bool crop = false;
    bool migrate_assets = false;
    bool delete_png = false;
    std::vector<std::string> positional;

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg(argv[i]);
        if (arg == "--crop")
            crop = true;
        else if (arg == "--migrate-assets")
            migrate_assets = true;
        else if (arg == "--delete-png")
            delete_png = true;
        else
            positional.emplace_back(arg);
    }

    if (migrate_assets)
    {
        if (positional.size() != 1)
        {
            std::fprintf(stderr,
                         "Usage: nekomote_bc7_convert --migrate-assets [--delete-png] <assets_dir>\n");
            return 2;
        }
        return run_migrate_assets(fs::path(positional[0]), delete_png);
    }

    if (positional.size() != 2)
    {
        std::fprintf(stderr,
                     "Usage:\n"
                     "  nekomote_bc7_convert [--crop] <source.png> <dest.bc7>\n"
                     "  nekomote_bc7_convert --migrate-assets [--delete-png] <assets_dir>\n");
        return 2;
    }

    const std::string err =
        nekomote::asset_io::encode_png_to_bc7(fs::path(positional[0]), fs::path(positional[1]), crop);
    if (!err.empty())
    {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    return 0;
}
