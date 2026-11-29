# ADR-2230: a generated input must be the bytes its manifest names. Usage:
#   cmake -DFILE=<path> -DMANIFEST=<assets/audio/manifest.json> -DNAME=<track name> -P CheckManifestSha256.cmake
# Fails the build, and deletes the file, when the sha256 differs -- a wrong generated input is worse than a missing one,
# because the tests that read it would pass or fail on bytes nobody chose.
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
file(SHA256 "${FILE}" got)
if(NOT got STREQUAL want)
    file(REMOVE "${FILE}")
    message(FATAL_ERROR "${FILE}: sha256 ${got}, the manifest says ${want}; removed")
endif()
