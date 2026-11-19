#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nekomote::host_gpu
{
struct Device
{
    std::string selector;
    unsigned vendor{};
    unsigned device{};
    std::string driver;
    std::string name{};
};
using Proc = void (*)();
using Resolve = Proc (*)(const char*);
// 规范化 PCI 槽位选择器（pci:DDDD:BB:DD.F）。
std::string normalize_selector(std::string_view selector);
// 枚举本机 PCI 显示适配器（或离线测试桩目录）。
std::vector<Device> discover(const std::filesystem::path& pci_root = {});
void list_gpus();
// OpenGL 后端初始化前校验显卡选择器（Windows 下显式选卡仅支持 Vulkan）。
void prepare_opengl(std::string_view selector);
// 校验当前 OpenGL 上下文可用并输出诊断信息。
void verify_opengl(std::string_view selector, Resolve resolve);
} // namespace nekomote::host_gpu
