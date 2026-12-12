cmake_minimum_required(VERSION 3.20)

set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "macOS deployment target")

project(csgo_gc)

set(CMAKE_CXX_STANDARD 20)

if (CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(IS_32BIT ON)
endif()

# shouldn't need this
set(CMAKE_SKIP_RPATH TRUE)

if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    if (IS_32BIT)
        set(GC_LIB_DIR ".")
        set(GC_EXE_SUFFIX "_osx")
    else()
        set(GC_LIB_DIR "osx64")
        set(GC_EXE_SUFFIX "_osx64")
    endif()
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if (IS_32BIT)
        set(GC_LIB_DIR ".")
        set(GC_EXE_SUFFIX "_linux")
    else()
        set(GC_LIB_DIR "linux64")
        set(GC_LIB_SUFFIX "_client")
        set(GC_EXE_SUFFIX "_linux64")
    endif()
elseif (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    if (IS_32BIT)
        set(GC_LIB_DIR ".")
    else()
        set(GC_LIB_DIR "x64")
        set(GC_EXE_SUFFIX "_win64")
    endif()
else()
    message(FATAL_ERROR "Unsupported system $[CMAKE_SYSTEM_NAME}")
endif()

if (MSVC)
    # statically linked crt
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/MP)

    # disable exceptions to avoid coroutine related crashes in old builds
    string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    add_compile_definitions(_HAS_EXCEPTIONS=0)
else()
    add_compile_options(-fpic -fvisibility=hidden)

    if (NOT APPLE)
        add_link_options(-Wl,--no-undefined -z noexecstack)
    endif()

    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_link_options(-static-libstdc++ -static-libgcc)
    endif()
endif()

if (VCPKG_TARGET_TRIPLET STREQUAL "x86-windows-static-win7")
    if (NOT IS_32BIT OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR NOT MSVC_VERSION EQUAL 1944)
        message(FATAL_ERROR "The Windows 7 release requires x86 MSVC 14.44 (VS 2022 17.14, v143)")
    endif()
endif()

add_subdirectory(csgo_gc)
add_subdirectory(launcher)
add_subdirectory(steamworks)

if (VCPKG_TARGET_TRIPLET STREQUAL "x86-windows-static-win7")
    foreach(target IN ITEMS csgo_gc csgo srcds)
        target_compile_definitions(${target} PRIVATE WINVER=0x0601 _WIN32_WINNT=0x0601)
    endforeach()
endif()
