cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED NEOETER_DEBUG_UI)
    option(NEOETER_DEBUG_UI "Build the in-game ImGui debug panel" ON)
endif()

# Standalone configuration when built directly
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(neoeter_render LANGUAGES C CXX VERSION 1.0.0)

    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

    if(WIN32)
        add_compile_definitions(WIN32 _WINDOWS _CRT_SECURE_NO_WARNINGS)
    else()
        add_compile_definitions(_GNU_SOURCE)
        add_compile_options(
            -Wall
            -Wextra
            -Wno-unused-parameter
            -Wno-invalid-offsetof
            -Wno-multichar
            -Wno-sign-compare
            -fPIC
        )
    endif()

    option(BUILD_TESTING "Build neoeter_render unit tests" ON)
    if(BUILD_TESTING)
        enable_testing()
    endif()

    # Resolve sibling dependencies when built standalone inside the workspace or with deps/
    set(_ETERLIB_DEPS neoeter_platform_base neoeter_platform_locale neoeter_io neoeter_image neoeter_platform_math)
    foreach(_dep IN LISTS _ETERLIB_DEPS)
        if(NOT TARGET ${_dep})
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_dep}/CMakeLists.txt")
                add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../${_dep}" "${CMAKE_BINARY_DIR}/deps/${_dep}" EXCLUDE_FROM_ALL)
            elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/${_dep}/CMakeLists.txt")
                add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/deps/${_dep}" "${CMAKE_BINARY_DIR}/deps/${_dep}" EXCLUDE_FROM_ALL)
            endif()
        endif()
    endforeach()
endif()

# Find dependencies: Threads, SDL2 (both targets), OpenGL/Freetype
find_package(Threads REQUIRED)
find_package(SDL2 REQUIRED)
if(UNIX)
    find_package(OpenGL REQUIRED)
    find_package(Freetype REQUIRED)
    find_package(Fontconfig QUIET)
endif()

if(NEOETER_RENDERER STREQUAL "VK")
    find_package(Vulkan REQUIRED)
    # The window layer still creates a desktop GL context until a Vulkan
    # swapchain exists, so MSWindow.cpp keeps its GL symbols.
    set(_NEOETER_RENDER_LIB Vulkan::Vulkan OpenGL::GL)
elseif(NEOETER_RENDERER STREQUAL "GLES")
    find_library(GLESV2_LIBRARY NAMES GLESv2 REQUIRED)
    set(_NEOETER_RENDER_LIB ${GLESV2_LIBRARY})
else()
    set(_NEOETER_RENDER_LIB OpenGL::GL)
endif()

file(GLOB ETERLIB_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
if(NOT NEOETER_DEBUG_UI)
    list(FILTER ETERLIB_SOURCES EXCLUDE REGEX "/Debug\\.cpp$")
endif()

if(WIN32)
    list(APPEND ETERLIB_SOURCES
        adapters/win32/NativeWindow.cpp
        font/gdi/FontRasterizer.cpp
    )
else()
    list(APPEND ETERLIB_SOURCES
        adapters/posix/NativeWindow.cpp
        font/freetype/FontLocator.cpp
        font/freetype/FontRasterizer.cpp
    )
    if(Fontconfig_FOUND)
        list(APPEND ETERLIB_SOURCES font/freetype/FontLocatorFontconfig.cpp)
    else()
        list(APPEND ETERLIB_SOURCES font/freetype/FontLocatorFallback.cpp)
    endif()
endif()
file(GLOB ETERLIB_HEADERS CONFIGURE_DEPENDS
    "${NEOETER_INCLUDE_DIR}/Neoeter/Render/*.h"
    "${NEOETER_INCLUDE_DIR}/Neoeter/Platform/*.h"
)

add_library(neoeter_render STATIC
    ${ETERLIB_SOURCES}
    ${ETERLIB_HEADERS}
)
add_library(Neoeter::Render ALIAS neoeter_render)

target_include_directories(neoeter_render
    PUBLIC
        $<BUILD_INTERFACE:${NEOETER_INCLUDE_DIR}>
        $<BUILD_INTERFACE:${NEOETER_INCLUDE_DIR}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(neoeter_render
    PUBLIC
        neoeter_platform_base
        neoeter_platform_locale
        neoeter_io
        neoeter_image
        neoeter_platform_math
        Threads::Threads
        SDL2::SDL2
        $<$<PLATFORM_ID:Linux,Darwin>:${_NEOETER_RENDER_LIB}>
        $<$<PLATFORM_ID:Linux,Darwin>:Freetype::Freetype>
)

if(NEOETER_DEBUG_UI)
    if(NOT TARGET imgui)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../external/imgui" "${CMAKE_BINARY_DIR}/external/imgui" EXCLUDE_FROM_ALL)
    endif()

    target_link_libraries(neoeter_render PRIVATE imgui)
    target_compile_definitions(neoeter_render PUBLIC NEOETER_DEBUG_UI=1)
endif()

# Optional: resolve font face names to files (FontLocator.cpp). Without it the
# lookup falls back to fixed FHS paths, which don't exist on NixOS.
if(UNIX AND Fontconfig_FOUND)
    target_link_libraries(neoeter_render PRIVATE Fontconfig::Fontconfig)
endif()

# Unit Tests
if((CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND BUILD_TESTING) OR BUILD_TESTS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
        add_subdirectory(tests)
    endif()
endif()
