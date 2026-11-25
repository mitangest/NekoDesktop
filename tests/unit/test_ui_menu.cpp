#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nekomote/ui/fps_overlay.hpp>
#include <nekomote/ui/menu.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using namespace nekomote::ui;

namespace
{
namespace fs = std::filesystem;

class RecordingPainter : public Painter
{
  public:
    int vw{800}, vh{1080};
    FontMetrics* metrics{nullptr};
    struct TextCall
    {
        float x;
        float y;
        std::string text;
        Color color;
    };
    std::vector<TextCall> texts;
    struct Rect
    {
        float x;
        float y;
        float w;
        float h;
    };
    std::vector<Rect> rects;
    std::vector<Rect> clips;

    void begin_frame() override {}
    void end_frame() override {}
    void draw_rounded_rect(float x, float y, float w, float h, float, Color, Color, float) override
    {
        rects.push_back({x, y, w, h});
    }
    void draw_text(float x, float y, const char* text, float, Color color) override
    {
        texts.push_back({x, y, text, color});
    }
    void draw_icon(float, float, float, float, std::uint32_t, Color) override {}
    void draw_circle(float, float, float, Color, Color, float) override {}
    void draw_solid_rect(float, float, float, float, Color) override {}
    void draw_arrow(float, float, float, bool, Color) override {}
    void push_clip_rect(float x, float y, float w, float h) override
    {
        clips.push_back({x, y, w, h});
    }
    void pop_clip_rect() override {}
    void set_global_alpha(float) override {}
    float global_alpha() const override
    {
        return 1.0f;
    }
    int viewport_width() const override
    {
        return vw;
    }
    int viewport_height() const override
    {
        return vh;
    }
    FontMetrics* font() override
    {
        return metrics;
    }
    bool is_initialized() const override
    {
        return true;
    }

    bool contains(const std::string& text) const
    {
        return std::any_of(texts.begin(), texts.end(),
                           [&](const TextCall& call) { return call.text == text; });
    }

    std::size_t index_of(const std::string& text) const
    {
        for (std::size_t i = 0; i < texts.size(); ++i)
            if (texts[i].text == text)
                return i;
        return std::string::npos;
    }

    const TextCall* find(const std::string& text) const
    {
        for (const auto& call : texts)
            if (call.text == text)
                return &call;
        return nullptr;
    }
};

struct MenuFixture
{
    fs::path root;
    nekomote::application::WallpaperController controller;
    Context ctx;
    RecordingPainter painter;
    MenuState menu;

