# ADR-2160: the install layout of the engine/API package (`cmake --install`, tools/package_poc.sh).
#
#   bin/avgen                        the engine; `avgen serve --stdio`, `avgen call`, `avgen --describe`
#   bin/shaders/**.wgsl              the shader library (ShaderLibrary::defaultSearchDirs: <exe>/shaders),
#                                    without shaders/examples/ (the example projects' sample layers)
#   share/avgen/schemas/*.json       the generated contracts (schemas/)
#   share/avgen/docs/README.md       the package's entry point (docs/api/README.md)
#   share/avgen/docs/api/*.md        the generated and hand-written API reference (docs/api/)
#   share/avgen/models/beat_this/    the Beat This! model and its licence, when it has been fetched
#                                    (cmake/BeatThisModel.cmake)
#   VERSION.json                     `avgen --describe version`, run on the installed binary
#   THIRD-PARTY.md                   CREDITS.md and the licences of everything linked into bin/avgen
#
# Nothing under assets/, examples/, docs/help or labs is installed: `serve` reads none of them, and the
# repository's assets include commercial and third-party files that must never leave it (the repo is
# public). tools/package_poc.sh checks the staged tree against this list and fails on anything else.
#
# -DAVGEN_PACKAGE_APP=ON installs "AV Gen.app" instead, with what Studio reads at run time (cmake/InstallApp.cmake,
# tools/package_app.sh): the download. It never carries Open Image Denoise. It carries the Beat This! model under
# the same rule as the package above.

if(AVGEN_PACKAGE_APP)
    set(_avgen_shaders_dir "${AVGEN_APP_RESOURCES}/shaders")
    set(_avgen_schemas_dir "${AVGEN_APP_RESOURCES}/schemas")
    set(_avgen_version_dir "${AVGEN_APP_RESOURCES}")
else()
    set(_avgen_shaders_dir bin/shaders)
    set(_avgen_schemas_dir share/avgen/schemas)
    set(_avgen_version_dir .)
endif()

install(TARGETS avgen RUNTIME DESTINATION "${AVGEN_INSTALL_BINDIR}")
# ADR-2259: a development install of a build with Open Image Denoise keeps the rpath to its prebuilt dylibs (an install
# drops the build tree's rpath, and the installed avgen then cannot start). A package refuses OIDN below.
if(AVGEN_HAVE_OIDN)
    set_property(TARGET avgen APPEND PROPERTY INSTALL_RPATH "${oidn_prebuilt_SOURCE_DIR}/lib")
endif()
# shaders/examples/ holds the sample shader layers the example projects use, not the engine's library: not installed.
install(DIRECTORY "${CMAKE_SOURCE_DIR}/shaders/" DESTINATION "${_avgen_shaders_dir}"
        FILES_MATCHING PATTERN "*.wgsl" PATTERN "examples" EXCLUDE)
install(DIRECTORY "${CMAKE_SOURCE_DIR}/schemas/" DESTINATION "${_avgen_schemas_dir}"
        FILES_MATCHING PATTERN "*.json")
if(AVGEN_PACKAGE_APP)
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/docs/api/" DESTINATION "${AVGEN_APP_RESOURCES}/docs/api"
            FILES_MATCHING PATTERN "*.md")
else()
    install(FILES "${CMAKE_SOURCE_DIR}/docs/api/README.md" DESTINATION share/avgen/docs)
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/docs/api/" DESTINATION share/avgen/docs/api
            FILES_MATCHING PATTERN "*.md" PATTERN "README.md" EXCLUDE)
endif()

if(AVGEN_PACKAGE_APP) # before VERSION.json: the program does not start without it
    # Without what only a compiler or a sandboxed app needs. Its own seal is left out too: signing the app makes a new one.
    install(DIRECTORY "${AVGEN_SPARKLE_DIR}/Sparkle.framework" DESTINATION "AV Gen.app/Contents/Frameworks" USE_SOURCE_PERMISSIONS
            PATTERN "Headers" EXCLUDE PATTERN "PrivateHeaders" EXCLUDE PATTERN "Modules" EXCLUDE PATTERN "XPCServices" EXCLUDE
            REGEX "/Versions/B/_CodeSignature$" EXCLUDE)
