cmake_minimum_required(VERSION 3.25)

project(obs-pro-replay
    VERSION 0.1.0
    DESCRIPTION "Broadcast-grade multi-camera replay plugin for OBS Studio"
    LANGUAGES C CXX
)

option(OBS_PRO_REPLAY_BUILD_TESTS "Build unit tests with GoogleTest" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Core dependencies via vcpkg & Qt6
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(Qt6 COMPONENTS Core Gui Widgets Network REQUIRED)

# OBS Studio 33.0.1 SDK (headers + ABI-matched import libs)
include(ObsSdk)

# ---------------------------------------------------------------------------
# Optional embedded Web UI SPA resources (built from web-ui/dist)
# ---------------------------------------------------------------------------
set(OBS_PRO_REPLAY_WEB_UI_DIST "${CMAKE_CURRENT_SOURCE_DIR}/web-ui/dist")
set(OBS_PRO_REPLAY_WEB_UI_QRC "")

if(EXISTS "${OBS_PRO_REPLAY_WEB_UI_DIST}/index.html")
    file(GLOB_RECURSE _web_ui_files RELATIVE "${OBS_PRO_REPLAY_WEB_UI_DIST}" "${OBS_PRO_REPLAY_WEB_UI_DIST}/*")
    set(_qrc_entries "")
    foreach(_rel_file IN LISTS _web_ui_files)
        set(_abs_file "${OBS_PRO_REPLAY_WEB_UI_DIST}/${_rel_file}")
        if(NOT IS_DIRECTORY "${_abs_file}")
            string(APPEND _qrc_entries "    <file alias=\"${_rel_file}\">${_abs_file}</file>\n")
        endif()
    endforeach()

    set(OBS_PRO_REPLAY_WEB_UI_QRC "${CMAKE_CURRENT_BINARY_DIR}/generated/web_ui_resources.qrc")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(WRITE "${OBS_PRO_REPLAY_WEB_UI_QRC}"
        "<RCC>\n  <qresource prefix=\"/web-ui\">\n${_qrc_entries}  </qresource>\n</RCC>\n"
    )
    message(STATUS "Embedding Web UI SPA assets into Qt Resource (:/web-ui): ${OBS_PRO_REPLAY_WEB_UI_DIST}")
else()
    message(STATUS "web-ui/dist/index.html not found; build web-ui/ with pnpm build to embed SPA assets.")
endif()

# ---------------------------------------------------------------------------
# Pure C++20 core library (unit-testable without a running OBS host)
# ---------------------------------------------------------------------------
add_library(obs_pro_replay_core STATIC
    src/core/master-clock.hpp
    src/core/master-clock.cpp
    src/core/plugin-settings.hpp
    src/core/plugin-settings.cpp
    src/core/session-store.hpp
    src/core/session-store.cpp
    src/core/replay-engine.hpp
    src/core/replay-engine.cpp
    src/ingest/source-tap.hpp
    src/ingest/source-tap.cpp
    src/ingest/encoder-profile.hpp
    src/ingest/encoder-profile.cpp
    src/ingest/chunk-writer.hpp
    src/ingest/chunk-writer.cpp
    src/playback/lazy-decoder.hpp
    src/playback/lazy-decoder.cpp
    src/playback/channel-player.hpp
    src/playback/channel-player.cpp
    src/playback/audio-processor.hpp
    src/playback/audio-processor.cpp
    src/automation/clip-exporter.hpp
    src/automation/clip-exporter.cpp
    src/automation/stinger-director.hpp
    src/automation/stinger-director.cpp
    src/control/obs-hotkeys.hpp
    src/control/obs-hotkeys.cpp
)

target_include_directories(obs_pro_replay_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(obs_pro_replay_core
    PUBLIC
        nlohmann_json::nlohmann_json
    PRIVATE
        unofficial::sqlite3::sqlite3
)

if(MSVC)
    target_compile_options(obs_pro_replay_core PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_definitions(obs_pro_replay_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(obs_pro_replay_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# Qt6 Control Server + Native UI library (testable headless without OBS host)
# ---------------------------------------------------------------------------
add_library(obs_pro_replay_control_ui STATIC
    src/control/api-server.hpp
    src/control/api-server.cpp
    src/control/osc-hid-bridge.hpp
    src/control/osc-hid-bridge.cpp
    src/ui/replay-dock.hpp
    src/ui/replay-dock.cpp
    src/ui/settings-dialog.hpp
    src/ui/settings-dialog.cpp
)

target_include_directories(obs_pro_replay_control_ui
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(obs_pro_replay_control_ui
    PUBLIC
        obs_pro_replay_core
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
)

if(MSVC)
    target_compile_options(obs_pro_replay_control_ui PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_definitions(obs_pro_replay_control_ui PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(obs_pro_replay_control_ui PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# OBS Studio Plugin DLL (obs-pro-replay.dll)
# ---------------------------------------------------------------------------
add_library(obs-pro-replay MODULE
    src/plugin-main.cpp
    src/ingest/source-tap-obs.hpp
    src/ingest/source-tap-obs.cpp
    src/ingest/obs-encoder-pipeline.hpp
    src/ingest/obs-encoder-pipeline.cpp
    src/playback/replay-source.hpp
    src/playback/replay-source.cpp
    ${OBS_PRO_REPLAY_WEB_UI_QRC}
)

set_target_properties(obs-pro-replay PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-pro-replay"
)

target_link_libraries(obs-pro-replay
    PRIVATE
        obs_pro_replay_core
        obs_pro_replay_control_ui
        OBS::libobs
        OBS::obs-frontend-api
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
)

if(MSVC)
    target_compile_options(obs-pro-replay PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_definitions(obs-pro-replay PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(obs-pro-replay PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Also stage compiled Web UI under build/data/web-ui alongside plugin output
if(EXISTS "${OBS_PRO_REPLAY_WEB_UI_DIST}/index.html")
    add_custom_command(TARGET obs-pro-replay POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:obs-pro-replay>/data/web-ui"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${OBS_PRO_REPLAY_WEB_UI_DIST}" "$<TARGET_FILE_DIR:obs-pro-replay>/data/web-ui"
        COMMENT "Staging built Web UI assets to $<TARGET_FILE_DIR:obs-pro-replay>/data/web-ui"
    )
endif()

# ---------------------------------------------------------------------------
# GoogleTest Unit Tests (Pure C++ Core + Headless Qt6 / API Server)
# ---------------------------------------------------------------------------
if(OBS_PRO_REPLAY_BUILD_TESTS)
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
    include(GoogleTest)

    add_executable(obs_pro_replay_tests
        tests/test-master-clock.cpp
        tests/test-session-store.cpp
        tests/test-replay-engine.cpp
        tests/test-source-tap.cpp
        tests/test-encoder-profile.cpp
        tests/test-chunk-writer.cpp
        tests/test-channel-player.cpp
        tests/test-clip-exporter.cpp
        tests/test-stinger-director.cpp
        tests/test-audio-processor.cpp
        tests/test-obs-hotkeys-vendor.cpp
    )

    target_link_libraries(obs_pro_replay_tests
        PRIVATE
            obs_pro_replay_core
            GTest::gtest
            GTest::gtest_main
    )

    if(MSVC)
        target_compile_options(obs_pro_replay_tests PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    endif()

    gtest_discover_tests(obs_pro_replay_tests)

    # Headless Qt6 + Embedded API Server tests (runs with QT_QPA_PLATFORM=minimal)
    add_executable(obs_pro_replay_qt_tests
        tests/qt-test-main.cpp
        tests/test-api-server.cpp
        tests/test-qt-ui.cpp
        tests/test-osc-hid-bridge.cpp
        ${OBS_PRO_REPLAY_WEB_UI_QRC}
    )

    target_link_libraries(obs_pro_replay_qt_tests
        PRIVATE
            obs_pro_replay_control_ui
            obs_pro_replay_core
            Qt6::Core
            Qt6::Gui
            Qt6::Widgets
            Qt6::Network
            GTest::gtest
    )

    if(MSVC)
        target_compile_options(obs_pro_replay_qt_tests PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    endif()

    # Copy Qt6 runtime DLLs + minimal platform plugin on Windows so ctest and direct invocation work seamlessly
    if(WIN32)
        get_target_property(_qt_core_loc Qt6::Core IMPORTED_LOCATION_RELEASE)
        if(NOT _qt_core_loc)
            get_target_property(_qt_core_loc Qt6::Core IMPORTED_LOCATION)
        endif()
        get_filename_component(_qt_bin_dir "${_qt_core_loc}" DIRECTORY)
        get_filename_component(_qt_root_dir "${_qt_bin_dir}" DIRECTORY)
        set(_qt_minimal_plugin "${_qt_root_dir}/plugins/platforms/qminimal.dll")

        add_custom_command(TARGET obs_pro_replay_qt_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:Qt6::Core>"
                "$<TARGET_FILE:Qt6::Gui>"
                "$<TARGET_FILE:Qt6::Widgets>"
                "$<TARGET_FILE:Qt6::Network>"
                "$<TARGET_FILE_DIR:obs_pro_replay_qt_tests>"
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:obs_pro_replay_qt_tests>/platforms"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_qt_minimal_plugin}"
                "$<TARGET_FILE_DIR:obs_pro_replay_qt_tests>/platforms/qminimal.dll"
            COMMENT "Copying Qt6 runtime DLLs and qminimal platform plugin for headless Qt tests"
        )
    endif()

    gtest_discover_tests(obs_pro_replay_qt_tests
        DISCOVERY_MODE PRE_TEST
        PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=minimal"
    )
endif()
