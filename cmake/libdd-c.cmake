include(FetchContent)

# Use extraction timestamps for archive downloads (avoids CMP0135 warnings).
cmake_policy(SET CMP0135 NEW)

set(DD_WIN_PROF_LIBDD_C_VERSION "v0.1.0")
set(DD_WIN_PROF_LIBDD_C_URL
    "https://github.com/DataDog/libdd-c/releases/download/${DD_WIN_PROF_LIBDD_C_VERSION}/libdd-c-${DD_WIN_PROF_LIBDD_C_VERSION}-source.tar.gz"
)
set(DD_WIN_PROF_LIBDD_C_SHA256
    "4173337d6e17cd757e8025d559ad85ab3f627065f15d9b6688d8a48c6f8b823e"
)
set(DD_WIN_PROF_LIBDD_C_SOURCE_DIR "" CACHE PATH
    "Local libdd-c source root (development override; not fetched or modified)"
)

set(_ddc_source "")
if(TARGET ddc::profiling)
    message(STATUS "libdd-c profiling: reusing existing ddc::profiling target")
elseif(DD_WIN_PROF_LIBDD_C_SOURCE_DIR)
    get_filename_component(_ddc_source "${DD_WIN_PROF_LIBDD_C_SOURCE_DIR}" ABSOLUTE)
    if(NOT EXISTS "${_ddc_source}/profiling/include/ddc/profiling.h")
        message(FATAL_ERROR "libdd-c source must provide profiling/include/ddc/profiling.h: ${_ddc_source}")
    endif()
    add_subdirectory("${_ddc_source}/profiling" "${CMAKE_CURRENT_BINARY_DIR}/libdd-c-profiling")
else()
    FetchContent_Declare(dd_win_prof_libdd_c
        URL "${DD_WIN_PROF_LIBDD_C_URL}"
        URL_HASH "SHA256=${DD_WIN_PROF_LIBDD_C_SHA256}"
        SOURCE_SUBDIR profiling
        BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/libdd-c-profiling"
        TIMEOUT 120
        INACTIVITY_TIMEOUT 30
    )
    FetchContent_MakeAvailable(dd_win_prof_libdd_c)
    set(_ddc_source "${dd_win_prof_libdd_c_SOURCE_DIR}")
endif()

if(NOT TARGET ddc::profiling)
    message(FATAL_ERROR "libdd-c source must provide the ddc::profiling target")
endif()
if(_ddc_source)
    if(NOT EXISTS "${_ddc_source}/profiling/include/ddc/profiling.h" OR
       NOT EXISTS "${_ddc_source}/profiling/include/ddc/profiling_helpers.h")
        message(FATAL_ERROR "libdd-c source must provide ddc/profiling.h and ddc/profiling_helpers.h")
    endif()
    message(STATUS "libdd-c profiling source: ${_ddc_source} (release ${DD_WIN_PROF_LIBDD_C_VERSION})")
    if(DD_WIN_PROF_BUILD_INSTALL)
        install(FILES "${_ddc_source}/LICENSE" "${_ddc_source}/NOTICE"
            "${_ddc_source}/LICENSE-3rdparty.csv" DESTINATION licenses/libdd-c)
        install(DIRECTORY "${_ddc_source}/vendor/licenses/" DESTINATION licenses/libdd-c/vendor)
    endif()
endif()
