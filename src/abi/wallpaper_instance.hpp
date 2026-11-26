#pragma once

#include <nekomote/application/controller.hpp>
#include <nekomote/audio/device.hpp>
#include <nekomote/model/audio_clip.hpp>
#include <nekomote/render_gl/renderer.hpp>
#include <nekomote/render_gl/ui_renderer.hpp>
#include <nekomote/ui/fps_overlay.hpp>
#include <nekomote/ui/layout.hpp>
#include <nekomote/ui/menu.hpp>

#include <nekomote/abi.h>

#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if defined(NEKOMOTE_HAS_VULKAN)
#include <nekomote/render_vk/renderer.hpp>
#include <nekomote/render_vk/ui_renderer.hpp>
#endif

namespace nekomote::abi
{

enum class WallpaperBackend
{
    OpenGL,
    Vulkan
};

struct WallpaperPanelState
{
    ui::IconState icon{};
    ui::SidebarState sidebar{};
    int fps_limit{60};
    int min_fps{application::WallpaperConfig::kDefaultMinFps};
    bool min_fps_dragging{false};
    bool locked{false};
    bool muted{false};
    float volume{0.5f};
    bool volume_dragging{false};
    std::uint32_t icon_texture{0};
    bool ui_ready{false};
    bool text_ready{false};
};

class WallpaperInstance
{
  public:
    explicit WallpaperInstance(render_gl::GlLoader loader);
#if defined(NEKOMOTE_HAS_VULKAN)
    explicit WallpaperInstance(const render_vk::DeviceContext& ctx);
    nekomote_error set_vk_target(render_vk::Target target);
    nekomote_error prepare_vk_layers(float ui_dt, bool force_refresh,
                                     nekomote_vk_layer_plan* out_plan);
    nekomote_error record_vk_bg(render_vk::Target target);
    nekomote_error record_vk_char(render_vk::Target target);
    nekomote_error record_vk_ui_layer(render_vk::Target target, int32_t layer_index,
                                      nekomote_vk_rect layer_rect);
#endif
    ~WallpaperInstance();
    WallpaperInstance(const WallpaperInstance&) = delete;
    WallpaperInstance& operator=(const WallpaperInstance&) = delete;

    nekomote_error set_config_path(const std::filesystem::path& path);
    nekomote_error set_assets_dir(const std::filesystem::path& dir);
    nekomote_error set_no_save(bool value);
    nekomote_error set_muted(bool value);
    nekomote_error set_volume(float value);
    float volume() const noexcept;
    nekomote_error set_seed(std::uint32_t seed);
    nekomote_error set_output_size(int width, int height);
    nekomote_error set_paused(bool paused);
    nekomote_error set_output_available(bool available);
    nekomote_error set_ui_open(bool open);
    nekomote_error set_transparent_background(bool transparent);
    void set_render_target_fbo(std::uint32_t fbo);
    void reset_gpu_resources();
    nekomote_error load_initial();
    nekomote_error load_model(const std::filesystem::path& model_path,
                              const std::filesystem::path& session_path);

    nekomote_error advance(double dt);
    nekomote_error render_frame();
    nekomote_error render_ui(float dt);
    [[nodiscard]] bool needs_render() const noexcept
    {
        return presentation_dirty_ || controller_.has_pending_background();
    }

    nekomote_error pointer_move(double x, double y,
                                application::WallpaperController::PointerTime now);
    nekomote_error pointer_enter(double x, double y);
    nekomote_error pointer_leave();
    nekomote_error touch(float x, float y);
    nekomote_error mouse_button(int button, int action,
                                application::WallpaperController::PointerTime now);
    nekomote_error mouse_scroll(double amount);
    nekomote_error key(int key, int action);

    nekomote_error switch_character(int index);
    nekomote_error switch_background(int index);
    nekomote_error clear_background();
    nekomote_error fit();
    nekomote_error reset();

    int character_count() const;
    const char* character_name(int index) const;
    int background_count() const;
    const char* background_name(int index) const;
    int current_character() const;
    int current_background() const;
    const char* current_character_name() const;
    bool has_background() const;
    bool paused() const;
    bool muted() const;
    bool ui_open() const;
    bool debug_log() const noexcept;
    int fps_limit() const;
    int min_fps() const noexcept;
    float fade_alpha() const;
    nekomote_hit_kind hit_test(double x, double y) const;

