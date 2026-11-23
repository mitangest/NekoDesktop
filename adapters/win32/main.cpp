#include <nekomote/host_gpu/gpu.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <csignal>
#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "debug_log.hpp"
#include "host.hpp"
#include "options.hpp"

namespace
{
void stop_handler(int) noexcept
{
    nekomote::win32::request_stop();
}

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) noexcept
{
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT ||
        ctrl_type == CTRL_SHUTDOWN_EVENT)
    {
        nekomote::win32::request_stop();
        return TRUE;
    }
    return FALSE;
}

void enable_per_monitor_dpi() noexcept
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#pragma GCC diagnostic pop
}

// GUI 子系统下：双击启动不弹出控制台黑框；从终端启动或重定向管道时自动挂载输出流。
bool configure_console_streams() noexcept
{
    const auto has_valid_stream = [](DWORD which) noexcept -> bool
    {
        const HANDLE handle = ::GetStdHandle(which);
        if (!handle || handle == INVALID_HANDLE_VALUE)
            return false;
        return ::GetFileType(handle) != FILE_TYPE_UNKNOWN;
    };

    if (has_valid_stream(STD_OUTPUT_HANDLE) || has_valid_stream(STD_ERROR_HANDLE))
    {
        ::SetConsoleOutputCP(CP_UTF8);
        return true;
    }
    if (::AttachConsole(ATTACH_PARENT_PROCESS))
    {
        FILE* stream = nullptr;
        (void)::freopen_s(&stream, "CONOUT$", "w", stdout);
        (void)::freopen_s(&stream, "CONOUT$", "w", stderr);
        ::SetConsoleOutputCP(CP_UTF8);
        std::ios::sync_with_stdio(true);
        return true;
    }
    return false;
}

void show_startup_error_dialog(const char* utf8_message) noexcept
{
    std::wstring wide_msg = L"NekoDesktop 启动失败：\n";
    if (utf8_message && *utf8_message)
    {
        const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8_message, -1, nullptr, 0);
        if (needed > 1)
        {
            std::wstring detail(static_cast<std::size_t>(needed - 1), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, utf8_message, -1, detail.data(), needed);
            wide_msg += detail;
        }
    }
    (void)::MessageBoxW(nullptr, wide_msg.c_str(), L"NekoDesktop 动态壁纸",
                        MB_ICONERROR | MB_OK | MB_SETFOREGROUND);
}
} // namespace

int main(int argc, char** argv)
{
    const bool has_console = configure_console_streams();
    enable_per_monitor_dpi();
    try
    {
        auto options = nekomote::win32::parse_options(argc, argv);
        if (options.help)
        {
            nekomote::win32::print_help();
            return 0;
        }
        if (options.list_gpus)
        {
            nekomote::host_gpu::list_gpus();
            return 0;
        }
        if (options.save_config)
        {
            std::cout << "Saved launch configuration: " << options.config.string() << '\n';
            return 0;
        }
        std::signal(SIGINT, stop_handler);
        std::signal(SIGTERM, stop_handler);
        (void)::SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

        nekomote::win32::Host host(std::move(options));
        host.run();
        return 0;
    }
    catch (const std::exception& error)
    {
        if (nekomote::win32::DebugLogManager::instance().is_enabled())
        {
            nekomote::win32::DebugLogManager::instance().logf("fatal", "主流程异常终止: %s",
                                                              error.what());
            nekomote::win32::DebugLogManager::instance().shutdown();
        }
        if (has_console)
            std::cerr << "nekomote_win32: " << error.what() << '\n';
        else
            show_startup_error_dialog(error.what());
        return 1;
    }
}
