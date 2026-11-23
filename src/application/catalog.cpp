#include <nekomote/application/catalog.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "config_io.hpp"

namespace nekomote::application
{
namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct GroupTitleEntry
{
    const char* id;
    const char* zh_cn;
};

constexpr GroupTitleEntry kDefaultGroupTitles[] = {
    {"chocola", "巧克力"}, {"vanilla", "香草"}, {"azuki", "红豆"}, {"coconut", "椰子"},
    {"maple", "枫"},       {"cinnamon", "桂"},  {"milk", "牛奶"},  {"fraise", "草莓"},
};

std::string default_group_title(const std::string& id)
{
    for (const auto& entry : kDefaultGroupTitles)
        if (id == entry.id)
            return entry.zh_cn;
    return id;
}

int parse_hhmm(const std::string& s)
{
    const auto colon = s.find(':');
    if (colon == std::string::npos)
        return 0;
    try
    {
        const int hh = std::stoi(s.substr(0, colon));
        const int mm = std::stoi(s.substr(colon + 1));
        return hh * 60 + mm;
    }
    catch (...)
    {
        return 0;
    }
}

// 从外置资源字典提取简体中文显示名；同时兼容纯字符串与多语言对象，确保新旧外置资源包无缝兼容。
std::string parse_zh_cn_name(const Json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (!value.is_object())
        return {};
    for (const char* key : {"zh-CN", "zh-TW", "en", "ja"})
    {
        if (auto it = value.find(key); it != value.end() && it->is_string())
        {
            const std::string text = it->get<std::string>();
            if (!text.empty())
                return text;
        }
    }
    return {};
}

// 读取 UTF-8 JSON 文件并自动剥离 Windows 记事本可能写入的 UTF-8 BOM（EF BB BF）。
bool read_json_file(const fs::path& path, Json& out)
{
    if (!fs::exists(path))
        return false;
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEFU &&
        static_cast<unsigned char>(raw[1]) == 0xBBU && static_cast<unsigned char>(raw[2]) == 0xBFU)
    {
        raw.erase(0, 3);
    }
    try
    {
        std::istringstream iss(raw);
        iss >> out;
        return !out.is_discarded();
    }
    catch (...)
    {
        return false;
    }
}

void parse_name_map(const Json& obj, std::unordered_map<std::string, std::string>& out)
{
    if (!obj.is_object())
        return;
    for (auto it = obj.begin(); it != obj.end(); ++it)
    {
        std::string name = parse_zh_cn_name(it.value());
        if (!name.empty())
            out[it.key()] = std::move(name);
    }
}

std::unordered_map<std::string, std::string> load_zh_cn_dict(const fs::path& path)
{
    std::unordered_map<std::string, std::string> dict;
    Json j;
    if (read_json_file(path, j))
        parse_name_map(j, dict);
    return dict;
}

struct UnifiedNamesConfig
{
    std::unordered_map<std::string, std::string> character_groups;
    std::unordered_map<std::string, std::string> characters;
    std::unordered_map<std::string, std::string> backgrounds;
    std::unordered_map<std::string, std::string> dynamic_backgrounds;
};

UnifiedNamesConfig load_unified_names(const fs::path& path)
{
    UnifiedNamesConfig names;
    Json j;
    if (!read_json_file(path, j) || !j.is_object())
        return names;
    if (auto it = j.find("character_groups"); it != j.end())
        parse_name_map(*it, names.character_groups);
    if (auto it = j.find("characters"); it != j.end())
        parse_name_map(*it, names.characters);
    if (auto it = j.find("backgrounds"); it != j.end())
        parse_name_map(*it, names.backgrounds);
    if (auto it = j.find("dynamic_backgrounds"); it != j.end())
        parse_name_map(*it, names.dynamic_backgrounds);
    return names;
}

std::string lookup_background_name(const std::unordered_map<std::string, std::string>& dict,
                                   const std::string& stem)
{
    if (auto it = dict.find(stem + ".png"); it != dict.end() && !it->second.empty())
        return it->second;
    if (auto it = dict.find(stem); it != dict.end() && !it->second.empty())
        return it->second;
    return {};
}
} // namespace

