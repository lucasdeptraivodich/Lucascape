cmake_minimum_required(VERSION 3.20)

project(KinoWall
    VERSION 2.1.0
    DESCRIPTION "Zero-latency Windows 10/11 single-binary live wallpaper engine, service, and Direct2D GUI"
    LANGUAGES CXX RC
)

if(NOT WIN32)
    message(FATAL_ERROR "KinoWall targets Windows 10/11 exclusively.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static MSVC CRT linking (/MT in Release, /MTd in Debug) so dist/KinoWall.exe runs standalone with zero external DLLs
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Output Release executable directly to dist/KinoWall.exe
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}/dist")

set(KINOWALL_COMPILE_DEFS
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    NTDDI_VERSION=0x0A00000B
)

# ------------------------------------------------------------------------------
# KinoWall.exe - Unified Single-Binary (Service + Pre-Warming Engine + Direct2D GUI)
# ------------------------------------------------------------------------------
add_executable(KinoWall WIN32
    src/main.cpp
    src/app.rc
    src/resource.h
    src/common/win_helpers.h
    src/common/crash_guard.h
    src/common/crash_guard.cpp
    src/common/config_manager.h
    src/common/config_manager.cpp
    src/service/service_main.h
    src/service/service_main.cpp
    src/engine/desktop_hook.h
    src/engine/desktop_hook.cpp
    src/engine/blit_shaders.h
    src/engine/media_engine.h
    src/engine/media_engine.cpp
    src/engine/frame_extractor.h
    src/engine/frame_extractor.cpp
    src/engine/mp4_defragmenter.h
    src/engine/mp4_defragmenter.cpp
    src/ui/gui_window.h
    src/ui/gui_window.cpp
    src/ui/ui_tokens.h
    src/ui/tray_icon.h
    src/ui/tray_icon.cpp
)

target_include_directories(KinoWall PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(KinoWall PRIVATE ${KINOWALL_COMPILE_DEFS})

set(KINOWALL_LINK_LIBS
    d3d11.lib
    dxgi.lib
    d2d1.lib
    dwrite.lib
    windowscodecs.lib
    dwmapi.lib
    mfplat.lib
    mfuuid.lib
    mfreadwrite.lib
    wtsapi32.lib
    advapi32.lib
    userenv.lib
    shell32.lib
    ole32.lib
    oleaut32.lib
    shlwapi.lib
    user32.lib
    gdi32.lib
    uuid.lib
    windowsapp.lib
)

target_link_libraries(KinoWall PRIVATE ${KINOWALL_LINK_LIBS})

if(MSVC)
    target_compile_options(KinoWall PRIVATE
        /W4
        /permissive-
        /Zc:__cplusplus
        /utf-8
        $<$<CONFIG:Release>:/O2 /Oi /GL /Gy>
    )
    target_link_options(KinoWall PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
endif()

enable_testing()

add_executable(KinoWallTests
    tests/kinowall_tests.cpp
    src/common/crash_guard.cpp
    src/common/config_manager.cpp
    src/service/service_main.cpp
    src/engine/frame_extractor.cpp
    src/engine/media_engine.cpp
)
target_include_directories(KinoWallTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(KinoWallTests PRIVATE ${KINOWALL_COMPILE_DEFS})
target_link_libraries(KinoWallTests PRIVATE ${KINOWALL_LINK_LIBS})
if(MSVC)
    target_compile_options(KinoWallTests PRIVATE /W4 /permissive- /Zc:__cplusplus /utf-8)
endif()
set_target_properties(KinoWallTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}/bin/Release"
)
add_test(NAME KinoWallTests COMMAND KinoWallTests)