    MenuFixture()
    {
        root = fs::temp_directory_path() /
               ("nekomote-menu-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root / "characters" / "chocola" / "casual");
        fs::create_directories(root / "backgrounds");
        std::ofstream(root / "characters" / "chocola" / "casual" / "model.nkm").put('x');
        std::ofstream(root / "characters" / "chocola" / "casual" / "session.nks.json").put('x');
        {
            std::ofstream f(root / "characters" / "characters.json");
            f << R"({"chocola/casual":{"en":"Casual · Original","zh-CN":"日常·原版",)"
              << R"("zh-TW":"日常·原版","ja":"私服・オリジナル"}})";
        }
        std::ofstream(root / "backgrounds" / "BG_07A.png").put('x');
        {
            std::ofstream f(root / "backgrounds" / "background.json");
            f << R"({"BG_07A.png":{"en":"Seaside","zh-CN":"海滨餐厅露台",)"
              << R"("zh-TW":"海濱餐廳露台","ja":"海辺のレストラン"}})";
        }

        REQUIRE(controller.scan_assets(root));
        menu.sidebar.open = true;
        menu.sidebar.animation = 1.0f;
        ctx.init(&painter);
    }

    ~MenuFixture()
    {
        fs::remove_all(root);
    }

    void render()
    {
        render(controller.catalog());
    }

    void render(const nekomote::application::AssetCatalog& catalog)
    {
        painter.texts.clear();
        painter.rects.clear();
        painter.clips.clear();
        build_sidebar(ctx, painter, catalog, controller, menu, painter.vh);
        ctx.end_frame();
    }

    void click_drawer(int index)
    {
        if (menu.sidebar.expanded_drawer != index)
        {
            render();
            const float header_y = 52.0f + static_cast<float>(index) * 42.0f;
            ctx.mouse_move(8.0f + 132.0f, header_y + 21.0f);
            ctx.mouse_button(0, 1);
            render();
            ctx.mouse_button(0, 0);
        }
        render();
        REQUIRE(menu.sidebar.expanded_drawer == index);
    }
};
} // namespace

TEST_CASE("Expanding a long drawer preserves free sidebar placement", "[ui_menu]")
{
    MenuFixture fixture;
    auto catalog = fixture.controller.catalog();
    catalog.character_groups.front().items.resize(50);
    auto& sidebar = fixture.menu.sidebar;
    sidebar.expanded_char_group = 0;
    sidebar.is_free = true;
    sidebar.x = 300.0f;
    sidebar.y = 600.0f;
    const auto render = [&]
    {
        fixture.ctx.sidebar(sidebar);
        fixture.render(catalog);
    };
    const auto click_first_drawer = [&]
    {
        fixture.ctx.mouse_move(sidebar.x + 100.0f, sidebar.y + 44.0f + 21.0f);
        fixture.ctx.mouse_button(0, 1);
        render();
        fixture.ctx.mouse_button(0, 0);
        render();
    };

    render();
    REQUIRE(sidebar.y == 600.0f);
    click_first_drawer();
    REQUIRE(sidebar.expanded_drawer == 0);
    REQUIRE(sidebar.height == 864.0f);
    REQUIRE(sidebar.x == 300.0f);
    REQUIRE(sidebar.y < 600.0f);
    REQUIRE(sidebar.y + sidebar.height <= static_cast<float>(fixture.painter.vh));
    REQUIRE(sidebar.is_free);
    REQUIRE_FALSE(sidebar.position_reset);

    click_first_drawer();
    REQUIRE(sidebar.expanded_drawer == -1);
    REQUIRE(sidebar.height < 864.0f);
    REQUIRE(sidebar.x == 300.0f);
    REQUIRE(sidebar.is_free);
    REQUIRE_FALSE(sidebar.position_reset);
}

TEST_CASE("Sidebar height follows four fifths of the output on resize", "[ui_menu]")
{
    MenuFixture fixture;
    auto catalog = fixture.controller.catalog();
    catalog.character_groups.front().items.resize(50);
    auto& sidebar = fixture.menu.sidebar;
    sidebar.expanded_drawer = 0;
    sidebar.expanded_char_group = 0;
    for (const int height : {1080, 720, 480, 80, 55, 32, 0})
    {
        CAPTURE(height);
        fixture.painter.vh = height;
        fixture.render(catalog);
        REQUIRE(sidebar.height == static_cast<float>(height) * 0.8f);
        REQUIRE_FALSE(fixture.painter.rects.empty());
        REQUIRE(fixture.painter.rects.front().h == sidebar.height);
        for (const auto& clip : fixture.painter.clips)
        {
            REQUIRE(clip.h >= 0.0f);
            REQUIRE(clip.y >= sidebar.y);
            REQUIRE(clip.y + clip.h <= sidebar.y + sidebar.height);
        }
        if (sidebar.height > 44.0f + 34.0f)
        {
            const auto& scrollbar = fixture.painter.rects.back();
            REQUIRE(scrollbar.y >= sidebar.y + 44.0f);
            REQUIRE(scrollbar.h > 0.0f);
            REQUIRE(scrollbar.y + scrollbar.h <= sidebar.y + sidebar.height - 34.0f);
        }
        else
        {
            REQUIRE(fixture.painter.rects.size() == 1);
            REQUIRE(sidebar.scroll_y == 0.0f);
        }
    }
}

TEST_CASE("Sidebar scroll keeps the header and project footer fixed", "[ui_menu]")
{
    MenuFixture fixture;
    fixture.painter.vh = 480;
    auto catalog = fixture.controller.catalog();
    catalog.character_groups.front().items.resize(50);
    auto& sidebar = fixture.menu.sidebar;
    sidebar.expanded_drawer = 0;
    sidebar.expanded_char_group = 0;
    fixture.render(catalog);
    const float footer_top = sidebar.y + sidebar.height - 34.0f;
    const auto text_y = [&](const char* label)
    {
        const auto* call = fixture.painter.find(label);
        REQUIRE(call != nullptr);
        return call->y;
    };
    const float title_y = text_y("NekoDesktop");
    const float footer_y = text_y("NekoDesktop v0.9.02 · mitang");
    const float first_group_y = text_y("巧克力");
    REQUIRE(footer_y >= footer_top);
    REQUIRE(footer_y + 12.0f <= sidebar.y + sidebar.height);
    for (const float scroll : {64.0f, 1000000.0f})
    {
        sidebar.scroll_y = scroll;
        fixture.render(catalog);
        REQUIRE(sidebar.scroll_y > 0.0f);
        REQUIRE(sidebar.scroll_y < 1000000.0f);
        REQUIRE(text_y("NekoDesktop") == title_y);
        REQUIRE(text_y("NekoDesktop v0.9.02 · mitang") == footer_y);
        if (scroll == 64.0f)
            REQUIRE(text_y("巧克力") == first_group_y - sidebar.scroll_y);
        else
            REQUIRE_FALSE(fixture.painter.contains("巧克力"));
        const auto& clip = fixture.painter.clips.back();
        REQUIRE(clip.y == sidebar.y + 44.0f);
        REQUIRE(clip.y + clip.h == footer_top);
        const auto& scrollbar = fixture.painter.rects.back();
        REQUIRE(scrollbar.y >= clip.y);
        REQUIRE(scrollbar.y + scrollbar.h <= footer_top);
    }
    REQUIRE(text_y("设置") + 15.0f <= footer_top);
    sidebar.expanded_drawer = -1;
    fixture.render(catalog);
    REQUIRE(sidebar.scroll_y == 0.0f);
    REQUIRE(sidebar.height < static_cast<float>(fixture.painter.vh) * 0.8f);
}

TEST_CASE("Only the sidebar choice area responds to the scroll wheel", "[ui_menu]")
{
    MenuFixture fixture;
    fixture.painter.vh = 480;
    auto catalog = fixture.controller.catalog();
    catalog.character_groups.front().items.resize(50);
    auto& sidebar = fixture.menu.sidebar;
    sidebar.expanded_drawer = 0;
    sidebar.expanded_char_group = 0;
    fixture.render(catalog);
    const float x = sidebar.x + 100.0f;
    const auto scroll_at = [&](float px, float py, double delta)
    {
        fixture.ctx.mouse_move(px, py);
        fixture.ctx.mouse_scroll(delta);
        fixture.render(catalog);
    };
    scroll_at(x, sidebar.y + 80.0f, -3);
    REQUIRE(sidebar.scroll_y == 96.0f);
    scroll_at(x, sidebar.y + 20.0f, -3);
    REQUIRE(sidebar.scroll_y == 96.0f);
    scroll_at(x, sidebar.y + sidebar.height - 16.0f, -3);
    REQUIRE(sidebar.scroll_y == 96.0f);
    scroll_at(sidebar.x + sidebar.width + 10.0f, sidebar.y + 80.0f, -3);
    REQUIRE(sidebar.scroll_y == 96.0f);
    scroll_at(x, sidebar.y + 80.0f, 1);
    REQUIRE(sidebar.scroll_y == 64.0f);
}

TEST_CASE("Fixed sidebar footer blocks clicks on the choices beneath it", "[ui_menu]")
{
    MenuFixture fixture;
    fixture.painter.vh = 480;
    auto catalog = fixture.controller.catalog();
    catalog.character_groups.front().items.resize(7);
    auto& sidebar = fixture.menu.sidebar;
    sidebar.expanded_drawer = 0;
    sidebar.expanded_char_group = 0;
    fixture.render(catalog);

    const float header_y = sidebar.y + 44.0f + 42.0f + 34.0f + 7.0f * 34.0f;
    REQUIRE(header_y > sidebar.y + sidebar.height - 34.0f);
    REQUIRE(header_y + 21.0f < sidebar.y + sidebar.height);
    fixture.ctx.mouse_move(sidebar.x + 100.0f, header_y + 21.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.render(catalog);
    REQUIRE(sidebar.expanded_drawer == 0);
    fixture.ctx.mouse_button(0, 0);
    fixture.render(catalog);

    sidebar.scroll_y = 200.0f;
    fixture.render(catalog);
    fixture.ctx.mouse_move(sidebar.x + 100.0f, header_y + 21.0f - sidebar.scroll_y);
    fixture.ctx.mouse_button(0, 1);
    fixture.render(catalog);
    REQUIRE(sidebar.expanded_drawer == 1);
}

TEST_CASE("Sidebar renders Simplified Chinese strings and omits language switcher", "[ui_menu]")
{
    MenuFixture fixture;
    const int background_drawer = 1;
    const int settings_drawer = 2;

    fixture.click_drawer(settings_drawer);
    REQUIRE(fixture.painter.contains("角色选择"));
    REQUIRE(fixture.painter.contains("背景选择"));
    REQUIRE(fixture.painter.contains("设置"));
    REQUIRE(fixture.painter.contains("自适应帧率"));
    REQUIRE(fixture.painter.contains("最低帧率：45 FPS"));
    REQUIRE(fixture.painter.contains("角色"));
    REQUIRE(fixture.painter.contains("关闭声音"));
    REQUIRE(fixture.painter.contains("音量：50%"));
    REQUIRE(fixture.painter.contains("重设角色位置"));

    // 验证旧固定帧率选项与多语言切换菜单均已移除
    REQUIRE_FALSE(fixture.painter.contains("帧率限制"));
    REQUIRE_FALSE(fixture.painter.contains("无上限"));
    REQUIRE_FALSE(fixture.painter.contains("30 FPS"));
    REQUIRE_FALSE(fixture.painter.contains("60 FPS"));
    REQUIRE_FALSE(fixture.painter.contains("语言"));
    REQUIRE_FALSE(fixture.painter.contains("Language"));
    REQUIRE_FALSE(fixture.painter.contains("English"));
    REQUIRE_FALSE(fixture.painter.contains("繁體中文"));
    REQUIRE_FALSE(fixture.painter.contains("日本語"));

    const auto char_pos = fixture.painter.index_of("角色选择");
    const auto background_pos = fixture.painter.index_of("背景选择");
    const auto settings_pos = fixture.painter.index_of("设置");
    REQUIRE(char_pos != std::string::npos);
    REQUIRE(background_pos != std::string::npos);
    REQUIRE(settings_pos != std::string::npos);
    REQUIRE(char_pos < background_pos);
    REQUIRE(background_pos < settings_pos);

    fixture.click_drawer(background_drawer);
    REQUIRE(fixture.painter.contains("固定背景"));
    REQUIRE(fixture.painter.contains("海滨餐厅露台"));

    fixture.click_drawer(0);
    REQUIRE(fixture.painter.contains("巧克力"));
    fixture.menu.sidebar.expanded_char_group = 0;
    fixture.render();
    REQUIRE(fixture.painter.contains("日常·原版"));
}

TEST_CASE("Position lock preference persists only after a panel action", "[ui_menu][config]")
{
    MenuFixture fixture;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);
    fixture.click_drawer(2);
    REQUIRE_FALSE(fs::exists(path));
    const auto* option = fixture.painter.find("锁定人物位置与大小");
    REQUIRE(option != nullptr);
    fixture.ctx.mouse_move(option->x + 20, option->y + 7);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.locked);
    REQUIRE(nekomote::application::WallpaperConfig::load(path).lock_transform);
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    fixture.controller.set_no_save(true);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE_FALSE(fixture.menu.locked);
    REQUIRE(nekomote::application::WallpaperConfig::load(path).lock_transform);
}

