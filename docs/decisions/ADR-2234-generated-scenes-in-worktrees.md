# ADR-2234: generated scenes in worktrees, and the tests that need them

- Status: Accepted (2026-11-27), eng/115-labs-2 (Parallel Engine Programme, Agent 4; Stage A report §1.11, §3.9)
- Code: `tools/link-generated-scenes.sh`, `tests/support/generated_input.hpp`
- Tests: the `[generated]` and `[neon]` cases in `tests/unit/test_integration_lab.cpp` and
  `tests/rendering/test_headless_paths_gpu.cpp`

## Context

Several reference scenes are build outputs and gitignored:
- Neon Dreams, with its commercial cast;
- Rainbow World and Musical Geography (Blender);
- the Rift;
- Aurora Borealis.

A fresh worktree has none of them, so a test or benchmark that names one fails like a code defect, or passes over
nothing. Stage A found Rainbow World and Musical Geography missing from a fresh worktree, and Aurora's scene missing
even from the primary checkout.

## Decision

1. **`tools/link-generated-scenes.sh <worktree>`** links each generated OUTPUT the primary checkout has (input
   assets, like Neon Dreams' `meshes/_thirdparty`, are `tools/link-worktree-assets.sh`'s). **Safe by design**
   (labs-3, at the orchestrator's request): the worktree never links into the owner's checkout.
   - Each output is copied once into a read-only snapshot under `~/Library/Caches/avgen/generated-scenes/<content
     key>/`. The output is copied and `chmod a-w`; every sibling on its path is a symlink back to the primary, so the
     scene's relative references still resolve (the engine canonicalises a scene's path through the link).
   - A generator run in the worktree that would write through the link fails with "Permission denied" instead of
     writing into the owner's checkout. To regenerate there, `--unlink` first.
   - A link from before this change that points into the owner's checkout is replaced, loudly.
   - It never replaces something the worktree generated itself, and it names what is absent everywhere, with its
     recipe.
2. **Tests tag such an input `[generated]`.** Neon Dreams is also tagged `[neon]`: it can never run in public CI.
   - `AVGEN_REQUIRE_GENERATED(path, recipe)` / `AVGEN_REQUIRE_NEON_DREAMS()` skip with the path and the recipe.
   - A skip is not a pass: a run in which every `[generated]` case skipped did not run them, and the runner reports
     the skip count with the verdict.
3. **Generated audio** belongs in `assets/audio/manifest.json`, with its command and sha256. CI's
   `tools/ci/generate-audio.sh` makes it.

## Consequences

- A worktree reaches the reference set in one command, and nothing generated is committed.
