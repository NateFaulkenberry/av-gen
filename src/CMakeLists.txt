# ---- avgen_core: GPU-free engine logic (core, audio, analysis, signals, params, scene, entity, assets)
#
# `labs/` is the Engineering Lab Suite's registry, case format, overlay profiles and visibility
# vocabulary (ADR-260). It is here, inside the glob, for the reason the test tree is globbed: a lab
# agent adds a file and does not touch this list, which is what keeps twelve parallel agents off one
# shared line. Everything in it is names, paths and plain data -- no device, no renderer -- so the
# CPU suite can check it.
file(GLOB_RECURSE AVGEN_CORE_SOURCES CONFIGURE_DEPENDS
    core/*.cpp labs/*.cpp nav/*.cpp crowd/*.cpp audio/*.cpp analysis/*.cpp signals/*.cpp params/*.cpp scene/*.cpp spatial/*.cpp world/*.cpp graph/*.cpp shaders/*.cpp assets/*.cpp ai/*.cpp entity/*.cpp stage/*.cpp search/*.cpp organism/*.cpp directing/*.cpp api/*.cpp footage/*.cpp
    control/*.cpp comp/*.cpp contact/*.cpp seq/*.cpp song/*.cpp help/*.cpp pathtrace/*.cpp sonic/*.cpp music/*.cpp take/*.cpp)
# The cinematic shot vocabulary (ADR-062) is pure geometry and JSON, and the sequencer (ADR-089)
# holds an app::Shot by value in every shot it bakes. It lives in app/ for history's sake; it
# belongs to the library, or seq/ could not be tested without linking the editor.
list(APPEND AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/cinematic.cpp")
# Song Mode (ADR-249) is the same shape and here for the same reason: the plan is a value and
# the director is a pure function from (plan, heroes, cameras) to shots. Neither touches the
# engine, and keeping them in the library is what lets the tests direct a song without a device.
list(APPEND AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/song_plan.cpp"
                               "${CMAKE_CURRENT_SOURCE_DIR}/app/song_director.cpp")
# ADR-3411: which file a project folder's project is, and its name. The tools and the interface ask too.
list(APPEND AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/project_package.cpp"
                               "${CMAKE_CURRENT_SOURCE_DIR}/app/project_export.cpp" # ADR-3413
                               "${CMAKE_CURRENT_SOURCE_DIR}/app/project_arrival.cpp") # ADR-3500
list(APPEND AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/message_text.cpp") # ADR-3480: ai/context.cpp asks it
if(APPLE)
    # Native video export (AVFoundation) is Objective-C++; the portable stub is for other platforms.
    file(GLOB_RECURSE AVGEN_CORE_OBJCXX_SOURCES CONFIGURE_DEPENDS assets/*.mm comp/*.mm music/providers/*.mm footage/*.mm)
    list(APPEND AVGEN_CORE_SOURCES ${AVGEN_CORE_OBJCXX_SOURCES})
    list(REMOVE_ITEM AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/assets/video_writer_native_stub.cpp"
                                        "${CMAKE_CURRENT_SOURCE_DIR}/assets/video_reader_native_stub.cpp"
                                        "${CMAKE_CURRENT_SOURCE_DIR}/footage/footage_stub.cpp")
    # Fonts: CoreText on macOS (ADR-083); the stub is for platforms with no type engine.
    list(REMOVE_ITEM AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/comp/font_stub.cpp")
    # MIDI: CoreMIDI on macOS; the stub is for other platforms.
    list(REMOVE_ITEM AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/control/midi_stub.cpp")
else()
    list(REMOVE_ITEM AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/control/midi_coremidi.cpp")
    list(REMOVE_ITEM AVGEN_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/comp/font_coretext.mm")
endif()
# The engine revision, regenerated on every build so a benchmark record's conditions cannot be
# stale (ADR-113). Script mode rather than configure time: a revision captured at configure time is
# whatever it was the last time somebody ran cmake, which is exactly the kind of number that makes
# two measurements look comparable when they are not.
set(AVGEN_BUILD_INFO_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_target(avgen_build_info ALL
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DTEMPLATE=${CMAKE_SOURCE_DIR}/cmake/build_info.hpp.in
        -DOUT=${AVGEN_BUILD_INFO_DIR}/avgen_build_info.hpp
        -DAVGEN_BUILD_TYPE=$<CONFIG>
        -P ${CMAKE_SOURCE_DIR}/cmake/GitRevision.cmake
    BYPRODUCTS "${AVGEN_BUILD_INFO_DIR}/avgen_build_info.hpp"
    COMMENT "Recording the engine revision for benchmark records"
    VERBATIM)

# ADR-3283: the Python the character tools run in Blender, compiled into the binary.
set(AVGEN_CHARACTER_PY "${AVGEN_BUILD_INFO_DIR}/character_modules.cpp")
file(GLOB AVGEN_CHARACTER_PY_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ai/character_motion/*.py")
add_custom_command(
    OUTPUT "${AVGEN_CHARACTER_PY}"
    COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/ai/character_motion -DOUT=${AVGEN_CHARACTER_PY}
            -P "${CMAKE_SOURCE_DIR}/cmake/EmbedPython.cmake"
    DEPENDS "${CMAKE_SOURCE_DIR}/cmake/EmbedPython.cmake" ${AVGEN_CHARACTER_PY_SOURCES}
    COMMENT "Embedding the character tools' Python"
    VERBATIM)
list(APPEND AVGEN_CORE_SOURCES "${AVGEN_CHARACTER_PY}")
# ADR-3296: the scripts that read a filmed take, the same files the command line uses.
set(AVGEN_FILM_PY "${AVGEN_BUILD_INFO_DIR}/film_scripts.cpp")
add_custom_command(
    OUTPUT "${AVGEN_FILM_PY}"
    COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_SOURCE_DIR}/tools/film_motion -DOUT=${AVGEN_FILM_PY}
            -P "${CMAKE_SOURCE_DIR}/cmake/EmbedFilmScripts.cmake"
    DEPENDS "${CMAKE_SOURCE_DIR}/cmake/EmbedFilmScripts.cmake" "${CMAKE_SOURCE_DIR}/tools/film_motion/read_take.py"
            "${CMAKE_SOURCE_DIR}/tools/film_motion/to_bvh.py" "${CMAKE_SOURCE_DIR}/tools/film_motion/install.sh"
            "${CMAKE_SOURCE_DIR}/tools/film_motion/licences.txt" "${CMAKE_SOURCE_DIR}/tools/film_motion/packages.txt"
    COMMENT "Embedding the scripts that read a filmed take"
    VERBATIM)
list(APPEND AVGEN_CORE_SOURCES "${AVGEN_FILM_PY}")

add_library(avgen_core STATIC ${AVGEN_CORE_SOURCES})
# ADR-2150: the engine's one version identity (src/api/version.cpp) reads the revision, so the library
# that holds it sees the generated header too. Only src/core/build_info.cpp includes it (ADR-3415).
add_dependencies(avgen_core avgen_build_info)
target_include_directories(avgen_core PRIVATE "${AVGEN_BUILD_INFO_DIR}")
target_include_directories(avgen_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(avgen_core
    PUBLIC fmt::fmt spdlog::spdlog glm::glm nlohmann_json::nlohmann_json Threads::Threads
    PRIVATE miniaudio::miniaudio kissfft::kissfft ebur128::ebur128 fastgltf::fastgltf stb::stb tinyexr::tinyexr meshoptimizer embree Recast Detour
            astcenc::astcenc)
if(NOT MSVC)
    # The tinyexr implementation is third-party code compiled inside avgen_core: no warnings for it.
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/assets/exr_impl.cpp" PROPERTIES COMPILE_OPTIONS "-w")
endif()
if(APPLE)
    set_source_files_properties(${AVGEN_CORE_OBJCXX_SOURCES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    # CoreFoundation is listed explicitly rather than relied on through Foundation (U-20 removed the
    # Keychain store and with it the Security framework: Claude Code keeps its own credential).
    target_link_libraries(avgen_core PUBLIC
        "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo" "-framework Foundation"
        # The clip player's decoder (assets/video_reader_apple.mm decodes its own samples).
        "-framework VideoToolbox"
        "-framework CoreMIDI" "-framework CoreText" "-framework CoreGraphics"
        "-framework CoreFoundation"
        # The Core Audio capture backend (ADR-1522: audio/capture_coreaudio.cpp). miniaudio loads these at run time;
        # the AUHAL backend calls them directly.
        "-framework CoreAudio" "-framework AudioToolbox"
        # ADR-3200 package K: the optional Beat This! provider runs its model on Core ML.
        "-framework CoreML"
        # ADR-3296: finding the person in a filmed take, and the sheet of its pictures.
        "-framework Vision" "-framework ImageIO")
    # ADR-3088: attached archives are unpacked with the system's libarchive (/usr/lib/libarchive.2.dylib, its .tbd in
    # the SDK; no header ships, so assets/archive_extract.cpp declares the calls it makes). Nothing is downloaded.
    target_link_libraries(avgen_core PRIVATE archive)
    # ADR-3102: reference.fetch_image goes through the system's libcurl (/usr/lib/libcurl.4.dylib, its header and .tbd
    # in the SDK). Nothing is downloaded or bundled.
    target_link_libraries(avgen_core PRIVATE curl)
    target_compile_definitions(avgen_core PRIVATE AVGEN_HAVE_CURL=1)
else()
    find_library(AVGEN_LIBARCHIVE archive)
    if(AVGEN_LIBARCHIVE)
        target_link_libraries(avgen_core PRIVATE "${AVGEN_LIBARCHIVE}")
    endif()
    # Elsewhere a system libcurl when there is one; without it reference.fetch_image answers that this build cannot fetch.
    find_package(CURL QUIET)
    if(CURL_FOUND)
        target_link_libraries(avgen_core PRIVATE CURL::libcurl)
        target_compile_definitions(avgen_core PRIVATE AVGEN_HAVE_CURL=1)
    else()
        target_compile_definitions(avgen_core PRIVATE AVGEN_HAVE_CURL=0)
    endif()
endif()
target_compile_definitions(avgen_core PUBLIC GLM_FORCE_DEPTH_ZERO_TO_ONE GLM_FORCE_RADIANS GLM_ENABLE_EXPERIMENTAL)
if(AVGEN_HAVE_OIDN)
    target_link_libraries(avgen_core PRIVATE oidn::oidn)
    target_compile_definitions(avgen_core PRIVATE AVGEN_HAVE_OIDN=1)
endif()
avgen_set_warnings(avgen_core)
if(AVGEN_DEV_SOURCE_PATHS) # ADR-2160: a package build bakes no source path in
    target_compile_definitions(avgen_core PUBLIC AVGEN_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()
if(AVGEN_ALLOC_COUNTERS)
    target_compile_definitions(avgen_core PUBLIC AVGEN_ALLOC_COUNTERS)
endif()

# ---- avgen_gpu: WebGPU facade and scene renderer (needs Dawn) ---------------------------------
file(GLOB_RECURSE AVGEN_GPU_SOURCES CONFIGURE_DEPENDS gpu/*.cpp rendering/*.cpp share/*.cpp)
if(APPLE)
    # Texture sharing (milestone 1.2): Syphon is Objective-C++; the stub is for other platforms.
    file(GLOB_RECURSE AVGEN_GPU_OBJCXX_SOURCES CONFIGURE_DEPENDS share/*.mm)
    list(APPEND AVGEN_GPU_SOURCES ${AVGEN_GPU_OBJCXX_SOURCES})
    list(REMOVE_ITEM AVGEN_GPU_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/share/syphon_share_stub.cpp")
endif()
if(AVGEN_GPU_SOURCES)
    add_library(avgen_gpu STATIC ${AVGEN_GPU_SOURCES})
    target_link_libraries(avgen_gpu PUBLIC avgen_core dawn::webgpu_dawn)
    # ADR-1091: subclasses dawn::native::MemoryDump, and the prebuilt Dawn has no RTTI, so its typeinfo does not exist.
    # ADR-3361: that file holds the subclass alone, so it emits no std typeinfo; avgen_check_std_typeinfo proves it.
    set_source_files_properties(gpu/dawn_memory_dump.cpp PROPERTIES COMPILE_OPTIONS "-fno-rtti")
    if(APPLE)
        set_source_files_properties(${AVGEN_GPU_OBJCXX_SOURCES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(avgen_gpu PRIVATE syphon::syphon
            "-framework Metal" "-framework IOSurface" "-framework CoreVideo" "-framework Foundation")
    endif()
    if(AVGEN_DEV_SOURCE_PATHS) # ADR-2160
        target_compile_definitions(avgen_gpu PUBLIC AVGEN_SHADER_SOURCE_DIR="${AVGEN_SHADER_SOURCE_DIR}")
    endif()
    # ADR-1811: the persistent pipeline cache's directory is keyed by the Dawn commit it was filled by.
    target_compile_definitions(avgen_gpu PRIVATE AVGEN_DAWN_COMMIT="${AVGEN_DAWN_COMMIT}")
    avgen_set_warnings(avgen_gpu)
endif()

# ---- avgen_platform: SDL3 window + Dear ImGui layer -------------------------------------------
file(GLOB_RECURSE AVGEN_PLATFORM_SOURCES CONFIGURE_DEPENDS platform/*.cpp platform/*.mm ui/*.cpp)
# ADR-2291: the interface fonts (src/ui/kit/fonts, each beside its licence) compiled into the binary.
set(AVGEN_FONT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ui/kit/fonts")
set(AVGEN_FONTS_CPP "${AVGEN_BUILD_INFO_DIR}/ui_font_data.cpp")
add_custom_command(
    OUTPUT "${AVGEN_FONTS_CPP}"
    COMMAND ${CMAKE_COMMAND} -DDIR=${AVGEN_FONT_DIR} -DOUT=${AVGEN_FONTS_CPP} -P "${CMAKE_SOURCE_DIR}/cmake/EmbedFonts.cmake"
    DEPENDS "${CMAKE_SOURCE_DIR}/cmake/EmbedFonts.cmake" "${AVGEN_FONT_DIR}/Inter-Regular.ttf"
            "${AVGEN_FONT_DIR}/Inter-SemiBold.ttf" "${AVGEN_FONT_DIR}/JetBrainsMono-Regular.ttf"
            "${AVGEN_FONT_DIR}/Lucide.ttf"
    COMMENT "Embedding the interface fonts"
    VERBATIM)
list(APPEND AVGEN_PLATFORM_SOURCES "${AVGEN_FONTS_CPP}")
if(AVGEN_PLATFORM_SOURCES AND TARGET avgen_gpu)
    add_library(avgen_platform STATIC ${AVGEN_PLATFORM_SOURCES})
    target_link_libraries(avgen_platform PUBLIC avgen_gpu SDL3::SDL3-static imgui::imgui)
    avgen_set_warnings(avgen_platform)
    if(APPLE)
        set_source_files_properties(platform/power.mm platform/present_times.mm platform/trash.mm
                                    platform/launch_arguments.mm platform/pasteboard.mm
                                    platform/microphone.mm platform/system_quit.mm
                                    platform/splash.mm platform/opening_layer.mm
                                    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(avgen_platform PUBLIC "-framework IOKit" "-framework Foundation"
                              "-framework Metal" "-framework QuartzCore"
                              "-framework AppKit" "-framework ImageIO" "-framework CoreGraphics" "-framework AVFoundation")
    endif()
endif()

# ---- avgen: the application -------------------------------------------------------------------
file(GLOB_RECURSE AVGEN_APP_SOURCES CONFIGURE_DEPENDS app/*.cpp)
# cinematic.cpp is compiled into avgen_core (above); leaving it here too would define it twice.
list(REMOVE_ITEM AVGEN_APP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/cinematic.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/song_plan.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/song_director.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/project_package.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/project_export.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/project_arrival.cpp"
                                   "${CMAKE_CURRENT_SOURCE_DIR}/app/message_text.cpp")

if(AVGEN_PACKAGE_APP) # ADR-3417: only the ready-built app can put a new version in its place
    list(REMOVE_ITEM AVGEN_APP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/updates/no_installer.cpp")
    list(APPEND AVGEN_APP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/app/updates/sparkle_installer.mm")
endif()

add_executable(avgen ${AVGEN_APP_SOURCES})
include(StdTypeinfoCheck)
avgen_check_std_typeinfo(avgen)
add_dependencies(avgen avgen_build_info)
if(APPLE)
    # ADR-1560: an identifier of its own, so Metal keeps avgen's compiled shaders in their own cache
    # ($DARWIN_USER_CACHE_DIR/com.avgen.avgen/com.apple.metal) rather than in the one every unbundled tool on the
    # machine shares -- the test binaries fill that one with gigabytes of shader variants.
    # ADR-2109: that cache is shared by every worktree's avgen and macOS holds it near 1.1 GB, evicting the least
    # recently used shaders; a worktree can take a cache of its own with -DAVGEN_BUNDLE_ID=com.avgen.avgen.<name>.
    set(AVGEN_BUNDLE_ID "com.avgen.avgen" CACHE STRING "avgen's bundle identifier: names its Metal shader cache (ADR-1560/2109)")
    # MAJOR.MINOR.0 in the binary, so that a commit does not make a new plist; the app package writes the whole number
    # into the bundle's own copy (tools/package_app.sh, ADR-3415).
    file(STRINGS "${CMAKE_SOURCE_DIR}/src/api/engine_version.hpp" _avgen_version_line REGEX "kEngineMajorMinor =")
    string(REGEX MATCH "[0-9]+\\.[0-9]+" AVGEN_APP_VERSION "${_avgen_version_line}")
    string(APPEND AVGEN_APP_VERSION ".0")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/api/engine_version.hpp")
    set(AVGEN_BUILD_INFO_DIR_FOR_INSTALL "${AVGEN_BUILD_INFO_DIR}" CACHE INTERNAL "where avgen-Info.plist is written")
    configure_file("${CMAKE_SOURCE_DIR}/cmake/avgen-Info.plist" "${AVGEN_BUILD_INFO_DIR}/avgen-Info.plist" @ONLY)
    target_link_options(avgen PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${AVGEN_BUILD_INFO_DIR}/avgen-Info.plist")
    set_property(TARGET avgen APPEND PROPERTY LINK_DEPENDS "${AVGEN_BUILD_INFO_DIR}/avgen-Info.plist")
endif()
target_link_libraries(avgen PRIVATE avgen_core)
if(TARGET avgen_platform)
    target_link_libraries(avgen PRIVATE avgen_platform)
endif()
avgen_set_warnings(avgen)
if(AVGEN_PACKAGE_APP)
    # The macOS SDK's and Sparkle's own headers are not held to our warnings.
    set_source_files_properties(app/updates/sparkle_installer.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc;-Wno-unused-parameter;-iframework;${AVGEN_SPARKLE_DIR}")
    target_link_options(avgen PRIVATE "-F${AVGEN_SPARKLE_DIR}")
    target_link_libraries(avgen PRIVATE "-framework Sparkle" "-framework Security" "-framework AppKit")
    set_target_properties(avgen PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "@executable_path/../Frameworks")
endif()

# ADR-3100 (follow-up to ADR-3089): an opt-in stable signing identity. Empty (the default) adds no step at all, so the
# linker's ad-hoc signature stays exactly as it is. Set, avgen is re-signed after every link with that identity and the
# fixed identifier com.avgen.avgen, so its designated requirement is "identifier + certificate" instead of a cdhash and
# macOS privacy grants survive a rebuild. The identity is a certificate name or a SHA-1 hash; never put one in the repo.
set(AVGEN_CODESIGN_IDENTITY "$ENV{AVGEN_CODESIGN_IDENTITY}" CACHE STRING
    "macOS: sign avgen with this code-signing identity after each build (empty = leave the linker's ad-hoc signature)")
set(AVGEN_CODESIGN_KEYCHAIN "" CACHE FILEPATH
    "macOS: keychain file that holds AVGEN_CODESIGN_IDENTITY (empty = the default search list)")
if(APPLE AND AVGEN_CODESIGN_IDENTITY)
    set(_avgen_sign_cmd codesign --force --sign "${AVGEN_CODESIGN_IDENTITY}" --identifier "${AVGEN_BUNDLE_ID}"
        --options runtime --timestamp=none)
    if(AVGEN_CODESIGN_KEYCHAIN)
        list(APPEND _avgen_sign_cmd --keychain "${AVGEN_CODESIGN_KEYCHAIN}")
    endif()
    add_custom_command(TARGET avgen POST_BUILD
        COMMAND ${_avgen_sign_cmd} "$<TARGET_FILE:avgen>"
        COMMENT "Signing avgen as ${AVGEN_BUNDLE_ID}" VERBATIM)
endif()

# ADR-3200 package K: the optional Beat This! model and the Apple music helper (needs `avgen` above).
add_subdirectory(music/providers)