TEST_CASE("Volume slider defaults to 50% and persists after adjustment", "[ui_menu][config]")
{
    MenuFixture fixture;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);
    REQUIRE(fixture.menu.volume == 0.5f);
    REQUIRE(fixture.controller.config().volume == 0.5f);

    fixture.click_drawer(2);
    REQUIRE(fixture.painter.contains("音量：50%"));

    const auto* volume_label = fixture.painter.find("音量：50%");
    REQUIRE(volume_label != nullptr);
    const float track_y = volume_label->y + 27.0f;
    const float track_x = volume_label->x;
    const float track_w = fixture.menu.sidebar.width - 60.0f;

    fixture.ctx.mouse_move(track_x + track_w * 0.75f, track_y);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.volume == Catch::Approx(0.75f).margin(0.01f));
    REQUIRE(fixture.controller.config().volume == Catch::Approx(0.75f).margin(0.01f));
    REQUIRE(nekomote::application::WallpaperConfig::load(path).volume ==
            Catch::Approx(0.75f).margin(0.01f));
    REQUIRE(fixture.painter.contains("音量：75%"));

    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE_FALSE(fixture.menu.volume_dragging);
}

TEST_CASE("Volume capture ends when its control is hidden or cancelled", "[ui_menu][input]")
{
    MenuFixture fixture;
    fixture.controller.set_no_save(true);
    fixture.click_drawer(2);
    const auto* label = fixture.painter.find("音量：50%");
    REQUIRE(label);
    fixture.ctx.mouse_move(label->x + 80, label->y + 27);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.volume_dragging);

    SECTION("release outside the row")
    {
        fixture.ctx.mouse_move(1000, 1000);
        fixture.ctx.mouse_button(0, 0);
    }
    SECTION("host cancels the gesture")
    {
        fixture.ctx.cancel_pointer_input();
    }
    SECTION("scrolling or resize culls the slider")
    {
        fixture.painter.vh = 240;
    }
    SECTION("settings drawer collapses")
    {
        fixture.menu.sidebar.expanded_drawer = -1;
    }
    SECTION("menu closes before another slider draw")
    {
        fixture.menu.sidebar.open = false;
        fixture.menu.sidebar.animation = 0;
    }
    SECTION("output has no content viewport")
    {
        fixture.painter.vh = 1;
    }
    fixture.render();
    REQUIRE_FALSE(fixture.menu.volume_dragging);
}

