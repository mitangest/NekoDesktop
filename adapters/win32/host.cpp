#include "host.hpp"

#include <nekomote/abi.h>
#include <nekomote/host_gpu/gpu.hpp>
#include <nekomote/host_session/monitor.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#include <GL/gl.h>
#include <mmsystem.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <pdh.h>
#include <pdhmsg.h>
#pragma GCC diagnostic pop
#include <psapi.h>
#include <shellapi.h>
#include "debug_log.hpp"

#if defined(NEKOMOTE_HAS_VULKAN)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#pragma GCC diagnostic pop
#include "dcomp_vk_presenter.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace nekomote::win32
{
namespace
{
using Clock = std::chrono::steady_clock;
std::atomic<bool> g_stop_requested{false};

constexpr wchar_t kRenderWindowClass[] = L"NekoDesktopWallpaperWindow";
constexpr wchar_t kControlWindowClass[] = L"NekoDesktopControlWindow";
constexpr wchar_t kInputShieldClass[] = L"NekoDesktopInputShieldWindow";
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\NekoDesktopSingleInstance";
constexpr UINT kTrayCallbackMessage = WM_APP + 0x42;
constexpr UINT kOpenPanelMessage = WM_APP + 0x43;
constexpr UINT kTrayIconId = 1;
constexpr UINT_PTR kModalRenderTimerId = 0x4E4B;

// 系统托盘菜单命令 ID。
enum TrayCommand : UINT
{
    kCmdTogglePanel = 1001,
    kCmdTogglePause = 1002,
    kCmdToggleMute = 1003,
    kCmdNextCharacter = 1004,
    kCmdNextBackground = 1005,
    kCmdClearBackground = 1006,
    kCmdFit = 1007,
    kCmdReset = 1008,
    kCmdExit = 1009,
    kCmdCharacterBase = 2000,
    kCmdBackgroundBase = 4000,
    kCmdOutputBase = 6000,
    kCmdGpuAuto = 7000,
    kCmdGpuBase = 7001,
};

// WGL extension constants and function typedefs for OpenGL 3.3 core fallback.
constexpr int kWglContextMajorVersionArb = 0x2091;
constexpr int kWglContextMinorVersionArb = 0x2092;
constexpr int kWglContextProfileMaskArb = 0x9126;
constexpr int kWglContextCoreProfileBitArb = 0x00000001;
using PfnWglCreateContextAttribsARB = HGLRC(WINAPI*)(HDC, HGLRC, const int*);

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

void check(nekomote_error result, const char* operation)
{
    if (result != NEKOMOTE_OK)
    {
        const char* detail = nekomote_error_message();
        throw std::runtime_error(std::string(operation) + ": " + (detail ? detail : "ABI error"));
    }
}

uint64_t timestamp_ms() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count());
}

std::wstring utf8_to_wide(std::string_view text)
{
    if (text.empty())
        return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                             nullptr, 0);
    if (needed <= 0)
        return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                          needed);
    return wide;
}

std::string wide_to_utf8(const wchar_t* wide)
{
    if (!wide || !*wide)
        return {};
    const int len = static_cast<int>(std::wcslen(wide));
    const int needed =
        ::WideCharToMultiByte(CP_UTF8, 0, wide, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide, len, out.data(), needed, nullptr, nullptr);
    return out;
}

HMODULE g_opengl32_module = nullptr;

nekomote_gl_proc load_gl(const char* name)
{
    if (!name)
        return nullptr;
    PROC proc = ::wglGetProcAddress(name);
    const auto addr = reinterpret_cast<std::intptr_t>(proc);
    if (addr != 0 && addr != 1 && addr != 2 && addr != 3 && addr != -1)
        return reinterpret_cast<nekomote_gl_proc>(reinterpret_cast<void*>(proc));
    if (!g_opengl32_module)
        g_opengl32_module = ::GetModuleHandleW(L"opengl32.dll");
    if (!g_opengl32_module)
        return nullptr;
    return reinterpret_cast<nekomote_gl_proc>(
        reinterpret_cast<void*>(::GetProcAddress(g_opengl32_module, name)));
}

struct OutputInfo
{
    std::string name;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int refresh_hz = 60;
    bool primary = false;
};

BOOL CALLBACK enum_monitors_proc(HMONITOR monitor, HDC, LPRECT, LPARAM userdata)
{
    auto* list = reinterpret_cast<std::vector<OutputInfo>*>(userdata);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!::GetMonitorInfoW(monitor, &info))
        return TRUE;
    const int w = static_cast<int>(info.rcMonitor.right - info.rcMonitor.left);
    const int h = static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top);
    if (w <= 0 || h <= 0)
        return TRUE;
    OutputInfo out;
    out.name = wide_to_utf8(info.szDevice);
    out.x = static_cast<int>(info.rcMonitor.left);
    out.y = static_cast<int>(info.rcMonitor.top);
    out.width = w;
    out.height = h;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (::EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency > 1)
    {
        out.refresh_hz = std::clamp<int>(static_cast<int>(dm.dmDisplayFrequency), 30, 500);
    }
    out.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    list->push_back(std::move(out));
    return TRUE;
}

std::vector<OutputInfo> query_outputs()
{
    std::vector<OutputInfo> result;
    ::EnumDisplayMonitors(nullptr, nullptr, enum_monitors_proc, reinterpret_cast<LPARAM>(&result));
    return result;
}

// 生成紧凑易读的显示器与显卡菜单标签，适配 264px 宽度的侧边设置面板。
std::string format_output_label(const OutputInfo& out)
{
    std::string short_name = out.name;
    constexpr std::string_view prefix = "\\\\.\\";
    if (short_name.rfind(prefix, 0) == 0)
        short_name.erase(0, prefix.size());
    return short_name + " (" + std::to_string(out.width) + "x" + std::to_string(out.height) + ")";
}

std::string format_gpu_label(const nekomote::host_gpu::Device& dev)
{
    std::string label = dev.name.empty() ? dev.selector : dev.name;
    for (std::string_view token :
         {"NVIDIA GeForce ", "NVIDIA ", "(TM)", "(R)", " Graphics", " GPU"})
    {
        for (;;)
        {
            const auto pos = label.find(token);
            if (pos == std::string::npos)
                break;
            label.erase(pos, token.size());
        }
    }
    while (!label.empty() && label.back() == ' ')
        label.pop_back();
    if (label.empty())
        label = dev.selector;
    if (label.size() > 24)
        label.resize(24);
    return label;
}

// Desktop window hierarchy discovery supporting both Windows 11 24H2/26H2+
// (layered Progman with WS_EX_NOREDIRECTIONBITMAP owning SHELLDLL_DefView and
// WorkerW as direct children) and Windows 10 / 11 23H2 (top-level WorkerW).
struct DesktopHostTarget
{
    HWND progman = nullptr;
    HWND parent_hwnd = nullptr;
    HWND def_view = nullptr;
    HWND insert_after = HWND_BOTTOM;
    bool layered_progman = false;
};

struct ProgmanChildrenScan
{
    HWND def_view = nullptr;
    HWND worker_w = nullptr;
};

BOOL CALLBACK scan_progman_children(HWND hwnd, LPARAM param)
{
    auto* scan = reinterpret_cast<ProgmanChildrenScan*>(param);
    wchar_t cls[64]{};
    if (::GetClassNameW(hwnd, cls, 64) <= 0)
        return TRUE;
    if (std::wcscmp(cls, L"SHELLDLL_DefView") == 0)
        scan->def_view = hwnd;
    else if (std::wcscmp(cls, L"WorkerW") == 0)
        scan->worker_w = hwnd;
    return TRUE;
}

struct LegacyWorkerScan
{
    HWND def_view = nullptr;
    HWND worker_w = nullptr;
};

BOOL CALLBACK scan_legacy_worker(HWND top, LPARAM param)
{
    auto* scan = reinterpret_cast<LegacyWorkerScan*>(param);
    HWND def_view = ::FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view != nullptr)
    {
        scan->def_view = def_view;
        scan->worker_w = ::FindWindowExW(nullptr, top, L"WorkerW", nullptr);
        if (scan->worker_w != nullptr)
            return FALSE;
    }
    return TRUE;
}

bool try_resolve_desktop_target(DesktopHostTarget& target) noexcept
{
    target = DesktopHostTarget{};
    target.progman = ::FindWindowW(L"Progman", nullptr);
    if (!target.progman || !::IsWindow(target.progman))
        return false;

    DWORD_PTR msg_result = 0;
    if (!::SendMessageTimeoutW(target.progman, 0x052C, 0xD, 0x1, SMTO_NORMAL | SMTO_ABORTIFHUNG,
                               500, &msg_result))
    {
        if (::GetLastError() == ERROR_TIMEOUT)
            return false;
    }

    const LONG_PTR progman_ex = ::GetWindowLongPtrW(target.progman, GWL_EXSTYLE);
    ProgmanChildrenScan children{};
    ::EnumChildWindows(target.progman, scan_progman_children, reinterpret_cast<LPARAM>(&children));

    // Windows 11 24H2 / 26H2+ 架构：SHELLDLL_DefView 与 WorkerW 均为 Progman 直接子窗口。
    // Explorer 重启初期会先创建空 Progman，随后再创建 SHELLDLL_DefView 与 WorkerW；必须等待
    // SHELLDLL_DefView 就绪后再挂载，避免壁纸窗口被后创建的静态壁纸层 WorkerW 遮盖。
    if ((progman_ex & WS_EX_NOREDIRECTIONBITMAP) != 0 ||
        (children.def_view != nullptr && children.worker_w != nullptr))
    {
        if (!children.def_view || !::IsWindow(children.def_view))
            return false;
        target.parent_hwnd = target.progman;
        target.def_view = children.def_view;
        target.insert_after = children.def_view;
        target.layered_progman = true;
        return true;
    }

    // Windows 10 / Windows 11 <= 23H2 架构：顶层 WorkerW 兄弟窗口。
    LegacyWorkerScan legacy{};
    ::EnumWindows(scan_legacy_worker, reinterpret_cast<LPARAM>(&legacy));
    if (legacy.worker_w != nullptr && legacy.def_view != nullptr &&
        ::IsWindow(legacy.worker_w) && ::IsWindow(legacy.def_view))
    {
        target.parent_hwnd = legacy.worker_w;
        target.def_view = legacy.def_view;
        target.insert_after = HWND_TOP;
        target.layered_progman = false;
        return true;
    }

    if (children.def_view != nullptr && ::IsWindow(children.def_view))
    {
        target.parent_hwnd = target.progman;
        target.def_view = children.def_view;
        target.insert_after = children.def_view;
        target.layered_progman = true;
        return true;
    }
    return false;
}

DesktopHostTarget resolve_desktop_target()
{
    DesktopHostTarget target;
    // 开机自启或 Explorer 刚重启时桌面壳层可能尚未完成初始化，轮询等待最多约 3 秒。
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        if (try_resolve_desktop_target(target))
            return target;
        if (g_stop_requested.load(std::memory_order_acquire))
            break;
        ::Sleep(150);
    }
    if (!::FindWindowW(L"Progman", nullptr))
        throw std::runtime_error(
            "未检测到 Windows 资源管理器桌面窗口 (Progman)，请在正常交互式桌面会话中启动");
    throw std::runtime_error("cannot resolve Windows desktop WorkerW/SHELLDLL_DefView layer");
}

// 专用后台托盘通信线程：Shell_NotifyIconW 内部会向 explorer.exe (Shell_TrayWnd) 发送带 SMTO_BLOCK 的
// 同步跨进程消息；若在挂载为 Progman 子窗口的主 UI 线程直接调用，当 explorer.exe 同时向壁纸子窗口发送同步消息时
// 将触发双向等待死锁 (AppHangXProcB1 0x08000020)。将全部托盘 IPC 移至独立无窗口线程可彻底阻断死锁环。
class TrayIconWorker
{
  public:
    TrayIconWorker() = default;
    ~TrayIconWorker()
    {
        shutdown();
    }
    TrayIconWorker(const TrayIconWorker&) = delete;
    TrayIconWorker& operator=(const TrayIconWorker&) = delete;

    void start(HWND notify_hwnd, HICON icon, std::wstring initial_tip)
    {
        if (!notify_hwnd)
            return;
        bool need_spawn = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                return;
            notify_hwnd_ = notify_hwnd;
            icon_ = icon;
            desired_tip_ = std::move(initial_tip);
            desired_present_ = true;
            force_readd_ = true;
            dirty_ = true;
            if (!started_)
            {
                started_ = true;
                need_spawn = true;
            }
        }
        if (need_spawn)
            worker_ = std::thread(&TrayIconWorker::thread_main, this);
        cv_.notify_one();
    }

    void update_tip(std::wstring tip)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || stopping_ || !desired_present_)
                return;
            if (!force_readd_ && desired_tip_ == tip)
                return;
            desired_tip_ = std::move(tip);
            dirty_ = true;
        }
        cv_.notify_one();
    }

    void request_readd() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || stopping_ || !desired_present_)
                return;
            force_readd_ = true;
            dirty_ = true;
        }
        cv_.notify_one();
    }

    void shutdown() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_)
                return;
            desired_present_ = false;
            stopping_ = true;
            dirty_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable())
            worker_.join();
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = false;
        stopping_ = false;
    }

  private:
    void thread_main() noexcept
    {
        bool added = false;
        unsigned add_failures = 0;
        for (;;)
        {
            HWND hwnd = nullptr;
            HICON icon = nullptr;
            std::wstring tip;
            bool want_present = false;
            bool force_readd = false;
            bool stopping = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (add_failures > 0 && desired_present_ && !stopping_ && !dirty_)
                {
                    cv_.wait_for(lock, std::chrono::milliseconds(500),
                                 [this] { return dirty_ || stopping_; });
                }
                else
                {
                    cv_.wait(lock, [this] { return dirty_ || stopping_; });
                }
                hwnd = notify_hwnd_;
                icon = icon_;
                tip = desired_tip_;
                want_present = desired_present_;
                force_readd = force_readd_;
                stopping = stopping_;
                dirty_ = false;
                force_readd_ = false;
            }

            if (!want_present)
            {
                if (added && hwnd && ::IsWindow(hwnd))
                {
                    NOTIFYICONDATAW nid{};
                    nid.cbSize = sizeof(nid);
                    nid.hWnd = hwnd;
                    nid.uID = kTrayIconId;
                    (void)::Shell_NotifyIconW(NIM_DELETE, &nid);
                }
                added = false;
                add_failures = 0;
                if (stopping)
                    break;
                continue;
            }

            if (!hwnd || !::IsWindow(hwnd))
            {
                if (stopping)
                    break;
                continue;
            }

            if (force_readd)
                added = false;

            if (!added)
            {
                NOTIFYICONDATAW nid{};
                nid.cbSize = sizeof(nid);
                nid.hWnd = hwnd;
                nid.uID = kTrayIconId;
                nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
                nid.uCallbackMessage = kTrayCallbackMessage;
                nid.hIcon = icon;
                std::wcsncpy(nid.szTip, tip.c_str(), 127);
                nid.szTip[127] = L'\0';
                if (::Shell_NotifyIconW(NIM_ADD, &nid))
                {
                    added = true;
                    add_failures = 0;
                }
                else if (++add_failures > 10)
                {
                    add_failures = 0;
                }
            }
            else
            {
                NOTIFYICONDATAW nid{};
                nid.cbSize = sizeof(nid);
                nid.hWnd = hwnd;
                nid.uID = kTrayIconId;
                nid.uFlags = NIF_TIP;
                std::wcsncpy(nid.szTip, tip.c_str(), 127);
                nid.szTip[127] = L'\0';
                if (!::Shell_NotifyIconW(NIM_MODIFY, &nid))
                {
                    added = false;
                    add_failures = 1;
                }
            }

            if (stopping)
                break;
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    HWND notify_hwnd_ = nullptr;
    HICON icon_ = nullptr;
    std::wstring desired_tip_;
    bool started_ = false;
    bool stopping_ = false;
    bool desired_present_ = false;
    bool force_readd_ = false;
    bool dirty_ = false;
};

bool is_desktop_surface_window(HWND hwnd, HWND our_hwnd, HWND our_shield) noexcept
{
    if (!hwnd)
        return false;
    if (hwnd == our_hwnd || (our_shield && hwnd == our_shield))
        return true;
    wchar_t cls[64]{};
    if (::GetClassNameW(hwnd, cls, 64) <= 0)
        return false;
    if (std::wcscmp(cls, L"Progman") == 0 || std::wcscmp(cls, L"WorkerW") == 0 ||
        std::wcscmp(cls, L"SHELLDLL_DefView") == 0)
        return true;
    if (std::wcscmp(cls, L"SysListView32") == 0)
    {
        HWND parent = ::GetParent(hwnd);
        if (parent && ::GetClassNameW(parent, cls, 64) > 0 &&
            std::wcscmp(cls, L"SHELLDLL_DefView") == 0)
            return true;
    }
    return false;
}

