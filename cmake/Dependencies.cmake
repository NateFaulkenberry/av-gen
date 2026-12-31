# All third-party dependencies, pinned. See docs/dependencies.md for purpose and licence of each.
# Policy: SYSTEM + EXCLUDE_FROM_ALL for everything; per-package options only; no global policy
# overrides (ADR-008).

set(CPM_SOURCE_CACHE "${CMAKE_SOURCE_DIR}/.cache/cpm" CACHE PATH "CPM source cache")
set(CPM_USE_LOCAL_PACKAGES OFF)
include(CPM)

find_package(Threads REQUIRED)

# ---- fmt + spdlog (logging) -------------------------------------------------------------------
CPMAddPackage(
    NAME fmt
    GITHUB_REPOSITORY fmtlib/fmt
    GIT_TAG 12.2.0
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "FMT_INSTALL OFF" "FMT_DOC OFF" "FMT_TEST OFF")

CPMAddPackage(
    NAME spdlog
    GITHUB_REPOSITORY gabime/spdlog
    GIT_TAG v1.17.0
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "SPDLOG_FMT_EXTERNAL ON" "SPDLOG_INSTALL OFF" "SPDLOG_BUILD_EXAMPLE OFF" "SPDLOG_BUILD_TESTS OFF")

# ---- glm (math) -------------------------------------------------------------------------------
CPMAddPackage(
    NAME glm
    GITHUB_REPOSITORY g-truc/glm
    GIT_TAG 1.0.3
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "GLM_BUILD_TESTS OFF" "GLM_BUILD_INSTALL OFF" "GLM_ENABLE_CXX_20 ON")

# ---- nlohmann/json (serialisation) -----------------------------------------------------------
CPMAddPackage(
    NAME nlohmann_json
    GITHUB_REPOSITORY nlohmann/json
    GIT_TAG v3.12.0
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "JSON_BuildTests OFF" "JSON_Install OFF")

# ---- miniaudio (audio decoding + device I/O), header-only, implementation in src/audio ---------
CPMAddPackage(
    NAME miniaudio
    GITHUB_REPOSITORY mackron/miniaudio
    GIT_TAG 0.11.25
    DOWNLOAD_ONLY YES)
add_library(miniaudio INTERFACE)
target_include_directories(miniaudio SYSTEM INTERFACE "${miniaudio_SOURCE_DIR}")
add_library(miniaudio::miniaudio ALIAS miniaudio)

# ---- KissFFT (scalar reference FFT), compiled directly with float scalars ----------------------
CPMAddPackage(
    NAME kissfft
    GITHUB_REPOSITORY mborgerding/kissfft
    GIT_TAG 131.2.0
    DOWNLOAD_ONLY YES)
add_library(kissfft STATIC EXCLUDE_FROM_ALL
    "${kissfft_SOURCE_DIR}/kiss_fft.c"
    "${kissfft_SOURCE_DIR}/kiss_fftr.c")
target_include_directories(kissfft SYSTEM PUBLIC "${kissfft_SOURCE_DIR}")
target_compile_definitions(kissfft PUBLIC kiss_fft_scalar=float KISS_FFT_SHARED=0)
set_target_properties(kissfft PROPERTIES C_STANDARD 99)
add_library(kissfft::kissfft ALIAS kissfft)

# ---- libebur128 (ITU-R BS.1770 / EBU R128 loudness), compiled directly -------------------------
# Music intelligence package G (src/music/loudness.cpp): integrated, short-term and range loudness and true peak, in
# the background only. Pinned to the commit v1.2.6 points at. MIT.
CPMAddPackage(
    NAME libebur128
    GITHUB_REPOSITORY jiixyj/libebur128
    GIT_TAG 67b33abe1558160ed76ada1322329b0e9e058b02
    DOWNLOAD_ONLY YES)
