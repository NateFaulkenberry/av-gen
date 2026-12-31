cmake_minimum_required(VERSION 3.28...4.4)

project(avgen
    VERSION 0.1.0
    DESCRIPTION "Real-time GPU audiovisual engine"
    LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJC OBJCXX)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(AVGEN_BUILD_TESTS "Build the test suite" ON)
option(AVGEN_DAWN_FROM_SOURCE "Build Dawn from source instead of using the prebuilt archive" OFF)
# Interpose the global operator new/delete with per-thread allocation counters, so a profile run
# can say where a frame's allocations come from. Off by default not because it measured slow -- its
# cost does not rise above run-to-run variance on this machine -- but because it replaces the global
# operators for the whole program, Dawn and SDL included. See docs/application-performance.md.
option(AVGEN_ALLOC_COUNTERS "Count heap allocations per thread (replaces global new/delete)" OFF)
option(AVGEN_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(AVGEN_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
# UBSan on its own, without ASan's shadow memory: its own nightly job over the whole default set
# (docs/development/ci.md, "Sanitizers"). AVGEN_ENABLE_ASAN already includes these checks.
option(AVGEN_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer alone" OFF)
option(AVGEN_WARNINGS_AS_ERRORS "Treat warnings as errors for engine targets" OFF)
# ADR-2160: a development build bakes this checkout's paths into the binary (AVGEN_SOURCE_DIR,
# AVGEN_SHADER_SOURCE_DIR) so it can find shaders, examples, help and lab cases in the working tree.
# A package must not: OFF defines neither, and the binary finds its shaders beside itself
# (<exe>/shaders) or in AVGEN_SHADER_DIR. tools/package_poc.sh builds with OFF. The test suites read
# AVGEN_SOURCE_DIR in hundreds of places, so OFF needs AVGEN_BUILD_TESTS=OFF.
option(AVGEN_DEV_SOURCE_PATHS "Bake the source tree's paths into the binary (development builds)" ON)
if(NOT AVGEN_DEV_SOURCE_PATHS AND AVGEN_BUILD_TESTS)
    message(FATAL_ERROR "AVGEN_DEV_SOURCE_PATHS=OFF needs AVGEN_BUILD_TESTS=OFF: the suites read AVGEN_SOURCE_DIR")
endif()

# std::source_location and __FILE__ carry the path a file was compiled by. In a package they are relative to the
# repository, so no home folder ships in it; tools/package_poc.sh checks. Set before the dependencies, which it also covers.
if(NOT AVGEN_DEV_SOURCE_PATHS AND NOT MSVC)
    set(_avgen_path_map "-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=")
    if(CPM_SOURCE_CACHE)
        list(PREPEND _avgen_path_map "-ffile-prefix-map=${CPM_SOURCE_CACHE}/=deps/")
    endif()
    add_compile_options(${_avgen_path_map})
endif()

if(APPLE)
    # The prebuilt Dawn archive is built against the macOS 26 SDK with a 26.0 deployment floor.
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING "Minimum macOS version" FORCE)
    endif()
endif()

include(Warnings)
include(Dependencies)

# Runtime asset locations for development builds. The executable also searches next to itself.
set(AVGEN_SHADER_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")

# Where `cmake --install` puts programs. -DAVGEN_PACKAGE_APP=ON lays out "AV Gen.app" (cmake/Install.cmake); never the
# Open Image Denoise or Beat This! files, which the download does not carry.
option(AVGEN_PACKAGE_APP "Install the complete app as AV Gen.app, not the engine/API package" OFF)
if(AVGEN_PACKAGE_APP AND AVGEN_DEV_SOURCE_PATHS)
    message(FATAL_ERROR "avgen: AVGEN_PACKAGE_APP=ON needs AVGEN_DEV_SOURCE_PATHS=OFF")
endif()
if(AVGEN_PACKAGE_APP)
    set(AVGEN_INSTALL_BINDIR "AV Gen.app/Contents/MacOS")
    set(AVGEN_APP_RESOURCES "AV Gen.app/Contents/Resources")
    include(Sparkle)
else()
    set(AVGEN_INSTALL_BINDIR bin)
endif()

add_subdirectory(src)
add_subdirectory(tools)

# GPU World research spike: a disposable prototype, never built by default.
option(AVGEN_GPUWORLD_PROTOTYPE "Build the GPU World research prototype" OFF)
if(AVGEN_GPUWORLD_PROTOTYPE)
    add_subdirectory(prototypes/gpu-world)
endif()

# THE ASTRAL FORGE scene experiment (docs/prototypes/astral-forge/): a disposable prototype, never built by default.
option(AVGEN_ASTRAL_FORGE_PROTOTYPE "Build the Astral Forge scene-experiment prototype" OFF)
if(AVGEN_ASTRAL_FORGE_PROTOTYPE)
    add_subdirectory(prototypes/astral-forge)
endif()

include(Install)

if(AVGEN_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
