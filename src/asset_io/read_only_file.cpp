#include <nekomote/asset_io/read_only_file.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace nekomote::asset_io
{
#ifdef _WIN32
struct ReadOnlyFile::Impl
{
    void* data{nullptr};
    std::size_t size{0};
    ~Impl()
    {
        if (data != nullptr)
            ::UnmapViewOfFile(data);
    }
};
ReadOnlyFile::ReadOnlyFile(const std::filesystem::path& path) : impl_(std::make_unique<Impl>())
{
    struct HandleGuard
    {
        HANDLE value{INVALID_HANDLE_VALUE};
        ~HandleGuard()
        {
            if (value != nullptr && value != INVALID_HANDLE_VALUE)
                ::CloseHandle(value);
        }
    };
    const auto fail = [&path](const char* operation)
    {
        const auto error = static_cast<int>(::GetLastError());
        throw std::system_error(error, std::system_category(), path.string() + ": " + operation);
    };
    HandleGuard file{::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE)
        fail("open read-only file");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file.value, &info))
        fail("read file size");
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        throw std::runtime_error(path.string() + ": expected a nonempty regular file");
    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(file.value, &file_size))
        fail("read file size");
    if (file_size.QuadPart <= 0 ||
        static_cast<std::uintmax_t>(file_size.QuadPart) > std::numeric_limits<std::size_t>::max())
        throw std::runtime_error(path.string() + ": expected a nonempty regular file");
    impl_->size = static_cast<std::size_t>(file_size.QuadPart);
    HandleGuard mapping{::CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr)};
    if (mapping.value == nullptr)
        fail("map read-only file");
    impl_->data = ::MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, 0);
    if (impl_->data == nullptr)
        fail("map read-only file");
}
#else
struct ReadOnlyFile::Impl
{
    void* data{MAP_FAILED};
    std::size_t size{0};
    ~Impl()
    {
        if (data != MAP_FAILED)
            ::munmap(data, size);
    }
};
ReadOnlyFile::ReadOnlyFile(const std::filesystem::path& path) : impl_(std::make_unique<Impl>())
{
    struct Descriptor
    {
        int value;
        ~Descriptor()
        {
            if (value >= 0)
                ::close(value);
        }
    } file{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    const auto fail = [&path](const char* operation)
    {
        const auto error = errno;
        throw std::system_error(error, std::generic_category(), path.string() + ": " + operation);
    };
    if (file.value < 0)
        fail("open read-only file");
    struct stat info{};
    if (::fstat(file.value, &info) != 0)
        fail("read file size");
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > std::numeric_limits<std::size_t>::max())
        throw std::runtime_error(path.string() + ": expected a nonempty regular file");
    impl_->size = static_cast<std::size_t>(info.st_size);
    impl_->data = ::mmap(nullptr, impl_->size, PROT_READ, MAP_PRIVATE, file.value, 0);
    if (impl_->data == MAP_FAILED)
        fail("map read-only file");
}
#endif
ReadOnlyFile::~ReadOnlyFile() = default;
std::span<const std::uint8_t> ReadOnlyFile::bytes() const noexcept
{
    return {static_cast<const std::uint8_t*>(impl_->data), impl_->size};
}
} // namespace nekomote::asset_io
