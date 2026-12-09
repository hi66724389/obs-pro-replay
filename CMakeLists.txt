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

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Core dependencies via vcpkg & Qt6
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(Qt6 COMPONENTS Core Gui Widgets Network REQUIRED)

# OBS Studio 33.0.1 SDK (headers + ABI-matched import libs)
include(ObsSdk)

# ---------------------------------------------------------------------------
# Pure C++20 core library (unit-testable without a running OBS host)
# ---------------------------------------------------------------------------
add_library(obs_pro_replay_core STATIC
    src/core/master-clock.hpp
    src/core/master-clock.cpp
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
)

set_target_properties(obs-pro-replay PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-pro-replay"
)

target_link_libraries(obs-pro-replay
    PRIVATE
        obs_pro_replay_core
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

# ---------------------------------------------------------------------------
# GoogleTest Unit Tests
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
endif()
