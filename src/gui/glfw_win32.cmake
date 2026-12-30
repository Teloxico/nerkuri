# GetActiveWindow() reports a window for the input queue, which can be
# shared. A GLFW property on a different HWND is not a local window pointer.
# Restrict the modifier-key repair in _glfwPlatformPollEvents to our list.
function(monitor_scope_glfw_events)
    set(original "${glfw_SOURCE_DIR}/src/win32_window.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${original}")
    file(READ "${original}" code)
    set(lookup [=[window = GetPropW(handle, L"GLFW");]=])
    set(local [=[// Modified by Nerkuri. Use only this GLFW instance's windows.
        window = _glfw.windowListHead;
        while (window && window->win32.handle != handle)
            window = window->next;]=])
    string(REPLACE "${lookup}" "${local}" patched "${code}")
    get_target_property(sources glfw SOURCES)
    if(code STREQUAL patched OR NOT "win32_window.c" IN_LIST sources)
        message(FATAL_ERROR "Review GLFW Win32 event ownership before changing the pinned backend")
    endif()
    set(output "${CMAKE_CURRENT_BINARY_DIR}/monitor_glfw_win32.c")
    file(GENERATE OUTPUT "${output}" CONTENT "${patched}")
    list(REMOVE_ITEM sources win32_window.c)
    set_property(TARGET glfw PROPERTY SOURCES "${sources}" "${output}")
    target_include_directories(glfw PRIVATE "${glfw_SOURCE_DIR}/src")
endfunction()
monitor_scope_glfw_events()
