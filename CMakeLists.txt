cmake_minimum_required(VERSION 3.25)

cmake_policy(SET CMP0091 NEW)

project(MP4LosslessCut
    VERSION 0.2.0
    DESCRIPTION "Lightweight lossless MP4 interval cutter"
    LANGUAGES CXX
)

# Match the static MSVC runtime used by the FFmpeg overlay triplet.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Use the CMake package configuration exported by the pinned vcpkg FFmpeg port.
# This avoids requiring a separate pkg-config executable on the build runner.
find_package(FFMPEG REQUIRED)

add_executable(MP4LosslessCut WIN32
    src/main.cpp
    src/media_probe.cpp
    src/access_unit_inspector.cpp
    src/boundary_search.cpp
    src/nal_inspector.cpp
    src/video_renderer.cpp
    src/video_playback.cpp
    src/navigation_worker.cpp
    src/seek_preview_worker.cpp
    src/audio_playback.cpp
)

target_compile_features(MP4LosslessCut PRIVATE cxx_std_20)

target_include_directories(MP4LosslessCut PRIVATE
    ${FFMPEG_INCLUDE_DIRS}
)

target_link_directories(MP4LosslessCut PRIVATE
    ${FFMPEG_LIBRARY_DIRS}
)

target_link_libraries(MP4LosslessCut PRIVATE
    ${FFMPEG_LIBRARIES}
    comdlg32
    shell32
    user32
    gdi32
    d3d11
    dxgi
    d3dcompiler
    ole32
    uuid
    comctl32
)

include(CTest)
if(BUILD_TESTING)
    add_executable(stage6_nal_tests
        tests/nal_inspector_tests.cpp
        src/nal_inspector.cpp
        src/access_unit_inspector.cpp
        src/boundary_search.cpp
    )
    target_compile_features(stage6_nal_tests PRIVATE cxx_std_20)
    target_include_directories(stage6_nal_tests PRIVATE src ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(stage6_nal_tests PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(stage6_nal_tests PRIVATE ${FFMPEG_LIBRARIES})
    add_test(NAME stage6_nal_tests COMMAND stage6_nal_tests)

    add_executable(stage6_navigation_tests tests/navigation_logic_tests.cpp)
    target_compile_features(stage6_navigation_tests PRIVATE cxx_std_20)
    target_include_directories(stage6_navigation_tests PRIVATE src)
    add_test(NAME stage6_navigation_tests COMMAND stage6_navigation_tests)

    add_executable(stage7_packet_copy_tests
        tests/packet_copy_logic_tests.cpp
    )
    target_compile_features(stage7_packet_copy_tests PRIVATE cxx_std_20)
    target_include_directories(stage7_packet_copy_tests PRIVATE src)
    add_test(NAME stage7_packet_copy_tests COMMAND stage7_packet_copy_tests)

    if(MSVC)
        target_compile_options(stage6_nal_tests PRIVATE /W4 /permissive- /utf-8)
        target_compile_options(stage6_navigation_tests PRIVATE /W4 /permissive- /utf-8)
        target_compile_options(stage7_packet_copy_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
endif()

if(MSVC)
    target_compile_options(MP4LosslessCut PRIVATE /W4 /permissive- /utf-8)
endif()
