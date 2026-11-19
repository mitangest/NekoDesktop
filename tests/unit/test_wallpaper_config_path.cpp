#include <catch2/catch_test_macros.hpp>

#include <nekomote/abi.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

namespace
{
namespace fs = std::filesystem;

void set_xdg(const char* value)
{
#ifdef _WIN32
    ::_putenv_s("XDG_CONFIG_HOME", value ? value : "");
#else
    if (value)
        ::setenv("XDG_CONFIG_HOME", value, 1);
    else
        ::unsetenv("XDG_CONFIG_HOME");
#endif
}

nekomote_gl_proc no_gl(const char*)
{
    return nullptr;
}

using Wallpaper = std::unique_ptr<nekomote_wallpaper, decltype(&nekomote_wallpaper_destroy)>;

Wallpaper wallpaper()
{
    Wallpaper result{nekomote_wallpaper_create(no_gl), nekomote_wallpaper_destroy};
    REQUIRE(result);
    return result;
}

struct ConfigFixture
{
    fs::path root = fs::temp_directory_path() /
                    ("nekomote-config-" +
#ifdef _WIN32
                     std::to_string(::_getpid()) +
#else
                     std::to_string(::getpid()) +
#endif
                     "-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path assets = root / "assets";
    std::optional<std::string> previous_xdg;

    ConfigFixture()
    {
        if (const char* value = std::getenv("XDG_CONFIG_HOME"))
            previous_xdg = value;
        const auto xdg_path = (root / "xdg").string();
        set_xdg(xdg_path.c_str());
        // Asset discovery only needs the names; these tests never load/render.
        const auto model_dir = assets / "characters" / "synthetic" / "default";
        fs::create_directories(model_dir);
        std::ofstream(model_dir / "model.nkm") << "{}";
        std::ofstream(model_dir / "session.nks.json") << "{}";
        std::ofstream(assets / "config.json") << R"({"fps":90})";
    }

    ~ConfigFixture()
    {
        set_xdg(previous_xdg ? previous_xdg->c_str() : nullptr);
        std::error_code ec;
        fs::permissions(root / "readonly", fs::perms::owner_all, fs::perm_options::add, ec);
        fs::permissions(assets, fs::perms::owner_all, fs::perm_options::add, ec);
        fs::remove_all(root, ec);
    }

    fs::path config(const std::string& name, int fps)
    {
        const auto path = root / name;
        std::ofstream(path) << "{\"version\":1,\"fps\":" << fps << "}";
        return path;
    }
};
} // namespace

TEST_CASE("Wallpaper configuration storage is copied and isolated per instance", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto path_a = fixture.config("output-a.json", 30);
    const auto path_b = fixture.config("output-b.json", 45);
    const auto path_b_str = path_b.string();
    const auto assets_str = fixture.assets.string();
    auto a = wallpaper();
    auto b = wallpaper();
    auto default_storage = wallpaper();
    std::string copied_path = path_a.string();
    REQUIRE(nekomote_wallpaper_set_config_path(a.get(), copied_path.c_str()) == NEKOMOTE_OK);
    copied_path.assign(copied_path.size(), 'x');
    REQUIRE(nekomote_wallpaper_set_config_path(b.get(), path_b_str.c_str()) == NEKOMOTE_OK);
    for (auto* handle : {a.get(), b.get(), default_storage.get()})
        REQUIRE(nekomote_wallpaper_set_assets_dir(handle, assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(a.get()) == 30);
    REQUIRE(nekomote_wallpaper_fps_limit(b.get()) == 45);
    REQUIRE(nekomote_wallpaper_fps_limit(default_storage.get()) == 60);
    REQUIRE(nekomote_wallpaper_set_config_path(a.get(), path_b_str.c_str()) == NEKOMOTE_ERROR_BUSY);
    REQUIRE(nekomote_wallpaper_fps_limit(a.get()) == 30);
}

TEST_CASE("Wallpaper config path rejects invalid input and locks at asset setup",
          "[abi][wallpaper]")
{
    ConfigFixture fixture;
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), nullptr) == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), "") == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), "/") == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), ".") == NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), "..") == NEKOMOTE_ERROR_INVALID_INPUT);
    const auto first = fixture.config("first.json", 30);
    const auto second = fixture.config("second.json", 45);
    const auto first_str = first.string();
    const auto second_str = second.string();
    const auto absent_str = (fixture.root / "absent").string();
    const auto assets_str = fixture.assets.string();
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), first_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), second_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), absent_str.c_str()) ==
            NEKOMOTE_ERROR_NOT_FOUND);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), first_str.c_str()) == NEKOMOTE_ERROR_BUSY);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 45);
}

