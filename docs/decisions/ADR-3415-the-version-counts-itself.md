# ADR-3415: the version counts itself

- Code: `src/api/engine_version.hpp`, `cmake/GitRevision.cmake`, `src/core/build_info.{hpp,cpp}`, `src/ui/shell/about*`
- Tests: `tools/ci/test_version.py`, `[version]`, `[about]`, E2E `dialogs.about`

## Context

Every push to main that passes is to be published, and nobody wants to number it by hand. The version was 0.3.0 for months. The
number macOS and the installer compared was the commit's date and time, which goes backwards when an older commit is merged later.

## Decision

1. **MAJOR.MINOR is one line in `src/api/engine_version.hpp`, a file with nothing else in it.** The third number is how many
   commits HEAD has that the commit which last changed that file has not. The path is enough to find it, so a clone without old
   file contents (install.sh, CI) can count, offline.
2. **All commits are counted, not only main's own line.** Merge main into a branch and move main to the branch, and main's own
   line gets shorter; a newer main always contains the older one, so the whole count only rises. It jumps by a merge's size.
3. **What cannot be a published build says so:** `+local` (changed files, or a commit that is not on origin/main), `+shallow`,
   `+nogit`. `publish-preview.sh` refuses all three.
4. **CFBundleVersion is the same number.** Test copies with a date there count as older.
5. **A commit recompiles one small file.** `build_info.cpp` alone includes the generated header; everything else calls
   `core/build_info.hpp` or `api::version()`. Before, `application.cpp` and `navmesh.cpp` were compiled again for each commit.
6. **The generated contracts** (`tool-catalogue.json`, `tools.md`) say MAJOR.MINOR, since they are compared in a test. Projects are
   stamped with the whole number. The plist inside a bare binary says MAJOR.MINOR.0, so that it does not change with each commit.

## Consequences

Any edit to `engine_version.hpp` starts the count again, so an edit without a higher number would go backwards; publishing
refuses a number that is not higher than the last one.
