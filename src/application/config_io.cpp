#include "config_io.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <chrono>
#include <thread>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace nekomote::application::config_io
{
nlohmann::json read(const std::filesystem::path& path)
{
#ifdef _WIN32
    // Open with FILE_SHARE_DELETE so concurrent MoveFileExW atomic replacements
    // never collide with readers on Windows NTFS.
    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD last_err = 0;
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        handle = ::CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
            break;
        last_err = ::GetLastError();
        if (last_err == ERROR_FILE_NOT_FOUND || last_err == ERROR_PATH_NOT_FOUND)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(path, ec))
                throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                        path.string() + ": config must be a regular file");
            return nlohmann::json(nlohmann::json::value_t::discarded);
        }
        if (last_err == ERROR_ACCESS_DENIED)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(path, ec))
                throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                        path.string() + ": config must be a regular file");
        }
        if (last_err != ERROR_SHARING_VIOLATION && last_err != ERROR_ACCESS_DENIED)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (handle == INVALID_HANDLE_VALUE)
        throw std::system_error(static_cast<int>(last_err), std::system_category(),
                                path.string() + ": cannot read config");
    struct ReadGuard
    {
        HANDLE h;
        ~ReadGuard()
        {
            if (h != INVALID_HANDLE_VALUE)
                ::CloseHandle(h);
        }
    } guard{handle};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                path.string() + ": config must be a regular file");
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(handle, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024)
        throw std::system_error(std::make_error_code(std::errc::io_error),
                                path.string() + ": cannot read config");
    std::string raw(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t read_total = 0;
    while (read_total < raw.size())
    {
        DWORD chunk_read = 0;
        if (!::ReadFile(handle, raw.data() + read_total,
                        static_cast<DWORD>(raw.size() - read_total), &chunk_read, nullptr) ||
            chunk_read == 0)
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    path.string() + ": cannot finish reading config");
        read_total += static_cast<std::size_t>(chunk_read);
    }
    try
    {
        std::vector<std::unordered_set<std::string>> object_keys;
        const auto callback = [&](int, nlohmann::json::parse_event_t event, nlohmann::json& value)
        {
            if (event == nlohmann::json::parse_event_t::object_start)
                object_keys.emplace_back();
            else if (event == nlohmann::json::parse_event_t::object_end)
                object_keys.pop_back();
            else if (event == nlohmann::json::parse_event_t::key &&
                     !object_keys.back().insert(value.get<std::string>()).second)
                throw std::invalid_argument(path.string() + ": duplicate config key '" +
                                            value.get<std::string>() + "'");
            return true;
        };
        return nlohmann::json::parse(raw.begin(), raw.end(), callback);
    }
    catch (const nlohmann::json::exception& parse_error)
    {
        throw std::invalid_argument(path.string() + ": invalid config JSON: " + parse_error.what());
    }
#else
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error)
        throw std::filesystem::filesystem_error("cannot inspect config", path, error);
    if (!exists)
        return nlohmann::json(nlohmann::json::value_t::discarded);
    if (!std::filesystem::is_regular_file(path))
        throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                path.string() + ": config must be a regular file");
    std::ifstream input(path);
    if (!input)
        throw std::system_error(std::make_error_code(std::errc::io_error),
                                path.string() + ": cannot read config");
    try
    {
        std::vector<std::unordered_set<std::string>> object_keys;
        const auto callback = [&](int, nlohmann::json::parse_event_t event, nlohmann::json& value)
        {
            if (event == nlohmann::json::parse_event_t::object_start)
                object_keys.emplace_back();
            else if (event == nlohmann::json::parse_event_t::object_end)
                object_keys.pop_back();
            else if (event == nlohmann::json::parse_event_t::key &&
                     !object_keys.back().insert(value.get<std::string>()).second)
                throw std::invalid_argument(path.string() + ": duplicate config key '" +
                                            value.get<std::string>() + "'");
            return true;
        };
        auto document = nlohmann::json::parse(input, callback);
        if (input.bad())
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    path.string() + ": cannot finish reading config");
        return document;
    }
    catch (const nlohmann::json::exception& parse_error)
    {
        throw std::invalid_argument(path.string() + ": invalid config JSON: " + parse_error.what());
    }
#endif
}

