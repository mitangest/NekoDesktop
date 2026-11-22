#include <nekomote/asset_io/audio.hpp>
#include <nekomote/audio/device.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace nekomote::audio
{
namespace
{
constexpr std::size_t kCommands = 32;
constexpr int kInternalAudioError = -1;

template <typename T>
struct ComPtr
{
    T* ptr{nullptr};
    ~ComPtr()
    {
        reset();
    }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : ptr(std::exchange(other.ptr, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept
    {
        if (this != &other)
        {
            reset();
            ptr = std::exchange(other.ptr, nullptr);
        }
        return *this;
    }
    void reset() noexcept
    {
        if (ptr)
        {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** put() noexcept
    {
        reset();
        return &ptr;
    }
    T* operator->() const noexcept
    {
        return ptr;
    }
    explicit operator bool() const noexcept
    {
        return ptr != nullptr;
    }
};

struct EventHandle
{
    HANDLE handle{nullptr};
    explicit EventHandle(BOOL manual_reset = FALSE)
        : handle(::CreateEventW(nullptr, manual_reset, FALSE, nullptr))
    {
    }
    ~EventHandle()
    {
        if (handle)
            ::CloseHandle(handle);
    }
    EventHandle(const EventHandle&) = delete;
    EventHandle& operator=(const EventHandle&) = delete;
    explicit operator bool() const noexcept
    {
        return handle != nullptr;
    }
};

// WASAPI endpoint change listener: signals the worker when the user switches
// default output devices (e.g. plugging/unplugging headphones).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class EndpointNotification final : public IMMNotificationClient
{
  public:
    explicit EndpointNotification(HANDLE wakeup) noexcept : wakeup_(wakeup) {}

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG next = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0)
            delete this;
        return next;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient))
        {
            *out = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eRender && role == eConsole)
        {
            changed_.store(true, std::memory_order_release);
            if (wakeup_)
                ::SetEvent(wakeup_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override
    {
        return S_OK;
    }

    bool consume_changed() noexcept
    {
        return changed_.exchange(false, std::memory_order_acq_rel);
    }

  private:
    ~EndpointNotification() = default;
    std::atomic<ULONG> ref_count_{1};
    std::atomic<bool> changed_{false};
    HANDLE wakeup_{nullptr};
};
#pragma GCC diagnostic pop

bool is_test_disabled_server() noexcept
{
    if (const char* disable = std::getenv("NEKOMOTE_AUDIO_DISABLE_DEVICE");
        disable && std::string_view(disable) == "1")
        return true;
    if (const char* pulse = std::getenv("PULSE_SERVER");
        pulse && std::string_view(pulse).starts_with("unix:/nekomote-unit-tests/"))
        return true;
    return false;
}
} // namespace

struct Device::Impl
{
    std::shared_ptr<const model::AudioBank> clips;
    struct QueuedCommand
    {
        application::AudioCommand value;
        std::uint64_t epoch;
    };
    std::array<QueuedCommand, kCommands> commands{};
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<bool> requested_pause{false};
    std::atomic<std::size_t> read{0}, write{0};
    std::atomic<bool> quitting{false};
    std::mutex retry_mutex;
    std::condition_variable retry_wakeup;
    std::atomic<DeviceState> state{DeviceState::Connecting};
    std::atomic<float> rms{0};
    std::atomic<float> volume{1.0f};
    std::atomic<int> error{0};

    EventHandle wakeup_event{FALSE};
    EventHandle buffer_event{FALSE};
    std::thread worker;

    // Worker-owned WASAPI playback objects.
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> endpoint;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioClock> clock;
    UINT32 buffer_frames{0};
    const model::AudioClip* clip{nullptr};
    // 播放期按需解码的临时单条语音浮点缓冲；播放结束后立即释放，避免常驻数十 MB 未压缩音频。
    std::vector<float> active_decoded_samples;
    const float* active_samples_data{nullptr};
    std::size_t active_samples_count{0};
    std::size_t sample_offset{0};
    bool started{false};
    bool paused{false};
    bool connected_once{false};

    explicit Impl(std::shared_ptr<const model::AudioBank> data) : clips(std::move(data))
    {
        if (!clips)
            throw std::invalid_argument("null decoded audio bank");
        for (const auto& value : *clips)
        {
            const bool has_pcm = !value.samples.empty();
            const bool has_encoded = !value.encoded_flac.empty() && value.total_frames > 0;
            const std::uint64_t expected_frames =
                has_pcm ? (value.samples.size() / std::max<std::uint32_t>(1u, value.channels))
                        : value.total_frames;
            if (value.sample_rate < 8000 || value.sample_rate > 192000 || value.channels < 1 ||
                value.channels > 2 || (!has_pcm && !has_encoded) ||
                (has_pcm && value.samples.size() % value.channels != 0) ||
                value.rms.size() !=
                    (expected_frames + model::kAudioRmsFrames - 1) / model::kAudioRmsFrames ||
                std::any_of(value.samples.begin(), value.samples.end(),
                            [](float v) { return !std::isfinite(v) || v < -1 || v > 1; }) ||
                std::any_of(value.rms.begin(), value.rms.end(),
                            [](float v) { return !std::isfinite(v) || v < 0 || v > 1; }))
                throw std::invalid_argument("invalid decoded audio bank");
        }
        if (!wakeup_event || !buffer_event)
        {
            fail(static_cast<int>(::GetLastError()));
            return;
        }
        worker = std::thread([this] { run(); });
    }

    ~Impl()
    {
        {
            std::lock_guard lock(retry_mutex);
            quitting.store(true, std::memory_order_release);
        }
        retry_wakeup.notify_one();
        if (wakeup_event)
            ::SetEvent(wakeup_event.handle);
        if (worker.joinable())
            worker.join();
    }

    void fail(int code) noexcept
    {
        error.store(code == 0 ? kInternalAudioError : code, std::memory_order_relaxed);
        rms.store(0, std::memory_order_relaxed);
        state.store(DeviceState::Failed, std::memory_order_release);
        epoch.fetch_add(1, std::memory_order_acq_rel);
    }

    void close_stream() noexcept
    {
        if (client && started)
            (void)client->Stop();
        started = false;
        clock.reset();
        render.reset();
        client.reset();
        buffer_frames = 0;
        clip = nullptr;
        active_samples_data = nullptr;
        active_samples_count = 0;
        std::vector<float>().swap(active_decoded_samples);
        sample_offset = 0;
        rms.store(0, std::memory_order_relaxed);
    }

    bool fill_buffer() noexcept
    {
        if (!client || !render || !clip || !active_samples_data || paused ||
            sample_offset >= active_samples_count)
            return true;
        UINT32 padding = 0;
        const HRESULT hr_pad = client->GetCurrentPadding(&padding);
        if (FAILED(hr_pad))
        {
            fail(static_cast<int>(hr_pad));
            return false;
        }
        if (padding >= buffer_frames)
            return true;
        const UINT32 available_frames = buffer_frames - padding;
        const std::size_t remaining_frames =
            (active_samples_count - sample_offset) / static_cast<std::size_t>(clip->channels);
        const UINT32 frames_to_write = static_cast<UINT32>(
            std::min<std::size_t>(available_frames, remaining_frames));
        if (frames_to_write == 0)
            return true;
        BYTE* dest = nullptr;
        const HRESULT hr_buf = render->GetBuffer(frames_to_write, &dest);
        if (FAILED(hr_buf) || !dest)
        {
            fail(static_cast<int>(hr_buf));
            return false;
        }
        const std::size_t sample_count =
            static_cast<std::size_t>(frames_to_write) * static_cast<std::size_t>(clip->channels);
        const float* src = active_samples_data + sample_offset;
        float* dst_floats = reinterpret_cast<float*>(dest);
        const float vol = volume.load(std::memory_order_relaxed);
        if (std::abs(vol - 1.0f) < 0.001f)
            std::memcpy(dst_floats, src, sample_count * sizeof(float));
        else
        {
            for (std::size_t i = 0; i < sample_count; ++i)
                dst_floats[i] = src[i] * vol;
        }
        const HRESULT hr_rel = render->ReleaseBuffer(frames_to_write, 0);
        if (FAILED(hr_rel))
        {
            fail(static_cast<int>(hr_rel));
            return false;
        }
        sample_offset += sample_count;
        return true;
    }

    void command(application::AudioCommand value) noexcept
    {
        using application::AudioCommandKind;
        if (value.kind == AudioCommandKind::Stop)
        {
            close_stream();
            state.store(DeviceState::Ready, std::memory_order_release);
            return;
        }
        if (value.kind == AudioCommandKind::Play)
        {
            close_stream();
            if (!endpoint || !value.clip.valid() || value.clip.value > clips->size())
            {
                fail(kInternalAudioError);
                return;
            }
            clip = &(*clips)[value.clip.value - 1];
            if (!clip->samples.empty())
            {
                active_samples_data = clip->samples.data();
                active_samples_count = clip->samples.size();
            }
            else if (!clip->encoded_flac.empty())
            {
                auto decoded = asset_io::decode_flac_memory(clip->encoded_flac, false);
                if (!decoded.ok || decoded.clip.samples.empty())
                {
                    close_stream();
                    fail(kInternalAudioError);
                    return;
                }
                active_decoded_samples = std::move(decoded.clip.samples);
                active_samples_data = active_decoded_samples.data();
                active_samples_count = active_decoded_samples.size();
            }
            else
            {
                close_stream();
                fail(kInternalAudioError);
                return;
            }
            (void)::ResetEvent(buffer_event.handle);
            HRESULT hr = endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void**>(client.put()));
            if (FAILED(hr) || !client)
            {
                fail(static_cast<int>(hr));
                return;
            }
            WAVEFORMATEX wfx{};
            wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            wfx.nChannels = static_cast<WORD>(clip->channels);
            wfx.nSamplesPerSec = static_cast<DWORD>(clip->sample_rate);
            wfx.wBitsPerSample = 32;
            wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * sizeof(float));
            wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
            wfx.cbSize = 0;

            // 200 ms shared-mode buffer with OS sample-rate/channel conversion.
            constexpr REFERENCE_TIME kBufferDuration = 2000000;
            const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kBufferDuration, 0, &wfx,
                                    nullptr);
            if (FAILED(hr))
            {
                close_stream();
                fail(static_cast<int>(hr));
                return;
            }
            hr = client->SetEventHandle(buffer_event.handle);
            if (FAILED(hr))
            {
                close_stream();
                fail(static_cast<int>(hr));
                return;
            }
            hr = client->GetBufferSize(&buffer_frames);
            if (FAILED(hr) || buffer_frames == 0)
            {
                close_stream();
                fail(static_cast<int>(hr));
                return;
            }
            hr = client->GetService(__uuidof(IAudioRenderClient),
                                    reinterpret_cast<void**>(render.put()));
            if (FAILED(hr) || !render)
            {
                close_stream();
                fail(static_cast<int>(hr));
                return;
            }
            hr = client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(clock.put()));
            if (FAILED(hr) || !clock)
            {
                close_stream();
                fail(static_cast<int>(hr));
                return;
            }
            if (!paused)
            {
                if (!fill_buffer())
                    return;
                hr = client->Start();
                if (FAILED(hr))
                {
                    close_stream();
                    fail(static_cast<int>(hr));
                    return;
                }
                started = true;
            }
            state.store(paused ? DeviceState::Paused : DeviceState::Playing,
                        std::memory_order_release);
            return;
        }

        paused = value.kind == AudioCommandKind::Pause;
        if (client)
        {
            if (paused && started)
            {
                const HRESULT hr = client->Stop();
                if (FAILED(hr))
                {
                    fail(static_cast<int>(hr));
                    return;
                }
                started = false;
            }
            else if (!paused && !started)
            {
                if (!fill_buffer())
                    return;
                const HRESULT hr = client->Start();
                if (FAILED(hr))
                {
                    fail(static_cast<int>(hr));
                    return;
                }
                started = true;
            }
        }
        if (state.load(std::memory_order_relaxed) == DeviceState::Failed)
            return;
        rms.store(0, std::memory_order_relaxed);
        state.store(client ? (paused ? DeviceState::Paused : DeviceState::Playing)
                           : DeviceState::Ready,
                    std::memory_order_release);
    }

    void observe() noexcept
    {
        if (!client || !clip || paused)
            return;
        if (!fill_buffer())
            return;
        UINT64 freq = 0;
        UINT64 pos = 0;
        const HRESULT hr_f = clock->GetFrequency(&freq);
        const HRESULT hr_p = clock->GetPosition(&pos, nullptr);
        if (FAILED(hr_f) || FAILED(hr_p) || freq == 0)
        {
            if (hr_f == AUDCLNT_E_DEVICE_INVALIDATED || hr_p == AUDCLNT_E_DEVICE_INVALIDATED)
                fail(static_cast<int>(AUDCLNT_E_DEVICE_INVALIDATED));
            return;
        }
        const std::size_t total_frames =
            active_samples_count / static_cast<std::size_t>(clip->channels);
        const auto played_frames = static_cast<std::uint64_t>(
            static_cast<double>(pos) * static_cast<double>(clip->sample_rate) /
            static_cast<double>(freq));

        UINT32 padding = 0;
        const bool drained = sample_offset >= active_samples_count &&
                             SUCCEEDED(client->GetCurrentPadding(&padding)) && padding == 0;
        if (played_frames >= total_frames || drained)
        {
            close_stream();
            state.store(DeviceState::Ready, std::memory_order_release);
            return;
        }
        const std::size_t rms_idx = std::min<std::size_t>(
            static_cast<std::size_t>(played_frames / model::kAudioRmsFrames),
            clip->rms.size() - 1);
        rms.store(clip->rms[rms_idx], std::memory_order_relaxed);
    }

    void run_connection() noexcept
    {
        if (is_test_disabled_server())
        {
            fail(kInternalAudioError);
            return;
        }
        HRESULT hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator),
                                        reinterpret_cast<void**>(enumerator.put()));
        if (FAILED(hr) || !enumerator)
        {
            fail(static_cast<int>(hr));
            return;
        }
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, endpoint.put());
        if (FAILED(hr) || !endpoint)
        {
            enumerator.reset();
            fail(static_cast<int>(hr));
            return;
        }

        auto* notifier = new EndpointNotification(wakeup_event.handle);
        const bool notify_registered =
            SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(notifier));

        connected_once = true;
        std::fputs("[audio] connected (WASAPI)\n", stderr);
        paused = requested_pause.load(std::memory_order_acquire);
        error.store(0, std::memory_order_relaxed);
        state.store(DeviceState::Ready, std::memory_order_release);

        while (!quitting.load(std::memory_order_acquire) &&
               state.load(std::memory_order_acquire) != DeviceState::Failed)
        {
            if (notifier->consume_changed())
            {
                close_stream();
                endpoint.reset();
                if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, endpoint.put())) ||
                    !endpoint)
                {
                    fail(static_cast<int>(AUDCLNT_E_DEVICE_INVALIDATED));
                    break;
                }
                state.store(DeviceState::Ready, std::memory_order_release);
            }

            auto position = read.load(std::memory_order_relaxed);
            const auto end = write.load(std::memory_order_acquire);
            while (position != end)
            {
                const auto queued = commands[position % kCommands];
                if (queued.epoch == epoch.load(std::memory_order_acquire))
                    command(queued.value);
                ++position;
                read.store(position, std::memory_order_release);
                if (state.load(std::memory_order_relaxed) == DeviceState::Failed)
                    break;
            }
            if (state.load(std::memory_order_acquire) == DeviceState::Failed)
                break;

            const bool desired_pause = requested_pause.load(std::memory_order_acquire);
            if (paused != desired_pause)
                command({desired_pause ? application::AudioCommandKind::Pause
                                       : application::AudioCommandKind::Resume,
                         {}});
            if (state.load(std::memory_order_acquire) == DeviceState::Failed)
                break;

            observe();
            if (state.load(std::memory_order_acquire) == DeviceState::Failed ||
                quitting.load(std::memory_order_acquire))
                break;

            if (read.load(std::memory_order_relaxed) != write.load(std::memory_order_acquire))
                continue;

            HANDLE handles[2] = {wakeup_event.handle, buffer_event.handle};
            const DWORD handle_count = (client && !paused) ? 2u : 1u;
            const DWORD timeout_ms = (client && !paused) ? 8u : INFINITE;
            (void)::WaitForMultipleObjects(handle_count, handles, FALSE, timeout_ms);
        }

        close_stream();
        if (notify_registered && enumerator)
            (void)enumerator->UnregisterEndpointNotificationCallback(notifier);
        notifier->Release();
        endpoint.reset();
        enumerator.reset();
    }

    void run() noexcept
    {
        const HRESULT hr_com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool com_initialized = SUCCEEDED(hr_com);

        // 注册 Windows MMCSS 实时音频线程优先级 (Pro Audio)，防止独显跨卡呈现或高频鼠标事件抢占导致音频卡顿。
        using PfnAvSetMm = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        using PfnAvRevertMm = BOOL(WINAPI*)(HANDLE);
        HMODULE avrt = ::LoadLibraryW(L"avrt.dll");
        PfnAvSetMm set_mm = nullptr;
        PfnAvRevertMm revert_mm = nullptr;
        if (avrt)
        {
            FARPROC raw_set = ::GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
            FARPROC raw_rev = ::GetProcAddress(avrt, "AvRevertMmThreadCharacteristics");
            if (raw_set)
                std::memcpy(&set_mm, &raw_set, sizeof(set_mm));
            if (raw_rev)
                std::memcpy(&revert_mm, &raw_rev, sizeof(revert_mm));
        }
        DWORD mmcss_task = 0;
        HANDLE mmcss_handle = set_mm ? set_mm(L"Pro Audio", &mmcss_task) : nullptr;
        if (!mmcss_handle && set_mm)
        {
            mmcss_task = 0;
            mmcss_handle = set_mm(L"Audio", &mmcss_task);
        }
        if (!mmcss_handle)
            (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        unsigned delay = 1;
        bool reported_unavailable = false;
        while (!quitting.load(std::memory_order_acquire))
        {
            connected_once = false;
            state.store(DeviceState::Connecting, std::memory_order_release);
            run_connection();
            if (connected_once)
                delay = 1;
            if (state.load(std::memory_order_relaxed) == DeviceState::Failed &&
                (connected_once || !reported_unavailable))
            {
                std::fprintf(stderr, "[audio] %s (WASAPI error 0x%08x)\n",
                             connected_once ? "disconnected" : "unavailable",
                             static_cast<unsigned>(error.load(std::memory_order_relaxed)));
                reported_unavailable = true;
            }
            if (quitting.load(std::memory_order_acquire))
                break;
            std::unique_lock lock(retry_mutex);
            retry_wakeup.wait_for(lock, std::chrono::seconds(delay),
                                  [this] { return quitting.load(std::memory_order_acquire); });
            delay = std::min(delay * 2, 30u);
        }

        if (mmcss_handle && revert_mm)
            (void)revert_mm(mmcss_handle);
        if (avrt)
            ::FreeLibrary(avrt);
        if (com_initialized)
            ::CoUninitialize();
    }
};