TEST_CASE("Volume click released within one frame does not retain capture", "[ui_menu][input]")
{
    MenuFixture fixture;
    fixture.controller.set_no_save(true);
    fixture.click_drawer(2);
    const auto* label = fixture.painter.find("音量：50%");
    REQUIRE(label);
    fixture.ctx.mouse_move(label->x, label->y + 27);
    fixture.ctx.mouse_button(0, 1);
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE(fixture.menu.volume == 0.0f);
    REQUIRE_FALSE(fixture.menu.volume_dragging);
}

TEST_CASE("Footer centering follows initialization of the same font object", "[ui_menu][font]")
{
    MenuFixture fixture;
    FontMetrics metrics;
    fixture.painter.metrics = &metrics;
    fixture.render();
    if (!metrics.init("", 24))
        SKIP("No system font available for footer metric integration");
    fixture.render();
    const char* footer = "NekoDesktop v0.9.02 · mitang";
    const auto* label = fixture.painter.find(footer);
    REQUIRE(label);
    const auto width = metrics.text_width(footer, 12);
    REQUIRE(width > 0.0f);
    REQUIRE(label->x ==
            Catch::Approx(fixture.menu.sidebar.x + (fixture.menu.sidebar.width - width) * .5f));
}

TEST_CASE("Cancelling UI input does not turn a held icon into a click", "[ui_menu][input]")
{
    RecordingPainter painter;
    Context ctx;
    ctx.init(&painter);
    IconState icon;
    REQUIRE_FALSE(ctx.toggle_icon(icon, 0));
    ctx.mouse_move(icon.x + 10, icon.y + 10);
    ctx.mouse_button(0, 1);
    REQUIRE_FALSE(ctx.toggle_icon(icon, 0));
    REQUIRE(icon.dragging);
    ctx.end_frame();
    ctx.cancel_pointer_input();
    REQUIRE_FALSE(ctx.toggle_icon(icon, 0));
    REQUIRE_FALSE(icon.dragging);
    REQUIRE_FALSE(ctx.mouse_down());
}

