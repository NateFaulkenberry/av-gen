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
   - **Only generated text is ever copied** (JSON, .txt, .csv, .md). An output holding a mesh, texture, image or
     audio file, or anything under a third-party or commercial folder (`assets/aliens`, `musicians`, `_thirdparty`,
     `treeisle`, `imported`), is **not linked**: such a file may only be read in place, and a link to it would let a
     generator write through into the owner's file. That refuses Rainbow World's scene (123 GLBs and 5 PNGs); a
     worktree that needs it generates it. `--self-check` lists each output by type and size and what would be
     refused, without copying anything. Today: Neon Dreams' scene 3 .json (24.3 MB), Musical Geography's 2 .json
     (2.5 MB), the Rift 1 .json (13.5 MB) -- copied; Rainbow World refused; Aurora absent.
   - `--prune [N]` keeps the newest N snapshots of each output (default 2). A snapshot is identified by the
     `.avgen-generated-output` marker at its root, never by its path existing: a snapshot's shadow links every
     sibling back to the primary, so every output's path resolves inside every snapshot.
   - `tools/labs/run.py` records a bench or noise arm whose generated scene a worktree does not have as NOT RUN, with
     the reason.
2. **Tests tag such an input `[generated]`.** Neon Dreams is also tagged `[neon]`: it can never run in public CI.
   - `AVGEN_REQUIRE_GENERATED(path, recipe)` / `AVGEN_REQUIRE_NEON_DREAMS()` skip with the path and the recipe.
   - A skip is not a pass: a run in which every `[generated]` case skipped did not run them, and the runner reports
     the skip count with the verdict.
3. **Generated audio** belongs in `assets/audio/manifest.json`, with its command and sha256. CI's
   `tools/ci/generate-audio.sh` makes it.

## Consequences

- A worktree reaches the reference set in one command, and nothing generated is committed.
