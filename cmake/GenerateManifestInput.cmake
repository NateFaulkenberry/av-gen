# ADR-2230: make a generated input (an assets/ manifest entry with a "command") and prove it is the bytes the manifest
# names. Run on every build (it is a target, not an OUTPUT rule) -- a sha256 of the file when it is already right.
#
#   cmake -DFILE=<path> -DMANIFEST=<manifest.json> -DNAME=<track name> -DPYTHON=<python3> -DGENERATOR=<script.py>
#         -DSECONDS=<s> -P GenerateManifestInput.cmake
#
# Never writes through a link. tools/link-worktree-assets.sh used to link a worktree's copy to the owner's checkout,
# and an OUTPUT rule then saw the link's target as up to date, or regenerated INTO the owner's file (2026-11-30: same
# bytes, new mtime). A link at FILE is removed -- the link, not what it points at -- and a real file is made in its
# place. A wrong file is regenerated; one that is still wrong after that fails the build and is removed, because the
# tests that read it would pass or fail on bytes nobody chose.
foreach(v FILE MANIFEST NAME PYTHON GENERATOR SECONDS)
    if("${${v}}" STREQUAL "")
        message(FATAL_ERROR "GenerateManifestInput.cmake: -D${v}= is required")
    endif()
endforeach()
file(READ "${MANIFEST}" doc)
string(JSON n LENGTH "${doc}" tracks)
math(EXPR last "${n} - 1")
set(want "")
foreach(i RANGE ${last})
    string(JSON name GET "${doc}" tracks ${i} name)
    if(name STREQUAL "${NAME}")
        string(JSON want GET "${doc}" tracks ${i} sha256)
    endif()
endforeach()
if(want STREQUAL "")
    message(FATAL_ERROR "${MANIFEST} has no track named ${NAME}")
endif()
if(IS_SYMLINK "${FILE}")
    message(STATUS "${FILE} is a link: removed (the link only), so a real file is generated instead of writing through")
    file(REMOVE "${FILE}")
endif()
set(have "")
if(EXISTS "${FILE}")
    file(SHA256 "${FILE}" have)
endif()
if(have STREQUAL want)
    return()
endif()
message(STATUS "Generating ${NAME} (${FILE})")
execute_process(COMMAND "${PYTHON}" "${GENERATOR}" "${FILE}" --seconds "${SECONDS}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    file(REMOVE "${FILE}")
    message(FATAL_ERROR "${GENERATOR} failed (${rc}) for ${FILE}")
endif()
if(IS_SYMLINK "${FILE}")
    message(FATAL_ERROR "${FILE} is a link after generation")
endif()
file(SHA256 "${FILE}" got)
if(NOT got STREQUAL want)
    file(REMOVE "${FILE}")
    message(FATAL_ERROR "${FILE}: sha256 ${got}, the manifest says ${want}; removed")
endif()