// 枚举桌面层上方所有可见、非挂起 (DWMWA_CLOAKED) 的窗口矩形。仅在独立输入拦截线程低频调用，
// 彻底杜绝在 120Hz/180Hz 渲染主线程逐帧执行同步 DwmGetWindowAttribute 跨进程 IPC。
void collect_covering_rects_above_desktop(HWND desktop_anchor, HWND progman, HWND our_hwnd,
                                          HWND our_shield, HWND our_control,
                                          std::vector<RECT>& out_rects) noexcept
{
    out_rects.clear();
    if (!progman && !desktop_anchor)
        return;
    int guard = 0;
    for (HWND cur = ::GetTopWindow(nullptr); cur && guard < 512;
         cur = ::GetWindow(cur, GW_HWNDNEXT), ++guard)
    {
        if (cur == desktop_anchor || cur == progman)
            break;
        if (cur == our_hwnd || cur == our_shield || cur == our_control)
            continue;
        if (!::IsWindowVisible(cur) || ::IsIconic(cur))
            continue;
        if (is_desktop_surface_window(cur, our_hwnd, our_shield))
            break;

        wchar_t cls[64]{};
        if (::GetClassNameW(cur, cls, 64) > 0)
        {
            if (std::wcscmp(cls, L"Shell_TrayWnd") == 0 ||
                std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                std::wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
                std::wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
                std::wcscmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0 ||
                std::wcscmp(cls, L"ForegroundStaging") == 0)
            {
                continue;
            }
        }

        const LONG_PTR ex = ::GetWindowLongPtrW(cur, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0)
            continue;
        if ((ex & WS_EX_LAYERED) != 0)
        {
            COLORREF cr = 0;
            BYTE alpha = 255;
            DWORD lwa_flags = 0;
            if (::GetLayeredWindowAttributes(cur, &cr, &alpha, &lwa_flags) &&
                (lwa_flags & LWA_ALPHA) != 0 && alpha == 0)
            {
                continue;
            }
        }

        RECT rc{};
        if (!::GetWindowRect(cur, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
            continue;

        DWORD cloaked = 0;
        if (SUCCEEDED(::DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0)
        {
            continue;
        }

        RECT ext_rc{};
        if (SUCCEEDED(
                ::DwmGetWindowAttribute(cur, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc))))
        {
            ext_rc.left -= 4;
            ext_rc.top -= 4;
            ext_rc.right += 4;
            ext_rc.bottom += 4;
            out_rects.push_back(ext_rc);
        }
        else
        {
            out_rects.push_back(rc);
        }
    }
}

struct InputShieldEvent
{
    enum class Kind : uint8_t
    {
        ButtonDown,
        ButtonUp,
        Wheel,
    };
    Kind kind = Kind::ButtonDown;
    POINT screen_pt{};
    short wheel_delta = 0;
    uint64_t timestamp_ms = 0;
};

// 独立桌面输入拦截工作线程：拥有 256x256 DirectComposition 零重定向透明拦截窗 (WS_EX_NOREDIRECTIONBITMAP)，
// 将互动期间 1000Hz 硬件鼠标触发的 WM_NCHITTEST / WM_SETCURSOR / WM_MOUSEMOVE、SetWindowPos 与 DWM 遮挡查询
// 100% 隔离在工作线程内，使 Vulkan 高刷渲染主线程在互动时与静置时一样保持零消息打断的锁相节拍。
class InputShieldWorker
{
  public:
    static constexpr int kShieldSize = 256;
    static constexpr int kShieldHalf = kShieldSize / 2;
    static constexpr int kShieldMargin = 48;

    InputShieldWorker() = default;
    ~InputShieldWorker()
    {
        shutdown();
    }
    InputShieldWorker(const InputShieldWorker&) = delete;
    InputShieldWorker& operator=(const InputShieldWorker&) = delete;

    void start(POINT initial_pos, HWND desktop_anchor, HWND progman, HWND render_hwnd,
               HWND control_hwnd, HANDLE idle_wake_timer)
    {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            desktop_anchor_ = desktop_anchor;
            progman_ = progman;
            render_hwnd_ = render_hwnd;
            control_hwnd_ = control_hwnd;
            idle_wake_timer_ = idle_wake_timer;
            desired_pt_ = initial_pos;
            rescan_requested_ = true;
            if (started_)
            {
                if (wakeup_event_)
                    ::SetEvent(wakeup_event_);
                return;
            }
            stopping_ = false;
            desired_visible_ = false;
            wakeup_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!wakeup_event_)
                return;
            started_ = true;
        }
        worker_ = std::thread(&InputShieldWorker::thread_main, this);
    }

    void update_context(HWND desktop_anchor, HWND progman, HWND render_hwnd, HWND control_hwnd,
                        HANDLE idle_wake_timer) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!started_ || stopping_)
                return;
            desktop_anchor_ = desktop_anchor;
            progman_ = progman;
            render_hwnd_ = render_hwnd;
            control_hwnd_ = control_hwnd;
            idle_wake_timer_ = idle_wake_timer;
            rescan_requested_ = true;
        }
        if (wakeup_event_)
            ::SetEvent(wakeup_event_);
    }

    void update_target(bool want_visible, POINT pt, HWND desktop_anchor, HWND progman) noexcept
    {
        bool need_wake = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!started_ || stopping_)
                return;
            desktop_anchor_ = desktop_anchor;
            progman_ = progman;
            desired_pt_ = pt;
            if (desired_visible_ != want_visible)
            {
                desired_visible_ = want_visible;
                need_wake = true;
            }
            else if (want_visible && !button_held_.load(std::memory_order_relaxed))
            {
                const int sx = shield_x_.load(std::memory_order_relaxed);
                const int sy = shield_y_.load(std::memory_order_relaxed);
                if (!visible_.load(std::memory_order_relaxed) || pt.x < sx + kShieldMargin ||
                    pt.x >= sx + kShieldSize - kShieldMargin || pt.y < sy + kShieldMargin ||
                    pt.y >= sy + kShieldSize - kShieldMargin)
                {
                    need_wake = true;
                }
            }
        }
        if (need_wake && wakeup_event_)
            ::SetEvent(wakeup_event_);
    }

    void hide() noexcept
    {
        bool need_wake = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!started_ || stopping_)
                return;
            if (desired_visible_ || visible_.load(std::memory_order_relaxed))
            {
                desired_visible_ = false;
                need_wake = true;
            }
        }
        if (need_wake && wakeup_event_)
            ::SetEvent(wakeup_event_);
    }

    void request_cover_rescan() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!started_ || stopping_)
                return;
            rescan_requested_ = true;
        }
        if (wakeup_event_)
            ::SetEvent(wakeup_event_);
    }

    void set_render_idle(bool idle) noexcept
    {
        render_idle_.store(idle, std::memory_order_relaxed);
    }

    bool is_visible() const noexcept
    {
        return visible_.load(std::memory_order_acquire);
    }

    bool is_button_held() const noexcept
    {
        return button_held_.load(std::memory_order_acquire);
    }

    HWND hwnd() const noexcept
    {
        return shield_hwnd_.load(std::memory_order_acquire);
    }

    bool is_point_covered(POINT pt) const noexcept
    {
        std::lock_guard<std::mutex> lock(cover_mutex_);
        for (const RECT& rc : cover_rects_)
        {
            if (::PtInRect(&rc, pt))
                return true;
        }
        return false;
    }

    void drain_events(std::vector<InputShieldEvent>& out)
    {
        out.clear();
        std::lock_guard<std::mutex> lock(event_mutex_);
        if (!events_.empty())
            out.swap(events_);
    }

    void shutdown() noexcept
    {
        HANDLE wake = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!started_)
                return;
            stopping_ = true;
            desired_visible_ = false;
            wake = wakeup_event_;
        }
        if (wake)
            ::SetEvent(wake);
        if (worker_.joinable())
            worker_.join();
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (wakeup_event_)
        {
            ::CloseHandle(wakeup_event_);
            wakeup_event_ = nullptr;
        }
        started_ = false;
        stopping_ = false;
        visible_.store(false, std::memory_order_release);
        button_held_.store(false, std::memory_order_release);
        shield_hwnd_.store(nullptr, std::memory_order_release);
    }

  private:
    static LRESULT CALLBACK shield_wnd_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept
    {
        if (msg == WM_NCCREATE)
        {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(window, GWLP_USERDATA,
                                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<InputShieldWorker*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self)
            return self->handle_window_message(window, msg, wp, lp);
        return ::DefWindowProcW(window, msg, wp, lp);
    }

    void wake_render_if_idle() noexcept
    {
        if (!render_idle_.load(std::memory_order_relaxed))
            return;
        HANDLE timer = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            timer = idle_wake_timer_;
        }
        if (timer)
        {
            LARGE_INTEGER due{};
            due.QuadPart = -1;
            (void)::SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
        }
    }

    void push_event(InputShieldEvent ev) noexcept
    {
        try
        {
            std::lock_guard<std::mutex> lock(event_mutex_);
            if (events_.size() < 256)
                events_.push_back(ev);
        }
        catch (...)
        {
        }
        wake_render_if_idle();
    }

    LRESULT handle_window_message(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept
    {
        switch (msg)
        {
            case WM_NCHITTEST:
                return HTCLIENT;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_SETCURSOR:
                if (arrow_cursor_)
                    ::SetCursor(arrow_cursor_);
                return TRUE;
            case WM_ERASEBKGND:
                return 1;
            case WM_LBUTTONDOWN:
            {
                POINT pt{};
                ::GetCursorPos(&pt);
                button_held_.store(true, std::memory_order_release);
                ::SetCapture(window);
                push_event({InputShieldEvent::Kind::ButtonDown, pt, 0, timestamp_ms()});
                return 0;
            }
            case WM_MOUSEMOVE:
                return 0;
            case WM_LBUTTONUP:
            {
                POINT pt{};
                ::GetCursorPos(&pt);
                const bool was_held = button_held_.exchange(false, std::memory_order_acq_rel);
                if (::GetCapture() == window)
                    ::ReleaseCapture();
                if (was_held)
                    push_event({InputShieldEvent::Kind::ButtonUp, pt, 0, timestamp_ms()});
                return 0;
            }
            case WM_CAPTURECHANGED:
                if (reinterpret_cast<HWND>(lp) != window &&
                    button_held_.exchange(false, std::memory_order_acq_rel))
                {
                    POINT pt{};
                    ::GetCursorPos(&pt);
                    push_event({InputShieldEvent::Kind::ButtonUp, pt, 0, timestamp_ms()});
                }
                return 0;
            case WM_MOUSEWHEEL:
            {
                POINT pt{};
                ::GetCursorPos(&pt);
                const auto delta = static_cast<short>((wp >> 16U) & 0xffffU);
                if (delta != 0)
                    push_event({InputShieldEvent::Kind::Wheel, pt, delta, timestamp_ms()});
                return 0;
            }
            default:
                break;
        }
        return ::DefWindowProcW(window, msg, wp, lp);
    }

    void thread_main() noexcept
    {
        arrow_cursor_ =
            ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(32512)));

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &InputShieldWorker::shield_wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kInputShieldClass;
        (void)::RegisterClassExW(&wc);

        POINT init_pt{};
        HWND anchor = nullptr;
        HWND progman = nullptr;
        HWND render_hwnd = nullptr;
        HWND control_hwnd = nullptr;
        HANDLE wake_evt = nullptr;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            init_pt = desired_pt_;
            anchor = desktop_anchor_;
            progman = progman_;
            render_hwnd = render_hwnd_;
            control_hwnd = control_hwnd_;
            wake_evt = wakeup_event_;
        }

        HWND hwnd = nullptr;
#if defined(NEKOMOTE_HAS_VULKAN)
        ID3D11Device* d3d = nullptr;
        ID3D11DeviceContext* d3d_ctx = nullptr;
        IDXGIDevice* dxgi = nullptr;
        IDCompositionDevice* dcomp = nullptr;
        IDCompositionTarget* dcomp_target = nullptr;
        IDCompositionVisual* dcomp_visual = nullptr;
        IDCompositionSurface* dcomp_surface = nullptr;

        // 优先创建零 GDI 重定向表面的 DirectComposition 1/255 Alpha 拦截窗，彻底消除传统 WS_EX_LAYERED GDI 精灵锁争用。
        hwnd = ::CreateWindowExW(
            static_cast<DWORD>(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE),
            kInputShieldClass, L"NekoDesktopInputShield", WS_POPUP, init_pt.x, init_pt.y, kShieldSize,
            kShieldSize, nullptr, nullptr, wc.hInstance, this);
        bool dcomp_ready = false;
        if (hwnd)
        {
            IDXGIAdapter1* display_adapter = nullptr;
            IDXGIFactory1* dxgi_factory = nullptr;
            if (SUCCEEDED(::CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                               reinterpret_cast<void**>(&dxgi_factory))) &&
                dxgi_factory)
            {
                // 优先选择直连物理显示输出的显卡（混合显卡本上即核显）承载 96x96 输入拦截面，避免额外跨卡合成纹理。
                for (UINT ai = 0;; ++ai)
                {
                    IDXGIAdapter1* cand = nullptr;
                    if (dxgi_factory->EnumAdapters1(ai, &cand) != S_OK)
                        break;
                    DXGI_ADAPTER_DESC1 desc{};
                    IDXGIOutput* out0 = nullptr;
                    const bool has_output =
                        SUCCEEDED(cand->GetDesc1(&desc)) &&
                        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                        cand->EnumOutputs(0, &out0) == S_OK && out0 != nullptr;
                    if (out0)
                        out0->Release();
                    if (has_output)
                    {
                        display_adapter = cand;
                        break;
                    }
                    cand->Release();
                }
                dxgi_factory->Release();
            }
            const HRESULT d3d_hr = ::D3D11CreateDevice(
                display_adapter,
                display_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr,
                &d3d_ctx);
            if (display_adapter)
                display_adapter->Release();
            if (SUCCEEDED(d3d_hr) && d3d && d3d_ctx &&
                SUCCEEDED(d3d->QueryInterface(__uuidof(IDXGIDevice),
                                              reinterpret_cast<void**>(&dxgi))) &&
                dxgi &&
                SUCCEEDED(::DCompositionCreateDevice(dxgi, __uuidof(IDCompositionDevice),
                                                     reinterpret_cast<void**>(&dcomp))) &&
                dcomp &&
                SUCCEEDED(dcomp->CreateTargetForHwnd(hwnd, TRUE, &dcomp_target)) &&
                dcomp_target && SUCCEEDED(dcomp->CreateVisual(&dcomp_visual)) && dcomp_visual &&
                SUCCEEDED(dcomp->CreateSurface(kShieldSize, kShieldSize, DXGI_FORMAT_B8G8R8A8_UNORM,
                                               DXGI_ALPHA_MODE_PREMULTIPLIED, &dcomp_surface)) &&
                dcomp_surface)
            {
                ID3D11Texture2D* surf_tex = nullptr;
                POINT surf_off{};
                if (SUCCEEDED(dcomp_surface->BeginDraw(nullptr, __uuidof(ID3D11Texture2D),
                                                       reinterpret_cast<void**>(&surf_tex),
                                                       &surf_off)) &&
                    surf_tex)
                {
                    std::vector<uint32_t> alpha_px(
                        static_cast<std::size_t>(kShieldSize) *
                            static_cast<std::size_t>(kShieldSize),
                        0x01000000U);
                    const D3D11_BOX box{
                        static_cast<UINT>(surf_off.x),
                        static_cast<UINT>(surf_off.y),
                        0U,
                        static_cast<UINT>(surf_off.x + kShieldSize),
                        static_cast<UINT>(surf_off.y + kShieldSize),
                        1U};
                    d3d_ctx->UpdateSubresource(surf_tex, 0, &box, alpha_px.data(),
                                               static_cast<UINT>(kShieldSize * 4), 0);
                    surf_tex->Release();
                    (void)dcomp_surface->EndDraw();
                    if (SUCCEEDED(dcomp_visual->SetContent(dcomp_surface)) &&
                        SUCCEEDED(dcomp_target->SetRoot(dcomp_visual)) &&
                        SUCCEEDED(dcomp->Commit()))
                    {
                        dcomp_ready = true;
                    }
                }
            }
            if (!dcomp_ready)
            {
                ::DestroyWindow(hwnd);
                hwnd = nullptr;
            }
        }
#endif
        if (!hwnd)
        {
            hwnd = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                     kInputShieldClass, L"NekoDesktopInputShield", WS_POPUP, init_pt.x,
                                     init_pt.y, kShieldSize, kShieldSize, nullptr, nullptr,
                                     wc.hInstance, this);
            if (hwnd)
                (void)::SetLayeredWindowAttributes(hwnd, 0, 1, LWA_ALPHA);
        }

        shield_hwnd_.store(hwnd, std::memory_order_release);
        std::vector<RECT> scratch_rects;
        scratch_rects.reserve(32);
        collect_covering_rects_above_desktop(anchor, progman, render_hwnd, hwnd, control_hwnd,
                                             scratch_rects);
        {
            std::lock_guard<std::mutex> lock(cover_mutex_);
            cover_rects_ = scratch_rects;
        }
        auto next_scan = Clock::now() + std::chrono::milliseconds(1500);
        bool shown_once = false;
        constexpr int kParkedCoord = -32000;

        for (;;)
        {
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                if (msg.message == WM_QUIT)
                    break;
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }

            bool stopping = false;
            bool want_vis = false;
            bool force_scan = false;
            POINT target_pt{};
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                stopping = stopping_;
                want_vis = desired_visible_;
                target_pt = desired_pt_;
                anchor = desktop_anchor_;
                progman = progman_;
                render_hwnd = render_hwnd_;
                control_hwnd = control_hwnd_;
                force_scan = rescan_requested_;
                rescan_requested_ = false;
            }
            if (stopping)
                break;

            const bool held = button_held_.load(std::memory_order_acquire);
            const bool effective_vis = want_vis || held;
            const bool cur_vis = visible_.load(std::memory_order_relaxed);

            if (hwnd)
            {
                if (!effective_vis)
                {
                    if (cur_vis)
                    {
                        // 将拦截窗平滑移至屏幕外停泊 (-32000, -32000) 而非反复调用 SW_HIDE / SWP_SHOWWINDOW，
                        // 彻底消除鼠标进出角色判定区瞬间触发 DWM 顶层视觉树重建导致的掉帧。
                        (void)::SetWindowPos(hwnd, nullptr, kParkedCoord, kParkedCoord, kShieldSize,
                                             kShieldSize,
                                             SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE |
                                                 SWP_NOSENDCHANGING | SWP_NOREDRAW);
                        shield_x_.store(kParkedCoord, std::memory_order_relaxed);
                        shield_y_.store(kParkedCoord, std::memory_order_relaxed);
                        visible_.store(false, std::memory_order_release);
                    }
                }
                else if (!cur_vis)
                {
                    const int sx = static_cast<int>(target_pt.x) - kShieldHalf;
                    const int sy = static_cast<int>(target_pt.y) - kShieldHalf;
                    HWND ref_anchor = anchor ? anchor : progman;
                    const bool already_ordered =
                        shown_once && ref_anchor && (::GetWindow(hwnd, GW_HWNDNEXT) == ref_anchor);
                    if (already_ordered)
                    {
                        // 拦截窗已紧邻桌面锚点正上方，从屏外停泊位恢复时保持 SWP_NOZORDER，避免指针进入角色瞬间触发 DWM 顶层 Z 序重排闪动。
                        (void)::SetWindowPos(hwnd, nullptr, sx, sy, kShieldSize, kShieldSize,
                                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE |
                                                 SWP_NOSENDCHANGING | SWP_NOREDRAW);
                    }
                    else
                    {
                        HWND prev = ref_anchor ? ::GetWindow(ref_anchor, GW_HWNDPREV) : nullptr;
                        while (prev && prev == hwnd)
                            prev = ::GetWindow(prev, GW_HWNDPREV);
                        const UINT flags = shown_once
                                               ? (SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOSENDCHANGING |
                                                  SWP_NOREDRAW)
                                               : (SWP_NOACTIVATE | SWP_SHOWWINDOW |
                                                  SWP_NOSENDCHANGING);
                        (void)::SetWindowPos(hwnd, prev ? prev : HWND_TOP, sx, sy, kShieldSize,
                                             kShieldSize, flags);
                    }
                    shown_once = true;
                    shield_x_.store(sx, std::memory_order_relaxed);
                    shield_y_.store(sy, std::memory_order_relaxed);
                    visible_.store(true, std::memory_order_release);
                }
                else if (!held)
                {
                    const int cur_x = shield_x_.load(std::memory_order_relaxed);
                    const int cur_y = shield_y_.load(std::memory_order_relaxed);
                    if (target_pt.x < cur_x + kShieldMargin ||
                        target_pt.x >= cur_x + kShieldSize - kShieldMargin ||
                        target_pt.y < cur_y + kShieldMargin ||
                        target_pt.y >= cur_y + kShieldSize - kShieldMargin)
                    {
                        const int sx = static_cast<int>(target_pt.x) - kShieldHalf;
                        const int sy = static_cast<int>(target_pt.y) - kShieldHalf;
                        (void)::SetWindowPos(hwnd, nullptr, sx, sy, kShieldSize, kShieldSize,
                                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE |
                                                 SWP_NOSENDCHANGING | SWP_NOREDRAW);
                        shield_x_.store(sx, std::memory_order_relaxed);
                        shield_y_.store(sy, std::memory_order_relaxed);
                    }
                }
            }

            const auto now = Clock::now();
            if (force_scan || now >= next_scan)
            {
                next_scan = now + std::chrono::milliseconds(1500);
                collect_covering_rects_above_desktop(anchor, progman, render_hwnd, hwnd,
                                                     control_hwnd, scratch_rects);
                std::lock_guard<std::mutex> lock(cover_mutex_);
                cover_rects_ = scratch_rects;
            }

            const DWORD timeout_ms = 500u;
            if (wake_evt)
            {
                (void)::MsgWaitForMultipleObjectsEx(1, &wake_evt, timeout_ms, QS_ALLINPUT,
                                                    MWMO_INPUTAVAILABLE);
            }
        }

        if (hwnd && ::IsWindow(hwnd))
        {
            if (::GetCapture() == hwnd)
                ::ReleaseCapture();
            ::ShowWindow(hwnd, SW_HIDE);
            ::DestroyWindow(hwnd);
        }
        shield_hwnd_.store(nullptr, std::memory_order_release);
#if defined(NEKOMOTE_HAS_VULKAN)
        if (dcomp_target)
            (void)dcomp_target->SetRoot(nullptr);
        if (dcomp)
            (void)dcomp->Commit();
        if (dcomp_surface)
            dcomp_surface->Release();
        if (dcomp_visual)
            dcomp_visual->Release();
        if (dcomp_target)
            dcomp_target->Release();
        if (dcomp)
            dcomp->Release();
        if (dxgi)
            dxgi->Release();
        if (d3d_ctx)
            d3d_ctx->Release();
        if (d3d)
            d3d->Release();
