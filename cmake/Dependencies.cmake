# Default: pinned source dependencies for development and portable CI archives.
# NEKOMOTE_USE_SYSTEM_DEPS: distribution packages only, with no download fallback.

if(NEKOMOTE_USE_SYSTEM_DEPS)
    include("${CMAKE_CURRENT_LIST_DIR}/SystemDependencies.cmake")
else()
    include(FetchContent)

    set(FETCHCONTENT_QUIET OFF)

    # --- nlohmann/json (header-only) -------------------------------------------------
    set(JSON_SystemInclude ON CACHE BOOL "Treat third-party JSON headers as system includes" FORCE)
    FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG        v3.11.3
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(nlohmann_json)

    # GCC 10 lacks floating-point std::from_chars. Use the same strict,
    # locale-independent conversion on every toolchain, only during scene compilation.
    # Header-only, MIT/Apache-2.0/BSL-1.0; no platform/runtime-library dependency.
    FetchContent_Declare(fast_float SYSTEM
        GIT_REPOSITORY https://github.com/fastfloat/fast_float.git
        GIT_TAG v6.1.6
        GIT_SHALLOW TRUE)
    set(FASTFLOAT_TEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(fast_float)

    # --- stb (header-only, single-file image decode) ---------------------------------
    # nothings/stb has no official release tags; pinned to a specific commit.
    # Update deliberately after review. Current pin corresponds to master at P0.
    FetchContent_Declare(
        stb
        GIT_REPOSITORY https://github.com/nothings/stb.git
        GIT_TAG        2c980bb59875b0d32144a71867fbdebb2f77cd20)
    FetchContent_MakeAvailable(stb)

    # --- zlib & libpng (fallback to pinned static build on Windows/toolchains without system pkgs)
    find_package(ZLIB 1.2.11 QUIET)
    if(NOT TARGET ZLIB::ZLIB)
        FetchContent_Declare(
            zlib
            GIT_REPOSITORY https://github.com/madler/zlib.git
            GIT_TAG        v1.3.1
            GIT_SHALLOW    TRUE
            SOURCE_SUBDIR  _nekomote_manual_)
        FetchContent_MakeAvailable(zlib)
        add_library(nekomote_zlib_vendored STATIC
            "${zlib_SOURCE_DIR}/adler32.c"
            "${zlib_SOURCE_DIR}/compress.c"
            "${zlib_SOURCE_DIR}/crc32.c"
            "${zlib_SOURCE_DIR}/deflate.c"
            "${zlib_SOURCE_DIR}/gzclose.c"
            "${zlib_SOURCE_DIR}/gzlib.c"
            "${zlib_SOURCE_DIR}/gzread.c"
            "${zlib_SOURCE_DIR}/gzwrite.c"
            "${zlib_SOURCE_DIR}/infback.c"
            "${zlib_SOURCE_DIR}/inffast.c"
            "${zlib_SOURCE_DIR}/inflate.c"
            "${zlib_SOURCE_DIR}/inftrees.c"
            "${zlib_SOURCE_DIR}/trees.c"
            "${zlib_SOURCE_DIR}/uncompr.c"
            "${zlib_SOURCE_DIR}/zutil.c")
        set_target_properties(nekomote_zlib_vendored PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_include_directories(nekomote_zlib_vendored SYSTEM PUBLIC "${zlib_SOURCE_DIR}")
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(nekomote_zlib_vendored PRIVATE -w)
        endif()
        add_library(ZLIB::ZLIB ALIAS nekomote_zlib_vendored)
    endif()

    find_package(PNG 1.6 QUIET)
    if(NOT TARGET PNG::PNG)
        FetchContent_Declare(
            libpng
            GIT_REPOSITORY https://github.com/pnggroup/libpng.git
            GIT_TAG        v1.6.43
            GIT_SHALLOW    TRUE
            SOURCE_SUBDIR  _nekomote_manual_)
        FetchContent_MakeAvailable(libpng)
        set(_png_conf_dir "${CMAKE_BINARY_DIR}/_vendored_png")
        file(MAKE_DIRECTORY "${_png_conf_dir}")
        configure_file(
            "${libpng_SOURCE_DIR}/scripts/pnglibconf.h.prebuilt"
            "${_png_conf_dir}/pnglibconf.h"
            COPYONLY)
        add_library(nekomote_png_vendored STATIC
            "${libpng_SOURCE_DIR}/png.c"
            "${libpng_SOURCE_DIR}/pngerror.c"
            "${libpng_SOURCE_DIR}/pngget.c"
            "${libpng_SOURCE_DIR}/pngmem.c"
            "${libpng_SOURCE_DIR}/pngpread.c"
            "${libpng_SOURCE_DIR}/pngread.c"
            "${libpng_SOURCE_DIR}/pngrio.c"
            "${libpng_SOURCE_DIR}/pngrtran.c"
            "${libpng_SOURCE_DIR}/pngrutil.c"
            "${libpng_SOURCE_DIR}/pngset.c"
            "${libpng_SOURCE_DIR}/pngtrans.c"
            "${libpng_SOURCE_DIR}/pngwio.c"
            "${libpng_SOURCE_DIR}/pngwrite.c"
            "${libpng_SOURCE_DIR}/pngwtran.c"
            "${libpng_SOURCE_DIR}/pngwutil.c")
        set_target_properties(nekomote_png_vendored PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_compile_definitions(nekomote_png_vendored PRIVATE
            PNG_ARM_NEON_OPT=0
            PNG_INTEL_SSE_OPT=0
            PNG_MIPS_MSA_OPT=0
            PNG_POWERPC_VSX_OPT=0)
        target_include_directories(nekomote_png_vendored SYSTEM PUBLIC
            "${_png_conf_dir}"
            "${libpng_SOURCE_DIR}")
        target_link_libraries(nekomote_png_vendored PUBLIC ZLIB::ZLIB)
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(nekomote_png_vendored PRIVATE -w)
        endif()
        add_library(PNG::PNG ALIAS nekomote_png_vendored)
    endif()

    # FLAC uses generic BUILD_* options; keep them local to the dependency.
    # Only the linked C library builds, with PIC for external plugin hosts.
    function(nekomote_fetch_flac)
        set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
        set(BUILD_SHARED_LIBS OFF)
        set(CMAKE_POSITION_INDEPENDENT_CODE ON)
        set(BUILD_CXXLIBS OFF)
        set(BUILD_PROGRAMS OFF)
        set(BUILD_EXAMPLES OFF)
        set(BUILD_TESTING OFF)
        set(BUILD_DOCS OFF)
        set(BUILD_UTILS OFF)
        set(WITH_OGG OFF)
        set(INSTALL_MANPAGES OFF)
        set(INSTALL_PKGCONFIG_MODULES OFF)
        set(INSTALL_CMAKE_CONFIG_MODULE OFF)
        # Upstream's cross-unit inline hints warn at GCC 15 LTO links. Keep
        # warnings and project IPO; disable IPO locally for this dependency.
        # This also avoids CMP0069 warnings on its unbuilt helper targets.
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)
        FetchContent_Declare(flac SYSTEM
            GIT_REPOSITORY https://github.com/xiph/flac.git
            GIT_TAG 1.4.3
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(flac)
        set_property(DIRECTORY "${flac_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
        set(NEKOMOTE_FLAC_TARGET FLAC PARENT_SCOPE)
    endfunction()
    nekomote_fetch_flac()

    # --- bc7enc / bc7decomp (MIT / public domain single-file BC7 codec) -------------
    FetchContent_Declare(
        bc7enc
        GIT_REPOSITORY https://github.com/richgel999/bc7enc.git
        GIT_TAG        f66c2e489b07138f2673a2fb3d27c1aa1d565c48
        SOURCE_SUBDIR  _nekomote_manual_)
    FetchContent_MakeAvailable(bc7enc)
    add_library(nekomote_bc7decomp_vendored STATIC "${bc7enc_SOURCE_DIR}/bc7decomp.cpp")
    set_target_properties(nekomote_bc7decomp_vendored PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(nekomote_bc7decomp_vendored SYSTEM PUBLIC "${bc7enc_SOURCE_DIR}")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(nekomote_bc7decomp_vendored PRIVATE -w -O3)
    endif()
    add_library(nekomote_bc7enc_vendored STATIC "${bc7enc_SOURCE_DIR}/bc7enc.c")
    set_target_properties(nekomote_bc7enc_vendored PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(nekomote_bc7enc_vendored SYSTEM PUBLIC "${bc7enc_SOURCE_DIR}")
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(nekomote_bc7enc_vendored PRIVATE -w -O3)
    endif()

    # --- Catch2 (test framework) -----------------------------------------------------
    FetchContent_Declare(
        Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG        v3.5.3
        GIT_SHALLOW    TRUE)
    if(NEKOMOTE_BUILD_TESTS)
        FetchContent_MakeAvailable(Catch2)
        list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
    endif()

    # --- GLFW (preview window + GL context) ------------------------------------------
    FetchContent_Declare(
        glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
        GIT_SHALLOW    TRUE)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    if(NEKOMOTE_BUILD_PREVIEW)
        FetchContent_MakeAvailable(glfw)
    endif()

    # The backend/ABI uses function pointers only; no GLFW or display is needed.
    # The bundled registry makes GL loader generation reproducible.
    if(NEKOMOTE_BUILD_PREVIEW OR NEKOMOTE_BUILD_ABI)
        FetchContent_Declare(glad
            GIT_REPOSITORY https://github.com/Dav1dde/glad.git
            GIT_TAG v2.0.8
            GIT_SHALLOW TRUE
            SOURCE_SUBDIR cmake)
        FetchContent_MakeAvailable(glad)
        # A comma-separated spec keeps glad 2.0.8's CMake output list consistent
        # with MERGE: both APIs are emitted into gl.h/gl.c, not a second gles2.c.
        glad_add_library(nekomote_gl_loader STATIC REPRODUCIBLE MERGE
            API "gl:core=3.3,gles2=3.0" EXTENSIONS GL_EXT_sRGB_write_control)
    endif()
    set(NEKOMOTE_STB_INCLUDE_DIR "${stb_SOURCE_DIR}")
endif()

add_library(nekomote_stb_headers INTERFACE)
target_include_directories(nekomote_stb_headers SYSTEM INTERFACE "${NEKOMOTE_STB_INCLUDE_DIR}")

# --- Vulkan (render_vk backend) ---------------------------------------------------
# Uses the system Vulkan SDK (headers + loader) targeting Vulkan 1.4 core and
# SPIR-V 1.6. The SDK provides glslangValidator for build-time shader compilation;
# the runtime only needs libvulkan (the ICD loader).
if(NEKOMOTE_BUILD_VULKAN)
    find_package(Vulkan 1.4 REQUIRED)
    find_program(NEKOMOTE_GLSLANG_VALIDATOR glslangValidator REQUIRED)
endif()
