#pragma once

#include <nekomote/application/catalog.hpp>
#include <nekomote/application/controller.hpp>
#include <nekomote/ui/layout.hpp>
#include <nekomote/ui/state.hpp>

#include <span>
#include <string>
#include <string_view>

namespace nekomote::ui
{

// 宿主提供的屏幕或显卡可选项，供设置抽屉无分配渲染与单选交互。
struct HostChoice
{
    std::string id{};
    std::string label{};
    std::string badge{};
};

struct MenuState
{
    SidebarState sidebar{};
    int min_fps{application::WallpaperConfig::kDefaultMinFps};
    bool min_fps_dragging{false};
    bool locked{false};
    bool muted{false};
    float volume{0.5f};
    bool volume_dragging{false};

    std::span<const HostChoice> outputs{};
    std::string_view active_output{};
    int selected_output_index{-1};

    std::span<const HostChoice> gpus{};
    bool show_auto_gpu{false};
    std::string_view active_gpu{};
    int selected_gpu_index{-2};

    // 独立桌面宿主启用后在控制面板末尾提供一键退出入口。
    bool can_exit{false};
    bool exit_requested{false};
};

// 预光栅化全部简体中文界面文案与资源目录名称，使字库图集保持紧凑。
bool prepare_menu_text(FontMetrics& font, const application::AssetCatalog& catalog,
                       std::span<const HostChoice> outputs = {},
                       std::span<const HostChoice> gpus = {});

// 面板总高度最高不超过屏幕高度的 4/5，超出部分自动滚动。
void build_sidebar(Context& ctx, Painter& painter, const application::AssetCatalog& catalog,
                   application::WallpaperController& controller, MenuState& menu,
                   int output_height);

} // namespace nekomote::ui
