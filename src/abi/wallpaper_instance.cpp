#include "wallpaper_instance.hpp"

#include <nekomote/application/startup_config.hpp>
#include <nekomote/asset_io/image.hpp>
#include <nekomote/ui/menu.hpp>

#include <nekomote/abi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <thread>

#include "abi_internal.hpp"

namespace nekomote::abi
{
namespace
{

nekomote_error ok_or_set(const application::SessionStatus& status)
{
    if (status)
        return NEKOMOTE_OK;
    switch (status.error)
    {
        case application::SessionError::InvalidInput:
            return NEKOMOTE_ERROR_INVALID_INPUT;
        case application::SessionError::InvalidReaction:
            return NEKOMOTE_ERROR_INVALID_REACTION;
        case application::SessionError::Busy:
            return NEKOMOTE_ERROR_BUSY;
        case application::SessionError::InputUnavailable:
            return NEKOMOTE_ERROR_INPUT_UNAVAILABLE;
        case application::SessionError::EventQueueFull:
            return NEKOMOTE_ERROR_EVENT_QUEUE_FULL;
        case application::SessionError::Playback:
            return NEKOMOTE_ERROR_PLAYBACK;
        case application::SessionError::Faulted:
            return NEKOMOTE_ERROR_FAULTED;
        case application::SessionError::None:
            return NEKOMOTE_OK;
    }
    return NEKOMOTE_ERROR_FAULTED;
}

} // namespace

WallpaperInstance::WallpaperInstance(render_gl::GlLoader loader) : loader_(loader)
{
    controller_cfg_.pointer = application::PointerScope::LocalSurface;
    controller_cfg_.audio = application::AudioMode::Disabled;
}

#if defined(NEKOMOTE_HAS_VULKAN)
WallpaperInstance::WallpaperInstance(const render_vk::DeviceContext& ctx)
    : backend_(WallpaperBackend::Vulkan), vk_ctx_(ctx)
{
    controller_cfg_.pointer = application::PointerScope::LocalSurface;
    controller_cfg_.audio = application::AudioMode::Disabled;
}

nekomote_error WallpaperInstance::set_vk_target(render_vk::Target target)
{
    vk_target_set_ = false;
    if (backend_ != WallpaperBackend::Vulkan)
    {
        set_error(NEKOMOTE_ERROR_UNSUPPORTED, "Vulkan target on OpenGL wallpaper");
        return NEKOMOTE_ERROR_UNSUPPORTED;
    }
    if (!target.commands || !target.image_view || target.width <= 0 || target.height <= 0 ||
        target.width != output_width_ || target.height != output_height_)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid Vulkan target handles or output size");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    if (!vk_target_set_ || vk_target_.image_view != target.image_view ||
        vk_target_.width != target.width || vk_target_.height != target.height)
        presentation_dirty_ = true;
    vk_target_ = target;
    vk_target_set_ = true;
    return NEKOMOTE_OK;
}
#endif

WallpaperInstance::~WallpaperInstance()
{
    flush_deferred_config_save();
    retire_audio_device();
    for (auto& task : retired_audio_tasks_)
    {
        if (task.valid())
            task.wait();
    }
    retired_audio_tasks_.clear();
    reset_gpu_resources();
}

