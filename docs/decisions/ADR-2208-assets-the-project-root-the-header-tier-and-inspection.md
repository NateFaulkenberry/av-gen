# ADR-2208: assets -- the project root, the header tier and inspection

- Status: In progress (2026-12-01). The write hardening is on main (eng/115-write-hardening). The asset root
  (contract 4.1, agreed 2026-11-27 by 115, 114 and the coordinator:
  `~/Desktop/av-gen-review/115-parallel-engine/11-stage-b/01-ui-readiness/04-asset-root/CONTRACT.md`) lands in
  slices on eng/115-asset-root, each its own commit; the grants (§11) are a separate commit for 113's review.

## Decision (contract 4.1, summarised)
- **The project folder** is the containment and grant root.
- **`assets/`** under it is the asset store. Asset ids stay `asset://project/<path relative to assets/>` (ADR-2156),
  at the same API level. Every change here is additive.
- **The project file and its scene document** are documents, not assets.
- **A reference resolves** as one of `project`, `project-unmanaged` (inside the folder, outside `assets/`),
  `external`, or `builtin`. A save writes every reference exactly as read. Only `project.localize_assets` changes one.

## Slice 1: the root, reported (§2, §4 in part)
- `session.info.project` and `project.get_state` report `projectFolder`, `assetRoot`, `assetRootState` and
  `degraded`.
  - `assetRootState` is `none` (no project), `ok`, `missing` or `unwritable`.
  - `degraded` is true when `unresolvedCount > 0` or `assetRootState` is not `ok`.
- They also report `unresolvedCount` and `unresolved[]` (`pointer`, `path`, `kind`, `reason`, `message`), the
  latter capped at 50.
  - `reason` is `missing`, `undecodable` or `refused`, taken from ADR-2164's kept references.
- The cost is one stat and one access check on `assets/`, plus ADR-2164's existing per-reference check.
- **Behaviour change: `project.create` now writes an empty `assets/manifest.json`** (§5), so a new project's root
  is `ok` from the start.
  - Before, the first import created the manifest.
  - Now that import replaces it, and a transaction rollback restores the empty one; it no longer deletes it.
  - Three existing tests encoded the old order, and their expectations changed with it: two rollback cases in
    `test_api_session.cpp` and the refused-import case in `test_api_assets.cpp`.
  - An older project with no `assets/` still opens without anything being written. It reports `missing` and
    `degraded` until its first import, which creates the store (`test_api_asset_root.cpp`, the legacy case).
- **Still to come:** `external[]`, `unmanaged[]` and their counts (slice 2, with `PathPolicy::classify`), and the
  operator session's `grant` (slice 5).
- Code: `src/api/asset_root.{hpp,cpp}`, `src/api/session.cpp`, `src/ai/engine_tools.cpp`.
- Test: `tests/unit/test_api_asset_root.cpp` (`[adr2208]`).

## Write hardening (113's security reads, 2026-12-01)
- **No write goes through a symbolic link.**
  - `PathPolicy::forWrite` refuses a path with a symlink below its root: the leaf (dangling or not) or an
    intermediate folder. The refusal is `PERMISSION_DENIED {field: sandbox, link: true, resolved}`.
  - `api::writeFileAtomic` and `copyFileAtomic` write an exclusive mkstemp temp in the target's folder, then rename
    it over the target. The rename replaces a link standing there and never follows it.
  - `api::publishViaTemp` does the same for path-only writers.
- **Routed through them:**
  - import staging, the audio import copy and the asset manifest;
  - project and scene saves, `writeProjectCopy` and `bundleInto`'s final writes;
  - PNG and EXR frames, render_job's JSON sidecars, the render manifest and EngineHost's capture copy.
- **`project.save`** runs `forWrite` on both files.
- **Tests:** `tests/unit/test_api_write_links.cpp`.

## Follow-ups (recorded, not done)
1. **A test-only writer that gets wired to a tool or to the project load must first switch to `writeFileAtomic`.**
   These write with a plain `ofstream` or a fixed temporary name today, and are reached only by tests and tools that
   take no session path:
   - `params::saveProjectFile`;
   - `Graph::saveFile`;
   - `motion_pack`;
   - `writeMotionDatabase` (a fixed `.partial` name).
2. **EXR, low priority.** Encode in memory (`SaveEXRImageToMemory`, then `writeFileAtomic`). That removes
   `publishViaTemp`'s fixed `.stage` name and the short window in which tinyexr writes the temp file by path.
3. **`Engine::bundleInto`** (113's item 7): its `copy_file` copies and the inline-scene temp `composition.json`.
4. **Compensation's rollback restore** (`api/compensation.cpp`) writes a file back with `ofstream`.

## Slices to come
2. `PathPolicy::classify`, then the `external[]` and `unmanaged[]` reports and the asset records' `scope`, `path`,
   `present`, `bytes` and `sha256`. `asset.list` and `asset.search` get paging (`after`, `limit`, `next`,
   `totalVisible`), and `project.refresh_assets` is added.
3. Import gets `mode` (`copy` or `reference`), and audio imports get `dest` (`audio` or `assets`; the default stays
   `audio`).
4. `project.create {from, routes}`, `project.save_as` reporting `copied[]` and `external[]`, `project.validate`
   findings, and `project.localize_assets` (one transaction).
5. Write grants: `api::WriteGrant`, `GrantSource`, `EngineHost::grantWriteRoot`, and containment (§11). This is the
   separate commit for 113's review.