#endif
    }

    std::mutex state_mutex_;
    HANDLE wakeup_event_ = nullptr;
    HANDLE idle_wake_timer_ = nullptr;
    std::thread worker_;
    HCURSOR arrow_cursor_ = nullptr;
    HWND desktop_anchor_ = nullptr;
    HWND progman_ = nullptr;
    HWND render_hwnd_ = nullptr;
    HWND control_hwnd_ = nullptr;
    POINT desired_pt_{};
    bool started_ = false;
    bool stopping_ = false;
    bool desired_visible_ = false;
    bool rescan_requested_ = false;

    std::atomic<HWND> shield_hwnd_{nullptr};
    std::atomic<bool> visible_{false};
    std::atomic<bool> button_held_{false};
    std::atomic<bool> render_idle_{false};
    std::atomic<int> shield_x_{-10000};
    std::atomic<int> shield_y_{-10000};

    mutable std::mutex cover_mutex_;
    std::vector<RECT> cover_rects_;

    std::mutex event_mutex_;
    std::vector<InputShieldEvent> events_;
};

// 轻量后台显卡负载采样线程：按 250ms 低频轮询系统级 WDDM 3D 引擎占用率，按物理适配器引擎哈希聚合峰值，
// 渲染主线程仅原子读取最新百分比（0 系统调用阻塞）；壁纸遮挡或暂停期间完全休眠零开销。
class GpuLoadSampler
{
  public:
    GpuLoadSampler() = default;
    ~GpuLoadSampler()
    {
        shutdown();
    }
    GpuLoadSampler(const GpuLoadSampler&) = delete;
    GpuLoadSampler& operator=(const GpuLoadSampler&) = delete;

    void start()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_)
            return;
        stopping_ = false;
        active_ = true;
        started_ = true;
        worker_ = std::thread(&GpuLoadSampler::thread_main, this);
    }

    void set_active(bool active) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || stopping_ || active_ == active)
                return;
            active_ = active;
            if (!active)
                max_gpu_pct_.store(0.0f, std::memory_order_relaxed);
        }
        cv_.notify_one();
    }

    void shutdown() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_)
                return;
            stopping_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable())
            worker_.join();
        started_ = false;
    }

    float max_gpu_percent() const noexcept
    {
        return max_gpu_pct_.load(std::memory_order_relaxed);
    }

  private:
    static std::uint64_t hash_engine_key(const wchar_t* name) noexcept
    {
        if (!name)
            return 0;
        const wchar_t* start = std::wcsstr(name, L"luid_");
        if (!start)
            start = name;
        const wchar_t* end = std::wcsstr(start, L"_engtype");
        if (!end)
            end = start + std::wcslen(start);
        std::uint64_t h = 14695981039346656037ULL;
        for (const wchar_t* p = start; p < end; ++p)
        {
            wchar_t ch = *p;
            if (ch >= L'A' && ch <= L'Z')
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            h ^= static_cast<std::uint64_t>(ch);
            h *= 1099511628211ULL;
        }
        return h == 0 ? 1ULL : h;
    }

    void thread_main() noexcept
    {
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        if (HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll"))
        {
            struct PowerThrottlingState
            {
                ULONG version;
                ULONG control_mask;
                ULONG state_mask;
            };
            using PfnSetThreadInfo = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
            if (FARPROC raw = ::GetProcAddress(k32, "SetThreadInformation"))
            {
                PfnSetThreadInfo set_thr = nullptr;
                std::memcpy(&set_thr, &raw, sizeof(set_thr));
                PowerThrottlingState thr_state{1u, 0x1u, 0x1u};
                (void)set_thr(::GetCurrentThread(), 4, &thr_state,
                              static_cast<DWORD>(sizeof(thr_state)));
            }
        }

        HMODULE pdh_mod =
            ::LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!pdh_mod)
            return;

        using PfnOpenQuery = PDH_STATUS(WINAPI*)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
        using PfnAddEnglishCounter =
            PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
        using PfnCollectQueryData = PDH_STATUS(WINAPI*)(PDH_HQUERY);
        using PfnGetArrayW = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD,
                                                 PDH_FMT_COUNTERVALUE_ITEM_W*);
        using PfnCloseQuery = PDH_STATUS(WINAPI*)(PDH_HQUERY);

        const auto resolve_fn = [pdh_mod]<typename Fn>(const char* sym) noexcept -> Fn
        {
            FARPROC raw = ::GetProcAddress(pdh_mod, sym);
            Fn fn = nullptr;
            if (raw)
                std::memcpy(&fn, &raw, sizeof(fn));
            return fn;
        };
        const auto fn_open = resolve_fn.operator()<PfnOpenQuery>("PdhOpenQueryW");
        const auto fn_add = resolve_fn.operator()<PfnAddEnglishCounter>("PdhAddEnglishCounterW");
        const auto fn_collect = resolve_fn.operator()<PfnCollectQueryData>("PdhCollectQueryData");
        const auto fn_get_array =
            resolve_fn.operator()<PfnGetArrayW>("PdhGetFormattedCounterArrayW");
        const auto fn_close = resolve_fn.operator()<PfnCloseQuery>("PdhCloseQuery");

        PDH_HQUERY query = nullptr;
        PDH_HCOUNTER counter = nullptr;
        if (!fn_open || !fn_add || !fn_collect || !fn_get_array || !fn_close ||
            fn_open(nullptr, 0, &query) != ERROR_SUCCESS || !query ||
            fn_add(query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &counter) !=
                ERROR_SUCCESS ||
            !counter)
        {
            if (query && fn_close)
                (void)fn_close(query);
            ::FreeLibrary(pdh_mod);
            return;
        }

        std::vector<std::byte> raw_buf(16384);
        bool primed = false;

        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (stopping_)
                    break;
                if (!active_)
                {
                    primed = false;
                    cv_.wait(lock, [this] { return stopping_ || active_; });
                    if (stopping_)
                        break;
                }
                else
                {
                    cv_.wait_for(lock, std::chrono::milliseconds(250),
                                 [this] { return stopping_ || !active_; });
                    if (stopping_)
                        break;
                    if (!active_)
                    {
                        primed = false;
                        continue;
                    }
                }
            }

            if (fn_collect(query) != ERROR_SUCCESS)
                continue;
            if (!primed)
            {
                primed = true;
                continue;
            }

            DWORD buf_bytes = static_cast<DWORD>(raw_buf.size());
            DWORD item_count = 0;
            PDH_STATUS st = fn_get_array(
                counter, PDH_FMT_DOUBLE, &buf_bytes, &item_count,
                reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(raw_buf.data()));
            if (st == static_cast<PDH_STATUS>(PDH_MORE_DATA) && buf_bytes > raw_buf.size() &&
                buf_bytes <= 4U * 1024U * 1024U)
            {
                raw_buf.resize(buf_bytes + 4096U);
                buf_bytes = static_cast<DWORD>(raw_buf.size());
                item_count = 0;
                st = fn_get_array(
                    counter, PDH_FMT_DOUBLE, &buf_bytes, &item_count,
                    reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(raw_buf.data()));
            }
            if (st != ERROR_SUCCESS || item_count == 0)
                continue;

            struct Bucket
            {
                std::uint64_t hash = 0;
                double sum = 0.0;
            };
            std::array<Bucket, 16> buckets{};
            std::size_t bucket_count = 0;
            double fallback_max = 0.0;

            const auto* items =
                reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W*>(raw_buf.data());
            for (DWORD i = 0; i < item_count; ++i)
            {
                if (items[i].FmtValue.CStatus != ERROR_SUCCESS)
                    continue;
                const double val = items[i].FmtValue.doubleValue;
                if (!std::isfinite(val) || val <= 0.0)
                    continue;
                const std::uint64_t h = hash_engine_key(items[i].szName);
                bool merged = false;
                for (std::size_t b = 0; b < bucket_count; ++b)
                {
                    if (buckets[b].hash == h)
                    {
                        buckets[b].sum += val;
                        merged = true;
                        break;
                    }
                }
                if (!merged)
                {
                    if (bucket_count < buckets.size())
                        buckets[bucket_count++] = {h, val};
                    else
                        fallback_max = std::max(fallback_max, val);
                }
            }

            double peak = fallback_max;
            for (std::size_t b = 0; b < bucket_count; ++b)
                peak = std::max(peak, buckets[b].sum);
            max_gpu_pct_.store(static_cast<float>(std::clamp(peak, 0.0, 100.0)),
                               std::memory_order_relaxed);
        }

        (void)fn_close(query);
        ::FreeLibrary(pdh_mod);
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool started_ = false;
    bool stopping_ = false;
    bool active_ = false;
    std::atomic<float> max_gpu_pct_{0.0f};
};

HICON create_tray_hicon(const std::string& assets_dir)
{
    if (!assets_dir.empty())
    {
        const auto png_path =
            (std::filesystem::path(assets_dir) / "icons" / "toggle.png").string();
        if (nekomote_image* img = nekomote_image_load_png(png_path.c_str()))
        {
            const int w = nekomote_image_width(img);
            const int h = nekomote_image_height(img);
            const uint8_t* rgba = nekomote_image_pixels(img);
            HICON custom_icon = nullptr;
            if (w > 0 && h > 0 && rgba != nullptr)
            {
                BITMAPV5HEADER bi{};
                bi.bV5Size = sizeof(bi);
                bi.bV5Width = w;
                bi.bV5Height = -h; // top-down DIB
                bi.bV5Planes = 1;
                bi.bV5BitCount = 32;
                bi.bV5Compression = BI_BITFIELDS;
                bi.bV5RedMask = 0x00FF0000;
                bi.bV5GreenMask = 0x0000FF00;
                bi.bV5BlueMask = 0x000000FF;
                bi.bV5AlphaMask = 0xFF000000;

                void* bits = nullptr;
                HDC screen_dc = ::GetDC(nullptr);
                HBITMAP color_bmp = ::CreateDIBSection(
                    screen_dc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits,
                    nullptr, 0);
                ::ReleaseDC(nullptr, screen_dc);
                if (color_bmp && bits)
                {
                    auto* dst = static_cast<uint8_t*>(bits);
                    const std::size_t pixels =
                        static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
                    for (std::size_t i = 0; i < pixels; ++i)
                    {
                        dst[i * 4 + 0] = rgba[i * 4 + 2]; // B
                        dst[i * 4 + 1] = rgba[i * 4 + 1]; // G
                        dst[i * 4 + 2] = rgba[i * 4 + 0]; // R
                        dst[i * 4 + 3] = rgba[i * 4 + 3]; // A
                    }
                    HBITMAP mask_bmp = ::CreateBitmap(w, h, 1, 1, nullptr);
                    ICONINFO ii{};
                    ii.fIcon = TRUE;
                    ii.hbmMask = mask_bmp;
                    ii.hbmColor = color_bmp;
                    custom_icon = ::CreateIconIndirect(&ii);
                    if (mask_bmp)
                        ::DeleteObject(mask_bmp);
                    ::DeleteObject(color_bmp);
                }
            }
            nekomote_image_destroy(img);
            if (custom_icon)
                return custom_icon;
        }
    }
    if (HICON res_icon = static_cast<HICON>(::LoadImageW(
            ::GetModuleHandleW(nullptr), reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(101)),
            IMAGE_ICON, 0, 0, LR_DEFAULTSIZE)))
        return res_icon;
    return ::LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(32512)));
}

// 动态壁纸窗口挂载于 Progman 下永不持有前台焦点；Windows 11 默认会对非前台 GUI 进程开启
// PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION (0x4) 与 EXECUTION_SPEED (0x1)，将高于 64Hz 的等待定时器
// 强行合并至 15.625ms 系统时钟节拍导致 >60 FPS 剧烈抖动。活跃渲染期间显式解除节流并启用 1ms 时钟，遮挡暂停时恢复 EcoQoS 省电。
void set_process_and_thread_power_qos(bool eco_mode) noexcept
{
    struct PowerThrottlingState
    {
        ULONG version;
        ULONG control_mask;
        ULONG state_mask;
    };
    using PfnSetInfo = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
    static const PfnSetInfo set_proc_fn = []() noexcept -> PfnSetInfo
    {
        HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
        if (!k32)
            return nullptr;
        FARPROC raw = ::GetProcAddress(k32, "SetProcessInformation");
        PfnSetInfo resolved = nullptr;
        if (raw)
            std::memcpy(&resolved, &raw, sizeof(resolved));
        return resolved;
    }();
    static const PfnSetInfo set_thread_fn = []() noexcept -> PfnSetInfo
    {
        HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
        if (!k32)
            return nullptr;
        FARPROC raw = ::GetProcAddress(k32, "SetThreadInformation");
        PfnSetInfo resolved = nullptr;
        if (raw)
            std::memcpy(&resolved, &raw, sizeof(resolved));
        return resolved;
    }();

    constexpr int kPowerThrottlingInfoClass = 4;
    constexpr ULONG kPowerThrottlingVersion = 1u;
    constexpr ULONG kExecutionSpeedMask = 0x1u;
    constexpr ULONG kIgnoreTimerResolutionMask = 0x4u;

    if (set_proc_fn)
    {
        const ULONG full_mask = kExecutionSpeedMask | kIgnoreTimerResolutionMask;
        PowerThrottlingState proc_state{kPowerThrottlingVersion, full_mask,
                                        eco_mode ? full_mask : 0u};
        if (!set_proc_fn(::GetCurrentProcess(), kPowerThrottlingInfoClass, &proc_state,
                         static_cast<DWORD>(sizeof(proc_state))))
        {
            PowerThrottlingState fallback{kPowerThrottlingVersion, kExecutionSpeedMask,
                                          eco_mode ? kExecutionSpeedMask : 0u};
            (void)set_proc_fn(::GetCurrentProcess(), kPowerThrottlingInfoClass, &fallback,
                              static_cast<DWORD>(sizeof(fallback)));
        }
    }
    if (set_thread_fn)
    {
        PowerThrottlingState thr_state{kPowerThrottlingVersion, kExecutionSpeedMask,
                                       eco_mode ? kExecutionSpeedMask : 0u};
        (void)set_thread_fn(::GetCurrentThread(), kPowerThrottlingInfoClass, &thr_state,
                            static_cast<DWORD>(sizeof(thr_state)));
    }
    (void)::SetPriorityClass(::GetCurrentProcess(),
                             eco_mode ? NORMAL_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS);
    (void)::SetThreadPriority(::GetCurrentThread(),
                              eco_mode ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_ABOVE_NORMAL);
}

// 判断窗口是否属于 Windows Shell / 任务栏飞出面板 / 输入法等半透明或局部系统宿主进程。
bool is_shell_or_tray_host_window(HWND hwnd) noexcept
{
    if (!hwnd)
        return false;
    DWORD pid = 0;
    if (!::GetWindowThreadProcessId(hwnd, &pid) || pid == 0 || pid == ::GetCurrentProcessId())
        return pid == ::GetCurrentProcessId();
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return false;
    wchar_t full_path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    const BOOL ok = ::QueryFullProcessImageNameW(proc, 0, full_path, &len);
    ::CloseHandle(proc);
    if (!ok || len == 0)
        return false;
    const wchar_t* base = full_path;
    for (DWORD i = 0; i < len; ++i)
        if (full_path[i] == L'\\' || full_path[i] == L'/')
            base = full_path + i + 1;
    for (const wchar_t* shell_exe :
         {L"explorer.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
          L"searchhost.exe", L"searchapp.exe", L"textinputhost.exe", L"widgets.exe",
          L"systemsettingsbroker.exe"})
    {
        if (::_wcsicmp(base, shell_exe) == 0)
            return true;
    }
    return false;
}

// 结合 SHQueryUserNotificationState 与前台窗口几何/进程校验，检测真正的独占全屏游戏遮挡，排除任务栏托盘菜单与系统飞出层误判。
bool is_exclusive_fullscreen_game_on_monitor(HMONITOR target_mon, const RECT& mon_rc) noexcept
{
    if (!target_mon)
        return false;
    using PfnQueryNotification = HRESULT(WINAPI*)(int*);
    static const PfnQueryNotification fn = []() noexcept -> PfnQueryNotification
    {
        HMODULE sh32 = ::GetModuleHandleW(L"shell32.dll");
        if (!sh32)
            sh32 = ::LoadLibraryW(L"shell32.dll");
        if (!sh32)
            return nullptr;
        FARPROC raw = ::GetProcAddress(sh32, "SHQueryUserNotificationState");
        PfnQueryNotification resolved = nullptr;
        if (raw)
            std::memcpy(&resolved, &raw, sizeof(resolved));
        return resolved;
    }();
    if (!fn)
        return false;
    constexpr int kQunsRunningD3dFullScreen = 3;
    int state = 0;
    if (FAILED(fn(&state)) || state != kQunsRunningD3dFullScreen)
        return false;
    HWND fg = ::GetForegroundWindow();
    if (!fg || !::IsWindowVisible(fg) || ::IsIconic(fg))
        return false;
    const LONG_PTR ex = ::GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0)
        return false;
    if (::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != target_mon)
        return false;
    RECT rc{};
    if (!::GetWindowRect(fg, &rc))
        return false;
    if (rc.left > mon_rc.left + 2 || rc.top > mon_rc.top + 2 || rc.right < mon_rc.right - 2 ||
        rc.bottom < mon_rc.bottom - 2)
        return false;
    return !is_shell_or_tray_host_window(fg);
}
} // namespace

void request_stop() noexcept
{
    g_stop_requested.store(true, std::memory_order_release);
}

class Host::Impl
{
  public:
    explicit Impl(Options options) : options_(std::move(options)) {}

