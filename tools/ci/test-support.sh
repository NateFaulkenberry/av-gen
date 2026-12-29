#!/usr/bin/env bash
# The files avgen_tests needs from the build tree, beyond avgen_tests itself, for a job that runs on a different VM
# from the one that built it.
#
#   tools/ci/test-support.sh pack   <preset> <tarball>   (build job; run from the repository root)
#   tools/ci/test-support.sh unpack <tarball>            (test job; run from the repository root)
#
# avgen_tests bakes absolute paths into itself (tests/CMakeLists.txt): the helper programs it spawns (the attach
# relay, the stand-in `claude`, the stand-in blender-mcp, the GPU-lock probe, the audio-lab replay) as
# AVGEN_ATTACH_HELPER and its siblings, and the build directory as AVGEN_BINARY_DIR, where test_install_layout reads
# the generated cmake_install.cmake files. The build job and the test jobs check out to the same workspace path, so
# unpacking at the repository root puts every file where the binary looks. Shipping only avgen_tests left every
# test that spawns a helper to fail with ENOENT (about 24 assistant and control-plane cases from 2026-11-26, each
# then waiting out its timeout) and left test_install_layout with no rules to parse.
set -euo pipefail
mode="${1:?usage: test-support.sh pack <preset> <tarball> | unpack <tarball>}"
case "$mode" in
    pack)
        preset="${2:?preset}"; tarball="${3:?tarball}"
        build="build/$preset"
        [[ -d "$build" ]] || { echo "test-support: no $build" >&2; exit 2; }
        mkdir -p "$(dirname "$tarball")"
        list="$(mktemp)"
        # The helpers: the list CMake writes from the same calls that bake their paths into avgen_tests
        # (avgen_test_helper in tests/CMakeLists.txt), so it cannot fall behind them.
        [[ -s "$build/test-helpers.txt" ]] || { echo "test-support: $build/test-helpers.txt missing" >&2; exit 1; }
        root="$(pwd -P)"
        while IFS= read -r h; do
            [[ -n "$h" ]] || continue
            [[ -x "$h" ]] || { echo "test-support: $h was not built" >&2; exit 1; }
            [[ "$h" == "$root"/* ]] || { echo "test-support: $h is outside $root" >&2; exit 1; }
            echo "${h#"$root"/}" >> "$list"
        done < "$build/test-helpers.txt"
        # The fixtures the build generates and avgen_tests opens by their build-tree paths (AVGEN_*_FIXTURE_DIR).
        [[ -d "$build/test-fixtures" ]] && find "$build/test-fixtures" -type f >> "$list"
        # The generated install rules, in every directory (test_install_layout follows the include() chain).
        find "$build" -name cmake_install.cmake -not -path '*/CMakeFiles/*' >> "$list"
        [[ -f "$build/cmake_install.cmake" ]] || { echo "test-support: $build/cmake_install.cmake missing" >&2; exit 1; }
        tar -cf "$tarball" -T "$list"
        echo "test-support: packed $(wc -l < "$list" | tr -d ' ') files into $tarball"
        rm -f "$list"
        ;;
    unpack)
        tarball="${2:?tarball}"
        tar -xf "$tarball"
        echo "test-support: unpacked $(tar -tf "$tarball" | wc -l | tr -d ' ') files"
        ;;
    *) echo "test-support: unknown mode '$mode'" >&2; exit 2 ;;
esac
