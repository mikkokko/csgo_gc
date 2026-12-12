project(launcher)

# messy
function(launcher_target NAME DEDICATED)
    if (WIN32)
        add_executable(${NAME} WIN32 launcher_win.cpp launcher.manifest launcher.rc)
    else()
        add_executable(${NAME} launcher_unix.cpp)
    endif()
    
    set_target_properties(${NAME} PROPERTIES OUTPUT_NAME ${NAME}${GC_EXE_SUFFIX})
    
    if (MSVC)
        # we need large address awareness and a larger stack to not crash
        target_link_options(${NAME} PRIVATE /LARGEADDRESSAWARE /STACK:1572864)
    endif()
    
    # apple message box
    if (APPLE)
        target_link_libraries(${NAME} PRIVATE "-framework Foundation")
    endif()

    # try to get the linux client to use tcmalloc
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT IS_32BIT)
        add_library(tcmalloc_stub SHARED EXCLUDE_FROM_ALL tcmalloc_stub.cpp)

        set_target_properties(tcmalloc_stub PROPERTIES OUTPUT_NAME tcmalloc_minimal SOVERSION 0)

        target_link_libraries(${NAME} PRIVATE
            "-Wl,--push-state,--no-as-needed"
            tcmalloc_stub
            "-Wl,--pop-state")
    endif()

    if (DEDICATED)
        target_compile_definitions(${NAME} PRIVATE DEDICATED)
    endif()
    
    target_compile_definitions(${NAME} PRIVATE
        GC_LIB_DIR="${GC_LIB_DIR}"
        GC_LIB_SUFFIX="${GC_LIB_SUFFIX}"
        GC_LIB_EXTENSION="${CMAKE_SHARED_LIBRARY_SUFFIX}")

    # this is now statically linked
    target_link_libraries(${NAME} PRIVATE csgo_gc)

    if (VCPKG_TARGET_TRIPLET STREQUAL "x86-windows-static-win7")
        add_custom_command(TARGET ${NAME} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" "-DLINKER=${CMAKE_LINKER}" "-DIMAGE=$<TARGET_FILE:${NAME}>"
                -P "${PROJECT_SOURCE_DIR}/../cmake/check_win7_imports.cmake"
            VERBATIM)
    endif()

    if (OUTDIR)
        add_custom_command(TARGET ${NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy
            $<TARGET_FILE:${NAME}>
            ${OUTDIR}/$<TARGET_FILE_NAME:${NAME}>)
    endif()
endfunction()

launcher_target(csgo OFF)

if (WIN32 OR (IS_32BIT AND NOT APPLE))
    launcher_target(srcds ON)
endif()