    ~Impl()
    {
        apply_runtime_qos(true, true);
        uninstall_occlusion_hooks();
        if (active_instance_ == this)
            active_instance_ = nullptr;
        gpu_sampler_.shutdown();
        input_shield_.shutdown();
        if (frame_timer_)
        {
            ::CloseHandle(frame_timer_);
            frame_timer_ = nullptr;
        }
        // 先销毁挂载在 Progman 下的渲染窗口与图形资源，解除与 explorer.exe 的跨进程父子关联，
        // 再安全停止异步托盘线程并销毁控制窗口与图标句柄。
        recreating_window_ = true;
        destroy_graphics_and_windows();
        remove_tray_icon();
        if (control_hwnd_)
        {
            ::DestroyWindow(control_hwnd_);
            control_hwnd_ = nullptr;
        }
        if (custom_tray_icon_)
        {
            ::DestroyIcon(custom_tray_icon_);
            custom_tray_icon_ = nullptr;
        }
        if (instance_mutex_)
        {
            ::ReleaseMutex(instance_mutex_);
            ::CloseHandle(instance_mutex_);
            instance_mutex_ = nullptr;
        }
        if (desktop_attached_ && ::IsWindow(desktop_target_.progman))
        {
            // 退出进程后刷新 Explorer 静态背景，不修改用户系统壁纸配置。
            (void)::InvalidateRect(nullptr, nullptr, TRUE);
            (void)::RedrawWindow(desktop_target_.progman, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
        }
        DebugLogManager::instance().logf("win32", "壁纸宿主析构完成，准备退出进程");
        DebugLogManager::instance().shutdown();
    }

    void run();

  private:
    static Impl* active_instance_;
    static LRESULT CALLBACK wnd_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object,
                                        LONG id_child, DWORD event_thread,
                                        DWORD event_time) noexcept;
    LRESULT handle_message(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept;

    bool acquire_single_instance();
    void apply_saved_panel_preferences();
    void create_control_window();
    void install_occlusion_hooks() noexcept;
    void uninstall_occlusion_hooks() noexcept;
    bool is_output_occluded() const noexcept;
    void select_initial_output();
    void create_window(const DesktopHostTarget* pre_resolved = nullptr);
    void attach_to_desktop(const DesktopHostTarget* pre_resolved = nullptr);
    void create_input_shield();
    void destroy_graphics_and_windows() noexcept;
    void recover_desktop_or_graphics(bool force_full_rebuild) noexcept;
    void initialize_gl();
#if defined(NEKOMOTE_HAS_VULKAN)
    void initialize_vulkan();
#endif
    void initialize_wallpaper();
    void sync_host_choices_to_ui();
    void poll_ui_hardware_requests();
    void sync_debug_logging(std::string_view reason) noexcept;
    void dump_debug_snapshot(const char* stage) noexcept;
    void maybe_log_debug_heartbeat(int effective_fps) noexcept;
    void switch_output(const std::string& output_name);
    void switch_gpu(const std::string& gpu_selector);
    void setup_tray_icon();
    void update_tray_tooltip();
    void remove_tray_icon() noexcept;
    void show_tray_menu();
    void execute_tray_command(UINT cmd);

    void flush_coalesced_pointer();
    void drain_shield_events();
    void forward_gaze_position(POINT pt);
    void update_input_shield(POINT pt);
    void update_mascot_click_through(double local_x, double local_y);
    void handle_interactive_pointer_button(HWND source_hwnd, bool pressed);
    void handle_interactive_wheel(short wheel_delta);
    void update_output_topology();
    void refresh_availability();
    void apply_runtime_qos(bool eco_mode, bool shutting_down = false) noexcept;
    void wake_if_idle() noexcept;
    void tick_frame_if_due();
    void render();
    void capture();

    Options options_;
    OutputInfo output_{};
    std::vector<OutputInfo> cached_outputs_;
    std::vector<nekomote::host_gpu::Device> cached_gpus_;
    DesktopHostTarget desktop_target_{};
    HWND control_hwnd_ = nullptr;
    HWND hwnd_ = nullptr;
    HDC dc_ = nullptr;
    HGLRC gl_context_ = nullptr;
#if defined(NEKOMOTE_HAS_VULKAN)
    DCompVkPresenter vk_presenter_;
#endif
    nekomote_wallpaper* wallpaper_ = nullptr;
    std::unique_ptr<nekomote::host_session::Monitor> session_monitor_;

    HANDLE instance_mutex_ = nullptr;
    HANDLE frame_timer_ = nullptr;
    HWINEVENTHOOK sys_event_hook_ = nullptr;
    HWND minimizing_hwnd_ = nullptr;
    UINT taskbar_created_msg_ = 0;
    HICON custom_tray_icon_ = nullptr;
    TrayIconWorker tray_worker_;
    InputShieldWorker input_shield_;
    GpuLoadSampler gpu_sampler_;
    std::vector<InputShieldEvent> drained_shield_events_;
    bool tray_added_ = false;
    bool desktop_attached_ = false;
    bool recreating_window_ = false;
    bool need_desktop_reattach_ = false;
    bool closed_ = false;
    bool output_present_ = false;
    bool session_unavailable_ = false;
    bool output_occluded_ = false;
    bool occlusion_dirty_ = true;
    bool drag_pointer_dirty_ = false;
    bool modal_menu_open_ = false;
    bool host_unavailable_ = false;
    bool high_res_timer_active_ = false;
    bool idle_wait_ = false;
    bool pointer_inside_ = false;
    bool interactive_button_held_ = false;
    bool mascot_transparent_input_ = false;
    bool force_vk_layer_refresh_ = true;
    std::atomic<bool> external_movesize_active_{false};
    std::atomic<HWND> external_movesize_hwnd_{nullptr};
    std::atomic<uint64_t> external_movesize_start_ms_{0};
    int last_character_index_ = -1;
    int last_bg_index_ = -2;
    POINT last_polled_cursor_{-32000, -32000};
    Clock::time_point last_cursor_move_tp_{};
    double adaptive_fps_ = 0.0;
    double ema_work_ms_ = 0.0;
    bool debug_log_active_ = false;
    struct DebugFrameStats
    {
        uint64_t ticks = 0;
        uint64_t bg_dirty = 0;
        uint64_t char_dirty = 0;
        uint64_t char_offset_only = 0;
        uint64_t gear2_frames = 0;
        std::array<uint64_t, 3> ui_dirty{};
        uint64_t ui_offset_only = 0;
        uint64_t skipped = 0;
    } debug_stats_{};
    Clock::time_point last_debug_heartbeat_{};

    int width_ = 0;
    int height_ = 0;
    uint64_t rendered_frames_ = 0;
    Clock::time_point last_frame_{};
    Clock::time_point next_frame_{};
    Clock::time_point next_output_retry_{};
    Clock::time_point next_recovery_attempt_{};
    Clock::time_point next_occlusion_poll_{};
    Clock::time_point next_occlusion_debounce_{};
    Clock::time_point next_zorder_check_{};
    Clock::time_point next_idle_pointer_poll_{};
};

Host::Impl* Host::Impl::active_instance_ = nullptr;

LRESULT CALLBACK Host::Impl::wnd_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept
{
    if (msg == WM_NCCREATE)
    {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self)
        return self->handle_message(window, msg, wp, lp);
    return ::DefWindowProcW(window, msg, wp, lp);
}

LRESULT Host::Impl::handle_message(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept
{
    if (options_.mode == HostMode::mascot && window == hwnd_)
    {
        switch (msg)
        {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_SETCURSOR:
                ::SetCursor(
                    ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(32512))));
                return TRUE;
            case WM_LBUTTONDOWN:
                try
                {
                    handle_interactive_pointer_button(window, true);
                }
                catch (...)
                {
                }
                return 0;
            case WM_MOUSEMOVE:
                if (interactive_button_held_)
                {
                    // 拖拽控件或角色时仅标记指针脏状态并保持原定帧率节奏，避免高频 WM_MOUSEMOVE 击穿帧率限制拉高占用造成卡顿。
                    drag_pointer_dirty_ = true;
                    wake_if_idle();
                }
                return 0;
            case WM_LBUTTONUP:
                try
                {
                    handle_interactive_pointer_button(window, false);
                }
                catch (...)
                {
                }
                return 0;
            case WM_CAPTURECHANGED:
                if (interactive_button_held_ && reinterpret_cast<HWND>(lp) != window)
                {
                    interactive_button_held_ = false;
                    const bool had_drag_move = drag_pointer_dirty_;
                    drag_pointer_dirty_ = false;
                    try
                    {
                        POINT pt{};
                        const bool has_pt = ::GetCursorPos(&pt) != FALSE;
                        if (had_drag_move && has_pt)
                            forward_gaze_position(pt);
                        if (wallpaper_)
                        {
                            (void)nekomote_wallpaper_mouse_button(wallpaper_, 0,
                                                                  NEKOMOTE_MOUSE_RELEASE,
                                                                  timestamp_ms());
                        }
                        if (has_pt)
                            update_input_shield(pt);
                    }
                    catch (...)
                    {
                    }
                }
                return 0;
            case WM_MOUSEWHEEL:
                try
                {
                    const auto delta = static_cast<short>((wp >> 16U) & 0xffffU);
                    handle_interactive_wheel(delta);
                }
                catch (...)
                {
                }
                return 0;
            default:
                break;
        }
    }

    if (options_.mode == HostMode::wallpaper && window == hwnd_)
    {
        switch (msg)
        {
            case WM_NCHITTEST:
                return HTTRANSPARENT;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_ERASEBKGND:
                return 1;
            default:
                break;
        }
    }

    if (taskbar_created_msg_ != 0 && msg == taskbar_created_msg_ && window == control_hwnd_)
    {
        // Explorer 重启后通过后台托盘线程无阻塞重新注册图标，并在主循环安全重建桌面挂载。
        if (tray_added_)
            tray_worker_.request_readd();
        need_desktop_reattach_ = true;
        next_frame_ = Clock::now();
        return 0;
    }

    switch (msg)
    {
        case WM_CLOSE:
            if (!recreating_window_ && window == control_hwnd_)
                closed_ = true;
            return 0;
        case WM_DESTROY:
            if (!recreating_window_ && window == control_hwnd_)
                closed_ = true;
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wp != FALSE)
                closed_ = true;
            return 0;
        case kOpenPanelMessage:
            try
            {
                if (wallpaper_ && !nekomote_wallpaper_ui_open(wallpaper_))
                    execute_tray_command(kCmdTogglePanel);
            }
            catch (...)
            {
            }
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            try
            {
                update_output_topology();
                sync_host_choices_to_ui();
            }
            catch (...)
            {
            }
            return 0;
        case WM_TIMER:
            if (wp == kModalRenderTimerId && modal_menu_open_ && !recreating_window_ && !closed_)
            {
                try
                {
                    refresh_availability();
                    tick_frame_if_due();
                }
                catch (...)
                {
                }
                return 0;
            }
            break;
        case kTrayCallbackMessage:
        {
            const UINT event = LOWORD(lp);
            if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU)
            {
                show_tray_menu();
                return 0;
            }
            if (event == WM_LBUTTONUP)
            {
                execute_tray_command(kCmdTogglePanel);
                return 0;
            }
            break;
        }
        default:
            break;
    }
    return ::DefWindowProcW(window, msg, wp, lp);
}

bool Host::Impl::acquire_single_instance()
{
    if (options_.list_outputs || options_.frames != 0 || !options_.capture.empty())
        return true;
    instance_mutex_ = ::CreateMutexW(nullptr, FALSE, kSingleInstanceMutex);
    if (!instance_mutex_)
        return true;
    if (::GetLastError() == ERROR_ALREADY_EXISTS)
    {
        ::CloseHandle(instance_mutex_);
        instance_mutex_ = nullptr;
        if (HWND existing = ::FindWindowW(kControlWindowClass, L"NekoDesktopControl"))
            (void)::PostMessageW(existing, kOpenPanelMessage, 0, 0);
        std::fputs("[win32] another NekoDesktop wallpaper instance is already running; "
                   "activating its control panel\n",
                   stderr);
        return false;
    }
    return true;
}

void Host::Impl::apply_saved_panel_preferences()
{
    if (options_.list_outputs || options_.frames != 0 || options_.assets.empty())
        return;
    const std::string state_str = options_.state.string();
    const char* state_cstr = state_str.empty() ? nullptr : state_str.c_str();
    if (nekomote_read_panel_debug_log(state_cstr) != 0)
    {
        const auto log_dir = DebugLogManager::resolve_default_log_dir(
            options_.state.empty() ? std::filesystem::path{} : options_.state.parent_path());
        if (DebugLogManager::instance().set_enabled(true, log_dir, "启动配置已开启"))
        {
            debug_log_active_ = true;
            last_debug_heartbeat_ = Clock::now();
            debug_stats_ = {};
            DebugLogManager::instance().logf(
                "startup", "NekoDesktop version=%s pid=%lu mode=%s backend=%s assets=%s state=%s",
                nekomote_version(), static_cast<unsigned long>(::GetCurrentProcessId()),
                options_.mode == HostMode::mascot ? "mascot" : "wallpaper",
                options_.backend == Backend::vulkan ? "vulkan" : "opengl",
                options_.assets.c_str(), state_str.empty() ? "<default>" : state_str.c_str());
        }
    }

    char pref_out[256]{};
    char pref_gpu[64]{};
    if (nekomote_read_panel_host_preferences(state_cstr, pref_out, sizeof(pref_out), pref_gpu,
                                             sizeof(pref_gpu)) != NEKOMOTE_OK)
        return;

    if (!options_.output_explicit && pref_out[0] != '\0')
    {
        const auto outs = query_outputs();
        if (std::any_of(outs.begin(), outs.end(),
                        [&](const OutputInfo& item) { return item.name == pref_out; }))
            options_.output = pref_out;
    }
    if (!options_.gpu_explicit && pref_gpu[0] != '\0')
    {
        try
        {
            const auto normalized = nekomote::host_gpu::normalize_selector(pref_gpu);
            const auto gpus = nekomote::host_gpu::discover();
            if (std::any_of(gpus.begin(), gpus.end(),
                            [&](const nekomote::host_gpu::Device& d)
                            { return d.selector == normalized; }))
                options_.gpu = normalized;
        }
        catch (...)
        {
        }
    }
}

void Host::Impl::create_control_window()
{
    taskbar_created_msg_ = ::RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Impl::wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.hIcon = ::LoadIconW(wc.hInstance, reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(101)));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = kControlWindowClass;
    (void)::RegisterClassExW(&wc);

    control_hwnd_ = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kControlWindowClass,
                                      L"NekoDesktopControl", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                      wc.hInstance, this);
    if (!control_hwnd_)
        throw std::runtime_error("cannot create Win32 control window");
}

void CALLBACK Host::Impl::win_event_proc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG, LONG, DWORD,
                                         DWORD) noexcept
{
    Impl* self = active_instance_;
    if (!self)
        return;

    if (event == EVENT_SYSTEM_MOVESIZESTART)
    {
        // 外部桌面窗口进入拖动/缩放模态循环：立即收起拦截窗并降低壁纸后台帧率抢占，把核显合成带宽让给窗口拖动。
        self->external_movesize_hwnd_.store(hwnd, std::memory_order_relaxed);
        self->external_movesize_start_ms_.store(timestamp_ms(), std::memory_order_relaxed);
        self->external_movesize_active_.store(true, std::memory_order_relaxed);
        if (self->options_.mode == HostMode::wallpaper)
            self->input_shield_.hide();
        DebugLogManager::instance().logf("win32", "外部窗口开始拖动/缩放 hwnd=%p",
                                         static_cast<void*>(hwnd));
        return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND)
    {
        self->external_movesize_active_.store(false, std::memory_order_relaxed);
        self->external_movesize_hwnd_.store(nullptr, std::memory_order_relaxed);
        if (self->options_.mode == HostMode::wallpaper)
        {
            self->occlusion_dirty_ = true;
            self->input_shield_.request_cover_rescan();
        }
        DebugLogManager::instance().logf("win32", "外部窗口结束拖动/缩放 hwnd=%p",
                                         static_cast<void*>(hwnd));
        return;
    }

    if (self->options_.mode != HostMode::wallpaper)
        return;

    if (event == EVENT_SYSTEM_MINIMIZESTART)
    {
        // 最小化动画起始瞬间即忽略该遮挡窗口，实现零延迟立刻恢复桌面渲染。
        self->minimizing_hwnd_ = hwnd;
        self->occlusion_dirty_ = true;
        self->input_shield_.request_cover_rescan();
        return;
    }
    if (event == EVENT_SYSTEM_MINIMIZEEND)
    {
        if (self->minimizing_hwnd_ == hwnd)
            self->minimizing_hwnd_ = nullptr;
        self->occlusion_dirty_ = true;
        self->input_shield_.request_cover_rescan();
        return;
    }
    if (event == EVENT_SYSTEM_FOREGROUND)
    {
        if (((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) &&
            ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) == 0))
        {
            self->external_movesize_active_.store(false, std::memory_order_relaxed);
        }
        self->occlusion_dirty_ = true;
        self->input_shield_.request_cover_rescan();
    }
}

void Host::Impl::install_occlusion_hooks() noexcept
{
    if (options_.frames != 0 || !options_.capture.empty())
        return;
    // 仅挂接极低频系统级焦点/窗口拖动起止/最小化事件；严禁挂接 EVENT_OBJECT_LOCATIONCHANGE 等对象级全局钩子，
    // 否则每次硬件鼠标移动 (OBJID_CURSOR) 都会触发上千次 win32k 内核跨进程回调与 DWM 抢占造成独显与音频卡顿。
    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    sys_event_hook_ = ::SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                        &Impl::win_event_proc, 0, 0, flags);
}

void Host::Impl::uninstall_occlusion_hooks() noexcept
{
    if (sys_event_hook_)
    {
        (void)::UnhookWinEvent(sys_event_hook_);
        sys_event_hook_ = nullptr;
    }
}

bool Host::Impl::is_output_occluded() const noexcept
{
    if (options_.mode != HostMode::wallpaper || options_.frames != 0 || !options_.capture.empty() ||
        !output_present_ || width_ <= 0 || height_ <= 0)
        return false;

    const RECT mon_query{output_.x, output_.y, output_.x + width_, output_.y + height_};
    const HMONITOR mon = ::MonitorFromRect(&mon_query, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !::GetMonitorInfoW(mon, &mi))
        return false;

    const HWND desktop_root =
        desktop_target_.def_view ? ::GetAncestor(desktop_target_.def_view, GA_ROOT) : nullptr;

    for (HWND w = ::GetTopWindow(nullptr); w != nullptr; w = ::GetWindow(w, GW_HWNDNEXT))
    {
        // 遍历到达桌面宿主层（含 Win+D 临时抬升的 SHELLDLL_DefView 容器）即停止，其下方的窗口不可能遮挡壁纸。
        if (w == desktop_target_.progman || w == desktop_target_.parent_hwnd ||
            (desktop_root && w == desktop_root))
            break;
        const HWND shield_hwnd = input_shield_.hwnd();
        if (w == hwnd_ || (shield_hwnd && w == shield_hwnd) || w == control_hwnd_ ||
            w == minimizing_hwnd_)
            continue;
        if (!::IsWindowVisible(w) || ::IsIconic(w))
            continue;

        wchar_t cls[64]{};
        if (::GetClassNameW(w, cls, 64) > 0)
        {
            if (std::wcscmp(cls, L"WorkerW") == 0 &&
                ::FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr)
                break;
            if (std::wcscmp(cls, L"Progman") == 0 || std::wcscmp(cls, L"WorkerW") == 0 ||
                std::wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
                std::wcscmp(cls, L"Shell_TrayWnd") == 0 ||
                std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                std::wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
                std::wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
                std::wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
                std::wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
                std::wcscmp(cls, L"PopupHost") == 0 ||
                std::wcscmp(cls, L"ControlCenterWindow") == 0 ||
                std::wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
                std::wcscmp(cls, L"ForegroundStaging") == 0 ||
                std::wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
                std::wcscmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0 ||
                std::wcscmp(cls, L"#32768") == 0)
                continue;
        }

        const bool zoomed = (::IsZoomed(w) != FALSE);
        const LONG_PTR ex = ::GetWindowLongPtrW(w, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) != 0 || (ex & WS_EX_NOACTIVATE) != 0 ||
            (!zoomed && (ex & WS_EX_TOOLWINDOW) != 0))
            continue;
        if ((ex & WS_EX_LAYERED) != 0)
        {
            COLORREF key = 0;
            BYTE alpha = 255;
            DWORD flags = 0;
            if (!::GetLayeredWindowAttributes(w, &key, &alpha, &flags))
                continue;
            if ((flags & LWA_COLORKEY) != 0 || ((flags & LWA_ALPHA) != 0 && alpha < 250))
                continue;
        }

        DWORD cloaked = 0;
        if (SUCCEEDED(::DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0)
            continue;

        RECT rgn_box{};
        const int rgn_type = ::GetWindowRgnBox(w, &rgn_box);
        if (rgn_type == COMPLEXREGION ||
            (rgn_type == SIMPLEREGION &&
             ((rgn_box.right - rgn_box.left) < (mi.rcWork.right - mi.rcWork.left) - 8 ||
              (rgn_box.bottom - rgn_box.top) < (mi.rcWork.bottom - mi.rcWork.top) - 8)))
            continue;

        RECT bounds{};
        if (FAILED(::DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds,
                                           sizeof(bounds))) &&
            !::GetWindowRect(w, &bounds))
            continue;

        const bool covers_fullscreen =
            bounds.left <= mi.rcMonitor.left + 2 && bounds.top <= mi.rcMonitor.top + 2 &&
            bounds.right >= mi.rcMonitor.right - 2 && bounds.bottom >= mi.rcMonitor.bottom - 2;
        const bool covers_maximized_work =
            zoomed && bounds.left <= mi.rcWork.left + 2 &&
            bounds.top <= mi.rcWork.top + 2 && bounds.right >= mi.rcWork.right - 2 &&
            bounds.bottom >= mi.rcWork.bottom - 2;
        if (covers_maximized_work)
            return true;
        if (covers_fullscreen)
        {
            if (is_shell_or_tray_host_window(w))
                continue;
            return true;
        }
    }
    return is_exclusive_fullscreen_game_on_monitor(mon, mi.rcMonitor);
}

