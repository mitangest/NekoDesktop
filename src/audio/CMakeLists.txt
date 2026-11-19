find_package(Threads REQUIRED)
add_library(nekomote_audio STATIC device_win32.cpp)
add_library(nekomote::audio ALIAS nekomote_audio)
target_include_directories(nekomote_audio PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(nekomote_audio
    PUBLIC nekomote::application
    PRIVATE nekomote::asset_io ole32 uuid mmdevapi avrt Threads::Threads nekomote_warnings)
