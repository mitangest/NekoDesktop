#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nekomote::application
{

inline constexpr const char* kEngineVersion = "0.9.02";
inline constexpr const char* kCompatibleAssetsVersion = "0.9.0";

inline constexpr bool is_compatible_assets_version(std::string_view ver) noexcept
{
    return ver == kCompatibleAssetsVersion || ver == kEngineVersion ||
           (ver.size() > 4 && ver.starts_with("0.9."));
}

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
