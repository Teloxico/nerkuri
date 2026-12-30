# File: src/core/CMakeLists.txt

# IMPORTANT: Check APPLE before UNIX because UNIX is TRUE on macOS!
if(WIN32)
    set(PLATFORM_SOURCES
        cpu/cpu_windows.cpp
        cpu/cpu_windows.h
        memory/memory_windows.cpp
        memory/memory_windows.h
        network/network_windows.h
        disk/disk_windows.cpp
        disk/disk_windows.h
        gpu/gpu_windows.h
        process/process_windows.h
        sensors/sensors_windows.cpp
        sensors/sensors_windows.h
    )
    set(PLATFORM_LIBRARIES
        ws2_32
        iphlpapi
        psapi
        pdh
        advapi32
        dxgi
        setupapi
        powrprof
        wintrust
        crypt32
        shell32
        ole32
        uuid
    )
elseif(APPLE)
    set(PLATFORM_SOURCES
        cpu/cpu_macos.cpp
        cpu/cpu_macos.h
        memory/memory_macos.cpp
        memory/memory_macos.h
        network/network_macos.h
        disk/disk_macos.cpp
        disk/disk_macos.h
        gpu/gpu_macos.h
        process/process_macos.h
        sensors/sensors_macos.cpp
        sensors/sensors_macos.h
    )
    set(PLATFORM_LIBRARIES
        pthread
        dl
        "-framework IOKit"
        "-framework CoreFoundation"
        "-framework CoreGraphics"
        "-framework Security"
    )
elseif(UNIX)
    set(PLATFORM_SOURCES
        cpu/cpu_linux.cpp
        cpu/cpu_linux.h
        memory/memory_linux.cpp
        memory/memory_linux.h
        network/network_linux.h
        disk/disk_linux.cpp
        disk/disk_linux.h
        gpu/gpu_linux.h
        process/process_linux.h
        sensors/sensors_linux.cpp
        sensors/sensors_linux.h
    )
    set(PLATFORM_LIBRARIES
        pthread
        dl
    )
else()
    message(FATAL_ERROR "Unsupported platform")
endif()

add_library(ResourceCore STATIC
    platform.h
    metrics.h

    cpu/cpu_common.cpp
    cpu/cpu_common.h
    cpu/cpu_factory.cpp

    memory/memory_common.cpp
    memory/memory_common.h
    memory/memory_factory.cpp

    network/network_common.h

    disk/disk_common.cpp
    disk/disk_common.h
    disk/disk_factory.cpp

    gpu/gpu_common.h

    process/process_common.h

    sensors/sensors_common.h
    sensors/sensors_factory.cpp

    system_info/system_info.cpp
    system_info/system_info.h

    alerts/alert_manager.cpp
    alerts/alert_manager.h

    database/database.cpp
    database/database.h

    diagnostics/intelligence_engine.cpp
    diagnostics/intelligence_engine.h
    diagnostics/security_auditor.cpp
    diagnostics/security_auditor.h
    diagnostics/process_automator.cpp
    diagnostics/process_automator.h
    diagnostics/network_probe.cpp
    diagnostics/network_probe.h
    diagnostics/report_exporter.cpp
    diagnostics/report_exporter.h

    ${PLATFORM_SOURCES}
)

target_include_directories(ResourceCore PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/cpu
    ${CMAKE_CURRENT_SOURCE_DIR}/memory
    ${CMAKE_CURRENT_SOURCE_DIR}/network
    ${CMAKE_CURRENT_SOURCE_DIR}/disk
    ${CMAKE_CURRENT_SOURCE_DIR}/gpu
    ${CMAKE_CURRENT_SOURCE_DIR}/process
    ${CMAKE_CURRENT_SOURCE_DIR}/sensors
    ${CMAKE_CURRENT_SOURCE_DIR}/system_info
    ${CMAKE_CURRENT_SOURCE_DIR}/alerts
    ${CMAKE_CURRENT_SOURCE_DIR}/database
    ${CMAKE_CURRENT_SOURCE_DIR}/diagnostics
)

target_link_libraries(ResourceCore PUBLIC
    TelemetryProviders
    sqlite3
    ${PLATFORM_LIBRARIES}
)

if(MSVC)
    target_compile_options(ResourceCore PRIVATE /W4 /wd4100)
else()
    target_compile_options(ResourceCore PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

if(WIN32)
    target_compile_definitions(ResourceCore PRIVATE NOMINMAX)
endif()
