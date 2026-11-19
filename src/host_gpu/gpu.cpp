#include <nekomote/host_gpu/gpu.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwchar>
#include <devguid.h>
#include <setupapi.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include "identity.hpp"
#include "pci_names.hpp"

namespace nekomote::host_gpu
{
namespace
{
std::string read_first_line(const std::filesystem::path& path)
{
    std::ifstream stream(path);
    std::string value;
    std::getline(stream, value);
    return value;
}

unsigned hex(std::string_view value)
{
    if (value.starts_with("0x"))
        value.remove_prefix(2);
    unsigned result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
        throw std::runtime_error("invalid PCI hexadecimal value");
    return result;
}

struct WinDisplayDevice
{
    Device device;
    std::string name;
};

std::string wide_prop_to_utf8(HDEVINFO info, SP_DEVINFO_DATA* data, DWORD property)
{
    DWORD reg_type = 0;
    DWORD bytes = 0;
    (void)::SetupDiGetDeviceRegistryPropertyW(info, data, property, &reg_type, nullptr, 0, &bytes);
    if (bytes < sizeof(wchar_t))
        return {};
    std::vector<wchar_t> buf((bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t) + 1, L'\0');
    if (!::SetupDiGetDeviceRegistryPropertyW(info, data, property, &reg_type,
                                             reinterpret_cast<PBYTE>(buf.data()), bytes, nullptr))
        return {};
    const int len = static_cast<int>(std::wcslen(buf.data()));
    if (len <= 0)
        return {};
    const int needed =
        ::WideCharToMultiByte(CP_UTF8, 0, buf.data(), len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, buf.data(), len, out.data(), needed, nullptr, nullptr);
    return out;
}

bool parse_hardware_id(std::string_view hwid, unsigned& vendor, unsigned& device)
{
    std::string upper(hwid);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    const auto ven_pos = upper.find("VEN_");
    const auto dev_pos = upper.find("DEV_");
    if (ven_pos == std::string::npos || dev_pos == std::string::npos ||
        ven_pos + 8 > upper.size() || dev_pos + 8 > upper.size())
        return false;
    const auto p1 =
        std::from_chars(upper.data() + ven_pos + 4, upper.data() + ven_pos + 8, vendor, 16);
    const auto p2 =
        std::from_chars(upper.data() + dev_pos + 4, upper.data() + dev_pos + 8, device, 16);
    return p1.ec == std::errc{} && p2.ec == std::errc{};
}

std::vector<WinDisplayDevice> discover_win32_pci()
{
    std::vector<WinDisplayDevice> out;
    HDEVINFO info = ::SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (info == INVALID_HANDLE_VALUE)
        return out;
    struct Guard
    {
        HDEVINFO handle;
        ~Guard()
        {
            ::SetupDiDestroyDeviceInfoList(handle);
        }
    } guard{info};

    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    for (DWORD idx = 0; ::SetupDiEnumDeviceInfo(info, idx, &dev); ++idx)
    {
        std::string enumerator = wide_prop_to_utf8(info, &dev, SPDRP_ENUMERATOR_NAME);
        std::transform(enumerator.begin(), enumerator.end(), enumerator.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (enumerator != "PCI")
            continue;

        DWORD bus = 0;
        DWORD addr = 0;
        if (!::SetupDiGetDeviceRegistryPropertyW(info, &dev, SPDRP_BUSNUMBER, nullptr,
                                                 reinterpret_cast<PBYTE>(&bus), sizeof(bus),
                                                 nullptr) ||
            !::SetupDiGetDeviceRegistryPropertyW(info, &dev, SPDRP_ADDRESS, nullptr,
                                                 reinterpret_cast<PBYTE>(&addr), sizeof(addr),
                                                 nullptr))
            continue;

        const unsigned dev_num = static_cast<unsigned>((addr >> 16) & 0xffffu);
        const unsigned func_num = static_cast<unsigned>(addr & 0xffffu);
        if (bus > 0xffu || dev_num > 31u || func_num > 7u)
            continue;

        std::string hwid = wide_prop_to_utf8(info, &dev, SPDRP_HARDWAREID);
        unsigned vendor = 0;
        unsigned device_id = 0;
        (void)parse_hardware_id(hwid, vendor, device_id);

        char selector[32]{};
        std::snprintf(selector, sizeof(selector), "pci:0000:%02x:%02x.%x",
                      static_cast<unsigned>(bus), dev_num, func_num);

        std::string desc = wide_prop_to_utf8(info, &dev, SPDRP_DEVICEDESC);
        if (desc.empty())
            desc = "Unknown GPU";

        std::string service = wide_prop_to_utf8(info, &dev, SPDRP_SERVICE);
        if (service.empty())
            service = "wddm";

        WinDisplayDevice entry;
        entry.device.selector = selector;
        entry.device.vendor = vendor;
        entry.device.device = device_id;
        entry.device.driver = std::move(service);
        entry.name = std::move(desc);
        out.push_back(std::move(entry));
    }

    std::sort(out.begin(), out.end(),
              [](const WinDisplayDevice& a, const WinDisplayDevice& b)
              { return a.device.selector < b.device.selector; });
    return out;
}
} // namespace

std::string normalize_selector(std::string_view selector)
{
    constexpr std::string_view format = "pci:0000:00:00.0";
    if (selector.size() != format.size())
        throw std::invalid_argument("--gpu expects pci:DDDD:BB:DD.F");
    for (std::size_t i = 0; i < format.size(); ++i)
        if ((i < 4 || i == 8 || i == 11 || i == 14)
                ? selector[i] != format[i]
                : !std::isxdigit(static_cast<unsigned char>(selector[i])))
            throw std::invalid_argument("--gpu expects pci:DDDD:BB:DD.F");
    if (hex(selector.substr(12, 2)) > 31 || hex(selector.substr(15, 1)) > 7)
        throw std::invalid_argument("--gpu PCI device/function out of range");
    std::string result(selector);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

std::vector<Device> discover(const std::filesystem::path& pci_root)
{
    if (pci_root.empty())
    {
        std::vector<Device> result;
        for (auto& item : discover_win32_pci())
        {
            item.device.name = std::move(item.name);
            result.push_back(std::move(item.device));
        }
        return result;
    }

    std::vector<Device> result;
    for (const auto& entry : std::filesystem::directory_iterator(pci_root))
    {
        std::string normalized_leaf = entry.path().filename().string();
        std::replace(normalized_leaf.begin(), normalized_leaf.end(), '_', ':');
        const auto category = read_first_line(entry.path() / "class");
        if (category.empty() || (hex(category) >> 16) != 3)
            continue;
        Device device;
        device.selector = normalize_selector("pci:" + normalized_leaf);
        device.vendor = hex(read_first_line(entry.path() / "vendor"));
        device.device = hex(read_first_line(entry.path() / "device"));
        std::error_code error;
        const auto driver = std::filesystem::read_symlink(entry.path() / "driver", error);
        device.driver = error ? "unbound" : driver.filename().string();
        result.push_back(std::move(device));
    }
    std::sort(result.begin(), result.end(),
              [](const auto& a, const auto& b) { return a.selector < b.selector; });
    return result;
}

void list_gpus()
{
    std::puts("PCI display hardware:");
    const auto win_devices = discover_win32_pci();
    for (const auto& item : win_devices)
    {
        const auto& gpu = item.device;
        std::printf("%s  %s  vendor=%04x device=%04x driver=%s\n", gpu.selector.c_str(),
                    item.name.c_str(), gpu.vendor, gpu.device, gpu.driver.c_str());
    }
}

void prepare_opengl(std::string_view selector)
{
    if (selector.empty())
        return;
    const auto canonical = normalize_selector(selector);
    const auto devices = discover();
    const auto chosen = std::find_if(devices.begin(), devices.end(),
                                     [&](const auto& d) { return d.selector == canonical; });
    if (chosen == devices.end())
        throw std::runtime_error("requested GPU does not exist: " + canonical);
    throw std::runtime_error(
        "explicit OpenGL GPU selection is unsupported on Windows; use --backend vulkan");
}

void verify_opengl(std::string_view selector, Resolve resolve)
{
    if (!resolve)
        throw std::invalid_argument("OpenGL resolver is null");
    const auto get = reinterpret_cast<const unsigned char* (*)(unsigned)>(resolve("glGetString"));
    const auto* name = get ? get(0x1F01 /* GL_RENDERER */) : nullptr;
    if (!name)
        throw std::runtime_error("OpenGL context is not current");
    const std::string renderer(reinterpret_cast<const char*>(name));
    std::fprintf(stderr, "[host_gpu] backend=opengl renderer=%s\n", renderer.c_str());
    detail::verify_identity(selector, {});
}
} // namespace nekomote::host_gpu
