# The complete ready-built app (tools/package_app.sh, -DAVGEN_PACKAGE_APP=ON): the engine/API files of Install.cmake
# laid out as "AV Gen.app", plus what Studio reads from its source tree in a development build. Included only by
# Install.cmake, which also sets the bundle's folders.
#
#   AV Gen.app/Contents/Info.plist           cmake/avgen-Info.plist
#   AV Gen.app/Contents/MacOS/               programs only (codesign refuses anything else there)
#   AV Gen.app/Contents/Frameworks/          Sparkle, which installs updates (cmake/Sparkle.cmake)
#   AV Gen.app/Contents/Resources/
#       shaders/ schemas/ docs/api/          Install.cmake
#       help/                                Help (<exe>/../Resources/help)
#       studio-plugin/                       the assistant's skills (<exe>/../Resources/studio-plugin)
#       looks/                               the art-direction looks (<exe>/../Resources/looks)
#       assets/                              Generate World's library: manifest.json and the CC0 meshes the repository
#                                            holds that it names
#       models/beat_this/                    the Beat This! beat model and its licence, when it has been fetched
#                                            (Install.cmake and BeatThisModel.cmake)
#       Assets.car, AVGen.icns                the app icon (resources/app-icon)
#       LICENSE, THIRD-PARTY.md, VERSION.json
#       whats-new.json                       Help > What's New (tools/package_app.sh adds it)
#       install.sh, docs/install.md          the installer and its instructions, when the repository has them
#
# Only files git tracks are installed. The working tree's assets/ holds purchased packs that must never leave the
# machine, so nothing here is a directory glob.
find_package(Git REQUIRED)
function(_avgen_tracked out path)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.quotePath=false ls-files -- "${path}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE _files OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _status)
    if(NOT _status EQUAL 0)
        message(FATAL_ERROR "avgen: git ls-files failed (the app package is built from a git checkout)")
    endif()
    string(REPLACE "\n" ";" _files "${_files}")
    set(${out} "${_files}" PARENT_SCOPE)
endfunction()
function(_avgen_install_tracked from to)
    _avgen_tracked(_files "${from}")
    if(NOT _files)
        message(FATAL_ERROR "avgen: no tracked files under ${from}")
    endif()
    foreach(_f IN LISTS _files)
        file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}/${from}" "${CMAKE_SOURCE_DIR}/${_f}")
        get_filename_component(_dir "${_rel}" DIRECTORY)
        install(FILES "${CMAKE_SOURCE_DIR}/${_f}" DESTINATION "${to}/${_dir}")
    endforeach()
endfunction()
_avgen_install_tracked(docs/help "${AVGEN_APP_RESOURCES}/help")
_avgen_install_tracked(resources/studio-plugin "${AVGEN_APP_RESOURCES}/studio-plugin")
_avgen_install_tracked(resources/looks "${AVGEN_APP_RESOURCES}/looks")
_avgen_install_tracked(assets/kenney "${AVGEN_APP_RESOURCES}/assets/kenney")
_avgen_install_tracked(assets/quaternius "${AVGEN_APP_RESOURCES}/assets/quaternius")
install(FILES "${CMAKE_SOURCE_DIR}/resources/app-icon/Assets.car" "${CMAKE_SOURCE_DIR}/resources/app-icon/AVGen.icns"
        DESTINATION "${AVGEN_APP_RESOURCES}")
install(FILES "${CMAKE_SOURCE_DIR}/assets/manifest.json" DESTINATION "${AVGEN_APP_RESOURCES}/assets")
install(FILES "${CMAKE_SOURCE_DIR}/LICENSE" DESTINATION "${AVGEN_APP_RESOURCES}")
_avgen_tracked(_installer install.sh)
if(_installer)
    install(PROGRAMS "${CMAKE_SOURCE_DIR}/install.sh" DESTINATION "${AVGEN_APP_RESOURCES}")
endif()
_avgen_tracked(_instructions docs/install.md)
if(_instructions)
    install(FILES "${CMAKE_SOURCE_DIR}/docs/install.md" DESTINATION "${AVGEN_APP_RESOURCES}/docs")
endif()
install(FILES "${AVGEN_BUILD_INFO_DIR_FOR_INSTALL}/avgen-Info.plist" DESTINATION "AV Gen.app/Contents"
        RENAME Info.plist)
# Without what only a compiler or a sandboxed app needs. Its own seal is left out too: signing the app makes a new one.
install(DIRECTORY "${AVGEN_SPARKLE_DIR}/Sparkle.framework" DESTINATION "AV Gen.app/Contents/Frameworks" USE_SOURCE_PERMISSIONS
        PATTERN "Headers" EXCLUDE PATTERN "PrivateHeaders" EXCLUDE PATTERN "Modules" EXCLUDE PATTERN "XPCServices" EXCLUDE
        REGEX "/Versions/B/_CodeSignature$" EXCLUDE)