const std::filesystem::path& BackgroundEntry::path() const noexcept
{
    if (!phases.empty())
        return phases[0].image;
    static const std::filesystem::path empty;
    return empty;
}

std::size_t BackgroundEntry::phase_index_at(int minutes_since_midnight) const noexcept
{
    if (phases.size() <= 1)
        return 0;
    for (std::size_t i = phases.size() - 1; i > 0; --i)
        if (minutes_since_midnight >= phases[i].start_minutes)
            return i;
    if (minutes_since_midnight >= phases[0].start_minutes)
        return 0;
    return phases.size() - 1;
}

const std::filesystem::path& BackgroundEntry::path_for_phase(std::size_t index) const noexcept
{
    if (index < phases.size())
        return phases[index].image;
    static const std::filesystem::path empty;
    return empty;
}

AssetCatalog AssetCatalog::scan(const fs::path& assets_dir)
{
    AssetCatalog catalog;
    catalog.assets_root = assets_dir;
    const fs::path characters_dir = assets_dir / "characters";

    // 优先读取统一的中文名称配置文件 assets/names.json，并完全兼容旧版分散字典文件。
    const auto unified_names = load_unified_names(assets_dir / "names.json");
    const auto legacy_group_names = load_zh_cn_dict(characters_dir / "groups.json");
    const auto legacy_char_names = load_zh_cn_dict(characters_dir / "characters.json");

    const auto resolve_group_title = [&](const std::string& id) -> std::string
    {
        if (auto it = unified_names.character_groups.find(id);
            it != unified_names.character_groups.end() && !it->second.empty())
            return it->second;
        if (auto it = legacy_group_names.find(id);
            it != legacy_group_names.end() && !it->second.empty())
            return it->second;
        return default_group_title(id);
    };

    if (fs::exists(characters_dir))
        for (const auto& char_entry : fs::directory_iterator(characters_dir))
        {
            if (!char_entry.is_directory())
                continue;
            const auto char_dir = char_entry.path();
            const std::string char_id = char_dir.filename().string();
            for (const auto& variant_entry : fs::directory_iterator(char_dir))
            {
                if (!variant_entry.is_directory())
                    continue;
                const auto variant_dir = variant_entry.path();
                const std::string variant_id = variant_dir.filename().string();
                if (variant_id == "audio")
                    continue;
                const auto model = variant_dir / "model.nkm";
                const auto session = variant_dir / "session.nks.json";
                if (!fs::exists(model) || !fs::exists(session))
                    continue;
                const std::string two_layer_path = char_id + "/" + variant_id;
                catalog.characters.push_back({two_layer_path, model, session, variant_dir});
                auto& ch = catalog.characters.back();

                std::string meta_display_name;
                Json mj;
                if (read_json_file(variant_dir / "meta.json", mj) && mj.is_object())
                {
                    try
                    {
                        if (mj.contains("cutoff_y"))
                        {
                            ch.cutoff_y = mj["cutoff_y"].get<float>();
                            ch.has_cutoff = true;
                        }
                        if (mj.contains("display_name"))
                            meta_display_name = parse_zh_cn_name(mj["display_name"]);
                        if (mj.contains("hidden") && mj["hidden"].is_boolean())
                            ch.hidden = mj["hidden"].get<bool>();
                        if (mj.contains("order") && mj["order"].is_number_integer())
                            ch.order = mj["order"].get<int>();
                    }
                    catch (...)
                    {
                    }
                }

                if (auto it_unified = unified_names.characters.find(two_layer_path);
                    it_unified != unified_names.characters.end() && !it_unified->second.empty())
                {
                    ch.display_name = it_unified->second;
                }
                else if (!meta_display_name.empty())
                {
                    ch.display_name = std::move(meta_display_name);
                }
                else if (auto it_legacy = legacy_char_names.find(two_layer_path);
                         it_legacy != legacy_char_names.end() && !it_legacy->second.empty())
                {
                    ch.display_name = it_legacy->second;
                }
                if (ch.display_name.empty())
                    ch.display_name = two_layer_path;
            }
        }

    std::sort(catalog.characters.begin(), catalog.characters.end(),
              [](const auto& a, const auto& b)
              {
                  const auto a_group = a.name.substr(0, a.name.find('/'));
                  const auto b_group = b.name.substr(0, b.name.find('/'));
                  if (a_group != b_group)
                      return a_group < b_group;
                  if (a.order != b.order)
                      return a.order < b.order;
                  return a.name < b.name;
              });

    std::unordered_map<std::string, std::size_t> group_index;
    for (std::size_t i = 0; i < catalog.characters.size(); ++i)
    {
        const auto& ch = catalog.characters[i];
        if (ch.hidden)
            continue;
        const auto slash = ch.name.find('/');
        const std::string group_id =
            (slash != std::string::npos) ? ch.name.substr(0, slash) : ch.name;
        if (group_index.find(group_id) == group_index.end())
        {
            group_index[group_id] = catalog.character_groups.size();
            CharacterGroup group;
            group.id = group_id;
            group.title = resolve_group_title(group_id);
            catalog.character_groups.push_back(std::move(group));
        }
        auto& group = catalog.character_groups[group_index[group_id]];
        const std::string variant_id =
            (slash != std::string::npos) ? ch.name.substr(slash + 1) : ch.name;
        const std::string sub_label =
            (ch.display_name != ch.name && !ch.display_name.empty()) ? ch.display_name : variant_id;
        group.items.push_back({static_cast<int>(i), ch.name, sub_label, variant_id});
    }

    const fs::path backgrounds_dir = assets_dir / "backgrounds";
    if (!fs::exists(backgrounds_dir))
        return catalog;

    const auto legacy_bg_names = load_zh_cn_dict(backgrounds_dir / "background.json");
    for (const auto& entry : fs::directory_iterator(backgrounds_dir))
    {
        if (!entry.is_regular_file())
            continue;
        const auto path = entry.path();
        const auto ext = path.extension().string();
        if (ext != ".png" && ext != ".PNG")
            continue;
        const auto stem = path.stem().string();
        std::string display = lookup_background_name(unified_names.backgrounds, stem);
        if (display.empty())
            display = lookup_background_name(legacy_bg_names, stem);
        if (display.empty())
            display = stem;
        catalog.backgrounds.push_back({stem, std::move(display), path});
    }

    const auto dynamic_dir = backgrounds_dir / "dynamic";
    if (fs::exists(dynamic_dir))
    {
        const auto legacy_dyn_names = load_zh_cn_dict(dynamic_dir / "background.json");
        for (const auto& group_entry : fs::directory_iterator(dynamic_dir))
        {
            if (!group_entry.is_directory())
                continue;
            const auto group_dir = group_entry.path();
            const std::string group_id = group_dir.filename().string();
            Json cj;
            if (!read_json_file(group_dir / "config.json", cj) || !cj.is_object())
                continue;
            if (!cj.contains("phases") || !cj["phases"].is_array())
                continue;
            BackgroundEntry bg;
            bg.name = group_id;
            bg.type = BackgroundType::Dynamic;
            if (auto it_dyn = unified_names.dynamic_backgrounds.find(group_id);
                it_dyn != unified_names.dynamic_backgrounds.end() && !it_dyn->second.empty())
            {
                bg.display_name = it_dyn->second;
            }
            else if (auto it_bg = unified_names.backgrounds.find(group_id);
                     it_bg != unified_names.backgrounds.end() && !it_bg->second.empty())
            {
                bg.display_name = it_bg->second;
            }
            else if (auto it_leg = legacy_dyn_names.find(group_id);
                     it_leg != legacy_dyn_names.end() && !it_leg->second.empty())
            {
                bg.display_name = it_leg->second;
            }
            else
            {
                bg.display_name = group_id;
            }
            if (cj.contains("transition_seconds") && cj["transition_seconds"].is_number())
                bg.transition_seconds = cj["transition_seconds"].get<float>();
            for (const auto& phase : cj["phases"])
            {
                if (!phase.contains("image") || !phase["image"].is_string())
                    continue;
                BackgroundPhase bp;
                bp.image = group_dir / phase["image"].get<std::string>();
                if (phase.contains("start") && phase["start"].is_string())
                    bp.start_minutes = parse_hhmm(phase["start"].get<std::string>());
                bg.phases.push_back(std::move(bp));
            }
            if (bg.phases.empty())
                continue;
            std::sort(bg.phases.begin(), bg.phases.end(),
                      [](const auto& a, const auto& b) { return a.start_minutes < b.start_minutes; });
            catalog.backgrounds.push_back(std::move(bg));
        }
    }

    std::sort(catalog.backgrounds.begin(), catalog.backgrounds.end(),
              [](const auto& a, const auto& b) { return a.name < b.name; });
    return catalog;
}

