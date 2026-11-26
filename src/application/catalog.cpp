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

void parse_name_map(const Json& obj, std::unordered_map<std::string, std::string>& out,
                    bool overwrite = true)
{
    if (!obj.is_object())
        return;
    for (auto it = obj.begin(); it != obj.end(); ++it)
    {
        std::string name = parse_zh_cn_name(it.value());
        if (!name.empty() && (overwrite || !out.contains(it.key())))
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

struct DynamicPhaseSpec
{
    std::string image{};
    int start_minutes{0};
};

struct DynamicScheduleConfig
{
    float transition_seconds{1.8f};
    std::vector<DynamicPhaseSpec> phases{};
};

DynamicScheduleConfig default_dynamic_schedule()
{
    DynamicScheduleConfig cfg;
    cfg.transition_seconds = 1.8f;
    cfg.phases = {
        {"A", parse_hhmm("06:00")},
        {"B", parse_hhmm("16:00")},
        {"C", parse_hhmm("18:00")},
    };
    return cfg;
}

bool parse_dynamic_schedule_object(const Json& j, DynamicScheduleConfig& out)
{
    if (!j.is_object())
        return false;
    DynamicScheduleConfig parsed;
    if (j.contains("transition_seconds") && j["transition_seconds"].is_number())
    {
        const float ts = j["transition_seconds"].get<float>();
        if (std::isfinite(ts) && ts >= 0.0f)
            parsed.transition_seconds = ts;
    }
    if (!j.contains("phases") || !j["phases"].is_array())
        return false;
    for (const auto& phase : j["phases"])
    {
        if (!phase.is_object() || !phase.contains("image") || !phase["image"].is_string())
            continue;
        DynamicPhaseSpec spec;
        spec.image = phase["image"].get<std::string>();
        if (spec.image.empty())
            continue;
        if (phase.contains("start") && phase["start"].is_string())
            spec.start_minutes = parse_hhmm(phase["start"].get<std::string>());
        parsed.phases.push_back(std::move(spec));
    }
    if (parsed.phases.empty())
        return false;
    out = std::move(parsed);
    return true;
}

fs::path resolve_dynamic_phase_image(const fs::path& group_dir, const std::string& spec)
{
    if (spec.empty())
        return {};
    const fs::path rel(spec);
    if (rel.has_extension())
    {
        const fs::path direct = group_dir / rel;
        if (fs::exists(direct))
            return direct;
        const std::string stem = rel.stem().string();
        for (const char* ext : {".bc7", ".png", ".BC7", ".PNG"})
        {
            const fs::path cand = group_dir / (stem + ext);
            if (fs::exists(cand))
                return cand;
        }
        return {};
    }
    for (const char* ext : {".bc7", ".png", ".BC7", ".PNG"})
    {
        const fs::path cand = group_dir / (spec + ext);
        if (fs::exists(cand))
            return cand;
    }
    return {};
}

struct CategoryNamesConfig
{
    std::string title{};
    bool has_dynamic_schedule{false};
    DynamicScheduleConfig dynamic_schedule{};
    std::unordered_map<std::string, std::string> character_groups;
    std::unordered_map<std::string, std::string> characters;
    std::unordered_map<std::string, std::string> backgrounds;
    std::unordered_map<std::string, std::string> dynamic_backgrounds;
};

void parse_category_names_object(const Json& j, CategoryNamesConfig& cat, bool overwrite = true)
{
    if (!j.is_object())
        return;
    if (auto it = j.find("title"); it != j.end())
    {
        std::string t = parse_zh_cn_name(*it);
        if (!t.empty() && (overwrite || cat.title.empty()))
            cat.title = std::move(t);
    }
    if (auto it = j.find("dynamic_schedule");
        it != j.end() && (overwrite || !cat.has_dynamic_schedule))
    {
        DynamicScheduleConfig sched;
        if (parse_dynamic_schedule_object(*it, sched))
        {
            cat.dynamic_schedule = std::move(sched);
            cat.has_dynamic_schedule = true;
        }
    }
    if (auto it = j.find("character_groups"); it != j.end())
        parse_name_map(*it, cat.character_groups, overwrite);
    if (auto it = j.find("characters"); it != j.end())
        parse_name_map(*it, cat.characters, overwrite);
    if (auto it = j.find("backgrounds"); it != j.end())
        parse_name_map(*it, cat.backgrounds, overwrite);
    if (auto it = j.find("dynamic_backgrounds"); it != j.end())
        parse_name_map(*it, cat.dynamic_backgrounds, overwrite);
}

struct UnifiedNamesConfig
{
    int schema_version{1};
    bool has_names_file{false};
    bool has_assets_version{false};
    bool invalid_assets_version{false};
    std::string assets_version{};
    CategoryNamesConfig root;
    std::unordered_map<std::string, CategoryNamesConfig> categories;
};

UnifiedNamesConfig load_unified_names(const fs::path& path)
{
    UnifiedNamesConfig names;
    Json j;
    if (!read_json_file(path, j) || !j.is_object())
        return names;
    names.has_names_file = true;
    if (auto it = j.find("version"); it != j.end() && it->is_number_integer())
        names.schema_version = it->get<int>();
    if (auto it = j.find("assets_version"); it != j.end())
    {
        if (it->is_string())
        {
            names.has_assets_version = true;
            names.assets_version = it->get<std::string>();
        }
        else
        {
            names.invalid_assets_version = true;
        }
    }
    parse_category_names_object(j, names.root, true);
    if (auto it = j.find("categories"); it != j.end() && it->is_object())
    {
        for (auto cit = it->begin(); cit != it->end(); ++cit)
        {
            if (!cit.value().is_object())
                continue;
            auto& cat = names.categories[cit.key()];
            parse_category_names_object(cit.value(), cat, true);
            if (cat.title.empty())
                cat.title = cit.key();
        }
    }
    return names;
}

std::string lookup_background_name(const std::unordered_map<std::string, std::string>& dict,
                                   const std::string& stem)
{
    for (const std::string& candidate : {stem + ".bc7", stem + ".png", stem})
    {
        if (auto it = dict.find(candidate); it != dict.end() && !it->second.empty())
            return it->second;
    }
    return {};
}

bool is_bg_texture_extension(const std::string& ext)
{
    return ext == ".bc7" || ext == ".BC7" || ext == ".png" || ext == ".PNG";
}

bool is_bc7_extension(const std::string& ext)
{
    return ext == ".bc7" || ext == ".BC7";
}

struct ParsedVariantMeta
{
    float cutoff_y{0.0f};
    bool has_cutoff{false};
    std::string display_name{};
    bool hidden{false};
    int order{0};
};

ParsedVariantMeta read_variant_meta(const fs::path& meta_path)
{
    ParsedVariantMeta out;
    Json mj;
    if (!read_json_file(meta_path, mj) || !mj.is_object())
        return out;
    try
    {
        if (mj.contains("cutoff_y") && mj["cutoff_y"].is_number())
        {
            out.cutoff_y = mj["cutoff_y"].get<float>();
            out.has_cutoff = true;
        }
        if (mj.contains("display_name"))
            out.display_name = parse_zh_cn_name(mj["display_name"]);
        if (mj.contains("hidden") && mj["hidden"].is_boolean())
            out.hidden = mj["hidden"].get<bool>();
        if (mj.contains("order") && mj["order"].is_number_integer())
            out.order = mj["order"].get<int>();
    }
    catch (...)
    {
    }
    return out;
}

struct RawCharacterRecord
{
    CharacterEntry entry;
    std::string group_id;
    std::string variant_id;
    bool standalone{false};
};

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

    auto unified = load_unified_names(assets_dir / "names.json");
    if (unified.invalid_assets_version)
    {
        catalog.version_error = "资源包配置 names.json 中的 assets_version 字段类型非法。";
        return catalog;
    }
    if (unified.has_assets_version)
    {
        catalog.assets_version = unified.assets_version;
        if (!is_compatible_assets_version(unified.assets_version))
        {
            catalog.version_error = std::string("资源包版本不匹配：当前程序版本为 ") +
                                    kEngineDisplayVersion + "，检测到 assets 版本为 " +
                                    unified.assets_version + "，请下载或使用兼容的 " +
                                    expected_assets_version_for(kEngineVersion) +
                                    " 版本 assets 资源包。";
            return catalog;
        }
    }
    else if (unified.has_names_file && unified.schema_version >= 2)
    {
        catalog.version_error = std::string("资源包配置缺少 assets_version 字段，当前程序（") +
                                kEngineDisplayVersion + "）要求兼容的 " +
                                expected_assets_version_for(kEngineVersion) +
                                " 版本 assets 资源包。";
        return catalog;
    }

    const fs::path characters_dir = assets_dir / "characters";
    const fs::path backgrounds_dir = assets_dir / "backgrounds";

    // 支持在大类目录内放置独立的局部 names.json（根级 names.json 优先级更高），方便后续直接拖入新大类模型包。
    const auto merge_local_category_names = [&](const std::string& cat_id, const fs::path& dir)
    {
        Json local_j;
        if (read_json_file(dir / "names.json", local_j) && local_j.is_object())
        {
            auto& cat = unified.categories[cat_id];
            parse_category_names_object(local_j, cat, false);
            if (cat.title.empty())
                cat.title = cat_id;
        }
    };

    if (fs::exists(characters_dir))
    {
        for (const auto& d1 : fs::directory_iterator(characters_dir))
            if (d1.is_directory())
                merge_local_category_names(d1.path().filename().string(), d1.path());
    }
    if (fs::exists(backgrounds_dir))
    {
        for (const auto& d1 : fs::directory_iterator(backgrounds_dir))
        {
            if (d1.is_directory() && d1.path().filename().string() != "dynamic")
                merge_local_category_names(d1.path().filename().string(), d1.path());
        }
    }

    const auto legacy_group_names = load_zh_cn_dict(characters_dir / "groups.json");
    const auto legacy_char_names = load_zh_cn_dict(characters_dir / "characters.json");

    const auto resolve_category_title = [&](const std::string& cat_id) -> std::string
    {
        if (cat_id.empty())
            return {};
        if (auto it = unified.categories.find(cat_id);
            it != unified.categories.end() && !it->second.title.empty())
            return it->second.title;
        return cat_id;
    };

    const auto resolve_group_title =
        [&](const std::string& cat_id, const std::string& group_id) -> std::string
    {
        if (!cat_id.empty())
        {
            if (auto cit = unified.categories.find(cat_id); cit != unified.categories.end())
            {
                if (auto git = cit->second.character_groups.find(group_id);
                    git != cit->second.character_groups.end() && !git->second.empty())
                    return git->second;
            }
        }
        if (auto it = unified.root.character_groups.find(group_id);
            it != unified.root.character_groups.end() && !it->second.empty())
            return it->second;
        if (auto it = legacy_group_names.find(group_id);
            it != legacy_group_names.end() && !it->second.empty())
            return it->second;
        return default_group_title(group_id);
    };

    const auto resolve_character_display = [&](const std::string& cat_id,
                                               const std::string& two_layer_key,
                                               const std::string& full_key,
                                               const std::string& meta_display) -> std::string
    {
        if (!cat_id.empty())
        {
            if (auto cit = unified.categories.find(cat_id); cit != unified.categories.end())
            {
                for (const std::string& k : {two_layer_key, full_key})
                {
                    if (auto it = cit->second.characters.find(k);
                        it != cit->second.characters.end() && !it->second.empty())
                        return it->second;
                }
            }
        }
        for (const std::string& k : {full_key, two_layer_key})
        {
            if (auto it = unified.root.characters.find(k);
                it != unified.root.characters.end() && !it->second.empty())
                return it->second;
        }
        if (!meta_display.empty())
            return meta_display;
        for (const std::string& k : {full_key, two_layer_key})
        {
            if (auto it = legacy_char_names.find(k);
                it != legacy_char_names.end() && !it->second.empty())
                return it->second;
        }
        return {};
    };

    std::vector<RawCharacterRecord> records;
    if (fs::exists(characters_dir))
    {
        for (const auto& d1_entry : fs::directory_iterator(characters_dir))
        {
            if (!d1_entry.is_directory())
                continue;
            const fs::path d1_path = d1_entry.path();
            const std::string d1_name = d1_path.filename().string();
            if (d1_name == "audio")
                continue;
            const bool d1_explicit_category =
                unified.categories.contains(d1_name) || fs::exists(d1_path / "names.json") ||
                fs::exists(d1_path / "category.json");

            for (const auto& d2_entry : fs::directory_iterator(d1_path))
            {
                if (!d2_entry.is_directory())
                    continue;
                const fs::path d2_path = d2_entry.path();
                const std::string d2_name = d2_path.filename().string();
                if (d2_name == "audio")
                    continue;

                const fs::path d2_model = d2_path / "model.nkm";
                const fs::path d2_session = d2_path / "session.nks.json";
                if (fs::exists(d2_model) && fs::exists(d2_session))
                {
                    // 二级目录模型：若父目录是已注册大类，则视为该大类下的独立单套模型；否则兼容旧版无大类目录结构。
                    RawCharacterRecord rec;
                    const auto meta = read_variant_meta(d2_path / "meta.json");
                    if (d1_explicit_category)
                    {
                        rec.entry = CharacterEntry{d1_name + "/" + d2_name, d2_model, d2_session,
                                                   d2_path};
                        rec.entry.category_id = d1_name;
                        rec.entry.role_directory =
                            fs::exists(d1_path / "audio") ? d1_path : d2_path;
                        rec.group_id = d2_name;
                        rec.variant_id = d2_name;
                        rec.standalone = true;
                        rec.entry.display_name = resolve_character_display(
                            d1_name, d2_name, rec.entry.name, meta.display_name);
                        if (rec.entry.display_name.empty())
                            rec.entry.display_name = resolve_group_title(d1_name, d2_name);
                    }
                    else
                    {
                        const std::string two_layer = d1_name + "/" + d2_name;
                        rec.entry = CharacterEntry{two_layer, d2_model, d2_session, d2_path};
                        rec.entry.category_id.clear();
                        rec.entry.role_directory = d1_path;
                        rec.group_id = d1_name;
                        rec.variant_id = d2_name;
                        rec.standalone = false;
                        rec.entry.display_name =
                            resolve_character_display({}, two_layer, two_layer, meta.display_name);
                        if (rec.entry.display_name.empty())
                            rec.entry.display_name = two_layer;
                    }
                    rec.entry.cutoff_y = meta.cutoff_y;
                    rec.entry.has_cutoff = meta.has_cutoff;
                    rec.entry.hidden = meta.hidden;
                    rec.entry.order = meta.order;
                    records.push_back(std::move(rec));
                    continue;
                }

                // 三级目录模型：characters/<大类>/<角色>/<服装>/{model.nkm, session.nks.json}
                for (const auto& d3_entry : fs::directory_iterator(d2_path))
                {
                    if (!d3_entry.is_directory())
                        continue;
                    const fs::path d3_path = d3_entry.path();
                    const std::string d3_name = d3_path.filename().string();
                    if (d3_name == "audio")
                        continue;
                    const fs::path d3_model = d3_path / "model.nkm";
                    const fs::path d3_session = d3_path / "session.nks.json";
                    if (!fs::exists(d3_model) || !fs::exists(d3_session))
                        continue;

                    RawCharacterRecord rec;
                    const std::string two_layer = d2_name + "/" + d3_name;
                    const std::string full_name = d1_name + "/" + two_layer;
                    const auto meta = read_variant_meta(d3_path / "meta.json");
                    rec.entry = CharacterEntry{full_name, d3_model, d3_session, d3_path};
                    rec.entry.category_id = d1_name;
                    rec.entry.role_directory = d2_path;
                    rec.entry.cutoff_y = meta.cutoff_y;
                    rec.entry.has_cutoff = meta.has_cutoff;
                    rec.entry.hidden = meta.hidden;
                    rec.entry.order = meta.order;
                    rec.group_id = d2_name;
                    rec.variant_id = d3_name;
                    rec.standalone = false;
                    rec.entry.display_name = resolve_character_display(
                        d1_name, two_layer, full_name, meta.display_name);
                    if (rec.entry.display_name.empty())
                        rec.entry.display_name = full_name;
                    records.push_back(std::move(rec));
                }
            }
        }
    }

    std::sort(records.begin(), records.end(),
              [](const RawCharacterRecord& a, const RawCharacterRecord& b)
              {
                  if (a.entry.category_id != b.entry.category_id)
                      return a.entry.category_id < b.entry.category_id;
                  if (a.group_id != b.group_id)
                      return a.group_id < b.group_id;
                  if (a.entry.order != b.entry.order)
                      return a.entry.order < b.entry.order;
                  return a.entry.name < b.entry.name;
              });

    catalog.characters.reserve(records.size());
    std::unordered_map<std::string, std::size_t> char_cat_index;
    std::unordered_map<std::string, std::size_t> char_group_index;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        auto& rec = records[i];
        catalog.characters.push_back(rec.entry);
        const auto& ch = catalog.characters.back();
        if (ch.hidden)
            continue;

        const std::string& cat_id = ch.category_id;
        auto [cat_it, cat_inserted] =
            char_cat_index.try_emplace(cat_id, catalog.character_categories.size());
        if (cat_inserted)
        {
            CharacterCategory cat;
            cat.id = cat_id;
            cat.title = resolve_category_title(cat_id);
            catalog.character_categories.push_back(std::move(cat));
        }

        const std::string group_key = cat_id + "\n" + rec.group_id;
        auto [grp_it, grp_inserted] =
            char_group_index.try_emplace(group_key, catalog.character_groups.size());
        if (grp_inserted)
        {
            CharacterGroup grp;
            grp.id = rec.group_id;
            grp.category_id = cat_id;
            grp.title = resolve_group_title(cat_id, rec.group_id);
            grp.standalone = rec.standalone;
            const std::size_t g_idx = catalog.character_groups.size();
            catalog.character_groups.push_back(std::move(grp));
            catalog.character_categories[cat_it->second].group_indices.push_back(g_idx);
        }
        else if (!rec.standalone)
        {
            catalog.character_groups[grp_it->second].standalone = false;
        }

        auto& group = catalog.character_groups[grp_it->second];
        const std::string sub_label =
            (ch.display_name != ch.name && !ch.display_name.empty()) ? ch.display_name
                                                                     : rec.variant_id;
        group.items.push_back({static_cast<int>(i), ch.name, sub_label, rec.variant_id});
    }

    if (!fs::exists(backgrounds_dir))
        return catalog;

    const auto scan_background_scope = [&](const std::string& cat_id, const fs::path& scope_dir)
    {
        const auto legacy_bg_names = load_zh_cn_dict(scope_dir / "background.json");
        std::unordered_map<std::string, fs::path> static_files;
        for (const auto& entry : fs::directory_iterator(scope_dir))
        {
            if (!entry.is_regular_file())
                continue;
            const fs::path path = entry.path();
            const std::string ext = path.extension().string();
            if (!is_bg_texture_extension(ext))
                continue;
            const std::string stem = path.stem().string();
            auto it = static_files.find(stem);
            if (it == static_files.end() || is_bc7_extension(ext))
                static_files[stem] = path;
        }

        for (const auto& [stem, path] : static_files)
        {
            std::string display;
            if (!cat_id.empty())
            {
                if (auto cit = unified.categories.find(cat_id); cit != unified.categories.end())
                    display = lookup_background_name(cit->second.backgrounds, stem);
            }
            if (display.empty())
                display = lookup_background_name(unified.root.backgrounds, stem);
            if (display.empty())
                display = lookup_background_name(legacy_bg_names, stem);
            if (display.empty())
                display = stem;

            BackgroundEntry bg{cat_id.empty() ? stem : (cat_id + "/" + stem), std::move(display),
                               path};
            bg.category_id = cat_id;
            catalog.backgrounds.push_back(std::move(bg));
        }

        const fs::path dynamic_dir = scope_dir / "dynamic";
        if (!fs::exists(dynamic_dir) || !fs::is_directory(dynamic_dir))
            return;

        const auto legacy_dyn_names = load_zh_cn_dict(dynamic_dir / "background.json");
        const DynamicScheduleConfig fallback_sched = default_dynamic_schedule();
        const DynamicScheduleConfig* scope_sched = &fallback_sched;
        if (unified.root.has_dynamic_schedule)
            scope_sched = &unified.root.dynamic_schedule;
        if (!cat_id.empty())
        {
            if (auto cit = unified.categories.find(cat_id);
                cit != unified.categories.end() && cit->second.has_dynamic_schedule)
            {
                scope_sched = &cit->second.dynamic_schedule;
            }
        }

        for (const auto& group_entry : fs::directory_iterator(dynamic_dir))
        {
            if (!group_entry.is_directory())
                continue;
            const fs::path group_dir = group_entry.path();
            const std::string group_id = group_dir.filename().string();

            // 优先使用统一外置的 dynamic_schedule（根级或大类级），同时向下兼容单目录局部 config.json 特例覆盖。
            DynamicScheduleConfig local_sched;
            const DynamicScheduleConfig* active_sched = scope_sched;
            Json cj;
            if (read_json_file(group_dir / "config.json", cj))
            {
                if (!parse_dynamic_schedule_object(cj, local_sched))
                    continue;
                active_sched = &local_sched;
            }

            BackgroundEntry bg;
            bg.name = cat_id.empty() ? group_id : (cat_id + "/" + group_id);
            bg.category_id = cat_id;
            bg.type = BackgroundType::Dynamic;
            bg.transition_seconds = active_sched->transition_seconds;

            if (!cat_id.empty())
            {
                if (auto cit = unified.categories.find(cat_id); cit != unified.categories.end())
                {
                    if (auto dit = cit->second.dynamic_backgrounds.find(group_id);
                        dit != cit->second.dynamic_backgrounds.end() && !dit->second.empty())
                        bg.display_name = dit->second;
                    else if (auto bit = cit->second.backgrounds.find(group_id);
                             bit != cit->second.backgrounds.end() && !bit->second.empty())
                        bg.display_name = bit->second;
                }
            }
            if (bg.display_name.empty())
            {
                if (auto it_dyn = unified.root.dynamic_backgrounds.find(group_id);
                    it_dyn != unified.root.dynamic_backgrounds.end() && !it_dyn->second.empty())
                    bg.display_name = it_dyn->second;
                else if (auto it_bg = unified.root.backgrounds.find(group_id);
                         it_bg != unified.root.backgrounds.end() && !it_bg->second.empty())
                    bg.display_name = it_bg->second;
                else if (auto it_leg = legacy_dyn_names.find(group_id);
                         it_leg != legacy_dyn_names.end() && !it_leg->second.empty())
                    bg.display_name = it_leg->second;
                else
                    bg.display_name = group_id;
            }

            bool all_phases_present = !active_sched->phases.empty();
            for (const auto& phase : active_sched->phases)
            {
                fs::path img_path = resolve_dynamic_phase_image(group_dir, phase.image);
                if (img_path.empty())
                {
                    all_phases_present = false;
                    break;
                }
                BackgroundPhase bp;
                bp.image = std::move(img_path);
                bp.start_minutes = phase.start_minutes;
                bg.phases.push_back(std::move(bp));
            }
            if (!all_phases_present || bg.phases.empty())
                continue;
            std::sort(bg.phases.begin(), bg.phases.end(),
                      [](const auto& a, const auto& b) { return a.start_minutes < b.start_minutes; });
            catalog.backgrounds.push_back(std::move(bg));
        }
    };

    // 扫描根级（兼容旧测试夹具）与大类级 backgrounds/<category_id>/ 目录。
    scan_background_scope({}, backgrounds_dir);
    for (const auto& sub : fs::directory_iterator(backgrounds_dir))
    {
        if (!sub.is_directory())
            continue;
        const std::string cat_id = sub.path().filename().string();
        if (cat_id == "dynamic")
            continue;
        scan_background_scope(cat_id, sub.path());
    }

    std::sort(catalog.backgrounds.begin(), catalog.backgrounds.end(),
              [](const BackgroundEntry& a, const BackgroundEntry& b)
              {
                  if (a.category_id != b.category_id)
                      return a.category_id < b.category_id;
                  return a.name < b.name;
              });

    std::unordered_map<std::string, std::size_t> bg_cat_index;
    for (std::size_t i = 0; i < catalog.backgrounds.size(); ++i)
    {
        const auto& bg = catalog.backgrounds[i];
        auto [it, inserted] =
            bg_cat_index.try_emplace(bg.category_id, catalog.background_categories.size());
        if (inserted)
        {
            BackgroundCategory bcat;
            bcat.id = bg.category_id;
            bcat.title = resolve_category_title(bg.category_id);
            catalog.background_categories.push_back(std::move(bcat));
        }
        auto& bcat = catalog.background_categories[it->second];
        if (bg.type == BackgroundType::Dynamic)
            bcat.dynamic_indices.push_back(static_cast<int>(i));
        else
            bcat.static_indices.push_back(static_cast<int>(i));
    }

    return catalog;
}

const CharacterEntry* AssetCatalog::find_character(const std::string& name) const
{
    if (name.empty())
        return nullptr;
    for (const auto& c : characters)
        if (c.name == name)
            return &c;
    // 无损兼容升级前旧版 panel.json 中未带大类前缀的 "vanilla/pajama" 路径。
    const std::string suffix = "/" + name;
    for (const auto& c : characters)
        if (c.name.size() > suffix.size() &&
            c.name.compare(c.name.size() - suffix.size(), suffix.size(), suffix) == 0)
            return &c;
    return nullptr;
}

const BackgroundEntry* AssetCatalog::find_background(const std::string& name) const
{
    if (name.empty())
        return nullptr;
    for (const auto& b : backgrounds)
        if (b.name == name)
            return &b;
    // 无损兼容升级前旧版 panel.json 中未带大类前缀的 "BG_07A" 背景名。
    const std::string suffix = "/" + name;
    for (const auto& b : backgrounds)
        if (b.name.size() > suffix.size() &&
            b.name.compare(b.name.size() - suffix.size(), suffix.size(), suffix) == 0)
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
