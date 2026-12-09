# Locate or provision OBS Studio 33.0.1 headers and import libraries
# Creates imported targets:
#   OBS::libobs
#   OBS::obs-frontend-api

include_guard(GLOBAL)

set(OBS_SDK_VERSION "33.0.1" CACHE STRING "OBS Studio version used for headers when no preinstalled libobs SDK is found")
set(OBS_INSTALL_DIR "C:/Program Files/obs-studio" CACHE PATH "Path to installed OBS Studio (used on Windows to generate ABI-exact import libs)")

find_package(libobs QUIET)
find_package(obs-frontend-api QUIET)

if(TARGET OBS::libobs AND TARGET OBS::obs-frontend-api)
    message(STATUS "Using system/prefix OBS SDK targets (OBS::libobs, OBS::obs-frontend-api)")
    return()
endif()

set(_obs_deps_dir "${CMAKE_CURRENT_BINARY_DIR}/_deps/obs-studio-${OBS_SDK_VERSION}")
set(_obs_src_dir "${_obs_deps_dir}/obs-studio-${OBS_SDK_VERSION}")
set(_obs_tarball "${_obs_deps_dir}/obs-studio-${OBS_SDK_VERSION}.tar.gz")

if(NOT EXISTS "${_obs_src_dir}/libobs/obs.h" OR NOT EXISTS "${_obs_src_dir}/frontend/api/obs-frontend-api.h")
    file(MAKE_DIRECTORY "${_obs_deps_dir}")
    if(NOT EXISTS "${_obs_tarball}")
        set(_obs_url "https://github.com/obsproject/obs-studio/archive/refs/tags/${OBS_SDK_VERSION}.tar.gz")
        message(STATUS "Downloading OBS Studio ${OBS_SDK_VERSION} headers from ${_obs_url}...")
        file(DOWNLOAD "${_obs_url}" "${_obs_tarball}"
            SHOW_PROGRESS
            STATUS _dl_status
            TLS_VERIFY ON
        )
        list(GET _dl_status 0 _dl_code)
        list(GET _dl_status 1 _dl_msg)
        if(NOT _dl_code EQUAL 0)
            file(REMOVE "${_obs_tarball}")
            message(FATAL_ERROR "Failed to download OBS Studio ${OBS_SDK_VERSION} archive: ${_dl_msg}")
        endif()
    endif()

    message(STATUS "Extracting OBS Studio ${OBS_SDK_VERSION} libobs and frontend/api headers...")
    file(ARCHIVE_EXTRACT
        INPUT "${_obs_tarball}"
        DESTINATION "${_obs_deps_dir}"
        PATTERNS
            "obs-studio-${OBS_SDK_VERSION}/libobs/*"
            "obs-studio-${OBS_SDK_VERSION}/frontend/api/*"
    )
endif()

set(_obs_gen_inc "${CMAKE_CURRENT_BINARY_DIR}/generated/obs-sdk/include")
file(MAKE_DIRECTORY "${_obs_gen_inc}")

set(OBS_DATA_PATH "")
set(OBS_PLUGIN_PATH "")
set(OBS_PLUGIN_DESTINATION "")
set(OBS_RELEASE_CANDIDATE 0)
set(OBS_BETA 0)
configure_file(
    "${_obs_src_dir}/libobs/obsconfig.h.in"
    "${_obs_gen_inc}/obsconfig.h"
    @ONLY
)

if(WIN32 AND MSVC)
    set(_obs_bin_dir "${OBS_INSTALL_DIR}/bin/64bit")
    set(_obs_dll "${_obs_bin_dir}/obs.dll")
    set(_obs_fe_dll "${_obs_bin_dir}/obs-frontend-api.dll")

    if(NOT EXISTS "${_obs_dll}" OR NOT EXISTS "${_obs_fe_dll}")
        message(FATAL_ERROR
            "OBS Studio DLLs not found in ${_obs_bin_dir}. "
            "Set -DOBS_INSTALL_DIR=<path-to-obs-studio> or provide libobs via CMAKE_PREFIX_PATH."
        )
    endif()

    find_program(MSVC_DUMPBIN_EXE NAMES dumpbin REQUIRED)
    find_program(MSVC_LIB_EXE NAMES lib REQUIRED)

    set(_obs_lib_dir "${CMAKE_CURRENT_BINARY_DIR}/generated/obs-sdk/lib")
    set(_obs_lib "${_obs_lib_dir}/obs.lib")
    set(_obs_fe_lib "${_obs_lib_dir}/obs-frontend-api.lib")

    if(NOT EXISTS "${_obs_lib}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}"
                "-DDLL_PATH=${_obs_dll}"
                "-DOUT_LIB_PATH=${_obs_lib}"
                "-DDUMPBIN_EXE=${MSVC_DUMPBIN_EXE}"
                "-DLIB_EXE=${MSVC_LIB_EXE}"
                -P "${CMAKE_CURRENT_LIST_DIR}/GenerateImportLib.cmake"
            RESULT_VARIABLE _rc1
        )
        if(NOT _rc1 EQUAL 0)
            message(FATAL_ERROR "Failed to generate obs.lib from ${_obs_dll}")
        endif()
    endif()

    if(NOT EXISTS "${_obs_fe_lib}")
        execute_process(
            COMMAND "${CMAKE_COMMAND}"
                "-DDLL_PATH=${_obs_fe_dll}"
                "-DOUT_LIB_PATH=${_obs_fe_lib}"
                "-DDUMPBIN_EXE=${MSVC_DUMPBIN_EXE}"
                "-DLIB_EXE=${MSVC_LIB_EXE}"
                -P "${CMAKE_CURRENT_LIST_DIR}/GenerateImportLib.cmake"
            RESULT_VARIABLE _rc2
        )
        if(NOT _rc2 EQUAL 0)
            message(FATAL_ERROR "Failed to generate obs-frontend-api.lib from ${_obs_fe_dll}")
        endif()
    endif()

    add_library(OBS::libobs SHARED IMPORTED GLOBAL)
    set_target_properties(OBS::libobs PROPERTIES
        IMPORTED_IMPLIB "${_obs_lib}"
        IMPORTED_LOCATION "${_obs_dll}"
        INTERFACE_INCLUDE_DIRECTORIES "${_obs_src_dir}/libobs;${_obs_gen_inc}"
    )

    add_library(OBS::obs-frontend-api SHARED IMPORTED GLOBAL)
    set_target_properties(OBS::obs-frontend-api PROPERTIES
        IMPORTED_IMPLIB "${_obs_fe_lib}"
        IMPORTED_LOCATION "${_obs_fe_dll}"
        INTERFACE_INCLUDE_DIRECTORIES "${_obs_src_dir}/frontend/api"
        INTERFACE_LINK_LIBRARIES "OBS::libobs"
    )
else()
    message(FATAL_ERROR "Non-Windows platforms require preinstalled libobs and obs-frontend-api via CMAKE_PREFIX_PATH.")
endif()
