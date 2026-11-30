#include "debug_log.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <windows.h>
#pragma GCC diagnostic pop

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace nekomote::win32
{
namespace
{

LPTOP_LEVEL_EXCEPTION_FILTER g_prev_exception_filter = nullptr;

std::string path_to_utf8(const std::filesystem::path& p) noexcept
{
    try
    {
        const auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }
    catch (...)
    {
        return {};
    }
}

HANDLE invalid_win_handle() noexcept
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    return INVALID_HANDLE_VALUE;
#pragma GCC diagnostic pop
}

std::string format_local_timestamp() noexcept
{
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                                static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                                static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                                static_cast<unsigned>(st.wMinute),
                                static_cast<unsigned>(st.wSecond),
                                static_cast<unsigned>(st.wMilliseconds));
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::string format_filename_timestamp() noexcept
{
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                                static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                                static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                                static_cast<unsigned>(st.wMinute),
                                static_cast<unsigned>(st.wSecond));
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string("session");
}

LONG WINAPI debug_unhandled_exception_filter(EXCEPTION_POINTERS* info) noexcept
{
    auto& mgr = DebugLogManager::instance();
    if (mgr.is_enabled())
    {
        const unsigned long code =
            (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0UL;
        const void* addr =
            (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionAddress : nullptr;
        mgr.logf("crash", "捕获未处理异常 code=0x%08lx address=%p", code, addr);
        std::fflush(stderr);
        ::Sleep(50);
    }
    if (g_prev_exception_filter)
        return g_prev_exception_filter(info);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

DebugLogManager& DebugLogManager::instance() noexcept
{
    static DebugLogManager inst;
    return inst;
}

DebugLogManager::~DebugLogManager() noexcept
{
    shutdown();
}

std::filesystem::path DebugLogManager::resolve_default_log_dir(
    const std::filesystem::path& fallback_parent) noexcept
{
    try
    {
        std::wstring exe_buf(32768U, L'\0');
        const DWORD len = ::GetModuleFileNameW(nullptr, exe_buf.data(),
                                               static_cast<DWORD>(exe_buf.size()));
        if (len > 0 && len < exe_buf.size())
        {
            exe_buf.resize(len);
            const std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
            if (!exe_dir.empty())
                return exe_dir / "logs";
        }
    }
    catch (...)
    {
    }
    if (!fallback_parent.empty())
        return fallback_parent / "logs";
    return std::filesystem::path("logs");
}

void DebugLogManager::prune_old_logs(const std::filesystem::path& log_dir) noexcept
{
    std::error_code ec;
    if (!std::filesystem::exists(log_dir, ec))
        return;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(log_dir, ec))
    {
        if (ec || !entry.is_regular_file(ec))
            continue;
        const std::string name = entry.path().filename().string();
        const bool match_prefix =
            name.rfind("nekodesktop_", 0) == 0 || name.rfind("nekomote_", 0) == 0;
        if (match_prefix && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0)
        {
            files.push_back(entry.path());
        }
    }
    constexpr std::size_t kMaxRetainedPriorLogs = 9U;
    if (files.size() <= kMaxRetainedPriorLogs)
        return;
    std::sort(files.begin(), files.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b)
              { return a.filename().string() < b.filename().string(); });
    const std::size_t remove_count = files.size() - kMaxRetainedPriorLogs;
    for (std::size_t i = 0; i < remove_count; ++i)
        std::filesystem::remove(files[i], ec);
}

void DebugLogManager::write_raw_file(const char* data, std::size_t len) noexcept
{
    if (!data || len == 0)
        return;
    std::lock_guard<std::mutex> lock(file_mutex_);
    auto* fh = static_cast<HANDLE>(log_file_handle_);
    if (!fh || fh == invalid_win_handle())
        return;
    std::size_t written_total = 0;
    while (written_total < len)
    {
        DWORD chunk = 0;
        const DWORD req = static_cast<DWORD>(std::min<std::size_t>(len - written_total, 65536U));
        if (!::WriteFile(fh, data + written_total, req, &chunk, nullptr) || chunk == 0)
            break;
        written_total += chunk;
    }
}

void DebugLogManager::write_stamped_line(std::string_view line) noexcept
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.remove_suffix(1);
    if (line.empty())
        return;
    std::string formatted;
    formatted.reserve(line.size() + 32U);
    formatted.push_back('[');
    formatted += format_local_timestamp();
    formatted += "] ";
    formatted.append(line.data(), line.size());
    formatted += "\r\n";
    write_raw_file(formatted.data(), formatted.size());
}