void validate_keys(const nlohmann::json& document, std::initializer_list<std::string_view> keys,
                   const std::filesystem::path& path)
{
    const auto fail = [&](const std::string& message)
    { throw std::invalid_argument(path.string() + ": " + message); };
    if (!document.is_object())
        fail("config must be an object");
    if (!document.contains("version") || !document["version"].is_number_integer() ||
        document["version"] != 1)
        fail("unsupported config version; recreate the file using the current version (1)");
    for (auto it = document.begin(); it != document.end(); ++it)
    {
        bool known = it.key() == "version";
        for (auto key : keys)
            known = known || it.key() == key;
        if (!known)
            fail("unknown config key '" + it.key() + "'");
    }
}

void write_atomic(const std::filesystem::path& path, const nlohmann::json& document)
{
    if (path.empty() || !path.has_filename() || path.filename() == "." || path.filename() == "..")
        throw std::invalid_argument("config path must name a file");
    const auto resolved = std::filesystem::absolute(path).lexically_normal();
    std::filesystem::create_directories(resolved.parent_path());
    const auto content = document.dump(2) + "\n";
#ifdef _WIN32
    static std::atomic<std::uint64_t> counter{0};
    std::filesystem::path temp_path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt < 128; ++attempt)
    {
        const auto stamp =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto id = counter.fetch_add(1, std::memory_order_relaxed);
        temp_path = resolved.parent_path() /
                    ("." + resolved.filename().string() + "." +
                     std::to_string(::GetCurrentProcessId()) + "-" + std::to_string(stamp) + "-" +
                     std::to_string(id));
        handle = ::CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
            break;
        if (::GetLastError() != ERROR_FILE_EXISTS)
            throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                    "cannot create config temporary " + temp_path.string());
    }
    if (handle == INVALID_HANDLE_VALUE)
        throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                "cannot create config temporary " + temp_path.string());
    struct Pending
    {
        HANDLE handle;
        std::filesystem::path path;
        bool committed{false};
        ~Pending()
        {
            if (handle != INVALID_HANDLE_VALUE)
                ::CloseHandle(handle);
            if (!committed)
                ::DeleteFileW(path.c_str());
        }
    } pending{handle, temp_path};
    std::size_t offset = 0;
    while (offset < content.size())
    {
        const auto chunk = static_cast<DWORD>(
            std::min<std::size_t>(content.size() - offset, 64u * 1024u * 1024u));
        DWORD written = 0;
        if (!::WriteFile(pending.handle, content.data() + offset, chunk, &written, nullptr) ||
            written == 0)
            throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                    "cannot write config " + resolved.string());
        offset += static_cast<std::size_t>(written);
    }
    const BOOL closed = ::CloseHandle(pending.handle);
    pending.handle = INVALID_HANDLE_VALUE;
    if (!closed)
        throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                "cannot close config " + resolved.string());
    bool replaced = false;
    DWORD replace_err = 0;
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        // 通过 NTFS 原子重命名替换配置文件，避免在主 UI 线程执行同步硬件磁盘缓存刷写导致偶发卡顿。
        if (::MoveFileExW(temp_path.c_str(), resolved.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            replaced = true;
            break;
        }
        replace_err = ::GetLastError();
        if (replace_err == ERROR_ACCESS_DENIED)
        {
            std::error_code ec;
            if (std::filesystem::is_directory(resolved, ec))
                break;
        }
        if (replace_err != ERROR_SHARING_VIOLATION && replace_err != ERROR_ACCESS_DENIED)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!replaced)
        throw std::system_error(static_cast<int>(replace_err), std::system_category(),
                                "cannot replace config " + resolved.string());
    pending.committed = true;
#else
    auto pattern =
        (resolved.parent_path() / ("." + resolved.filename().string() + ".XXXXXX")).string();
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(),
                                "cannot create config temporary " + pattern);
    struct Pending
    {
        int fd;
        const char* path;
        ~Pending()
        {
            if (fd >= 0)
                ::close(fd);
            ::unlink(path);
        }
    } pending{fd, temporary.data()};
    std::size_t offset = 0;
    while (offset < content.size())
    {
        const auto written = ::write(fd, content.data() + offset, content.size() - offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            throw std::system_error(written < 0 ? errno : EIO, std::generic_category(),
                                    "cannot write config " + resolved.string());
        offset += static_cast<std::size_t>(written);
    }
    if (::fsync(fd) != 0)
        throw std::system_error(errno, std::generic_category(),
                                "cannot sync config " + resolved.string());
    const int close_result = ::close(fd);
    pending.fd = -1;
    if (close_result != 0)
        throw std::system_error(errno, std::generic_category(),
                                "cannot close config " + resolved.string());
    std::filesystem::rename(temporary.data(), resolved);
#endif
}
} // namespace nekomote::application::config_io