TEST_CASE("Volume release applies its final position without an intermediate move frame",
          "[ui_menu][input]")
{
    MenuFixture fixture;
    fixture.controller.set_no_save(true);
    fixture.click_drawer(2);
    const auto* label = fixture.painter.find("音量：50%");
    REQUIRE(label);
    const float track_x = label->x;
    const float track_y = label->y + 27;
    const float track_w = fixture.menu.sidebar.width - 60;
    fixture.ctx.mouse_move(track_x + track_w * .25f, track_y);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.volume_dragging);
    REQUIRE(fixture.menu.volume == Catch::Approx(.25f));
    fixture.ctx.mouse_move(track_x + track_w * .9f, track_y);
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE(fixture.menu.volume == Catch::Approx(.9f));
    REQUIRE(fixture.controller.config().volume == Catch::Approx(.9f));
    REQUIRE_FALSE(fixture.menu.volume_dragging);
}

TEST_CASE("FPS measurement uses rendered intervals and resets across inactivity", "[fps][ui_menu]")
{
    nekomote::application::FrameRate rate;
    REQUIRE(rate.observe(10) == 0);
    for (int i = 1; i <= 30; ++i)
        rate.observe(10 + static_cast<double>(i) / 60);
    REQUIRE(rate.observe(10.5) == Catch::Approx(60));
    REQUIRE(rate.observe(20) == 0);
    for (int i = 1; i <= 8; ++i)
        rate.observe(20 + static_cast<double>(i) / 30);
    REQUIRE(rate.observe(20.27) == Catch::Approx(30));
    REQUIRE(rate.observe(1) == 0);
    REQUIRE(rate.observe(std::numeric_limits<double>::quiet_NaN()) == 0);
    rate.reset();
    REQUIRE(rate.observe(100) == 0);
}

TEST_CASE("FPS settings reveal positions and save only user actions", "[ui_menu][config][fps]")
{
    MenuFixture fixture;
    fixture.painter.vh = 2000;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);
    fixture.click_drawer(2);
    REQUIRE(fixture.painter.contains("开启帧数显示"));
    REQUIRE_FALSE(fixture.painter.contains("左上角"));
    REQUIRE_FALSE(fs::exists(path));
    const auto* toggle_ptr = fixture.painter.find("开启帧数显示");
    REQUIRE(toggle_ptr != nullptr);
    const auto toggle = *toggle_ptr;
    fixture.ctx.mouse_move(toggle.x + 20, toggle.y + 7);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE(fixture.painter.contains("左上角"));
    REQUIRE(fixture.painter.contains("右下角"));
    REQUIRE(nekomote::application::WallpaperConfig::load(path).show_fps);
    const auto* corner_ptr = fixture.painter.find("右下角");
    REQUIRE(corner_ptr != nullptr);
    const auto corner = *corner_ptr;
    fixture.ctx.mouse_move(corner.x + 20, corner.y + 7);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(nekomote::application::WallpaperConfig::load(path).fps_position ==
            nekomote::application::FpsPosition::BottomRight);
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    fixture.controller.set_no_save(true);
    fixture.ctx.mouse_move(toggle.x + 20, toggle.y + 7);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE_FALSE(fixture.controller.config().show_fps);
    REQUIRE(nekomote::application::WallpaperConfig::load(path).show_fps);
}

