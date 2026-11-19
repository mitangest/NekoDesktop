#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace nekomote::win32
{
enum class InputMode
{
    interactive,
    passthrough,
};

enum class Backend
{
    opengl,
    vulkan,
};

// HostMode::mascot 为透明桌宠扩展预留接口；HostMode::wallpaper 为主桌面动态壁纸模式。
enum class HostMode
{
    wallpaper,
    mascot,
};

struct Options
{
    std::string assets;
    std::string model;
    std::string session;
    std::string output;
    std::string gpu;
    std::filesystem::path config;
    std::filesystem::path state;
    std::filesystem::path capture;
    InputMode input = InputMode::interactive;
#if defined(NEKOMOTE_HAS_VULKAN)
    Backend backend = Backend::vulkan;
#else
    Backend backend = Backend::opengl;
#endif
    HostMode mode = HostMode::wallpaper;
    uint64_t frames = 0;
    bool ui_open = false;
    bool muted = false;
    bool pause_on_session_events = true;
    bool tray_icon = true;
    bool no_save = false;
    bool save_config = false;
    bool list_outputs = false;
    bool list_gpus = false;
    bool output_explicit = false;
    bool gpu_explicit = false;
    bool help = false;
};

Options parse_options(int argc, char** argv);
void print_help();
} // namespace nekomote::win32