    nekomote_error set_host_outputs(std::vector<ui::HostChoice> outputs, std::string active_id);
    nekomote_error set_host_gpus(std::vector<ui::HostChoice> gpus, bool show_auto,
                                 std::string active_id);
    int poll_output_selection() noexcept;
    int poll_gpu_selection() noexcept;
    void get_ui_view(int* open, int* expanded_drawer, float* scroll_y) const noexcept;
    void set_ui_view(bool open, int expanded_drawer, float scroll_y) noexcept;
    nekomote_error set_exit_enabled(bool enabled) noexcept;
    bool poll_exit_request() noexcept;

    int audio_state() const;
    float audio_rms() const;
    int audio_error() const;

    std::string last_error() const;

  private:
    void finish_candidate_gpu(const application::CandidateCpu& candidate);
    void create_audio_device(application::CandidateCpu& candidate);
    void retire_audio_device() noexcept;
    void apply_background(const std::filesystem::path& path, double fade_duration, int bg_index);
    void draw_ui(float dt);
    ui::Painter* painter();
    bool ui_captures_mouse();
    void handle_switch_poll();
    void handle_background_poll();
    nekomote_error check_session();
    void flush_deferred_config_save() noexcept;
    void note_user_interaction() noexcept;
    RenderFrame interpolate_character_frame(const application::SessionInstance* inst,
                                            RenderFrame raw);

    render_gl::GlLoader loader_;
    application::WallpaperController controller_;
    application::ControllerConfig controller_cfg_;

    WallpaperBackend backend_{WallpaperBackend::OpenGL};
    std::unique_ptr<render_gl::Renderer> renderer_;
    std::unique_ptr<render_gl::Renderer> previous_renderer_;
    std::unique_ptr<render_gl::Renderer> background_renderer_;
    std::unique_ptr<audio::Device> audio_device_;
    std::shared_ptr<const model::AudioBank> audio_clips_;
    std::vector<std::future<void>> retired_audio_tasks_;
    render_gl::UiRenderer ui_renderer_;
#if defined(NEKOMOTE_HAS_VULKAN)
    render_vk::DeviceContext vk_ctx_{};
    render_vk::Target vk_target_{};
    bool vk_target_set_{false};
    std::unique_ptr<render_vk::Renderer> vk_renderer_;
    std::unique_ptr<render_vk::Renderer> vk_previous_renderer_;
    std::unique_ptr<render_vk::Renderer> vk_background_renderer_;
    render_vk::UiRenderer vk_ui_renderer_;
#endif
    ui::Context ui_context_;
    ui::FpsOverlay fps_overlay_;
    WallpaperPanelState panel_;

    TextureId current_background_id_{0};
    int current_background_width_{0}, current_background_height_{0};
    std::filesystem::path current_background_path_;
    std::filesystem::path assets_dir_;
    std::filesystem::path config_path_override_;
    mutable std::string name_buffer_;

    int output_width_{0};
    int output_height_{0};
    std::uint32_t render_target_fbo_{0};
    int last_render_width_{0};
    int last_render_height_{0};
    bool paused_{false};
    bool minimized_{false};
    bool output_unavailable_{false};
    bool assets_scanned_{false};
    bool config_path_locked_{false};
    bool initialized_{false};
    bool mute_forced_{false};
    bool transparent_background_{false};
    bool presentation_dirty_{true};
    std::vector<ui::HostChoice> host_outputs_;
    std::string active_host_output_;
    int pending_output_selection_{-1};
    std::vector<ui::HostChoice> host_gpus_;
    bool show_auto_gpu_{false};
    std::string active_host_gpu_;
    int pending_gpu_selection_{-2};
    bool can_exit_{false};
    bool exit_requested_{false};
    mutable std::uint64_t hit_bbox_revision_{0};
    mutable bool hit_bbox_nonempty_{false};
    mutable float hit_min_x_{0.0f};
    mutable float hit_max_x_{0.0f};
    mutable float hit_min_y_{0.0f};
    mutable float hit_max_y_{0.0f};
    struct SubtickInterpolator
    {
        struct NodeSlice
        {
            std::uint32_t offset{0};
            std::uint32_t count{0};
        };