const CharacterEntry* AssetCatalog::find_character(const std::string& name) const
{
    for (const auto& c : characters)
        if (c.name == name)
            return &c;
    return nullptr;
}

const BackgroundEntry* AssetCatalog::find_background(const std::string& name) const
{
    for (const auto& b : backgrounds)
        if (b.name == name)
            return &b;
    return nullptr;
}

WallpaperConfig WallpaperConfig::load(const fs::path& path)
{
    WallpaperConfig config;
    const auto json = config_io::read(path);
    if (json.is_discarded())
        return config;
    // 兼容读取旧版配置文件中遗留的 language 字段，并在后续保存时自动清理。
    config_io::validate_keys(json,
                             {"character",
                              "background",
                              "language",
                              "lock_transform",
                              "scale",
                              "origin_x",
                              "origin_y",
                              "fps",
                              "min_fps",
                              "show_fps",
                              "fps_position",
                              "mute",
                              "volume",
                              "fit",
                              "transform_saved",
                              "icon_position_saved",
                              "icon_x",
                              "icon_y",
                              "sidebar_position_saved",
                              "sidebar_x",
                              "sidebar_y",
                              "sidebar_free",
                              "background_fade_seconds",
                              "preferred_output",
                              "preferred_gpu",
                              "debug_log"},
                             path);
    const auto fail = [&](const std::string& key)
    { throw std::invalid_argument(path.string() + ": invalid panel config field '" + key + "'"); };
    for (auto [key, value] : {std::pair{"character", &config.character},
                              {"background", &config.background},
                              {"preferred_output", &config.preferred_output},
                              {"preferred_gpu", &config.preferred_gpu}})
    {
        if (!json.contains(key))
            continue;
        if (!json[key].is_string())
            fail(key);
        *value = json[key].get<std::string>();
        if (value->find('\0') != std::string::npos)
            fail(key);
    }
    if (json.contains("language"))
    {
        if (!json["language"].is_string())
            fail("language");
        const auto legacy_lang = json["language"].get<std::string>();
        if (legacy_lang.find('\0') != std::string::npos)
            fail("language");
    }
    for (auto [key, value] : {std::pair{"scale", &config.scale},
                              {"origin_x", &config.origin_x},
                              {"origin_y", &config.origin_y},
                              {"icon_x", &config.icon_x},
                              {"icon_y", &config.icon_y},
                              {"sidebar_x", &config.sidebar_x},
                              {"sidebar_y", &config.sidebar_y},
                              {"volume", &config.volume},
                              {"background_fade_seconds", &config.background_fade_seconds}})
    {
        if (!json.contains(key))
            continue;
        if (!json[key].is_number())
            fail(key);
        *value = json[key].get<float>();
        if (!std::isfinite(*value))
            fail(key);
    }
    if (config.scale <= 0)
        fail("scale");
    if (config.background_fade_seconds < 0)
        fail("background_fade_seconds");
    config.volume = std::clamp(config.volume, 0.0f, 1.0f);
    if (json.contains("fps"))
    {
        if (!json["fps"].is_number_integer() ||
            (json["fps"] != 0 && (json["fps"] < 5 || json["fps"] > 240)))
            fail("fps");
        config.fps = json["fps"].get<int>();
    }
    if (json.contains("min_fps"))
    {
        if (!json["min_fps"].is_number_integer() ||
            json["min_fps"] < kMinConfigurableMinFps ||
            json["min_fps"] > kMaxConfigurableMinFps)
        {
            fail("min_fps");
        }
        config.min_fps = json["min_fps"].get<int>();
    }
    if (json.contains("fps_position"))
    {
        if (!json["fps_position"].is_string())
            fail("fps_position");
        const auto position = json["fps_position"].get<std::string>();
        if (position == "top_left")
            config.fps_position = FpsPosition::TopLeft;
        else if (position == "top_right")
            config.fps_position = FpsPosition::TopRight;
        else if (position == "bottom_left")
            config.fps_position = FpsPosition::BottomLeft;
        else if (position == "bottom_right")
            config.fps_position = FpsPosition::BottomRight;
        else
            fail("fps_position");
    }
    for (auto [key, value] : {std::pair{"mute", &config.mute},
                              {"show_fps", &config.show_fps},
                              {"lock_transform", &config.lock_transform},
                              {"fit", &config.fit},
                              {"transform_saved", &config.transform_saved},
                              {"icon_position_saved", &config.icon_position_saved},
                              {"sidebar_position_saved", &config.sidebar_position_saved},
                              {"sidebar_free", &config.sidebar_free},
                              {"debug_log", &config.debug_log}})
    {
        if (!json.contains(key))
            continue;
        if (!json[key].is_boolean())
            fail(key);
        *value = json[key].get<bool>();
    }
    if (config.transform_saved)
        for (const auto* key : {"scale", "origin_x", "origin_y"})
            if (!json.contains(key))
                fail(key);
    if (config.icon_position_saved)
        for (const auto* key : {"icon_x", "icon_y"})
            if (!json.contains(key))
                fail(key);
    if (config.sidebar_position_saved)
        for (const auto* key : {"sidebar_x", "sidebar_y"})
            if (!json.contains(key))
                fail(key);
    return config;
}