void Host::Impl::select_initial_output()
{
    const auto available = query_outputs();
    if (options_.list_outputs)
    {
        for (const auto& out : available)
        {
            std::cout << out.name << "  " << out.width << "x" << out.height << "  at (" << out.x
                      << ", " << out.y << ")" << (out.primary ? "  [primary]" : "") << '\n';
        }
        return;
    }
    if (available.empty())
        throw std::runtime_error("no active Win32 display outputs detected");

    if (!options_.output.empty())
    {
        const auto it = std::find_if(available.begin(), available.end(),
                                     [&](const OutputInfo& item)
                                     { return item.name == options_.output; });
        if (it == available.end())
            throw std::runtime_error("requested Win32 output not found: " + options_.output);
        output_ = *it;
    }
    else
    {
        const auto primary = std::find_if(available.begin(), available.end(),
                                          [](const OutputInfo& item) { return item.primary; });
        output_ = primary != available.end() ? *primary : available.front();
    }
    width_ = output_.width;
    height_ = output_.height;
    output_present_ = true;
    std::fprintf(stderr, "[win32] output=%s geometry=%dx%d+%d+%d\n", output_.name.c_str(), width_,
                 height_, output_.x, output_.y);
}

void Host::Impl::create_window(const DesktopHostTarget* pre_resolved)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = &Impl::wnd_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kRenderWindowClass;
    (void)::RegisterClassExW(&wc);

    const bool offscreen_diag = !options_.capture.empty() || options_.frames != 0;
    const bool use_dcomp_vk = (options_.backend == Backend::vulkan);
    DWORD style = WS_POPUP;
    DWORD ex_style = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;

    if (!offscreen_diag)
    {
        if (use_dcomp_vk)
        {
            // Vulkan + DirectComposition 路径：使用 WS_EX_NOREDIRECTIONBITMAP 零 GDI 重定向表面，
            // 壁纸层同时携带 WS_EX_TRANSPARENT 让内核 SpeedHitTest 直接透传，杜绝 1000Hz 鼠标跨进程 WM_NCHITTEST 与精灵锁争用。
            if (options_.mode == HostMode::mascot)
                ex_style |= WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP;
            else
                ex_style |= WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY;
        }
        else
        {
            if (options_.mode == HostMode::mascot)
                ex_style |= WS_EX_TOPMOST | WS_EX_LAYERED;
            else
                ex_style |= WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY;
        }
    }
    else if (use_dcomp_vk)
    {
        ex_style |= WS_EX_NOREDIRECTIONBITMAP;
    }

    hwnd_ = ::CreateWindowExW(ex_style, kRenderWindowClass, L"NekoDesktop", style, output_.x,
                              output_.y, width_, height_, nullptr, nullptr, wc.hInstance, this);
    if (!hwnd_)
        throw std::runtime_error("cannot create Win32 render window");

    try
    {
        if (!offscreen_diag)
        {
            if (!use_dcomp_vk)
                (void)::SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);

            if (options_.mode == HostMode::wallpaper)
            {
                attach_to_desktop(pre_resolved);
                create_input_shield();
            }
            else
            {
                if (!use_dcomp_vk)
                {
                    MARGINS margins{-1, -1, -1, -1};
                    (void)::DwmExtendFrameIntoClientArea(hwnd_, &margins);
                }
                ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            }
        }
    }
    catch (...)
    {
        input_shield_.hide();
        if (hwnd_ && ::IsWindow(hwnd_))
            ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        desktop_attached_ = false;
        throw;
    }
}

void Host::Impl::attach_to_desktop(const DesktopHostTarget* pre_resolved)
{
    desktop_target_ = pre_resolved ? *pre_resolved : resolve_desktop_target();

    POINT pt{output_.x, output_.y};
    (void)::ScreenToClient(desktop_target_.parent_hwnd, &pt);

    (void)::SetParent(hwnd_, desktop_target_.parent_hwnd);
    // SetParent 跨进程挂载子窗口时，Windows 内核会隐式调用 AttachThreadInput 将渲染线程与
    // explorer.exe 桌面线程的输入队列耦合；挂载后立即显式解绑，避免任一侧繁忙连带冻结桌面输入队列。
    const DWORD parent_tid = ::GetWindowThreadProcessId(desktop_target_.parent_hwnd, nullptr);
    const DWORD self_tid = ::GetCurrentThreadId();
    if (parent_tid != 0 && parent_tid != self_tid)
        (void)::AttachThreadInput(self_tid, parent_tid, FALSE);

    LONG_PTR style = ::GetWindowLongPtrW(hwnd_, GWL_STYLE);
    style = (style & ~static_cast<LONG_PTR>(WS_POPUP)) |
            static_cast<LONG_PTR>(WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS |
                                  WS_CLIPCHILDREN);
    (void)::SetWindowLongPtrW(hwnd_, GWL_STYLE, style);

    (void)::SetWindowPos(hwnd_, desktop_target_.insert_after, static_cast<int>(pt.x),
                         static_cast<int>(pt.y), width_, height_,
                         SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOSENDCHANGING);
    desktop_attached_ = true;
    std::fprintf(stderr, "[win32] attached to %s desktop layer (client=%ld,%ld size=%dx%d)\n",
                 desktop_target_.layered_progman ? "Win11-24H2+ Progman" : "WorkerW", pt.x, pt.y,
                 width_, height_);
}

void Host::Impl::create_input_shield()
{
    if (options_.input != InputMode::interactive || options_.frames != 0 ||
        !options_.capture.empty() || !desktop_target_.progman)
        return;

    HWND desktop_anchor =
        desktop_target_.def_view ? ::GetAncestor(desktop_target_.def_view, GA_ROOT) : nullptr;
    if (!desktop_anchor)
        desktop_anchor = desktop_target_.progman;

    input_shield_.start(POINT{output_.x, output_.y}, desktop_anchor, desktop_target_.progman, hwnd_,
                        control_hwnd_, frame_timer_);
}