void DebugLogManager::reader_loop() noexcept
{
    std::array<char, 4096> buf{};
    std::string pending;
    pending.reserve(512U);
    for (;;)
    {
        const int n = ::_read(pipe_read_fd_, buf.data(), static_cast<unsigned int>(buf.size()));
        if (n <= 0)
            break;
        if (saved_stderr_fd_ >= 0)
            (void)::_write(saved_stderr_fd_, buf.data(), static_cast<unsigned int>(n));
        pending.append(buf.data(), static_cast<std::size_t>(n));
        std::size_t start = 0;
        for (;;)
        {
            const std::size_t nl = pending.find('\n', start);
            if (nl == std::string::npos)
                break;
            write_stamped_line(std::string_view(pending.data() + start, nl - start));
            start = nl + 1U;
        }
        if (start > 0)
            pending.erase(0, start);
        if (pending.size() > 16384U)
        {
            write_stamped_line(pending);
            pending.clear();
        }
    }
    if (!pending.empty())
        write_stamped_line(pending);
}

bool DebugLogManager::set_enabled(bool enable, const std::filesystem::path& log_dir,
                                  std::string_view reason) noexcept
{
    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    const bool currently = enabled_.load(std::memory_order_relaxed);
    if (enable == currently)
        return true;

    if (!enable)
    {
        if (!reason.empty())
        {
            std::fprintf(stderr, "[debug] 关闭 DeBUG 日志（%.*s）\n",
                         static_cast<int>(reason.size()), reason.data());
        }
        else
        {
            std::fputs("[debug] 关闭 DeBUG 日志\n", stderr);
        }
        std::fflush(stderr);
        enabled_.store(false, std::memory_order_release);

        (void)::SetUnhandledExceptionFilter(g_prev_exception_filter);
        g_prev_exception_filter = nullptr;

        if (stderr_fd_ >= 0)
        {
            if (saved_stderr_fd_ >= 0)
            {
                (void)::_dup2(saved_stderr_fd_, stderr_fd_);
                (void)::_close(saved_stderr_fd_);
                saved_stderr_fd_ = -1;
            }
            else
            {
                const int nul_fd = ::_open("NUL", _O_WRONLY);
                if (nul_fd >= 0)
                {
                    (void)::_dup2(nul_fd, stderr_fd_);
                    (void)::_close(nul_fd);
                }
            }
            stderr_fd_ = -1;
        }

        if (reader_thread_.joinable())
            reader_thread_.join();
        if (pipe_read_fd_ >= 0)
        {
            (void)::_close(pipe_read_fd_);
            pipe_read_fd_ = -1;
        }

        {
            std::lock_guard<std::mutex> flock(file_mutex_);
            auto* fh = static_cast<HANDLE>(log_file_handle_);
            if (fh && fh != invalid_win_handle())
            {
                (void)::FlushFileBuffers(fh);
                (void)::CloseHandle(fh);
            }
            log_file_handle_ = nullptr;
        }
        active_path_.clear();
        return true;
    }

    try
    {
        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
        if (ec)
            return false;
        prune_old_logs(log_dir);

        const std::string stamp = format_filename_timestamp();
        std::filesystem::path file_path = log_dir / ("nekodesktop_" + stamp + ".log");
        HANDLE fh = invalid_win_handle();
        for (int suffix = 0; suffix < 32; ++suffix)
        {
            if (suffix > 0)
            {
                file_path =
                    log_dir / ("nekodesktop_" + stamp + "_" + std::to_string(suffix) + ".log");
            }
            fh = ::CreateFileW(file_path.c_str(), GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh != invalid_win_handle())
                break;
            if (::GetLastError() != ERROR_FILE_EXISTS)
                break;
        }
        if (fh == invalid_win_handle())
            return false;

        int pipe_fds[2] = {-1, -1};
        if (::_pipe(pipe_fds, 65536U, _O_BINARY) != 0)
        {
            (void)::CloseHandle(fh);
            return false;
        }

        int cur_fd = ::_fileno(stderr);
        if (cur_fd < 0)
        {
            FILE* reopened = nullptr;
            (void)::_wfreopen_s(&reopened, L"NUL", L"w", stderr);
            cur_fd = ::_fileno(stderr);
        }
        if (cur_fd < 0)
        {
            (void)::_close(pipe_fds[0]);
            (void)::_close(pipe_fds[1]);
            (void)::CloseHandle(fh);
            return false;
        }

        std::fflush(stderr);
        int saved_fd = -1;
        const int dup_fd = ::_dup(cur_fd);
        if (dup_fd >= 0)
        {
            const HANDLE os_h = reinterpret_cast<HANDLE>(::_get_osfhandle(dup_fd));
            if (os_h && os_h != invalid_win_handle() &&
                ::GetFileType(os_h) != FILE_TYPE_UNKNOWN)
            {
                saved_fd = dup_fd;
            }
            else
            {
                (void)::_close(dup_fd);
            }
        }

        if (::_dup2(pipe_fds[1], cur_fd) != 0)
        {
            if (saved_fd >= 0)
                (void)::_close(saved_fd);
            (void)::_close(pipe_fds[0]);
            (void)::_close(pipe_fds[1]);
            (void)::CloseHandle(fh);
            return false;
        }
        (void)::_close(pipe_fds[1]);
        (void)std::setvbuf(stderr, nullptr, _IONBF, 0);

        {
            std::lock_guard<std::mutex> flock(file_mutex_);
            log_file_handle_ = fh;
        }
        active_path_ = file_path;
        stderr_fd_ = cur_fd;
        saved_stderr_fd_ = saved_fd;
        pipe_read_fd_ = pipe_fds[0];
        g_prev_exception_filter =
            ::SetUnhandledExceptionFilter(&debug_unhandled_exception_filter);

        reader_thread_ = std::thread([this] { reader_loop(); });
        enabled_.store(true, std::memory_order_release);

        const std::string log_utf8 = path_to_utf8(active_path_);
        if (!reason.empty())
        {
            std::fprintf(stderr, "[debug] 开启 DeBUG 日志（%.*s） file=%s\n",
                         static_cast<int>(reason.size()), reason.data(), log_utf8.c_str());
        }
        else
        {
            std::fprintf(stderr, "[debug] 开启 DeBUG 日志 file=%s\n", log_utf8.c_str());
        }
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void DebugLogManager::shutdown() noexcept
{
    if (enabled_.load(std::memory_order_relaxed))
        (void)set_enabled(false, {}, "进程退出");
}

std::filesystem::path DebugLogManager::current_log_path() const
{
    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    return active_path_;
}

void DebugLogManager::logf(const char* tag, const char* fmt, ...) noexcept
{
    if (!enabled_.load(std::memory_order_relaxed) || !fmt)
        return;
    char msg[1536];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    if (n <= 0)
        return;
    char line[1664];
    const int total =
        std::snprintf(line, sizeof(line), "[%s] %s\n", (tag && *tag) ? tag : "debug", msg);
    if (total > 0)
    {
        const std::size_t write_len =
            static_cast<std::size_t>(std::min<int>(total, static_cast<int>(sizeof(line) - 1U)));
        (void)std::fwrite(line, 1U, write_len, stderr);
    }
}

} // namespace nekomote::win32
