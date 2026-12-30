# ===========================================================================
#  Nerkuri — root CMakeLists.txt
#  Cross-platform native system monitor for Windows, Linux, and macOS.
# ===========================================================================
cmake_minimum_required(VERSION 3.24)
project(Nerkuri VERSION 1.2.0 LANGUAGES C CXX)
if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
endif()

# Keep absolute dependency paths (which can include a packager's account
# name) out of assertion and diagnostic strings embedded in release binaries.
function(monitor_remap_source target source label)
    if(TARGET ${target} AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE
            "$<$<COMPILE_LANGUAGE:C,CXX>:-ffile-prefix-map=${source}=${label}>")
    endif()
endfunction()

# Build options
option(BUILD_GUI   "Build the native ImGui + ImPlot GUI application" ON)
option(BUILD_CLI   "Build the CLI application"                        ON)
option(BUILD_RECORDER "Build the headless encrypted totals recorder" ON)
option(BUILD_TESTS "Build the Google Test suite"                      ON)

if(BUILD_TESTS)
    enable_testing()
endif()

# ===========================================================================
#  Third-party dependencies via FetchContent
# ===========================================================================
include(FetchContent)

if(BUILD_GUI)
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL        OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        dc46d3f8129712e42856c20e99a604a3b08ad581 # 3.3.10
    )
    FetchContent_MakeAvailable(glfw)
    if(WIN32)
        # A shared input queue can report another process's active HWND.
        # Patch only our build copy of the pinned GLFW 3.3.10 backend.
        include(src/gui/glfw_win32.cmake)
    endif()

    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        cb16be3a3fc1f9cd146ae24d52b615f8a05fa93d # v1.90.9
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(imgui)

    add_library(imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_demo.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    )
    target_include_directories(imgui PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    monitor_remap_source(imgui "${imgui_SOURCE_DIR}" imgui)
    target_link_libraries(imgui PUBLIC glfw)
    if(WIN32)
        target_sources(imgui PRIVATE ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
        target_link_libraries(imgui PUBLIC d3d11 dxgi d3dcompiler)
    else()
        target_sources(imgui PRIVATE ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
    endif()
    if(APPLE)
        find_package(OpenGL REQUIRED)
        target_link_libraries(imgui PUBLIC OpenGL::GL "-framework Cocoa" "-framework IOKit" "-framework CoreVideo")
        target_compile_definitions(imgui PUBLIC GL_SILENCE_DEPRECATION)
    elseif(NOT WIN32)
        find_package(OpenGL REQUIRED)
        target_link_libraries(imgui PUBLIC OpenGL::GL ${CMAKE_DL_LIBS})
    endif()

    FetchContent_Declare(
        implot
        GIT_REPOSITORY https://github.com/epezent/implot.git
        GIT_TAG        18c72431f8265e2b0b5378a3a73d8a883b2175ff # v0.16
    )
    FetchContent_MakeAvailable(implot)

    add_library(implot STATIC
        ${implot_SOURCE_DIR}/implot.cpp
        ${implot_SOURCE_DIR}/implot_items.cpp
    )
    target_include_directories(implot PUBLIC ${implot_SOURCE_DIR})
    target_link_libraries(implot PUBLIC imgui)
endif()

# ---- SQLite3 (amalgamation) -----------------------------------------------
FetchContent_Declare(
    sqlite3
    URL https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip
    URL_HASH SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3)
add_library(sqlite3 STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
target_compile_definitions(sqlite3 PRIVATE SQLITE_OMIT_LOAD_EXTENSION=1 SQLITE_DQS=0)
target_include_directories(sqlite3 PUBLIC ${sqlite3_SOURCE_DIR})
if(UNIX)
    target_link_libraries(sqlite3 PUBLIC pthread ${CMAKE_DL_LIBS})
endif()
set_target_properties(sqlite3 PROPERTIES LINKER_LANGUAGE C)
if(MSVC)
    target_compile_options(sqlite3 PRIVATE /W0)
else()
    target_compile_options(sqlite3 PRIVATE -w)
endif()

# ===========================================================================
#  Subdirectories
# ===========================================================================
add_subdirectory(src)

# The portable package includes only the selected programs and their notices.
foreach(program IN ITEMS ResourceMonitorGUI ResourceMonitorCLI ResourceRecorder)
    if(TARGET ${program})
        install(TARGETS ${program}
            RUNTIME DESTINATION . COMPONENT Nerkuri
            BUNDLE DESTINATION . COMPONENT Nerkuri)
    endif()
endforeach()
install(FILES LICENSE RECORDER.md PRIVACY.md SECURITY.md CODE_SIGNING.md
    packaging/START-HERE.txt src/gui/IBM-Plex-LICENSE.txt DESTINATION . COMPONENT Nerkuri)
install(DIRECTORY packaging/licenses DESTINATION . COMPONENT Nerkuri)
if(BUILD_GUI AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    install(FILES packaging/nerkuri.desktop assets/nerkuri.png DESTINATION . COMPONENT Nerkuri)
endif()

if(BUILD_TESTS)
    add_subdirectory(src/tests)
endif()

message(STATUS "Nerkuri configured:")
message(STATUS "  Platform:    ${CMAKE_SYSTEM_NAME}")
message(STATUS "  BUILD_GUI:   ${BUILD_GUI}")
message(STATUS "  BUILD_CLI:   ${BUILD_CLI}")
message(STATUS "  BUILD_RECORDER: ${BUILD_RECORDER}")
message(STATUS "  BUILD_TESTS: ${BUILD_TESTS}")