void Host::Impl::destroy_graphics_and_windows() noexcept
{
    interactive_button_held_ = false;
    input_shield_.hide();
#if defined(NEKOMOTE_HAS_VULKAN)
    if (vk_presenter_.device())
        vkDeviceWaitIdle(vk_presenter_.device());
#endif
    if (wallpaper_)
    {
        nekomote_wallpaper_destroy(wallpaper_);
        wallpaper_ = nullptr;
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    vk_presenter_.destroy();
#endif
    if (gl_context_)
    {
        ::wglMakeCurrent(nullptr, nullptr);
        ::wglDeleteContext(gl_context_);
        gl_context_ = nullptr;
    }
    if (dc_ && hwnd_)
    {
        ::ReleaseDC(hwnd_, dc_);
        dc_ = nullptr;
    }
    if (hwnd_)
    {
        if (::IsWindow(hwnd_))
            ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void Host::Impl::recover_desktop_or_graphics(bool force_full_rebuild) noexcept
{
    if (options_.frames != 0 || !options_.capture.empty())
        return;
    const auto now = Clock::now();
    if (now < next_recovery_attempt_)
        return;
    next_recovery_attempt_ = now + std::chrono::milliseconds(500);

    struct RecreatingGuard
    {
        bool& flag;
        ~RecreatingGuard()
        {
            flag = false;
        }
    } guard{recreating_window_};
    recreating_window_ = true;
    interactive_button_held_ = false;
    input_shield_.hide();
    pointer_inside_ = false;

    DesktopHostTarget probed_target{};
    const DesktopHostTarget* pre_resolved = nullptr;
    if (options_.mode == HostMode::wallpaper)
    {
        if (!try_resolve_desktop_target(probed_target))
        {
            // Explorer 正在重启或桌面壳层尚未完成创建 SHELLDLL_DefView：保留现有 Vulkan 设备与角色实例，
            // 500ms 后无阻塞重试，避免在桌面未就绪时误销毁上下文或阻塞消息泵。
            input_shield_.hide();
            need_desktop_reattach_ = true;
            return;
        }
        pre_resolved = &probed_target;
    }

#if defined(NEKOMOTE_HAS_VULKAN)
    // 优先无损重新挂载 DirectComposition 目标窗口（例如 Explorer 重启时无需重载模型与纹理）。
    if (!force_full_rebuild && options_.backend == Backend::vulkan && vk_presenter_.device() &&
        wallpaper_)
    {
        try
        {
            input_shield_.hide();
            if (hwnd_ && ::IsWindow(hwnd_))
                ::DestroyWindow(hwnd_);
            hwnd_ = nullptr;

            create_window(pre_resolved);
            if (vk_presenter_.replace_window(hwnd_))
            {
                if (width_ > 0 && height_ > 0)
                    (void)nekomote_wallpaper_set_output_size(wallpaper_, width_, height_);
                need_desktop_reattach_ = false;
                idle_wait_ = false;
                occlusion_dirty_ = true;
                force_vk_layer_refresh_ = true;
                last_frame_ = next_frame_ = Clock::now();
                std::fputs(
                    "[win32] recovered desktop window and DirectComposition visual seamlessly\n",
                    stderr);
                return;
            }
        }
        catch (const std::exception& err)
        {
            std::fprintf(stderr, "[win32] window-only recovery failed (%s); rebuilding device\n",
                         err.what());
        }
    }
#else
    (void)force_full_rebuild;
#endif

    int ui_open = 0;
    int ui_drawer = -1;
    float ui_scroll = 0.0f;
    int was_paused = 0;
    if (wallpaper_)
    {
        nekomote_wallpaper_get_ui_view(wallpaper_, &ui_open, &ui_drawer, &ui_scroll);
        was_paused = nekomote_wallpaper_paused(wallpaper_);
    }

    try
    {
        destroy_graphics_and_windows();
        options_.ui_open = (ui_open != 0);
        create_window(pre_resolved);
        initialize_wallpaper();
        if (wallpaper_)
        {
            nekomote_wallpaper_set_ui_view(wallpaper_, ui_open, ui_drawer, ui_scroll);
            if (was_paused)
                (void)nekomote_wallpaper_set_paused(wallpaper_, 1);
        }
        sync_host_choices_to_ui();
        update_tray_tooltip();
        need_desktop_reattach_ = false;
        occlusion_dirty_ = true;
        last_frame_ = next_frame_ = Clock::now();
        std::fputs("[win32] rebuilt desktop window and graphics context\n", stderr);
    }
    catch (const std::exception& err)
    {
        std::fprintf(stderr, "[win32] graphics/desktop recovery deferred: %s\n", err.what());
        need_desktop_reattach_ = true;
        next_recovery_attempt_ = Clock::now() + std::chrono::seconds(2);
    }
}

void Host::Impl::initialize_gl()
{
    dc_ = ::GetDC(hwnd_);
    if (!dc_)
        throw std::runtime_error("cannot acquire HDC for OpenGL window");

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    const int pf = ::ChoosePixelFormat(dc_, &pfd);
    if (pf == 0 || !::SetPixelFormat(dc_, pf, &pfd))
        throw std::runtime_error("cannot configure Win32 OpenGL pixel format");

    HGLRC legacy = ::wglCreateContext(dc_);
    if (!legacy || !::wglMakeCurrent(dc_, legacy))
        throw std::runtime_error("cannot create bootstrap WGL context");

    auto create_attribs = reinterpret_cast<PfnWglCreateContextAttribsARB>(
        reinterpret_cast<void*>(::wglGetProcAddress("wglCreateContextAttribsARB")));
    if (!create_attribs)
    {
        ::wglMakeCurrent(nullptr, nullptr);
        ::wglDeleteContext(legacy);
        throw std::runtime_error("WGL_ARB_create_context is unavailable");
    }

    const int attribs[] = {
        kWglContextMajorVersionArb, 3,
        kWglContextMinorVersionArb, 3,
        kWglContextProfileMaskArb, kWglContextCoreProfileBitArb,
        0};
    gl_context_ = create_attribs(dc_, nullptr, attribs);
    ::wglMakeCurrent(nullptr, nullptr);
    ::wglDeleteContext(legacy);
    if (!gl_context_ || !::wglMakeCurrent(dc_, gl_context_))
        throw std::runtime_error("cannot create OpenGL 3.3 core WGL context");

    nekomote::host_gpu::verify_opengl(options_.gpu, load_gl);
}

#if defined(NEKOMOTE_HAS_VULKAN)
void Host::Impl::initialize_vulkan()
{
    const HWND present_hwnd = options_.capture.empty() ? hwnd_ : nullptr;
    vk_presenter_.init(present_hwnd, options_.gpu, options_.mode == HostMode::mascot);
}
#endif

void Host::Impl::initialize_wallpaper()
{
    if (options_.backend == Backend::vulkan)
    {
#if defined(NEKOMOTE_HAS_VULKAN)
        initialize_vulkan();
        nekomote_vk_device_context ctx{};
        ctx.instance = vk_presenter_.instance();
        ctx.physical_device = vk_presenter_.physical_device();
        ctx.device = vk_presenter_.device();
        ctx.graphics_queue = vk_presenter_.graphics_queue();
        ctx.graphics_queue_family = vk_presenter_.graphics_family();
        ctx.color_format = static_cast<int32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        wallpaper_ = nekomote_wallpaper_create_vk(ctx);
#else
        throw std::runtime_error("Vulkan backend is not enabled in this build");
#endif
    }
    else
    {
        initialize_gl();
        wallpaper_ = nekomote_wallpaper_create(load_gl);
    }

    if (!wallpaper_)
    {
        const char* detail = nekomote_error_message();
        throw std::runtime_error(std::string("cannot create wallpaper instance: ") +
                                 (detail ? detail : "unknown error"));
    }

    if (!options_.state.empty())
    {
        const auto state_str = options_.state.string();
        check(nekomote_wallpaper_set_config_path(wallpaper_, state_str.c_str()),
              "set wallpaper panel state path");
    }
    if (options_.no_save)
        check(nekomote_wallpaper_set_no_save(wallpaper_, 1), "set no-save");
    check(nekomote_wallpaper_set_seed(wallpaper_, options_.frames != 0 ? 1U : 0U),
          "set session seed");
    if (options_.mode == HostMode::mascot)
        check(nekomote_wallpaper_set_transparent_background(wallpaper_, 1),
              "enable mascot transparent backdrop");
    check(nekomote_wallpaper_set_output_size(wallpaper_, width_, height_),
          "set initial output size");

    if (!options_.assets.empty())
    {
        if (options_.frames == 0)
        {
            // 正式运行模式下严格校验外置 assets 声明的资源版本号必须与当前主程序前两段版本（v<主>.<次>.x）一致，防止错配旧版或异版资源包。
            const std::filesystem::path names_file =
                std::filesystem::path(utf8_to_wide(options_.assets)) / L"names.json";
            std::ifstream nf(names_file, std::ios::binary);
            std::string raw_names;
            if (nf)
            {
                raw_names.assign((std::istreambuf_iterator<char>(nf)),
                                 std::istreambuf_iterator<char>());
            }
            const std::string eng_ver = nekomote_version();
            std::string stripped = eng_ver;
            if (!stripped.empty() && (stripped[0] == 'v' || stripped[0] == 'V'))
                stripped.erase(0, 1);
            std::string expected_assets_ver = "v" + stripped;
            const auto d1 = stripped.find('.');
            if (d1 != std::string::npos)
            {
                const auto d2 = stripped.find('.', d1 + 1);
                if (d2 != std::string::npos)
                    expected_assets_ver = "v" + stripped.substr(0, d2) + ".x";
            }
            const std::string disp_eng =
                (!eng_ver.empty() && (eng_ver[0] == 'v' || eng_ver[0] == 'V'))
                    ? eng_ver
                    : ("v" + eng_ver);
            const std::string ver_needle = "\"assets_version\"";
            if (raw_names.find(ver_needle) == std::string::npos)
            {
                throw std::runtime_error(
                    std::string("检测到未标记版本号的旧版 assets 资源目录，当前程序版本为 ") +
                    disp_eng + "，请使用兼容的 " + expected_assets_ver + " 版本 assets 资源包！");
            }
        }
        check(nekomote_wallpaper_set_assets_dir(wallpaper_, options_.assets.c_str()),
              "scan assets directory");
        check(nekomote_wallpaper_set_exit_enabled(wallpaper_, 1), "enable UI exit action");
        if (options_.muted)
            check(nekomote_wallpaper_set_muted(wallpaper_, 1), "set startup mute");
        if (options_.ui_open)
            check(nekomote_wallpaper_set_ui_open(wallpaper_, 1), "open control panel");
        check(nekomote_wallpaper_load_initial(wallpaper_), "load initial character");
        if (options_.mode == HostMode::mascot)
            check(nekomote_wallpaper_clear_background(wallpaper_), "clear mascot background");
        if (options_.frames == 0)
            sync_host_choices_to_ui();
    }
    else
    {
        if (options_.muted)
            check(nekomote_wallpaper_set_muted(wallpaper_, 1), "set startup mute");
        check(nekomote_wallpaper_load_model(
                  wallpaper_, options_.model.c_str(),
                  options_.session.empty() ? "" : options_.session.c_str()),
              "load diagnostic model");
    }
    if (options_.frames == 0 && options_.capture.empty())
    {
        sync_debug_logging("初始化同步");
        if (debug_log_active_)
            dump_debug_snapshot("初始化完成");
    }
}

void Host::Impl::sync_host_choices_to_ui()
{
    if (!wallpaper_ || options_.assets.empty() || options_.frames != 0)
        return;

    cached_outputs_ = query_outputs();
    std::vector<std::string> out_labels;
    out_labels.reserve(cached_outputs_.size());
    std::vector<nekomote_host_choice> out_choices;
    out_choices.reserve(cached_outputs_.size());
    for (const auto& out : cached_outputs_)
    {
        out_labels.push_back(format_output_label(out));
        out_choices.push_back(
            {out.name.c_str(), out_labels.back().c_str(), out.primary ? "@primary" : ""});
    }
    check(nekomote_wallpaper_set_host_outputs(wallpaper_, out_choices.data(), out_choices.size(),
                                              output_.name.c_str()),
          "sync Win32 outputs to UI");

    if (options_.backend == Backend::vulkan)
    {
        cached_gpus_ = nekomote::host_gpu::discover();
        std::vector<std::string> gpu_labels;
        gpu_labels.reserve(cached_gpus_.size());
        std::vector<nekomote_host_choice> gpu_choices;
        gpu_choices.reserve(cached_gpus_.size());
        for (const auto& gpu : cached_gpus_)
        {
            gpu_labels.push_back(format_gpu_label(gpu));
            gpu_choices.push_back({gpu.selector.c_str(), gpu_labels.back().c_str(), ""});
        }
        check(nekomote_wallpaper_set_host_gpus(wallpaper_, gpu_choices.data(), gpu_choices.size(),
                                               1, options_.gpu.c_str()),
              "sync Win32 GPUs to UI");
    }
}

void Host::Impl::switch_output(const std::string& output_name)
{
    const auto available = query_outputs();
    const auto it = std::find_if(available.begin(), available.end(),
                                 [&](const OutputInfo& item) { return item.name == output_name; });
    if (it == available.end())
        return;

#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan && vk_presenter_.device())
        (void)vk_presenter_.wait_ready();
#endif
    options_.output = it->name;
    output_ = *it;
    output_present_ = true;
    width_ = output_.width;
    height_ = output_.height;

    if (desktop_attached_ && desktop_target_.parent_hwnd && hwnd_)
    {
        POINT pt{output_.x, output_.y};
        (void)::ScreenToClient(desktop_target_.parent_hwnd, &pt);
        (void)::SetWindowPos(hwnd_, desktop_target_.insert_after, static_cast<int>(pt.x),
                             static_cast<int>(pt.y), width_, height_,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW);
        input_shield_.hide();
        if (desktop_target_.progman)
            (void)::RedrawWindow(desktop_target_.progman, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
    else if (hwnd_ && options_.frames == 0 && options_.capture.empty())
    {
        (void)::SetWindowPos(hwnd_, nullptr, output_.x, output_.y, width_, height_,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    if (wallpaper_ && width_ > 0 && height_ > 0)
        check(nekomote_wallpaper_set_output_size(wallpaper_, width_, height_),
              "switch Win32 display output");
    sync_host_choices_to_ui();
    occlusion_dirty_ = true;
    force_vk_layer_refresh_ = true;
    adaptive_fps_ = 0.0;
    ema_work_ms_ = 0.0;
    refresh_availability();
    next_frame_ = Clock::now();
    std::fprintf(stderr, "[win32] switched output=%s geometry=%dx%d+%d+%d\n", output_.name.c_str(),
                 width_, height_, output_.x, output_.y);
}

void Host::Impl::switch_gpu(const std::string& gpu_selector)
{
    if (options_.backend != Backend::vulkan || gpu_selector == options_.gpu)
        return;

    int ui_open = 0;
    int ui_drawer = -1;
    float ui_scroll = 0.0f;
    int was_paused = 0;
    if (wallpaper_)
    {
        nekomote_wallpaper_get_ui_view(wallpaper_, &ui_open, &ui_drawer, &ui_scroll);
        was_paused = nekomote_wallpaper_paused(wallpaper_);
    }

    const std::string previous_gpu = options_.gpu;
    DebugLogManager::instance().logf("win32", "开始热切换显卡: '%s' -> '%s'",
                                     previous_gpu.empty() ? "<auto>" : previous_gpu.c_str(),
                                     gpu_selector.empty() ? "<auto>" : gpu_selector.c_str());
    struct RecreatingGuard
    {
        bool& flag;
        ~RecreatingGuard()
        {
            flag = false;
        }
    } guard{recreating_window_};
    recreating_window_ = true;
    force_vk_layer_refresh_ = true;
    destroy_graphics_and_windows();

    options_.gpu = gpu_selector;
    options_.ui_open = (ui_open != 0);
    pointer_inside_ = false;
    try
    {
        create_window();
        initialize_wallpaper();
    }
    catch (const std::exception& err)
    {
        std::fprintf(stderr, "[win32] GPU switch to '%s' failed (%s); restoring previous GPU\n",
                     gpu_selector.c_str(), err.what());
        destroy_graphics_and_windows();
        options_.gpu = previous_gpu;
        create_window();
        initialize_wallpaper();
    }

    if (wallpaper_)
    {
        nekomote_wallpaper_set_ui_view(wallpaper_, ui_open, ui_drawer, ui_scroll);
        if (was_paused)
            (void)nekomote_wallpaper_set_paused(wallpaper_, 1);
    }
    sync_host_choices_to_ui();
    update_tray_tooltip();
    adaptive_fps_ = 0.0;
    ema_work_ms_ = 0.0;
    last_frame_ = next_frame_ = Clock::now();
}

void Host::Impl::sync_debug_logging(std::string_view reason) noexcept
{
    if (!wallpaper_)
        return;
    const bool want = (nekomote_wallpaper_debug_log(wallpaper_) != 0);
    if (want == debug_log_active_)
        return;
    const auto log_dir = DebugLogManager::resolve_default_log_dir(
        options_.state.empty() ? std::filesystem::path{} : options_.state.parent_path());
    if (DebugLogManager::instance().set_enabled(want, log_dir, reason))
    {
        debug_log_active_ = want;
        debug_stats_ = {};
        last_debug_heartbeat_ = Clock::now();
        if (want)
            dump_debug_snapshot("运行时开启");
    }
}

void Host::Impl::dump_debug_snapshot(const char* stage) noexcept
{
    auto& log = DebugLogManager::instance();
    if (!log.is_enabled())
        return;
    const int cur_char = wallpaper_ ? nekomote_wallpaper_current_character(wallpaper_) : -1;
    std::string char_name_str = "<none>";
    if (wallpaper_)
    {
        if (const char* cn = nekomote_wallpaper_current_character_name(wallpaper_); cn && *cn)
            char_name_str = cn;
    }
    const int cur_bg = wallpaper_ ? nekomote_wallpaper_current_background(wallpaper_) : -1;
    std::string bg_name_str = "<none>";
    if (wallpaper_ && cur_bg >= 0)
    {
        if (const char* bn = nekomote_wallpaper_background_name(wallpaper_, cur_bg); bn && *bn)
            bg_name_str = bn;
    }
    const int min_fps_cfg = wallpaper_ ? nekomote_wallpaper_min_fps(wallpaper_) : 45;
    const int paused = wallpaper_ ? nekomote_wallpaper_paused(wallpaper_) : 0;
    const int muted = wallpaper_ ? nekomote_wallpaper_muted(wallpaper_) : 0;
    const float vol = wallpaper_ ? nekomote_wallpaper_volume(wallpaper_) : 0.0f;
    const int ui_open = wallpaper_ ? nekomote_wallpaper_ui_open(wallpaper_) : 0;

    log.logf("snapshot",
             "stage=%s version=%s pid=%lu mode=%s backend=%s output=%s(%dx%d+%d+%d@%dHz) gpu=%s",
             stage ? stage : "state", nekomote_version(),
             static_cast<unsigned long>(::GetCurrentProcessId()),
             options_.mode == HostMode::mascot ? "mascot" : "wallpaper",
             options_.backend == Backend::vulkan ? "vulkan" : "opengl", output_.name.c_str(),
             width_, height_, output_.x, output_.y, output_.refresh_hz,
             options_.gpu.empty() ? "<auto>" : options_.gpu.c_str());
    log.logf("snapshot",
             "char=[%d]%s bg=[%d]%s min_fps=%d max_fps=%d paused=%d muted=%d vol=%.2f ui_open=%d "
             "occluded=%d session_unavail=%d chars_total=%d bgs_total=%d",
             cur_char, char_name_str.c_str(), cur_bg, bg_name_str.c_str(), min_fps_cfg,
             std::max(output_.refresh_hz, 60), paused, muted, static_cast<double>(vol), ui_open,
             output_occluded_ ? 1 : 0, session_unavailable_ ? 1 : 0,
             wallpaper_ ? nekomote_wallpaper_character_count(wallpaper_) : 0,
             wallpaper_ ? nekomote_wallpaper_background_count(wallpaper_) : 0);
    for (std::size_t i = 0; i < cached_outputs_.size(); ++i)
    {
        const auto& o = cached_outputs_[i];
        log.logf("snapshot", "display[%u]=%s %dx%d+%d+%d@%dHz primary=%d",
                 static_cast<unsigned>(i), o.name.c_str(), o.width, o.height, o.x, o.y,
                 o.refresh_hz, o.primary ? 1 : 0);
    }
    for (std::size_t i = 0; i < cached_gpus_.size(); ++i)
    {
        const auto& g = cached_gpus_[i];
        log.logf("snapshot", "gpu[%u]=%s name=%s", static_cast<unsigned>(i), g.selector.c_str(),
                 g.name.c_str());
    }
    last_bg_index_ = cur_bg;
}

void Host::Impl::maybe_log_debug_heartbeat(int effective_fps) noexcept
{
    if (!debug_log_active_)
        return;
    const auto now = Clock::now();
    if (last_debug_heartbeat_.time_since_epoch().count() == 0)
    {
        last_debug_heartbeat_ = now;
        return;
    }
    const double elapsed = std::chrono::duration<double>(now - last_debug_heartbeat_).count();
    if (elapsed < 5.0)
        return;

    const double actual_fps = static_cast<double>(debug_stats_.ticks) / elapsed;
    double mem_mb = 0.0;
    PROCESS_MEMORY_COUNTERS pmc{};
    if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc)))
        mem_mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    const int audio_st = wallpaper_ ? static_cast<int>(nekomote_wallpaper_audio_state(wallpaper_))
                                    : 0;
    const int audio_err = wallpaper_ ? nekomote_wallpaper_audio_error(wallpaper_) : 0;

    DebugLogManager::instance().logf(
        "perf",
        "fps=%.1f target=%d gpu=%.0f%% ticks=%llu bg=%llu char=%llu char_off=%llu gear2=%llu "
        "ui=(%llu,%llu,%llu) ui_off=%llu skip=%llu mem=%.1fMB audio=%d(err=%d) "
        "occluded=%d movesize=%d",
        actual_fps, effective_fps, static_cast<double>(gpu_sampler_.max_gpu_percent()),
        static_cast<unsigned long long>(debug_stats_.ticks),
        static_cast<unsigned long long>(debug_stats_.bg_dirty),
        static_cast<unsigned long long>(debug_stats_.char_dirty),
        static_cast<unsigned long long>(debug_stats_.char_offset_only),
        static_cast<unsigned long long>(debug_stats_.gear2_frames),
        static_cast<unsigned long long>(debug_stats_.ui_dirty[0]),
        static_cast<unsigned long long>(debug_stats_.ui_dirty[1]),
        static_cast<unsigned long long>(debug_stats_.ui_dirty[2]),
        static_cast<unsigned long long>(debug_stats_.ui_offset_only),
        static_cast<unsigned long long>(debug_stats_.skipped), mem_mb, audio_st, audio_err,
        output_occluded_ ? 1 : 0,
        external_movesize_active_.load(std::memory_order_relaxed) ? 1 : 0);

    debug_stats_ = {};
    last_debug_heartbeat_ = now;
}

void Host::Impl::poll_ui_hardware_requests()
{
    if (!wallpaper_)
        return;
    sync_debug_logging("用户在设置面板切换");
    if (debug_log_active_)
    {
        const int cur_bg = nekomote_wallpaper_current_background(wallpaper_);
        if (cur_bg != last_bg_index_)
        {
            const char* bg_name =
                cur_bg >= 0 ? nekomote_wallpaper_background_name(wallpaper_, cur_bg) : "<none>";
            DebugLogManager::instance().logf("event", "背景变更: [%d] %s", cur_bg,
                                             (bg_name && *bg_name) ? bg_name : "<none>");
            last_bg_index_ = cur_bg;
        }
    }
    if (nekomote_wallpaper_poll_exit_request(wallpaper_) != 0)
    {
        DebugLogManager::instance().logf("event", "用户通过控制面板触发退出程序");
        closed_ = true;
        return;
    }
    const int out_idx = nekomote_wallpaper_poll_output_selection(wallpaper_);
    if (out_idx >= 0 && static_cast<std::size_t>(out_idx) < cached_outputs_.size())
        switch_output(cached_outputs_[static_cast<std::size_t>(out_idx)].name);

    const int gpu_idx = nekomote_wallpaper_poll_gpu_selection(wallpaper_);
    if (gpu_idx == -1)
        switch_gpu("");
    else if (gpu_idx >= 0 && static_cast<std::size_t>(gpu_idx) < cached_gpus_.size())
        switch_gpu(cached_gpus_[static_cast<std::size_t>(gpu_idx)].selector);
}

void Host::Impl::setup_tray_icon()
{
    if (!options_.tray_icon || !control_hwnd_)
        return;
    if (!custom_tray_icon_)
        custom_tray_icon_ = create_tray_hicon(options_.assets);

    std::string tip = "NekoDesktop 动态壁纸";
    if (wallpaper_)
    {
        if (const char* ch = nekomote_wallpaper_current_character_name(wallpaper_); ch && *ch)
        {
            tip = "NekoDesktop - ";
            tip += ch;
        }
    }
    tray_added_ = true;
    tray_worker_.start(control_hwnd_, custom_tray_icon_, utf8_to_wide(tip));
}

void Host::Impl::update_tray_tooltip()
{
    if (!tray_added_ || !wallpaper_ || !control_hwnd_)
        return;
    std::string tip = "NekoDesktop";
    if (const char* ch = nekomote_wallpaper_current_character_name(wallpaper_); ch && *ch)
    {
        tip += " - ";
        tip += ch;
    }
    tray_worker_.update_tip(utf8_to_wide(tip));
}

void Host::Impl::remove_tray_icon() noexcept
{
    tray_worker_.shutdown();
    tray_added_ = false;
}

void Host::Impl::show_tray_menu()
{
    if (!wallpaper_)
        return;
    HMENU menu = ::CreatePopupMenu();
    if (!menu)
        return;

    const bool ui_open = nekomote_wallpaper_ui_open(wallpaper_) != 0;
    const bool paused = nekomote_wallpaper_paused(wallpaper_) != 0;
    const bool muted = nekomote_wallpaper_muted(wallpaper_) != 0;

    ::AppendMenuW(menu, MF_STRING | (ui_open ? MF_CHECKED : MF_UNCHECKED), kCmdTogglePanel,
                  L"展开控制面板");
    ::AppendMenuW(menu, MF_STRING | (paused ? MF_CHECKED : MF_UNCHECKED), kCmdTogglePause,
                  L"暂停播放");
    ::AppendMenuW(menu, MF_STRING | (muted ? MF_CHECKED : MF_UNCHECKED), kCmdToggleMute, L"静音");

    const int char_count = nekomote_wallpaper_character_count(wallpaper_);
    if (char_count > 0)
    {
        ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        HMENU char_menu = ::CreatePopupMenu();
        const int cur_char = nekomote_wallpaper_current_character(wallpaper_);
        const int limit = std::min(char_count, 500);
        for (int i = 0; i < limit; ++i)
        {
            const char* cname = nekomote_wallpaper_character_name(wallpaper_, i);
            const auto wname = utf8_to_wide(cname ? cname : "");
            ::AppendMenuW(char_menu,
                          MF_STRING | (i == cur_char ? MF_CHECKED : MF_UNCHECKED),
                          kCmdCharacterBase + static_cast<UINT>(i), wname.c_str());
        }
        ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(char_menu), L"切换角色");
        ::AppendMenuW(menu, MF_STRING, kCmdNextCharacter, L"下一个角色");
    }

    const int bg_count = nekomote_wallpaper_background_count(wallpaper_);
    if (bg_count > 0 && options_.mode == HostMode::wallpaper)
    {
        HMENU bg_menu = ::CreatePopupMenu();
        const int cur_bg = nekomote_wallpaper_has_background(wallpaper_)
                               ? nekomote_wallpaper_current_background(wallpaper_)
                               : -1;
        ::AppendMenuW(bg_menu, MF_STRING | (cur_bg < 0 ? MF_CHECKED : MF_UNCHECKED),
                      kCmdClearBackground, L"无背景");
        ::AppendMenuW(bg_menu, MF_SEPARATOR, 0, nullptr);
        const int limit = std::min(bg_count, 500);
        for (int i = 0; i < limit; ++i)
        {
            const char* bname = nekomote_wallpaper_background_name(wallpaper_, i);
            const auto wname = utf8_to_wide(bname ? bname : "");
            ::AppendMenuW(bg_menu, MF_STRING | (i == cur_bg ? MF_CHECKED : MF_UNCHECKED),
                          kCmdBackgroundBase + static_cast<UINT>(i), wname.c_str());
        }
        ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(bg_menu), L"切换背景");
        ::AppendMenuW(menu, MF_STRING, kCmdNextBackground, L"下一个背景");
    }

    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    cached_outputs_ = query_outputs();
    if (!cached_outputs_.empty())
    {
        HMENU out_menu = ::CreatePopupMenu();
        const std::size_t limit = std::min<std::size_t>(cached_outputs_.size(), 32);
        for (std::size_t i = 0; i < limit; ++i)
        {
            std::string label = format_output_label(cached_outputs_[i]);
            if (cached_outputs_[i].primary)
                label += " [主屏]";
            const auto wlabel = utf8_to_wide(label);
            ::AppendMenuW(out_menu,
                          MF_STRING |
                              (cached_outputs_[i].name == output_.name ? MF_CHECKED : MF_UNCHECKED),
                          kCmdOutputBase + static_cast<UINT>(i), wlabel.c_str());
        }
        ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(out_menu), L"显示屏幕");
    }
    if (options_.backend == Backend::vulkan)
    {
        cached_gpus_ = nekomote::host_gpu::discover();
        HMENU gpu_menu = ::CreatePopupMenu();
        ::AppendMenuW(gpu_menu,
                      MF_STRING | (options_.gpu.empty() ? MF_CHECKED : MF_UNCHECKED),
                      kCmdGpuAuto, L"自动选择 (默认)");
        if (!cached_gpus_.empty())
            ::AppendMenuW(gpu_menu, MF_SEPARATOR, 0, nullptr);
        const std::size_t limit = std::min<std::size_t>(cached_gpus_.size(), 32);
        for (std::size_t i = 0; i < limit; ++i)
        {
            const std::string label =
                cached_gpus_[i].name.empty() ? cached_gpus_[i].selector : cached_gpus_[i].name;
            const auto wlabel = utf8_to_wide(label);
            ::AppendMenuW(gpu_menu,
                          MF_STRING | (cached_gpus_[i].selector == options_.gpu ? MF_CHECKED
                                                                                : MF_UNCHECKED),
                          kCmdGpuBase + static_cast<UINT>(i), wlabel.c_str());
        }
        ::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(gpu_menu), L"渲染显卡");
    }

    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kCmdFit, L"适配屏幕");
    ::AppendMenuW(menu, MF_STRING, kCmdReset, L"重置状态");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kCmdExit, L"退出 NekoDesktop");

    if (modal_menu_open_)
    {
        ::DestroyMenu(menu);
        return;
    }

    POINT cursor{};
    ::GetCursorPos(&cursor);
    HWND menu_owner = control_hwnd_ ? control_hwnd_ : hwnd_;
    (void)::SetForegroundWindow(menu_owner);
    // TrackPopupMenu 会进入系统模态消息循环阻塞主循环；启动高频率 WM_TIMER 在菜单打开期间按帧率继续流畅渲染。
    modal_menu_open_ = true;
    const bool use_modal_timer = (options_.frames == 0 && options_.capture.empty() && menu_owner);
    if (use_modal_timer)
        (void)::SetTimer(menu_owner, kModalRenderTimerId, 10, nullptr);
    const UINT selected = static_cast<UINT>(::TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, menu_owner,
        nullptr));
    if (use_modal_timer)
        (void)::KillTimer(menu_owner, kModalRenderTimerId);
    modal_menu_open_ = false;
    ::PostMessageW(menu_owner, WM_NULL, 0, 0);
    ::DestroyMenu(menu);

    if (selected != 0)
        execute_tray_command(selected);
}

