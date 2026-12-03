include(FetchContent)

cmake_policy(SET CMP0135 NEW)

# libdatadog v51.0.0 pre-built binaries for Windows x64, used only by the
# optional standalone HTTP exporter (DD_WIN_PROF_ENABLE_STANDALONE_EXPORTER=ON).
# Embedded/SDK builds do not include this file.
set(DD_WIN_PROF_LIBDATADOG_VERSION "v51.0.0")
set(DD_WIN_PROF_LIBDATADOG_URL
    "https://github.com/DataDog/libdatadog/releases/download/${DD_WIN_PROF_LIBDATADOG_VERSION}/libdatadog-x64-windows.zip"
)
set(DD_WIN_PROF_LIBDATADOG_SHA256
    "f68c6f3b070883ce22c8e022741ee556e397b26b81d8c9617288f3c11b86e0f4"
)
set(DD_WIN_PROF_LIBDATADOG_SOURCE_DIR "" CACHE PATH
    "Local extracted libdatadog x64-windows directory (optional override; not fetched or modified)"
)

if(DD_WIN_PROF_LIBDATADOG_SOURCE_DIR)
    get_filename_component(_LD_ROOT "${DD_WIN_PROF_LIBDATADOG_SOURCE_DIR}" ABSOLUTE)
    if(NOT EXISTS "${_LD_ROOT}/include/datadog/profiling.h")
        message(FATAL_ERROR "libdatadog directory must provide include/datadog/profiling.h: ${_LD_ROOT}")
    endif()
else()
    FetchContent_Declare(
        libdatadog
        URL "${DD_WIN_PROF_LIBDATADOG_URL}"
        URL_HASH "SHA256=${DD_WIN_PROF_LIBDATADOG_SHA256}"
        TIMEOUT 120
        INACTIVITY_TIMEOUT 30
    )
    FetchContent_MakeAvailable(libdatadog)
    set(_LD_ROOT "${libdatadog_SOURCE_DIR}")
endif()

add_library(dd_win_prof_libdatadog_static STATIC IMPORTED GLOBAL)
set_target_properties(dd_win_prof_libdatadog_static PROPERTIES
    IMPORTED_LOCATION_DEBUG          "${_LD_ROOT}/debug/static/datadog_profiling_ffi.lib"
    IMPORTED_LOCATION_RELEASE        "${_LD_ROOT}/release/static/datadog_profiling_ffi.lib"
    IMPORTED_LOCATION_MINSIZEREL     "${_LD_ROOT}/release/static/datadog_profiling_ffi.lib"
    IMPORTED_LOCATION_RELWITHDEBINFO "${_LD_ROOT}/release/static/datadog_profiling_ffi.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${_LD_ROOT}/include"
    INTERFACE_LINK_LIBRARIES "wsock32;shlwapi;Version;iphlpapi"
)

message(STATUS "libdatadog standalone exporter dependency: ${_LD_ROOT} (${DD_WIN_PROF_LIBDATADOG_VERSION})")

if(DD_WIN_PROF_BUILD_INSTALL)
    install(FILES "${_LD_ROOT}/LICENSE" "${_LD_ROOT}/NOTICE" "${_LD_ROOT}/LICENSE-3rdparty.csv"
        DESTINATION licenses/libdatadog)
endif()