TEST_CASE("Wallpaper explicit config creates parents only when saves are enabled",
          "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto path = fixture.root / "new" / "nested" / "config.json";
    const auto path_str = path.string();
    const auto assets_str = fixture.assets.string();
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_no_save(wp.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), path_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 60);
    REQUIRE_FALSE(fs::exists(path.parent_path()));
    REQUIRE(nekomote_wallpaper_set_no_save(wp.get(), 0) == NEKOMOTE_OK);
    REQUIRE_FALSE(fs::exists(path.parent_path()));
    REQUIRE_FALSE(fs::exists(path));
}

TEST_CASE("Wallpaper explicit config never falls back from unusable storage", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto directory = fixture.root / "not-a-file";
    const auto dir_str = directory.string();
    const auto assets_str = fixture.assets.string();
    const auto other_str = (fixture.root / "other.json").string();
    fs::create_directory(directory);
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), dir_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) ==
            NEKOMOTE_ERROR_IO);
    REQUIRE(std::string(nekomote_error_message()).find(directory.string()) != std::string::npos);
    REQUIRE(nekomote_wallpaper_set_no_save(wp.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) ==
            NEKOMOTE_ERROR_IO);
    // A storage failure does not allow changing the instance's storage identity.
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), other_str.c_str()) ==
            NEKOMOTE_ERROR_BUSY);
}

TEST_CASE("Wallpaper no-save reads read-only storage without enabling writes", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto directory = fixture.root / "readonly";
    fs::create_directory(directory);
    const auto path = directory / "config.json";
    const auto path_str = path.string();
    const auto assets_str = fixture.assets.string();
    std::ofstream(path) << R"({"version":1,"fps":24})";
    fs::permissions(directory, fs::perms::owner_read | fs::perms::owner_exec);
#ifdef _WIN32
    if (::_waccess(directory.c_str(), 2) == 0)
        SKIP("NTFS directory attributes do not revoke write access without ACL modification");
#else
    // Root may bypass ordinary mode bits; do not report an unexecuted negative as PASS.
    if (::faccessat(AT_FDCWD, directory.c_str(), W_OK, AT_EACCESS) == 0)
        SKIP("effective credentials can write the read-only test directory");
#endif
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), path_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_no_save(wp.get(), 1) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 24);
    REQUIRE(nekomote_wallpaper_set_no_save(wp.get(), 0) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 24);
}

TEST_CASE("Wallpaper reads the XDG panel file and never touches asset config", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto assets_str = fixture.assets.string();
    fs::create_directories(fixture.root / "xdg/nekomote");
    const auto panel = fixture.root / "xdg/nekomote/panel.json";
    std::ofstream(panel) << R"({"version":1,"fps":120})";
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 120);
    std::ifstream asset_config(fixture.assets / "config.json");
    std::string content;
    std::getline(asset_config, content);
    REQUIRE(content == R"({"fps":90})");
}

TEST_CASE("Wallpaper rejects a corrupt panel config with a path diagnostic", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto path = fixture.root / "bad-panel.json";
    const auto path_str = path.string();
    const auto assets_str = fixture.assets.string();
    std::ofstream(path) << R"({"fps":30})";
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_config_path(wp.get(), path_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) ==
            NEKOMOTE_ERROR_INVALID_INPUT);
    REQUIRE(std::string(nekomote_error_message()).find(path.string()) != std::string::npos);
}

TEST_CASE("Read-only assets load without creating panel storage", "[abi][wallpaper]")
{
    ConfigFixture fixture;
    const auto assets_str = fixture.assets.string();
    fs::permissions(fixture.assets, fs::perms::owner_read | fs::perms::owner_exec);
    auto wp = wallpaper();
    REQUIRE(nekomote_wallpaper_set_assets_dir(wp.get(), assets_str.c_str()) == NEKOMOTE_OK);
    REQUIRE(nekomote_wallpaper_fps_limit(wp.get()) == 60);
    REQUIRE_FALSE(fs::exists(fixture.root / "xdg"));
    // The pre-existing legacy file is not read, modified or migrated implicitly.
    std::ifstream asset_config(fixture.assets / "config.json");
    std::string content;
    std::getline(asset_config, content);
    REQUIRE(content == R"({"fps":90})");
}
