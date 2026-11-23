#include <nekomote/ui/menu.hpp>

#include <algorithm>
#include <cstddef>
#include <iterator>

namespace nekomote::ui
{

namespace
{
constexpr float kDrawerHeaderHeight = 42.0f;
constexpr float kDrawerItemHeight = 34.0f;
constexpr float kSectionHeaderHeight = 30.0f;
constexpr float kRadioRowHeight = 32.0f;
constexpr float kSwitchRowHeight = 34.0f;
constexpr float kSliderRowHeight = 50.0f;
constexpr float kSidebarHeaderHeight = 44.0f;
constexpr float kFooterHeight = 34.0f;
constexpr float kSidebarMaxHeightRatio = 4.0f / 5.0f;

constexpr const char* kPanelHeaderTitle = "NekoDesktop";
constexpr const char* kPanelFooterLabel = "NekoDesktop · mitang";

// 固定简体中文界面文案。
constexpr const char* kBackgroundDrawer = "背景选择";
constexpr const char* kSettingsDrawer = "设置";
constexpr const char* kFpsSection = "帧率限制";
constexpr const char* kUnlimited = "无上限";
constexpr const char* kRecommended = "推荐";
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

struct FpsOption
{
    int fps;
    const char* label;
};
constexpr FpsOption kFpsOptions[] = {{0, ""},          {30, "30 FPS"},   {60, "60 FPS"},
                                     {120, "120 FPS"}, {180, "180 FPS"}, {240, "240 FPS"}};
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
    for (const auto& option : kFpsOptions)
        append(option.label);
    for (const auto* label : {kBackgroundDrawer, kSettingsDrawer, kFpsSection,    kUnlimited,
                              kRecommended,      kCharacterSection, kLockTransform, kMute,
                              kVolume,           kResetPosition,   kStaticBg,      kDynamicBg,
                              kFpsDisplay,       kEnableFps,       kFpsPosition,   kCorners[0],
                              kCorners[1],       kCorners[2],      kCorners[3],    kOutputSection,
                              kPrimaryBadge,     kGpuSection,      kAutoGpu,       kDefaultBadge,
                              kDebugSection,     kEnableDebug,     kExitApp})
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
    for (const auto& group : catalog.character_groups)
    {
        append(group.title);
        for (const auto& item : group.items)
            append(item.display_name);
    }
    for (const auto& background : catalog.backgrounds)
        append(background.display_name);
    return font.prepare_text(text.c_str());
}

void build_sidebar(Context& ctx, Painter& painter, const application::AssetCatalog& catalog,
                   application::WallpaperController& controller, MenuState& menu, int output_height)
{
    auto& sidebar = menu.sidebar;
    const int settings_drawer_index = static_cast<int>(catalog.character_groups.size()) + 1;
    if (!sidebar.open || sidebar.expanded_drawer != settings_drawer_index)
        menu.volume_dragging = false;
    if (sidebar.animation <= 0.001f)
        return;

    const Style style;
    const float sidebar_alpha = std::clamp(sidebar.animation, 0.0f, 1.0f);
    painter.set_global_alpha(sidebar_alpha);

    const int background_drawer_index = static_cast<int>(catalog.character_groups.size());

    float content_scrollable_h = 0.0f;
    for (std::size_t g = 0; g < catalog.character_groups.size(); ++g)
    {
        content_scrollable_h += kDrawerHeaderHeight;
        if (sidebar.expanded_drawer == static_cast<int>(g))
            content_scrollable_h +=
                static_cast<float>(catalog.character_groups[g].items.size()) * kDrawerItemHeight;
    }

    content_scrollable_h += kDrawerHeaderHeight;
    if (sidebar.expanded_drawer == background_drawer_index)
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

    content_scrollable_h += kDrawerHeaderHeight;
    if (sidebar.expanded_drawer == settings_drawer_index)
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
        content_scrollable_h +=
            kSectionHeaderHeight + static_cast<float>(std::size(kFpsOptions)) * kRadioRowHeight;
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
        const float ftw = font ? font->text_width(kPanelFooterLabel, 12.0f) : 140.0f;
        ctx.label(kPanelFooterLabel, sidebar_x + (sidebar.width - ftw) * 0.5f, footer_top + 10.0f,
                  12.0f, style.text);
        painter.pop_clip_rect();
    }
    if (clip_h <= 0.0f)
    {
        menu.volume_dragging = false;
        painter.set_global_alpha(1.0f);
        return;
    }