TEST_CASE("FPS overlay draws rounded pink text with white outline at four corners",
          "[fps][font][ui_menu]")
{
    RecordingPainter painter;
    FontMetrics font;
    if (!font.init("", 36))
        SKIP("No system font for FPS text metrics");
    REQUIRE(font.prepare_text("0123456789. FPS"));
    painter.metrics = &font;
    using nekomote::application::FpsPosition;
    for (auto position : {FpsPosition::TopLeft, FpsPosition::TopRight, FpsPosition::BottomLeft,
                          FpsPosition::BottomRight})
    {
        painter.texts.clear();
        draw_fps_overlay(painter, position, 59.96);
        REQUIRE(painter.texts.size() == 9);
        const auto& fill = painter.texts.back();
        REQUIRE(fill.text == "60.0 FPS");
        REQUIRE(fill.color == Style{}.reset_text);
        for (std::size_t i = 0; i < 8; ++i)
            REQUIRE(painter.texts[i].color == Color(1, 1, 1, 1));
        const bool right =
            position == FpsPosition::TopRight || position == FpsPosition::BottomRight;
        const bool bottom =
            position == FpsPosition::BottomLeft || position == FpsPosition::BottomRight;
        REQUIRE((fill.x > 400) == right);
        REQUIRE((fill.y > 540) == bottom);
        REQUIRE(fill.x + font.text_width(fill.text.c_str(), 18) <= 800.0f);
        REQUIRE(fill.y + 18 * 1.3f <= 1080.0f);
    }
    painter.texts.clear();
    draw_fps_overlay(painter, FpsPosition::TopLeft, 59.94);
    REQUIRE(painter.texts.back().text == "59.9 FPS");
    painter.texts.clear();
    FpsOverlay overlay;
    nekomote::application::WallpaperConfig config;
    overlay.render(painter, config);
    REQUIRE(painter.texts.empty());
}