endif()

# VERSION.json from the installed binary itself, so the file and the executable cannot disagree and the
# install proves the binary starts. DESTDIR-aware, like the rules above. Read into a variable and written by CMake: in
# "AV Gen.app" the file is inside the bundle of the program being run, where macOS drops what that program writes to it
# (its stdout redirected there arrived as 0 bytes, with exit status 0).
install(CODE "set(_avgen_bindir \"${AVGEN_INSTALL_BINDIR}\")\nset(_avgen_version_dir \"${_avgen_version_dir}\")")
install(CODE [[
    set(_avgen_prefix "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}")
    execute_process(COMMAND "${_avgen_prefix}/${_avgen_bindir}/avgen" --describe version
        WORKING_DIRECTORY /
        OUTPUT_VARIABLE _avgen_version_json
        RESULT_VARIABLE _avgen_status)
    if(NOT _avgen_status EQUAL 0)
        message(FATAL_ERROR "avgen --describe version failed (${_avgen_status}); VERSION.json not written")
    endif()
    file(WRITE "${_avgen_prefix}/${_avgen_version_dir}/VERSION.json" "${_avgen_version_json}")
]])

# The Beat This! model, only when tools/models/fetch_beat_this.py has written it. It is third-party data (MIT, with the
# training-data notes in docs/dependencies.md). The weights' checksum has one home, the header the app checks it with.
set(AVGEN_BEAT_THIS_DIR "${CMAKE_SOURCE_DIR}/models/beat_this")
file(STRINGS "${CMAKE_SOURCE_DIR}/src/music/providers/beat_this_model.hpp" _bt_pin REGEX "kShippedWeightsSha256")
string(REGEX MATCH "[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]+" AVGEN_BEAT_THIS_WEIGHTS_SHA256 "${_bt_pin}")
if(AVGEN_PACKAGE_APP)
    set(AVGEN_BEAT_THIS_DESTINATION "${AVGEN_APP_RESOURCES}/models/beat_this")
else()
    set(AVGEN_BEAT_THIS_DESTINATION share/avgen/models/beat_this)
endif()
include(BeatThisModel)

# ---- THIRD-PARTY.md ------------------------------------------------------------------------------
# CREDITS.md says the libraries' licence texts must travel with a redistributed binary. Each statically
# linked library's own licence file, read from its fetched sources at configure time; the three that
# ship none in what is fetched (Dawn's prebuilt archive, the abseil inside it, fastgltf's bundled
# simdjson) are stated in cmake/third-party-notices.md. A package build (AVGEN_DEV_SOURCE_PATHS=OFF) fails
# when a licence file is missing; a development build only warns.
set(AVGEN_THIRD_PARTY_FILE "${CMAKE_BINARY_DIR}/THIRD-PARTY.md")
# The program, by its place in the package being built.
if(AVGEN_PACKAGE_APP)
    set(_avgen_program "Contents/MacOS/avgen")
else()
    set(_avgen_program "bin/avgen")
endif()
file(READ "${CMAKE_SOURCE_DIR}/CREDITS.md" _avgen_credits)
file(READ "${CMAKE_SOURCE_DIR}/cmake/third-party-notices.md" _avgen_notices)
# Open Image Denoise (ADR-353, optional, -DAVGEN_PATHTRACE_DENOISE=ON): dynamically linked from its prebuilt archive,
# so its licence and its bundled oneTBB's are listed when it is in the build (ADR-2259). A package does not ship it yet:
# the build links it by an absolute rpath into the CPM cache, which a package cannot carry.
if(AVGEN_HAVE_OIDN)
    set(_avgen_oidn_sentence "`${_avgen_program}` also links Open Image Denoise 2.3.3 dynamically (its license and oneTBB's below).")
    if(NOT AVGEN_DEV_SOURCE_PATHS)
        message(FATAL_ERROR "avgen: a package build does not ship Open Image Denoise yet (its dylibs are linked by an "
                            "absolute rpath into the CPM cache); configure the package with AVGEN_PATHTRACE_DENOISE=OFF")
    endif()
else()
    set(_avgen_oidn_sentence "Open Image Denoise is not in this build.")
