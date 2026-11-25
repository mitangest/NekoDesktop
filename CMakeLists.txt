cmake_minimum_required(VERSION 3.25)

project(nekomote
    VERSION 0.9.0.2
    DESCRIPTION "NekoDesktop: native Vulkan 1.4 2D model runtime and live wallpaper for Windows 11"
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(NEKOMOTE_USE_SYSTEM_DEPS "Use installed dependencies; never download vendored sources" OFF)
option(NEKOMOTE_BUILD_ABI     "Build the C ABI (no window or display required)" ON)
option(NEKOMOTE_BUILD_PREVIEW "Build the GLFW preview application" OFF)
option(NEKOMOTE_BUILD_PLAYER  "Build interactive native player" ${NEKOMOTE_BUILD_PREVIEW})
option(NEKOMOTE_BUILD_TOOLS   "Build offline tools (importer, ...)" ON)
option(NEKOMOTE_BUILD_TESTS   "Build unit tests" ON)
option(NEKOMOTE_BUILD_WIN32   "Build the standalone Windows 11 wallpaper" ON)
option(NEKOMOTE_BUILD_VULKAN  "Build the Vulkan render backend (requires Vulkan SDK)" ON)
option(NEKOMOTE_ENABLE_ASAN   "Enable AddressSanitizer + UBSan" OFF)
option(NEKOMOTE_NATIVE_CPU    "Optimize for the local host CPU microarchitecture (-march=native -mtune=native)" OFF)
option(NEKOMOTE_PORTABLE_AVX2 "Optimize for x86-64-v3 (AVX2/FMA) portable across modern x64 CPUs" OFF)
option(NEKOMOTE_WERROR        "Treat warnings as errors" ON)

if(NEKOMOTE_BUILD_TESTS)
    enable_testing()
endif()

if(NEKOMOTE_BUILD_PLAYER AND NOT NEKOMOTE_BUILD_PREVIEW)
    message(FATAL_ERROR "NEKOMOTE_BUILD_PLAYER requires NEKOMOTE_BUILD_PREVIEW for the GL backend")
endif()
if(NEKOMOTE_BUILD_WIN32 AND NOT WIN32)
    message(FATAL_ERROR "NEKOMOTE_BUILD_WIN32 is only supported on Windows")
endif()
if(NEKOMOTE_BUILD_WIN32 AND NOT NEKOMOTE_BUILD_ABI)
    message(FATAL_ERROR "NEKOMOTE_BUILD_WIN32 requires NEKOMOTE_BUILD_ABI")
endif()

if(NEKOMOTE_ENABLE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(NEKOMOTE_NATIVE_CPU AND (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
    # 本地定制构建启用宿主机原生指令集（AVX2 / Zen4 调度），保持标准浮点舍入语义；
    # Windows x64 SEH 栈对齐仅保证 16 字节，需配合 -mno-avx512f 与汇编器非对齐向量移动指令避免 GCC Win64 栈对齐陷阱。
    if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options(-march=native -mno-avx512f -mtune=native -Wa,-muse-unaligned-vector-move)
    else()
        add_compile_options(-march=native -mtune=native)
    endif()
elseif(NEKOMOTE_PORTABLE_AVX2 AND (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"))
    # 跨机器便携构建启用 x86-64-v3 (AVX2 + FMA + BMI2)，兼容 Intel Haswell / AMD Zen 及以后全部现代 Windows 11 处理器。
    if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options(-march=x86-64-v3 -Wa,-muse-unaligned-vector-move)
    else()
        add_compile_options(-march=x86-64-v3)
    endif()
endif()

add_library(nekomote_warnings INTERFACE)
target_compile_options(nekomote_warnings INTERFACE
    -Wall -Wextra -Wpedantic -Wconversion -Wshadow
    -Wcast-align -Wdouble-promotion -Wformat=2
    -Wnull-dereference -Wpointer-arith -Wmissing-declarations
    $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
    $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
    $<$<COMPILE_LANGUAGE:CXX>:-Woverloaded-virtual>)
if(NEKOMOTE_WERROR)
    target_compile_options(nekomote_warnings INTERFACE -Werror)
endif()

include(cmake/Dependencies.cmake)

if(NEKOMOTE_BUILD_WIN32)
    add_subdirectory(src/host_session)
endif()
add_subdirectory(src/host_gpu)
add_subdirectory(src/model)
add_subdirectory(src/runtime)
add_subdirectory(src/asset_io)
add_subdirectory(src/application)
add_subdirectory(src/ui)

add_subdirectory(tools/import_emote)
add_subdirectory(tools/audio_convert)
add_subdirectory(tools/model_convert)
add_subdirectory(tools/png_recompress)
add_subdirectory(tools/bc7_convert)

if(NEKOMOTE_BUILD_TOOLS)
    add_subdirectory(tools/pose_probe)
    add_subdirectory(tools/playback_probe)
    add_subdirectory(tools/session_probe)
    add_subdirectory(tools/runtime_audit)
    add_subdirectory(tools/anchor_audit)
endif()

if(NEKOMOTE_BUILD_PREVIEW OR NEKOMOTE_BUILD_ABI)
    add_subdirectory(src/render_gl)
endif()
if(NEKOMOTE_BUILD_VULKAN)
    add_subdirectory(src/render_vk)
    if(NEKOMOTE_BUILD_PLAYER OR (NEKOMOTE_BUILD_TESTS AND NEKOMOTE_BUILD_PREVIEW) OR
       (NEKOMOTE_BUILD_ABI AND (NEKOMOTE_BUILD_PREVIEW OR NEKOMOTE_BUILD_WIN32)))
        add_subdirectory(src/host_vulkan)
    endif()
endif()
if(NEKOMOTE_BUILD_ABI)
    add_subdirectory(src/abi)
endif()
if(NEKOMOTE_BUILD_ABI OR NEKOMOTE_BUILD_PLAYER)
    add_subdirectory(src/audio)
endif()
if(NEKOMOTE_BUILD_WIN32)
    add_subdirectory(adapters/win32)
endif()
if(NEKOMOTE_BUILD_PREVIEW)
    find_package(OpenGL REQUIRED)
    add_subdirectory(apps/preview)
    if(NEKOMOTE_BUILD_ABI)
        add_subdirectory(apps/abi_host)
    endif()
    if(NEKOMOTE_BUILD_PLAYER)
        add_subdirectory(apps/player)
        if(NEKOMOTE_BUILD_TOOLS)
            add_subdirectory(tools/audio_probe)
        endif()
    endif()
    if(NEKOMOTE_BUILD_TOOLS)
        add_subdirectory(tools/frame_render)
    endif()
endif()

if(NEKOMOTE_BUILD_TESTS)
    add_subdirectory(tests/unit)
    if(NEKOMOTE_BUILD_PREVIEW)
        add_subdirectory(tests/render)
    endif()
endif()