void Host::Impl::execute_tray_command(UINT cmd)
{
    if (!wallpaper_)
        return;
#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan && vk_presenter_.device())
        (void)vk_presenter_.wait_ready();
#endif
    if (cmd == kCmdTogglePanel)
    {
        const int next = nekomote_wallpaper_ui_open(wallpaper_) ? 0 : 1;
        (void)nekomote_wallpaper_set_ui_open(wallpaper_, next);
    }
    else if (cmd == kCmdTogglePause)
    {
        const int next = nekomote_wallpaper_paused(wallpaper_) ? 0 : 1;
        (void)nekomote_wallpaper_set_paused(wallpaper_, next);
    }
    else if (cmd == kCmdToggleMute)
    {
        const int next = nekomote_wallpaper_muted(wallpaper_) ? 0 : 1;
        (void)nekomote_wallpaper_set_muted(wallpaper_, next);
    }
    else if (cmd == kCmdNextCharacter)
    {
        (void)nekomote_wallpaper_key(wallpaper_, NEKOMOTE_KEY_TAB, NEKOMOTE_MOUSE_PRESS);
    }
    else if (cmd == kCmdNextBackground)
    {
        (void)nekomote_wallpaper_key(wallpaper_, NEKOMOTE_KEY_N, NEKOMOTE_MOUSE_PRESS);
    }
    else if (cmd == kCmdClearBackground)
    {
        (void)nekomote_wallpaper_clear_background(wallpaper_);
    }
    else if (cmd == kCmdFit)
    {
        (void)nekomote_wallpaper_fit(wallpaper_);
    }
    else if (cmd == kCmdReset)
    {
        (void)nekomote_wallpaper_reset(wallpaper_);
    }
    else if (cmd == kCmdExit)
    {
        closed_ = true;
    }
    else if (cmd >= kCmdCharacterBase && cmd < kCmdBackgroundBase)
    {
        const int idx = static_cast<int>(cmd - kCmdCharacterBase);
        (void)nekomote_wallpaper_switch_character(wallpaper_, idx);
    }
    else if (cmd >= kCmdBackgroundBase && cmd < kCmdBackgroundBase + 1000)
    {
        const int idx = static_cast<int>(cmd - kCmdBackgroundBase);
        (void)nekomote_wallpaper_switch_background(wallpaper_, idx);
    }
    else if (cmd >= kCmdOutputBase && cmd < kCmdGpuAuto)
    {
        const std::size_t idx = static_cast<std::size_t>(cmd - kCmdOutputBase);
        if (idx < cached_outputs_.size())
            switch_output(cached_outputs_[idx].name);
    }
    else if (cmd == kCmdGpuAuto)
    {
        switch_gpu("");
    }
    else if (cmd >= kCmdGpuBase && cmd < kCmdGpuBase + 32)
    {
        const std::size_t idx = static_cast<std::size_t>(cmd - kCmdGpuBase);
        if (idx < cached_gpus_.size())
            switch_gpu(cached_gpus_[idx].selector);
    }
    wake_if_idle();
}

void Host::Impl::update_mascot_click_through(double local_x, double local_y)
{
    if (options_.mode != HostMode::mascot || !hwnd_ || !wallpaper_)
        return;
    const nekomote_hit_kind hit = nekomote_wallpaper_hit_test(wallpaper_, local_x, local_y);
    const bool external_button_down =
        !interactive_button_held_ &&
        (((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
         ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0));
    const bool pass_through =
        external_button_down || ((hit == NEKOMOTE_HIT_NONE) && !interactive_button_held_);
    if (pass_through == mascot_transparent_input_)
        return;
    mascot_transparent_input_ = pass_through;
    LONG_PTR ex = ::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (pass_through)
        ex |= static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    else
        ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    (void)::SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
}

void Host::Impl::forward_gaze_position(POINT pt)
{
    if (!wallpaper_ || host_unavailable_)
        return;
    // 视线坐标仅更新 CPU 会话参数，不触碰 GPU 资源，禁止在此同步等待上一帧 Vulkan 围栏以免阻塞鼠标输入。
    const double lx = static_cast<double>(pt.x - output_.x);
    const double ly = static_cast<double>(pt.y - output_.y);
    const uint64_t now_ms = timestamp_ms();
    if (!pointer_inside_)
    {
        pointer_inside_ = true;
        (void)nekomote_wallpaper_pointer_enter(wallpaper_, lx, ly);
    }
    else
    {
        (void)nekomote_wallpaper_pointer_move(wallpaper_, lx, ly, now_ms);
    }
}

void Host::Impl::update_input_shield(POINT pt)
{
    if (options_.mode != HostMode::wallpaper || !wallpaper_)
        return;

    HWND desktop_anchor =
        desktop_target_.def_view ? ::GetAncestor(desktop_target_.def_view, GA_ROOT) : nullptr;
    if (!desktop_anchor)
        desktop_anchor = desktop_target_.progman;

    bool want_visible = false;
    if (interactive_button_held_ || input_shield_.is_button_held())
    {
        want_visible = true;
    }
    else
    {
        // 若鼠标左键是在空白桌面（拦截块未显示时）按下的，说明用户正在框选桌面或拖拽桌面图标，保持隐藏不打断；
        // 若拦截块已处于显示状态（鼠标原本就悬停在角色或控件上），按下左键时必须继续保持显示以接收 WM_LBUTTONDOWN。
        const bool external_drag_in_progress =
            (!input_shield_.is_visible() && ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0)) ||
            ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        const bool inside_monitor = pt.x >= output_.x && pt.x < output_.x + width_ &&
                                    pt.y >= output_.y && pt.y < output_.y + height_;
        if (!external_drag_in_progress && inside_monitor)
        {
            // 纯内存 O(1) 包围盒 + 网格三角形命中测试 + 工作线程缓存矩形比对，渲染主线程全程零系统调用与零 DWM IPC。
            const double lx = static_cast<double>(pt.x - output_.x);
            const double ly = static_cast<double>(pt.y - output_.y);
            if (nekomote_wallpaper_hit_test(wallpaper_, lx, ly) != NEKOMOTE_HIT_NONE)
                want_visible = !input_shield_.is_point_covered(pt);
        }
    }

    input_shield_.update_target(want_visible, pt, desktop_anchor, desktop_target_.progman);
}

void Host::Impl::drain_shield_events()
{
    if (options_.mode != HostMode::wallpaper || !wallpaper_ || host_unavailable_)
        return;
    input_shield_.drain_events(drained_shield_events_);
    if (drained_shield_events_.empty())
        return;

    for (const InputShieldEvent& ev : drained_shield_events_)
    {
        switch (ev.kind)
        {
            case InputShieldEvent::Kind::ButtonDown:
                last_polled_cursor_ = ev.screen_pt;
                forward_gaze_position(ev.screen_pt);
                interactive_button_held_ = true;
                (void)nekomote_wallpaper_mouse_button(wallpaper_, 0, NEKOMOTE_MOUSE_PRESS,
                                                      ev.timestamp_ms);
                break;
            case InputShieldEvent::Kind::ButtonUp:
                last_polled_cursor_ = ev.screen_pt;
                forward_gaze_position(ev.screen_pt);
                if (interactive_button_held_)
                {
                    interactive_button_held_ = false;
                    (void)nekomote_wallpaper_mouse_button(wallpaper_, 0, NEKOMOTE_MOUSE_RELEASE,
                                                          ev.timestamp_ms);
                }
                update_input_shield(ev.screen_pt);
                break;
            case InputShieldEvent::Kind::Wheel:
                handle_interactive_wheel(ev.wheel_delta);
                break;
        }
    }
}

void Host::Impl::handle_interactive_pointer_button(HWND source_hwnd, bool pressed)
{
    if (!wallpaper_ || host_unavailable_)
        return;
    drag_pointer_dirty_ = false;
    POINT pt{};
    if (!::GetCursorPos(&pt))
        return;
    last_polled_cursor_ = pt;
    forward_gaze_position(pt);
    const uint64_t now_ms = timestamp_ms();
    if (pressed)
    {
        interactive_button_held_ = true;
        ::SetCapture(source_hwnd);
        (void)nekomote_wallpaper_mouse_button(wallpaper_, 0, NEKOMOTE_MOUSE_PRESS, now_ms);
    }
    else
    {
        const bool was_held = interactive_button_held_;
        interactive_button_held_ = false;
        if (::GetCapture() == source_hwnd)
            ::ReleaseCapture();
        if (was_held)
            (void)nekomote_wallpaper_mouse_button(wallpaper_, 0, NEKOMOTE_MOUSE_RELEASE, now_ms);
        update_input_shield(pt);
    }
    wake_if_idle();
}

void Host::Impl::handle_interactive_wheel(short wheel_delta)
{
    if (!wallpaper_ || host_unavailable_ || wheel_delta == 0)
        return;
    const double steps = static_cast<double>(wheel_delta) / static_cast<double>(WHEEL_DELTA);
    (void)nekomote_wallpaper_mouse_scroll(wallpaper_, steps);
    wake_if_idle();
}

