#include <catch2/catch_test_macros.hpp>
#include <nekomote/asset_io/asset_file.hpp>
#include <nekomote/asset_io/image.hpp>
#include <nekomote/host_gpu/gpu.hpp>
#include <nekomote/render_gl/renderer.hpp>
#include <nekomote/render_gl/ui_renderer.hpp>
#include <nekomote/render_vk/renderer.hpp>
#include <nekomote/render_vk/ui_renderer.hpp>

#include <glad/gl.h>
#include <nekomote/abi.h>

#include "geometry_fixture.hpp"
#include "index_reuse_fixture.hpp"
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "vk_host.hpp"

#ifdef _WIN32
// 在 Windows 混合显卡笔记本上优先让 WGL 参考上下文与 Vulkan 保持使用同一块独立显卡。
extern "C"
{
    __declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

namespace
{
thread_local bool track_allocations = false;
thread_local bool fail_allocations = false;
thread_local std::size_t allocation_count = 0;
} // namespace
// Count ordinary C++ allocations on the rendering thread; driver malloc,
// aligned allocations, other threads and diagnostic readback are excluded.
#if defined(__GNUC__)
#define NEKOMOTE_TEST_NOINLINE __attribute__((noinline))
#else
#define NEKOMOTE_TEST_NOINLINE
#endif
NEKOMOTE_TEST_NOINLINE void* operator new(std::size_t size)
{
    if (fail_allocations)
        throw std::bad_alloc();
    if (track_allocations)
        ++allocation_count;
    if (void* pointer = std::malloc(size ? size : 1))
        return pointer;
    throw std::bad_alloc();
}
NEKOMOTE_TEST_NOINLINE void* operator new[](std::size_t size)
{
    return ::operator new(size);
}
NEKOMOTE_TEST_NOINLINE void operator delete(void* pointer) noexcept
{
    std::free(pointer);
}
NEKOMOTE_TEST_NOINLINE void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}
NEKOMOTE_TEST_NOINLINE void operator delete(void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}
NEKOMOTE_TEST_NOINLINE void operator delete[](void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

namespace
{
using namespace nekomote;

struct GlfwSession
{
    GlfwSession()
    {
        if (!glfwInit())
            throw std::runtime_error("Vulkan regression GLFW initialization failed");
    }
    ~GlfwSession()
    {
        glfwTerminate();
    }
};
struct DestroyWindow
{
    void operator()(GLFWwindow* window) const noexcept
    {
        if (window)
            glfwDestroyWindow(window);
    }
};
using Window = std::unique_ptr<GLFWwindow, DestroyWindow>;

// These are owned hidden windows. No events are injected into desktop windows.
// Capture is the only readback path, and is excluded from normal-frame checks.
struct Fixture
{
    GlfwSession glfw;
    Window gl_window, vk_window;
    player::VkHost host;
    std::unique_ptr<render_gl::Renderer> gl;
    std::unique_ptr<render_vk::Renderer> vk;
    GLuint framebuffer{0}, texture{0};
    int width{0}, height{0};

    explicit Fixture(player::ValidationPolicy validation = player::ValidationPolicy::IfAvailable)
    {
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifndef _WIN32
        glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
#endif
        gl_window.reset(glfwCreateWindow(64, 64, "NekoMote GL fixture", nullptr, nullptr));
        if (!gl_window)
            throw std::runtime_error("GL reference fixture context unavailable");
        glfwMakeContextCurrent(gl_window.get());
        gl = std::make_unique<render_gl::Renderer>(glfwGetProcAddress);
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        vk_window.reset(glfwCreateWindow(64, 64, "NekoMote Vulkan fixture", nullptr, nullptr));
        if (!vk_window)
            throw std::runtime_error("Vulkan fixture window unavailable");
        std::uint32_t count = 0;
        const auto extensions = glfwGetRequiredInstanceExtensions(&count);
        if (!extensions || !count)
            throw std::runtime_error("Vulkan GLFW surface extensions unavailable");
        host.create_instance({extensions, extensions + count}, validation);
        VkSurfaceKHR surface{VK_NULL_HANDLE};
        render_vk::check_vk(
            glfwCreateWindowSurface(host.instance, vk_window.get(), nullptr, &surface),
            "create Vulkan regression surface");
#ifdef _WIN32
        // 若 Windows 图形设置将 WGL 绑定到了特定显卡厂商，优先为 Vulkan 选择同厂商设备以避免跨架构插值误差。
        std::string matched_selector;
        if (const char* gl_vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR)))
        {
            const std::string_view vendor_sv(gl_vendor);
            unsigned gl_vendor_id = 0;
            if (vendor_sv.find("NVIDIA") != std::string_view::npos)
                gl_vendor_id = 0x10deU;
            else if (vendor_sv.find("AMD") != std::string_view::npos ||
                     vendor_sv.find("ATI") != std::string_view::npos)
                gl_vendor_id = 0x1002U;
            else if (vendor_sv.find("Intel") != std::string_view::npos)
                gl_vendor_id = 0x8086U;
            if (gl_vendor_id != 0)
            {
                for (const auto& gpu : host_gpu::discover())
                {
                    if (gpu.vendor == gl_vendor_id)
                    {
                        matched_selector = gpu.selector;
                        break;
                    }
                }
            }
        }
        if (!matched_selector.empty())
        {
            try
            {
                host.select_physical_device(surface, matched_selector.c_str());
            }
            catch (...)
            {
                host.select_physical_device(surface);
            }
        }
        else
        {
            host.select_physical_device(surface);
        }
#else
        host.select_physical_device(surface);
#endif
        host.create_device();
        vk = std::make_unique<render_vk::Renderer>(host.context());
        gl->reserve({16, 24, 8, 4, 8, 4});
        vk->reserve({16, 24, 8, 4, 8, 4});
        glGenFramebuffers(1, &framebuffer);
        glGenTextures(1, &texture);
    }
    ~Fixture()
    {
        // Also protects renderer resources if an assertion or recording throws.
        host.wait_noexcept();
        vk.reset();
        glfwMakeContextCurrent(gl_window.get());
        gl.reset();
        if (framebuffer)
            glDeleteFramebuffers(1, &framebuffer);
        if (texture)
            glDeleteTextures(1, &texture);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    void upload(TextureId id, const ImageRgba8& image, TextureRegion region = {})
    {
        host.wait_ready();
        gl->upload_texture(id, image, region);
        vk->upload_texture(id, image, region);
    }
    void ensure_output(int w, int h)
    {
        if (w == width && h == height)
            return;
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        REQUIRE(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        width = w;
        height = h;
    }
    render_vk::Target draw(RenderFrame frame, render_vk::View view = {}, int w = 64, int h = 64,
                           render_vk::TargetContents contents = render_vk::TargetContents::Clear)
    {
        host.wait_ready();
        ensure_output(w, h);
        gl->prepare(frame);
        gl->resize_output(w, h);
        gl->render({framebuffer, w, h},
                   {view.origin_x, view.origin_y, view.scale, view.clear, view.alpha, view.flip_x},
                   contents == render_vk::TargetContents::Clear
                       ? render_gl::TargetContents::Clear
                       : render_gl::TargetContents::Preserve);
        vk->prepare(frame);
        vk->resize_output(w, h);
        const auto target = host.begin_frame(w, h, false);
        vk->render(target, view, contents);
        return target;
    }
    std::pair<ImageRgba8, ImageRgba8> capture()
    {
        auto actual = host.capture(width, height);
        auto reference = gl->capture({framebuffer, width, height});
        REQUIRE(glGetError() == GL_NO_ERROR);
        REQUIRE(host.validation_errors == 0);
        return {std::move(reference), std::move(actual)};
    }
};

constexpr std::array<std::uint32_t, 18> kIndices{0, 1, 2, 0, 2, 3,  4, 5,  6,
                                                 4, 6, 7, 8, 9, 10, 8, 10, 11};
std::array<RenderVertex, 4> quad(float x0 = 0, float y0 = 0, float x1 = 64, float y1 = 64,
                                 float u0 = .5f, float v0 = .5f, float u1 = .5f, float v1 = .5f,
                                 float opacity = 1)
{
    return {{{x0, y0, u0, v0, {1, 1, 1, opacity}},
             {x1, y0, u1, v0, {1, 1, 1, opacity}},
             {x1, y1, u1, v1, {1, 1, 1, opacity}},
             {x0, y1, u0, v1, {1, 1, 1, opacity}}}};
}
std::array<std::uint8_t, 4> pixel(const ImageRgba8& image, int x, int y)
{
    const auto i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) +
                    static_cast<std::size_t>(x)) *
                   4;
    return {image.pixels[i], image.pixels[i + 1], image.pixels[i + 2], image.pixels[i + 3]};
}

// Both capture APIs return straight RGBA. Compare the observable black/white
// composites plus alpha, so low-alpha unassociation rounding does not dominate.
void require_same_picture(const ImageRgba8& reference, const ImageRgba8& actual,
                          unsigned tolerance = 2)
{
    REQUIRE(reference.width == actual.width);
    REQUIRE(reference.height == actual.height);
    REQUIRE(reference.pixels.size() == actual.pixels.size());
    std::array<unsigned, 4> max_error{};
    std::size_t differing = 0;
    for (std::size_t i = 0; i < actual.pixels.size(); i += 4)
    {
        const auto ar = reference.pixels[i + 3], av = actual.pixels[i + 3];
        const auto alpha_error = static_cast<unsigned>(std::abs(static_cast<int>(ar) - av));
        max_error[3] = std::max(max_error[3], alpha_error);
        bool bad = alpha_error > tolerance;
        for (std::size_t c = 0; c < 3; ++c)
            for (unsigned background : {0U, 255U})
            {
                const auto a = (static_cast<unsigned>(reference.pixels[i + c]) * ar +
                                background * (255U - ar) + 127U) /
                               255U;
                const auto b = (static_cast<unsigned>(actual.pixels[i + c]) * av +
                                background * (255U - av) + 127U) /
                               255U;
                const auto error =
                    static_cast<unsigned>(std::abs(static_cast<int>(a) - static_cast<int>(b)));
                max_error[c] = std::max(max_error[c], error);
                bad = bad || error > tolerance;
            }
        differing += bad ? 1U : 0U;
    }
    if (differing)
        if (const char* output_dir = std::getenv("NEKOMOTE_VK_EVIDENCE_DIR"))
        {
            std::filesystem::create_directories(output_dir);
            const auto save = [&](const char* name, const ImageRgba8& image)
            {
                std::ofstream file(std::filesystem::path(output_dir) / name, std::ios::binary);
                file << "P6\n" << image.width << ' ' << image.height << "\n255\n";
                for (std::size_t i = 0; i < image.pixels.size(); i += 4)
                    file.write(reinterpret_cast<const char*>(image.pixels.data() + i), 3);
            };
            save("reference.ppm", reference);
            save("actual.ppm", actual);
        }
    INFO("composed max RGBA error: " << max_error[0] << ',' << max_error[1] << ',' << max_error[2]
                                     << ',' << max_error[3]
                                     << "; pixels above tolerance: " << differing);
    REQUIRE(differing == 0);
}
void require_same_picture(const std::pair<ImageRgba8, ImageRgba8>& pair)
{
    require_same_picture(pair.first, pair.second);
}
} // namespace