    painter.push_clip_rect(sidebar_x, clip_y, sidebar.width, clip_h);
    ctx.set_input_clip_rect(sidebar_x, clip_y, sidebar.width, clip_h);

    float curr_y = clip_y - sidebar.scroll_y;
    const auto is_row_visible = [&](float row_y, float row_h)
    { return row_y + row_h > clip_y && row_y < clip_y + clip_h; };

    const int current_char = controller.current_character_index();

    for (std::size_t g = 0; g < catalog.character_groups.size(); ++g)
    {
        const auto& group = catalog.character_groups[g];
        const bool is_open = (sidebar.expanded_drawer == static_cast<int>(g));
        if (ctx.drawer_header(group.title.c_str(), is_open, sidebar_x, curr_y, sidebar.width,
                              kDrawerHeaderHeight, style))
            sidebar.expanded_drawer = is_open ? -1 : static_cast<int>(g);
        curr_y += kDrawerHeaderHeight;
        if (is_open)
        {
            for (const auto& item : group.items)
            {
                if (is_row_visible(curr_y, kDrawerItemHeight))
                {
                    const bool selected = (item.character_index == current_char);
                    if (ctx.drawer_item(item.display_name.c_str(), selected, sidebar_x, curr_y,
                                        sidebar.width, kDrawerItemHeight, style))
                        controller.request_switch_character(item.character_index);
                }
                curr_y += kDrawerItemHeight;
            }
        }
    }

    const bool is_bg_open = (sidebar.expanded_drawer == background_drawer_index);
    if (ctx.drawer_header(kBackgroundDrawer, is_bg_open, sidebar_x, curr_y, sidebar.width,
                          kDrawerHeaderHeight, style))
        sidebar.expanded_drawer = is_bg_open ? -1 : background_drawer_index;
    curr_y += kDrawerHeaderHeight;
    if (is_bg_open)
    {
        const int active_bg =
            controller.has_background() ? controller.current_background_index() : -1;
        const auto draw_background_rows = [&](application::BackgroundType type, const char* header)
        {
            bool any = false;
            for (const auto& bg : catalog.backgrounds)
                if (bg.type == type)
                {
                    any = true;
                    break;
                }
            if (!any)
                return;
            if (is_row_visible(curr_y, kSectionHeaderHeight))
                ctx.section_header(header, sidebar_x, curr_y, sidebar.width, kSectionHeaderHeight,
                                   style);
            curr_y += kSectionHeaderHeight;
            for (std::size_t b = 0; b < catalog.backgrounds.size(); ++b)
            {
                const auto& bg = catalog.backgrounds[b];
                if (bg.type != type)
                    continue;
                if (is_row_visible(curr_y, kRadioRowHeight))
                {
                    const bool selected = (static_cast<int>(b) == active_bg);
                    if (ctx.radio_row(bg.display_name.c_str(), "", selected, sidebar_x, curr_y,
                                      sidebar.width, kRadioRowHeight, style))
                    {
                        if (selected)
                            controller.request_clear_background();
                        else
                            controller.request_switch_background(static_cast<int>(b));
                    }
                }
                curr_y += kRadioRowHeight;
            }
        };
        draw_background_rows(application::BackgroundType::Static, kStaticBg);
        draw_background_rows(application::BackgroundType::Dynamic, kDynamicBg);
    }

    const bool is_settings_open = (sidebar.expanded_drawer == settings_drawer_index);
    if (ctx.drawer_header(kSettingsDrawer, is_settings_open, sidebar_x, curr_y, sidebar.width,
                          kDrawerHeaderHeight, style))
        sidebar.expanded_drawer = is_settings_open ? -1 : settings_drawer_index;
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
            ctx.section_header(kFpsSection, sidebar_x, curr_y, sidebar.width, kSectionHeaderHeight,
                               style);
        curr_y += kSectionHeaderHeight;
        for (const auto& opt : kFpsOptions)
        {
            if (is_row_visible(curr_y, kRadioRowHeight))
            {
                const bool selected = (menu.fps_limit == opt.fps);
                const auto* label = opt.fps == 0 ? kUnlimited : opt.label;
                const auto* badge = opt.fps == 0 ? "∞" : (opt.fps == 60 ? kRecommended : "");
                if (ctx.radio_row(label, badge, selected, sidebar_x, curr_y, sidebar.width,
                                  kRadioRowHeight, style))
                {
                    menu.fps_limit = opt.fps;
                    controller.config().fps = opt.fps;
                    if (!controller.no_save())
                        controller.save_config(controller.config_path());
                }
            }
            curr_y += kRadioRowHeight;
        }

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
