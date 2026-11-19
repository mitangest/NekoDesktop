#pragma once

#include <memory>

#include "options.hpp"

namespace nekomote::win32
{
// 单线程 Win32 宿主薄壳，统一管理壁纸/桌宠窗口句柄、Vulkan/WGL 呈现状态、系统托盘图标与 C ABI 实例。
class Host
{
  public:
    explicit Host(Options options);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;
    void run();

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

void request_stop() noexcept;
} // namespace nekomote::win32
