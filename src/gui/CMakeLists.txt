# src/gui/CMakeLists.txt — Native ImGui + ImPlot GUI application

add_executable(ResourceMonitorGUI
    main.cpp
    app.cpp
    sample_clock.cpp
    workspace.cpp
    resource_views.cpp
    network_view.cpp
    app_advanced.cpp
    app.h
    desktop_integration.cpp
    desktop_integration.h
    theme.h
    timeline.h
    embedded_fonts.h
)

target_include_directories(ResourceMonitorGUI PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(ResourceMonitorGUI PRIVATE
    Recording
    ResourceCore
    Utils
    implot
)

if(WIN32)
    target_sources(ResourceMonitorGUI PRIVATE game_hud.cpp)
    target_link_libraries(ResourceMonitorGUI PRIVATE comctl32 bcrypt)
endif()

if(MSVC)
    target_compile_definitions(ResourceMonitorGUI PRIVATE NOMINMAX)
    target_compile_options(ResourceMonitorGUI PRIVATE /W4 /wd4100)
else()
    target_compile_options(ResourceMonitorGUI PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

if(MINGW)
    target_link_options(ResourceMonitorGUI PRIVATE -municode -static "$<$<CONFIG:Release>:-Wl,--strip-debug>")
endif()

set(icons "${PROJECT_SOURCE_DIR}/assets")
if(APPLE)
    set_target_properties(ResourceMonitorGUI PROPERTIES
        MACOSX_BUNDLE ON
        MACOSX_BUNDLE_BUNDLE_NAME Nerkuri
        MACOSX_BUNDLE_GUI_IDENTIFIER "io.github.teloxico.Nerkuri"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_ICON_FILE nerkuri.icns)
    set_source_files_properties("${icons}/nerkuri.icns" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(ResourceMonitorGUI PRIVATE "${icons}/nerkuri.icns")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${icons}/nerkuri-32.rgba")
    file(READ "${icons}/nerkuri-32.rgba" pixels HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," pixels "${pixels}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/nerkuri_icon.inc" "${pixels}\n")
    target_include_directories(ResourceMonitorGUI PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

# Keep both font notices with standalone desktop builds.
if(NOT APPLE)
    add_custom_command(TARGET ResourceMonitorGUI POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/IBM-Plex-LICENSE.txt"
                "${PROJECT_SOURCE_DIR}/packaging/licenses/Cousine-OFL-1.1.txt"
                "$<TARGET_FILE_DIR:ResourceMonitorGUI>"
        VERBATIM)
endif()