        const application::SessionInstance* session{nullptr};
        std::uint64_t last_tick{0};
        std::uint64_t last_source_revision{0};
        std::uint64_t synthetic_revision{1};
        Vec2 last_origin{};
        float last_scale{1.0f};
        std::shared_ptr<const FrameProducer> producer = std::make_shared<FrameProducer>();
        std::vector<RenderVertex> prev_vertices;
        std::vector<RenderVertex> curr_vertices;
        std::vector<RenderVertex> blended_vertices;
        std::vector<NodeSlice> prev_nodes;
        std::vector<NodeSlice> curr_nodes;
        bool initialized{false};

        void reset() noexcept
        {
            session = nullptr;
            initialized = false;
            last_tick = 0;
            last_source_revision = 0;
            last_origin = {};
            last_scale = 1.0f;
            prev_nodes.clear();
            curr_nodes.clear();
        }
    } subtick_;
    bool deferred_config_save_{false};
    std::chrono::steady_clock::time_point deferred_save_deadline_{};
    std::chrono::steady_clock::time_point last_interaction_time_{};
    double last_pointer_x_{0.0};
    double last_pointer_y_{0.0};
    bool has_last_pointer_{false};
    bool primary_button_down_{false};
    bool deterministic_seed_set_{false};
#if defined(NEKOMOTE_HAS_VULKAN)
    struct LayeredVkState
    {
        bool bg_valid{false};
        const render_vk::Renderer* last_bg_renderer{nullptr};
        std::uint32_t last_bg_single_tex{0};
        const FrameProducer* last_bg_producer{nullptr};
        std::uint64_t last_bg_revision{0};
        bool last_has_bg{false};
        bool last_bg_fading{false};
        bool last_transparent_bg{false};
        int last_w{0}, last_h{0};
        bool prepared_has_bg_cmds{false};
        bool prepared_in_crossfade{false};
        float prepared_fade_alpha{1.0f};
        bool prepared_used_triangle_diff{false};
        std::span<const RenderVertex> prepared_char_verts{};

        render_vk::ScreenRect char_surf{};
        render_vk::ScreenRect prev_screen_char_bounds{};
        bool was_drag_arena{false};
        Vec2 last_char_origin{};
        bool has_last_char_origin{false};
        int last_char_vis_x{0};
        int last_char_vis_y{0};
        bool has_char_vis_pos{false};
        std::chrono::steady_clock::time_point drag_arena_until{};
        std::chrono::steady_clock::time_point drag_arena_max_until{};
        bool had_recent_char_motion{false};
        int shrink_hold_frames{0};
        bool last_char_visible{false};
        bool last_char_valid{false};
        bool last_in_crossfade{false};
        bool last_mirror{false};
        float last_char_alpha{1.0f};
        const render_vk::Renderer* last_char_renderer{nullptr};
        std::uint64_t last_index_revision{0};
        std::size_t last_indices_count{0};
        std::vector<DrawCommand> last_commands;
        std::vector<DrawCommand> last_mask_commands;
        std::vector<RenderVertex> last_presented_vertices;
        std::vector<std::uint8_t> moved_flags_scratch;

        void reset() noexcept
        {
            bg_valid = false;
            last_bg_renderer = nullptr;
            last_bg_single_tex = 0;
            last_bg_producer = nullptr;
            last_bg_revision = 0;
            last_has_bg = false;
            last_bg_fading = false;
            last_transparent_bg = false;
            last_w = last_h = 0;
            prepared_has_bg_cmds = false;
            prepared_in_crossfade = false;
            prepared_fade_alpha = 1.0f;
            prepared_used_triangle_diff = false;
            prepared_char_verts = {};
            char_surf = {};
            prev_screen_char_bounds = {};
            was_drag_arena = false;
            last_char_origin = {};
            has_last_char_origin = false;
            last_char_vis_x = last_char_vis_y = 0;
            has_char_vis_pos = false;
            drag_arena_until = {};
            drag_arena_max_until = {};
            had_recent_char_motion = false;
            shrink_hold_frames = 0;
            last_char_visible = false;
            last_char_valid = false;
            last_in_crossfade = false;
            last_mirror = false;
            last_char_alpha = 1.0f;
            last_char_renderer = nullptr;
            last_index_revision = 0;
            last_indices_count = 0;
            last_commands.clear();
            last_mask_commands.clear();
            last_presented_vertices.clear();
        }
    } layered_vk_;
#endif
    std::string error_string_;
};

} // namespace nekomote::abi