Device::Device(std::shared_ptr<const model::AudioBank> clips)
    : impl_(std::make_unique<Impl>(std::move(clips)))
{
}

Device::~Device() = default;

bool Device::submit(application::AudioCommand command) noexcept
{
    const auto kind = command.kind;
    if (kind != application::AudioCommandKind::Play &&
        kind != application::AudioCommandKind::Stop &&
        kind != application::AudioCommandKind::Pause &&
        kind != application::AudioCommandKind::Resume)
        return false;
    if (kind == application::AudioCommandKind::Play &&
        (!command.clip.valid() || command.clip.value > impl_->clips->size()))
        return false;
    if (kind == application::AudioCommandKind::Pause ||
        kind == application::AudioCommandKind::Resume)
        impl_->requested_pause.store(kind == application::AudioCommandKind::Pause,
                                     std::memory_order_release);
    const auto epoch = impl_->epoch.load(std::memory_order_acquire);
    const auto state = impl_->state.load(std::memory_order_acquire);
    if (!impl_->wakeup_event || state == DeviceState::Failed || state == DeviceState::Connecting)
        return kind == application::AudioCommandKind::Pause ||
               kind == application::AudioCommandKind::Resume;
    const auto position = impl_->write.load(std::memory_order_relaxed);
    if (position - impl_->read.load(std::memory_order_acquire) == kCommands)
        return false;
    impl_->commands[position % kCommands] = {command, epoch};
    impl_->write.store(position + 1, std::memory_order_release);
    ::SetEvent(impl_->wakeup_event.handle);
    return true;
}

Snapshot Device::snapshot() const noexcept
{
    const auto state = impl_->state.load(std::memory_order_acquire);
    return {state, state == DeviceState::Playing ? impl_->rms.load(std::memory_order_relaxed) : 0,
            impl_->error.load(std::memory_order_relaxed)};
}

void Device::set_volume(float v) noexcept
{
    impl_->volume.store(std::clamp(v, 0.0f, 1.0f), std::memory_order_relaxed);
}

} // namespace nekomote::audio
