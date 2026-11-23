#pragma once

#include <atomic>
#include <cstdarg>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace nekomote::win32
{

// 按需启停的 Windows 调试日志管理器：
// - 关闭状态：不创建 logs 目录与日志文件、不重定向 stderr、不启动后台线程，零 I/O 与零运行开销；
// - 开启状态：通过无阻塞匿名管道接管全局 stderr（覆盖 Vulkan / DComp / WASAPI / 会话监听与宿主事件），
//   为每条日志补充毫秒级本地时间戳并实时写入 <exe_dir>/logs/nekomote_YYYYMMDD_HHMMSS.log，同时保留原控制台输出。
class DebugLogManager
{
  public:
    static DebugLogManager& instance() noexcept;

    DebugLogManager(const DebugLogManager&) = delete;
    DebugLogManager& operator=(const DebugLogManager&) = delete;

    bool is_enabled() const noexcept
    {
        return enabled_.load(std::memory_order_relaxed);
    }

    // 开启或关闭日志采集；关闭时立即原子恢复 stderr 并等待后台写线程排空落盘后释放全部句柄。
    bool set_enabled(bool enable, const std::filesystem::path& log_dir,
                     std::string_view reason = {}) noexcept;

    void shutdown() noexcept;

    std::filesystem::path current_log_path() const;

    // 快速写日志接口：未开启时仅做一次原子布尔判断立即返回。
    void logf(const char* tag, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((format(printf, 3, 4)))
#endif
        ;

    // 返回程序所在目录的 logs/ 子目录（失败时回退至指定备用目录）。
    static std::filesystem::path resolve_default_log_dir(
        const std::filesystem::path& fallback_parent) noexcept;

  private:
    DebugLogManager() noexcept = default;
    ~DebugLogManager() noexcept;

    void reader_loop() noexcept;
    void write_stamped_line(std::string_view line) noexcept;
    void write_raw_file(const char* data, std::size_t len) noexcept;
    static void prune_old_logs(const std::filesystem::path& log_dir) noexcept;

    std::atomic<bool> enabled_{false};
    mutable std::mutex ctrl_mutex_;
    std::mutex file_mutex_;
    std::filesystem::path active_path_;
    void* log_file_handle_{nullptr};
    int stderr_fd_{-1};
    int saved_stderr_fd_{-1};
    int pipe_read_fd_{-1};
    std::thread reader_thread_;
};

} // namespace nekomote::win32
