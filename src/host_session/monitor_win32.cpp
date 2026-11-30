#include <nekomote/host_session/monitor.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wtsapi32.h>

#include <cstdio>
#include <cstring>

namespace nekomote::host_session
{
namespace
{
// {6FE69556-704A-47A0-8F24-C28D936FDA47} GUID_CONSOLE_DISPLAY_STATE
constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
constexpr wchar_t kMonitorWindowClass[] = L"NekoDesktopSessionMonitorWindow";
} // namespace

struct Monitor::Impl
{
    HWND hwnd{nullptr};
    HPOWERNOTIFY power_notify{nullptr};
    bool wts_registered{false};
    bool locked{false};
    bool sleeping{false};
    bool display_off{false};

    static LRESULT CALLBACK wnd_proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) noexcept
    {
        if (msg == WM_NCCREATE)
        {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(window, GWLP_USERDATA,
                                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!self)
            return ::DefWindowProcW(window, msg, wp, lp);

        if (msg == WM_WTSSESSION_CHANGE)
        {
            if (wp == WTS_SESSION_LOCK)
                self->locked = true;
            else if (wp == WTS_SESSION_UNLOCK)
                self->locked = false;
            return 0;
        }
        if (msg == WM_POWERBROADCAST)
        {
            if (wp == PBT_APMSUSPEND)
                self->sleeping = true;
            else if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND)
                self->sleeping = false;
            else if (wp == PBT_POWERSETTINGCHANGE && lp != 0)
            {
                const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (setting->PowerSetting == kGuidConsoleDisplayState &&
                    setting->DataLength >= sizeof(DWORD))
                {
                    DWORD display_state = 1;
                    std::memcpy(&display_state, setting->Data, sizeof(DWORD));
                    // 0 = console display off, 1 = on, 2 = dimmed
                    self->display_off = (display_state == 0);
                }
            }
            return TRUE;
        }
        return ::DefWindowProcW(window, msg, wp, lp);
    }

    Impl()
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Impl::wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kMonitorWindowClass;
        (void)::RegisterClassExW(&wc);

        // 使用 0x0 隐藏顶层工具窗口而非 HWND_MESSAGE，确保能接收 WM_POWERBROADCAST 系统睡眠广播。
        hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kMonitorWindowClass, L"",
                                 WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd)
        {
            std::fputs("[host_session] failed to create Win32 session monitor message window\n",
                       stderr);
            return;
        }
        if (::WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION))
            wts_registered = true;
        else
            std::fputs("[host_session] WTSRegisterSessionNotification unavailable\n", stderr);

        power_notify = ::RegisterPowerSettingNotification(hwnd, &kGuidConsoleDisplayState,
                                                          DEVICE_NOTIFY_WINDOW_HANDLE);
    }

    ~Impl()
    {
        if (power_notify)
            ::UnregisterPowerSettingNotification(power_notify);
        if (wts_registered && hwnd)
            ::WTSUnRegisterSessionNotification(hwnd);
        if (hwnd)
            ::DestroyWindow(hwnd);
    }
};

Monitor::Monitor() : impl_(std::make_unique<Impl>()) {}
Monitor::~Monitor() = default;

bool Monitor::poll()
{
    if (!impl_->hwnd)
        return false;
    MSG msg{};
    while (::PeekMessageW(&msg, impl_->hwnd, 0, 0, PM_REMOVE))
    {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return impl_->locked || impl_->sleeping || impl_->display_off;
}

} // namespace nekomote::host_session
