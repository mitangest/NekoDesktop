#include <nekomote/ui/menu.hpp>

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace nekomote::ui
{

namespace
{
constexpr float kDrawerHeaderHeight = 42.0f;
constexpr float kSubDrawerHeaderHeight = 36.0f;
constexpr float kGroupDrawerHeaderHeight = 34.0f;
constexpr float kDrawerItemHeight = 34.0f;
constexpr float kSectionHeaderHeight = 30.0f;
constexpr float kRadioRowHeight = 32.0f;
constexpr float kSwitchRowHeight = 34.0f;
constexpr float kSliderRowHeight = 50.0f;
constexpr float kSidebarHeaderHeight = 44.0f;
constexpr float kFooterHeight = 34.0f;
constexpr float kSidebarMaxHeightRatio = 4.0f / 5.0f;

constexpr int kCharacterDrawerIndex = 0;
constexpr int kBackgroundDrawerIndex = 1;
constexpr int kSettingsDrawerIndex = 2;

constexpr const char* kPanelHeaderTitle = "NekoDesktop";
constexpr const char* kPanelFooterLabel = "NekoDesktop v0.9.02 · mitang";

// 固定简体中文界面文案。
constexpr const char* kCharacterDrawer = "角色选择";
constexpr const char* kBackgroundDrawer = "背景选择";
constexpr const char* kSettingsDrawer = "设置";
constexpr const char* kAdaptiveFpsSection = "自适应帧率";
constexpr const char* kMinFpsLabel = "最低帧率";
constexpr const char* kCharacterSection = "角色";
constexpr const char* kLockTransform = "锁定人物位置与大小";
constexpr const char* kMute = "关闭声音";
constexpr const char* kVolume = "音量";
constexpr const char* kResetPosition = "重设角色位置";
constexpr const char* kStaticBg = "固定背景";
constexpr const char* kDynamicBg = "动态背景";
constexpr const char* kFpsDisplay = "帧数显示";
constexpr const char* kEnableFps = "开启帧数显示";
constexpr const char* kFpsPosition = "帧数显示位置";
constexpr const char* kCorners[4] = {"左上角", "右上角", "左下角", "右下角"};
constexpr const char* kOutputSection = "显示屏幕";
constexpr const char* kPrimaryBadge = "主屏";
constexpr const char* kGpuSection = "渲染显卡";
constexpr const char* kAutoGpu = "自动选择";
constexpr const char* kDefaultBadge = "默认";
constexpr const char* kDebugSection = "调试";
constexpr const char* kEnableDebug = "开启 DeBUG 日志";
constexpr const char* kExitApp = "退出程序";

bool group_contains_character(const application::CharacterGroup& group, int char_idx) noexcept
{
    if (char_idx < 0)
        return false;
    for (const auto& item : group.items)
        if (item.character_index == char_idx)
            return true;
    return false;
}

bool category_contains_character(const application::AssetCatalog& catalog,
                                 const application::CharacterCategory& cat, int char_idx) noexcept
{
    if (char_idx < 0)
        return false;
    for (std::size_t g_idx : cat.group_indices)
        if (g_idx < catalog.character_groups.size() &&
            group_contains_character(catalog.character_groups[g_idx], char_idx))
            return true;
    return false;
}

bool bg_category_contains(const application::BackgroundCategory& bcat, int active_bg) noexcept
{
    if (active_bg < 0)
        return false;
    const auto match = [active_bg](int idx) { return idx == active_bg; };
    return std::any_of(bcat.static_indices.begin(), bcat.static_indices.end(), match) ||
           std::any_of(bcat.dynamic_indices.begin(), bcat.dynamic_indices.end(), match);
}
} // namespace

bool prepare_menu_text(FontMetrics& font, const application::AssetCatalog& catalog,
                       std::span<const HostChoice> outputs, std::span<const HostChoice> gpus)
{
    std::string text;
    text.reserve(1024);
    text += kPanelHeaderTitle;
    text += ' ';
    text += kPanelFooterLabel;
    text += " ∞ 0123456789% . : ： · ()+-_/\\ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz ";

    const auto append = [&text](const auto& value)
    {
        text += value;
        text += ' ';
    };
    for (const auto* label : {kCharacterDrawer,    kBackgroundDrawer,   kSettingsDrawer,
                              kAdaptiveFpsSection, kMinFpsLabel,        "FPS",
                              kCharacterSection,   kLockTransform,      kMute,
                              kVolume,             kResetPosition,      kStaticBg,
                              kDynamicBg,          kFpsDisplay,         kEnableFps,
                              kFpsPosition,        kCorners[0],         kCorners[1],
                              kCorners[2],         kCorners[3],         kOutputSection,
                              kPrimaryBadge,       kGpuSection,         kAutoGpu,
                              kDefaultBadge,       kDebugSection,       kEnableDebug,
                              kExitApp})
        append(label);
    for (const auto& item : outputs)
    {
        append(item.label);
        if (!item.badge.empty() && item.badge != "@primary")
            append(item.badge);
    }
    for (const auto& item : gpus)
    {
        append(item.label);
        if (!item.badge.empty())
            append(item.badge);
    }
    for (const auto& cat : catalog.character_categories)
        if (!cat.title.empty())
            append(cat.title);
    for (const auto& group : catalog.character_groups)
    {
        append(group.title);
        for (const auto& item : group.items)
            append(item.display_name);
    }
    for (const auto& bcat : catalog.background_categories)
        if (!bcat.title.empty())
            append(bcat.title);
    for (const auto& background : catalog.backgrounds)
        append(background.display_name);
    return font.prepare_text(text.c_str());
}

void build_sidebar(Context& ctx, Painter& painter, const application::AssetCatalog& catalog,
                   application::WallpaperController& controller, MenuState& menu, int output_height)
{
    auto& sidebar = menu.sidebar;
    if (!sidebar.open || sidebar.expanded_drawer != kSettingsDrawerIndex)
    {
        menu.volume_dragging = false;
        menu.min_fps_dragging = false;
    }
    if (sidebar.animation <= 0.001f)
        return;

    const Style style;
    const float sidebar_alpha = std::clamp(sidebar.animation, 0.0f, 1.0f);
    painter.set_global_alpha(sidebar_alpha);

    const auto measure_character_group = [&](std::size_t g_idx, bool group_open) -> float
    {
        if (g_idx >= catalog.character_groups.size())
            return 0.0f;
        const auto& group = catalog.character_groups[g_idx];
        if (group.standalone && group.items.size() == 1)
            return kDrawerItemHeight;
        float h = kGroupDrawerHeaderHeight;
        if (group_open)
            h += static_cast<float>(group.items.size()) * kDrawerItemHeight;
        return h;
    };

    float content_scrollable_h = 0.0f;

    // 1. 顶层“角色选择”抽屉高度计算
    content_scrollable_h += kDrawerHeaderHeight;
    if (sidebar.expanded_drawer == kCharacterDrawerIndex)
    {
        if (!catalog.character_categories.empty())
        {
            for (std::size_t c = 0; c < catalog.character_categories.size(); ++c)
            {
                const auto& cat = catalog.character_categories[c];
                if (cat.id.empty())
                {
                    for (std::size_t g_idx : cat.group_indices)
                    {
                        const bool grp_open =
                            (sidebar.expanded_char_group == static_cast<int>(g_idx));
                        content_scrollable_h += measure_character_group(g_idx, grp_open);
                    }
                }
                else
                {
                    content_scrollable_h += kSubDrawerHeaderHeight;
                    if (sidebar.expanded_char_category == static_cast<int>(c))
                    {
                        for (std::size_t g_idx : cat.group_indices)
                        {
                            const bool grp_open =
                                (sidebar.expanded_char_group == static_cast<int>(g_idx));
                            content_scrollable_h += measure_character_group(g_idx, grp_open);
                        }
                    }
                }
            }
        }
        else
        {
            for (std::size_t g_idx = 0; g_idx < catalog.character_groups.size(); ++g_idx)
            {
                const bool grp_open = (sidebar.expanded_char_group == static_cast<int>(g_idx));
                content_scrollable_h += measure_character_group(g_idx, grp_open);
            }
        }
    }

    // 2. 顶层“背景选择”抽屉高度计算
    content_scrollable_h += kDrawerHeaderHeight;
    if (sidebar.expanded_drawer == kBackgroundDrawerIndex)
    {
        if (!catalog.background_categories.empty())
        {
            for (std::size_t bc = 0; bc < catalog.background_categories.size(); ++bc)
            {
                const auto& bcat = catalog.background_categories[bc];
                const bool bcat_open =
                    bcat.id.empty() || (sidebar.expanded_bg_category == static_cast<int>(bc));
                if (!bcat.id.empty())
                    content_scrollable_h += kSubDrawerHeaderHeight;
                if (bcat_open)
                {
                    if (!bcat.static_indices.empty())
                        content_scrollable_h +=
                            kSectionHeaderHeight +
                            static_cast<float>(bcat.static_indices.size()) * kRadioRowHeight;
                    if (!bcat.dynamic_indices.empty())
                        content_scrollable_h +=
                            kSectionHeaderHeight +
                            static_cast<float>(bcat.dynamic_indices.size()) * kRadioRowHeight;
                }
            }
        }
        else if (!catalog.backgrounds.empty())
        {
            std::size_t static_bg_count = 0, dynamic_bg_count = 0;
            for (const auto& bg : catalog.backgrounds)
                if (bg.type == application::BackgroundType::Dynamic)
                    ++dynamic_bg_count;
                else
                    ++static_bg_count;
            if (static_bg_count > 0)
                content_scrollable_h +=
                    kSectionHeaderHeight + static_cast<float>(static_bg_count) * kRadioRowHeight;
            if (dynamic_bg_count > 0)
                content_scrollable_h +=
                    kSectionHeaderHeight + static_cast<float>(dynamic_bg_count) * kRadioRowHeight;
        }
    }

    // 3. 顶层“设置”抽屉高度计算
    content_scrollable_h += kDrawerHeaderHeight;
    if (sidebar.expanded_drawer == kSettingsDrawerIndex)
    {
        if (!menu.outputs.empty())
            content_scrollable_h +=
                kSectionHeaderHeight + static_cast<float>(menu.outputs.size()) * kRadioRowHeight;
        if (menu.show_auto_gpu || !menu.gpus.empty())
        {
            const std::size_t gpu_rows = (menu.show_auto_gpu ? 1U : 0U) + menu.gpus.size();
            content_scrollable_h +=
                kSectionHeaderHeight + static_cast<float>(gpu_rows) * kRadioRowHeight;
        }
        content_scrollable_h += kSectionHeaderHeight + kSwitchRowHeight;
        if (controller.config().show_fps)
            content_scrollable_h += kSectionHeaderHeight + 4.0f * kRadioRowHeight;
        content_scrollable_h += kSectionHeaderHeight + kSliderRowHeight;
        content_scrollable_h +=
            kSectionHeaderHeight + 2.0f * kSwitchRowHeight + kSwitchRowHeight + kSliderRowHeight;
        content_scrollable_h += kSectionHeaderHeight + kSwitchRowHeight;
    }
    if (menu.can_exit)
        content_scrollable_h += kDrawerHeaderHeight;

    const float max_sidebar_h =
        std::max(0.0f, static_cast<float>(output_height)) * kSidebarMaxHeightRatio;
    const float content_total_h = kSidebarHeaderHeight + content_scrollable_h + kFooterHeight;
    sidebar.height = std::min(max_sidebar_h, content_total_h);
    ctx.validate_sidebar_position(sidebar);
    const float sidebar_x = sidebar.x;
    const float sidebar_y = sidebar.y;

    const float header_h = std::min(kSidebarHeaderHeight, sidebar.height);
    const float footer_h = std::min(kFooterHeight, sidebar.height - header_h);
    const float clip_y = sidebar_y + header_h;
    const float clip_h = std::max(0.0f, sidebar.height - header_h - footer_h);
    const float footer_top = clip_y + clip_h;
    const float max_scroll = clip_h > 0.0f ? std::max(0.0f, content_scrollable_h - clip_h) : 0.0f;
    if (clip_h > 0.0f && ctx.mouse_in_rect(sidebar_x, clip_y, sidebar.width, clip_h))
        sidebar.scroll_y -= ctx.scroll_delta() * kRadioRowHeight;
    sidebar.scroll_y = std::clamp(sidebar.scroll_y, 0.0f, max_scroll);

    painter.draw_rounded_rect(sidebar_x, sidebar_y, sidebar.width, sidebar.height,
                              style.corner_radius, style.panel_bg, style.accent, 2.0f);
    if (header_h > 0.0f)
    {
        painter.push_clip_rect(sidebar_x, sidebar_y, sidebar.width, header_h);
        ctx.sidebar_header(sidebar, kPanelHeaderTitle, style);
        painter.pop_clip_rect();
    }
    if (footer_h > 0.0f)
    {
        // 底部分隔线贴合面板边缘，单行定制标识保留水平内边距并居中显示。
        painter.push_clip_rect(sidebar_x, footer_top, sidebar.width, footer_h);
        ctx.divider_line(sidebar_x, footer_top, sidebar.width, style);
        painter.pop_clip_rect();
        painter.push_clip_rect(sidebar_x + style.padding, footer_top,
                               std::max(0.0f, sidebar.width - 2.0f * style.padding), footer_h);
        auto* font = painter.font();
        const float ftw = font ? font->text_width(kPanelFooterLabel, 12.0f) : 168.0f;
        ctx.label(kPanelFooterLabel, sidebar_x + (sidebar.width - ftw) * 0.5f, footer_top + 10.0f,
                  12.0f, style.text);
        painter.pop_clip_rect();
    }
    if (clip_h <= 0.0f)
    {
        menu.volume_dragging = false;
        menu.min_fps_dragging = false;
        painter.set_global_alpha(1.0f);
        return;
    }

    painter.push_clip_rect(sidebar_x, clip_y, sidebar.width, clip_h);
    ctx.set_input_clip_rect(sidebar_x, clip_y, sidebar.width, clip_h);

    float curr_y = clip_y - sidebar.scroll_y;
    const auto is_row_visible = [&](float row_y, float row_h)
    { return row_y + row_h > clip_y && row_y < clip_y + clip_h; };

    const int current_char = controller.current_character_index();

    const auto draw_character_group = [&](std::size_t g_idx, float group_indent, float item_indent)
    {
        if (g_idx >= catalog.character_groups.size())
            return;
        const auto& group = catalog.character_groups[g_idx];
        if (group.standalone && group.items.size() == 1)
        {
            const auto& item = group.items.front();
            if (is_row_visible(curr_y, kDrawerItemHeight))
            {
                const bool selected = (item.character_index == current_char);
                if (ctx.drawer_item(item.display_name.c_str(), selected, group_indent, sidebar_x,
                                    curr_y, sidebar.width, kDrawerItemHeight, style))
                    controller.request_switch_character(item.character_index);
            }
            curr_y += kDrawerItemHeight;
            return;
        }

        const bool grp_open = (sidebar.expanded_char_group == static_cast<int>(g_idx));
        const bool grp_active = group_contains_character(group, current_char);
        if (is_row_visible(curr_y, kGroupDrawerHeaderHeight))
        {
            if (ctx.sub_drawer_header(group.title.c_str(), grp_open, grp_active, group_indent,
                                      sidebar_x, curr_y, sidebar.width, kGroupDrawerHeaderHeight,
                                      style))
                sidebar.expanded_char_group = grp_open ? -1 : static_cast<int>(g_idx);
        }
        curr_y += kGroupDrawerHeaderHeight;
        if (grp_open)
        {
            for (const auto& item : group.items)
            {
                if (is_row_visible(curr_y, kDrawerItemHeight))
                {
                    const bool selected = (item.character_index == current_char);
                    if (ctx.drawer_item(item.display_name.c_str(), selected, item_indent, sidebar_x,
                                        curr_y, sidebar.width, kDrawerItemHeight, style))
                        controller.request_switch_character(item.character_index);
                }
                curr_y += kDrawerItemHeight;
            }
        }
    };

    // 1. 顶层抽屉：角色选择 -> 大类（如 nekopara）-> 角色 -> 服装
    const bool is_char_open = (sidebar.expanded_drawer == kCharacterDrawerIndex);
    if (is_row_visible(curr_y, kDrawerHeaderHeight))
    {
        if (ctx.drawer_header(kCharacterDrawer, is_char_open, sidebar_x, curr_y, sidebar.width,
                              kDrawerHeaderHeight, style))
            sidebar.expanded_drawer = is_char_open ? -1 : kCharacterDrawerIndex;
    }
    curr_y += kDrawerHeaderHeight;
    if (is_char_open)
    {
        if (!catalog.character_categories.empty())
        {
            for (std::size_t c = 0; c < catalog.character_categories.size(); ++c)
            {
                const auto& cat = catalog.character_categories[c];
                if (cat.id.empty())
                {
                    for (std::size_t g_idx : cat.group_indices)
                        draw_character_group(g_idx, 24.0f, 38.0f);
                }
                else
                {
                    const bool cat_open = (sidebar.expanded_char_category == static_cast<int>(c));
                    const bool cat_active = category_contains_character(catalog, cat, current_char);
                    if (is_row_visible(curr_y, kSubDrawerHeaderHeight))
                    {
                        if (ctx.sub_drawer_header(cat.title.c_str(), cat_open, cat_active, 24.0f,
                                                  sidebar_x, curr_y, sidebar.width,
                                                  kSubDrawerHeaderHeight, style))
                        {
                            sidebar.expanded_char_category = cat_open ? -1 : static_cast<int>(c);
                            sidebar.expanded_char_group = -1;
                        }
                    }
                    curr_y += kSubDrawerHeaderHeight;
                    if (cat_open)
                    {
                        for (std::size_t g_idx : cat.group_indices)
                            draw_character_group(g_idx, 34.0f, 46.0f);
                    }
                }
            }
        }
        else
        {
            for (std::size_t g_idx = 0; g_idx < catalog.character_groups.size(); ++g_idx)
                draw_character_group(g_idx, 24.0f, 38.0f);
        }
    }

    // 2. 顶层抽屉：背景选择 -> 大类（如 nekopara）-> 固定背景 / 动态背景
    const bool is_bg_open = (sidebar.expanded_drawer == kBackgroundDrawerIndex);
    if (is_row_visible(curr_y, kDrawerHeaderHeight))
    {
        if (ctx.drawer_header(kBackgroundDrawer, is_bg_open, sidebar_x, curr_y, sidebar.width,
                              kDrawerHeaderHeight, style))
            sidebar.expanded_drawer = is_bg_open ? -1 : kBackgroundDrawerIndex;
    }
    curr_y += kDrawerHeaderHeight;
    if (is_bg_open)
    {
        const int active_bg =
            controller.has_background() ? controller.current_background_index() : -1;
        const auto draw_bg_index_list = [&](const std::vector<int>& indices, const char* header)
        {
            if (indices.empty())
                return;
            if (is_row_visible(curr_y, kSectionHeaderHeight))
                ctx.section_header(header, sidebar_x, curr_y, sidebar.width, kSectionHeaderHeight,
                                   style);
            curr_y += kSectionHeaderHeight;
            for (int b_idx : indices)
            {
                if (b_idx < 0 || static_cast<std::size_t>(b_idx) >= catalog.backgrounds.size())
                    continue;
                const auto& bg = catalog.backgrounds[static_cast<std::size_t>(b_idx)];
                if (is_row_visible(curr_y, kRadioRowHeight))
                {
                    const bool selected = (b_idx == active_bg);
                    if (ctx.radio_row(bg.display_name.c_str(), "", selected, sidebar_x, curr_y,
                                      sidebar.width, kRadioRowHeight, style))
                    {
                        if (selected)
                            controller.request_clear_background();
                        else
                            controller.request_switch_background(b_idx);
                    }
                }
                curr_y += kRadioRowHeight;
            }
        };

        if (!catalog.background_categories.empty())
        {
            for (std::size_t bc = 0; bc < catalog.background_categories.size(); ++bc)
            {
                const auto& bcat = catalog.background_categories[bc];
                if (bcat.id.empty())
                {
                    draw_bg_index_list(bcat.static_indices, kStaticBg);
                    draw_bg_index_list(bcat.dynamic_indices, kDynamicBg);
                }
                else
                {
                    const bool bcat_open = (sidebar.expanded_bg_category == static_cast<int>(bc));
                    const bool bcat_active = bg_category_contains(bcat, active_bg);
                    if (is_row_visible(curr_y, kSubDrawerHeaderHeight))
                    {
                        if (ctx.sub_drawer_header(bcat.title.c_str(), bcat_open, bcat_active, 24.0f,
                                                  sidebar_x, curr_y, sidebar.width,
                                                  kSubDrawerHeaderHeight, style))
                            sidebar.expanded_bg_category = bcat_open ? -1 : static_cast<int>(bc);
                    }
                    curr_y += kSubDrawerHeaderHeight;
                    if (bcat_open)
                    {
                        draw_bg_index_list(bcat.static_indices, kStaticBg);
                        draw_bg_index_list(bcat.dynamic_indices, kDynamicBg);
                    }
                }
            }
        }
        else if (!catalog.backgrounds.empty())
        {
            std::vector<int> static_idx, dynamic_idx;
            for (std::size_t b = 0; b < catalog.backgrounds.size(); ++b)
            {
                if (catalog.backgrounds[b].type == application::BackgroundType::Dynamic)
                    dynamic_idx.push_back(static_cast<int>(b));
                else
                    static_idx.push_back(static_cast<int>(b));
            }
            draw_bg_index_list(static_idx, kStaticBg);
            draw_bg_index_list(dynamic_idx, kDynamicBg);
        }
    }

    // 3. 顶层抽屉：设置
    const bool is_settings_open = (sidebar.expanded_drawer == kSettingsDrawerIndex);
    if (is_row_visible(curr_y, kDrawerHeaderHeight))
    {
        if (ctx.drawer_header(kSettingsDrawer, is_settings_open, sidebar_x, curr_y, sidebar.width,
                              kDrawerHeaderHeight, style))
            sidebar.expanded_drawer = is_settings_open ? -1 : kSettingsDrawerIndex;
    }
    curr_y += kDrawerHeaderHeight;
    if (is_settings_open)
    {
        if (!menu.outputs.empty())
        {
            if (is_row_visible(curr_y, kSectionHeaderHeight))
                ctx.section_header(kOutputSection, sidebar_x, curr_y, sidebar.width,
                                   kSectionHeaderHeight, style);
            curr_y += kSectionHeaderHeight;
            for (std::size_t i = 0; i < menu.outputs.size(); ++i)
            {
                const auto& out = menu.outputs[i];
                if (is_row_visible(curr_y, kRadioRowHeight))
                {
                    const bool selected = (menu.active_output == out.id);
                    const char* badge =
                        out.badge == "@primary" ? kPrimaryBadge : out.badge.c_str();
                    if (ctx.radio_row(out.label.c_str(), badge, selected, sidebar_x, curr_y,
                                      sidebar.width, kRadioRowHeight, style))
                    {
                        menu.selected_output_index = static_cast<int>(i);
                        controller.config().preferred_output = out.id;
                        if (!controller.no_save())
                            controller.save_config(controller.config_path());
                    }
                }
                curr_y += kRadioRowHeight;
            }
        }

        if (menu.show_auto_gpu || !menu.gpus.empty())
        {
            if (is_row_visible(curr_y, kSectionHeaderHeight))
                ctx.section_header(kGpuSection, sidebar_x, curr_y, sidebar.width,
                                   kSectionHeaderHeight, style);
            curr_y += kSectionHeaderHeight;
            if (menu.show_auto_gpu)
            {
                if (is_row_visible(curr_y, kRadioRowHeight))
                {
                    const bool selected = menu.active_gpu.empty();
                    if (ctx.radio_row(kAutoGpu, kDefaultBadge, selected, sidebar_x, curr_y,
                                      sidebar.width, kRadioRowHeight, style))
                    {
                        menu.selected_gpu_index = -1;
                        controller.config().preferred_gpu.clear();
                        if (!controller.no_save())
                            controller.save_config(controller.config_path());
                    }
                }
                curr_y += kRadioRowHeight;
            }
            for (std::size_t i = 0; i < menu.gpus.size(); ++i)
            {
                const auto& gpu = menu.gpus[i];
                if (is_row_visible(curr_y, kRadioRowHeight))
                {
                    const bool selected = (menu.active_gpu == gpu.id);
                    if (ctx.radio_row(gpu.label.c_str(), gpu.badge.c_str(), selected, sidebar_x,
                                      curr_y, sidebar.width, kRadioRowHeight, style))
                    {
                        menu.selected_gpu_index = static_cast<int>(i);
                        controller.config().preferred_gpu = gpu.id;
                        if (!controller.no_save())
                            controller.save_config(controller.config_path());
                    }
                }
                curr_y += kRadioRowHeight;
            }
        }

        if (is_row_visible(curr_y, kSectionHeaderHeight))
            ctx.section_header(kAdaptiveFpsSection, sidebar_x, curr_y, sidebar.width,
                               kSectionHeaderHeight, style);
        curr_y += kSectionHeaderHeight;
        if (is_row_visible(curr_y, kSliderRowHeight))
        {
            if (ctx.int_slider_row(kMinFpsLabel, "FPS", menu.min_fps,
                                   application::WallpaperConfig::kMinConfigurableMinFps,
                                   application::WallpaperConfig::kMaxConfigurableMinFps,
                                   menu.min_fps_dragging, sidebar_x, curr_y, sidebar.width,
                                   kSliderRowHeight, style))
            {
                controller.config().min_fps = menu.min_fps;
                if (!controller.no_save())
                    controller.save_config(controller.config_path());
            }
        }
        else
        {
            menu.min_fps_dragging = false;
        }
        curr_y += kSliderRowHeight;

        if (is_row_visible(curr_y, kSectionHeaderHeight))
            ctx.section_header(kFpsDisplay, sidebar_x, curr_y, sidebar.width, kSectionHeaderHeight,
                               style);
        curr_y += kSectionHeaderHeight;
        if (is_row_visible(curr_y, kSwitchRowHeight) &&
            ctx.switch_row(kEnableFps, controller.config().show_fps, sidebar_x, curr_y,
                           sidebar.width, kSwitchRowHeight, style))
        {
            if (!controller.no_save())
                controller.save_config(controller.config_path());
        }
        curr_y += kSwitchRowHeight;
        if (controller.config().show_fps)
        {
            if (is_row_visible(curr_y, kSectionHeaderHeight))
                ctx.section_header(kFpsPosition, sidebar_x, curr_y, sidebar.width,
                                   kSectionHeaderHeight, style);
            curr_y += kSectionHeaderHeight;
            for (int corner = 0; corner < 4; ++corner)
            {
                const auto position = static_cast<application::FpsPosition>(corner);
                if (is_row_visible(curr_y, kRadioRowHeight) &&
                    ctx.radio_row(kCorners[corner], "",
                                  controller.config().fps_position == position, sidebar_x, curr_y,
                                  sidebar.width, kRadioRowHeight, style))
                {
                    controller.config().fps_position = position;
                    if (!controller.no_save())
                        controller.save_config(controller.config_path());
                }
                curr_y += kRadioRowHeight;
            }
        }

        if (is_row_visible(curr_y, kSectionHeaderHeight))
            ctx.section_header(kCharacterSection, sidebar_x, curr_y, sidebar.width,
                               kSectionHeaderHeight, style);
        curr_y += kSectionHeaderHeight;
        if (is_row_visible(curr_y, kSwitchRowHeight))
        {
            if (ctx.switch_row(kLockTransform, menu.locked, sidebar_x, curr_y, sidebar.width,
                               kSwitchRowHeight, style))
            {
                controller.config().lock_transform = menu.locked;
                if (!controller.no_save())
                    controller.save_config(controller.config_path());
            }
        }
        curr_y += kSwitchRowHeight;
        if (is_row_visible(curr_y, kSwitchRowHeight))
        {
            bool is_muted = menu.muted;
            if (ctx.switch_row(kMute, is_muted, sidebar_x, curr_y, sidebar.width, kSwitchRowHeight,
                               style))
            {
                menu.muted = is_muted;
                controller.config().mute = is_muted;
                if (!controller.no_save())
                    controller.save_config(controller.config_path());
            }
        }
        curr_y += kSwitchRowHeight;
        if (is_row_visible(curr_y, kSliderRowHeight))
        {
            if (ctx.slider_row(kVolume, menu.volume, menu.volume_dragging, sidebar_x, curr_y,
                               sidebar.width, kSliderRowHeight, style))
            {
                controller.config().volume = menu.volume;
                if (!controller.no_save())
                    controller.save_config(controller.config_path());
            }
        }
        else
            menu.volume_dragging = false;
        curr_y += kSliderRowHeight;
        if (is_row_visible(curr_y, kSwitchRowHeight))
        {
            if (ctx.reset_button(kResetPosition, sidebar_x, curr_y, sidebar.width, kSwitchRowHeight,
                                 style))
                controller.reset_character_transform();
        }
        curr_y += kSwitchRowHeight;

        if (is_row_visible(curr_y, kSectionHeaderHeight))
            ctx.section_header(kDebugSection, sidebar_x, curr_y, sidebar.width,
                               kSectionHeaderHeight, style);
        curr_y += kSectionHeaderHeight;
        if (is_row_visible(curr_y, kSwitchRowHeight) &&
            ctx.switch_row(kEnableDebug, controller.config().debug_log, sidebar_x, curr_y,
                           sidebar.width, kSwitchRowHeight, style))
        {
            if (!controller.no_save())
                controller.save_config(controller.config_path());
        }
        curr_y += kSwitchRowHeight;
    }

    if (menu.can_exit)
    {
        if (is_row_visible(curr_y, kDrawerHeaderHeight))
        {
            if (ctx.exit_button(kExitApp, is_settings_open, sidebar_x, curr_y, sidebar.width,
                                kDrawerHeaderHeight, style))
                menu.exit_requested = true;
        }
        curr_y += kDrawerHeaderHeight;
    }

    ctx.draw_scrollbar(sidebar_x, clip_y, sidebar.width, clip_h, content_scrollable_h,
                       sidebar.scroll_y, style);
    ctx.clear_input_clip_rect();
    painter.pop_clip_rect();
    painter.set_global_alpha(1.0f);
}

} // namespace nekomote::ui
