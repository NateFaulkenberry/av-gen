# ADR-2490: the denoiser is on where it is already on the machine, and a hybrid render denoises by default

- Status: Accepted (2026-12-11), eng/115-hybrid-shots (115, the whole-film hybrid render of Neon Dreams)
- Builds on ADR-353 (OIDN optional, prebuilt), ADR-2259 (the hybrid denoises its traced surfaces), ADR-2341 (the hybrid
  is an API renderer).
- Code: `cmake/Dependencies.cmake` (`AVGEN_PATHTRACE_DENOISE` AUTO/ON/OFF, the local lookup),
  `src/app/render_settings.{hpp,cpp}` (`PathTraceSettings::denoiseAuthored`, `hybridDenoise`), `src/app/hybrid_cli.cpp`,
  `src/api/render_tools.cpp`, `src/api/renderers.{hpp,cpp}`, `src/app/application.cpp` (`--no-pt-denoise`)
- Tests: `tests/unit/test_render_settings.cpp` (`[adr2490]`), `tests/unit/test_api_jobs.cpp` (`[adr2341]`, updated)

## Context

The owner chose a whole-film hybrid render of Neon Dreams. A hybrid frame is only usable denoised (16 samples raw is
grainy; denoised it shows no shimmer in motion, 12-motion-test). The denoiser was OFF in every build unless a person
configured `-DAVGEN_PATHTRACE_DENOISE=ON` with `CPM_oidn_prebuilt_SOURCE` pointing at the prebuilt archive the
coordinator fetched on 2026-11-27, and a hybrid render denoised only when asked (`--pt-denoise`, `pathtrace.denoise`).
So the normal release build could not make a usable hybrid frame, and the one that could had to be remembered per run.

## Alternatives considered

1. **ON by default everywhere.** A fresh checkout (and CI) would download 51 MB for a feature most builds never use, and
   a package build would stop at cmake/Install.cmake's refusal (the dylibs are linked by an absolute rpath).
2. **Only in a dedicated build directory on the render machine** (the H7 arrangement). Works, but it is a second build
   to keep current, and Studio's own build still could not denoise.
3. **AUTO: on when the pinned prebuilt is already on this machine, off otherwise** (chosen).

## Decision

- **The option is AUTO, ON or OFF; AUTO is the default.** AUTO and ON first look for OIDN 2.3.3 on the machine: at a
  `CPM_oidn_prebuilt_SOURCE` the configure names, else in the CPM source cache (`<cache>/oidn_prebuilt/*/`). A directory
  counts when it has `lib/libOpenImageDenoise.dylib` and its `include/OpenImageDenoise/config.h` says 2.3.3. Found,
  it is handed to CPM as the package's source, so nothing is fetched. AUTO then turns the denoiser on. Not found, AUTO
  turns it off with a status line naming the ON that would fetch it. ON fetches as before, but only when no local copy
  exists. OFF is off.
- **AUTO never downloads**, and it resolves to OFF for a package build (`AVGEN_DEV_SOURCE_PATHS=OFF`) and off macOS
  arm64. CI caches hold no OIDN (nothing ever fetched it there), so CI builds are unchanged. `tools/package_poc.sh`
  already passes OFF.
- **An existing build directory picks it up at its next configure.** The old BOOL option wrote OFF into every cache as
  its default, so a BOOL-typed OFF becomes AUTO once; a BOOL ON stays ON. An OFF given on the command line from now on is
  a STRING and is kept.
- **A hybrid render denoises by default when the build can.** `PathTraceSettings::denoiseAuthored` records whether a
  project's `pathtrace` block (or a request's `pathtrace` object) wrote `denoise`. `hybridDenoise()` is the written value,
  or, when nothing wrote it, `pathtrace::denoiseAvailable()`. `avgen --hybrid`, `render.start {renderer: hybrid}` and
  `render.renderers`' hybrid defaults (which the Render workspace's checkbox shows) all use it. A written
  `denoise: false`, a request's `false` and the new `--no-pt-denoise` keep a raw hybrid. The pure path tracer's default
  stays off: its output is the unbiased reference.
- **A save keeps the default a default.** `toJson` writes `denoise` when it is on or was written, so a project that
  never named it does not gain a `denoise: false` that would switch the default off.

## Consequences

- The owner's checkout (its CPM cache holds the archive) and any worktree whose cache holds a copy build with the
  denoiser after a reconfigure. A worktree with its own cache and no copy builds without it, as before: copy
  `oidn_prebuilt/` into its `.cache/cpm`, or configure with `-DCPM_oidn_prebuilt_SOURCE=<dir>`.
- Builds with the denoiser link OIDN dynamically and list its licence (ADR-2259) as before.
- `--hybrid` frames from a denoise build are denoised unless the project or the command line says otherwise, so an
  earlier raw-hybrid comparison needs `--no-pt-denoise` to be reproduced.
- Configure time: the lookup is a glob and two file reads. The fresh avgen-only build in this worktree took 46 s to
  configure and 4 min 20 s to build, with no download.

## Revisit triggers

- A package that carries the OIDN dylibs (then AUTO can stop excluding package builds).
- A second OIDN version in the pin (the lookup matches the version string).