add_library(ebur128 STATIC EXCLUDE_FROM_ALL "${libebur128_SOURCE_DIR}/ebur128/ebur128.c")
target_include_directories(ebur128 SYSTEM PUBLIC "${libebur128_SOURCE_DIR}/ebur128")
# ebur128.c includes its bundled <sys/queue.h> from this folder when the system has none.
target_include_directories(ebur128 SYSTEM PRIVATE "${libebur128_SOURCE_DIR}/ebur128/queue")
set_target_properties(ebur128 PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
add_library(ebur128::ebur128 ALIAS ebur128)

# ---- fastgltf (glTF 2.0 loader) -----------------------------------------------------------------
CPMAddPackage(
    NAME fastgltf
    GITHUB_REPOSITORY spnda/fastgltf
    GIT_TAG v0.9.0
    SYSTEM YES EXCLUDE_FROM_ALL YES
    # CMAKE_DISABLE_FIND_PACKAGE_simdjson: fastgltf links any simdjson find_package() finds, and a machine with
    # Homebrew's simdjson then links its dylib -- unpinned, and absent wherever the binary runs next. CI hit exactly
    # that on 2026-10-14 (the build image had simdjson, the test runners did not: every shard died in dyld). With the
    # lookup off, fastgltf compiles its own pinned single-header simdjson (v3.12.3) into the static library.
    OPTIONS "FASTGLTF_COMPILE_AS_CPP20 ON" "FASTGLTF_ENABLE_TESTS OFF" "FASTGLTF_ENABLE_EXAMPLES OFF"
            "CMAKE_DISABLE_FIND_PACKAGE_simdjson ON")
# ADR-3196: v0.9.0 refuses every file with a node that carries its own `weights` (a morphing model's starting shape): its
# node parser has the success check the wrong way round. The library is compiled from a copy of that one source with the
# check put right; the pinned checkout is not touched. A version that has neither line stops here, to be looked at.
file(READ "${fastgltf_SOURCE_DIR}/src/fastgltf.cpp" AVGEN_FASTGLTF_SOURCE)
string(REPLACE "if (weightsError != Error::None) {" "if (weightsError == Error::None) {"
    AVGEN_FASTGLTF_FIXED "${AVGEN_FASTGLTF_SOURCE}")
if(AVGEN_FASTGLTF_FIXED STREQUAL AVGEN_FASTGLTF_SOURCE)
    message(FATAL_ERROR "avgen: fastgltf's node `weights` check is not the one this build corrects; see ADR-3196")
endif()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/fastgltf-fixed/fastgltf.cpp" CONTENT "${AVGEN_FASTGLTF_FIXED}" @ONLY)
get_target_property(AVGEN_FASTGLTF_SOURCES fastgltf SOURCES)
list(TRANSFORM AVGEN_FASTGLTF_SOURCES REPLACE "^(.*/)?fastgltf\\.cpp$" "${CMAKE_BINARY_DIR}/fastgltf-fixed/fastgltf.cpp")
set_target_properties(fastgltf PROPERTIES SOURCES "${AVGEN_FASTGLTF_SOURCES}")

# ---- meshoptimizer (mesh optimisation and LOD simplification) ----------------------------------
# ADR-078. Only the library target is built: the demo and gltfpack pull in extra sources and, in
# gltfpack's case, its own dependencies, and neither is used from the engine.
CPMAddPackage(
    NAME meshoptimizer
    GITHUB_REPOSITORY zeux/meshoptimizer
    GIT_TAG v1.2
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "MESHOPT_BUILD_DEMO OFF" "MESHOPT_BUILD_GLTFPACK OFF" "MESHOPT_BUILD_SHARED_LIBS OFF"
            "MESHOPT_WERROR OFF" "MESHOPT_INSTALL OFF")

# ---- stb (image decode/encode), header-only, implementation in src/assets --------------------------
CPMAddPackage(
    NAME stb
    GITHUB_REPOSITORY nothings/stb
    GIT_TAG 2c980bb59875b0d32144a71867fbdebb2f77cd20
    DOWNLOAD_ONLY YES)
add_library(stb INTERFACE)
target_include_directories(stb SYSTEM INTERFACE "${stb_SOURCE_DIR}")
add_library(stb::stb ALIAS stb)

# ---- tinyexr (OpenEXR read/write), header-only, implementation in src/assets/exr_impl.cpp -------
# Release archive v3.2.0 (commit 6f470c9a), SHA256-pinned; the git checkout would also pull the ZFP
# submodule. We use the classic single header `tinyexr.h` with the bundled miniz for ZIP, not the
# v3 C11 library that the same release introduces.
CPMAddPackage(
    NAME tinyexr
    URL "https://github.com/syoyo/tinyexr/archive/refs/tags/v3.2.0.tar.gz"
    URL_HASH SHA256=df2bd61124a35d8138f8b0bc22418a1d4fe33622c818e0e022f5522afc0821b0
    DOWNLOAD_ONLY YES)
# Its bundled zstd (every symbol prefixed tinyexr_) reads Blender files, which are zstd-compressed (ADR-3385).
add_library(tinyexr STATIC EXCLUDE_FROM_ALL "${tinyexr_SOURCE_DIR}/deps/miniz/miniz.c"
                                            "${tinyexr_SOURCE_DIR}/deps/zstd/tinyexr_zstd.c")
target_include_directories(tinyexr SYSTEM PUBLIC "${tinyexr_SOURCE_DIR}" "${tinyexr_SOURCE_DIR}/deps/miniz")
target_compile_definitions(tinyexr PUBLIC
    TINYEXR_USE_MINIZ=1 TINYEXR_USE_STB_ZLIB=0 TINYEXR_USE_NANOZLIB=0 TINYEXR_USE_THREAD=0 TINYEXR_USE_OPENMP=0
    MINIZ_NO_ARCHIVE_APIS MINIZ_NO_STDIO)
set_target_properties(tinyexr PROPERTIES C_STANDARD 99)
if(NOT MSVC)
    target_compile_options(tinyexr PRIVATE -w) # third-party code: no engine warning flags
endif()
add_library(tinyexr::tinyexr ALIAS tinyexr)

# ---- Embree (ray/geometry intersection and BVH for the path tracer) ---------------------------
# ADR-351. Embree owns intersection and acceleration only; the integrator, materials, sampling and
# output are AV Gen's (spec section 74). Apache-2.0; it vendors sse2neon.h (MIT) for the NEON path.
#
# EMBREE_TASKING_SYSTEM=INTERNAL keeps oneTBB out of the build. The path tracer additionally
# configures the device with an explicit thread count and commits with `rtcJoinCommitScene` from
# AV Gen-owned threads, so Embree starts no pool of its own (spec section 36).
#
# The CMAKE_CXX_STANDARD dance is not optional and not cosmetic. Embree appends `-std=c++11` to
# CMAKE_CXX_FLAGS, but a globally-set CMAKE_CXX_STANDARD (CMakeLists.txt sets 23) emits its own
# `-std=` flag LATER on the same command line and wins. Embree 4.4.0 does not compile as C++23
# under Apple clang 21: twenty errors in kernels/builders/priminfo_mb.h about PrimInfoMB "not a
# direct or virtual base of embree::SetMB". Engine targets carry the standard themselves.
set(_avgen_saved_cxx_standard "${CMAKE_CXX_STANDARD}")
unset(CMAKE_CXX_STANDARD)
unset(CMAKE_CXX_STANDARD CACHE)
CPMAddPackage(
    NAME embree
    GITHUB_REPOSITORY RenderKit/embree
    GIT_TAG v4.4.0
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "EMBREE_TASKING_SYSTEM INTERNAL" "EMBREE_ISPC_SUPPORT OFF" "EMBREE_TUTORIALS OFF"
            "EMBREE_STATIC_LIB ON" "EMBREE_MAX_ISA NEON"
            "EMBREE_GEOMETRY_QUAD OFF" "EMBREE_GEOMETRY_CURVE OFF" "EMBREE_GEOMETRY_SUBDIVISION OFF"
            "EMBREE_GEOMETRY_POINT OFF" "EMBREE_GEOMETRY_GRID OFF")
set(CMAKE_CXX_STANDARD "${_avgen_saved_cxx_standard}")
unset(_avgen_saved_cxx_standard)

# ---- recastnavigation (Recast + Detour: the navmesh for authored geometry) ----------------------
# ADR-2221 (115, the owner approved v1.6.0 on 2026-11-26). Fetched by the build, pinned by version AND
# by the archive's SHA-256, never vendored. zlib licence. Only the `Recast` and `Detour` targets are
# linked; the repository's other libraries (DetourCrowd, DetourTileCache, DebugUtils) are configured by
# its CMakeLists but, being EXCLUDE_FROM_ALL and never linked, are never built. Its demo, tests and
# examples are off. C++98 code, compiled as SYSTEM so AV Gen's warning flags do not apply to it.
# 32-bit polygon refs: DT_POLYREF64 makes Detour's tile data misaligned for its 8-byte dtLink (UBSan, found
# on this branch's first run), and the composition sizes maxTiles to the tiles actually built, so a
# city of ~300 non-empty tiles still leaves 13 bits (8,192 polygons) per tile.
CPMAddPackage(
    NAME recastnavigation
    VERSION 1.6.0
    URL https://github.com/recastnavigation/recastnavigation/archive/refs/tags/v1.6.0.tar.gz
    URL_HASH SHA256=d48ca0121962fa0639502c0f56c4e3ae72f98e55d88727225444f500775c0074
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS "RECASTNAVIGATION_DEMO OFF" "RECASTNAVIGATION_TESTS OFF" "RECASTNAVIGATION_EXAMPLES OFF"
            "RECASTNAVIGATION_DT_POLYREF64 OFF"   # stated, so a build tree that cached ON is corrected
            "CMAKE_POLICY_VERSION_MINIMUM 3.5") # its cmake_minimum_required(3.1) predates CMake 4
# The nightly UBSan job instruments engine targets only (avgen_set_warnings); Recast and Detour are third-party
# code the engine now calls into on every navmesh build and query, so they are instrumented too.
if(AVGEN_ENABLE_UBSAN AND NOT AVGEN_ENABLE_ASAN AND NOT MSVC)
    foreach(_avgen_recast_target Recast Detour)
        target_compile_options(${_avgen_recast_target} PRIVATE -fsanitize=undefined -fno-omit-frame-pointer)
    endforeach()
endif()

# ---- astc-encoder (ASTC texture compression for GPU textures) --------------------------------------
# ADR-3124 (owner-approved for roadmap E2, 2026-12-20). ARM's reference ASTC encoder, Apache-2.0. Fetched by CPM from
# the release archive, pinned by version and by the archive's SHA-256, never vendored. Only the core codec library is
# compiled, from its own source list, with this target rather than its CMakeLists: that one builds a macOS universal
# binary (x86_64 SSE/AVX2 slices beside arm64) by default, and the command-line tool with its bundled image libraries.
# One ISA is chosen here and nothing is detected at run time: NEON on arm64 (every Apple silicon Mac has it), the
# portable scalar path anywhere else. Third-party code: no engine warning flags.
CPMAddPackage(
    NAME astcenc
    VERSION 5.7.1
    URL https://github.com/ARM-software/astc-encoder/archive/refs/tags/5.7.1.tar.gz
    URL_HASH SHA256=37ff3928c4c156fb3ac0d1adb5df144ff9c5cdbc8a8e1ffeb20229cc7f35c767
    DOWNLOAD_ONLY YES)
set(_avgen_astcenc_sources "")
foreach(_f averages_and_directions block_sizes color_quantize color_unquantize compress_symbolic compute_variance
           decompress_symbolic diagnostic_trace entry find_best_partitioning ideal_endpoints_and_weights image
           integer_sequence mathlib mathlib_softfloat partition_tables percentile_tables pick_best_endpoint_format
           quantization symbolic_physical weight_align weight_quant_xfer_tables)
    list(APPEND _avgen_astcenc_sources "${astcenc_SOURCE_DIR}/Source/astcenc_${_f}.cpp")
endforeach()
add_library(astcenc STATIC EXCLUDE_FROM_ALL ${_avgen_astcenc_sources})
unset(_avgen_astcenc_sources)
target_include_directories(astcenc SYSTEM PUBLIC "${astcenc_SOURCE_DIR}/Source")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" OR CMAKE_OSX_ARCHITECTURES MATCHES "^arm64$")
    target_compile_definitions(astcenc PRIVATE ASTCENC_NEON=1 ASTCENC_SVE=0 ASTCENC_SSE=0 ASTCENC_AVX=0
                                               ASTCENC_POPCNT=0 ASTCENC_F16C=0)
else()
    target_compile_definitions(astcenc PRIVATE ASTCENC_NEON=0 ASTCENC_SVE=0 ASTCENC_SSE=0 ASTCENC_AVX=0
                                               ASTCENC_POPCNT=0 ASTCENC_F16C=0)
endif()
if(NOT MSVC)
    target_compile_options(astcenc PRIVATE -w)
endif()
add_library(astcenc::astcenc ALIAS astcenc)

# ---- OpenImageDenoise (path-tracer denoise) ----------------------------------------------------
# ADR-353. Prebuilt macOS arm64 archive, SHA256-pinned, exactly as Dawn is -- and for a sharper
# reason than Dawn's. OIDN's CPU device cannot be built from source without TWO things this project
# does not have and should not acquire for one feature:
#
#   * oneTBB, which `devices/cpu/CMakeLists.txt` marks REQUIRED with no alternative tasking backend;
#   * ISPC >= 1.21, a *binary compiler toolchain* (not a library) that OIDN's CMake refuses to
#     proceed without. Nothing else in this project needs a third-party compiler to build.
#
# The prebuilt archive carries both -- it ships its own `libtbb` -- and also carries the trained
# weights, which are the 49 MB in `libOpenImageDenoise_core`. On Apple silicon OIDN runs its network
# through BNNS (Accelerate), so no oneDNN is involved.
#
# AUTO by default (ADR-2490): ON when this machine already holds the prebuilt archive's contents -- in the CPM source
# cache (`<cache>/oidn_prebuilt/<dir>/`) or at a CPM_oidn_prebuilt_SOURCE the configure names -- and OFF otherwise. So a
# development build on a machine that has fetched it denoises with no flag, and AUTO never downloads: a 51 MB fetch for
# a feature the renderer works without still needs an explicit ON. A package build (AVGEN_DEV_SOURCE_PATHS=OFF) resolves
# AUTO to OFF: a package cannot carry the dylibs yet (cmake/Install.cmake). OFF and ON are as before. `AVGEN_PATHTRACE_DENOISE`
# gates the code as well as the fetch, and the tracer reports denoising as unavailable rather than failing (spec
# section 54).
set(AVGEN_PATHTRACE_DENOISE AUTO CACHE STRING "Open Image Denoise for the path tracer: AUTO (use a prebuilt already on this machine), ON (fetch it if missing), OFF")
set_property(CACHE AVGEN_PATHTRACE_DENOISE PROPERTY STRINGS AUTO ON OFF)
# A build directory configured before ADR-2490 holds the old BOOL option's OFF, which was only ever the default (an ON
# was asked for and is kept): it becomes AUTO once, so an existing build gains the denoiser at its next configure.
get_property(_avgen_denoise_type CACHE AVGEN_PATHTRACE_DENOISE PROPERTY TYPE)
if(_avgen_denoise_type STREQUAL "BOOL")
    if(AVGEN_PATHTRACE_DENOISE)
        set(AVGEN_PATHTRACE_DENOISE ON CACHE STRING "" FORCE)
    else()
        set(AVGEN_PATHTRACE_DENOISE AUTO CACHE STRING "" FORCE)
    endif()
    set_property(CACHE AVGEN_PATHTRACE_DENOISE PROPERTY TYPE STRING)
endif()
string(TOUPPER "${AVGEN_PATHTRACE_DENOISE}" _avgen_denoise)
if(NOT _avgen_denoise MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "avgen: AVGEN_PATHTRACE_DENOISE is '${AVGEN_PATHTRACE_DENOISE}'; expected AUTO, ON or OFF")
endif()
# Both AUTO and ON look for the pinned 2.3.3 on this machine first (by its own version header; a different version in the
# cache is not ours to link) and hand it to CPM as CPM_oidn_prebuilt_SOURCE, so neither downloads what is already here.
set(_avgen_oidn_local "")
if(_avgen_denoise MATCHES "^(AUTO|ON)$" AND APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    set(_avgen_oidn_candidates "")
    if(CPM_oidn_prebuilt_SOURCE)
        list(APPEND _avgen_oidn_candidates "${CPM_oidn_prebuilt_SOURCE}")
    endif()
    file(GLOB _avgen_oidn_cached LIST_DIRECTORIES true "${CPM_SOURCE_CACHE}/oidn_prebuilt/*")
    list(APPEND _avgen_oidn_candidates ${_avgen_oidn_cached})
    foreach(_dir IN LISTS _avgen_oidn_candidates)
        set(_config "${_dir}/include/OpenImageDenoise/config.h")
        if(EXISTS "${_config}" AND EXISTS "${_dir}/lib/libOpenImageDenoise.dylib")
            file(STRINGS "${_config}" _version REGEX "#define OIDN_VERSION_STRING \"2\\.3\\.3\"")
            if(_version)
                set(_avgen_oidn_local "${_dir}")
                break()
            endif()
        endif()
    endforeach()
endif()
if(_avgen_oidn_local)
    set(CPM_oidn_prebuilt_SOURCE "${_avgen_oidn_local}")
endif()
if(_avgen_denoise STREQUAL "AUTO")
    if(_avgen_oidn_local AND AVGEN_DEV_SOURCE_PATHS)
        set(_avgen_denoise ON)
        message(STATUS "avgen: AVGEN_PATHTRACE_DENOISE=AUTO found Open Image Denoise 2.3.3 at ${_avgen_oidn_local}")
    else()
        set(_avgen_denoise OFF)
        message(STATUS "avgen: AVGEN_PATHTRACE_DENOISE=AUTO: no prebuilt Open Image Denoise 2.3.3 on this machine (or a "
                       "package build); denoising is off. -DAVGEN_PATHTRACE_DENOISE=ON fetches it (51 MB)")
    endif()
endif()
if(_avgen_denoise)
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        CPMAddPackage(
            NAME oidn_prebuilt
            URL "https://github.com/RenderKit/oidn/releases/download/v2.3.3/oidn-2.3.3.arm64.macos.tar.gz"
            URL_HASH SHA256=b3c005ed437547fca5460ae43c8631ff46bc4ec4f9d5f219940ef941601a9d81
            DOWNLOAD_ONLY YES)
        add_library(oidn INTERFACE)
        target_include_directories(oidn SYSTEM INTERFACE "${oidn_prebuilt_SOURCE_DIR}/include")
        target_link_libraries(oidn INTERFACE
            "${oidn_prebuilt_SOURCE_DIR}/lib/libOpenImageDenoise.dylib")
        # The dylibs resolve each other by @rpath at load time, so the directory has to be on it.
        target_link_options(oidn INTERFACE "-Wl,-rpath,${oidn_prebuilt_SOURCE_DIR}/lib")
        add_library(oidn::oidn ALIAS oidn)
        set(AVGEN_HAVE_OIDN ON)
        message(STATUS "avgen: Open Image Denoise 2.3.3 (prebuilt arm64)")
    else()
        message(WARNING "avgen: AVGEN_PATHTRACE_DENOISE is ON but no prebuilt OIDN exists for this "
                        "platform; denoising will report itself unavailable")
    endif()
endif()

# ---- Catch2 (tests) ---------------------------------------------------------------------------
if(AVGEN_BUILD_TESTS)
    CPMAddPackage(
        NAME Catch2
        GITHUB_REPOSITORY catchorg/Catch2
        GIT_TAG v3.16.0
        SYSTEM YES EXCLUDE_FROM_ALL YES
        OPTIONS "CATCH_INSTALL_DOCS OFF" "CATCH_INSTALL_EXTRAS ON")
    list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
endif()

# ---- SDL3 (windowing, input, dialogs) ---------------------------------------------------------
CPMAddPackage(
    NAME SDL3
    GITHUB_REPOSITORY libsdl-org/SDL
    GIT_TAG release-3.4.16
    SYSTEM YES EXCLUDE_FROM_ALL YES
    OPTIONS
        "SDL_SHARED OFF" "SDL_STATIC ON" "SDL_TEST_LIBRARY OFF" "SDL_TESTS OFF" "SDL_EXAMPLES OFF"
        "SDL_INSTALL OFF" "SDL_AUDIO OFF" "SDL_GPU OFF" "SDL_RENDER OFF" "SDL_CAMERA OFF"
        "SDL_SENSOR OFF" "SDL_HAPTIC OFF")

# ---- Dawn (WebGPU implementation) -------------------------------------------------------------
# Pinned nightly release v20260907.201642 (commit c4e47b5e). Prebuilt archive: macOS arm64 Release,
# minos 26.0. Anything else builds from source.
set(AVGEN_DAWN_COMMIT "c4e47b5eddc06f271cb07c3108cfccb1bb4704ec")
set(AVGEN_DAWN_RELEASE "v20260907.201642")
if(NOT AVGEN_DAWN_FROM_SOURCE AND APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    CPMAddPackage(
        NAME dawn_prebuilt
        URL "https://github.com/google/dawn/releases/download/${AVGEN_DAWN_RELEASE}/Dawn-${AVGEN_DAWN_COMMIT}-macos-latest-Release.tar.gz"
        URL_HASH SHA256=1902997cc8589290f3a4b896e700172a36eb80c24f700702564709938a12a28d
        DOWNLOAD_ONLY YES)
    find_package(Dawn REQUIRED CONFIG PATHS "${dawn_prebuilt_SOURCE_DIR}/lib/cmake/Dawn" NO_DEFAULT_PATH)
    set(AVGEN_DAWN_KIND "prebuilt")
else()
    # From-source path (Intel, older macOS, Windows, Linux, Debug Dawn, Tint SPIR-V reader).
    # Documented in docs/build.md; requires Python 3 for DAWN_FETCH_DEPENDENCIES.
    CPMAddPackage(
        NAME dawn
        GITHUB_REPOSITORY google/dawn
        GIT_TAG ${AVGEN_DAWN_COMMIT}
        SYSTEM YES EXCLUDE_FROM_ALL YES
        OPTIONS
            "DAWN_FETCH_DEPENDENCIES ON" "DAWN_ENABLE_INSTALL OFF" "DAWN_BUILD_SAMPLES OFF"
            "DAWN_BUILD_MONOLITHIC_LIBRARY STATIC" "TINT_BUILD_TESTS OFF" "TINT_BUILD_CMD_TOOLS OFF"
            "TINT_BUILD_SPV_READER ON" "DAWN_USE_GLFW OFF" "DAWN_BUILD_TESTS OFF")
    set(AVGEN_DAWN_KIND "source")
endif()
message(STATUS "avgen: Dawn ${AVGEN_DAWN_RELEASE} (${AVGEN_DAWN_KIND})")

# ---- Dear ImGui (docking) + ImPlot ------------------------------------------------------------
CPMAddPackage(
    NAME imgui
    GITHUB_REPOSITORY ocornut/imgui
    GIT_TAG v1.92.9b-docking
    DOWNLOAD_ONLY YES)
CPMAddPackage(
    NAME implot
    GITHUB_REPOSITORY epezent/implot
    GIT_TAG v1.0
    DOWNLOAD_ONLY YES)

add_library(imgui STATIC EXCLUDE_FROM_ALL
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/imgui_demo.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_wgpu.cpp"
    "${implot_SOURCE_DIR}/implot.cpp"
    "${implot_SOURCE_DIR}/implot_items.cpp"
    # ADR-2690: Dear ImGui's test-engine hook points, forwarded to the Studio E2E suite's item registry. Off at run time
    # (GImGui->TestEngineHookItems) unless `avgen --e2e` turns it on.
    "${CMAKE_SOURCE_DIR}/src/imgui_hooks/e2e_hooks.cpp")
target_include_directories(imgui SYSTEM PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends" "${implot_SOURCE_DIR}")
# ImPlot v1.0 still uses ImDrawList overloads that IMGUI_DISABLE_OBSOLETE_FUNCTIONS deletes.
target_compile_definitions(imgui PUBLIC IMGUI_IMPL_WEBGPU_BACKEND_DAWN IMGUI_ENABLE_TEST_ENGINE)
target_link_libraries(imgui PUBLIC SDL3::SDL3-static dawn::webgpu_dawn)
target_compile_features(imgui PUBLIC cxx_std_20)
if(APPLE)
    # The WebGPU backend's multi-viewport surface helper includes Cocoa headers.
    set_source_files_properties("${imgui_SOURCE_DIR}/backends/imgui_impl_wgpu.cpp" PROPERTIES LANGUAGE OBJCXX)
endif()
add_library(imgui::imgui ALIAS imgui)

# ---- Syphon-Framework (macOS frame sharing), compiled from source as a static library -----------
# Pinned to the 2025-10-06 master commit (the last tagged release, "5", is from 2019 and predates
# the Metal server). Only the Metal server/client, messaging and directory sources are compiled;
# the OpenGL server/client and their CGL helpers are left out so the deprecated OpenGL framework
# is never linked. The renderer loads its shaders from the framework bundle, which a static
# library does not have: the patch adds a compile-from-source fallback (see cmake/patches/).
if(APPLE)
    CPMAddPackage(
        NAME syphon
        GITHUB_REPOSITORY Syphon/Syphon-Framework
        GIT_TAG 71351d4b484cd2d1917867f7846a5cdca724552d
        DOWNLOAD_ONLY YES
        PATCHES "${CMAKE_CURRENT_LIST_DIR}/patches/syphon-metal-library-from-source.patch")
    # CPM's source-cache key includes the patch path but not its content: check it was applied.
    file(STRINGS "${syphon_SOURCE_DIR}/SyphonServerRendererMetal.m" AVGEN_SYPHON_PATCHED
        REGEX "newLibraryWithSource")
    if(NOT AVGEN_SYPHON_PATCHED)
        message(FATAL_ERROR "avgen: Syphon sources in ${syphon_SOURCE_DIR} are unpatched; delete that "
                            "directory and re-run CMake so the patch in cmake/patches is applied")
    endif()
    # The sources import their own headers as <Syphon/...>: mirror them into a Syphon/ directory.
    set(AVGEN_SYPHON_INCLUDE "${CMAKE_BINARY_DIR}/syphon-include")
    file(GLOB AVGEN_SYPHON_HEADERS "${syphon_SOURCE_DIR}/*.h")
    file(MAKE_DIRECTORY "${AVGEN_SYPHON_INCLUDE}/Syphon")
    file(COPY ${AVGEN_SYPHON_HEADERS} DESTINATION "${AVGEN_SYPHON_INCLUDE}/Syphon")
    add_library(syphon STATIC EXCLUDE_FROM_ALL
        "${syphon_SOURCE_DIR}/SyphonCFMessageReceiver.m"
        "${syphon_SOURCE_DIR}/SyphonCFMessageSender.m"
        "${syphon_SOURCE_DIR}/SyphonClientBase.m"
        "${syphon_SOURCE_DIR}/SyphonClientConnectionManager.m"
        "${syphon_SOURCE_DIR}/SyphonDispatch.c"
        "${syphon_SOURCE_DIR}/SyphonMessageQueue.m"
        "${syphon_SOURCE_DIR}/SyphonMessageReceiver.m"
        "${syphon_SOURCE_DIR}/SyphonMessageSender.m"
        "${syphon_SOURCE_DIR}/SyphonMessaging.m"
        "${syphon_SOURCE_DIR}/SyphonMetalClient.m"
        "${syphon_SOURCE_DIR}/SyphonMetalServer.m"
        "${syphon_SOURCE_DIR}/SyphonPrivate.m"
        "${syphon_SOURCE_DIR}/SyphonServerBase.m"
        "${syphon_SOURCE_DIR}/SyphonServerConnectionManager.m"
        "${syphon_SOURCE_DIR}/SyphonServerDirectory.m"
        "${syphon_SOURCE_DIR}/SyphonServerRendererMetal.m")
    target_include_directories(syphon SYSTEM PUBLIC "${AVGEN_SYPHON_INCLUDE}" "${syphon_SOURCE_DIR}")
    # The Xcode project compiles everything with ARC and the Syphon_Prefix.pch prefix header
    # (Cocoa import + SYPHONLOG). Third-party code: its warnings are not ours to fix.
    target_compile_options(syphon PRIVATE -w "-include${syphon_SOURCE_DIR}/Syphon_Prefix.pch"
        $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)
    target_link_libraries(syphon PUBLIC
        "-framework Metal" "-framework IOSurface" "-framework CoreVideo" "-framework Cocoa"
        "-framework Foundation")
    add_library(syphon::syphon ALIAS syphon)
endif()
