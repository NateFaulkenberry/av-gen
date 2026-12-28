# ADR-3200 package K: the optional music providers.
#
# Beat This! is C++ and Objective-C++ inside avgen_core (src/CMakeLists.txt globs it); only its weights are optional, and
# they are fetched, never committed (tools/models/fetch_beat_this.py).
#
# Apple's MusicUnderstanding needs the macOS 27 SDK to compile and macOS 27 to run, while the app's floor stays macOS 26.
# So it is a separate small executable, built only when the SDK is 27 or newer and swiftc works, and skipped quietly
# otherwise. It is written beside `avgen` and installed beside it; without it the provider answers "not installed".

set(AVGEN_APPLE_MUSIC_HELPER "")
if(APPLE)
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-version
                    OUTPUT_VARIABLE _avgen_sdk_version OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
                    RESULT_VARIABLE _avgen_sdk_status)
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
                    OUTPUT_VARIABLE _avgen_sdk_path OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND xcrun -f swiftc
                    OUTPUT_VARIABLE _avgen_swiftc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
                    RESULT_VARIABLE _avgen_swiftc_status)
    if(NOT _avgen_sdk_status EQUAL 0 OR NOT _avgen_swiftc_status EQUAL 0)
        message(STATUS "avgen: Apple music helper skipped (no usable swiftc or SDK)")
    elseif(_avgen_sdk_version VERSION_LESS 27)
        message(STATUS "avgen: Apple music helper skipped (macOS SDK ${_avgen_sdk_version}; needs 27 or newer)")
    else()
        set(AVGEN_APPLE_MUSIC_HELPER "$<TARGET_FILE_DIR:avgen>/avgen_apple_music")
        add_custom_command(
            OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/avgen_apple_music"
            COMMAND "${_avgen_swiftc}" -O -parse-as-library -sdk "${_avgen_sdk_path}" -target arm64-apple-macos27.0
                    "${CMAKE_CURRENT_SOURCE_DIR}/apple/apple_music.swift"
                    -o "${CMAKE_CURRENT_BINARY_DIR}/avgen_apple_music"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apple/apple_music.swift"
            COMMENT "Building the Apple music helper (macOS SDK ${_avgen_sdk_version})"
            VERBATIM)
        # The copy lands beside `avgen`, where `locateHelper` looks.
        add_custom_target(avgen_apple_music_helper ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/avgen_apple_music")
        add_custom_command(TARGET avgen_apple_music_helper POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_BINARY_DIR}/avgen_apple_music"
                    "$<TARGET_FILE_DIR:avgen>/avgen_apple_music"
            VERBATIM)
        # The install below copies it, so a build of `avgen` alone (tools/package_poc.sh) must make it too.
        add_dependencies(avgen avgen_apple_music_helper)
        install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/avgen_apple_music" DESTINATION "${AVGEN_INSTALL_BINDIR}")
    endif()
endif()
set(AVGEN_APPLE_MUSIC_HELPER "${AVGEN_APPLE_MUSIC_HELPER}" PARENT_SCOPE)

# The music lab's runner for the Beat This! provider (tools/music_lab/providers/models/beat_this_cli.cpp). Not part of any
# package or default build: `ninja avgen_beat_this_cli`.
add_executable(avgen_beat_this_cli EXCLUDE_FROM_ALL
    "${CMAKE_SOURCE_DIR}/tools/music_lab/providers/models/beat_this_cli.cpp")
target_link_libraries(avgen_beat_this_cli PRIVATE avgen_core)

if(AVGEN_BUILD_TESTS)
    # A quick way to build and run just the provider tests (the full avgen_tests takes far longer to build). The same files
    # are in avgen_tests; this target is not part of any default build.
    add_executable(avgen_music_provider_tests EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/unit/test_beat_this.cpp"
        "${CMAKE_SOURCE_DIR}/tests/unit/test_apple_music.cpp"
        "${CMAKE_SOURCE_DIR}/tests/support/per_process_tmpdir.cpp")
    target_include_directories(avgen_music_provider_tests PRIVATE "${CMAKE_SOURCE_DIR}/tests")
    target_link_libraries(avgen_music_provider_tests PRIVATE avgen_core Catch2::Catch2WithMain)
endif()
