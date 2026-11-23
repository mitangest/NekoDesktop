find_package(OpenGL REQUIRED)

add_executable(nekomote_win32 WIN32
    main.cpp
    host.cpp
    options.cpp
    debug_log.cpp
    dcomp_vk_presenter.cpp
    nekomote_win32.rc)

set_target_properties(nekomote_win32 PROPERTIES
    OUTPUT_NAME "NekoMote")

target_link_libraries(nekomote_win32
    PRIVATE
        nekomote::abi
        nekomote::host_gpu
        nekomote::host_session
        OpenGL::GL
        dwmapi
        gdi32
        shell32
        user32
        winmm
        nekomote_warnings)

if(MINGW)
    # 保持标准 main() 入口并静态链接全部 MinGW 运行时（含 libgcc / libstdc++ / libmcfgthread），
    # Release 构建自动剥离符号表，一键产出 ~2.75 MB 纯净单文件 NekoMote.exe。
    target_link_options(nekomote_win32 PRIVATE
        -Wl,-e,mainCRTStartup
        -static
        $<$<CONFIG:Release>:-s>)
endif()

if(NEKOMOTE_BUILD_VULKAN)
    target_compile_definitions(nekomote_win32 PRIVATE
        NEKOMOTE_HAS_VULKAN
        VK_USE_PLATFORM_WIN32_KHR)
    target_link_libraries(nekomote_win32 PRIVATE
        d3d11
        dxgi
        dcomp
        Vulkan::Vulkan)
endif()

target_compile_features(nekomote_win32 PRIVATE cxx_std_20)

install(TARGETS nekomote_win32 RUNTIME DESTINATION bin COMPONENT win32)
