#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nekomote::application
{

inline constexpr const char* kEngineVersion = "0.10.0";
inline constexpr const char* kEngineDisplayVersion = "v0.10.0";
inline constexpr const char* kCompatibleAssetsVersion = "v0.10.x";

struct VersionSeries
{
    std::uint32_t major{0};
    std::uint32_t minor{0};
    bool valid{false};
};

namespace detail
{
inline constexpr bool parse_uint_part(std::string_view s, std::size_t& pos,
                                      std::uint32_t& out) noexcept
{
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9')
        return false;
    std::uint64_t val = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
    {
        val = val * 10U + static_cast<std::uint64_t>(s[pos] - '0');
        if (val > 0xFFFFFFFFULL)
            return false;
        ++pos;
    }
    out = static_cast<std::uint32_t>(val);
    return true;
}
} // namespace detail

// 解析主程序版本号（形如 "0.9.3"、"v0.9.55"、"v0.9.999"、"v1.0.11"）：前两段对应资源版本系列，第三段为修订/修复号。
inline constexpr VersionSeries parse_engine_version_series(std::string_view ver) noexcept
{
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V'))
        ver.remove_prefix(1);
    std::size_t pos = 0;
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    std::uint32_t patch = 0;
    if (!detail::parse_uint_part(ver, pos, major) || pos >= ver.size() || ver[pos] != '.')
        return {};
    ++pos;
    if (!detail::parse_uint_part(ver, pos, minor) || pos >= ver.size() || ver[pos] != '.')
        return {};
    ++pos;
    if (!detail::parse_uint_part(ver, pos, patch) || pos != ver.size())
        return {};
    return {major, minor, true};
}

// 解析外置 assets 资源版本号（规范形式为 "v0.9.x"、"v1.0.x"、"v1.2.x"，亦兼容省略前导 'v' 的 "0.9.x"）。
inline constexpr VersionSeries parse_assets_version_series(std::string_view ver) noexcept
{
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V'))
        ver.remove_prefix(1);
    std::size_t pos = 0;
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    if (!detail::parse_uint_part(ver, pos, major) || pos >= ver.size() || ver[pos] != '.')
        return {};
    ++pos;
    if (!detail::parse_uint_part(ver, pos, minor) || pos + 2 != ver.size() || ver[pos] != '.' ||
        (ver[pos + 1] != 'x' && ver[pos + 1] != 'X'))
        return {};
    return {major, minor, true};
}

inline constexpr bool is_compatible_assets_version_for(std::string_view engine_ver,
                                                       std::string_view assets_ver) noexcept
{
    const auto eng = parse_engine_version_series(engine_ver);
    const auto ast = parse_assets_version_series(assets_ver);
    return eng.valid && ast.valid && eng.major == ast.major && eng.minor == ast.minor;
}

inline constexpr bool is_compatible_assets_version(std::string_view assets_ver) noexcept
{
    return is_compatible_assets_version_for(kEngineVersion, assets_ver);
}

inline std::string expected_assets_version_for(std::string_view engine_ver)
{
    const auto eng = parse_engine_version_series(engine_ver);
    if (!eng.valid)
        return kCompatibleAssetsVersion;
    return "v" + std::to_string(eng.major) + "." + std::to_string(eng.minor) + ".x";
}

static_assert(is_compatible_assets_version_for(kEngineVersion, kCompatibleAssetsVersion),
              "kEngineVersion and kCompatibleAssetsVersion must share the same major.minor series");

struct CharacterEntry
{
    std::string name{};
    std::string category_id{};
    std::filesystem::path model_path{};
    std::filesystem::path session_path{};
    std::filesystem::path directory{};
    std::filesystem::path role_directory{};
    float cutoff_y{0.0f};
    bool has_cutoff{false};
    std::string display_name{};
    bool hidden{false};
    int order{0};

    CharacterEntry() = default;
    CharacterEntry(std::string n, std::filesystem::path mp, std::filesystem::path sp,
                   std::filesystem::path dir)
        : name(std::move(n)), model_path(std::move(mp)), session_path(std::move(sp)),
          directory(std::move(dir))
    {
    }
};

struct CharacterSubEntry
{
    int character_index{-1};
    std::string model_id{};
    std::string display_name{};
    std::string fallback_name{};
};

struct CharacterGroup
{
    std::string id{};
    std::string category_id{};
    std::string title{};
    bool standalone{false};
    std::vector<CharacterSubEntry> items{};
};

struct CharacterCategory
{
    std::string id{};
    std::string title{};
    std::vector<std::size_t> group_indices{};
};

enum class BackgroundType
{
    Static,
    Dynamic,
};

struct BackgroundPhase
{
    std::filesystem::path image{};
    int start_minutes{0};
};

struct BackgroundEntry
{
    std::string name{};
    std::string category_id{};
    std::string display_name{};
    BackgroundType type{BackgroundType::Static};
    std::vector<BackgroundPhase> phases{};
    float transition_seconds{1.8f};

    BackgroundEntry() = default;
    BackgroundEntry(std::string n, std::string dn, std::filesystem::path p)
        : name(std::move(n)), display_name(std::move(dn)), type(BackgroundType::Static),
          phases{{std::move(p), 0}}
    {
    }
    BackgroundEntry(std::string n, std::filesystem::path p)
        : name(std::move(n)), display_name(n), type(BackgroundType::Static),
          phases{{std::move(p), 0}}
    {
    }
    const std::filesystem::path& path() const noexcept;
    std::size_t phase_index_at(int minutes_since_midnight) const noexcept;
    const std::filesystem::path& path_for_phase(std::size_t index) const noexcept;
};

struct BackgroundCategory
{
    std::string id{};
    std::string title{};
    std::vector<int> static_indices{};
    std::vector<int> dynamic_indices{};
};

struct AssetCatalog
{
    std::vector<CharacterEntry> characters;
    std::vector<CharacterGroup> character_groups;
    std::vector<CharacterCategory> character_categories;
    std::vector<BackgroundEntry> backgrounds;
    std::vector<BackgroundCategory> background_categories;
    std::filesystem::path assets_root;
    std::string assets_version{};
    std::string version_error{};
    static AssetCatalog scan(const std::filesystem::path& assets_dir);
    const CharacterEntry* find_character(const std::string& name) const;
    const BackgroundEntry* find_background(const std::string& name) const;
};

enum class FpsPosition
{
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

struct WallpaperConfig
{
    static constexpr int kMinConfigurableMinFps = 15;
    static constexpr int kMaxConfigurableMinFps = 120;
    static constexpr int kDefaultMinFps = 45;

    std::string character;
    std::string background;
    float scale{1};
    float origin_x{0};
    float origin_y{400};
    int fps{60};
    int min_fps{kDefaultMinFps};
    bool show_fps{false};
    FpsPosition fps_position{FpsPosition::TopLeft};
    bool mute{false};
    float volume{0.5f};
    bool lock_transform{false};
    bool fit{false};
    bool transform_saved{false};
    bool icon_position_saved{false};
    float icon_x{0};
    float icon_y{8};
    bool sidebar_position_saved{false};
    float sidebar_x{8};
    float sidebar_y{8};
    bool sidebar_free{false};
    float background_fade_seconds{1.0f};
    std::string preferred_output{};
    std::string preferred_gpu{};
    bool debug_log{false};
    static WallpaperConfig load(const std::filesystem::path& path);
    void save(const std::filesystem::path& path) const;
};
} // namespace nekomote::application