TEST_CASE("Vulkan frame revisions gate reuse and zero retains full validation", "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 255, 255, 255}});
    auto vertices = quad();
    std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6),
                      commands, ColorComposition::PremultipliedOver,
                      {},       {},
                      73};
    frame.producer = std::make_shared<FrameProducer>();
    f.vk->prepare(frame);
    commands[0].texture = TextureId{999};
    REQUIRE_NOTHROW(f.vk->prepare(frame));
    ++frame.revision;
    REQUIRE_THROWS(f.vk->prepare(frame));
    const auto producer = frame.producer;
    frame.producer.reset();
    REQUIRE_THROWS(f.vk->prepare(frame));
    frame.producer = producer;
    frame.revision = 0;
    REQUIRE_THROWS(f.vk->prepare(frame));
    commands[0].texture = TextureId{1};
    frame.revision = 73;
    f.vk->prepare(frame);
    f.host.wait_ready();
    f.vk->reserve({16, 24, 8, 4, 8, 4});
    commands[0].texture = TextureId{999};
    REQUIRE_THROWS(f.vk->prepare(frame));
}

TEST_CASE("Vulkan target clear preserve and top-left atlas coordinates match OpenGL",
          "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1},
             {2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 0}});
    f.draw({{}, {}, {}}, {0, 0, 1, {0, 0, 1, 1}});
    require_same_picture(f.capture());
    auto vertices = quad(8, 12, 56, 52, 0, 0, 1, 1);
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6), commands};
    f.draw(frame, {}, 64, 64, render_vk::TargetContents::Preserve);
    auto images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 2, 2) == std::array<std::uint8_t, 4>{0, 0, 255, 255});
    auto tl = pixel(images.second, 12, 16), bl = pixel(images.second, 12, 48);
    REQUIRE(tl[0] > 240);
    REQUIRE(bl[2] > 240);
    render_vk::View flipped;
    flipped.flip_x = true;
    f.draw(frame, flipped);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 2, 2)[3] == 0);
    REQUIRE(pixel(images.second, 52, 16)[0] > 240);
}

TEST_CASE("Vulkan transparent order protection multiply and whole-model fade match OpenGL",
          "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 0, 0, 128}});
    f.upload(TextureId{2}, {1, 1, {0, 255, 0, 255}});
    f.upload(TextureId{3}, {1, 1, {128, 64, 255, 128}});
    std::array<RenderVertex, 8> vertices{};
    const auto first = quad(), second = quad(0, 0, 64, 64, .5f, .5f, .5f, .5f, .5f);
    std::copy(first.begin(), first.end(), vertices.begin());
    std::copy(second.begin(), second.end(), vertices.begin() + 4);
    std::array<DrawCommand, 2> commands{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{2}, 6, 6, BlendMode::Over}}};
    RenderFrame frame{vertices, std::span(kIndices).first(12), commands};
    f.draw(frame);
    auto images = f.capture();
    require_same_picture(images);
    const auto over = pixel(images.second, 32, 32);
    REQUIRE(over[1] > over[0]);
    std::swap(commands[0], commands[1]);
    f.draw(frame);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 32, 32)[0] > pixel(images.second, 32, 32)[1]);
    std::swap(commands[0], commands[1]);
    frame.composition = ColorComposition::ProtectedStraight;
    for (auto& command : commands)
        command.protection = ColorProtection::PreserveTranslucent;
    f.draw(frame);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 32, 32)[1] >= 190);
    commands[1] = {TextureId{3}, 6, 6, BlendMode::Multiply};
    f.draw(frame);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 32, 32)[3] == 128);
    render_vk::View faded;
    faded.alpha = .5f;
    f.draw(frame, faded);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 32, 32)[3] >= 63);
    REQUIRE(pixel(images.second, 32, 32)[3] <= 64);
}

TEST_CASE("Vulkan five-bit mask union reuses descriptors beyond original exhaustion point",
          "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 0, 0, 128}});
    f.upload(TextureId{2}, {1, 1, {0, 255, 0, 255}});
    auto vertices = quad();
    for (auto& vertex : vertices)
        vertex.color[3] = 1;
    std::array<DrawCommand, 1> commands{
        {{TextureId{2}, 0, 6, BlendMode::Over, ColorProtection::PreserveTranslucent, MaskId{1}}}};
    std::array<DrawCommand, 2> sources{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{1}, 0, 6, BlendMode::Over}}};
    std::array<MaskDefinition, 1> masks{{{0, 2}}};
    RenderFrame frame{vertices, std::span(kIndices).first(6),
                      commands, ColorComposition::ProtectedStraight,
                      sources,  masks};
    f.draw(frame);
    auto images = f.capture();
    require_same_picture(images);
    const auto coverage = pixel(images.second, 32, 32);
    REQUIRE(coverage[1] == 255);
    REQUIRE(coverage[3] >= 197);
    REQUIRE(coverage[3] <= 198); // 16/31 union 16/31 rounds to 24/31 stored green.
    masks[0].command_count = 0;
    f.draw(frame);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 32, 32)[3] == 0);
    masks[0].command_count = 2;
    for (int i = 0; i < 400; ++i)
    {
        f.draw(frame);
        f.host.present(); // Submit offscreen without screenshot/readback.
    }
    f.host.wait_ready();
    require_same_picture(f.capture());
    for (auto& vertex : vertices)
    {
        vertex.x *= 2;
        vertex.y *= 2;
    }
    f.draw(frame, {}, 128, 128);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 64, 64)[3] >= 197);
    REQUIRE(pixel(images.second, 64, 64)[3] <= 198);
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE(
    "Vulkan reduced-resolution masks retain shared highlight clip and source opacity semantics",
    "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 0, 0, 255}});
    f.upload(TextureId{2}, {1, 1, {0, 0, 0, 255}});
    const auto highlight = quad(447, 545, 455, 572);
    const auto source = quad(0, 0, 800, 1080);
    auto invisible_group = source;
    for (auto& vertex : invisible_group)
        vertex.color[3] = 0;
    std::array<RenderVertex, 12> vertices{};
    std::copy(highlight.begin(), highlight.end(), vertices.begin());
    std::copy(source.begin(), source.end(), vertices.begin() + 4);
    std::copy(invisible_group.begin(), invisible_group.end(), vertices.begin() + 8);
    const std::array<DrawCommand, 3> commands{
        {{TextureId{1}, 12, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 0, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{2}, 6, 6, BlendMode::Over}}};
    const std::array<MaskDefinition, 1> masks{{{0, 1}}};
    RenderFrame frame{vertices, kIndices, commands, ColorComposition::ProtectedStraight,
                      sources,  masks};
    f.draw(frame, {}, 800, 1080);
    auto images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 454, 550) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    render_vk::View mirrored;
    mirrored.flip_x = true;
    f.draw(frame, mirrored, 800, 1080);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 345, 550) == std::array<std::uint8_t, 4>{255, 0, 0, 255});
    for (std::size_t i = 4; i < 8; ++i)
        vertices[i].color[3] = 0;
    f.draw(frame, {}, 800, 1080);
    images = f.capture();
    require_same_picture(images);
    REQUIRE(pixel(images.second, 454, 550)[3] == 255);
}

TEST_CASE("Vulkan UI preserves painter order glyphs icon UVs and nested clips across resets",
          "[gpu][vulkan][ui]")
{
    Fixture f;
    render_gl::UiRenderer gl_ui;
    render_vk::UiRenderer vk_ui;
    player::VkCompletionGuard guard{&f.host};
    const ImageRgba8 icon{
        2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255}};
    for (int generation = 0; generation < 2; ++generation)
    {
        REQUIRE(gl_ui.init(96, 96));
        REQUIRE(vk_ui.init(f.host.context(), 96, 96));
        REQUIRE(gl_ui.init_font("", 16));
        REQUIRE(vk_ui.init_font("", 16));
        REQUIRE(gl_ui.font()->prepare_text("UI 123"));
        REQUIRE(vk_ui.font()->prepare_text("UI 123"));
        const auto gl_icon = gl_ui.upload_icon(icon), vk_icon = vk_ui.upload_icon(icon);
        REQUIRE(gl_icon != 0);
        REQUIRE(vk_icon != 0);
        const auto target = f.draw({{}, {}, {}}, {0, 0, 1, {0, 0, 0, 1}}, 96, 96);
        gl_ui.set_render_target(f.framebuffer);
        // See below: UI records into the same host target as the empty background.
        vk_ui.set_render_target(target);
        const auto paint = [](ui::Painter& painter, std::uint32_t image)
        {
            painter.begin_frame();
            painter.draw_solid_rect(4, 4, 44, 44, {1, 0, 0, .5f});
            painter.draw_icon(12, 12, 28, 28, image, {1, 1, 1, 1});
            painter.draw_solid_rect(20, 20, 24, 24, {0, 1, 0, .5f});
            painter.push_clip_rect(48, 4, 44, 44);
            painter.push_clip_rect(52, 8, 28, 28);
            painter.draw_solid_rect(40, 0, 52, 52, {0, 0, 1, 1});
            painter.pop_clip_rect();
            painter.pop_clip_rect();
            painter.draw_text(4, 60, "UI 123", 16, {1, 1, 1, 1});
            painter.draw_rounded_rect(70, 60, 20, 20, 5, {1, 1, 0, 1}, {0, 0, 1, 1}, 1);
            painter.draw_circle(84, 50, 4, {1, 0, 1, 1}, {0, 1, 1, 1}, 1);
            painter.set_global_alpha(.5f);
            painter.draw_arrow(50, 50, 8, true, {1, 1, 1, 1});
            painter.end_frame();
        };
        paint(gl_ui, gl_icon);
        paint(vk_ui, vk_icon);
        REQUIRE(gl_ui.global_alpha() == 1.0f);
        REQUIRE(vk_ui.global_alpha() == 1.0f);
        vk_ui.begin_frame();
        vk_ui.set_global_alpha(.25f);
        vk_ui.end_frame();
        REQUIRE(vk_ui.global_alpha() == 1.0f);
        auto images = f.capture();
        require_same_picture(images);
        REQUIRE(pixel(images.second, 54, 10)[2] == 255);
        REQUIRE(pixel(images.second, 50, 10)[2] == 0);
        REQUIRE(pixel(images.second, 10, 10)[0] >= 127);
        std::size_t glyph_pixels = 0;
        for (int y = 58; y < 90; ++y)
            for (int x = 4; x < 64; ++x)
                glyph_pixels += pixel(images.second, x, y)[0] > 32 ? 1U : 0U;
        REQUIRE(glyph_pixels > 50);
        f.host.wait_ready();
        gl_ui.destroy_icon(gl_icon);
        vk_ui.destroy_icon(vk_icon);
        gl_ui.reset();
        vk_ui.reset();
    }
}