endif()
if(AVGEN_HAVE_BEAT_THIS)
    set(_avgen_models_place "share/avgen/models/beat_this")
    if(AVGEN_PACKAGE_APP)
        set(_avgen_models_place "models/beat_this")
    endif()
    set(_avgen_models_sentence "One third-party model is in this package: Beat This! (${_avgen_models_place}, MIT license below). ")
else()
    set(_avgen_models_sentence "No third-party models are in this package. ")
endif()
set(_avgen_assets_sentence "No third-party assets (textures, audio, motion data) are in this package.")
if(AVGEN_PACKAGE_APP)
    set(_avgen_assets_sentence "The only third-party assets are the meshes and textures under assets/: Kenney's Nature Kit (kenney.nl) and three models of Quaternius' Stylized Nature MegaKit (quaternius.com; assets/quaternius/License_Standard.txt), both CC0 1.0.")
endif()
set(_avgen_except "")
if(AVGEN_PACKAGE_APP)
    set(_avgen_except ", except Sparkle, which is a framework beside it")
endif()
string(CONCAT _avgen_tp "# Third-party notices for this AV Gen package\n\n"
    "This file has three parts: AV Gen's credits (CREDITS.md, verbatim), the license of each library linked "
    "into `${_avgen_program}`, and the notices for the components whose fetched sources carry no license file.\n\n"
    "`${_avgen_program}` links every library below statically${_avgen_except}. It links no other third-party code: NDI and ffmpeg are "
    "loaded or started only if the user has installed them, and their licenses stay the user's. "
    "${_avgen_oidn_sentence} ${_avgen_models_sentence}"
    "${_avgen_assets_sentence} The interface fonts (Inter, JetBrains Mono, Lucide icons) are compiled into `${_avgen_program}`; their "
    "licenses are below.\n\n---\n\n${_avgen_credits}\n\n---\n\n# Library licenses\n\n")
set(_avgen_tp_missing "")
# name | licence | version | source dir | licence file(s), relative to the source dir
function(_avgen_licence name spdx version dir)
    set(_tp "${_avgen_tp}")
    set(_missing "${_avgen_tp_missing}")
    string(APPEND _tp "## ${name} (${version}): ${spdx}\n\n")
    foreach(_f ${ARGN})
        if(NOT "${dir}" STREQUAL "" AND EXISTS "${dir}/${_f}")
            file(READ "${dir}/${_f}" _text)
            string(APPEND _tp "`${_f}`:\n\n```text\n${_text}\n```\n\n")
        else()
            list(APPEND _missing "${name}: ${_f}")
            string(APPEND _tp "(the license file `${_f}` was not found when this package was built)\n\n")
        endif()
    endforeach()
    set(_avgen_tp "${_tp}" PARENT_SCOPE)
    set(_avgen_tp_missing "${_missing}" PARENT_SCOPE)
