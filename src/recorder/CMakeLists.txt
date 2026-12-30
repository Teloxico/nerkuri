# Only the recorder and vault-enabled GUI link the archive and its crypto dependencies.
include(FetchContent)
find_package(Threads REQUIRED)
set(BUILD_TESTING OFF)
set(BUILD_SHARED_LIBS OFF)
if(WIN32 AND NOT DEFINED OPENSSL_NO_ASM)
    set(OPENSSL_NO_ASM ON) # native MinGW build, no NASM dependency
endif()
FetchContent_Declare(boringssl
    URL https://codeload.github.com/google/boringssl/tar.gz/refs/tags/0.20261208.0
    URL_HASH SHA256=422f8e945310dfb2100521335623739108501440eb2ebdefc0bb68f060a695f6
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_Declare(argon2
    URL https://codeload.github.com/P-H-C/phc-winner-argon2/tar.gz/refs/tags/20190702
    URL_HASH SHA256=daf972a89577f8772602bf2eb38b6a3dd3d922bf5724d45e7f9589b5e830442c
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(boringssl argon2)
monitor_remap_source(crypto "${boringssl_SOURCE_DIR}" boringssl)
monitor_remap_source(fipsmodule "${boringssl_SOURCE_DIR}" boringssl)
set_property(DIRECTORY ${boringssl_SOURCE_DIR} PROPERTY EXCLUDE_FROM_ALL YES)
add_library(recorder_argon STATIC
    ${argon2_SOURCE_DIR}/src/argon2.c ${argon2_SOURCE_DIR}/src/core.c
    ${argon2_SOURCE_DIR}/src/encoding.c ${argon2_SOURCE_DIR}/src/ref.c
    ${argon2_SOURCE_DIR}/src/blake2/blake2b.c)
target_compile_definitions(recorder_argon PRIVATE ARGON2_NO_THREADS)
target_include_directories(recorder_argon PUBLIC ${argon2_SOURCE_DIR}/include)

add_library(Recording STATIC history.cpp archive.cpp envelope.cpp collector.cpp totals.cpp private_files.cpp)
target_include_directories(Recording PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(Recording PRIVATE TelemetryProviders crypto recorder_argon sqlite3 Threads::Threads)
if(WIN32)
    target_compile_definitions(Recording PRIVATE NOMINMAX)
    target_link_libraries(Recording PRIVATE iphlpapi pdh advapi32 psapi)
elseif(APPLE)
    target_link_libraries(Recording PRIVATE "-framework IOKit" "-framework CoreFoundation")
endif()

set(recording_targets Recording)
if(BUILD_RECORDER)
    add_executable(ResourceRecorder main.cpp)
    target_link_libraries(ResourceRecorder PRIVATE Recording)
    if(MINGW)
        target_link_options(ResourceRecorder PRIVATE -municode -static "$<$<CONFIG:Release>:-Wl,--strip-debug>")
    endif()
    list(APPEND recording_targets ResourceRecorder)
endif()
foreach(t IN LISTS recording_targets)
    if(MSVC)
        target_compile_options(${t} PRIVATE /W4)
    else()
        target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endforeach()
