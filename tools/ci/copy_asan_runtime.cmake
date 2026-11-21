# Copy ASan runtime + debug CRT DLLs next to sanitizer executables.
# Usage: cmake -DASAN_DLL=... -DCRT_DIR=... -DDESTS=dir1;dir2 -P copy_asan_runtime.cmake
# DLLs next to the .exe are found by the Windows loader before PATH, so a missing
# PATH can no longer produce a "DLL not found" system dialog.

if(NOT DEFINED ASAN_DLL OR NOT EXISTS "${ASAN_DLL}")
    message(FATAL_ERROR "copy_asan_runtime: ASAN_DLL missing: ${ASAN_DLL}")
endif()

set(_dests ${DESTS})
foreach(d IN LISTS _dests)
    file(MAKE_DIRECTORY "${d}")
    execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ASAN_DLL}" "${d}")
    if(DEFINED CRT_DIR AND EXISTS "${CRT_DIR}")
        file(GLOB _crts "${CRT_DIR}/*.dll")
        foreach(f IN LISTS _crts)
            execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different "${f}" "${d}")
        endforeach()
    endif()
endforeach()

message(STATUS "copy_asan_runtime: ${ASAN_DLL} + CRT -> ${_dests}")