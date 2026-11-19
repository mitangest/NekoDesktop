cmake_minimum_required(VERSION 3.25)
if(NOT TARGET ZLIB::ZLIB)
    find_package(ZLIB 1.2.11 REQUIRED)
endif()

add_executable(nekomote_unit_tests
    test_types.cpp
    test_math.cpp
    test_units.cpp
    test_import.cpp
    test_asset_validation.cpp
    test_image.cpp
    test_audio.cpp
    test_deformation.cpp
    test_geometry_scene.cpp
    test_drag_physics.cpp
    test_animation_curve.cpp
    test_animation.cpp
    test_session.cpp
    test_session_asset.cpp
    test_spring.cpp
    test_bend.cpp
    test_chain.cpp
    test_startup_config.cpp
    test_controller.cpp
    test_ui_layout.cpp
    test_ui_menu.cpp)

target_link_libraries(nekomote_unit_tests
    PRIVATE
        nekomote::importer
        nekomote::runtime
        nekomote::application
        nekomote::ui
        Catch2::Catch2WithMain
        ${NEKOMOTE_FLAC_TARGET}
        nlohmann_json::nlohmann_json
        ZLIB::ZLIB)

target_compile_features(nekomote_unit_tests PRIVATE cxx_std_20)
target_include_directories(nekomote_unit_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/asset_io)

target_compile_definitions(nekomote_unit_tests PRIVATE
    NEKOMOTE_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")

include(Catch)
set(NEKOMOTE_CATCH_SKIP_REPORT "test cases: 1 [|] 1 skipped")
if(TARGET nekomote_audio)
    add_executable(nekomote_audio_device_tests test_audio_device.cpp)
    target_link_libraries(nekomote_audio_device_tests PRIVATE nekomote::audio
        Catch2::Catch2WithMain nekomote_warnings)
    add_test(NAME audio_device_contract COMMAND nekomote_audio_device_tests "~[pulse-integration]")
    set_tests_properties(audio_device_contract PROPERTIES TIMEOUT 15)
endif()
catch_discover_tests(nekomote_unit_tests
    TEST_SPEC "~[integration]"
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    EXTRA_ARGS --colour-mode none
    PROPERTIES SKIP_REGULAR_EXPRESSION "${NEKOMOTE_CATCH_SKIP_REPORT}")
catch_discover_tests(nekomote_unit_tests
    TEST_SPEC "[integration]"
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    EXTRA_ARGS --colour-mode none
    PROPERTIES LABELS integration
               SKIP_REGULAR_EXPRESSION "${NEKOMOTE_CATCH_SKIP_REPORT}")

if(NEKOMOTE_BUILD_ABI)
    add_executable(nekomote_abi_negative_test test_abi_negative.c)
    target_link_libraries(nekomote_abi_negative_test PRIVATE nekomote::abi)
    target_compile_features(nekomote_abi_negative_test PRIVATE c_std_11)
    target_compile_options(nekomote_abi_negative_test PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2)
    add_test(NAME abi_negative_test
        COMMAND nekomote_abi_negative_test
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    add_executable(nekomote_abi_test test_abi.c)
    target_link_libraries(nekomote_abi_test PRIVATE nekomote::abi)
    target_compile_features(nekomote_abi_test PRIVATE c_std_11)
    target_compile_options(nekomote_abi_test PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2)
    set(NEKOMOTE_ABI_TEST_MODEL "${CMAKE_SOURCE_DIR}/assets/characters/chocola/date-a/model.nkm")
    set(NEKOMOTE_ABI_TEST_SESSION "${CMAKE_SOURCE_DIR}/assets/characters/chocola/date-a/session.nks.json")
    add_test(NAME abi_test
        COMMAND nekomote_abi_test "${NEKOMOTE_ABI_TEST_MODEL}" "${NEKOMOTE_ABI_TEST_SESSION}"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(abi_test PROPERTIES SKIP_RETURN_CODE 77 LABELS integration)

    add_executable(nekomote_abi_boundary_tests
        test_abi_boundary.cpp test_abi_allocations.cpp test_wallpaper_config_path.cpp
        test_launch_config_abi.cpp)
    target_link_libraries(nekomote_abi_boundary_tests PRIVATE nekomote::abi nekomote::importer
        Catch2::Catch2WithMain nlohmann_json::nlohmann_json nekomote_warnings)
    target_compile_definitions(nekomote_abi_boundary_tests PRIVATE
        NEKOMOTE_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")
    add_test(NAME abi_synthetic_boundary COMMAND nekomote_abi_boundary_tests)
endif()
