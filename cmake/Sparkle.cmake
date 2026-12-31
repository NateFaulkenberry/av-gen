# Sparkle, which puts a downloaded update in place of the app (ADR-3417). Only in the ready-built app (AVGEN_PACKAGE_APP); a copy built
# from source neither downloads nor contains it. The prebuilt release, pinned: tools/ci/sign-feed.sh reads these two lines too.
set(AVGEN_SPARKLE_VERSION "2.11.0")
set(AVGEN_SPARKLE_SHA256 "34940e60a4f8a0b1c3bcbb8a6ecc15a0708b55d0b667e9a3bfc732df354bb89e")

CPMAddPackage(
    NAME Sparkle
    VERSION ${AVGEN_SPARKLE_VERSION}
    URL https://github.com/sparkle-project/Sparkle/releases/download/${AVGEN_SPARKLE_VERSION}/Sparkle-${AVGEN_SPARKLE_VERSION}.tar.xz
    URL_HASH SHA256=${AVGEN_SPARKLE_SHA256}
    DOWNLOAD_ONLY YES)
if(NOT EXISTS "${Sparkle_SOURCE_DIR}/Sparkle.framework/Versions/B/Sparkle")
    message(FATAL_ERROR "avgen: no Sparkle.framework in ${Sparkle_SOURCE_DIR}")
endif()
set(AVGEN_SPARKLE_DIR "${Sparkle_SOURCE_DIR}" CACHE INTERNAL "the unpacked Sparkle release") # tools/package_app.sh compares with it
