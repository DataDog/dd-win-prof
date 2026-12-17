cmake_minimum_required(VERSION 3.21)
project(WindowsUIHangDetector LANGUAGES CXX)

# Internal only: the C contract has no runtime implementation or install rules yet.
add_library(WindowsUIHangDetector STATIC ProbeState.cpp)
target_compile_features(WindowsUIHangDetector PRIVATE cxx_std_17)
target_include_directories(WindowsUIHangDetector PRIVATE include)

if(PROJECT_IS_TOP_LEVEL)
    enable_language(C)
    enable_testing()

    # Compile the API calls without linking them until the Windows runtime exists.
    add_library(HangContractC OBJECT tests/Contract.c)
    target_include_directories(HangContractC PRIVATE include)
    set_target_properties(HangContractC PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)

    add_executable(ProbeStateTests tests/ProbeStateTests.cpp)
    target_include_directories(ProbeStateTests PRIVATE . include)
    target_link_libraries(ProbeStateTests PRIVATE WindowsUIHangDetector)
    set_target_properties(ProbeStateTests PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES)
    add_test(NAME ProbeStateTests COMMAND ProbeStateTests)

    foreach(mode IN ITEMS add_subdirectory FetchContent)
        add_test(NAME Consumer.${mode} COMMAND "${CMAKE_CTEST_COMMAND}"
            --build-and-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer" "${CMAKE_CURRENT_BINARY_DIR}/${mode}"
            --build-generator "${CMAKE_GENERATOR}"
            --build-generator-platform "${CMAKE_GENERATOR_PLATFORM}"
            --build-generator-toolset "${CMAKE_GENERATOR_TOOLSET}"
            --build-config "$<CONFIG>"
            --build-project DetectorConsumer
            --build-options -DEMBED_VIA=${mode} -DFETCHCONTENT_FULLY_DISCONNECTED=ON)
    endforeach()
endif()
