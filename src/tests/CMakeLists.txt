# src/tests/CMakeLists.txt
cmake_minimum_required(VERSION 3.15)

include(FetchContent)
FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
    URL_HASH SHA256=1f357c27ca988c3f7c6b4bf68a9395005ac6761f034046e9dde0896e3aba00e4
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
if(WIN32)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
endif()
set(BUILD_GMOCK OFF)
set(INSTALL_GTEST OFF)
FetchContent_MakeAvailable(googletest)

set(TEST_SOURCES
    cpu_tests.cpp
    memory_tests.cpp
    database_tests.cpp
    privacy_tests.cpp
    game_frames_tests.cpp
)

add_executable(ResourceMonitorTests ${TEST_SOURCES})

target_include_directories(ResourceMonitorTests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(ResourceMonitorTests PRIVATE
    ResourceCore
    Utils
    gtest_main
)

include(GoogleTest)
# Serialize tests that share a database path.
gtest_discover_tests(ResourceMonitorTests PROPERTIES RESOURCE_LOCK monitor_fixture_files)

if(BUILD_RECORDER)
    add_executable(RecorderTests recorder_tests.cpp)
    target_link_libraries(RecorderTests PRIVATE Recording gtest_main)
    gtest_discover_tests(RecorderTests PROPERTIES TIMEOUT 60)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME Recorder.CommandLine COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/recorder_integration.py $<TARGET_FILE:ResourceRecorder>)
    set_tests_properties(Recorder.CommandLine PROPERTIES TIMEOUT 150)
endif()

if(BUILD_CLI)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME Monitor.CommandLine COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/monitor_cli.py $<TARGET_FILE:ResourceMonitorCLI> -v)
    set_tests_properties(Monitor.CommandLine PROPERTIES TIMEOUT 100)
endif()