nekomote_error WallpaperInstance::set_config_path(const std::filesystem::path& path)
{
    if (path.empty() || !path.has_filename() || path.filename() == "." || path.filename() == "..")
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "config path must name a file");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    if (config_path_locked_)
    {
        set_error(NEKOMOTE_ERROR_BUSY, "config path is locked after asset setup begins");
        return NEKOMOTE_ERROR_BUSY;
    }
    std::error_code ec;
    auto resolved = std::filesystem::absolute(path, ec);
    if (ec)
    {
        set_error(NEKOMOTE_ERROR_IO, "cannot resolve config path");
        return NEKOMOTE_ERROR_IO;
    }
    config_path_override_ = std::move(resolved);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_assets_dir(const std::filesystem::path& dir)
{
    config_path_locked_ = true;
    assets_dir_ = dir;
    if (!controller_.scan_assets(dir))
    {
        if (!controller_.catalog().version_error.empty())
        {
            error_string_ = controller_.catalog().version_error;
            set_error(NEKOMOTE_ERROR_INVALID_INPUT, error_string_.c_str());
            return NEKOMOTE_ERROR_INVALID_INPUT;
        }
        error_string_ = "no characters found in " + dir.string();
        set_error(NEKOMOTE_ERROR_NOT_FOUND, error_string_.c_str());
        return NEKOMOTE_ERROR_NOT_FOUND;
    }
    assets_scanned_ = true;
    panel_.text_ready = false;
    const auto config_path = config_path_override_.empty()
                                 ? application::default_panel_config_path()
                                 : config_path_override_;
    controller_.load_config(config_path);
    auto& config = controller_.config();
    panel_.volume = config.volume;
    if (!mute_forced_)
    {
        panel_.muted = config.mute;
        controller_cfg_.mute = config.mute;
        controller_cfg_.audio =
            config.mute ? application::AudioMode::Disabled : application::AudioMode::Device;
    }
    panel_.fps_limit = config.fps;
    panel_.min_fps = config.min_fps;
    panel_.min_fps_dragging = false;
    panel_.locked = config.lock_transform;
    panel_.icon = {};
    panel_.sidebar = {};
    if (config.icon_position_saved)
    {
        panel_.icon.x = config.icon_x;
        panel_.icon.y = config.icon_y;
        panel_.icon.initialized = true;
    }
    if (config.sidebar_position_saved && config.sidebar_free)
    {
        panel_.sidebar.x = config.sidebar_x;
        panel_.sidebar.y = config.sidebar_y;
        panel_.sidebar.is_free = true;
    }
    if (config.character.empty())
        config.character = controller_.catalog().characters.front().name;
    config.fit = true;
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_no_save(bool value)
{
    controller_.set_no_save(value);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_muted(bool value)
{
    mute_forced_ = true;
    if (panel_.muted != value)
        presentation_dirty_ = true;
    panel_.muted = value;
    controller_cfg_.mute = value;
    controller_cfg_.audio =
        value ? application::AudioMode::Disabled : application::AudioMode::Device;
    if (value)
        retire_audio_device();
    else
    {
        if (!audio_device_ && audio_clips_ && !audio_clips_->empty())
        {
            auto device = std::make_unique<audio::Device>(audio_clips_);
            device->set_volume(panel_.volume);
            audio_device_ = std::move(device);
        }
        else if (audio_device_)
        {
            audio_device_->set_volume(panel_.volume);
        }
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_volume(float value)
{
    if (!std::isfinite(value) || value < 0.0f || value > 1.0f)
        return NEKOMOTE_ERROR_INVALID_INPUT;
    if (std::abs(panel_.volume - value) > 0.0001f)
        presentation_dirty_ = true;
    panel_.volume = value;
    controller_.config().volume = value;
    if (audio_device_)
        audio_device_->set_volume(panel_.muted ? 0.0f : panel_.volume);
    if (!controller_.no_save() && !controller_.config_path().empty())
        controller_.save_config(controller_.config_path());
    return NEKOMOTE_OK;
}

float WallpaperInstance::volume() const noexcept
{
    return panel_.volume;
}

nekomote_error WallpaperInstance::set_seed(std::uint32_t seed)
{
    controller_cfg_.seed = seed;
    deterministic_seed_set_ = (seed != 0U);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_output_size(int width, int height)
{
    if (width < 0 || height < 0)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "negative output size");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    if (width != output_width_ || height != output_height_)
        vk_target_set_ = false;
#endif
    output_width_ = width;
    output_height_ = height;
    presentation_dirty_ = true;
    controller_.set_output_size(width, height);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_paused(bool paused)
{
    if (paused_ != paused)
        fps_overlay_.reset();
    paused_ = paused;
    if (paused)
    {
        primary_button_down_ = false;
        panel_.volume_dragging = false;
        panel_.min_fps_dragging = false;
        ui_context_.cancel_pointer_input();
        flush_deferred_config_save();
    }
    presentation_dirty_ = true;
    controller_.set_paused(paused);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_output_available(bool available)
{
    if (output_unavailable_ != !available)
        fps_overlay_.reset();
    output_unavailable_ = !available;
    if (!available)
    {
        primary_button_down_ = false;
        panel_.volume_dragging = false;
        panel_.min_fps_dragging = false;
        ui_context_.cancel_pointer_input();
        flush_deferred_config_save();
    }
    else
    {
        note_user_interaction();
    }
    presentation_dirty_ = true;
    controller_.set_output_unavailable(output_unavailable_);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_ui_open(bool open)
{
    if (!open)
    {
        panel_.volume_dragging = false;
        panel_.min_fps_dragging = false;
    }
    if (panel_.sidebar.open != open)
    {
        panel_.sidebar.open = open;
        presentation_dirty_ = true;
        note_user_interaction();
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_transparent_background(bool transparent)
{
    if (transparent_background_ != transparent)
    {
        transparent_background_ = transparent;
        presentation_dirty_ = true;
    }
    return NEKOMOTE_OK;
}

void WallpaperInstance::set_render_target_fbo(std::uint32_t fbo)
{
    if (render_target_fbo_ != fbo)
        presentation_dirty_ = true;
    render_target_fbo_ = fbo;
}

void WallpaperInstance::reset_gpu_resources()
{
    fps_overlay_.reset();
#if defined(NEKOMOTE_HAS_VULKAN)
    vk_target_set_ = false;
#endif
    if (backend_ == WallpaperBackend::OpenGL)
    {
        renderer_.reset();
        previous_renderer_.reset();
        background_renderer_.reset();
        ui_renderer_.destroy_icon(panel_.icon_texture);
        ui_renderer_.reset();
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    else
    {
        vk_renderer_.reset();
        vk_previous_renderer_.reset();
        vk_background_renderer_.reset();
        vk_ui_renderer_.destroy_icon(panel_.icon_texture);
        vk_ui_renderer_.reset();
        layered_vk_.reset();
    }
#endif
    panel_.ui_ready = false;
    panel_.icon_texture = 0;
    presentation_dirty_ = true;
    last_render_width_ = 0;
    last_render_height_ = 0;
    hit_bbox_revision_ = 0;
    subtick_.reset();
}

nekomote_error WallpaperInstance::load_initial()
{
    if (!assets_scanned_)
    {
        error_string_ = "assets not scanned";
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, error_string_.c_str());
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    const auto& catalog = controller_.catalog();
    const auto* initial = catalog.find_character(controller_.config().character);
    if (!initial)
        initial = &catalog.characters.front();
    int initial_index = static_cast<int>(initial - catalog.characters.data());
    auto candidate = controller_.load_initial(initial_index, controller_cfg_);
    if (!candidate.ok)
    {
        error_string_ = candidate.error;
        set_error(NEKOMOTE_ERROR_FAULTED, error_string_.c_str());
        return NEKOMOTE_ERROR_FAULTED;
    }
    finish_candidate_gpu(candidate);
    create_audio_device(candidate);
    controller_.install_initial(std::move(candidate));
    if (output_width_ > 0 && output_height_ > 0)
        controller_.set_output_size(output_width_, output_height_);
    if (!controller_.config().background.empty())
    {
        const auto* bg = catalog.find_background(controller_.config().background);
        if (bg)
        {
            int bg_index = static_cast<int>(bg - catalog.backgrounds.data());
            apply_background(controller_.background_path(bg_index), 0, bg_index);
        }
    }
    initialized_ = true;
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::load_model(const std::filesystem::path& model_path,
                                             const std::filesystem::path& session_path)
{
    application::CharacterEntry temp_entry{model_path.stem().string(), model_path, session_path,
                                           model_path.parent_path()};
    auto candidate = controller_.load_initial(temp_entry, controller_cfg_);
    if (!candidate.ok)
    {
        error_string_ = candidate.error;
        set_error(NEKOMOTE_ERROR_FAULTED, error_string_.c_str());
        return NEKOMOTE_ERROR_FAULTED;
    }
    finish_candidate_gpu(candidate);
    create_audio_device(candidate);
    controller_.install_initial(std::move(candidate));
    if (output_width_ > 0 && output_height_ > 0)
    {
        controller_.set_output_size(output_width_, output_height_);
        controller_.prepare_frame();
    }
    initialized_ = true;
    presentation_dirty_ = true;
    return NEKOMOTE_OK;
}

void WallpaperInstance::finish_candidate_gpu(const application::CandidateCpu& candidate)
{
    const auto& scene = candidate.program->playback().scene();
    const auto capacity = scene.frame_capacity();
    // Complete all potentially failing GPU work while the active model remains
    // intact. The host has waited for its previous submission before this call.
    if (output_width_ > 0 && output_height_ > 0)
    {
        if (!candidate.instance->set_output_size(output_width_, output_height_) ||
            !candidate.instance->prepare_frame())
            throw std::runtime_error("candidate frame preparation failed");
    }
    const bool switching = controller_.switch_state() == application::SwitchState::Pending;
    if (backend_ == WallpaperBackend::OpenGL)
    {
        auto next = renderer_ ? std::make_unique<render_gl::Renderer>(renderer_->create_peer())
                              : std::make_unique<render_gl::Renderer>(loader_);
        next->reserve({capacity.vertices, capacity.indices, capacity.commands,
                       scene.textures().size(), capacity.mask_commands, capacity.masks});
        for (const auto& tex : candidate.textures)
        {
            if (tex.is_bc7)
            {
                auto decoded = asset_io::decode_bc7_to_rgba8(tex.bc7);
                TextureRegion gl_region = tex.region;
                if (gl_region.source_width > 0 &&
                    (decoded.width > gl_region.source_width ||
                     decoded.height > gl_region.source_height))
                {
                    gl_region.source_width = std::max(gl_region.source_width, decoded.width);
                    gl_region.source_height = std::max(gl_region.source_height, decoded.height);
                }
                next->upload_texture(tex.id, decoded, gl_region);
            }
            else
            {
                next->upload_texture(tex.id, tex.image, tex.region);
            }
        }
        if (output_width_ > 0 && output_height_ > 0)
        {
            next->prepare(candidate.instance->frame());
            next->resize_output(output_width_, output_height_);
        }
        std::unique_ptr<render_gl::Renderer> empty_background;
        if (!background_renderer_)
        {
            empty_background = std::make_unique<render_gl::Renderer>(next->create_peer());
            empty_background->reserve({8, 12, 2, 2});
        }
        if (switching)
            previous_renderer_ = std::move(renderer_);
        renderer_ = std::move(next);
        if (empty_background)
            background_renderer_ = std::move(empty_background);
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    else
    {
        auto next = vk_renderer_
                        ? std::make_unique<render_vk::Renderer>(vk_renderer_->create_peer())
                        : std::make_unique<render_vk::Renderer>(vk_ctx_);
        next->reserve({capacity.vertices, capacity.indices, capacity.commands,
                       scene.textures().size(), capacity.mask_commands, capacity.masks});
        // 将角色全部图集纹理合并至单次 Vulkan 命令提交与围栏等待，消除多纹理串行 WDDM 提交阻塞。
        if (!candidate.textures.empty())
        {
            next->begin_upload_batch();
            try
            {
                const bool hw_bc7 = next->supports_bc7();
                for (const auto& tex : candidate.textures)
                {
                    if (tex.is_bc7 && hw_bc7)
                    {
                        next->upload_bc7_texture(tex.id, tex.bc7, tex.region);
                    }
                    else if (tex.is_bc7)
                    {
                        auto decoded = asset_io::decode_bc7_to_rgba8(tex.bc7);
                        TextureRegion fallback_region = tex.region;
                        if (fallback_region.source_width > 0 &&
                            (decoded.width > fallback_region.source_width ||
                             decoded.height > fallback_region.source_height))
                        {
                            fallback_region.source_width =
                                std::max(fallback_region.source_width, decoded.width);
                            fallback_region.source_height =
                                std::max(fallback_region.source_height, decoded.height);
                        }
                        next->upload_texture(tex.id, decoded, fallback_region);
                    }
                    else
                    {
                        next->upload_texture(tex.id, tex.image, tex.region);
                    }
                }
                next->end_upload_batch();
            }
            catch (...)
            {
                next->abort_upload_batch();
                throw;
            }
        }
        if (output_width_ > 0 && output_height_ > 0)
        {
            next->prepare(candidate.instance->frame());
            next->resize_output(output_width_, output_height_);
        }
        std::unique_ptr<render_vk::Renderer> empty_background;
        if (!vk_background_renderer_)
        {
            empty_background = std::make_unique<render_vk::Renderer>(next->create_peer());
            empty_background->reserve({8, 12, 2, 2});
        }
        if (switching)
            vk_previous_renderer_ = std::move(vk_renderer_);
        vk_renderer_ = std::move(next);
        if (empty_background)
            vk_background_renderer_ = std::move(empty_background);
    }
#endif
    last_render_width_ = 0;
    last_render_height_ = 0;
    hit_bbox_revision_ = 0;
    subtick_.reset();
}

void WallpaperInstance::retire_audio_device() noexcept
{
    // 先回收已完成的旧音频设备销毁任务，再将当前音频工作线程的停流/COM 反注册移交后台异步执行，
    // 彻底消除切换角色时 worker.join() 与 WASAPI COM 调用阻塞 Win32 桌面 UI 线程。
    retired_audio_tasks_.erase(
        std::remove_if(retired_audio_tasks_.begin(), retired_audio_tasks_.end(),
                       [](const std::future<void>& task)
                       {
                           return !task.valid() ||
                                  task.wait_for(std::chrono::seconds(0)) ==
                                      std::future_status::ready;
                       }),
        retired_audio_tasks_.end());
    if (!audio_device_)
        return;
    try
    {
        auto old_device = std::move(audio_device_);
        retired_audio_tasks_.push_back(
            std::async(std::launch::async, [dev = std::move(old_device)]() mutable { dev.reset(); }));
    }
    catch (...)
    {
        audio_device_.reset();
    }
}

void WallpaperInstance::create_audio_device(application::CandidateCpu& candidate)
{
    if (controller_cfg_.audio != application::AudioMode::Device)
        return;
    if (candidate.audio_clips.empty())
    {
        retire_audio_device();
        audio_clips_.reset();
        return;
    }
#ifdef _WIN32
    // 保留轻量级内存 FLAC 字节流与预计算口型 RMS，立即释放数十 MB 的常驻浮点 PCM 缓冲。
    for (auto& clip : candidate.audio_clips)
    {
        if (!clip.encoded_flac.empty() && clip.channels > 0)
        {
            if (clip.total_frames == 0)
                clip.total_frames = clip.samples.size() / clip.channels;
            std::vector<float>().swap(clip.samples);
        }
    }
#endif
    auto next_clips = std::make_shared<const model::AudioBank>(std::move(candidate.audio_clips));
    auto device = std::make_unique<audio::Device>(next_clips);
    device->set_volume(panel_.muted ? 0.0f : panel_.volume);
    retire_audio_device();
    audio_clips_ = std::move(next_clips);
    audio_device_ = std::move(device);
}

void WallpaperInstance::apply_background(const std::filesystem::path& path, double fade_duration,
                                         int bg_index)
{
    auto new_image = asset_io::load_background_texture(path);
    if (!new_image.ok)
    {
        error_string_ = new_image.error;
        return;
    }
    const auto resolve_bg_dims = [](const asset_io::TextureAssetResult& tex) -> std::pair<int, int>
    {
        const int w = tex.region.source_width > 0
                          ? tex.region.source_width
                          : (tex.is_bc7 ? tex.bc7.width : tex.rgba.width);
        const int h = tex.region.source_height > 0
                          ? tex.region.source_height
                          : (tex.is_bc7 ? tex.bc7.height : tex.rgba.height);
        return {w, h};
    };
    const auto upload_gl_bg = [](render_gl::Renderer& r, TextureId id,
                                 const asset_io::TextureAssetResult& tex)
    {
        if (tex.is_bc7)
        {
            auto decoded = asset_io::decode_bc7_to_rgba8(tex.bc7);
            TextureRegion gl_region = tex.region;
            if (gl_region.source_width > 0 &&
                (decoded.width > gl_region.source_width || decoded.height > gl_region.source_height))
            {
                gl_region.source_width = std::max(gl_region.source_width, decoded.width);
                gl_region.source_height = std::max(gl_region.source_height, decoded.height);
            }
            r.upload_texture(id, decoded, gl_region);
        }
        else
        {
            r.upload_texture(id, tex.rgba);
        }
    };
#if defined(NEKOMOTE_HAS_VULKAN)
    const auto upload_vk_bg = [](render_vk::Renderer& r, TextureId id,
                                 const asset_io::TextureAssetResult& tex)
    {
        if (tex.is_bc7 && r.supports_bc7())
        {
            r.upload_bc7_texture(id, tex.bc7, tex.region);
        }
        else if (tex.is_bc7)
        {
            auto decoded = asset_io::decode_bc7_to_rgba8(tex.bc7);
            TextureRegion vk_region = tex.region;
            if (vk_region.source_width > 0 &&
                (decoded.width > vk_region.source_width || decoded.height > vk_region.source_height))
            {
                vk_region.source_width = std::max(vk_region.source_width, decoded.width);
                vk_region.source_height = std::max(vk_region.source_height, decoded.height);
            }
            r.upload_texture(id, decoded, vk_region);
        }
        else
        {
            r.upload_texture(id, tex.rgba);
        }
    };
#endif

    const auto [new_w, new_h] = resolve_bg_dims(new_image);
    if (!controller_.has_background() || fade_duration <= 0 || paused_)
    {
        const TextureId id{1};
        if (backend_ == WallpaperBackend::OpenGL)
        {
            auto next = std::make_unique<render_gl::Renderer>(renderer_->create_peer());
            next->reserve({8, 12, 2, 2});
            upload_gl_bg(*next, id, new_image);
            background_renderer_ = std::move(next);
        }
#if defined(NEKOMOTE_HAS_VULKAN)
        else
        {
            auto next = std::make_unique<render_vk::Renderer>(vk_renderer_->create_peer());
            next->reserve({8, 12, 2, 2});
            upload_vk_bg(*next, id, new_image);
            vk_background_renderer_ = std::move(next);
        }
#endif
        controller_.confirm_background(bg_index, id, id, new_w, new_h, 0);
        current_background_id_ = id;
        current_background_width_ = new_w;
        current_background_height_ = new_h;
        current_background_path_ = path;
        return;
    }
    auto old_image = asset_io::load_background_texture(current_background_path_);
    if (!old_image.ok)
    {
        error_string_ = old_image.error;
        return;
    }
    const TextureId old_id{1}, new_id{2};
    if (backend_ == WallpaperBackend::OpenGL)
    {
        auto next = std::make_unique<render_gl::Renderer>(renderer_->create_peer());
        next->reserve({8, 12, 2, 2});
        upload_gl_bg(*next, old_id, old_image);
        upload_gl_bg(*next, new_id, new_image);
        background_renderer_ = std::move(next);
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    else
    {
        auto next = std::make_unique<render_vk::Renderer>(vk_renderer_->create_peer());
        next->reserve({8, 12, 2, 2});
        next->begin_upload_batch();
        try
        {
            upload_vk_bg(*next, old_id, old_image);
            upload_vk_bg(*next, new_id, new_image);
            next->end_upload_batch();
        }
        catch (...)
        {
            next->abort_upload_batch();
            throw;
        }
        vk_background_renderer_ = std::move(next);
    }
#endif
    controller_.confirm_background(bg_index, old_id, new_id, new_w, new_h, fade_duration);
    current_background_id_ = new_id;
    current_background_width_ = new_w;
    current_background_height_ = new_h;
    current_background_path_ = path;
}

void WallpaperInstance::handle_switch_poll()
{
    if (controller_.switch_state() != application::SwitchState::Pending)
        return;
    auto candidate_opt = controller_.poll_candidate();
    if (!candidate_opt)
        return;
    presentation_dirty_ = true;
    if (!candidate_opt->ok)
    {
        controller_.reject_candidate(candidate_opt->error);
        return;
    }
    try
    {
        const int bg_index = controller_.current_background_index();
        const bool keep_background = controller_.has_background();
        finish_candidate_gpu(*candidate_opt);
        create_audio_device(*candidate_opt);
        controller_.confirm_candidate(std::move(*candidate_opt));
        if (keep_background)
            controller_.confirm_background(bg_index, current_background_id_, current_background_id_,
                                           current_background_width_, current_background_height_,
                                           0);
        if (controller_.config().fit && output_width_ > 0 && output_height_ > 0)
        {
            controller_.prepare_frame();
            controller_.fit_to_output(output_width_, output_height_);
        }
        if (output_width_ > 0 && output_height_ > 0)
        {
            controller_.set_output_size(output_width_, output_height_);
            controller_.prepare_frame();
            if (backend_ == WallpaperBackend::OpenGL)
            {
                renderer_->prepare(controller_.current_instance()->frame());
                renderer_->resize_output(output_width_, output_height_);
                if (controller_.has_background())
                {
                    background_renderer_->prepare(
                        controller_.current_instance()->background_frame());
                    background_renderer_->resize_output(output_width_, output_height_);
                }
            }
#if defined(NEKOMOTE_HAS_VULKAN)
            else
            {
                vk_renderer_->prepare(controller_.current_instance()->frame());
                vk_renderer_->resize_output(output_width_, output_height_);
                if (controller_.has_background())
                {
                    vk_background_renderer_->prepare(
                        controller_.current_instance()->background_frame());
                    vk_background_renderer_->resize_output(output_width_, output_height_);
                }
            }
#endif
        }
        controller_.set_paused(paused_);
        controller_.set_minimized(minimized_);
        controller_.set_output_unavailable(output_unavailable_);
    }
    catch (const std::exception& error)
    {
        controller_.reject_candidate(error.what());
    }
}

void WallpaperInstance::handle_background_poll()
{
    auto bg_req = controller_.poll_background();
    if (!bg_req)
        return;
    presentation_dirty_ = true;
    if (bg_req->action == application::BackgroundAction::Switch)
        apply_background(bg_req->path, bg_req->fade_duration, bg_req->background_index);
    else if (bg_req->action == application::BackgroundAction::Clear)
    {
        controller_.confirm_background_clear();
        background_renderer_.reset();
#if defined(NEKOMOTE_HAS_VULKAN)
        vk_background_renderer_.reset();
#endif
        current_background_id_ = {};
        current_background_width_ = current_background_height_ = 0;
        current_background_path_.clear();
    }
}

nekomote_error WallpaperInstance::advance(double dt)
{
#if defined(NEKOMOTE_HAS_VULKAN)
    vk_target_set_ = false;
#endif
    if (!std::isfinite(dt) || dt < 0)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid wallpaper delta");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    if (!initialized_)
        return NEKOMOTE_OK;
    handle_switch_poll();
    if (controller_.switch_state() == application::SwitchState::Idle && previous_renderer_)
        previous_renderer_.reset();
#if defined(NEKOMOTE_HAS_VULKAN)
    if (controller_.switch_state() == application::SwitchState::Idle && vk_previous_renderer_)
        vk_previous_renderer_.reset();
#endif
    handle_background_poll();
    if (output_width_ <= 0 || output_height_ <= 0 || minimized_)
        return NEKOMOTE_OK;
    // Audio availability never gates animation. Expired commands are consumed even
    // while muted/disconnected; reconnect starts with future reactions only.
    while (const auto audio_command = controller_.pop_audio_command())
        if (audio_device_)
            (void)audio_device_->submit(*audio_command);
    if (audio_device_)
        audio_device_->set_volume(panel_.muted ? 0.0f : panel_.volume);
    controller_.set_audio_level(audio_device_ ? audio_device_->snapshot().rms : 0.0f);
    controller_.advance(dt);
    if (deferred_config_save_ && !panel_.volume_dragging && !panel_.min_fps_dragging &&
        std::chrono::steady_clock::now() >= deferred_save_deadline_)
    {
        flush_deferred_config_save();
    }
    return check_session();
}

void WallpaperInstance::flush_deferred_config_save() noexcept
{
    if (!deferred_config_save_)
        return;
    deferred_config_save_ = false;
    if (!controller_.no_save() && !controller_.config_path().empty())
    {
        try
        {
            controller_.save_config(controller_.config_path());
        }
        catch (...)
        {
        }
    }
}

void WallpaperInstance::note_user_interaction() noexcept
{
    last_interaction_time_ = std::chrono::steady_clock::now();
}

nekomote_error WallpaperInstance::check_session()
{
    const auto status = controller_.last_error();
    if (status)
        return NEKOMOTE_OK;
    error_string_ = "session failure";
    return ok_or_set(status);
}

RenderFrame WallpaperInstance::interpolate_character_frame(
    const application::SessionInstance* inst, RenderFrame raw)
{
    const bool smooth_live =
        !paused_ && !minimized_ && !output_unavailable_ && controller_cfg_.seed == 0;
    if (!inst || !smooth_live || raw.vertices.empty())
    {
        subtick_.reset();
        return raw;
    }

    const auto prims = inst->playback().frame_primitives();
    const auto capture_current = [&]()
    {
        subtick_.curr_vertices.assign(raw.vertices.begin(), raw.vertices.end());
        std::size_t max_node = 0;
        for (const auto& p : prims)
            if (p.node.value > max_node)
                max_node = p.node.value;
        if (subtick_.curr_nodes.size() <= max_node)
            subtick_.curr_nodes.resize(max_node + 1U);
        std::fill(subtick_.curr_nodes.begin(), subtick_.curr_nodes.end(),
                  SubtickInterpolator::NodeSlice{});
        for (const auto& p : prims)
        {
            if (p.vertex_count > 0 &&
                static_cast<std::size_t>(p.first_vertex) + p.vertex_count <=
                    subtick_.curr_vertices.size())
            {
                subtick_.curr_nodes[p.node.value] = {p.first_vertex, p.vertex_count};
            }
        }
    };

    const std::uint64_t tick = inst->playback().tick_count();
    const Vec2 cur_origin = controller_.origin();
    const float cur_scale = controller_.scale();

    // 按场景节点 ID (NodeId) 独立匹配前后帧顶点段：眨眼/口型切换触发的 Alpha 裁剪索引重建、
    // 局部图层显隐或左右深度重排均不会打断全身其余网格的亚帧插值，彻底根除移动与互动期抽搐。
    if (!subtick_.initialized || subtick_.session != inst || cur_scale != subtick_.last_scale)
    {
        subtick_.session = inst;
        subtick_.last_tick = tick;
        subtick_.last_source_revision = raw.revision;
        subtick_.last_origin = cur_origin;
        subtick_.last_scale = cur_scale;
        capture_current();
        subtick_.prev_vertices = subtick_.curr_vertices;
        subtick_.prev_nodes = subtick_.curr_nodes;
        subtick_.initialized = true;
    }
    else if (tick != subtick_.last_tick)
    {
        const bool origin_moved =
            (cur_origin.x != subtick_.last_origin.x || cur_origin.y != subtick_.last_origin.y);
        const float dx = controller_.mirror() ? -(cur_origin.x - subtick_.last_origin.x)
                                              : (cur_origin.x - subtick_.last_origin.x);
        const float dy = cur_origin.y - subtick_.last_origin.y;
        if (tick > subtick_.last_tick && tick <= subtick_.last_tick + 3U)
        {
            std::swap(subtick_.prev_vertices, subtick_.curr_vertices);
            std::swap(subtick_.prev_nodes, subtick_.curr_nodes);
            // 交互拖拽角色跨越 60Hz 作者帧边界时，同步平移上一作者帧基准坐标，消除 60Hz 锯齿回弹并保留发丝/衣摆亚帧插值。
            if (origin_moved)
            {
                for (auto& v : subtick_.prev_vertices)
                {
                    v.x += dx;
                    v.y += dy;
                }
            }
            capture_current();
        }
        else
        {
            capture_current();
            subtick_.prev_vertices = subtick_.curr_vertices;
            subtick_.prev_nodes = subtick_.curr_nodes;
        }
        subtick_.last_tick = tick;
        subtick_.last_source_revision = raw.revision;
        subtick_.last_origin = cur_origin;
    }
    else if (cur_origin.x != subtick_.last_origin.x || cur_origin.y != subtick_.last_origin.y)
    {
        // 非 60Hz tick 期间的交互拖拽平移：同步平移上一帧缓存并更新当前帧精确坐标，消除累积浮点误差且不打断亚帧插值。
        const float dx = controller_.mirror() ? -(cur_origin.x - subtick_.last_origin.x)
                                              : (cur_origin.x - subtick_.last_origin.x);
        const float dy = cur_origin.y - subtick_.last_origin.y;
        for (auto& v : subtick_.prev_vertices)
        {
            v.x += dx;
            v.y += dy;
        }
        capture_current();
        subtick_.last_origin = cur_origin;
        subtick_.last_source_revision = raw.revision;
    }
    else if (raw.revision != subtick_.last_source_revision)
    {
        // 点击触发动作或重置状态引起的同 tick 姿态突变：立即对齐至最新顶点。
        capture_current();
        subtick_.prev_vertices = subtick_.curr_vertices;
        subtick_.prev_nodes = subtick_.curr_nodes;
        subtick_.last_source_revision = raw.revision;
    }

    subtick_.blended_vertices.assign(subtick_.curr_vertices.begin(), subtick_.curr_vertices.end());
    const float alpha = inst->playback().subtick_alpha();
    const float inv = 1.0f - alpha;
    for (const auto& p : prims)
    {
        if (p.vertex_count == 0 || p.node.value >= subtick_.prev_nodes.size())
            continue;
        const auto prev_sl = subtick_.prev_nodes[p.node.value];
        if (prev_sl.count == 0 ||
            static_cast<std::size_t>(prev_sl.offset) + prev_sl.count >
                subtick_.prev_vertices.size() ||
            static_cast<std::size_t>(p.first_vertex) + p.vertex_count >
                subtick_.curr_vertices.size())
        {
            continue;
        }
        if (prev_sl.count == p.vertex_count)
        {
            for (std::uint32_t k = 0; k < p.vertex_count; ++k)
            {
                const auto& a = subtick_.prev_vertices[prev_sl.offset + k];
                const auto& b = subtick_.curr_vertices[p.first_vertex + k];
                if (std::abs(a.u - b.u) <= 1e-6f && std::abs(a.v - b.v) <= 1e-6f)
                {
                    subtick_.blended_vertices[p.first_vertex + k] = {
                        a.x * inv + b.x * alpha,
                        a.y * inv + b.y * alpha,
                        b.u,
                        b.v,
                        {a.color[0] * inv + b.color[0] * alpha,
                         a.color[1] * inv + b.color[1] * alpha,
                         a.color[2] * inv + b.color[2] * alpha,
                         a.color[3] * inv + b.color[3] * alpha}};
                }
            }
        }
        else if (prev_sl.count == 4U && p.vertex_count > 4U)
        {
            // 图层从刚体 2x2 关键帧（mesh=false, 4 顶点）进入曲面变形段（(nx+1)*(ny+1) 顶点）：
            // 双线性重建上一作者帧同 UV 位置，消除跨 0 度中心关键帧时的单层瞬移抽搐。
            const auto& p0 = subtick_.prev_vertices[prev_sl.offset + 0U];
            const auto& p1 = subtick_.prev_vertices[prev_sl.offset + 1U];
            const auto& p2 = subtick_.prev_vertices[prev_sl.offset + 2U];
            const auto& p3 = subtick_.prev_vertices[prev_sl.offset + 3U];
            const auto& c_first = subtick_.curr_vertices[p.first_vertex];
            const auto& c_last = subtick_.curr_vertices[p.first_vertex + p.vertex_count - 1U];
            const float du = p3.u - p0.u;
            const float dv = p3.v - p0.v;
            if (std::abs(p0.u - c_first.u) <= 1e-6f && std::abs(p0.v - c_first.v) <= 1e-6f &&
                std::abs(p3.u - c_last.u) <= 1e-6f && std::abs(p3.v - c_last.v) <= 1e-6f &&
                std::abs(du) > 1e-7f && std::abs(dv) > 1e-7f)
            {
                for (std::uint32_t k = 0; k < p.vertex_count; ++k)
                {
                    const auto& b = subtick_.curr_vertices[p.first_vertex + k];
                    const float su = std::clamp((b.u - p0.u) / du, 0.0f, 1.0f);
                    const float sv = std::clamp((b.v - p0.v) / dv, 0.0f, 1.0f);
                    const float w00 = (1.0f - su) * (1.0f - sv);
                    const float w10 = su * (1.0f - sv);
                    const float w01 = (1.0f - su) * sv;
                    const float w11 = su * sv;
                    const float ax = w00 * p0.x + w10 * p1.x + w01 * p2.x + w11 * p3.x;
                    const float ay = w00 * p0.y + w10 * p1.y + w01 * p2.y + w11 * p3.y;
                    subtick_.blended_vertices[p.first_vertex + k] = {
                        ax * inv + b.x * alpha,
                        ay * inv + b.y * alpha,
                        b.u,
                        b.v,
                        {(w00 * p0.color[0] + w10 * p1.color[0] + w01 * p2.color[0] +
                          w11 * p3.color[0]) *
                                 inv +
                             b.color[0] * alpha,
                         (w00 * p0.color[1] + w10 * p1.color[1] + w01 * p2.color[1] +
                          w11 * p3.color[1]) *
                                 inv +
                             b.color[1] * alpha,
                         (w00 * p0.color[2] + w10 * p1.color[2] + w01 * p2.color[2] +
                          w11 * p3.color[2]) *
                                 inv +
                             b.color[2] * alpha,
                         (w00 * p0.color[3] + w10 * p1.color[3] + w01 * p2.color[3] +
                          w11 * p3.color[3]) *
                                 inv +
                             b.color[3] * alpha}};
                }
            }
        }
        else if (p.vertex_count == 4U && prev_sl.count > 4U)
        {
            // 图层从曲面变形段（(nx+1)*(ny+1) 顶点）收敛回刚体 2x2 关键帧（4 顶点）：精确匹配四角同 UV 顶点平滑过渡。
            const auto& p_first = subtick_.prev_vertices[prev_sl.offset];
            const auto& p_last = subtick_.prev_vertices[prev_sl.offset + prev_sl.count - 1U];
            const auto& c_first = subtick_.curr_vertices[p.first_vertex];
            const auto& c_last = subtick_.curr_vertices[p.first_vertex + 3U];
            if (std::abs(p_first.u - c_first.u) <= 1e-6f &&
                std::abs(p_first.v - c_first.v) <= 1e-6f &&
                std::abs(p_last.u - c_last.u) <= 1e-6f && std::abs(p_last.v - c_last.v) <= 1e-6f)
            {
                for (std::uint32_t k = 0; k < 4U; ++k)
                {
                    const auto& b = subtick_.curr_vertices[p.first_vertex + k];
                    for (std::uint32_t j = 0; j < prev_sl.count; ++j)
                    {
                        const auto& a = subtick_.prev_vertices[prev_sl.offset + j];
                        if (std::abs(a.u - b.u) <= 1e-6f && std::abs(a.v - b.v) <= 1e-6f)
                        {
                            subtick_.blended_vertices[p.first_vertex + k] = {
                                a.x * inv + b.x * alpha,
                                a.y * inv + b.y * alpha,
                                b.u,
                                b.v,
                                {a.color[0] * inv + b.color[0] * alpha,
                                 a.color[1] * inv + b.color[1] * alpha,
                                 a.color[2] * inv + b.color[2] * alpha,
                                 a.color[3] * inv + b.color[3] * alpha}};
                            break;
                        }
                    }
                }
            }
        }
    }

    RenderFrame blended = raw;
    blended.vertices = subtick_.blended_vertices;
    blended.producer = subtick_.producer;
    blended.revision = ++subtick_.synthetic_revision;
    return blended;
}

nekomote_error WallpaperInstance::render_frame()
{
    if (!initialized_)
        return NEKOMOTE_OK;
    if (output_width_ <= 0 || output_height_ <= 0 || minimized_)
        return NEKOMOTE_OK;
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan && (!vk_target_set_ || !vk_renderer_))
    {
        set_error(NEKOMOTE_ERROR_RENDERER, "Vulkan target or model GPU resources unavailable");
        return NEKOMOTE_ERROR_RENDERER;
    }
#endif
    if (backend_ == WallpaperBackend::OpenGL && !renderer_)
    {
        set_error(NEKOMOTE_ERROR_RENDERER, "model GPU resources unavailable after reset");
        return NEKOMOTE_ERROR_RENDERER;
    }
    controller_.prepare_frame();
    auto status = controller_.last_error();
    if (!status)
    {
        error_string_ = "prepare_frame failed";
        return ok_or_set(status);
    }
    const bool in_crossfade = controller_.switch_state() == application::SwitchState::CrossFade &&
                              controller_.previous_instance();
    const int w = output_width_;
    const int h = output_height_;
    const std::array<float, 4> clear = transparent_background_
                                           ? std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}
                                           : std::array<float, 4>{0.06f, 0.07f, 0.10f, 1.0f};
    RenderFrame bg_frame{};
    if (controller_.has_background())
        bg_frame = controller_.current_instance()->background_frame();
    const float fade_alpha = controller_.fade_alpha();
    const float cx = static_cast<float>(w) * .5f;
    const float cy = static_cast<float>(h) * .5f;

    const RenderFrame current_frame =
        in_crossfade ? controller_.current_instance()->frame()
                     : interpolate_character_frame(controller_.current_instance(),
                                                   controller_.current_instance()->frame());

    if (backend_ == WallpaperBackend::OpenGL)
    {
        renderer_->prepare(current_frame);
        if (in_crossfade)
        {
            controller_.previous_instance()->prepare_frame();
            previous_renderer_->prepare(controller_.previous_instance()->frame());
        }
        if (w != last_render_width_ || h != last_render_height_)
        {
            renderer_->resize_output(w, h);
            if (in_crossfade && previous_renderer_)
                previous_renderer_->resize_output(w, h);
            if (background_renderer_)
                background_renderer_->resize_output(w, h);
            last_render_width_ = w;
            last_render_height_ = h;
        }
        const render_gl::Target target{render_target_fbo_, w, h};
        if (!bg_frame.commands.empty())
        {
            background_renderer_->prepare(bg_frame);
            background_renderer_->release_unused_textures();
            background_renderer_->render(target, {0, 0, 1, clear});
        }
        const auto tc = !bg_frame.commands.empty() ? render_gl::TargetContents::Preserve
                                                   : render_gl::TargetContents::Clear;
        if (in_crossfade)
        {
            previous_renderer_->render(
                target,
                {cx, cy, 1, clear, 1.0f - fade_alpha, controller_.previous_program()->mirror()},
                tc);
            renderer_->render(target, {cx, cy, 1, clear, fade_alpha, controller_.mirror()},
                              render_gl::TargetContents::Preserve);
        }
        else
        {
            renderer_->render(
                target,
                {cx, cy, 1, clear,
                 controller_.switch_state() == application::SwitchState::Idle ? 1.0f : fade_alpha,
                 controller_.mirror()},
                tc);
        }
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    else
    {
        if (!vk_target_set_)
        {
            set_error(NEKOMOTE_ERROR_RENDERER, "Vulkan target not set before render_frame");
            return NEKOMOTE_ERROR_RENDERER;
        }
        vk_renderer_->prepare(current_frame);
        if (in_crossfade)
        {
            controller_.previous_instance()->prepare_frame();
            vk_previous_renderer_->prepare(controller_.previous_instance()->frame());
        }
        if (w != last_render_width_ || h != last_render_height_)
        {
            vk_renderer_->resize_output(w, h);
            if (in_crossfade && vk_previous_renderer_)
                vk_previous_renderer_->resize_output(w, h);
            if (vk_background_renderer_)
                vk_background_renderer_->resize_output(w, h);
            last_render_width_ = w;
            last_render_height_ = h;
        }
        const render_vk::Target target = vk_target_;
        if (!bg_frame.commands.empty())
        {
            vk_background_renderer_->prepare(bg_frame);
            vk_background_renderer_->release_unused_textures();
            vk_background_renderer_->render(target, {0, 0, 1, clear});
        }
        const auto tc = !bg_frame.commands.empty() ? render_vk::TargetContents::Preserve
                                                   : render_vk::TargetContents::Clear;
        if (in_crossfade)
        {
            vk_previous_renderer_->render(
                target,
                {cx, cy, 1, clear, 1.0f - fade_alpha, controller_.previous_program()->mirror()},
                tc);
            vk_renderer_->render(target, {cx, cy, 1, clear, fade_alpha, controller_.mirror()},
                                 render_vk::TargetContents::Preserve);
        }
        else
        {
            vk_renderer_->render(
                target,
                {cx, cy, 1, clear,
                 controller_.switch_state() == application::SwitchState::Idle ? 1.0f : fade_alpha,
                 controller_.mirror()},
                tc);
        }
    }
#endif
    // A later advance(0) can set this again when asynchronous work completes.
    presentation_dirty_ = controller_.has_pending_background();
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::render_ui(float dt)
{
    if (!std::isfinite(dt) || dt < 0)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid UI delta");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    // Explicit model/session mode is a model-only diagnostic host, without an
    // asset catalog or wallpaper controls.
    if (!initialized_ || !assets_scanned_ || output_width_ <= 0 || output_height_ <= 0)
        return NEKOMOTE_OK;
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan && !vk_target_set_)
    {
        set_error(NEKOMOTE_ERROR_RENDERER, "Vulkan target not set before render_ui");
        return NEKOMOTE_ERROR_RENDERER;
    }
#endif
    // Hosts may load before their first output size is known. Initialize at the
    // first drawable frame, including after explicit graphics-resource reset.
    if (!panel_.ui_ready)
    {
        panel_.text_ready = false;
        const auto icon_path = assets_dir_ / "icons" / "toggle.png";
        auto icon_image = std::filesystem::exists(icon_path) ? asset_io::load_png(icon_path)
                                                             : asset_io::ImageResult{};
        if (icon_image.ok)
        {
            // hold until upload below
        }
        if (backend_ == WallpaperBackend::OpenGL)
        {
            ui_renderer_.reset();
            if (!ui_renderer_.init(output_width_, output_height_))
            {
                ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI renderer initialization failed");
                return NEKOMOTE_ERROR_RENDERER;
            }
            if (!ui_renderer_.init_font("", 36))
            {
                auto detail = ui_renderer_.font()->last_error();
                if (detail.empty())
                    detail = "GPU font atlas creation failed";
                ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER,
                          ("wallpaper UI font/atlas initialization failed: " + detail).c_str());
                return NEKOMOTE_ERROR_RENDERER;
            }
            ui_context_.init(&ui_renderer_);
            if (icon_image.ok)
            {
                panel_.icon_texture = ui_renderer_.upload_icon(icon_image.image);
                if (!panel_.icon_texture)
                {
                    set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI icon upload failed");
                    return NEKOMOTE_ERROR_RENDERER;
                }
            }
        }
#if defined(NEKOMOTE_HAS_VULKAN)
        else
        {
            vk_ui_renderer_.reset();
            if (!vk_ui_renderer_.init(vk_ctx_, output_width_, output_height_))
            {
                vk_ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI renderer initialization failed");
                return NEKOMOTE_ERROR_RENDERER;
            }
            if (!vk_ui_renderer_.init_font("", 36))
            {
                auto detail = vk_ui_renderer_.font()->last_error();
                if (detail.empty())
                    detail = "GPU font atlas creation failed";
                vk_ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER,
                          ("wallpaper UI font/atlas initialization failed: " + detail).c_str());
                return NEKOMOTE_ERROR_RENDERER;
            }
            ui_context_.init(&vk_ui_renderer_);
            if (icon_image.ok)
            {
                panel_.icon_texture = vk_ui_renderer_.upload_icon(icon_image.image);
                if (!panel_.icon_texture)
                {
                    set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI icon upload failed");
                    return NEKOMOTE_ERROR_RENDERER;
                }
            }
        }
#endif
        if (!icon_image.ok && std::filesystem::exists(icon_path))
        {
            set_error(NEKOMOTE_ERROR_RENDERER, icon_image.error.c_str());
            return NEKOMOTE_ERROR_RENDERER;
        }
        panel_.ui_ready = true;
    }
    if (backend_ == WallpaperBackend::OpenGL)
    {
        ui_renderer_.resize(output_width_, output_height_);
        ui_renderer_.set_render_target(render_target_fbo_);
    }
#if defined(NEKOMOTE_HAS_VULKAN)
    else
    {
        if (!vk_target_set_)
        {
            set_error(NEKOMOTE_ERROR_RENDERER, "Vulkan target not set before render_ui");
            return NEKOMOTE_ERROR_RENDERER;
        }
        vk_ui_renderer_.resize(output_width_, output_height_);
        vk_ui_renderer_.set_render_target(vk_target_);
    }
#endif
    if (!panel_.text_ready)
    {
        auto* font = painter()->font();
        if (!ui::prepare_menu_text(*font, controller_.catalog(), host_outputs_, host_gpus_))
        {
            set_error(NEKOMOTE_ERROR_RENDERER,
                      ("wallpaper UI text preparation failed: " + font->last_error()).c_str());
            return NEKOMOTE_ERROR_RENDERER;
        }
        panel_.text_ready = true;
    }
    const auto revision = controller_.current_instance()->frame().revision;
    draw_ui(std::min(dt, .25f));
    presentation_dirty_ = presentation_dirty_ ||
                          ui::has_pending_animation(panel_.icon, panel_.sidebar) ||
                          controller_.current_instance()->frame().revision != revision;
    return NEKOMOTE_OK;
}

#if defined(NEKOMOTE_HAS_VULKAN)
namespace
{
render_vk::ScreenRect union_screen_rect(render_vk::ScreenRect a, render_vk::ScreenRect b) noexcept
{
    if (a.empty())
        return b;
    if (b.empty())
        return a;
    return {std::min(a.left, b.left), std::min(a.top, b.top), std::max(a.right, b.right),
            std::max(a.bottom, b.bottom)};
}

render_vk::ScreenRect intersect_screen_rect(render_vk::ScreenRect a,
                                            render_vk::ScreenRect b) noexcept
{
    if (a.empty() || b.empty())
        return {};
    const int l = std::max(a.left, b.left);
    const int t = std::max(a.top, b.top);
    const int r = std::min(a.right, b.right);
    const int bo = std::min(a.bottom, b.bottom);
    if (r <= l || bo <= t)
        return {};
    return {l, t, r, bo};
}

bool rect_contains(render_vk::ScreenRect outer, render_vk::ScreenRect inner) noexcept
{
    if (inner.empty())
        return true;
    if (outer.empty())
        return false;
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right &&
           inner.bottom <= outer.bottom;
}

nekomote_vk_rect to_abi_rect(render_vk::ScreenRect r) noexcept
{
    return {r.left, r.top, r.right, r.bottom};
}

int align_down_step(int val, int step) noexcept
{
    const int r = val % step;
    return r < 0 ? (val - (step + r)) : (val - r);
}

int align_up_step(int val, int step) noexcept
{
    const int d = align_down_step(val, step);
    return d == val ? val : (d + step);
}

render_vk::ScreenRect compute_visible_char_bounds_unclamped(const RenderFrame& frame, float cx,
                                                            float cy, float char_alpha,
                                                            bool mirror) noexcept
{
    if (char_alpha <= 1e-4f || frame.vertices.empty() || frame.indices.empty())
        return {};
    const auto* verts = frame.vertices.data();
    const std::size_t nv = frame.vertices.size();
    const auto* idx = frame.indices.data();
    const std::size_t ni = frame.indices.size();
    float min_x = std::numeric_limits<float>::infinity();
    float min_y = std::numeric_limits<float>::infinity();
    float max_x = -std::numeric_limits<float>::infinity();
    float max_y = -std::numeric_limits<float>::infinity();
    bool any = false;
    const auto inc = [&](const RenderVertex& v) noexcept
    {
        const float sx = mirror ? (cx - v.x) : (cx + v.x);
        const float sy = cy + v.y;
        min_x = std::min(min_x, sx);
        max_x = std::max(max_x, sx);
        min_y = std::min(min_y, sy);
        max_y = std::max(max_y, sy);
    };
    for (const auto& cmd : frame.commands)
    {
        const std::size_t end = static_cast<std::size_t>(cmd.first_index) + cmd.index_count;
        if (end > ni)
            continue;
        for (std::size_t i = cmd.first_index; i + 2 < end; i += 3)
        {
            const std::uint32_t i0 = idx[i];
            const std::uint32_t i1 = idx[i + 1];
            const std::uint32_t i2 = idx[i + 2];
            if (i0 >= nv || i1 >= nv || i2 >= nv)
                continue;
            const auto& v0 = verts[i0];
            const auto& v1 = verts[i1];
            const auto& v2 = verts[i2];
            if (v0.color[3] <= 1e-5f && v1.color[3] <= 1e-5f && v2.color[3] <= 1e-5f)
                continue;
            any = true;
            inc(v0);
            inc(v1);
            inc(v2);
        }
    }
    if (!any || !std::isfinite(min_x) || !std::isfinite(min_y) || !std::isfinite(max_x) ||
        !std::isfinite(max_y))
        return {};
    return {static_cast<int>(std::floor(min_x)) - 4, static_cast<int>(std::floor(min_y)) - 4,
            static_cast<int>(std::ceil(max_x)) + 4, static_cast<int>(std::ceil(max_y)) + 4};
}

render_vk::ScreenRect compute_visible_char_bounds(const RenderFrame& frame, int w, int h, float cx,
                                                  float cy, float char_alpha, bool mirror) noexcept
{
    if (w <= 0 || h <= 0)
        return {};
    const auto raw = compute_visible_char_bounds_unclamped(frame, cx, cy, char_alpha, mirror);
    if (raw.empty())
        return {};
    const int l = std::clamp(raw.left, 0, w);
    const int t = std::clamp(raw.top, 0, h);
    const int r = std::clamp(raw.right, 0, w);
    const int b = std::clamp(raw.bottom, 0, h);
    if (r <= l || b <= t)
        return {};
    return {l, t, r, b};
}

bool same_draw_commands(std::span<const DrawCommand> a, const std::vector<DrawCommand>& b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].texture != b[i].texture || a[i].first_index != b[i].first_index ||
            a[i].index_count != b[i].index_count || a[i].blend != b[i].blend ||
            a[i].protection != b[i].protection || a[i].mask != b[i].mask)
            return false;
    }
    return true;
}
} // namespace

nekomote_error WallpaperInstance::prepare_vk_layers(float ui_dt, bool force_refresh,
                                                    nekomote_vk_layer_plan* out_plan)
{
    if (!out_plan || !std::isfinite(ui_dt) || ui_dt < 0.0f)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid layered Vulkan prepare parameters");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    *out_plan = {};
    if (backend_ != WallpaperBackend::Vulkan)
    {
        set_error(NEKOMOTE_ERROR_UNSUPPORTED, "layered Vulkan composition requires Vulkan backend");
        return NEKOMOTE_ERROR_UNSUPPORTED;
    }
    if (!initialized_ || output_width_ <= 0 || output_height_ <= 0 || minimized_)
        return NEKOMOTE_OK;
    if (!vk_renderer_)
    {
        set_error(NEKOMOTE_ERROR_RENDERER, "Vulkan model GPU resources unavailable");
        return NEKOMOTE_ERROR_RENDERER;
    }

    controller_.prepare_frame();
    const auto status = controller_.last_error();
    if (!status)
    {
        error_string_ = "prepare_frame failed";
        return ok_or_set(status);
    }

    const int w = output_width_;
    const int h = output_height_;
    const bool in_crossfade = controller_.switch_state() == application::SwitchState::CrossFade &&
                              controller_.previous_instance() && vk_previous_renderer_;

    if (w != last_render_width_ || h != last_render_height_)
    {
        vk_renderer_->resize_output(w, h);
        if (in_crossfade && vk_previous_renderer_)
            vk_previous_renderer_->resize_output(w, h);
        if (vk_background_renderer_)
            vk_background_renderer_->resize_output(w, h);
        last_render_width_ = w;
        last_render_height_ = h;
    }
    else if (in_crossfade && vk_previous_renderer_)
    {
        vk_previous_renderer_->resize_output(w, h);
    }

    // 1. 评估静态/渐变背景层脏状态（稳态下 0 FPS，彻底消除每帧全屏 4K 壁纸重采样与跨卡拷贝）。
    RenderFrame bg_frame{};
    if (controller_.has_background())
        bg_frame = controller_.current_instance()->background_frame();
    const bool has_bg_cmds = !bg_frame.commands.empty() && vk_background_renderer_ != nullptr;
    if (has_bg_cmds)
    {
        vk_background_renderer_->prepare(bg_frame);
        vk_background_renderer_->release_unused_textures();
    }
    const bool bg_transparent_empty = !has_bg_cmds && transparent_background_;
    const bool bg_fading = bg_frame.commands.size() > 1U;
    const std::uint32_t single_tex =
        (!bg_fading && has_bg_cmds) ? bg_frame.commands[0].texture.value : 0U;

    bool bg_dirty = true;
    if (!force_refresh && layered_vk_.bg_valid && layered_vk_.last_w == w &&
        layered_vk_.last_h == h && layered_vk_.last_has_bg == has_bg_cmds &&
        layered_vk_.last_transparent_bg == transparent_background_)
    {
        if (!has_bg_cmds)
        {
            bg_dirty = false;
        }
        else if (!bg_fading && !layered_vk_.last_bg_fading &&
                 layered_vk_.last_bg_renderer == vk_background_renderer_.get() &&
                 layered_vk_.last_bg_single_tex == single_tex)
        {
            bg_dirty = false;
        }
        else if (layered_vk_.last_bg_renderer == vk_background_renderer_.get() &&
                 bg_frame.producer.get() == layered_vk_.last_bg_producer &&
                 bg_frame.revision != 0 && bg_frame.revision == layered_vk_.last_bg_revision)
        {
            bg_dirty = false;
        }
    }
    layered_vk_.prepared_has_bg_cmds = has_bg_cmds;
    out_plan->bg_dirty = bg_dirty ? 1 : 0;
    out_plan->bg_transparent_empty = bg_transparent_empty ? 1 : 0;
    if (bg_dirty && bg_transparent_empty)
    {
        layered_vk_.bg_valid = true;
        layered_vk_.last_bg_renderer = vk_background_renderer_.get();
        layered_vk_.last_bg_single_tex = 0U;
        layered_vk_.last_bg_producer = nullptr;
        layered_vk_.last_bg_revision = 0U;
        layered_vk_.last_has_bg = false;
        layered_vk_.last_bg_fading = false;
        layered_vk_.last_transparent_bg = transparent_background_;
        layered_vk_.last_w = w;
        layered_vk_.last_h = h;
    }

    // 2. 评估 3 个独立紧贴 UI 控件层（0=FPS浮层, 1=浮动开关图标, 2=侧边控制面板）：
    //    平移不变比对使拖动侧边栏/图标期间 0 Vulkan 重绘、0 PCIe 上传，且彻底避免大面积透明层覆盖角色。
    std::array<render_vk::UiRenderer::LayeredSlotPlan, render_vk::UiRenderer::kLayeredSlotCount>
        ui_slots_plan{};
    bool any_ui_dirty = false;
    if (assets_scanned_)
    {
        if (!panel_.ui_ready)
        {
            panel_.text_ready = false;
            const auto icon_path = assets_dir_ / "icons" / "toggle.png";
            auto icon_image = std::filesystem::exists(icon_path) ? asset_io::load_png(icon_path)
                                                                 : asset_io::ImageResult{};
            vk_ui_renderer_.reset();
            if (!vk_ui_renderer_.init(vk_ctx_, w, h))
            {
                vk_ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI renderer initialization failed");
                return NEKOMOTE_ERROR_RENDERER;
            }
            if (!vk_ui_renderer_.init_font("", 36))
            {
                auto detail = vk_ui_renderer_.font()->last_error();
                if (detail.empty())
                    detail = "GPU font atlas creation failed";
                vk_ui_renderer_.reset();
                set_error(NEKOMOTE_ERROR_RENDERER,
                          ("wallpaper UI font/atlas initialization failed: " + detail).c_str());
                return NEKOMOTE_ERROR_RENDERER;
            }
            ui_context_.init(&vk_ui_renderer_);
            if (icon_image.ok)
            {
                panel_.icon_texture = vk_ui_renderer_.upload_icon(icon_image.image);
                if (!panel_.icon_texture)
                {
                    set_error(NEKOMOTE_ERROR_RENDERER, "wallpaper UI icon upload failed");
                    return NEKOMOTE_ERROR_RENDERER;
                }
            }
            if (!icon_image.ok && std::filesystem::exists(icon_path))
            {
                set_error(NEKOMOTE_ERROR_RENDERER, icon_image.error.c_str());
                return NEKOMOTE_ERROR_RENDERER;
            }
            panel_.ui_ready = true;
        }

        vk_ui_renderer_.resize(w, h);
        if (!panel_.text_ready)
        {
            auto* font = vk_ui_renderer_.font();
            if (!ui::prepare_menu_text(*font, controller_.catalog(), host_outputs_, host_gpus_))
            {
                set_error(NEKOMOTE_ERROR_RENDERER,
                          ("wallpaper UI text preparation failed: " + font->last_error()).c_str());
                return NEKOMOTE_ERROR_RENDERER;
            }
            panel_.text_ready = true;
        }

        const auto revision = controller_.current_instance()->frame().revision;
        vk_ui_renderer_.set_defer_recording(true);
        try
        {
            draw_ui(std::min(ui_dt, 0.25f));
        }
        catch (...)
        {
            vk_ui_renderer_.set_defer_recording(false);
            throw;
        }
        vk_ui_renderer_.set_defer_recording(false);

        presentation_dirty_ = presentation_dirty_ ||
                              ui::has_pending_animation(panel_.icon, panel_.sidebar) ||
                              controller_.current_instance()->frame().revision != revision;

        vk_ui_renderer_.check_layered_slots(force_refresh, ui_slots_plan);
        for (std::size_t k = 0; k < render_vk::UiRenderer::kLayeredSlotCount; ++k)
        {
            out_plan->ui_layers[k].visible = ui_slots_plan[k].visible ? 1 : 0;
            out_plan->ui_layers[k].content_dirty = ui_slots_plan[k].content_dirty ? 1 : 0;
            out_plan->ui_layers[k].offset_dirty = ui_slots_plan[k].offset_dirty ? 1 : 0;
            out_plan->ui_layers[k].screen_rect = to_abi_rect(ui_slots_plan[k].screen_rect);
            if (ui_slots_plan[k].content_dirty || ui_slots_plan[k].offset_dirty)
                any_ui_dirty = true;
        }
    }

    // 3. 双档无闪烁原子交换链（稳态紧凑不透明底图内联 <-> 拖拽期固定全视口原点透明增量脏区）：
    //    - 稳态档 (Gear 1)：紧凑 64px 整数对齐 IGNORE 底图内联交换链，终生不调用 SetOffsetX/Y，开启 DWM 前向遮挡剔除；
    //    - 拖拽档 (Gear 2)：固定全视口原点 (0, 0) 的透明 PREMULTIPLIED 交换链，终生不调用 SetOffsetX/Y、零重锚定、
    //      零交换链抖动重建，彻底根除半身超视口模型（cutoff_y）裁切、DXGI/DComp 跨队列抽搐与背景扭曲；
    //      通过紧凑角色包围盒脏矩形与最小脏槽复用，仅清空/渲染/拷贝/提交角色实际经过区域。
    const RenderFrame current_frame =
        in_crossfade ? controller_.current_instance()->frame()
                     : interpolate_character_frame(controller_.current_instance(),
                                                   controller_.current_instance()->frame());
    layered_vk_.prepared_char_verts = current_frame.vertices;
    if (in_crossfade)
    {
        controller_.previous_instance()->prepare_frame();
        vk_previous_renderer_->prepare(controller_.previous_instance()->frame());
    }

    const float fade_alpha = controller_.fade_alpha();
    const float char_alpha =
        in_crossfade ? fade_alpha
                     : (controller_.switch_state() == application::SwitchState::Idle ? 1.0f
                                                                                     : fade_alpha);
    const bool mirror = controller_.mirror();
    const float cx = static_cast<float>(w) * 0.5f;
    const float cy = static_cast<float>(h) * 0.5f;
    layered_vk_.prepared_in_crossfade = in_crossfade;
    layered_vk_.prepared_fade_alpha = fade_alpha;

    render_vk::ScreenRect char_bounds =
        compute_visible_char_bounds(current_frame, w, h, cx, cy, char_alpha, mirror);
    if (in_crossfade)
    {
        const auto prev_bounds = compute_visible_char_bounds(
            controller_.previous_instance()->frame(), w, h, cx, cy, 1.0f - fade_alpha,
            controller_.previous_program()->mirror());
        char_bounds = union_screen_rect(char_bounds, prev_bounds);
    }

    const bool char_visible = !char_bounds.empty();
    out_plan->char_visible = char_visible ? 1 : 0;

    bool char_dirty = false;
    bool char_offset_dirty = false;
    bool used_triangle_diff = false;

    if (!char_visible)
    {
        if (force_refresh || layered_vk_.last_char_visible)
        {
            char_dirty = true;
            layered_vk_.last_char_visible = false;
            layered_vk_.last_char_valid = false;
            layered_vk_.char_surf = {};
            layered_vk_.prev_screen_char_bounds = {};
            layered_vk_.was_drag_arena = false;
            layered_vk_.had_recent_char_motion = false;
            layered_vk_.has_char_vis_pos = false;
            layered_vk_.has_last_char_origin = false;
        }
    }
    else
    {
        const auto now_tp = std::chrono::steady_clock::now();
        if (!in_crossfade && controller_.is_dragging())
        {
            layered_vk_.drag_arena_until = now_tp + std::chrono::milliseconds(350);
            layered_vk_.drag_arena_max_until = now_tp + std::chrono::milliseconds(2500);
        }
        const bool in_min_drag_hold =
            (layered_vk_.drag_arena_until.time_since_epoch().count() != 0 &&
             now_tp < layered_vk_.drag_arena_until);
        const bool in_settle_drag_hold =
            layered_vk_.was_drag_arena && layered_vk_.had_recent_char_motion &&
            (layered_vk_.drag_arena_max_until.time_since_epoch().count() != 0 &&
             now_tp < layered_vk_.drag_arena_max_until);
        const bool drag_arena_active = !in_crossfade && (in_min_drag_hold || in_settle_drag_hold);

        const render_vk::ScreenRect prev_surf = layered_vk_.char_surf;
        const bool prev_drag_mode = layered_vk_.was_drag_arena;
        const Vec2 cur_origin = controller_.origin();

        if (drag_arena_active)
        {
            // 拖拽档固定全视口原点 (0, 0) 的透明 PREMULTIPLIED 交换链：
            // 1. 无论半身模型几何体超出视口多少像素、无论朝任意方向拖拽或缩放，绝不发生边缘裁切；
            // 2. 交换链创建后终生固定于 (0, 0) 且尺寸恒定，杜绝 mid-drag 重建与 DXGI/DComp 跨通道抽搐；
            // 3. 松手后等待物理弹簧余震静止再静默切回稳态档，消除摆动期切档卡顿。
            layered_vk_.char_surf = {0, 0, w, h};
            layered_vk_.was_drag_arena = true;
            layered_vk_.shrink_hold_frames = 0;
        }
        else
        {
            // 稳态档预留 96px（对齐后 96~160px）四周安全边距：覆盖常规转头视线跟随与点击互动范围，避免频繁重建交换链。
            constexpr int kBucket = 64;
            constexpr int kPad = 96;
            render_vk::ScreenRect cand{
                std::max(0, align_down_step(char_bounds.left - kPad, kBucket)),
                std::max(0, align_down_step(char_bounds.top - kPad, kBucket)),
                std::min(w, align_up_step(char_bounds.right + kPad, kBucket)),
                std::min(h, align_up_step(char_bounds.bottom + kPad, kBucket))};
            if (cand.right - cand.left < 64)
                cand.right = std::min(w, cand.left + 64);
            if (cand.bottom - cand.top < 64)
                cand.bottom = std::min(h, cand.top + 64);

            if (layered_vk_.char_surf.empty() || layered_vk_.was_drag_arena)
            {
                layered_vk_.char_surf = cand;
                layered_vk_.was_drag_arena = false;
                layered_vk_.shrink_hold_frames = 0;
            }
            else if (!rect_contains(layered_vk_.char_surf, char_bounds))
            {
                layered_vk_.char_surf = union_screen_rect(layered_vk_.char_surf, cand);
                layered_vk_.shrink_hold_frames = 0;
            }
            else
            {
                const int cur_w = layered_vk_.char_surf.right - layered_vk_.char_surf.left;
                const int cur_h = layered_vk_.char_surf.bottom - layered_vk_.char_surf.top;
                const int cand_w = cand.right - cand.left;
                const int cand_h = cand.bottom - cand.top;
                if (!layered_vk_.had_recent_char_motion &&
                    (cur_w - cand_w >= 256 || cur_h - cand_h >= 256) &&
                    (cand_w != cur_w || cand_h != cur_h))
                {
                    if (++layered_vk_.shrink_hold_frames >= 540)
                    {
                        layered_vk_.char_surf = cand;
                        layered_vk_.shrink_hold_frames = 0;
                    }
                }
                else
                {
                    layered_vk_.shrink_hold_frames = 0;
                }
            }
        }

        const render_vk::ScreenRect surf = layered_vk_.char_surf;
        const int surf_w = std::max(1, surf.right - surf.left);
        const int surf_h = std::max(1, surf.bottom - surf.top);
        const bool surf_changed =
            (prev_drag_mode != drag_arena_active) ||
            (surf.left != prev_surf.left || surf.top != prev_surf.top ||
             surf.right != prev_surf.right || surf.bottom != prev_surf.bottom);
        const bool bg_forced_char_refresh =
            (!drag_arena_active && !transparent_background_ && bg_dirty);
        const int vis_x = surf.left;
        const int vis_y = surf.top;
        const render_vk::ScreenRect local_full{
            std::clamp(char_bounds.left - surf.left, 0, surf_w),
            std::clamp(char_bounds.top - surf.top, 0, surf_h),
            std::clamp(char_bounds.right - surf.left, 0, surf_w),
            std::clamp(char_bounds.bottom - surf.top, 0, surf_h)};

        out_plan->char_drag_mode = drag_arena_active ? 1 : 0;
        out_plan->char_visual_x = vis_x;
        out_plan->char_visual_y = vis_y;
        char_offset_dirty =
            force_refresh || surf_changed || !layered_vk_.has_char_vis_pos ||
            vis_x != layered_vk_.last_char_vis_x || vis_y != layered_vk_.last_char_vis_y;
        out_plan->char_offset_dirty = char_offset_dirty ? 1 : 0;
        layered_vk_.last_char_vis_x = vis_x;
        layered_vk_.last_char_vis_y = vis_y;
        layered_vk_.has_char_vis_pos = true;

        out_plan->char_surface_rect = to_abi_rect(surf);
        const render_vk::ScreenRect backdrop_rc =
            (surf_changed || bg_forced_char_refresh || layered_vk_.prev_screen_char_bounds.empty())
                ? surf
                : intersect_screen_rect(
                      surf, union_screen_rect(layered_vk_.prev_screen_char_bounds, char_bounds));
        out_plan->char_backdrop_rect =
            to_abi_rect(backdrop_rc.empty() ? surf : backdrop_rc);

        // 仅当真正与角色本身交互（触摸反应/语音口型/角色点击拖拽/短时指针交互）时收紧亚像素阈值；
        // 侧边栏常驻打开或拖拽侧边栏绝不拉高角色层重绘频率。
        const bool recent_char_input =
            primary_button_down_ ||
            (last_interaction_time_.time_since_epoch().count() != 0 &&
             (now_tp - last_interaction_time_) < std::chrono::milliseconds(250));
        const auto* cur_inst = controller_.current_instance();
        const bool active_reaction =
            cur_inst && (cur_inst->reaction_phase() != application::ReactionPhase::Idle);
        const bool active_speech = (audio_device_ && audio_device_->snapshot().rms > 0.005f);
        const float pos_eps =
            deterministic_seed_set_
                ? 0.04f
                : ((recent_char_input || active_reaction || active_speech || in_crossfade) ? 0.20f
                                                                                           : 0.50f);
        const float col_eps =
            (deterministic_seed_set_ || recent_char_input || active_reaction || active_speech ||
             in_crossfade)
                ? 0.002f
                : 0.006f;

        // 角色整体刚体原点移动（拖拽/缩放）时，全部顶点均发生位移，直接走 O(1) 前后包围盒并集脏区快路径，
        // 避免逐三角形写入 32x32 网格的冗余 CPU 开销；光标停顿与松手余震期自动恢复精细瓦片增量比对。
        const bool origin_moved =
            !layered_vk_.has_last_char_origin ||
            std::abs(cur_origin.x - layered_vk_.last_char_origin.x) > 1e-4f ||
            std::abs(cur_origin.y - layered_vk_.last_char_origin.y) > 1e-4f;

        const bool can_diff_triangles =
            !force_refresh && !surf_changed && !bg_forced_char_refresh && !in_crossfade &&
            !origin_moved && layered_vk_.last_char_valid && layered_vk_.last_char_visible &&
            !layered_vk_.last_in_crossfade && layered_vk_.last_mirror == mirror &&
            std::abs(layered_vk_.last_char_alpha - char_alpha) <= 0.001f &&
            layered_vk_.last_char_renderer == vk_renderer_.get() &&
            current_frame.index_revision != 0 &&
            current_frame.index_revision == layered_vk_.last_index_revision &&
            current_frame.indices.size() == layered_vk_.last_indices_count &&
            current_frame.vertices.size() == layered_vk_.last_presented_vertices.size() &&
            same_draw_commands(current_frame.commands, layered_vk_.last_commands) &&
            same_draw_commands(current_frame.mask_commands, layered_vk_.last_mask_commands);

        if (can_diff_triangles)
        {
            used_triangle_diff = true;
            const std::size_t nv = current_frame.vertices.size();
            layered_vk_.moved_flags_scratch.assign(nv, 0U);
            bool any_vert_triggered = false;
            const auto* cv = current_frame.vertices.data();
            const auto* pv = layered_vk_.last_presented_vertices.data();
            constexpr float kIncludePosEps = 0.04f;
            constexpr float kIncludeColEps = 0.002f;
            for (std::size_t i = 0; i < nv; ++i)
            {
                const float dx = std::abs(cv[i].x - pv[i].x);
                const float dy = std::abs(cv[i].y - pv[i].y);
                const bool uv_changed =
                    (std::abs(cv[i].u - pv[i].u) > 1e-5f || std::abs(cv[i].v - pv[i].v) > 1e-5f);
                const float dc = std::max({std::abs(cv[i].color[0] - pv[i].color[0]),
                                           std::abs(cv[i].color[1] - pv[i].color[1]),
                                           std::abs(cv[i].color[2] - pv[i].color[2]),
                                           std::abs(cv[i].color[3] - pv[i].color[3])});
                if (dx > pos_eps || dy > pos_eps || uv_changed || dc > col_eps)
                    any_vert_triggered = true;
                if (dx > kIncludePosEps || dy > kIncludePosEps || uv_changed ||
                    dc > kIncludeColEps)
                {
                    layered_vk_.moved_flags_scratch[i] = 1U;
                }
            }

            if (any_vert_triggered)
            {
                const auto* idx = current_frame.indices.data();
                const std::size_t n_idx = current_frame.indices.size();
                constexpr std::size_t kMaxTrackedMasks = 64;
                std::array<std::uint8_t, kMaxTrackedMasks> mask_moved_flags{};
                bool overflow_mask_moved = false;
                for (std::size_t mi = 0; mi < current_frame.masks.size(); ++mi)
                {
                    const auto& mdef = current_frame.masks[mi];
                    const std::size_t mend =
                        static_cast<std::size_t>(mdef.first_command) + mdef.command_count;
                    if (mend > current_frame.mask_commands.size())
                        continue;
                    bool this_mask_moved = false;
                    for (std::size_t mc = mdef.first_command; mc < mend && !this_mask_moved; ++mc)
                    {
                        const auto& mcmd = current_frame.mask_commands[mc];
                        const std::size_t end =
                            static_cast<std::size_t>(mcmd.first_index) + mcmd.index_count;
                        if (end > n_idx)
                            continue;
                        for (std::size_t i = mcmd.first_index; i < end; ++i)
                        {
                            const std::uint32_t vi = idx[i];
                            if (vi < nv && layered_vk_.moved_flags_scratch[vi] != 0U)
                            {
                                this_mask_moved = true;
                                break;
                            }
                        }
                    }
                    if (this_mask_moved)
                    {
                        if (mi < kMaxTrackedMasks)
                            mask_moved_flags[mi] = 1U;
                        else
                            overflow_mask_moved = true;
                    }
                }

                constexpr int kMaxGridDim = 32;
                const int tile_w = std::max(32, (surf_w + kMaxGridDim - 1) / kMaxGridDim);
                const int tile_h = std::max(32, (surf_h + kMaxGridDim - 1) / kMaxGridDim);
                const int cols = std::clamp((surf_w + tile_w - 1) / tile_w, 1, kMaxGridDim);
                const int rows = std::clamp((surf_h + tile_h - 1) / tile_h, 1, kMaxGridDim);

                struct DirtyTile
                {
                    int l{0}, t{0}, r{0}, b{0};
                    bool dirty{false};
                };
                std::array<DirtyTile, kMaxGridDim * kMaxGridDim> grid{};
                bool grid_has_dirty = false;
                render_vk::ScreenRect total_dirty{};

                for (const auto& cmd : current_frame.commands)
                {
                    const std::size_t end =
                        static_cast<std::size_t>(cmd.first_index) + cmd.index_count;
                    if (end > n_idx)
                        continue;
                    const bool force_cmd =
                        cmd.mask.valid() &&
                        ((cmd.mask.value - 1U < kMaxTrackedMasks)
                             ? (mask_moved_flags[cmd.mask.value - 1U] != 0U)
                             : overflow_mask_moved);
                    for (std::size_t i = cmd.first_index; i + 2 < end; i += 3)
                    {
                        const std::uint32_t i0 = idx[i];
                        const std::uint32_t i1 = idx[i + 1];
                        const std::uint32_t i2 = idx[i + 2];
                        if (i0 >= nv || i1 >= nv || i2 >= nv)
                            continue;
                        if (pv[i0].color[3] <= 1e-5f && pv[i1].color[3] <= 1e-5f &&
                            pv[i2].color[3] <= 1e-5f && cv[i0].color[3] <= 1e-5f &&
                            cv[i1].color[3] <= 1e-5f && cv[i2].color[3] <= 1e-5f)
                            continue;
                        if (!force_cmd && layered_vk_.moved_flags_scratch[i0] == 0U &&
                            layered_vk_.moved_flags_scratch[i1] == 0U &&
                            layered_vk_.moved_flags_scratch[i2] == 0U)
                            continue;

                        float t_min_x = static_cast<float>(surf_w);
                        float t_min_y = static_cast<float>(surf_h);
                        float t_max_x = 0.0f;
                        float t_max_y = 0.0f;
                        const auto acc = [&](const RenderVertex& v) noexcept
                        {
                            const float sx =
                                (mirror ? (cx - v.x) : (cx + v.x)) - static_cast<float>(surf.left);
                            const float sy = (cy + v.y) - static_cast<float>(surf.top);
                            t_min_x = std::min(t_min_x, sx);
                            t_max_x = std::max(t_max_x, sx);
                            t_min_y = std::min(t_min_y, sy);
                            t_max_y = std::max(t_max_y, sy);
                        };
                        acc(pv[i0]);
                        acc(pv[i1]);
                        acc(pv[i2]);
                        acc(cv[i0]);
                        acc(cv[i1]);
                        acc(cv[i2]);

                        const int tl =
                            std::clamp(static_cast<int>(std::floor(t_min_x)) - 4, 0, surf_w);
                        const int tt =
                            std::clamp(static_cast<int>(std::floor(t_min_y)) - 4, 0, surf_h);
                        const int tr =
                            std::clamp(static_cast<int>(std::ceil(t_max_x)) + 4, 0, surf_w);
                        const int tb =
                            std::clamp(static_cast<int>(std::ceil(t_max_y)) + 4, 0, surf_h);
                        if (tr <= tl || tb <= tt)
                            continue;

                        total_dirty = union_screen_rect(total_dirty, {tl, tt, tr, tb});
                        const int gc0 = std::clamp(tl / tile_w, 0, cols - 1);
                        const int gc1 = std::clamp((tr - 1) / tile_w, 0, cols - 1);
                        const int gr0 = std::clamp(tt / tile_h, 0, rows - 1);
                        const int gr1 = std::clamp((tb - 1) / tile_h, 0, rows - 1);
                        for (int gr = gr0; gr <= gr1; ++gr)
                        {
                            const int gy0 = std::max(tt, gr * tile_h);
                            const int gy1 = std::min(tb, std::min(surf_h, (gr + 1) * tile_h));
                            if (gy1 <= gy0)
                                continue;
                            for (int gc = gc0; gc <= gc1; ++gc)
                            {
                                const int gx0 = std::max(tl, gc * tile_w);
                                const int gx1 = std::min(tr, std::min(surf_w, (gc + 1) * tile_w));
                                if (gx1 <= gx0)
                                    continue;
                                auto& cell = grid[static_cast<std::size_t>(gr * cols + gc)];
                                if (!cell.dirty)
                                {
                                    cell = {gx0, gy0, gx1, gy1, true};
                                    grid_has_dirty = true;
                                }
                                else
                                {
                                    cell.l = std::min(cell.l, gx0);
                                    cell.t = std::min(cell.t, gy0);
                                    cell.r = std::max(cell.r, gx1);
                                    cell.b = std::max(cell.b, gy1);
                                }
                            }
                        }
                    }
                }

                if (grid_has_dirty && !total_dirty.empty())
                {
                    char_dirty = true;
                    out_plan->char_dirty_rect = to_abi_rect(total_dirty);

                    struct GridSpan
                    {
                        int r_end{0};
                        int c_begin{0};
                        int c_end{0};
                        render_vk::ScreenRect rect{};
                    };
                    std::array<GridSpan, kMaxGridDim * (kMaxGridDim / 2 + 1)> spans{};
                    std::size_t span_count = 0;

                    for (int gr = 0; gr < rows; ++gr)
                    {
                        int gc = 0;
                        while (gc < cols)
                        {
                            if (!grid[static_cast<std::size_t>(gr * cols + gc)].dirty)
                            {
                                ++gc;
                                continue;
                            }
                            const int c_begin = gc;
                            render_vk::ScreenRect run_rc{};
                            while (gc < cols && grid[static_cast<std::size_t>(gr * cols + gc)].dirty)
                            {
                                const auto& cell = grid[static_cast<std::size_t>(gr * cols + gc)];
                                run_rc = union_screen_rect(run_rc, {cell.l, cell.t, cell.r, cell.b});
                                ++gc;
                            }
                            const int c_end = gc - 1;
                            bool merged = false;
                            for (std::size_t si = 0; si < span_count; ++si)
                            {
                                if (spans[si].r_end == gr - 1 && spans[si].c_begin == c_begin &&
                                    spans[si].c_end == c_end)
                                {
                                    spans[si].r_end = gr;
                                    spans[si].rect = union_screen_rect(spans[si].rect, run_rc);
                                    merged = true;
                                    break;
                                }
                            }
                            if (!merged && span_count < spans.size())
                                spans[span_count++] = {gr, c_begin, c_end, run_rc};
                        }
                    }

                    if (span_count > 0 &&
                        span_count <= static_cast<std::size_t>(NEKOMOTE_VK_MAX_DIRTY_RECTS))
                    {
                        out_plan->char_dirty_rect_count = static_cast<int32_t>(span_count);
                        for (std::size_t si = 0; si < span_count; ++si)
                            out_plan->char_dirty_rects[si] = to_abi_rect(spans[si].rect);
                    }
                    else
                    {
                        const int rows_per_band = std::max(
                            1, (rows + NEKOMOTE_VK_MAX_DIRTY_RECTS - 1) / NEKOMOTE_VK_MAX_DIRTY_RECTS);
                        int32_t band_out = 0;
                        for (int r0 = 0; r0 < rows && band_out < NEKOMOTE_VK_MAX_DIRTY_RECTS;
                             r0 += rows_per_band)
                        {
                            const int r1 = std::min(rows, r0 + rows_per_band);
                            render_vk::ScreenRect band_rc{};
                            for (int gr = r0; gr < r1; ++gr)
                            {
                                for (int gc = 0; gc < cols; ++gc)
                                {
                                    const auto& cell = grid[static_cast<std::size_t>(gr * cols + gc)];
                                    if (cell.dirty)
                                        band_rc =
                                            union_screen_rect(band_rc, {cell.l, cell.t, cell.r, cell.b});
                                }
                            }
                            if (!band_rc.empty())
                                out_plan->char_dirty_rects[band_out++] = to_abi_rect(band_rc);
                        }
                        if (band_out == 0)
                        {
                            out_plan->char_dirty_rects[0] = to_abi_rect(total_dirty);
                            band_out = 1;
                        }
                        out_plan->char_dirty_rect_count = band_out;
                    }
                }
            }
        }
        else
        {
            char_dirty = true;
            const render_vk::ScreenRect full_surf_local{0, 0, surf_w, surf_h};
            render_vk::ScreenRect prev_local{};
            if (!layered_vk_.prev_screen_char_bounds.empty())
            {
                prev_local = {
                    std::clamp(layered_vk_.prev_screen_char_bounds.left - surf.left, 0, surf_w),
                    std::clamp(layered_vk_.prev_screen_char_bounds.top - surf.top, 0, surf_h),
                    std::clamp(layered_vk_.prev_screen_char_bounds.right - surf.left, 0, surf_w),
                    std::clamp(layered_vk_.prev_screen_char_bounds.bottom - surf.top, 0, surf_h)};
            }
            const render_vk::ScreenRect combined =
                (surf_changed || bg_forced_char_refresh)
                    ? full_surf_local
                    : union_screen_rect(prev_local, local_full);
            const nekomote_vk_rect single =
                to_abi_rect(combined.empty() ? full_surf_local : combined);
            out_plan->char_dirty_rect = single;
            out_plan->char_dirty_rect_count = 1;
            out_plan->char_dirty_rects[0] = single;
        }

        out_plan->char_dirty = char_dirty ? 1 : 0;
        layered_vk_.had_recent_char_motion =
            char_dirty && !surf_changed && !bg_forced_char_refresh && !force_refresh;
        if (char_dirty)
            vk_renderer_->prepare(current_frame);
    }
    if (!char_visible)
        out_plan->char_dirty = char_dirty ? 1 : 0;

    layered_vk_.prepared_used_triangle_diff = used_triangle_diff;
    presentation_dirty_ = controller_.has_pending_background();

    out_plan->frame_dirty = (bg_dirty || char_dirty || char_offset_dirty || any_ui_dirty) ? 1 : 0;
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::record_vk_bg(render_vk::Target target)
{
    if (backend_ != WallpaperBackend::Vulkan || !target.commands || !target.image_view ||
        target.width != output_width_ || target.height != output_height_)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid layered Vulkan background target");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    const std::array<float, 4> clear = transparent_background_
                                           ? std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}
                                           : std::array<float, 4>{0.06f, 0.07f, 0.10f, 1.0f};
    if (layered_vk_.prepared_has_bg_cmds && vk_background_renderer_)
    {
        vk_background_renderer_->render(target, {0, 0, 1, clear}, render_vk::TargetContents::Clear);
    }
    else if (vk_renderer_)
    {
        // 无壁纸图片时使用空背景渲染器清空纯色底图。
        if (!vk_background_renderer_)
        {
            vk_background_renderer_ = std::make_unique<render_vk::Renderer>(vk_renderer_->create_peer());
            vk_background_renderer_->reserve({8, 12, 2, 2});
        }
        vk_background_renderer_->prepare({});
        vk_background_renderer_->render(target, {0, 0, 1, clear}, render_vk::TargetContents::Clear);
    }

    RenderFrame bg_frame{};
    if (controller_.has_background() && controller_.current_instance())
        bg_frame = controller_.current_instance()->background_frame();
    const bool bg_fading = bg_frame.commands.size() > 1U;
    layered_vk_.bg_valid = true;
    layered_vk_.last_bg_renderer = vk_background_renderer_.get();
    layered_vk_.last_bg_single_tex =
        (!bg_fading && !bg_frame.commands.empty()) ? bg_frame.commands[0].texture.value : 0U;
    layered_vk_.last_bg_producer = bg_frame.producer.get();
    layered_vk_.last_bg_revision = bg_frame.revision;
    layered_vk_.last_has_bg = layered_vk_.prepared_has_bg_cmds;
    layered_vk_.last_bg_fading = bg_fading;
    layered_vk_.last_transparent_bg = transparent_background_;
    layered_vk_.last_w = output_width_;
    layered_vk_.last_h = output_height_;
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::record_vk_char(render_vk::Target target)
{
    if (backend_ != WallpaperBackend::Vulkan || !vk_renderer_ || !target.commands ||
        !target.image_view || target.width != output_width_ || target.height != output_height_)
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid layered Vulkan character target");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    const int w = output_width_;
    const int h = output_height_;
    const float cx = static_cast<float>(w) * 0.5f;
    const float cy = static_cast<float>(h) * 0.5f;
    const std::array<float, 4> zero_clear{0.0f, 0.0f, 0.0f, 0.0f};
    const bool in_crossfade = layered_vk_.prepared_in_crossfade && vk_previous_renderer_;
    const float fade_alpha = layered_vk_.prepared_fade_alpha;
    const float char_alpha =
        in_crossfade ? fade_alpha
                     : (controller_.switch_state() == application::SwitchState::Idle ? 1.0f
                                                                                     : fade_alpha);
    const bool mirror = controller_.mirror();

    if (in_crossfade)
    {
        vk_previous_renderer_->render(
            target,
            {cx, cy, 1.0f, zero_clear, 1.0f - fade_alpha,
             controller_.previous_program()->mirror()},
            render_vk::TargetContents::Preserve);
        vk_renderer_->render(target, {cx, cy, 1.0f, zero_clear, fade_alpha, mirror},
                             render_vk::TargetContents::Preserve);
    }
    else
    {
        vk_renderer_->render(target, {cx, cy, 1.0f, zero_clear, char_alpha, mirror},
                             render_vk::TargetContents::Preserve);
    }

    const RenderFrame bounds_frame =
        in_crossfade ? controller_.current_instance()->frame()
                     : (!layered_vk_.prepared_char_verts.empty()
                            ? RenderFrame{layered_vk_.prepared_char_verts,
                                          controller_.current_instance()->frame().indices,
                                          controller_.current_instance()->frame().commands}
                            : controller_.current_instance()->frame());
    render_vk::ScreenRect char_bounds =
        compute_visible_char_bounds(bounds_frame, w, h, cx, cy, char_alpha, mirror);
    if (in_crossfade)
    {
        char_bounds = union_screen_rect(
            char_bounds,
            compute_visible_char_bounds(controller_.previous_instance()->frame(), w, h, cx, cy,
                                        1.0f - fade_alpha,
                                        controller_.previous_program()->mirror()));
    }
    layered_vk_.prev_screen_char_bounds = char_bounds;
    layered_vk_.last_char_origin = controller_.origin();
    layered_vk_.has_last_char_origin = true;
    layered_vk_.last_char_visible = true;
    layered_vk_.last_in_crossfade = in_crossfade;
    layered_vk_.last_mirror = mirror;
    layered_vk_.last_char_alpha = char_alpha;
    layered_vk_.last_char_renderer = vk_renderer_.get();

    if (!in_crossfade && controller_.current_instance())
    {
        const RenderFrame raw = controller_.current_instance()->frame();
        const auto verts = !layered_vk_.prepared_char_verts.empty()
                               ? layered_vk_.prepared_char_verts
                               : raw.vertices;
        if (layered_vk_.prepared_used_triangle_diff &&
            layered_vk_.last_presented_vertices.size() == verts.size() &&
            layered_vk_.moved_flags_scratch.size() == verts.size())
        {
            for (std::size_t vi = 0; vi < verts.size(); ++vi)
            {
                if (layered_vk_.moved_flags_scratch[vi] != 0U)
                    layered_vk_.last_presented_vertices[vi] = verts[vi];
            }
        }
        else
        {
            layered_vk_.last_presented_vertices.assign(verts.begin(), verts.end());
        }
        layered_vk_.last_commands.assign(raw.commands.begin(), raw.commands.end());
        layered_vk_.last_mask_commands.assign(raw.mask_commands.begin(), raw.mask_commands.end());
        layered_vk_.last_index_revision = raw.index_revision;
        layered_vk_.last_indices_count = raw.indices.size();
        layered_vk_.last_char_valid = true;
    }
    else
    {
        layered_vk_.last_char_valid = false;
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::record_vk_ui_layer(render_vk::Target target, int32_t layer_index,
                                                     nekomote_vk_rect layer_rect)
{
    if (backend_ != WallpaperBackend::Vulkan || !target.commands || !target.image_view ||
        target.width != output_width_ || target.height != output_height_ || layer_index < 0 ||
        layer_index >= static_cast<int32_t>(render_vk::UiRenderer::kLayeredSlotCount))
    {
        set_error(NEKOMOTE_ERROR_INVALID_INPUT, "invalid layered Vulkan UI target");
        return NEKOMOTE_ERROR_INVALID_INPUT;
    }
    const render_vk::ScreenRect sr{layer_rect.left, layer_rect.top, layer_rect.right,
                                   layer_rect.bottom};
    vk_ui_renderer_.record_deferred_layer(target, static_cast<std::size_t>(layer_index), sr);
    return NEKOMOTE_OK;
}
#endif

ui::Painter* WallpaperInstance::painter()
{
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan)
        return &vk_ui_renderer_;
#endif
    return &ui_renderer_;
}

bool WallpaperInstance::ui_captures_mouse()
{
    const bool captured =
        panel_.ui_ready &&
        (ui_context_.mouse_in_rect(panel_.icon.x, panel_.icon.y, panel_.icon.size,
                                   panel_.icon.size) ||
         (panel_.sidebar.animation > .05f &&
          ui_context_.mouse_in_rect(panel_.sidebar.x, panel_.sidebar.y, panel_.sidebar.width,
                                    panel_.sidebar.height)) ||
         panel_.icon.dragging || panel_.sidebar.dragging ||
         ((panel_.volume_dragging || panel_.min_fps_dragging) && ui_context_.mouse_down()));
    ui_context_.set_captures_mouse(captured);
    return captured;
}

void WallpaperInstance::draw_ui(float dt)
{
    if (!panel_.ui_ready)
        return;
    if (!panel_.sidebar.open)
    {
        panel_.volume_dragging = false;
        panel_.min_fps_dragging = false;
    }
    ui_context_.begin_frame();
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan)
        vk_ui_renderer_.mark_layer(0);
#endif
    fps_overlay_.render(*painter(), controller_.config());
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan)
        vk_ui_renderer_.mark_layer(1);
#endif
    if (ui_context_.toggle_icon(panel_.icon, panel_.icon_texture))
        panel_.sidebar.open = !panel_.sidebar.open;
#if defined(NEKOMOTE_HAS_VULKAN)
    if (backend_ == WallpaperBackend::Vulkan)
        vk_ui_renderer_.mark_layer(2);
#endif
    ui_context_.sidebar(panel_.sidebar, dt);
    const bool mouse_over_icon =
        ui_context_.mouse_in_rect(panel_.icon.x, panel_.icon.y, panel_.icon.size, panel_.icon.size);
    const bool mouse_over_sidebar =
        panel_.sidebar.animation > 0.05f &&
        ui_context_.mouse_in_rect(panel_.sidebar.x, panel_.sidebar.y, panel_.sidebar.width,
                                  panel_.sidebar.height);
    ui_context_.set_captures_mouse(mouse_over_icon || mouse_over_sidebar || panel_.icon.dragging ||
                                   panel_.sidebar.dragging || panel_.volume_dragging ||
                                   panel_.min_fps_dragging);
    if (panel_.sidebar.animation > 0.001f)
    {
        ui::MenuState menu;
        menu.sidebar = panel_.sidebar;
        menu.min_fps = panel_.min_fps;
        menu.min_fps_dragging = panel_.min_fps_dragging;
        menu.locked = panel_.locked;
        menu.muted = panel_.muted;
        menu.volume = panel_.volume;
        menu.volume_dragging = panel_.volume_dragging;
        menu.outputs = host_outputs_;
        menu.active_output = active_host_output_;
        menu.gpus = host_gpus_;
        menu.show_auto_gpu = show_auto_gpu_;
        menu.active_gpu = active_host_gpu_;
        menu.can_exit = can_exit_;
        const bool was_slider_dragging = panel_.volume_dragging || panel_.min_fps_dragging;
        const float prev_cfg_vol = controller_.config().volume;
        const int prev_cfg_min_fps = controller_.config().min_fps;
        const bool suppress_drag_save =
            was_slider_dragging && !controller_.no_save() && !controller_.config_path().empty();
        if (suppress_drag_save)
            controller_.set_no_save(true);
        if (auto* p = painter())
        {
            try
            {
                ui::build_sidebar(ui_context_, *p, controller_.catalog(), controller_, menu,
                                  output_height_);
            }
            catch (...)
            {
                if (suppress_drag_save)
                    controller_.set_no_save(false);
                throw;
            }
        }
        if (suppress_drag_save)
        {
            controller_.set_no_save(false);
            if (std::abs(controller_.config().volume - prev_cfg_vol) > 0.0001f ||
                controller_.config().min_fps != prev_cfg_min_fps)
            {
                deferred_config_save_ = true;
                deferred_save_deadline_ =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            }
        }
        panel_.sidebar = menu.sidebar;
        panel_.min_fps = menu.min_fps;
        panel_.min_fps_dragging = menu.min_fps_dragging;
        panel_.locked = menu.locked;
        if (menu.exit_requested)
            exit_requested_ = true;
        if (menu.selected_output_index >= 0 &&
            static_cast<std::size_t>(menu.selected_output_index) < host_outputs_.size())
        {
            pending_output_selection_ = menu.selected_output_index;
            active_host_output_ =
                host_outputs_[static_cast<std::size_t>(menu.selected_output_index)].id;
            presentation_dirty_ = true;
        }
        if (menu.selected_gpu_index >= -1 &&
            (menu.selected_gpu_index == -1 ||
             static_cast<std::size_t>(menu.selected_gpu_index) < host_gpus_.size()))
        {
            pending_gpu_selection_ = menu.selected_gpu_index;
            active_host_gpu_ = menu.selected_gpu_index < 0
                                   ? std::string{}
                                   : host_gpus_[static_cast<std::size_t>(menu.selected_gpu_index)].id;
            presentation_dirty_ = true;
        }
        const bool muted_changed = panel_.muted != menu.muted;
        panel_.muted = menu.muted;
        const bool volume_changed = std::abs(panel_.volume - menu.volume) > 0.0001f;
        panel_.volume = menu.volume;
        panel_.volume_dragging = menu.volume_dragging;
        if (was_slider_dragging && !panel_.volume_dragging && !panel_.min_fps_dragging)
            flush_deferred_config_save();
        if (muted_changed)
            set_muted(panel_.muted);
        else if (volume_changed && audio_device_)
            audio_device_->set_volume(panel_.muted ? 0.0f : panel_.volume);
    }
    if ((panel_.icon.moved || panel_.sidebar.moved) && !panel_.icon.dragging &&
        !panel_.sidebar.dragging)
    {
        controller_.save_ui_layout({panel_.icon.x, panel_.icon.y},
                                   {panel_.sidebar.x, panel_.sidebar.y}, panel_.sidebar.is_free);
        panel_.icon.moved = panel_.sidebar.moved = false;
    }
    panel_.icon.position_reset = panel_.sidebar.position_reset = false;
    ui_context_.end_frame();
    painter()->end_frame();
}

nekomote_error WallpaperInstance::pointer_move(double x, double y,
                                               application::WallpaperController::PointerTime now)
{
    if (!initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    if (!has_last_pointer_ || std::abs(x - last_pointer_x_) + std::abs(y - last_pointer_y_) >= 0.5)
    {
        last_pointer_x_ = x;
        last_pointer_y_ = y;
        has_last_pointer_ = true;
        // 仅在按住左键或正在拖拽角色时收紧亚像素门控；日常桌面/外部窗口被动目光跟随保持 0.50px 门控，
        // 兼顾高刷顺滑眼动跟踪与静止躯干零重绘低占用。
        if (primary_button_down_ || controller_.is_dragging())
            note_user_interaction();
    }
    const float px = static_cast<float>(x);
    const float py = static_cast<float>(y);
    ui_context_.mouse_move(x, y);
    const float cx = px - static_cast<float>(output_width_) * .5f;
    const float cy = py - static_cast<float>(output_height_) * .5f;
    // 悬停在 UI 控件或锁定位置时取消角色拖拽手势，但保持目光持续跟随鼠标。
    if (ui_captures_mouse() || panel_.locked)
        controller_.cancel_pointer_gesture();
    controller_.pointer_move({cx, cy}, now);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::pointer_enter(double x, double y)
{
    if (!initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    last_pointer_x_ = x;
    last_pointer_y_ = y;
    has_last_pointer_ = true;
    note_user_interaction();
    ui_context_.mouse_move(x, y);
    (void)ui_captures_mouse();
    const float cx = static_cast<float>(x) - static_cast<float>(output_width_) * .5f;
    const float cy = static_cast<float>(y) - static_cast<float>(output_height_) * .5f;
    controller_.pointer_enter({cx, cy});
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::pointer_leave()
{
    primary_button_down_ = false;
    panel_.volume_dragging = false;
    panel_.min_fps_dragging = false;
    if (!initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    note_user_interaction();
    controller_.pointer_leave();
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::touch(float x, float y)
{
    if (!initialized_ || paused_ || minimized_ || panel_.locked)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    note_user_interaction();
    ui_context_.mouse_move(x, y);
    if (ui_captures_mouse())
        return NEKOMOTE_OK;
    const float cx = x - static_cast<float>(output_width_) * .5f;
    const float cy = y - static_cast<float>(output_height_) * .5f;
    controller_.touch({cx, cy});
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::mouse_button(int button, int action,
                                               application::WallpaperController::PointerTime now)
{
    if (button == 0)
        primary_button_down_ = (action == 1);
    if (!initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    note_user_interaction();
    ui_context_.mouse_button(button, action);
    if (ui_captures_mouse() || panel_.locked || paused_ || minimized_)
    {
        controller_.cancel_pointer_gesture();
        return NEKOMOTE_OK;
    }
    if (button == 0)
    {
        const Vec2 position{ui_context_.mouse_x() - static_cast<float>(output_width_) * .5f,
                            ui_context_.mouse_y() - static_cast<float>(output_height_) * .5f};
        if (action == 1)
            controller_.pointer_press(position, now);
        else
            controller_.pointer_release(position, now);
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::mouse_scroll(double amount)
{
    if (!initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    note_user_interaction();
    ui_context_.mouse_scroll(amount);
    if (ui_captures_mouse())
        return NEKOMOTE_OK;
    if (panel_.locked)
        return NEKOMOTE_OK;
    // 高刷滚轮连续缩放期间合并磁盘写入，避免每次滚轮刻度都在渲染线程同步创建临时文件并重命名。
    const bool defer_scroll_save = !controller_.no_save() && !controller_.config_path().empty();
    if (defer_scroll_save)
        controller_.set_no_save(true);
    controller_.zoom_at({ui_context_.mouse_x() - static_cast<float>(output_width_) * .5f,
                         ui_context_.mouse_y() - static_cast<float>(output_height_) * .5f},
                        amount);
    if (defer_scroll_save)
    {
        controller_.set_no_save(false);
        deferred_config_save_ = true;
        deferred_save_deadline_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::key(int key, int action)
{
    if (action != 1 || !initialized_)
        return NEKOMOTE_OK;
    presentation_dirty_ = true;
    note_user_interaction();
    switch (key)
    {
        case NEKOMOTE_KEY_SPACE:
            paused_ = !paused_;
            controller_.set_paused(paused_);
            break;
        case NEKOMOTE_KEY_F:
            if (output_width_ > 0 && output_height_ > 0)
                controller_.fit_to_output(output_width_, output_height_);
            break;
        case NEKOMOTE_KEY_R:
            controller_.reset();
            break;
        case NEKOMOTE_KEY_TAB:
        {
            const int count = static_cast<int>(controller_.catalog().characters.size());
            if (count > 0)
                controller_.request_switch_character((controller_.current_character_index() + 1) %
                                                     count);
            break;
        }
        case NEKOMOTE_KEY_B:
        case NEKOMOTE_KEY_N:
        {
            const int count = static_cast<int>(controller_.catalog().backgrounds.size());
            if (count > 0)
            {
                int cur = controller_.current_background_index();
                controller_.request_switch_background(cur < 0 ? 0 : (cur + 1) % count);
            }
            break;
        }
        case NEKOMOTE_KEY_C:
            controller_.request_clear_background();
            break;
        case NEKOMOTE_KEY_DIGIT_1:
        case NEKOMOTE_KEY_DIGIT_2:
        case NEKOMOTE_KEY_DIGIT_3:
        case NEKOMOTE_KEY_DIGIT_4:
        case NEKOMOTE_KEY_DIGIT_5:
        case NEKOMOTE_KEY_DIGIT_6:
        case NEKOMOTE_KEY_DIGIT_7:
        case NEKOMOTE_KEY_DIGIT_8:
        case NEKOMOTE_KEY_DIGIT_9:
        {
            const int index = key - NEKOMOTE_KEY_DIGIT_1;
            const int count = static_cast<int>(controller_.catalog().characters.size());
            if (index < count)
                controller_.request_switch_character(index);
            break;
        }
    }
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::switch_character(int index)
{
    presentation_dirty_ = true;
    note_user_interaction();
    controller_.request_switch_character(index);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::switch_background(int index)
{
    presentation_dirty_ = true;
    note_user_interaction();
    controller_.request_switch_background(index);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::clear_background()
{
    presentation_dirty_ = true;
    note_user_interaction();
    controller_.request_clear_background();
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::fit()
{
    presentation_dirty_ = true;
    note_user_interaction();
    if (output_width_ > 0 && output_height_ > 0)
        controller_.fit_to_output(output_width_, output_height_);
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::reset()
{
    presentation_dirty_ = true;
    note_user_interaction();
    controller_.reset();
    return NEKOMOTE_OK;
}

int WallpaperInstance::character_count() const
{
    return static_cast<int>(controller_.catalog().characters.size());
}

const char* WallpaperInstance::character_name(int index) const
{
    const auto& chars = controller_.catalog().characters;
    if (index < 0 || index >= static_cast<int>(chars.size()))
        return nullptr;
    name_buffer_ = chars[index].name;
    return name_buffer_.c_str();
}

int WallpaperInstance::background_count() const
{
    return static_cast<int>(controller_.catalog().backgrounds.size());
}

const char* WallpaperInstance::background_name(int index) const
{
    const auto& bgs = controller_.catalog().backgrounds;
    if (index < 0 || index >= static_cast<int>(bgs.size()))
        return nullptr;
    name_buffer_ = bgs[index].name;
    return name_buffer_.c_str();
}

int WallpaperInstance::current_character() const
{
    return controller_.current_character_index();
}

int WallpaperInstance::current_background() const
{
    return controller_.current_background_index();
}

const char* WallpaperInstance::current_character_name() const
{
    name_buffer_ = controller_.current_character_name();
    return name_buffer_.c_str();
}

bool WallpaperInstance::has_background() const
{
    return controller_.has_background();
}

bool WallpaperInstance::paused() const
{
    return paused_;
}

bool WallpaperInstance::muted() const
{
    return panel_.muted;
}

bool WallpaperInstance::ui_open() const
{
    return panel_.sidebar.open;
}

int WallpaperInstance::fps_limit() const
{
    return controller_.config().fps;
}

int WallpaperInstance::min_fps() const noexcept
{
    return std::clamp(controller_.config().min_fps,
                      application::WallpaperConfig::kMinConfigurableMinFps,
                      application::WallpaperConfig::kMaxConfigurableMinFps);
}

float WallpaperInstance::fade_alpha() const
{
    return controller_.fade_alpha();
}

nekomote_hit_kind WallpaperInstance::hit_test(double x, double y) const
{
    if (!initialized_ || output_width_ <= 0 || output_height_ <= 0 || !std::isfinite(x) ||
        !std::isfinite(y))
        return NEKOMOTE_HIT_NONE;

    const float px = static_cast<float>(x);
    const float py = static_cast<float>(y);
    const auto in_rect = [](float rx, float ry, float rw, float rh, float tx, float ty) noexcept
    { return tx >= rx && tx <= rx + rw && ty >= ry && ty <= ry + rh; };

    if (panel_.ui_ready)
    {
        const float eff_h = std::max(panel_.sidebar.height, 44.0f);
        if (panel_.icon.dragging || panel_.sidebar.dragging || panel_.volume_dragging ||
            panel_.min_fps_dragging ||
            in_rect(panel_.icon.x, panel_.icon.y, panel_.icon.size, panel_.icon.size, px, py) ||
            (panel_.sidebar.animation > 0.05f &&
             in_rect(panel_.sidebar.x, panel_.sidebar.y, panel_.sidebar.width, eff_h, px, py)))
            return NEKOMOTE_HIT_UI;
    }

    const auto* inst = const_cast<application::WallpaperController&>(controller_).current_instance();
    if (!inst)
        return NEKOMOTE_HIT_NONE;

    const float dx = px - static_cast<float>(output_width_) * 0.5f;
    const float dy = py - static_cast<float>(output_height_) * 0.5f;

    // Check authored touch ellipses in centered presented output coordinates.
    for (const auto& zone : inst->touch_regions())
    {
        if (!zone || zone->radius.x <= 0.0f || zone->radius.y <= 0.0f)
            continue;
        const float ex = (dx - zone->center.x) / zone->radius.x;
        const float ey = (dy - zone->center.y) / zone->radius.y;
        if (ex * ex + ey * ey <= 1.0f)
            return NEKOMOTE_HIT_CHARACTER;
    }

    // Check prepared character mesh triangles in pre-flip model frame space.
    const float mx = controller_.mirror() ? -dx : dx;
    const float my = dy;
    const RenderFrame frame = inst->frame();
    const auto verts = frame.vertices;
    const auto indices = frame.indices;
    if (frame.revision != 0 && frame.revision == hit_bbox_revision_)
    {
        if (!hit_bbox_nonempty_ || mx < hit_min_x_ || mx > hit_max_x_ || my < hit_min_y_ ||
            my > hit_max_y_)
            return NEKOMOTE_HIT_NONE;
    }
    else
    {
        float bmin_x = std::numeric_limits<float>::infinity();
        float bmax_x = -std::numeric_limits<float>::infinity();
        float bmin_y = std::numeric_limits<float>::infinity();
        float bmax_y = -std::numeric_limits<float>::infinity();
        for (const auto& v : verts)
        {
            if (v.color[3] <= 0.005f)
                continue;
            bmin_x = std::min(bmin_x, v.x);
            bmax_x = std::max(bmax_x, v.x);
            bmin_y = std::min(bmin_y, v.y);
            bmax_y = std::max(bmax_y, v.y);
        }
        hit_bbox_revision_ = frame.revision;
        hit_bbox_nonempty_ = std::isfinite(bmin_x);
        hit_min_x_ = bmin_x;
        hit_max_x_ = bmax_x;
        hit_min_y_ = bmin_y;
        hit_max_y_ = bmax_y;
        if (!hit_bbox_nonempty_ || mx < hit_min_x_ || mx > hit_max_x_ || my < hit_min_y_ ||
            my > hit_max_y_)
            return NEKOMOTE_HIT_NONE;
    }
    for (const auto& cmd : frame.commands)
    {
        const std::size_t end =
            static_cast<std::size_t>(cmd.first_index) + static_cast<std::size_t>(cmd.index_count);
        if (end > indices.size())
            continue;
        for (std::size_t i = cmd.first_index; i + 2 < end; i += 3)
        {
            const std::uint32_t i0 = indices[i];
            const std::uint32_t i1 = indices[i + 1];
            const std::uint32_t i2 = indices[i + 2];
            if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size())
                continue;
            const auto& v0 = verts[i0];
            const auto& v1 = verts[i1];
            const auto& v2 = verts[i2];
            if (v0.color[3] <= 0.005f && v1.color[3] <= 0.005f && v2.color[3] <= 0.005f)
                continue;
            const float min_x = std::min({v0.x, v1.x, v2.x});
            const float max_x = std::max({v0.x, v1.x, v2.x});
            const float min_y = std::min({v0.y, v1.y, v2.y});
            const float max_y = std::max({v0.y, v1.y, v2.y});
            if (mx < min_x || mx > max_x || my < min_y || my > max_y)
                continue;
            const auto cross = [](float ax, float ay, float bx, float by, float tx,
                                  float ty) noexcept
            { return (bx - ax) * (ty - ay) - (by - ay) * (tx - ax); };
            const float c0 = cross(v0.x, v0.y, v1.x, v1.y, mx, my);
            const float c1 = cross(v1.x, v1.y, v2.x, v2.y, mx, my);
            const float c2 = cross(v2.x, v2.y, v0.x, v0.y, mx, my);
            const bool has_neg = (c0 < 0.0f) || (c1 < 0.0f) || (c2 < 0.0f);
            const bool has_pos = (c0 > 0.0f) || (c1 > 0.0f) || (c2 > 0.0f);
            if (!(has_neg && has_pos))
                return NEKOMOTE_HIT_CHARACTER;
        }
    }
    return NEKOMOTE_HIT_NONE;
}

int WallpaperInstance::audio_state() const
{
    if (!audio_device_)
        return 0;
    switch (audio_device_->snapshot().state)
    {
        case audio::DeviceState::Connecting:
            return 1;
        case audio::DeviceState::Ready:
            return 2;
        case audio::DeviceState::Playing:
            return 3;
        case audio::DeviceState::Paused:
            return 4;
        case audio::DeviceState::Failed:
            return 5;
    }
    return 0;
}

float WallpaperInstance::audio_rms() const
{
    if (!audio_device_)
        return 0.0f;
    return audio_device_->snapshot().rms;
}

int WallpaperInstance::audio_error() const
{
    if (!audio_device_)
        return 0;
    return audio_device_->snapshot().error;
}

bool WallpaperInstance::debug_log() const noexcept
{
    return controller_.config().debug_log;
}

std::string WallpaperInstance::last_error() const
{
    return error_string_;
}

nekomote_error WallpaperInstance::set_host_outputs(std::vector<ui::HostChoice> outputs,
                                                   std::string active_id)
{
    host_outputs_ = std::move(outputs);
    active_host_output_ = std::move(active_id);
    panel_.text_ready = false;
    presentation_dirty_ = true;
    return NEKOMOTE_OK;
}

nekomote_error WallpaperInstance::set_host_gpus(std::vector<ui::HostChoice> gpus, bool show_auto,
                                                std::string active_id)
{
    host_gpus_ = std::move(gpus);
    show_auto_gpu_ = show_auto;
    active_host_gpu_ = std::move(active_id);
    panel_.text_ready = false;
    presentation_dirty_ = true;
    return NEKOMOTE_OK;
}

int WallpaperInstance::poll_output_selection() noexcept
{
    const int value = pending_output_selection_;
    pending_output_selection_ = -1;
    return value;
}

int WallpaperInstance::poll_gpu_selection() noexcept
{
    const int value = pending_gpu_selection_;
    pending_gpu_selection_ = -2;
    return value;
}

void WallpaperInstance::get_ui_view(int* open, int* expanded_drawer,
                                    float* scroll_y) const noexcept
{
    if (open)
        *open = panel_.sidebar.open ? 1 : 0;
    if (expanded_drawer)
        *expanded_drawer = panel_.sidebar.expanded_drawer;
    if (scroll_y)
        *scroll_y = panel_.sidebar.scroll_y;
}

void WallpaperInstance::set_ui_view(bool open, int expanded_drawer, float scroll_y) noexcept
{
    panel_.sidebar.open = open;
    panel_.sidebar.animation = open ? 1.0f : 0.0f;
    panel_.sidebar.expanded_drawer = expanded_drawer;
    panel_.sidebar.scroll_y = std::isfinite(scroll_y) && scroll_y > 0.0f ? scroll_y : 0.0f;
    presentation_dirty_ = true;
}

nekomote_error WallpaperInstance::set_exit_enabled(bool enabled) noexcept
{
    if (can_exit_ != enabled)
    {
        can_exit_ = enabled;
        panel_.text_ready = false;
        presentation_dirty_ = true;
    }
    return NEKOMOTE_OK;
}

bool WallpaperInstance::poll_exit_request() noexcept
{
    const bool requested = exit_requested_;
    exit_requested_ = false;
    return requested;
}

} // namespace nekomote::abi