TEST_CASE("Settings drawer renders and persists host output and GPU selections", "[ui_menu]")
{
    MenuFixture fixture;
    fixture.painter.vh = 2400;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);

    const std::vector<HostChoice> outputs = {
        {"\\\\.\\DISPLAY1", "DISPLAY1 (2560x1600)", "@primary"},
        {"\\\\.\\DISPLAY6", "DISPLAY6 (1920x1080)", ""},
    };
    const std::vector<HostChoice> gpus = {
        {"pci:0000:01:00.0", "RTX 5060 Laptop", ""},
        {"pci:0000:05:00.0", "AMD Radeon 610M", ""},
    };
    fixture.menu.outputs = outputs;
    fixture.menu.active_output = outputs[0].id;
    fixture.menu.gpus = gpus;
    fixture.menu.show_auto_gpu = true;
    fixture.menu.active_gpu = "";

    fixture.click_drawer(2);
    REQUIRE(fixture.painter.contains("显示屏幕"));
    REQUIRE(fixture.painter.contains("主屏"));
    REQUIRE(fixture.painter.contains("DISPLAY6 (1920x1080)"));
    REQUIRE(fixture.painter.contains("渲染显卡"));
    REQUIRE(fixture.painter.contains("自动选择"));
    REQUIRE(fixture.painter.contains("默认"));
    REQUIRE(fixture.painter.contains("AMD Radeon 610M"));

    const auto* disp_row = fixture.painter.find("DISPLAY6 (1920x1080)");
    REQUIRE(disp_row != nullptr);
    fixture.ctx.mouse_move(disp_row->x + 20.0f, disp_row->y + 6.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.menu.selected_output_index = -1;
    fixture.render();
    REQUIRE(fixture.menu.selected_output_index == 1);
    fixture.ctx.mouse_button(0, 0);

    const auto* gpu_row = fixture.painter.find("AMD Radeon 610M");
    REQUIRE(gpu_row != nullptr);
    fixture.ctx.mouse_move(gpu_row->x + 20.0f, gpu_row->y + 6.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.menu.selected_gpu_index = -2;
    fixture.render();
    REQUIRE(fixture.menu.selected_gpu_index == 1);
    fixture.ctx.mouse_button(0, 0);

    const auto saved = nekomote::application::WallpaperConfig::load(path);
    REQUIRE(saved.preferred_output == "\\\\.\\DISPLAY6");
    REQUIRE(saved.preferred_gpu == "pci:0000:05:00.0");
}

TEST_CASE("Sidebar renders exit action only when enabled and reports click", "[ui_menu]")
{
    MenuFixture fixture;

    // 默认不启用退出按钮（嵌入式宿主模式）
    fixture.render();
    REQUIRE_FALSE(fixture.painter.contains("退出程序"));

    // 独立桌面宿主启用后，未展开设置抽屉也能直接在面板底部看到并点击“退出程序”
    fixture.menu.can_exit = true;
    fixture.render();
    const auto* exit_row = fixture.painter.find("退出程序");
    REQUIRE(exit_row != nullptr);
    REQUIRE_FALSE(fixture.menu.exit_requested);

    fixture.ctx.mouse_move(exit_row->x + 24.0f, exit_row->y + 6.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.exit_requested);
    fixture.ctx.mouse_button(0, 0);

    // 展开设置抽屉后，“退出程序”同样保持在底部可交互
    fixture.menu.exit_requested = false;
    fixture.painter.vh = 2400;
    fixture.click_drawer(2);
    REQUIRE(fixture.painter.contains("重设角色位置"));
    const auto* exit_in_settings = fixture.painter.find("退出程序");
    REQUIRE(exit_in_settings != nullptr);
    fixture.ctx.mouse_move(exit_in_settings->x + 24.0f, exit_in_settings->y + 6.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.exit_requested);
    fixture.ctx.mouse_button(0, 0);
}

TEST_CASE("Settings drawer renders and persists DeBUG logging toggle", "[ui_menu][config][debug]")
{
    MenuFixture fixture;
    fixture.painter.vh = 2400;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);
    fixture.click_drawer(2);

    REQUIRE(fixture.painter.contains("调试"));
    REQUIRE(fixture.painter.contains("开启 DeBUG 日志"));
    REQUIRE_FALSE(fixture.controller.config().debug_log);
    REQUIRE_FALSE(fs::exists(path));

    const auto* dbg_ptr = fixture.painter.find("开启 DeBUG 日志");
    REQUIRE(dbg_ptr != nullptr);
    const auto dbg_row = *dbg_ptr;

    fixture.ctx.mouse_move(dbg_row.x + 20.0f, dbg_row.y + 7.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE(fixture.controller.config().debug_log);
    REQUIRE(nekomote::application::WallpaperConfig::load(path).debug_log);

    fixture.ctx.mouse_move(dbg_row.x + 20.0f, dbg_row.y + 7.0f);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE_FALSE(fixture.controller.config().debug_log);
    REQUIRE_FALSE(nekomote::application::WallpaperConfig::load(path).debug_log);
}

TEST_CASE("Minimum FPS slider defaults to 45 FPS, clamps to 15..120, and persists",
          "[ui_menu][config][fps]")
{
    MenuFixture fixture;
    fixture.painter.vh = 2400;
    const auto path = fixture.root / "panel.json";
    fixture.controller.load_config(path);
    REQUIRE(fixture.menu.min_fps == 45);
    REQUIRE(fixture.controller.config().min_fps == 45);

    fixture.click_drawer(2);
    const auto* min_label = fixture.painter.find("最低帧率：45 FPS");
    REQUIRE(min_label != nullptr);
    const float track_x = min_label->x;
    const float track_y = min_label->y + 27.0f;
    const float track_w = fixture.menu.sidebar.width - 60.0f;

    // 拖至最左端 -> 15 FPS
    fixture.ctx.mouse_move(track_x - 20.0f, track_y);
    fixture.ctx.mouse_button(0, 1);
    fixture.render();
    REQUIRE(fixture.menu.min_fps_dragging);
    REQUIRE(fixture.menu.min_fps == 15);
    REQUIRE(fixture.controller.config().min_fps == 15);
    REQUIRE(fixture.painter.contains("最低帧率：15 FPS"));

    // 拖至最右端 -> 120 FPS
    fixture.ctx.mouse_move(track_x + track_w + 20.0f, track_y);
    fixture.render();
    REQUIRE(fixture.menu.min_fps == 120);
    REQUIRE(fixture.controller.config().min_fps == 120);
    REQUIRE(fixture.painter.contains("最低帧率：120 FPS"));

    // 拖至中点 (15 + round(0.5 * 105) = 68 FPS) 并松开
    fixture.ctx.mouse_move(track_x + track_w * 0.5f, track_y);
    fixture.ctx.mouse_button(0, 0);
    fixture.render();
    REQUIRE_FALSE(fixture.menu.min_fps_dragging);
    REQUIRE(fixture.menu.min_fps == 68);
    REQUIRE(nekomote::application::WallpaperConfig::load(path).min_fps == 68);

    // 校验非法区间 min_fps 被配置解析严格拒绝
    {
        std::ofstream bad(path);
        bad << R"({"version":1,"min_fps":14})";
    }
    REQUIRE_THROWS_AS(nekomote::application::WallpaperConfig::load(path), std::invalid_argument);
    {
        std::ofstream bad(path);
        bad << R"({"version":1,"min_fps":121})";
    }
    REQUIRE_THROWS_AS(nekomote::application::WallpaperConfig::load(path), std::invalid_argument);
}

TEST_CASE("Categorized nekopara and custom packs fold cleanly in character and background drawers",
          "[ui_menu][catalog]")
{
    const fs::path root =
        fs::temp_directory_path() /
        ("nekomote-cat-menu-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "characters" / "nekopara" / "chocola" / "maid");
    fs::create_directories(root / "characters" / "custom_pack" / "my_heroine");
    fs::create_directories(root / "backgrounds" / "nekopara" / "dynamic" / "BG_01");
    fs::create_directories(root / "backgrounds" / "custom_pack");

    std::ofstream(root / "characters" / "nekopara" / "chocola" / "maid" / "model.nkm").put('x');
    std::ofstream(root / "characters" / "nekopara" / "chocola" / "maid" / "session.nks.json")
        .put('x');
    std::ofstream(root / "characters" / "custom_pack" / "my_heroine" / "model.nkm").put('x');
    std::ofstream(root / "characters" / "custom_pack" / "my_heroine" / "session.nks.json").put('x');
    std::ofstream(root / "backgrounds" / "nekopara" / "BG_07A.bc7").put('x');
    std::ofstream(root / "backgrounds" / "nekopara" / "dynamic" / "BG_01" / "A.bc7").put('x');
    {
        std::ofstream f(root / "backgrounds" / "nekopara" / "dynamic" / "BG_01" / "config.json");
        f << R"({"phases":[{"image":"A.bc7","start":"06:00"}]})";
    }
    std::ofstream(root / "backgrounds" / "custom_pack" / "room.png").put('x');
    {
        std::ofstream f(root / "names.json");
        f << R"({
  "version": 2,
  "assets_version": "0.9.0",
  "categories": {
    "nekopara": {
      "title": "nekopara",
      "character_groups": { "chocola": "巧克力" },
      "characters": { "chocola/maid": "女仆·原版" },
      "backgrounds": { "BG_07A": "八景岛水族馆广场" },
      "dynamic_backgrounds": { "BG_01": "La Soleil 初版正门" }
    },
    "custom_pack": {
      "title": "自制模型",
      "characters": { "my_heroine": "看板娘一号" },
      "backgrounds": { "room": "自制书房" }
    }
  }
})";
    }

    nekomote::application::WallpaperController controller;
    REQUIRE(controller.scan_assets(root));

    RecordingPainter painter;
    painter.vh = 1400;
    Context ctx;
    ctx.init(&painter);
    MenuState menu;
    menu.sidebar.open = true;
    menu.sidebar.animation = 1.0f;
    menu.can_exit = true;

    const auto render = [&]
    {
        painter.texts.clear();
        painter.rects.clear();
        painter.clips.clear();
        build_sidebar(ctx, painter, controller.catalog(), controller, menu, painter.vh);
        ctx.end_frame();
    };
    const auto click_text = [&](const char* label)
    {
        const auto* call = painter.find(label);
        REQUIRE(call != nullptr);
        ctx.mouse_move(call->x + 12.0f, call->y + 6.0f);
        ctx.mouse_button(0, 1);
        render();
        ctx.mouse_button(0, 0);
        render();
    };

    // 收起状态：主面板仅展示固定顶层项，不被大量角色或背景撑长
    render();
    REQUIRE(painter.contains("角色选择"));
    REQUIRE(painter.contains("背景选择"));
    REQUIRE(painter.contains("设置"));
    REQUIRE(painter.contains("退出程序"));
    REQUIRE_FALSE(painter.contains("nekopara"));
    REQUIRE_FALSE(painter.contains("巧克力"));

    // 展开“角色选择” -> 仅显示两个大类折叠行
    click_text("角色选择");
    REQUIRE(painter.contains("nekopara"));
    REQUIRE(painter.contains("自制模型"));
    REQUIRE_FALSE(painter.contains("巧克力"));
    REQUIRE_FALSE(painter.contains("看板娘一号"));

    // 展开 nekopara -> 展开巧克力 -> 显示女仆·原版
    click_text("nekopara");
    REQUIRE(painter.contains("巧克力"));
    REQUIRE_FALSE(painter.contains("女仆·原版"));
    click_text("巧克力");
    REQUIRE(painter.contains("女仆·原版"));

    // 展开“自制模型”单套模型大类 -> 直接显示看板娘一号而无需多余三级折叠
    click_text("自制模型");
    REQUIRE(painter.contains("看板娘一号"));

    // 展开“背景选择” -> 二级折叠 nekopara 与自制模型
    click_text("背景选择");
    REQUIRE(painter.contains("nekopara"));
    REQUIRE(painter.contains("自制模型"));
    REQUIRE_FALSE(painter.contains("八景岛水族馆广场"));

    click_text("nekopara");
    REQUIRE(painter.contains("固定背景"));
    REQUIRE(painter.contains("八景岛水族馆广场"));
    REQUIRE(painter.contains("动态背景"));
    REQUIRE(painter.contains("La Soleil 初版正门"));

    fs::remove_all(root);
}
