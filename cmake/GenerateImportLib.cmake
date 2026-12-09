# Generate an MSVC x64 import library (.lib) from an installed Windows DLL
# using dumpbin.exe and lib.exe.
# Required variables:
#   DLL_PATH     - Full path to input .dll
#   OUT_LIB_PATH - Full path to output .lib
#   DUMPBIN_EXE  - Path to dumpbin.exe
#   LIB_EXE      - Path to lib.exe

if(NOT EXISTS "${DLL_PATH}")
    message(FATAL_ERROR "GenerateImportLib: DLL not found: ${DLL_PATH}")
endif()

get_filename_component(_dll_name "${DLL_PATH}" NAME)
get_filename_component(_out_dir "${OUT_LIB_PATH}" DIRECTORY)
get_filename_component(_lib_stem "${OUT_LIB_PATH}" NAME_WE)
file(MAKE_DIRECTORY "${_out_dir}")

set(_exports_txt "${_out_dir}/${_lib_stem}.exports.txt")
set(_def_path "${_out_dir}/${_lib_stem}.def")

execute_process(
    COMMAND "${DUMPBIN_EXE}" /nologo /exports "${DLL_PATH}"
    RESULT_VARIABLE _dump_rc
    OUTPUT_FILE "${_exports_txt}"
    ERROR_VARIABLE _dump_err
)
if(NOT _dump_rc EQUAL 0)
    message(FATAL_ERROR "dumpbin failed for ${DLL_PATH}: ${_dump_err}")
endif()

file(STRINGS "${_exports_txt}" _lines)
set(_def_content "LIBRARY \"${_dll_name}\"\nEXPORTS\n")
set(_in_table FALSE)
set(_export_count 0)

foreach(_line IN LISTS _lines)
    if(_line MATCHES "^[ \t]*ordinal[ \t]+hint[ \t]+RVA[ \t]+name")
        set(_in_table TRUE)
        continue()
    endif()
    if(_in_table)
        if(_line MATCHES "^[ \t]*Summary")
            break()
        endif()
        # Standard export line: <ordinal> <hint> <RVA> <name> ...
        if(_line MATCHES "^[ \t]*([0-9]+)[ \t]+[0-9A-Fa-f]+[ \t]+[0-9A-Fa-f]+[ \t]+([^ \t]+)")
            set(_sym "${CMAKE_MATCH_2}")
            if(NOT _sym STREQUAL "[NONAME]")
                string(APPEND _def_content "    ${_sym}\n")
                math(EXPR _export_count "${_export_count} + 1")
            endif()
        endif()
    endif()
endforeach()

if(_export_count EQUAL 0)
    message(FATAL_ERROR "GenerateImportLib: Failed to extract any exports from ${DLL_PATH}")
endif()

file(WRITE "${_def_path}" "${_def_content}")

execute_process(
    COMMAND "${LIB_EXE}" /nologo /machine:x64 "/def:${_def_path}" "/out:${OUT_LIB_PATH}"
    RESULT_VARIABLE _lib_rc
    OUTPUT_VARIABLE _lib_out
    ERROR_VARIABLE _lib_err
)
if(NOT _lib_rc EQUAL 0)
    message(FATAL_ERROR "lib.exe failed for ${_def_path}: ${_lib_out} ${_lib_err}")
endif()

message(STATUS "Generated import library ${OUT_LIB_PATH} (${_export_count} exports from ${_dll_name})")