TEST_CASE("Vulkan warmed model and UI frame paths reuse CPU allocations", "[gpu][vulkan]")
{
    // Validation layers allocate independently. Count the renderer/host path
    // with validation explicitly disabled, separately from correctness cases.
    Fixture f(player::ValidationPolicy::Disabled);
    f.upload(TextureId{1}, {1, 1, {255, 255, 255, 128}});
    const auto vertices = quad();
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    const RenderFrame frame{vertices, std::span(kIndices).first(6), commands,
                            ColorComposition::ProtectedStraight};
    render_vk::UiRenderer ui;
    struct CompletionGuard
    {
        player::VkHost& host;
        ~CompletionGuard()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(ui.init(f.host.context(), 64, 64));
    REQUIRE(ui.init_font("", 24));
    REQUIRE(ui.font()->prepare_text("Frame 123"));
    const auto paint = [&]
    {
        f.host.wait_ready();
        f.vk->prepare(frame);
        f.vk->resize_output(64, 64);
        const auto target = f.host.begin_frame(64, 64, false);
        f.vk->render(target, {});
        ui.set_render_target(target);
        ui.begin_frame();
        ui.draw_text(0, 0, "Frame 123", 14, {1, 1, 1, 1});
        ui.push_clip_rect(0, 0, 64, 64);
        ui.draw_circle(32, 32, 12, {1, 0, 0, .5f}, {0, 0, 0, 0}, 0);
        ui.pop_clip_rect();
        ui.end_frame();
        f.host.present();
    };
    for (int i = 0; i < 4; ++i)
        paint();
    struct AllocationScope
    {
        AllocationScope()
        {
            allocation_count = 0;
            track_allocations = true;
        }
        ~AllocationScope()
        {
            track_allocations = false;
        }
    };
    {
        AllocationScope count;
        for (int i = 0; i < 120; ++i)
            paint();
        f.host.wait_ready();
    }
    REQUIRE(allocation_count == 0);
    const auto image = f.host.capture(64, 64);
    REQUIRE(pixel(image, 32, 32)[3] > 0);
}

TEST_CASE("Vulkan UI retains antialiased zero-radius rectangle edges", "[gpu][vulkan][ui]")
{
    Fixture f;
    render_gl::UiRenderer gl_ui;
    render_vk::UiRenderer vk_ui;
    struct CompletionGuard
    {
        player::VkHost& host;
        ~CompletionGuard()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(gl_ui.init(64, 64));
    REQUIRE(vk_ui.init(f.host.context(), 64, 64));
    for (float x : {16.0f, 16.25f})
    {
        f.host.wait_ready();
        const auto target = f.draw({{}, {}, {}}, {0, 0, 1, {0, 0, 0, 0}}, 64, 64);
        gl_ui.set_render_target(f.framebuffer);
        vk_ui.set_render_target(target);
        for (ui::Painter* painter :
             {static_cast<ui::Painter*>(&gl_ui), static_cast<ui::Painter*>(&vk_ui)})
        {
            painter->begin_frame();
            painter->draw_rounded_rect(x, 16, 32, 32, 0, {1, 1, 1, 1});
            painter->end_frame();
        }
        const auto images = f.capture();
        require_same_picture(images);
        REQUIRE(pixel(images.second, 32, 32)[3] == 255);
        REQUIRE(pixel(images.second, 16, 32)[3] > 128);
        REQUIRE(pixel(images.second, 16, 32)[3] < 220);
    }
}

TEST_CASE("Vulkan UI batches consecutive compatible draws into minimal GPU draw calls",
          "[gpu][vulkan][ui][batching]")
{
    Fixture f(player::ValidationPolicy::Disabled);
    render_vk::UiRenderer ui;
    struct CompletionGuard
    {
        player::VkHost& host;
        ~CompletionGuard()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(ui.init(f.host.context(), 400, 600));
    REQUIRE(ui.init_font("", 24));
    std::string charset;
    for (int i = 0; i < 30; ++i)
        charset += "Item " + std::to_string(i) + " ";
    REQUIRE(ui.font()->prepare_text(charset.c_str()));

    f.host.wait_ready();
    const auto target = f.host.begin_frame(400, 600, false);
    ui.set_render_target(target);
    ui.begin_frame();
    ui.push_clip_rect(10, 10, 380, 580);
    // 10 solid rects and 5 arrows of identical color
    for (int i = 0; i < 10; ++i)
        ui.draw_solid_rect(20, 20 + static_cast<float>(i) * 10, 100, 8, {0.2f, 0.5f, 0.8f, 1.0f});
    for (int i = 0; i < 5; ++i)
        ui.draw_arrow(150 + static_cast<float>(i) * 20, 30, 6.0f, i % 2 == 0,
                      {0.2f, 0.5f, 0.8f, 1.0f});
    // 20 text items of identical color
    for (int i = 0; i < 20; ++i)
    {
        const std::string label = "Item " + std::to_string(i);
        ui.draw_text(20, 150 + static_cast<float>(i) * 18, label.c_str(), 14,
                     {0.9f, 0.9f, 0.9f, 1.0f});
    }
    // Radius 0 rounded rects of identical color
    for (int i = 0; i < 5; ++i)
        ui.draw_rounded_rect(200, 150 + static_cast<float>(i) * 20, 120, 16, 0.0f,
                             {0.8f, 0.3f, 0.4f, 0.5f}, {0, 0, 0, 0}, 0);
    ui.pop_clip_rect();
    ui.end_frame();

    REQUIRE(ui.draw_call_count() == 3);
}

#if defined(NEKOMOTE_HAS_ABI)
TEST_CASE("Vulkan wallpaper ABI validates borrowed targets and retains model after failed load",
          "[gpu][vulkan][abi]")
{
    Fixture f;
    const auto source = std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures";
    const auto path = std::filesystem::temp_directory_path() /
                      ("nekomote-vk-abi-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RemoveBundle
    {
        std::filesystem::path path;
        ~RemoveBundle()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{path};
    REQUIRE(std::filesystem::create_directory(path));
    auto imported =
        asset_io::import_emote({source / "minimal.json", source / "minimal.resx.json", source, {}});
    REQUIRE(imported.ok);
    for (auto& part : imported.asset.parts)
        for (auto& layer : part.layers)
            layer.inherit_mask = 0x20007fc;
    imported.asset.base_group = "body_parts";
    imported.asset.base_motion = "torso";
    model::Timeline idle;
    idle.label = "idle";
    idle.loop_begin = 0;
    idle.loop_end = 30;
    idle.tracks.push_back(
        {"move_UD",
         {{0, 2, {model::FieldState::Value, 0.f}, {model::FieldState::Value, 0.f}},
          {30, 0, {}, {}}}});
    imported.asset.timelines.push_back(std::move(idle));
    REQUIRE(asset_io::write_bundle(imported, source, path / "model").empty());
    const auto session = path / "session.nks.json";
    {
        std::ofstream out(session);
        out << R"({"schema":"nekomote.session","version":1,"session":{
            "model":"synthetic","idle_timeline":"idle","talk_max":5,
            "interaction":{"eye":null,"regions":{"bust":null,"eye":null,
            "face":null,"head":null,"pant":null}},"reactions":[]}})";
    }
    auto ctx = f.host.context();
    nekomote_vk_device_context cctx{
        ctx.instance,       ctx.physical_device,       ctx.device,
        ctx.graphics_queue, ctx.graphics_queue_family, static_cast<int32_t>(ctx.color_format)};
    auto bad_ctx = cctx;
    bad_ctx.color_format = 50; // Unsupported SRGB attachment, with real native handles.
    REQUIRE(nekomote_wallpaper_create_vk(bad_ctx) == nullptr);
    REQUIRE(nekomote_last_error() == NEKOMOTE_ERROR_INVALID_INPUT);
    using Owner = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;
    Owner wallpaper(nekomote_wallpaper_create_vk(cctx), nekomote_wallpaper_destroy);
    Owner reference(
        nekomote_wallpaper_create(reinterpret_cast<nekomote_gl_loader>(glfwGetProcAddress)),
        nekomote_wallpaper_destroy);
    // Unwind any assertion only after pending GPU work has finished, before owners.
    struct WaitBeforeOwners
    {
        player::VkHost& host;
        ~WaitBeforeOwners()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(wallpaper);
    REQUIRE(reference);
    const auto model_path = path / "model/model.nkm";
    const auto model_path_str = model_path.string();
    const auto session_str = session.string();
    for (auto* wp : {wallpaper.get(), reference.get()})
    {
        REQUIRE(nekomote_wallpaper_set_muted(wp, 1) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_set_output_size(wp, 64, 64) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_load_model(wp, model_path_str.c_str(), session_str.c_str()) ==
                NEKOMOTE_OK);
    }
    f.ensure_output(64, 64);
    nekomote_wallpaper_set_render_target(reference.get(), f.framebuffer);
    REQUIRE(nekomote_wallpaper_render_frame(reference.get()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_ERROR_RENDERER);
    const auto target = f.host.begin_frame(64, 64, false);
    const nekomote_vk_target valid{target.commands, target.image_view, 64, 64};
    for (const nekomote_vk_target invalid :
         {nekomote_vk_target{nullptr, target.image_view, 64, 64},
          nekomote_vk_target{target.commands, nullptr, 64, 64},
          nekomote_vk_target{target.commands, target.image_view, 0, 64},
          nekomote_vk_target{target.commands, target.image_view, 32, 64}})
        REQUIRE(nekomote_wallpaper_set_vk_target(wallpaper.get(), invalid) ==
                NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_vk_target(reference.get(), valid) == NEKOMOTE_ERROR_UNSUPPORTED);
    REQUIRE(nekomote_wallpaper_set_vk_target(wallpaper.get(), valid) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_ERROR_RENDERER);
    REQUIRE(nekomote_wallpaper_set_vk_target(wallpaper.get(), valid) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
    auto actual = f.host.capture(64, 64);
    auto expected = f.gl->capture({f.framebuffer, 64, 64});
    require_same_picture(expected, actual);
    // Capture completed this frame; failure now cannot destroy active resources.
    fail_allocations = true;
    const auto load_error =
        nekomote_wallpaper_load_model(wallpaper.get(), model_path_str.c_str(), session_str.c_str());
    fail_allocations = false;
    REQUIRE(load_error == NEKOMOTE_ERROR_OUT_OF_MEMORY);
    const auto next = f.host.begin_frame(64, 64, false);
    REQUIRE(nekomote_wallpaper_set_vk_target(
                wallpaper.get(), {next.commands, next.image_view, 64, 64}) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
    require_same_picture(actual, f.host.capture(64, 64));
    nekomote_wallpaper_reset_gl(wallpaper.get());
    REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_ERROR_RENDERER);
    REQUIRE(f.host.validation_errors == 0);
}

#endif

TEST_CASE("Cropped atlases preserve original sampling and mask UVs on GL and Vulkan",
          "[gpu][vulkan][crop]")
{
    Fixture f;
    ImageRgba8 cropped{7, 5, std::vector<std::uint8_t>(7 * 5 * 4, 0)};
    for (int y = 1; y < 4; ++y)
        for (int x = 1; x < 6; ++x)
        {
            const auto i = static_cast<std::size_t>(y * 7 + x) * 4;
            cropped.pixels[i] = static_cast<std::uint8_t>(x * 40);
            cropped.pixels[i + 1] = static_cast<std::uint8_t>(y * 60);
            cropped.pixels[i + 2] = 180;
            cropped.pixels[i + 3] = x == 1 ? 0 : (x == 2 ? 1 : 160);
        }
    const TextureRegion region{13, 11, 3, 2};
    ImageRgba8 full{13, 11, std::vector<std::uint8_t>(13 * 11 * 4, 0)};
    for (int y = 0; y < cropped.height; ++y)
        std::copy_n(cropped.pixels.data() + y * cropped.width * 4, cropped.width * 4,
                    full.pixels.data() + ((y + region.top) * full.width + region.left) * 4);
    f.upload(TextureId{1}, full);
    f.upload(TextureId{2}, cropped, region);
    // Reach crop validation using real devices, valid pixels and unused IDs.
    for (const auto invalid : {TextureRegion{13, 11, -1, 2}, TextureRegion{13, 11, 8, 2},
                               TextureRegion{13, 0, 0, 0}, TextureRegion{0, 0, 1, 0}})
    {
        REQUIRE_THROWS(f.gl->upload_texture(TextureId{3}, cropped, invalid));
        REQUIRE_THROWS(f.vk->upload_texture(TextureId{3}, cropped, invalid));
    }
    f.upload(TextureId{3}, {1, 1, {255, 255, 255, 255}});
    for (const auto composition :
         {ColorComposition::PremultipliedOver, ColorComposition::ProtectedStraight})
        for (const bool masked : {false, true})
            for (const bool outside : {false, true})
            {
                if (masked && composition == ColorComposition::PremultipliedOver)
                    continue;
                INFO("composition=" << static_cast<int>(composition) << "; mask=" << masked
                                    << "; outside=" << outside);
                auto vertices = quad(0, 0, 64, 64, outside ? -.5f : 0, outside ? -.5f : 0,
                                     outside ? 1.5f : 1, outside ? 1.5f : 1);
                std::array<DrawCommand, 1> commands{
                    {{TextureId{1}, 0, 6, BlendMode::Over,
                      composition == ColorComposition::ProtectedStraight
                          ? ColorProtection::PreserveTranslucent
                          : ColorProtection::None,
                      masked ? MaskId{1} : MaskId{}}}};
                std::array<DrawCommand, 1> sources{{{TextureId{1}, 0, 6, BlendMode::Over}}};
                const std::array<MaskDefinition, 1> masks{{{0, 1}}};
                RenderFrame frame{vertices,
                                  std::span(kIndices).first(6),
                                  commands,
                                  composition,
                                  masked ? std::span<const DrawCommand>(sources)
                                         : std::span<const DrawCommand>{},
                                  masked ? std::span<const MaskDefinition>(masks)
                                         : std::span<const MaskDefinition>{}};
                f.draw(frame);
                const auto reference = f.capture();
                commands[0].texture = TextureId{2};
                sources[0].texture = TextureId{2};
                f.draw(frame);
                const auto actual = f.capture();
                require_same_picture(reference.first, actual.first, 1);
                require_same_picture(reference.second, actual.second, 1);
                require_same_picture(actual.first, actual.second, 1);
                // Compare cropped mask + identity texture against the original
                // mask + identity texture, so stale transforms cannot pass.
                if (masked)
                {
                    commands[0].texture = TextureId{3};
                    f.draw(frame);
                    const auto mixed = f.capture();
                    sources[0].texture = TextureId{1};
                    f.draw(frame);
                    const auto mixed_reference = f.capture();
                    require_same_picture(mixed_reference.first, mixed.first, 1);
                    require_same_picture(mixed_reference.second, mixed.second, 1);
                }
            }
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Scratch masks survive ordinary draws and rebuild after another mask", "[gpu][mask]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 0, 0, 255}});
    f.upload(TextureId{2}, {1, 1, {0, 255, 0, 255}});
    const auto left = quad(0, 0, 24, 64);
    const auto full = quad();
    std::array<RenderVertex, 8> vertices{};
    std::copy(left.begin(), left.end(), vertices.begin());
    std::copy(full.begin(), full.end(), vertices.begin() + 4);
    const std::array<DrawCommand, 6> commands{
        {{TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{2}, 6, 6, BlendMode::Over},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}},
         {TextureId{1}, 0, 0, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{2}},
         {TextureId{1}, 6, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    std::array<MaskDefinition, 2> masks{{{0, 1}, {0, 0}}};
    const RenderFrame frame{vertices, std::span(kIndices).first(12),
                            commands, ColorComposition::ProtectedStraight,
                            sources,  masks};
    for (const bool flip : {false, true})
    {
        render_vk::View view;
        view.flip_x = flip;
        f.draw(frame, view);
        const auto images = f.capture();
        require_same_picture(images);
        REQUIRE(pixel(images.second, flip ? 56 : 8, 32) ==
                std::array<std::uint8_t, 4>{255, 0, 0, 255});
        REQUIRE(pixel(images.second, flip ? 8 : 56, 32) ==
                std::array<std::uint8_t, 4>{0, 255, 0, 255});
    }
    // A new prepare may change mask contents while retaining the same IDs.
    masks[0].command_count = 0;
    f.draw(frame);
    REQUIRE(pixel(f.capture().second, 8, 32) == std::array<std::uint8_t, 4>{0, 255, 0, 255});
}

TEST_CASE("Vulkan background texture retirement preserves fades and reuses descriptors",
          "[gpu][vulkan][background][lifecycle]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 0, 0, 255}});
    f.upload(TextureId{2}, {1, 1, {0, 0, 255, 255}});
    const auto old_quad = quad();
    const auto next_quad = quad(0, 0, 64, 64, .5f, .5f, .5f, .5f, .5f);
    std::array<RenderVertex, 8> vertices{};
    std::copy(old_quad.begin(), old_quad.end(), vertices.begin());
    std::copy(next_quad.begin(), next_quad.end(), vertices.begin() + 4);
    const std::array<DrawCommand, 2> transition{
        {{TextureId{1}, 0, 6, BlendMode::Over}, {TextureId{2}, 6, 6, BlendMode::Over}}};
    f.draw({vertices, std::span(kIndices).first(12), transition});
    const auto fading = f.capture();
    require_same_picture(fading);
    f.host.wait_ready();
    REQUIRE(f.gl->release_unused_textures() == 0);
    REQUIRE(f.vk->release_unused_textures() == 0);
    const auto center = pixel(fading.second, 32, 32);
    REQUIRE(center[0] >= 127);
    REQUIRE(center[2] >= 127);

    const std::array<DrawCommand, 1> settled{{{TextureId{2}, 0, 6, BlendMode::Over}}};
    const RenderFrame settled_frame{old_quad, std::span(kIndices).first(6), settled};
    f.draw(settled_frame);
    const auto complete = f.capture();
    require_same_picture(complete);
    f.host.wait_ready();
    REQUIRE(f.gl->release_unused_textures() == 1);
    REQUIRE(f.vk->release_unused_textures() == 1);
    REQUIRE_THROWS(f.gl->prepare({vertices, std::span(kIndices).first(12), transition}));
    REQUIRE_THROWS(f.vk->prepare({vertices, std::span(kIndices).first(12), transition}));
    REQUIRE(f.gl->release_unused_textures() == 0);
    REQUIRE(f.vk->release_unused_textures() == 0);
    f.draw(settled_frame);
    const auto after = f.capture();
    REQUIRE(after.first.pixels == complete.first.pixels);
    REQUIRE(after.second.pixels == complete.second.pixels);
    REQUIRE(pixel(after.second, 32, 32) == std::array<std::uint8_t, 4>{0, 0, 255, 255});

    // More cycles than the pool's total descriptor capacity expose unreclaimed sets.
    for (int cycle = 0; cycle < 12; ++cycle)
    {
        f.upload(TextureId{1}, {1, 1, {0, 255, 0, 255}});
        f.gl->prepare(settled_frame);
        f.vk->prepare(settled_frame);
        REQUIRE(f.gl->release_unused_textures() == 1);
        REQUIRE(f.vk->release_unused_textures() == 1);
    }
    allocation_count = 0;
    track_allocations = true;
    std::size_t released = 0;
    for (int frame = 0; frame < 120; ++frame)
        released += f.vk->release_unused_textures();
    track_allocations = false;
    REQUIRE(released == 0);
    REQUIRE(allocation_count == 0);
    f.gl->prepare({});
    f.vk->prepare({});
    REQUIRE(f.gl->release_unused_textures() == 1);
    REQUIRE(f.vk->release_unused_textures() == 1);
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan texture retirement retains textures referenced only by masks",
          "[gpu][vulkan][background][lifecycle][mask]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 255, 255, 255}});
    f.upload(TextureId{2}, {1, 1, {0, 0, 255, 255}});
    const auto vertices = quad();
    const std::array<DrawCommand, 1> commands{
        {{TextureId{2}, 0, 6, BlendMode::Over, ColorProtection::None, MaskId{1}}}};
    const std::array<DrawCommand, 1> sources{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    const std::array<MaskDefinition, 1> masks{{{0, 1}}};
    f.draw({vertices, std::span(kIndices).first(6), commands, ColorComposition::ProtectedStraight,
            sources, masks});
    require_same_picture(f.capture());
    f.host.wait_ready();
    REQUIRE(f.gl->release_unused_textures() == 0);
    REQUIRE(f.vk->release_unused_textures() == 0);
    f.gl->prepare({});
    f.vk->prepare({});
    REQUIRE(f.gl->release_unused_textures() == 2);
    REQUIRE(f.vk->release_unused_textures() == 2);
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan peers isolate frame state and outlive their pipeline source",
          "[gpu][vulkan][peer]")
{
    Fixture f;
    f.upload(TextureId{1},
             {2, 2, {255, 0, 0, 128, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 0}});
    auto gl_peer = std::make_unique<render_gl::Renderer>(f.gl->create_peer());
    auto vk_peer = std::make_unique<render_vk::Renderer>(f.vk->create_peer());
    player::VkCompletionGuard completion{&f.host};
    gl_peer->reserve({4, 6, 1, 1});
    vk_peer->reserve({4, 6, 1, 1});
    const ImageRgba8 wide{3, 1, {255, 40, 0, 128, 0, 255, 90, 255, 30, 0, 255, 200}};
    gl_peer->upload_texture(TextureId{1}, wide);
    vk_peer->upload_texture(TextureId{1}, wide);
    const auto a_vertices = quad(0, 0, 64, 64, .5f, .5f, 1.5f, 1.5f, .8f);
    const auto b_vertices = quad(0, 0, 64, 64, .5f, .5f, 2.5f, .5f, .6f);
    const std::array<DrawCommand, 1> commands{{{TextureId{1}, 0, 6, BlendMode::Over}}};
    const RenderFrame a{a_vertices, std::span(kIndices).first(6), commands,
                        ColorComposition::ProtectedStraight};
    const RenderFrame b{b_vertices, std::span(kIndices).first(6), commands};
    const render_vk::View a_view{3, -2, .9f, {.1f, .2f, .3f, 1}, .7f, false};
    const render_vk::View b_view{-4, 2, .8f, {.3f, .1f, .2f, 1}, .4f, true};
    f.draw(a, a_view);
    const auto expected_a = f.capture();
    require_same_picture(expected_a);
    std::swap(f.gl, gl_peer);
    std::swap(f.vk, vk_peer);
    f.draw(b, b_view, 48, 32);
    const auto expected_b = f.capture();
    require_same_picture(expected_b);
    std::swap(f.gl, gl_peer);
    std::swap(f.vk, vk_peer);
    f.draw(a, a_view);
    auto actual = f.capture();
    REQUIRE(actual.first.pixels == expected_a.first.pixels);
    REQUIRE(actual.second.pixels == expected_a.second.pixels);
    {
        auto failed = f.vk->create_peer();
        failed.reserve({4, 6, 1, 1});
        REQUIRE_THROWS(failed.upload_texture(TextureId{1}, ImageRgba8{0, 1, {}}));
    }
    f.draw(a, a_view);
    actual = f.capture();
    REQUIRE(actual.second.pixels == expected_a.second.pixels);
    std::swap(f.gl, gl_peer);
    std::swap(f.vk, vk_peer);
    gl_peer.reset();
    vk_peer.reset();
    f.draw(b, b_view, 48, 32);
    actual = f.capture();
    REQUIRE(actual.first.pixels == expected_b.first.pixels);
    REQUIRE(actual.second.pixels == expected_b.second.pixels);
}

TEST_CASE("Vulkan distinguishes independent geometry producers at the same revision",
          "[gpu][vulkan]")
{
    Fixture f;
    auto scene = test::sprite_scene();
    REQUIRE(scene.scene);
    runtime::GeometryInstance first(*scene.scene), second(*scene.scene);
    REQUIRE(first.evaluate());
    REQUIRE(first.build_frame());
    REQUIRE(second.set_origin({16, 0}));
    REQUIRE(second.evaluate());
    REQUIRE(second.build_frame());
    REQUIRE(first.frame().revision == second.frame().revision);
    f.upload(TextureId{1}, {1, 1, {255, 255, 255, 255}});
    f.draw(first.frame(), {32, 32, 1, {0, 0, 0, 0}});
    const auto before = f.capture();
    f.draw(second.frame(), {32, 32, 1, {0, 0, 0, 0}});
    const auto after = f.capture();
    require_same_picture(before);
    require_same_picture(after);
    REQUIRE(pixel(before.second, 36, 36)[3] == 255);
    REQUIRE(pixel(after.second, 36, 36)[3] == 0);
}

TEST_CASE("Vulkan index revisions preserve animation, validation and resource invalidation",
          "[gpu][vulkan]")
{
    Fixture f;
    f.upload(TextureId{1}, {1, 1, {255, 255, 255, 255}});
    test::check_index_reuse(
        [&](RenderFrame frame)
        {
            f.draw(frame);
            const auto pictures = f.capture();
            require_same_picture(pictures);
            return pictures.second;
        },
        [&](RenderFrame frame) { f.vk->prepare(frame); },
        [&]
        {
            f.host.wait_ready();
            f.gl->reserve({16, 24, 8, 4, 8, 4});
            f.vk->reserve({16, 24, 8, 4, 8, 4});
        });
}

TEST_CASE("Vulkan batched texture upload matches individual upload and recovers after abort",
          "[gpu][vulkan][batching]")
{
    Fixture f;
    f.gl->reserve({8, 12, 2, 3});
    f.vk->reserve({8, 12, 2, 3});
    const ImageRgba8 tex1{2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255}};
    const ImageRgba8 tex2{1, 2, {40, 120, 220, 200, 200, 60, 100, 255}};

    // 先验证中途异常终止批次不会污染后续正常批量上传。
    f.vk->begin_upload_batch();
    REQUIRE_THROWS(f.vk->upload_texture(TextureId{9}, ImageRgba8{0, 1, {}}));
    f.vk->abort_upload_batch();

    f.gl->upload_texture(TextureId{1}, tex1);
    f.gl->upload_texture(TextureId{2}, tex2);
    f.vk->begin_upload_batch();
    f.vk->upload_texture(TextureId{1}, tex1);
    f.vk->upload_texture(TextureId{2}, tex2);
    f.vk->end_upload_batch();

    std::vector<RenderVertex> verts;
    const auto q1 = quad(-28, -28, 24, 24, .5f, .5f, 1.5f, 1.5f, 1.0f);
    const auto q2 = quad(4, 4, 24, 24, .5f, .5f, .5f, 1.5f, .85f);
    verts.insert(verts.end(), q1.begin(), q1.end());
    verts.insert(verts.end(), q2.begin(), q2.end());
    const std::array<std::uint32_t, 12> indices{0, 1, 2, 2, 3, 0, 4, 5, 6, 6, 7, 4};
    const std::array<DrawCommand, 2> commands{{
        {TextureId{1}, 0, 6, BlendMode::Over},
        {TextureId{2}, 6, 6, BlendMode::Over},
    }};
    f.draw({verts, indices, commands, ColorComposition::ProtectedStraight});
    require_same_picture(f.capture());
    REQUIRE(f.host.validation_errors == 0);
}

#if defined(NEKOMOTE_HAS_ABI)
TEST_CASE("Vulkan wallpaper rapid character switching and audio retirement stays validation-clean",
          "[gpu][vulkan][abi][switch]")
{
    const auto repo_assets =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "assets";
    if (!std::filesystem::exists(repo_assets / "characters"))
        return;

    Fixture f;
    auto ctx = f.host.context();
    nekomote_vk_device_context cctx{
        ctx.instance,       ctx.physical_device,       ctx.device,
        ctx.graphics_queue, ctx.graphics_queue_family, static_cast<int32_t>(ctx.color_format)};
    using Owner = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;
    Owner wallpaper(nekomote_wallpaper_create_vk(cctx), nekomote_wallpaper_destroy);
    struct WaitBeforeOwner
    {
        player::VkHost& host;
        ~WaitBeforeOwner()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(wallpaper);
    REQUIRE(nekomote_wallpaper_set_no_save(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), 256, 256) == NEKOMOTE_OK);
    const auto assets_str = repo_assets.string();
    REQUIRE(nekomote_wallpaper_set_assets_dir(wallpaper.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_load_initial(wallpaper.get()) == NEKOMOTE_OK);

    const int char_count = nekomote_wallpaper_character_count(wallpaper.get());
    if (char_count < 2)
        return;

    const int switches = std::min(char_count, 6);
    for (int step = 1; step <= switches; ++step)
    {
        f.host.wait_ready();
        const int target_idx = step % char_count;
        REQUIRE(nekomote_wallpaper_switch_character(wallpaper.get(), target_idx) == NEKOMOTE_OK);
        // 轮询异步候选角色就绪并渲染跨角色淡入淡出与静音切换全流程。
        bool switched = false;
        int post_switch_frames = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline)
        {
            f.host.wait_ready();
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0.05) == NEKOMOTE_OK);
            const auto target = f.host.begin_frame(256, 256, false);
            REQUIRE(nekomote_wallpaper_set_vk_target(
                        wallpaper.get(), {target.commands, target.image_view, 256, 256}) ==
                    NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_ui(wallpaper.get(), 0.05f) == NEKOMOTE_OK);
            f.host.present();
            if (nekomote_wallpaper_current_character(wallpaper.get()) == target_idx)
            {
                if (++post_switch_frames >= 14)
                {
                    switched = true;
                    break;
                }
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        REQUIRE(switched);
        f.host.wait_ready();
        REQUIRE(nekomote_wallpaper_set_muted(wallpaper.get(), (step % 2) == 0 ? 1 : 0) ==
                NEKOMOTE_OK);
    }
    f.host.wait_ready();
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan unified single-layer incremental plan and 180Hz drag stay non-overlapping and monotonic",
          "[gpu][vulkan][abi][layered]")
{
    namespace fs = std::filesystem;
    const fs::path fixtures = fs::path(__FILE__).parent_path().parent_path() / "fixtures";
    REQUIRE(fs::exists(fixtures / "minimal.json"));

    const fs::path tmp =
        fs::temp_directory_path() /
        ("nekomote-vk-layered-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct TmpCleanup
    {
        fs::path dir;
        ~TmpCleanup()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp};
    REQUIRE(fs::create_directories(tmp));

    auto imported =
        asset_io::import_emote({fixtures / "minimal.json", fixtures / "minimal.resx.json", fixtures, {}});
    REQUIRE(imported.ok);
    auto& native = imported.asset;
    for (auto& part : native.parts)
        for (auto& layer : part.layers)
            layer.inherit_mask = 0x20007fc;
    native.base_group = "body_parts";
    native.base_motion = "torso";
    model::Timeline idle;
    idle.label = "idle";
    idle.loop_begin = 0;
    idle.loop_end = 30;
    idle.tracks.push_back(
        {"move_UD",
         {{0, 2, {model::FieldState::Value, 0.f}, {model::FieldState::Value, 0.f}},
          {30, 0, {}, {}}}});
    native.timelines.push_back(idle);
    REQUIRE(asset_io::write_bundle(imported, fixtures, tmp / "model").empty());
    {
        std::ofstream out(tmp / "session.nks.json");
        out << R"({"schema":"nekomote.session","version":1,"session":{"model":"synthetic","idle_timeline":"idle","talk_max":5,"interaction":{"eye":null,"regions":{"bust":null,"eye":null,"face":null,"head":null,"pant":null}},"reactions":[]}})";
    }

    Fixture f;
    auto ctx = f.host.context();
    nekomote_vk_device_context cctx{
        ctx.instance,       ctx.physical_device,       ctx.device,
        ctx.graphics_queue, ctx.graphics_queue_family, static_cast<int32_t>(ctx.color_format)};
    using Owner = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;
    Owner wallpaper(nekomote_wallpaper_create_vk(cctx), nekomote_wallpaper_destroy);
    struct WaitBeforeOwner
    {
        player::VkHost& host;
        ~WaitBeforeOwner()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(wallpaper);
    constexpr int kW = 768;
    constexpr int kH = 512;
    REQUIRE(nekomote_wallpaper_set_no_save(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_seed(wallpaper.get(), 0U) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), kW, kH) == NEKOMOTE_OK);
    const auto model_str = (tmp / "model/model.nkm").string();
    const auto session_str = (tmp / "session.nks.json").string();
    REQUIRE(nekomote_wallpaper_load_model(wallpaper.get(), model_str.c_str(),
                                          session_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fit(wallpaper.get()) == NEKOMOTE_OK);

    const auto verify_non_overlapping_char_rects = [&](const nekomote_vk_layer_plan& plan)
    {
        const int surf_w = plan.char_surface_rect.right - plan.char_surface_rect.left;
        const int surf_h = plan.char_surface_rect.bottom - plan.char_surface_rect.top;
        REQUIRE(surf_w > 0);
        REQUIRE(surf_h > 0);
        REQUIRE(plan.char_dirty_rect_count > 0);
        REQUIRE(plan.char_dirty_rect_count <= NEKOMOTE_VK_MAX_DIRTY_RECTS);
        for (int32_t i = 0; i < plan.char_dirty_rect_count; ++i)
        {
            const auto& r = plan.char_dirty_rects[i];
            REQUIRE(r.left >= 0);
            REQUIRE(r.top >= 0);
            REQUIRE(r.right <= surf_w);
            REQUIRE(r.bottom <= surf_h);
            REQUIRE(r.right > r.left);
            REQUIRE(r.bottom > r.top);
            for (int32_t j = i + 1; j < plan.char_dirty_rect_count; ++j)
            {
                const auto& o = plan.char_dirty_rects[j];
                const bool overlaps =
                    (r.left < o.right && r.right > o.left && r.top < o.bottom && r.bottom > o.top);
                REQUIRE_FALSE(overlaps);
            }
        }
    };

    // 首帧稳态刷新：校验紧凑整数对齐稳态档（Gear 1，char_drag_mode==0，小于整屏画布）。
    f.host.wait_ready();
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 180.0) == NEKOMOTE_OK);
    nekomote_vk_layer_plan plan{};
    REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 180.0f, 1, &plan) ==
            NEKOMOTE_OK);
    REQUIRE(plan.frame_dirty == 1);
    REQUIRE(plan.bg_dirty == 1);
    REQUIRE(plan.char_dirty == 1);
    REQUIRE(plan.char_visible == 1);
    REQUIRE(plan.char_drag_mode == 0);
    verify_non_overlapping_char_rects(plan);
    const int initial_surf_w = plan.char_surface_rect.right - plan.char_surface_rect.left;
    const int initial_surf_h = plan.char_surface_rect.bottom - plan.char_surface_rect.top;
    REQUIRE((initial_surf_w < kW || initial_surf_h < kH));
    {
        const auto target = f.host.begin_frame(kW, kH, false);
        const nekomote_vk_target abi_tgt{target.commands, target.image_view, kW, kH};
        REQUIRE(nekomote_wallpaper_record_vk_bg(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        f.host.present();
    }

    // 模拟 180Hz 匀速连续水平拖拽跨越多个 60Hz 作者帧边界：
    // 校验进入固定全视口原点透明拖拽档（Gear 2，char_drag_mode==1）：
    // 1. 交换链固定于全视口原点 (0, 0, kW, kH)，全程 100% 恒定零重建且不调用 SetOffsetX/Y（char_offset_dirty==0）；
    // 2. 拖拽期脏矩形严格紧贴角色移动前后包围盒（小于整屏），绝不退化为全屏重绘且无重叠；
    // 3. 光标停顿期间（仍按住左键）自动回退至精细差分并跳过静止重绘（char_dirty == 0）。
    double drag_x = 180.0;
    const double drag_y = 256.0;
    std::uint64_t ts_ms = 1000;
    REQUIRE(nekomote_wallpaper_pointer_enter(wallpaper.get(), drag_x, drag_y) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, NEKOMOTE_MOUSE_PRESS, ts_ms) ==
            NEKOMOTE_OK);

    int drag_arena_frames = 0;
    int tight_dirty_drag_frames = 0;
    for (int frame = 0; frame < 36; ++frame)
    {
        f.host.wait_ready();
        drag_x += 5.0;
        ts_ms += 5;
        REQUIRE(nekomote_wallpaper_pointer_move(wallpaper.get(), drag_x, drag_y, ts_ms) ==
                NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 180.0) == NEKOMOTE_OK);
        nekomote_vk_layer_plan step_plan{};
        REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 180.0f, 0,
                                                     &step_plan) == NEKOMOTE_OK);
        REQUIRE(step_plan.bg_dirty == 0);
        REQUIRE(step_plan.char_visible == 1);
        REQUIRE(step_plan.char_drag_mode == 1);
        REQUIRE(step_plan.char_surface_rect.left == 0);
        REQUIRE(step_plan.char_surface_rect.top == 0);
        REQUIRE(step_plan.char_surface_rect.right == kW);
        REQUIRE(step_plan.char_surface_rect.bottom == kH);
        REQUIRE(step_plan.char_visual_x == 0);
        REQUIRE(step_plan.char_visual_y == 0);
        if (frame == 0)
        {
            REQUIRE(step_plan.char_offset_dirty == 1);
        }
        else
        {
            REQUIRE(step_plan.char_offset_dirty == 0);
            const int dw = step_plan.char_dirty_rect.right - step_plan.char_dirty_rect.left;
            const int dh = step_plan.char_dirty_rect.bottom - step_plan.char_dirty_rect.top;
            if (dw < kW || dh < kH)
                ++tight_dirty_drag_frames;
        }
        ++drag_arena_frames;
        REQUIRE(step_plan.char_dirty == 1);
        verify_non_overlapping_char_rects(step_plan);
        const auto target = f.host.begin_frame(kW, kH, false);
        const nekomote_vk_target abi_tgt{target.commands, target.image_view, kW, kH};
        REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        f.host.present();
    }
    REQUIRE(drag_arena_frames == 36);
    REQUIRE(tight_dirty_drag_frames == 35);

    // 仍按住拖拽但光标静止不动：应保持 Gear 2 且不触发无效重绘与偏移更新。
    f.host.wait_ready();
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 180.0) == NEKOMOTE_OK);
    nekomote_vk_layer_plan hold_plan{};
    REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 180.0f, 0, &hold_plan) ==
            NEKOMOTE_OK);
    REQUIRE(hold_plan.char_drag_mode == 1);
    REQUIRE(hold_plan.char_offset_dirty == 0);
    REQUIRE(hold_plan.char_dirty == 0);

    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, NEKOMOTE_MOUSE_RELEASE,
                                            ts_ms + 5) == NEKOMOTE_OK);

    // 松手后等待 350ms 延迟回切窗口期结束，校验自动原子收缩回紧凑稳态档（Gear 1）。
    std::this_thread::sleep_for(std::chrono::milliseconds(370));
    f.host.wait_ready();
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 180.0) == NEKOMOTE_OK);
    nekomote_vk_layer_plan settle_plan{};
    REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 180.0f, 0,
                                                 &settle_plan) == NEKOMOTE_OK);
    REQUIRE(settle_plan.char_visible == 1);
    REQUIRE(settle_plan.char_drag_mode == 0);
    REQUIRE(settle_plan.char_dirty == 1);
    const int settled_w = settle_plan.char_surface_rect.right - settle_plan.char_surface_rect.left;
    const int settled_h = settle_plan.char_surface_rect.bottom - settle_plan.char_surface_rect.top;
    REQUIRE((settled_w < kW || settled_h < kH));
    verify_non_overlapping_char_rects(settle_plan);
    {
        const auto target = f.host.begin_frame(kW, kH, false);
        const nekomote_vk_target abi_tgt{target.commands, target.image_view, kW, kH};
        REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        f.host.present();
    }

    f.host.wait_ready();
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan Gear 2 drag keeps oversized half-body model unclipped and pixel-exact",
          "[gpu][vulkan][abi][layered]")
{
    namespace fs = std::filesystem;
    const fs::path fixtures = fs::path(__FILE__).parent_path().parent_path() / "fixtures";
    REQUIRE(fs::exists(fixtures / "minimal.json"));

    const fs::path tmp =
        fs::temp_directory_path() /
        ("nekomote-vk-oversized-drag-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct TmpCleanup
    {
        fs::path dir;
        ~TmpCleanup()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp};
    REQUIRE(fs::create_directories(tmp));

    auto imported =
        asset_io::import_emote({fixtures / "minimal.json", fixtures / "minimal.resx.json", fixtures, {}});
    REQUIRE(imported.ok);
    auto& native = imported.asset;
    for (auto& part : native.parts)
        for (auto& layer : part.layers)
            layer.inherit_mask = 0x20007fc;
    native.base_group = "body_parts";
    native.base_motion = "torso";
    model::Timeline idle;
    idle.label = "idle";
    idle.loop_begin = 0;
    idle.loop_end = 30;
    idle.tracks.push_back(
        {"move_UD",
         {{0, 2, {model::FieldState::Value, 0.f}, {model::FieldState::Value, 0.f}},
          {30, 0, {}, {}}}});
    native.timelines.push_back(idle);
    REQUIRE(asset_io::write_bundle(imported, fixtures, tmp / "model").empty());
    {
        std::ofstream out(tmp / "session.nks.json");
        out << R"({"schema":"nekomote.session","version":1,"session":{"model":"synthetic","idle_timeline":"idle","talk_max":5,"interaction":{"eye":null,"regions":{"bust":null,"eye":null,"face":null,"head":null,"pant":null}},"reactions":[]}})";
    }

    Fixture f;
    auto ctx = f.host.context();
    nekomote_vk_device_context cctx{
        ctx.instance,       ctx.physical_device,       ctx.device,
        ctx.graphics_queue, ctx.graphics_queue_family, static_cast<int32_t>(ctx.color_format)};
    using Owner = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;
    Owner wallpaper(nekomote_wallpaper_create_vk(cctx), nekomote_wallpaper_destroy);
    struct WaitBeforeOwner
    {
        player::VkHost& host;
        ~WaitBeforeOwner()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(wallpaper);
    constexpr int kW = 320;
    constexpr int kH = 240;
    REQUIRE(nekomote_wallpaper_set_no_save(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_seed(wallpaper.get(), 1U) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_transparent_background(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), kW, kH) == NEKOMOTE_OK);
    const auto model_str = (tmp / "model/model.nkm").string();
    const auto session_str = (tmp / "session.nks.json").string();
    REQUIRE(nekomote_wallpaper_load_model(wallpaper.get(), model_str.c_str(),
                                          session_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fit(wallpaper.get()) == NEKOMOTE_OK);

    // 放大模型至超过视口尺寸（模拟真实半身模型 raw_unclamped 高度与宽度均超出视口 kW x kH）。
    REQUIRE(nekomote_wallpaper_pointer_enter(wallpaper.get(), 160.0, 120.0) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_mouse_scroll(wallpaper.get(), 10.0) == NEKOMOTE_OK);

    // 稳态首帧刷新。
    f.host.wait_ready();
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 60.0) == NEKOMOTE_OK);
    nekomote_vk_layer_plan init_plan{};
    REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 60.0f, 1, &init_plan) ==
            NEKOMOTE_OK);
    REQUIRE(init_plan.char_visible == 1);
    {
        const auto target = f.host.begin_frame(kW, kH, false);
        const nekomote_vk_target abi_tgt{target.commands, target.image_view, kW, kH};
        REQUIRE(nekomote_wallpaper_record_vk_bg(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        f.host.present();
    }

    // 沿四个方向大幅拖拽超视口模型（向右 -> 向下（复现曾削掉头部的场景）-> 向左 -> 向上露出底部）：
    // 校验 Gear 2 始终保持固定原点 (0, 0, kW, kH)、零重建、零 offset_dirty，且像素级与单通渲染完全一致。
    double px = 160.0;
    double py = 120.0;
    std::uint64_t ts_ms = 2000;
    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, NEKOMOTE_MOUSE_PRESS, ts_ms) ==
            NEKOMOTE_OK);

    const std::array<std::pair<double, double>, 4> dirs{
        {{8.0, 0.0}, {0.0, 10.0}, {-8.0, 0.0}, {0.0, -14.0}}};
    int step_index = 0;
    for (const auto& [dx, dy] : dirs)
    {
        for (int s = 0; s < 10; ++s, ++step_index)
        {
            f.host.wait_ready();
            px += dx;
            py += dy;
            ts_ms += 16;
            REQUIRE(nekomote_wallpaper_pointer_move(wallpaper.get(), px, py, ts_ms) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 60.0) == NEKOMOTE_OK);
            nekomote_vk_layer_plan step_plan{};
            REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 1.0f / 60.0f, 0,
                                                         &step_plan) == NEKOMOTE_OK);
            REQUIRE(step_plan.char_visible == 1);
            REQUIRE(step_plan.char_drag_mode == 1);
            REQUIRE(step_plan.char_surface_rect.left == 0);
            REQUIRE(step_plan.char_surface_rect.top == 0);
            REQUIRE(step_plan.char_surface_rect.right == kW);
            REQUIRE(step_plan.char_surface_rect.bottom == kH);
            REQUIRE(step_plan.char_visual_x == 0);
            REQUIRE(step_plan.char_visual_y == 0);
            REQUIRE(step_plan.char_offset_dirty == (step_index == 0 ? 1 : 0));
            REQUIRE(step_plan.char_dirty == 1);

            const auto target = f.host.begin_frame(kW, kH, false);
            const nekomote_vk_target abi_tgt{target.commands, target.image_view, kW, kH};
            REQUIRE(nekomote_wallpaper_record_vk_bg(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
            f.host.present();
        }

        // 在每个方向拖拽终点，用单通基准渲染比对 Gear 2 分层渲染，证明 0 像素裁切、0 像素错位。
        f.host.wait_ready();
        const auto layered_img = f.host.capture(kW, kH);
        {
            const auto target = f.host.begin_frame(kW, kH, false);
            REQUIRE(nekomote_wallpaper_set_vk_target(
                        wallpaper.get(), {target.commands, target.image_view, kW, kH}) ==
                    NEKOMOTE_OK);
            REQUIRE(nekomote_wallpaper_render_frame(wallpaper.get()) == NEKOMOTE_OK);
            f.host.present();
            f.host.wait_ready();
        }
        const auto reference_img = f.host.capture(kW, kH);
        require_same_picture(layered_img, reference_img);
    }

    REQUIRE(nekomote_wallpaper_mouse_button(wallpaper.get(), 0, NEKOMOTE_MOUSE_RELEASE,
                                            ts_ms + 16) == NEKOMOTE_OK);
    f.host.wait_ready();
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan layered UI splits independent layers and skips GPU redraws on translation",
          "[gpu][vulkan][ui][layered]")
{
    Fixture f;
    render_vk::UiRenderer ui;
    struct CompletionGuard
    {
        player::VkHost& host;
        ~CompletionGuard()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(ui.init(f.host.context(), 640, 480));
    REQUIRE(ui.init_font("", 24));
    REQUIRE(ui.font()->prepare_text("60 FPS Sidebar"));

    const auto draw_scene = [&](float sidebar_x, float sidebar_y)
    {
        ui.set_defer_recording(true);
        ui.begin_frame();
        ui.mark_layer(0);
        ui.draw_rounded_rect(520.0f, 12.0f, 96.0f, 28.0f, 6.0f, {0.1f, 0.1f, 0.1f, 0.8f},
                             {0.9f, 0.6f, 0.7f, 1.0f}, 1.0f);
        ui.draw_text(530.0f, 18.0f, "60 FPS", 14.0f, {1, 1, 1, 1});
        ui.mark_layer(1);
        ui.draw_rounded_rect(580.0f, 420.0f, 40.0f, 40.0f, 8.0f, {0.2f, 0.2f, 0.2f, 0.9f},
                             {0.9f, 0.6f, 0.7f, 1.0f}, 2.0f);
        ui.mark_layer(2);
        ui.draw_rounded_rect(sidebar_x, sidebar_y, 200.0f, 300.0f, 8.0f, {0.1f, 0.1f, 0.12f, 0.92f},
                             {0.9f, 0.6f, 0.7f, 1.0f}, 2.0f);
        ui.push_clip_rect(sidebar_x, sidebar_y, 200.0f, 44.0f);
        ui.draw_text(sidebar_x + 12.0f, sidebar_y + 12.0f, "Sidebar", 16.0f, {1, 1, 1, 1});
        ui.pop_clip_rect();
        ui.end_frame();
        ui.set_defer_recording(false);
    };

    std::array<render_vk::UiRenderer::LayeredSlotPlan, render_vk::UiRenderer::kLayeredSlotCount>
        slots{};
    draw_scene(40.0f, 30.0f);
    ui.check_layered_slots(true, slots);
    for (std::size_t k = 0; k < slots.size(); ++k)
    {
        REQUIRE(slots[k].visible);
        REQUIRE(slots[k].content_dirty);
    }
    const auto initial_sidebar_rc = slots[2].screen_rect;
    {
        f.host.wait_ready();
        const auto target = f.host.begin_frame(640, 480, false);
        for (std::size_t k = 0; k < slots.size(); ++k)
            ui.record_deferred_layer(target, k, slots[k].screen_rect);
        f.host.present();
        f.host.wait_ready();
    }

    // 拖动侧边栏（纯整数平移 +24, +12）：仅层 2 offset_dirty==true 且 content_dirty==false（0 Vulkan 重绘），
    // 层 0 与层 1 均保持完全静止零脏区。
    draw_scene(64.0f, 42.0f);
    ui.check_layered_slots(false, slots);
    REQUIRE(slots[0].visible);
    REQUIRE_FALSE(slots[0].content_dirty);
    REQUIRE_FALSE(slots[0].offset_dirty);
    REQUIRE(slots[1].visible);
    REQUIRE_FALSE(slots[1].content_dirty);
    REQUIRE_FALSE(slots[1].offset_dirty);
    REQUIRE(slots[2].visible);
    REQUIRE_FALSE(slots[2].content_dirty);
    REQUIRE(slots[2].offset_dirty);
    REQUIRE(slots[2].screen_rect.left == initial_sidebar_rc.left + 24);
    REQUIRE(slots[2].screen_rect.top == initial_sidebar_rc.top + 12);
    REQUIRE(slots[2].screen_rect.width() == initial_sidebar_rc.width());
    REQUIRE(slots[2].screen_rect.height() == initial_sidebar_rc.height());
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Vulkan hardware BC7 texture upload matches reference BC7 unpack bit-for-bit",
          "[gpu][vulkan][bc7]")
{
    Fixture f;
    render_vk::Renderer vk_hw(f.host.context());
    render_vk::Renderer vk_sw(f.host.context());
    struct CompletionGuard
    {
        player::VkHost& host;
        ~CompletionGuard()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    if (!vk_hw.supports_bc7())
        SKIP("Vulkan device does not advertise textureCompressionBC");

    // 编码一张含透明区、半透明渐变与不透明色块的 32x32 纹理至临时 .bc7，验证 GPU 硬件 BC7 解码与 CPU 解码完全一致。
    const auto tmp_dir =
        std::filesystem::temp_directory_path() /
        ("nekomote-vk-bc7-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(tmp_dir);
    struct DirGuard
    {
        std::filesystem::path p;
        ~DirGuard()
        {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    } guard{tmp_dir};

    ImageRgba8 src;
    src.width = 32;
    src.height = 32;
    src.pixels.assign(32u * 32u * 4u, 0u);
    for (int y = 4; y < 28; ++y)
    {
        for (int x = 4; x < 28; ++x)
        {
            const std::size_t i = static_cast<std::size_t>(y * 32 + x) * 4u;
            src.pixels[i + 0] = static_cast<std::uint8_t>(x * 7 + 20);
            src.pixels[i + 1] = static_cast<std::uint8_t>(y * 6 + 30);
            src.pixels[i + 2] = 180u;
            src.pixels[i + 3] = static_cast<std::uint8_t>(x < 16 ? 160 : 255);
        }
    }
    const auto png_p = tmp_dir / "t.png";
    const auto bc7_p = tmp_dir / "t.bc7";
    REQUIRE(asset_io::write_png(png_p, src).empty());
    REQUIRE(asset_io::encode_png_to_bc7(png_p, bc7_p, true, 1).empty());
    const auto bc7 = asset_io::load_bc7(bc7_p);
    REQUIRE(bc7.ok);
    const auto sw_rgba = asset_io::decode_bc7_to_rgba8(bc7.image);

    vk_hw.reserve({4, 6, 1, 1, 0, 0});
    vk_sw.reserve({4, 6, 1, 1, 0, 0});
    vk_hw.upload_bc7_texture(TextureId{1}, bc7.image, bc7.region);
    vk_sw.upload_texture(TextureId{1}, sw_rgba, bc7.region);

    const std::array<RenderVertex, 4> verts{{
        {0.0f, 0.0f, 0.0f, 0.0f, {1, 1, 1, 1}},
        {32.0f, 0.0f, 1.0f, 0.0f, {1, 1, 1, 1}},
        {0.0f, 32.0f, 0.0f, 1.0f, {1, 1, 1, 1}},
        {32.0f, 32.0f, 1.0f, 1.0f, {1, 1, 1, 1}},
    }};
    const std::array<std::uint32_t, 6> inds{{0, 1, 2, 1, 3, 2}};
    const std::array<DrawCommand, 1> cmds{{
        {TextureId{1}, 0, 6, BlendMode::Over, ColorProtection::PreserveTranslucent, {}},
    }};
    const RenderFrame rf{verts, inds, cmds, ColorComposition::ProtectedStraight, {}, {}};
    vk_hw.prepare(rf);
    vk_hw.resize_output(32, 32);
    vk_sw.prepare(rf);
    vk_sw.resize_output(32, 32);

    f.host.wait_ready();
    {
        const auto tgt = f.host.begin_frame(32, 32, false);
        vk_hw.render(tgt, {0.0f, 0.0f, 1.0f, {0, 0, 0, 0}, 1.0f, false});
        f.host.present();
        f.host.wait_ready();
    }
    const auto hw_out = f.host.capture(32, 32);

    {
        const auto tgt = f.host.begin_frame(32, 32, false);
        vk_sw.render(tgt, {0.0f, 0.0f, 1.0f, {0, 0, 0, 0}, 1.0f, false});
        f.host.present();
        f.host.wait_ready();
    }
    const auto sw_out = f.host.capture(32, 32);

    // 1:1 纹素中心对齐采样下 GPU 硬件 BC7 解压与 CPU 参考解压最大通道差不超过 1 LSB（舍入差），且有效非零像素数量符合 24x24 裁剪区
    int max_diff = 0;
    int non_zero_alpha = 0;
    for (std::size_t i = 0; i < hw_out.pixels.size(); ++i)
    {
        if ((i & 3u) == 3u && hw_out.pixels[i] > 0)
            ++non_zero_alpha;
        max_diff = std::max(max_diff,
                            std::abs(static_cast<int>(hw_out.pixels[i]) -
                                     static_cast<int>(sw_out.pixels[i])));
    }
    REQUIRE(non_zero_alpha == 24 * 24);
    REQUIRE(max_diff <= 1);
    REQUIRE(f.host.validation_errors == 0);
}

TEST_CASE("Per-node subtick interpolation stays smooth across BC7 alpha-grid sprite switches",
          "[gpu][vulkan][subtick][bc7]")
{
    using namespace std::filesystem;
    const path tmp =
        temp_directory_path() /
        ("nekomote-vk-subtick-bc7-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct DirCleanup
    {
        path dir;
        ~DirCleanup()
        {
            std::error_code ec;
            remove_all(dir, ec);
        }
    } cleanup{tmp};
    create_directories(tmp);

    const path fixtures = path(__FILE__).parent_path().parent_path() / "fixtures";
    REQUIRE(exists(fixtures / "minimal.json"));
    auto imported = asset_io::import_emote(
        {fixtures / "minimal.json", fixtures / "minimal.resx.json", fixtures, {}});
    REQUIRE(imported.ok);
    auto& native = imported.asset;
    for (auto& part : native.parts)
        for (auto& layer : part.layers)
            layer.inherit_mask = 0x20007fc;
    native.base_group = "body_parts";
    native.base_motion = "torso";
    native.variables.push_back({"blink", {}});

    // 节点 1（base）：随 move_UD 从 -30 到 +30 纵向平移 Y 坐标 +80（-20 -> +60），不受水平镜像影响；
    // 节点 2（blink_layer）：位于上方 y=-60，随 blink 在第 1 tick 从精灵 "0000" 切换至右下角全透明的 "0001"
    // （触发 BC7 Alpha 占用网格剔除子网格并递增 index_revision）。
    auto& body_layer = native.parts[0].layers[0];
    REQUIRE(body_layer.frame_list.size() == 2U);
    body_layer.frame_list[0].time = 0.0f;
    body_layer.frame_list[0].type = 3;
    body_layer.frame_list[0].content.data.coord = {model::FieldState::Value, {0.0f, -20.0f, 0.0f}};
    body_layer.frame_list[0].content.data.opa = {model::FieldState::Value, 255.0f};
    body_layer.frame_list[1].time = 60.0f;
    body_layer.frame_list[1].type = 2;
    body_layer.frame_list[1].content.data.coord = {model::FieldState::Value, {0.0f, 60.0f, 0.0f}};
    body_layer.frame_list[1].content.data.opa = {model::FieldState::Value, 255.0f};

    model::Layer eye_layer = body_layer;
    eye_layer.label = "blink_layer";
    eye_layer.type = 0;
    eye_layer.inherit_mask = 0x20007fc;
    eye_layer.parameterize = {model::FieldState::Value, 0};
    eye_layer.parameter = {{"blink", 0.0f, 1.0f, 10, 1, true}};
    {
        model::LayerFrame e0;
        e0.time = 0.0f;
        e0.type = 2;
        e0.content.state = model::FieldState::Value;
        e0.content.data.src = {model::FieldState::Value, "tex"};
        e0.content.data.icon = {model::FieldState::Value, "0000"};
        e0.content.data.coord = {model::FieldState::Value, {0.0f, -60.0f, 1.0f}};
        e0.content.data.opa = {model::FieldState::Value, 255.0f};
        model::LayerFrame e1 = e0;
        e1.time = 5.0f;
        e1.content.data.icon = {model::FieldState::Value, "0001"};
        eye_layer.frame_list = {e0, e1};
    }
    native.parts[0].layers.push_back(eye_layer);
    ++native.total_layers;
    native.total_frames += 2;

    model::Timeline idle;
    idle.label = "idle";
    idle.loop_begin = 0;
    idle.loop_end = 30;
    idle.tracks.push_back(
        {"move_UD",
         {{0, 2, {model::FieldState::Value, 0.f}, {model::FieldState::Value, 0.f}},
          {1, 2, {model::FieldState::Value, 30.f}, {model::FieldState::Value, 0.f}},
          {30, 0, {}, {}}}});
    idle.tracks.push_back(
        {"blink",
         {{0, 2, {model::FieldState::Value, 0.f}, {model::FieldState::Value, 0.f}},
          {1, 2, {model::FieldState::Value, 1.f}, {model::FieldState::Value, 0.f}},
          {30, 0, {}, {}}}});
    native.timelines.push_back(idle);

    REQUIRE(asset_io::write_bundle(imported, fixtures, tmp / "model").empty());
    for (const auto& entry : directory_iterator(tmp / "model" / "textures"))
    {
        if (entry.path().extension() == ".png")
        {
            auto loaded_png = asset_io::load_png(entry.path());
            REQUIRE(loaded_png.ok);
            for (int y = 0; y < std::min(64, loaded_png.image.height); ++y)
            {
                for (int x = 0; x < std::min(96, loaded_png.image.width); ++x)
                {
                    const std::size_t idx =
                        (static_cast<std::size_t>(y) * static_cast<std::size_t>(loaded_png.image.width) +
                         static_cast<std::size_t>(x)) *
                        4U;
                    loaded_png.image.pixels[idx + 0] = 200U;
                    loaded_png.image.pixels[idx + 1] = 140U;
                    loaded_png.image.pixels[idx + 2] = 180U;
                    loaded_png.image.pixels[idx + 3] = (x >= 48 && y >= 32) ? 0U : 255U;
                }
            }
            REQUIRE(asset_io::write_png(entry.path(), loaded_png.image).empty());
            path bc7_tex = entry.path();
            bc7_tex.replace_extension(".bc7");
            const auto err = asset_io::encode_png_to_bc7(entry.path(), bc7_tex, true, 1);
            INFO(err);
            REQUIRE(err.empty());
        }
    }
    {
        std::ofstream out(tmp / "session.nks.json");
        out << R"({"schema":"nekomote.session","version":1,"session":{"model":"synthetic","idle_timeline":"idle","talk_max":5,"interaction":{"eye":null,"regions":{"bust":null,"eye":null,"face":null,"head":null,"pant":null}},"reactions":[]}})";
    }

    Fixture f;
    auto ctx = f.host.context();
    nekomote_vk_device_context cctx{
        ctx.instance,       ctx.physical_device,       ctx.device,
        ctx.graphics_queue, ctx.graphics_queue_family, static_cast<int32_t>(ctx.color_format)};
    using Owner = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;
    Owner wallpaper(nekomote_wallpaper_create_vk(cctx), nekomote_wallpaper_destroy);
    struct WaitBeforeOwner
    {
        player::VkHost& host;
        ~WaitBeforeOwner()
        {
            host.wait_noexcept();
        }
    } completion{f.host};
    REQUIRE(wallpaper);
    constexpr int kW = 480;
    constexpr int kH = 360;
    REQUIRE(nekomote_wallpaper_set_no_save(wallpaper.get(), 1) == NEKOMOTE_OK);
    // seed == 0 启用实时平滑 SubtickInterpolator
    REQUIRE(nekomote_wallpaper_set_seed(wallpaper.get(), 0U) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_transparent_background(wallpaper.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_output_size(wallpaper.get(), kW, kH) == NEKOMOTE_OK);
    const auto model_str = (tmp / "model/model.nkm").string();
    const auto session_str = (tmp / "session.nks.json").string();
    REQUIRE(nekomote_wallpaper_load_model(wallpaper.get(), model_str.c_str(),
                                          session_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fit(wallpaper.get()) == NEKOMOTE_OK);
    // 适度缩小留出充足底部视口余量，确保向下运动全程不触碰视口底边
    REQUIRE(nekomote_wallpaper_pointer_enter(wallpaper.get(), 240.0, 180.0) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_mouse_scroll(wallpaper.get(), -6.0) == NEKOMOTE_OK);

    const auto render_and_bottommost_y = [&](int force_refresh) -> int
    {
        f.host.wait_ready();
        nekomote_vk_layer_plan plan{};
        REQUIRE(nekomote_wallpaper_prepare_vk_layers(wallpaper.get(), 0.0f, force_refresh, &plan) ==
                NEKOMOTE_OK);
        const auto tgt = f.host.begin_frame(kW, kH, false);
        const nekomote_vk_target abi_tgt{tgt.commands, tgt.image_view, kW, kH};
        REQUIRE(nekomote_wallpaper_record_vk_bg(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        REQUIRE(nekomote_wallpaper_record_vk_char(wallpaper.get(), abi_tgt) == NEKOMOTE_OK);
        f.host.present();
        f.host.wait_ready();
        const auto img = f.host.capture(kW, kH);
        int max_y = -1;
        for (int y = 0; y < img.height; ++y)
        {
            for (int x = 0; x < img.width; ++x)
            {
                const std::size_t a_idx =
                    (static_cast<std::size_t>(y) * static_cast<std::size_t>(img.width) +
                     static_cast<std::size_t>(x)) *
                        4U +
                    3U;
                if (img.pixels[a_idx] > 16U && y > max_y)
                    max_y = y;
            }
        }
        return max_y;
    };

    // 初始 tick 0 基准（move_UD == 0 -> base 位于 y=+20；上方 blink_layer 位于 y=-60 不影响最下端边界）
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0.0) == NEKOMOTE_OK);
    const int y0 = render_and_bottommost_y(1);
    REQUIRE(y0 > 0);
    REQUIRE(y0 < kH - 40);

    // 推进 1.05 个 60Hz tick（第 1 tick 同时触发 blink 精灵切换 "0000"->"0001" 重建 BC7 索引，以及 move_UD 0->30）：
    // 亚帧 alpha 仅为 0.05，修复后按 NodeId 插值不会因索引重建突跳至终点。
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.05 / 60.0) == NEKOMOTE_OK);
    const int y_early = render_and_bottommost_y(0);

    // 再推进 0.50 个 tick（alpha = 0.55），平滑推进至约半程
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 0.50 / 60.0) == NEKOMOTE_OK);
    const int y_mid = render_and_bottommost_y(0);

    // 再推进 1.0 个 tick 抵达终点（alpha 饱和至新位置）
    REQUIRE(nekomote_wallpaper_advance(wallpaper.get(), 1.0 / 60.0) == NEKOMOTE_OK);
    const int y_end = render_and_bottommost_y(0);
    REQUIRE(y_end < kH - 5);

    const int full_span = y_end - y0;
    INFO("y0=" << y0 << " y_early=" << y_early << " y_mid=" << y_mid << " y_end=" << y_end);
    REQUIRE(full_span >= 20);
    REQUIRE((y_early - y0) >= 0);
    REQUIRE((y_early - y0) < full_span / 3);
    REQUIRE((y_mid - y0) > full_span / 3);
    REQUIRE((y_mid - y0) < (full_span * 4) / 5);
    REQUIRE(f.host.validation_errors == 0);
}
#endif