endfunction()
_avgen_licence("fmt" "MIT" "12.2.0" "${fmt_SOURCE_DIR}" LICENSE)
_avgen_licence("spdlog" "MIT" "v1.17.0" "${spdlog_SOURCE_DIR}" LICENSE)
_avgen_licence("GLM" "MIT (or the Happy Bunny License)" "1.0.3" "${glm_SOURCE_DIR}" copying.txt)
_avgen_licence("nlohmann/json" "MIT" "v3.12.0" "${nlohmann_json_SOURCE_DIR}" LICENSE.MIT)
_avgen_licence("miniaudio" "MIT-0 or public domain" "0.11.25" "${miniaudio_SOURCE_DIR}" LICENSE)
_avgen_licence("KissFFT" "BSD-3-Clause" "131.2.0" "${kissfft_SOURCE_DIR}" COPYING LICENSES/BSD-3-Clause)
_avgen_licence("libebur128" "MIT" "v1.2.6" "${libebur128_SOURCE_DIR}" COPYING)
_avgen_licence("fastgltf" "MIT" "v0.9.0" "${fastgltf_SOURCE_DIR}" LICENSE.md)
_avgen_licence("meshoptimizer" "MIT" "v1.2" "${meshoptimizer_SOURCE_DIR}" LICENSE.md)
_avgen_licence("stb" "MIT or public domain" "2c980bb" "${stb_SOURCE_DIR}" LICENSE)
_avgen_licence("tinyexr" "BSD-3-Clause" "v3.2.0" "${tinyexr_SOURCE_DIR}" LICENSE)
_avgen_licence("miniz (inside tinyexr)" "MIT" "bundled with tinyexr v3.2.0" "${tinyexr_SOURCE_DIR}" deps/miniz/LICENSE)
_avgen_licence("Embree (and its sse2neon.h, MIT)" "Apache-2.0" "v4.4.0" "${embree_SOURCE_DIR}" LICENSE.txt)
_avgen_licence("recastnavigation (Recast, Detour)" "Zlib" "v1.6.0" "${recastnavigation_SOURCE_DIR}" License.txt)
_avgen_licence("astc-encoder (core codec library)" "Apache-2.0" "5.7.1" "${astcenc_SOURCE_DIR}" LICENSE.txt)
_avgen_licence("SDL3" "Zlib" "release-3.4.16" "${SDL3_SOURCE_DIR}" LICENSE.txt)
_avgen_licence("Dear ImGui" "MIT" "v1.92.9b-docking" "${imgui_SOURCE_DIR}" LICENSE.txt)
_avgen_licence("ImPlot" "MIT" "v1.0" "${implot_SOURCE_DIR}" LICENSE)
# ADR-2291: the interface fonts compiled into the binary (src/ui/kit/fonts).
_avgen_licence("Inter (interface font)" "OFL-1.1" "4.1" "${CMAKE_SOURCE_DIR}/src/ui/kit/fonts" LICENSE-Inter.txt)
_avgen_licence("JetBrains Mono (interface font)" "OFL-1.1" "2.304" "${CMAKE_SOURCE_DIR}/src/ui/kit/fonts"
               LICENSE-JetBrainsMono.txt)
_avgen_licence("Lucide (interface icons)" "ISC" "0.460.0" "${CMAKE_SOURCE_DIR}/src/ui/kit/fonts" LICENSE-Lucide.txt)
if(AVGEN_HAVE_OIDN)
    _avgen_licence("Open Image Denoise (prebuilt, dynamically linked)" "Apache-2.0" "2.3.3" "${oidn_prebuilt_SOURCE_DIR}"
                   doc/LICENSE.txt doc/third-party-programs-oneTBB.txt)
endif()
if(AVGEN_HAVE_BEAT_THIS)
    _avgen_licence("Beat This! (model weights and the code they were converted with)" "MIT" "1.1.0 (final0)"
                   "${AVGEN_BEAT_THIS_DIR}" LICENSE-beat_this.txt)
endif()
if(AVGEN_PACKAGE_APP)
    # One file for Sparkle and what is inside it: bspatch, sais-lite, ed25519, SUSignatureVerifier.
    _avgen_licence("Sparkle (Contents/Frameworks/Sparkle.framework, dynamically linked)" "MIT" "${AVGEN_SPARKLE_VERSION}" "${AVGEN_SPARKLE_DIR}" LICENSE)
endif()
if(APPLE)
    _avgen_licence("Syphon-Framework" "BSD-2-Clause" "71351d4" "${syphon_SOURCE_DIR}" License.txt)
endif()
string(APPEND _avgen_tp "---\n\n${_avgen_notices}")
if(_avgen_tp_missing)
    if(AVGEN_DEV_SOURCE_PATHS)
        message(WARNING "avgen: THIRD-PARTY.md is missing license files: ${_avgen_tp_missing}")
    else()
        message(FATAL_ERROR "avgen: a package needs every license file; missing: ${_avgen_tp_missing}")
    endif()
endif()
# Written through a temporary so an unchanged file keeps its timestamp.
file(WRITE "${AVGEN_THIRD_PARTY_FILE}.tmp" "${_avgen_tp}")
file(COPY_FILE "${AVGEN_THIRD_PARTY_FILE}.tmp" "${AVGEN_THIRD_PARTY_FILE}" ONLY_IF_DIFFERENT)
file(REMOVE "${AVGEN_THIRD_PARTY_FILE}.tmp")
install(FILES "${AVGEN_THIRD_PARTY_FILE}" DESTINATION "${_avgen_version_dir}")

if(AVGEN_PACKAGE_APP)
    include(InstallApp)
endif()