void WallpaperConfig::save(const fs::path& path) const
{
    for (float value : {scale, origin_x, origin_y, icon_x, icon_y, sidebar_x, sidebar_y, volume,
                        background_fade_seconds})
        if (!std::isfinite(value))
            throw std::invalid_argument(path.string() + ": cannot save non-finite panel values");
    if (scale <= 0 || background_fade_seconds < 0 || volume < 0.0f || volume > 1.0f ||
        (fps != 0 && (fps < 5 || fps > 240)) || min_fps < kMinConfigurableMinFps ||
        min_fps > kMaxConfigurableMinFps)
        throw std::invalid_argument(path.string() + ": cannot save invalid panel scale/fade/FPS");
    if (character.find('\0') != std::string::npos || background.find('\0') != std::string::npos ||
        preferred_output.find('\0') != std::string::npos ||
        preferred_gpu.find('\0') != std::string::npos)
        throw std::invalid_argument(path.string() + ": cannot save panel strings containing NUL");
    Json json = Json::object();
    json["version"] = 1;
    json["character"] = character;
    json["background"] = background;
    json["scale"] = scale;
    json["origin_x"] = origin_x;
    json["origin_y"] = origin_y;
    json["fps"] = fps;
    json["min_fps"] = min_fps;
    json["show_fps"] = show_fps;
    switch (fps_position)
    {
        case FpsPosition::TopLeft:
            json["fps_position"] = "top_left";
            break;
        case FpsPosition::TopRight:
            json["fps_position"] = "top_right";
            break;
        case FpsPosition::BottomLeft:
            json["fps_position"] = "bottom_left";
            break;
        case FpsPosition::BottomRight:
            json["fps_position"] = "bottom_right";
            break;
        default:
            throw std::invalid_argument(path.string() + ": invalid FPS position");
    }
    json["mute"] = mute;
    json["volume"] = volume;
    json["lock_transform"] = lock_transform;
    json["fit"] = fit;
    json["transform_saved"] = transform_saved;
    json["icon_position_saved"] = icon_position_saved;
    json["icon_x"] = icon_x;
    json["icon_y"] = icon_y;
    json["sidebar_position_saved"] = sidebar_position_saved;
    json["sidebar_x"] = sidebar_x;
    json["sidebar_y"] = sidebar_y;
    json["sidebar_free"] = sidebar_free;
    json["background_fade_seconds"] = background_fade_seconds;
    json["debug_log"] = debug_log;
    if (!preferred_output.empty())
        json["preferred_output"] = preferred_output;
    if (!preferred_gpu.empty())
        json["preferred_gpu"] = preferred_gpu;
    config_io::write_atomic(path, json);
}
} // namespace nekomote::application
