cmake_minimum_required(VERSION 3.21)
project(WindowsUIHangDetector LANGUAGES CXX)

add_library(WindowsUIHangDetector STATIC ProbeState.cpp Detector.cpp Runtime.cpp)
target_compile_features(WindowsUIHangDetector PRIVATE cxx_std_17)
target_include_directories(WindowsUIHangDetector PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(WindowsUIHangDetector PRIVATE user32)

if(PROJECT_IS_TOP_LEVEL)
    enable_language(C)
    enable_testing()

    foreach(test IN ITEMS ProbeStateTests RuntimeTests)
        add_executable(${test} tests/${test}.cpp)
        target_include_directories(${test} PRIVATE .)
        target_link_libraries(${test} PRIVATE WindowsUIHangDetector)
        set_target_properties(${test} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES)
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 30)
    endforeach()

    foreach(mode IN ITEMS add_subdirectory FetchContent)
        add_test(NAME Consumer.${mode} COMMAND "${CMAKE_CTEST_COMMAND}"
            --build-and-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer" "${CMAKE_CURRENT_BINARY_DIR}/${mode}"
            --build-generator "${CMAKE_GENERATOR}"
            --build-generator-platform "${CMAKE_GENERATOR_PLATFORM}"
            --build-generator-toolset "${CMAKE_GENERATOR_TOOLSET}"
            --build-config "$<CONFIG>"
            --build-project DetectorConsumer
            --build-options -DEMBED_VIA=${mode} -DFETCHCONTENT_FULLY_DISCONNECTED=ON
            --test-command "${CMAKE_CTEST_COMMAND}" -C "$<CONFIG>" --output-on-failure --no-tests=error)
    endforeach()
endif()