void Host::Impl::flush_coalesced_pointer()
{
    if (options_.input != InputMode::interactive || options_.frames != 0 || host_unavailable_ ||
        !wallpaper_)
    {
        return;
    }

    const bool lbutton_down = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool rbutton_down = (::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    if (external_movesize_active_.load(std::memory_order_relaxed))
    {
        const HWND mhw = external_movesize_hwnd_.load(std::memory_order_relaxed);
        const uint64_t elapsed =
            timestamp_ms() - external_movesize_start_ms_.load(std::memory_order_relaxed);
        if ((mhw && !::IsWindow(mhw)) || (!lbutton_down && !rbutton_down && elapsed > 6000U))
        {
            external_movesize_active_.store(false, std::memory_order_relaxed);
            external_movesize_hwnd_.store(nullptr, std::memory_order_relaxed);
        }
    }

    POINT pt{};
    if (!::GetCursorPos(&pt))
        return;

    const bool movesize = external_movesize_active_.load(std::memory_order_relaxed);
    const bool external_drag = !interactive_button_held_ && !input_shield_.is_button_held() &&
                               (movesize || lbutton_down || rbutton_down);
    if (external_drag)
    {
        // 拖动外部应用窗口、桌面框选或按住非壁纸控件移动鼠标期间：
        // 保持角色视线实时跟随光标（配合自适应帧率控制器按负载与拖动状态平滑降帧至最低帧率下限），仅隐藏输入盾避免抢占外部焦点。
        if (pt.x != last_polled_cursor_.x || pt.y != last_polled_cursor_.y)
        {
            last_polled_cursor_ = pt;
            last_cursor_move_tp_ = Clock::now();
            forward_gaze_position(pt);
        }
        if (options_.mode == HostMode::wallpaper)
        {
            if (movesize || !input_shield_.is_visible())
                input_shield_.hide();
        }
        else if (options_.mode == HostMode::mascot)
        {
            const bool inside_mon = pt.x >= output_.x && pt.x < output_.x + width_ &&
                                    pt.y >= output_.y && pt.y < output_.y + height_;
            if (inside_mon)
                update_mascot_click_through(static_cast<double>(pt.x - output_.x),
                                            static_cast<double>(pt.y - output_.y));
        }
        return;
    }

    if (pt.x == last_polled_cursor_.x && pt.y == last_polled_cursor_.y)
        return;

    last_polled_cursor_ = pt;
    last_cursor_move_tp_ = Clock::now();

    // 按帧率节奏同步采样一次全局光标坐标：零 WM_INPUT 内核唤醒风暴，同时保持桌面、应用窗口与控件上的平滑目光跟随。
    forward_gaze_position(pt);

    const bool inside_monitor = pt.x >= output_.x && pt.x < output_.x + width_ &&
                                pt.y >= output_.y && pt.y < output_.y + height_;
    if (options_.mode == HostMode::mascot)
    {
        if (inside_monitor)
            update_mascot_click_through(static_cast<double>(pt.x - output_.x),
                                        static_cast<double>(pt.y - output_.y));
    }
    else
    {
        update_input_shield(pt);
    }
}

void Host::Impl::update_output_topology()
{
    const auto available = query_outputs();
    const auto it = std::find_if(available.begin(), available.end(),
                                 [&](const OutputInfo& item) { return item.name == output_.name; });
    if (it == available.end())
    {
        if (output_present_)
        {
            std::fprintf(stderr, "[win32] output %s disconnected; waiting for reconnect\n",
                         output_.name.c_str());
            output_present_ = false;
            pointer_inside_ = false;
            interactive_button_held_ = false;
            if (wallpaper_)
                (void)nekomote_wallpaper_pointer_leave(wallpaper_);
            input_shield_.hide();
            if (hwnd_)
                ::ShowWindow(hwnd_, SW_HIDE);
            refresh_availability();
        }
        next_output_retry_ = Clock::now() + std::chrono::seconds(1);
        return;
    }

    const bool recovered = !output_present_;
    const bool changed = recovered || it->x != output_.x || it->y != output_.y ||
                         it->width != output_.width || it->height != output_.height;
    output_ = *it;
    output_present_ = true;

    if (changed && hwnd_)
    {
        width_ = output_.width;
        height_ = output_.height;
        if (desktop_attached_ && desktop_target_.parent_hwnd)
        {
            POINT pt{output_.x, output_.y};
            (void)::ScreenToClient(desktop_target_.parent_hwnd, &pt);
            (void)::SetWindowPos(hwnd_, desktop_target_.insert_after, static_cast<int>(pt.x),
                                 static_cast<int>(pt.y), width_, height_,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
            input_shield_.hide();
        }
        else if (options_.frames == 0 && options_.capture.empty())
        {
            (void)::SetWindowPos(hwnd_, nullptr, output_.x, output_.y, width_, height_,
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (wallpaper_ && width_ > 0 && height_ > 0)
        {
#if defined(NEKOMOTE_HAS_VULKAN)
            if (options_.backend == Backend::vulkan && vk_presenter_.device())
                (void)vk_presenter_.wait_ready();
#endif
            check(nekomote_wallpaper_set_output_size(wallpaper_, width_, height_),
                  "resize Win32 output");
        }
        if (recovered)
            std::fprintf(stderr, "[win32] output %s reconnected (%dx%d)\n", output_.name.c_str(),
                         width_, height_);
        occlusion_dirty_ = true;
    }
    refresh_availability();
}

void Host::Impl::refresh_availability()
{
    if (session_monitor_)
    {
        const bool was_paused = session_unavailable_;
        session_unavailable_ = session_monitor_->poll();
        if (session_unavailable_ != was_paused)
        {
            std::fputs(session_unavailable_
                           ? "[host_session] pause engaged (Win32 lock, sleep or screen-off)\n"
                           : "[host_session] pause released (Win32 lock, sleep or screen-off)\n",
                       stderr);
        }
    }

    const auto now_check = Clock::now();
    if (options_.mode == HostMode::wallpaper && options_.frames == 0 && options_.capture.empty())
    {
        const bool instant_unocclude = output_occluded_ && minimizing_hwnd_ != nullptr;
        const bool due_dirty =
            occlusion_dirty_ && (instant_unocclude || now_check >= next_occlusion_debounce_);
        if (due_dirty || now_check >= next_occlusion_poll_)
        {
            occlusion_dirty_ = false;
            next_occlusion_debounce_ = now_check + std::chrono::milliseconds(100);
            next_occlusion_poll_ = now_check + std::chrono::milliseconds(300);
            const bool was_occluded = output_occluded_;
            output_occluded_ = !session_unavailable_ && output_present_ && is_output_occluded();
            if (output_occluded_ != was_occluded)
            {
                if (output_occluded_)
                    input_shield_.hide();
                else
                    input_shield_.request_cover_rescan();
                std::fputs(output_occluded_
                               ? "[win32] wallpaper occluded by fullscreen/maximized app; pausing render\n"
                               : "[win32] desktop visible again; resuming render immediately\n",
                           stderr);
            }
        }
    }
    else
    {
        output_occluded_ = false;
    }

    const bool unavailable = !output_present_ || session_unavailable_ || output_occluded_;
    if (!wallpaper_ || host_unavailable_ == unavailable)
        return;

#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan && vk_presenter_.device())
        (void)vk_presenter_.wait_ready();
#endif
    host_unavailable_ = unavailable;
    if (unavailable)
    {
        pointer_inside_ = false;
        interactive_button_held_ = false;
        if (wallpaper_)
            (void)nekomote_wallpaper_pointer_leave(wallpaper_);
    }
    gpu_sampler_.set_active(!unavailable);
    if (!unavailable)
        adaptive_fps_ = 0.0;
    apply_runtime_qos(unavailable);
    check(nekomote_wallpaper_set_output_available(wallpaper_, unavailable ? 0 : 1),
          "set Win32 host availability");
    check(nekomote_wallpaper_advance(wallpaper_, 0.0), "flush Win32 availability audio commands");
    last_frame_ = next_frame_ = Clock::now();
}

void Host::Impl::apply_runtime_qos(bool eco_mode, bool shutting_down) noexcept
{
    if (eco_mode || shutting_down)
    {
        if (high_res_timer_active_)
        {
            (void)::timeEndPeriod(1);
            high_res_timer_active_ = false;
        }
    }
    else if (!high_res_timer_active_ && options_.frames == 0 && options_.capture.empty())
    {
        if (::timeBeginPeriod(1) == TIMERR_NOERROR)
            high_res_timer_active_ = true;
    }

    if (!shutting_down && options_.frames == 0 && options_.capture.empty())
        set_process_and_thread_power_qos(eco_mode);
}

void Host::Impl::capture()
{
    if (std::filesystem::exists(options_.capture))
        throw std::runtime_error("diagnostic capture target already exists: " +
                                 options_.capture.string());
    const auto row_bytes = static_cast<std::size_t>(width_) * 3;
    if (static_cast<std::size_t>(height_) > std::numeric_limits<std::size_t>::max() / row_bytes)
        throw std::runtime_error("capture dimensions overflow");
    std::vector<uint8_t> pixels(row_bytes * static_cast<std::size_t>(height_));

#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan)
    {
        std::vector<uint8_t> rgba(static_cast<std::size_t>(width_) *
                                  static_cast<std::size_t>(height_) * 4);
        if (!vk_presenter_.capture(width_, height_, rgba.data()))
            throw std::runtime_error("diagnostic Vulkan framebuffer readback failed");
        for (int y = 0; y < height_; ++y)
            for (int x = 0; x < width_; ++x)
            {
                const auto src =
                    (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                     static_cast<std::size_t>(x)) *
                    4;
                const auto dst = static_cast<std::size_t>(height_ - 1 - y) * row_bytes +
                                 static_cast<std::size_t>(x) * 3;
                for (std::size_t c = 0; c < 3; ++c)
                    pixels[dst + c] = static_cast<uint8_t>(
                        (static_cast<unsigned>(rgba[src + c]) * rgba[src + 3] + 127u) / 255u);
            }
    }
    else
#endif
    {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width_, height_, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        if (glGetError() != GL_NO_ERROR)
            throw std::runtime_error("diagnostic OpenGL framebuffer readback failed");
    }

    FILE* fp = ::_wfopen(options_.capture.c_str(), L"wbx");
    if (!fp)
        throw std::runtime_error("cannot create diagnostic capture file: " +
                                 options_.capture.string());
    const auto close_file = [](FILE* f) { std::fclose(f); };
    std::unique_ptr<FILE, decltype(close_file)> stream(fp, close_file);
    if (std::fprintf(stream.get(), "P6\n%d %d\n255\n", width_, height_) < 0)
        throw std::runtime_error("cannot write capture PPM header");
    for (int row = height_ - 1; row >= 0; --row)
        if (std::fwrite(pixels.data() + static_cast<std::size_t>(row) * row_bytes, 1, row_bytes,
                        stream.get()) != row_bytes)
            throw std::runtime_error("cannot write capture PPM pixels");
    if (std::fclose(stream.release()) != 0)
        throw std::runtime_error("cannot close capture file");
}

void Host::Impl::render()
{
    const bool live_mode = (options_.frames == 0 && options_.capture.empty());
    if (live_mode)
    {
        const bool desktop_broken =
            desktop_attached_ &&
            (!::IsWindow(desktop_target_.progman) || !::IsWindow(desktop_target_.parent_hwnd) ||
             (desktop_target_.def_view && !::IsWindow(desktop_target_.def_view)) ||
             (hwnd_ && ::GetParent(hwnd_) != desktop_target_.parent_hwnd));
        if (!hwnd_ || !::IsWindow(hwnd_) || desktop_broken)
        {
            need_desktop_reattach_ = true;
            recover_desktop_or_graphics(false);
            return;
        }
        const auto check_now = Clock::now();
        if (desktop_attached_ && desktop_target_.layered_progman && desktop_target_.def_view &&
            check_now >= next_zorder_check_)
        {
            next_zorder_check_ = check_now + std::chrono::seconds(1);
            // 确保壁纸窗口在 Progman 子窗口层级中位于 SHELLDLL_DefView 之后、静态壁纸 WorkerW 之前；
            // 容忍 Explorer 在点击桌面时插入内部辅助子窗口，避免无谓调用 SetWindowPos 扰动 DComp 视觉树。
            bool found_self = false;
            bool worker_before_self = false;
            HWND sib = ::GetWindow(desktop_target_.def_view, GW_HWNDNEXT);
            for (int step = 0; sib != nullptr && step < 32;
                 ++step, sib = ::GetWindow(sib, GW_HWNDNEXT))
            {
                if (sib == hwnd_)
                {
                    found_self = true;
                    break;
                }
                wchar_t scls[32]{};
                if (::GetClassNameW(sib, scls, 32) > 0 && std::wcscmp(scls, L"WorkerW") == 0)
                {
                    worker_before_self = true;
                    break;
                }
            }
            if (!found_self || worker_before_self)
            {
                (void)::SetWindowPos(hwnd_, desktop_target_.def_view, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                                         SWP_NOSENDCHANGING);
            }
        }
        RECT client_rc{};
        if (!::GetClientRect(hwnd_, &client_rc) || (client_rc.right - client_rc.left) <= 0 ||
            (client_rc.bottom - client_rc.top) <= 0)
        {
            next_frame_ = Clock::now() + std::chrono::milliseconds(100);
            return;
        }
    }

    // 仅在真正到达下一帧渲染时刻才回收上一帧 GPU 围栏，使上一帧 GPU 渲染与跨显卡拷贝可在帧间隔内与 CPU 异步并行。
#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan && vk_presenter_.device() &&
        !vk_presenter_.wait_ready())
    {
        if (live_mode)
        {
            recover_desktop_or_graphics(true);
            next_frame_ = Clock::now() + std::chrono::milliseconds(200);
            return;
        }
        throw std::runtime_error("cannot retire Vulkan frame");
    }
#endif

    const auto now = Clock::now();
    const double dt = options_.frames
                          ? 1.0 / 60.0
                          : std::min(std::chrono::duration<double>(now - last_frame_).count(),
                                     0.25);
    check(nekomote_wallpaper_advance(wallpaper_, dt), "advance wallpaper");
    const int cur_char = nekomote_wallpaper_current_character(wallpaper_);
    if (cur_char != last_character_index_)
    {
        last_character_index_ = cur_char;
        update_tray_tooltip();
        if (debug_log_active_)
        {
            const char* cname = nekomote_wallpaper_current_character_name(wallpaper_);
            DebugLogManager::instance().logf("event", "角色切换完成: [%d] %s", cur_char,
                                             (cname && *cname) ? cname : "<none>");
        }
    }
    const bool paused = nekomote_wallpaper_paused(wallpaper_) != 0;
    if (live_mode)
        gpu_sampler_.set_active(!paused && !host_unavailable_);
    if (paused && options_.capture.empty() && !nekomote_wallpaper_needs_render(wallpaper_))
    {
        last_frame_ = now;
        idle_wait_ = true;
        next_frame_ = now + std::chrono::milliseconds(500);
        return;
    }
    idle_wait_ = false;
    bool did_gpu_work = true;

#if defined(NEKOMOTE_HAS_VULKAN)
    if (options_.backend == Backend::vulkan && options_.capture.empty())
    {
        const int async_status = vk_presenter_.poll_async_status();
        if (async_status < 0)
        {
            if (live_mode)
            {
                force_vk_layer_refresh_ = true;
                recover_desktop_or_graphics(true);
                next_frame_ = Clock::now() + std::chrono::milliseconds(200);
                return;
            }
            throw std::runtime_error("cannot present layered Vulkan frame");
        }
        if (async_status > 0)
            force_vk_layer_refresh_ = true;

        nekomote_vk_layer_plan plan{};
        check(nekomote_wallpaper_prepare_vk_layers(wallpaper_, static_cast<float>(dt),
                                                   force_vk_layer_refresh_ ? 1 : 0, &plan),
              "prepare layered Vulkan wallpaper");
        force_vk_layer_refresh_ = false;

        if (debug_log_active_)
        {
            ++debug_stats_.ticks;
            if (plan.frame_dirty == 0)
            {
                ++debug_stats_.skipped;
            }
            else
            {
                if (plan.bg_dirty != 0)
                    ++debug_stats_.bg_dirty;
                if (plan.char_dirty != 0)
                    ++debug_stats_.char_dirty;
                else if (plan.char_offset_dirty != 0)
                    ++debug_stats_.char_offset_only;
                if (plan.char_drag_mode != 0)
                    ++debug_stats_.gear2_frames;
                for (int32_t k = 0; k < NEKOMOTE_VK_UI_LAYER_COUNT; ++k)
                {
                    if (plan.ui_layers[k].content_dirty != 0)
                        ++debug_stats_.ui_dirty[static_cast<std::size_t>(k)];
                    else if (plan.ui_layers[k].offset_dirty != 0)
                        ++debug_stats_.ui_offset_only;
                }
            }
        }

        did_gpu_work = (plan.frame_dirty != 0);
        if (plan.frame_dirty != 0)
        {
            bool any_ui_content = false;
            for (int32_t k = 0; k < NEKOMOTE_VK_UI_LAYER_COUNT; ++k)
            {
                const auto& lp = plan.ui_layers[k];
                if (lp.visible != 0 && lp.content_dirty != 0 &&
                    lp.screen_rect.right > lp.screen_rect.left &&
                    lp.screen_rect.bottom > lp.screen_rect.top)
                {
                    any_ui_content = true;
                    break;
                }
            }
            const bool need_vk = (plan.bg_dirty != 0 && plan.bg_transparent_empty == 0) ||
                                 (plan.char_dirty != 0 && plan.char_visible != 0) || any_ui_content;
            if (need_vk)
            {
                nekomote_vk_target target{};
                if (!vk_presenter_.begin_layered_frame(width_, height_, plan, &target))
                {
                    force_vk_layer_refresh_ = true;
                    if (live_mode)
                    {
                        recover_desktop_or_graphics(false);
                        next_frame_ = Clock::now() + std::chrono::milliseconds(100);
                        return;
                    }
                    throw std::runtime_error("cannot begin layered Vulkan frame");
                }

                if (plan.bg_dirty != 0 && plan.bg_transparent_empty == 0)
                {
                    check(nekomote_wallpaper_record_vk_bg(wallpaper_, target),
                          "record Vulkan background");
                    vk_presenter_.record_bg_blit();
                }
                if (plan.char_dirty != 0 && plan.char_visible != 0)
                {
                    vk_presenter_.record_prepare_char_backdrop(plan.char_backdrop_rect);
                    check(nekomote_wallpaper_record_vk_char(wallpaper_, target),
                          "record Vulkan character");
                    vk_presenter_.record_char_blit(plan.char_surface_rect, plan.char_dirty_rect);
                }
                for (int32_t k = 0; k < NEKOMOTE_VK_UI_LAYER_COUNT; ++k)
                {
                    const auto& lp = plan.ui_layers[k];
                    if (lp.visible != 0 && lp.content_dirty != 0 &&
                        lp.screen_rect.right > lp.screen_rect.left &&
                        lp.screen_rect.bottom > lp.screen_rect.top)
                    {
                        vk_presenter_.record_clear_rect(lp.screen_rect);
                        check(nekomote_wallpaper_record_vk_ui_layer(wallpaper_, target, k,
                                                                    lp.screen_rect),
                              "record Vulkan UI layer");
                        vk_presenter_.record_ui_layer_blit(static_cast<std::size_t>(k),
                                                           lp.screen_rect);
                    }
                }
            }

            if (vk_presenter_.present_layered(plan) < 0)
            {
                force_vk_layer_refresh_ = true;
                if (live_mode)
                {
                    recover_desktop_or_graphics(true);
                    next_frame_ = Clock::now() + std::chrono::milliseconds(200);
                    return;
                }
                throw std::runtime_error("cannot submit layered Vulkan frame");
            }
        }
    }
    else
#endif
    {
#if defined(NEKOMOTE_HAS_VULKAN)
        if (options_.backend == Backend::vulkan)
        {
            nekomote_vk_target target{};
            if (!vk_presenter_.begin_frame(width_, height_, options_.capture.empty(), &target))
            {
                if (live_mode)
                {
                    recover_desktop_or_graphics(false);
                    next_frame_ = Clock::now() + std::chrono::milliseconds(100);
                    return;
                }
                throw std::runtime_error("cannot begin Vulkan frame");
            }
            check(nekomote_wallpaper_set_vk_target(wallpaper_, target), "set Vulkan target");
        }
#endif

        check(nekomote_wallpaper_render_frame(wallpaper_), "render wallpaper");
        check(nekomote_wallpaper_render_ui(wallpaper_, static_cast<float>(dt)), "render controls");

        if (!options_.capture.empty() && rendered_frames_ + 1 == options_.frames)
            capture();

#if defined(NEKOMOTE_HAS_VULKAN)
        if (options_.backend == Backend::vulkan)
        {
            if (vk_presenter_.present() < 0)
            {
                if (live_mode)
                {
                    recover_desktop_or_graphics(true);
                    next_frame_ = Clock::now() + std::chrono::milliseconds(200);
                    return;
                }
                throw std::runtime_error("cannot present Vulkan frame");
            }
        }
        else
#endif
        {
            (void)::SwapBuffers(dc_);
        }
    }

    ++rendered_frames_;
    last_frame_ = now;
    const auto finished_now = Clock::now();
    if (did_gpu_work)
    {
        const double work_ms =
            std::chrono::duration<double, std::milli>(finished_now - now).count();
        ema_work_ms_ = (ema_work_ms_ <= 0.0) ? work_ms : (ema_work_ms_ * 0.85 + work_ms * 0.15);
    }

    // 自适应帧率调节器：
    // 1. 正常静置或低负载时自动跑满目标屏幕物理刷新率（如 180 Hz，静止帧由分层跳过实现零 GPU 提交）；
    // 2. 拖动外部窗口（保留实时视线跟随）或系统 3D 引擎高负载时，按非对称指数滤波平滑降低目标帧率，
    //    最低不低于用户配置的 min_fps（15~120 FPS，默认 45 FPS），负载消退或松开窗口后平滑回升至屏幕刷新率。
    int effective_fps = 0;
    if (live_mode)
    {
        const int cfg_min = nekomote_wallpaper_min_fps(wallpaper_);
        if (cfg_min < 0)
            throw std::runtime_error("invalid wallpaper minimum FPS");
        const int min_fps = std::clamp(cfg_min, 15, 120);
        const int sys_hz = std::max(output_.refresh_hz, 60);
        const int max_fps = std::max(sys_hz, min_fps);

        const double gpu_pct = static_cast<double>(gpu_sampler_.max_gpu_percent());
        double gpu_pressure = 0.0;
        if (gpu_pct > 55.0)
            gpu_pressure = std::clamp((gpu_pct - 55.0) / 30.0, 0.0, 1.0);

        double drag_pressure = 0.0;
        if (external_movesize_active_.load(std::memory_order_relaxed) &&
            !interactive_button_held_ && !input_shield_.is_button_held())
        {
            const double since_move_s =
                last_cursor_move_tp_.time_since_epoch().count() == 0
                    ? 0.0
                    : std::chrono::duration<double>(finished_now - last_cursor_move_tp_).count();
            drag_pressure =
                (since_move_s < 0.20)
                    ? 1.0
                    : std::clamp(1.0 - (since_move_s - 0.20) * 1.5, 0.35, 1.0);
        }

        const double self_cap_fps =
            (ema_work_ms_ > 0.5) ? (1000.0 / (ema_work_ms_ * 1.25)) : static_cast<double>(max_fps);
        const double pressure = std::max(gpu_pressure, drag_pressure);
        const double raw_target = std::clamp(
            std::min(self_cap_fps, static_cast<double>(max_fps) -
                                       pressure * static_cast<double>(max_fps - min_fps)),
            static_cast<double>(min_fps), static_cast<double>(max_fps));

        if (adaptive_fps_ <= 0.0)
        {
            adaptive_fps_ = raw_target;
        }
        else
        {
            const double tau = (raw_target < adaptive_fps_) ? 0.08 : 0.25;
            const double alpha = 1.0 - std::exp(-std::clamp(dt, 0.001, 0.25) / tau);
            adaptive_fps_ += (raw_target - adaptive_fps_) * alpha;
        }
        adaptive_fps_ =
            std::clamp(adaptive_fps_, static_cast<double>(min_fps), static_cast<double>(max_fps));
        effective_fps = std::clamp(static_cast<int>(std::lround(adaptive_fps_)), min_fps, max_fps);
    }

    if (debug_log_active_)
        maybe_log_debug_heartbeat(effective_fps);
    if (effective_fps > 0)
    {
        const auto period = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / static_cast<double>(effective_fps)));
        next_frame_ += period;
        // 对齐 E-mote (emoteplayer.js) 的余数保相节流算法：单帧轻微超时不丢弃下一拍相位，
        // 仅当落后超过整整一帧周期时才按周期取模对齐，彻底消除 >60 FPS 偶发微超时被腰斩至半帧率的问题。
        if (finished_now > next_frame_)
        {
            const auto behind = finished_now - next_frame_;
            if (behind >= period)
                next_frame_ = finished_now - (behind % period) + period;
        }
    }
    else
    {
        next_frame_ = now;
    }
    if (options_.frames && rendered_frames_ >= options_.frames)
        closed_ = true;
}

void Host::Impl::run()
{
    if (!acquire_single_instance())
        return;

    apply_saved_panel_preferences();

    if (!options_.list_outputs && options_.backend == Backend::opengl)
        nekomote::host_gpu::prepare_opengl(options_.gpu);

    select_initial_output();
    if (options_.list_outputs)
        return;

    active_instance_ = this;
    apply_runtime_qos(false);
    if (options_.frames == 0)
    {
        frame_timer_ = ::CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!frame_timer_)
            frame_timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    create_control_window();
    create_window();
    initialize_wallpaper();
    install_occlusion_hooks();
    setup_tray_icon();

    if (options_.pause_on_session_events && options_.frames == 0)
        session_monitor_ = std::make_unique<nekomote::host_session::Monitor>();
    if (options_.frames == 0 && options_.capture.empty())
        gpu_sampler_.start();

    last_frame_ = next_frame_ = Clock::now();
    Clock::time_point armed_timer_wake{};
    bool timer_armed = false;
    while (!closed_ && !g_stop_requested.load(std::memory_order_acquire))
    {
        MSG msg{};
        for (std::size_t count = 0; count < 1024 && ::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);
             ++count)
        {
            if (msg.message == WM_QUIT)
            {
                closed_ = true;
                break;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            if (closed_)
                break;
        }
        if (closed_ || g_stop_requested.load(std::memory_order_acquire))
            break;

        if (need_desktop_reattach_ ||
            (!wallpaper_ && options_.frames == 0 && options_.capture.empty()))
            recover_desktop_or_graphics(wallpaper_ == nullptr);

        if (!output_present_ && Clock::now() >= next_output_retry_)
            update_output_topology();
        refresh_availability();

        if (!host_unavailable_ && idle_wait_ && !interactive_button_held_ &&
            !input_shield_.is_button_held())
        {
            const auto poll_now = Clock::now();
            if (poll_now >= next_idle_pointer_poll_)
            {
                next_idle_pointer_poll_ = poll_now + std::chrono::milliseconds(40);
                drain_shield_events();
                flush_coalesced_pointer();
            }
        }

        const auto prev_rendered = rendered_frames_;
        tick_frame_if_due();
        if (rendered_frames_ != prev_rendered)
            timer_armed = false;
        input_shield_.set_render_idle(idle_wait_);
        if (!closed_ && options_.frames == 0)
            poll_ui_hardware_requests();

        constexpr DWORD kFrameWaitWakeMask = QS_ALLINPUT & ~static_cast<DWORD>(QS_MOUSEMOVE);
        if (closed_ || HIWORD(::GetQueueStatus(kFrameWaitWakeMask)) != 0)
            continue;

        if (!host_unavailable_ && frame_timer_)
        {
            const auto now_wait = Clock::now();
            const auto target_wake =
                idle_wait_ ? std::min(next_frame_, now_wait + std::chrono::milliseconds(40))
                           : next_frame_;
            const auto remaining_ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(target_wake - now_wait)
                    .count();
            constexpr std::int64_t kSpinLeadNs = 350'000;
            if (idle_wait_)
            {
                if (remaining_ns > 100'000)
                {
                    const auto clamped_ns = std::min<std::int64_t>(remaining_ns, 250'000'000LL);
                    LARGE_INTEGER due{};
                    due.QuadPart = -(clamped_ns / 100);
                    if (::SetWaitableTimer(frame_timer_, &due, 0, nullptr, nullptr, FALSE))
                    {
                        timer_armed = false;
                        (void)::MsgWaitForMultipleObjectsEx(1, &frame_timer_, 250u,
                                                            kFrameWaitWakeMask,
                                                            MWMO_INPUTAVAILABLE);
                    }
                }
                continue;
            }
            if (remaining_ns > kSpinLeadNs + 150'000)
            {
                // 每帧仅设置一次内核等待定时器：若中途被偶发系统广播消息提前唤醒，保持原内核定时器截止点不被重设冲掉。
                if (!timer_armed || armed_timer_wake != target_wake)
                {
                    const auto sleep_ns =
                        std::min<std::int64_t>(remaining_ns - kSpinLeadNs, 250'000'000LL);
                    LARGE_INTEGER due{};
                    due.QuadPart = -(sleep_ns / 100);
                    if (::SetWaitableTimer(frame_timer_, &due, 0, nullptr, nullptr, FALSE))
                    {
                        armed_timer_wake = target_wake;
                        timer_armed = true;
                    }
                }
                const DWORD wait_rc = ::MsgWaitForMultipleObjectsEx(
                    1, &frame_timer_, 250u, kFrameWaitWakeMask, MWMO_INPUTAVAILABLE);
                if (wait_rc == WAIT_OBJECT_0)
                    timer_armed = false;
                continue;
            }
            else if (remaining_ns > 0)
            {
                timer_armed = false;
                while (Clock::now() < target_wake)
                {
                    if (g_stop_requested.load(std::memory_order_relaxed))
                        break;
                    YieldProcessor();
                }
            }
            continue;
        }

        const auto wait_ms =
            std::chrono::ceil<std::chrono::milliseconds>(next_frame_ - Clock::now()).count();
        const DWORD timeout = !host_unavailable_
                                  ? static_cast<DWORD>(std::clamp<std::int64_t>(wait_ms, 0, 250))
                                  : 500u;
        if (timeout > 0)
        {
            (void)::MsgWaitForMultipleObjectsEx(0, nullptr, timeout, kFrameWaitWakeMask,
                                                MWMO_INPUTAVAILABLE);
        }
    }
}

void Host::Impl::wake_if_idle() noexcept
{
    if (idle_wait_)
        next_frame_ = Clock::now();
}

void Host::Impl::tick_frame_if_due()
{
    if (!wallpaper_)
        return;
    if (idle_wait_)
    {
        drain_shield_events();
        if (nekomote_wallpaper_needs_render(wallpaper_) || !nekomote_wallpaper_paused(wallpaper_))
            next_frame_ = Clock::now();
    }

    if (!host_unavailable_ && width_ > 0 && height_ > 0 && Clock::now() >= next_frame_)
    {
        drain_shield_events();
        if (options_.mode == HostMode::mascot && interactive_button_held_)
        {
            if (drag_pointer_dirty_)
            {
                drag_pointer_dirty_ = false;
                POINT pt{};
                if (::GetCursorPos(&pt))
                {
                    last_polled_cursor_ = pt;
                    forward_gaze_position(pt);
                }
            }
        }
        else
        {
            flush_coalesced_pointer();
        }
        render();
    }
}

Host::Host(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Host::~Host() = default;
void Host::run()
{
    impl_->run();
}
} // namespace nekomote::win32
