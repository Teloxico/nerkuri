# Only native readers are shared with the recorder. Keep the monitor UI,
# alerting, automation and plaintext database out of the recorder dependency tree.
if(WIN32)
    set(provider_os windows)
elseif(APPLE)
    set(provider_os macos)
else()
    set(provider_os linux)
endif()
add_library(TelemetryProviders STATIC
    core/network/network_common.cpp core/network/network_factory.cpp
    core/network/network_${provider_os}.cpp
    core/gpu/accelerator.cpp core/gpu/gpu_common.cpp core/gpu/gpu_factory.cpp core/gpu/gpu_${provider_os}.cpp
    core/process/process_common.cpp core/process/process_factory.cpp core/process/process_${provider_os}.cpp)
target_include_directories(TelemetryProviders PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(WIN32)
    target_compile_definitions(TelemetryProviders PRIVATE NOMINMAX)
    target_link_libraries(TelemetryProviders PUBLIC ws2_32 iphlpapi psapi pdh advapi32 dxgi shell32 ole32 uuid)
elseif(APPLE)
    target_link_libraries(TelemetryProviders PUBLIC "-framework IOKit" "-framework CoreFoundation")
else()
    target_link_libraries(TelemetryProviders PUBLIC ${CMAKE_DL_LIBS})
endif()
if(MSVC)
    target_compile_options(TelemetryProviders PRIVATE /W4)
else()
    target_compile_options(TelemetryProviders PRIVATE -Wall -Wextra)
endif()

# src/CMakeLists.txt
if(BUILD_GUI OR BUILD_CLI OR BUILD_TESTS)
    add_subdirectory(utils)
    add_subdirectory(core)
endif()

if(BUILD_RECORDER OR BUILD_GUI)
    add_subdirectory(recorder)
endif()

if(BUILD_CLI)
    add_subdirectory(cli)
endif()

if(BUILD_GUI)
    add_subdirectory(gui)
endif()

function(nerkuri_program target output description)
    if(NOT TARGET ${target})
        return()
    endif()
    set_target_properties(${target} PROPERTIES OUTPUT_NAME "${output}")
    if(WIN32)
        configure_file(../packaging/windows.rc.in "${target}.rc" @ONLY)
        set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/${target}.rc" PROPERTIES
            OBJECT_DEPENDS "${PROJECT_SOURCE_DIR}/assets/nerkuri.ico")
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc")
    endif()
endfunction()

nerkuri_program(ResourceMonitorCLI nerkuri-cli "Nerkuri CLI")
nerkuri_program(ResourceRecorder nerkuri-recorder "Nerkuri Recorder")
if(BUILD_GUI)
    if(APPLE OR WIN32)
        nerkuri_program(ResourceMonitorGUI Nerkuri "Nerkuri")
    else()
        nerkuri_program(ResourceMonitorGUI nerkuri "Nerkuri")
    endif()
endif()
