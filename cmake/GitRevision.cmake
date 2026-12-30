# Script mode. Writes ${OUT} from ${TEMPLATE}, with the current git revision and the version number in it.
#
# Runs on every build (see the custom target in src/CMakeLists.txt). `configure_file` only rewrites the file when its
# contents change, so a build without a new commit compiles nothing, and one with it compiles src/core/build_info.cpp.
#
# The version (ADR-3415): MAJOR.MINOR is src/api/engine_version.hpp's; the third number is how many commits HEAD has that
# the commit which last changed that file has not. A commit gives the same number everywhere, and a later commit of a
# branch a higher one. What cannot be a published build says so after a '+':
#   +local     changed files, or a commit that is not on origin/main
#   +shallow   the clone does not go back far enough to count
#   +nogit     not a git checkout
find_package(Git QUIET)
set(AVGEN_GIT_REVISION "unknown")
set(AVGEN_GIT_DIRTY 0)
set(AVGEN_GIT_BRANCH "unknown")
set(AVGEN_GIT_DATE "")
set(_line "src/api/engine_version.hpp")
file(STRINGS "${SOURCE_DIR}/${_line}" _number REGEX "kEngineMajorMinor = \"[0-9]+\\.[0-9]+\"")
string(REGEX MATCH "[0-9]+\\.[0-9]+" _number "${_number}")
if(NOT _number)
    message(FATAL_ERROR "avgen: no MAJOR.MINOR in ${_line}")
endif()
set(AVGEN_VERSION "${_number}.0+nogit")

function(_git out status)
    execute_process(COMMAND "${GIT_EXECUTABLE}" ${ARGN}
        WORKING_DIRECTORY "${SOURCE_DIR}" OUTPUT_VARIABLE _out
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _status)
    set(${out} "${_out}" PARENT_SCOPE)
    set(${status} "${_status}" PARENT_SCOPE)
endfunction()

if(GIT_FOUND)
    _git(rev ok rev-parse --short=12 HEAD)
    if(ok EQUAL 0 AND rev)
        set(AVGEN_GIT_REVISION "${rev}")
    endif()
    _git(branch ok rev-parse --abbrev-ref HEAD)
    if(ok EQUAL 0 AND branch)
        set(AVGEN_GIT_BRANCH "${branch}")
    endif()
    _git(day ok show -s --date=short --format=%cd HEAD)
    if(ok EQUAL 0)
        set(AVGEN_GIT_DATE "${day}")
    endif()
    # Tracked files only. Untracked files do not change what was compiled, and treating them as
    # dirty would mark every build that happens to have a scratch file beside it.
    _git(dirty ok status --porcelain --untracked-files=no)
    if(NOT dirty STREQUAL "")
        set(AVGEN_GIT_DIRTY 1)
    endif()
    # The path, not the text of the line: it needs no old file contents, which install.sh's clone does not have.
    _git(shallow ok rev-parse --is-shallow-repository)
    if(shallow STREQUAL "true")
        set(AVGEN_VERSION "${_number}.0+shallow")
    elseif(shallow STREQUAL "false" AND NOT AVGEN_GIT_REVISION STREQUAL "unknown")
        _git(base ok log -1 --format=%H -- "${_line}")
        set(count 0)
        if(base)
            _git(count ok rev-list --count "${base}..HEAD")
        endif()
        _git(unused onMain merge-base --is-ancestor HEAD refs/remotes/origin/main)
        set(AVGEN_VERSION "${_number}.${count}")
        if(AVGEN_GIT_DIRTY OR NOT base OR NOT onMain EQUAL 0)
            string(APPEND AVGEN_VERSION "+local")
        endif()
    endif()
endif()
configure_file("${TEMPLATE}" "${OUT}" @ONLY)
