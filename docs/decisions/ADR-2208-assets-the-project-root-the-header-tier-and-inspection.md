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
  - `degraded` is true when `unresolvedCount > 0` or `assetRootState` is `unwritable`. A folder that is only missing
    is no fault (2027-01-01): a file that should be in it is one of the unresolved.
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
  - An older project with no `assets/` still opens without anything being written. It reports `missing`
    until its first import, which creates the store (`test_api_asset_root.cpp`, the legacy case).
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

## Slice 2a: classification, and the references outside the store (§3, §4)
- **`api::classifyReference(projectFolder, file, written)`** sorts a file into `project` (under `assets/`, path
  relative to it), `project-unmanaged` (under the project folder, path relative to the folder), `external`
  (absolute path) or `builtin` (`builtin:`).
  - Both sides are canonicalised, so a symlinked worktree or `/var` versus `/private/var` never moves a file
    between scopes.
  - A path that climbs out of the folder is outside it.
- **`Engine::fileReferences()`** lists every file the project uses now, read from the live state (the audio, the
  clips, the stems, the environment map and the shader layers), with each one's pointer into the project document.
  It is current after an import as well as after a load. The scene document is a document and is not listed.
- **The report** gains `externalCount`, `external[]`, `unmanagedCount` and `unmanaged[]` (`pointer`, `path`,
  `kind`, `bytes`; the first 50 of each). They never make a project `degraded`.
- **`project.refresh_assets {}`** is a session-class read tool. It recomputes the report and changes nothing.
- **Deviation from the contract.** The report is computed on each call (one stat per reference, a handful per
  project) rather than cached. That costs little, and the report is never stale after an import.
- **Links: D1's finding, and the coordinator's ruling (2026-12-01).** `asset.get` refuses an asset whose file is a
  link that resolves outside every read root. That is correct, and it stays.
  - A rule that allowed a read whenever the path was *named* inside a root, before links were followed, was
    rejected. It would turn any symlink in a shared or downloaded project into a read hole, for example
    `assets/x.png -> ~/.ssh/id_ed25519`.
  - **Access is decided on the resolved path only**, for reads and writes alike. A linked file is readable only when
    its target is inside a read root or a granted location.
  - **Classification** stays as it was: such a file is `external`, listed with its resolved target, and never
    degrades the project.
  - **The refusal is specific.** When the path is named inside a root but leads out of all of them, the error is
    `PERMISSION_DENIED {field: "sandbox", path, resolved, link: true}`, naming the target and how to grant it (a
    read root for the target's folder). `PathPolicy::namedInside` detects this case, and is never used to grant
    access.
  - **An `asset://project/` id never resolves through a link out of `assets/`.** Whatever the read roots say, the
    refusal is `PERMISSION_DENIED {field: sandbox, path, resolved, link: true}`, naming the target. The file stays
    readable by its path, under the rule above, and is classified `external`.
    - This keeps the old guarantee that an id never names a file outside the store
      (`test_api_assets.cpp`, "An asset id cannot leave the project's assets folder").
    - It gives the specific link refusal instead of a generic one.
  - **Worktrees and the owner's Neon Dreams cast** are fixed with a read root, or a grant (slice 5), for the real
    target folder. The policy does not change.
  - Test (`test_api_asset_root.cpp`, the link case):
    - the linked file is refused without a grant, with a message naming its target;
    - it is allowed once its target folder is a read root;
    - a link to a dotfile in a home-like folder is refused even then;
    - a write through a link is refused, and a `..` climb is refused.
  - The rule goes to 113 for a security read before it merges, as slice 5 does.
- **113's security read of a65e4a2cc (2026-12-01): fixes.** The write side (1, and the atomic writers) went to
  main first as the write hardening above; this slice keeps the read side and save_as.
  1. **No write through a link** (HIGH). `weakly_canonical` keeps a dangling leaf link's own path, so the canonical
     containment test passed, and `open()` would have created the file at the link's target. The same hole was on
     main. `forWrite` now refuses any path with a symbolic link below its root, whether the leaf (dangling or not)
     or an intermediate folder (`linkBelowRoot`): `PERMISSION_DENIED {field: "sandbox", link: true, resolved}`.
     - Writers that publish by writing a temporary file and renaming it (the manifest, `copyIntoProject`) replace
       a link and never follow it.
     - Render outputs and document saves reach disk only through `forWrite`.
  2. **`project.save_as` copies content only from where the session may read** (MEDIUM). `folderCopies` skips
     symlinks and anything `forRead` refuses, and reports them in a new `notCopied[]`, with the count in the
     summary. They are never materialised in the new folder.
  3. **Also fixed:**
     - The dedupe walks in `asset.import` and `audio.import_stem` skip links the session may not read.
     - A dangling link out and an existing link out get the same refusal (`leadsTo` follows leaf links by hand),
       so there is no existence oracle outside the roots.
     - `forRead` returns the path it judged (canonical, after links), so the caller opens what was checked.
       `assetIdFor` re-spells a canonical file under the project folder (`/var` versus `/private/var`).
  4. **Follow-ups, not in this slice:**
     - `Engine::bundleInto`'s sidecar copies (113's item 7).
     - How the engine's own scene loading treats a file reached through a link out (113's item 3). The owner holds
       that decision.
  - Tests in `test_api_asset_root.cpp`:
    - writes through a dangling leaf link, through an intermediate-folder link, and through an existing link out
      are refused, and nothing is created outside;
    - a dangling link out and an existing one get the same read refusal;
    - `save_as` leaves a link to a secret behind, in `notCopied[]`, and copies no content.
- Still to come in slice 2b: the scene document's node assets in the same lists, the asset records' `scope`,
  `path`, `present`, `bytes` and `sha256`, and paging on `asset.list` and `asset.search`.
- Tests: `tests/unit/test_api_asset_root.cpp` (classification through a symlinked folder; external and unmanaged
  audio clips that do not degrade).

## The owner's rulings on files outside the project (2026-12-01)
- **Ask first.** The engine does not load External-scope files, including links that resolve outside the project,
  until the user grants that folder. The project then shows "N files outside the project" with a one-click action.
- **The prompt.** The primary action is **Copy into project** (`project.localize_assets`). The secondary action is
  **Allow this folder**, a `Folder` grant for that folder (slice 5).
- **Direction.** Projects should eventually never reference outside or symlinked resources at all. External
  references are a migration state, not a feature to grow. New features should not add ways to make them.
- **Where it lands.** Engine-side loading enforcement and the prompt are part of slice 5, the grants. This needs
  localize (slice 4) first, because the primary action has to work before the prompt can offer it.

## Slices to come
2. `PathPolicy::classify`, then the `external[]` and `unmanaged[]` reports and the asset records' `scope`, `path`,
   `present`, `bytes` and `sha256`. `asset.list` and `asset.search` get paging (`after`, `limit`, `next`,
   `totalVisible`), and `project.refresh_assets` is added.
3. Import gets `mode` (`copy` or `reference`), and audio imports get `dest` (`audio` or `assets`; the default stays
   `audio`).
4. `project.create {from, routes}`, `project.save_as` reporting `copied[]` and `external[]`, `project.validate`
   findings, and `project.localize_assets` (one transaction).
5. Grants and outside files. This is the separate commit for 113's review.
   - Write grants: `api::WriteGrant`, `GrantSource`, `EngineHost::grantWriteRoot`, and containment (§11).
   - Folder read grants.
   - The owner's "Ask first": the engine's loaders skip External files, and report them as `blocked` in the
     report, until their folder is granted.
   - The prompt's two actions: Copy into project (localize), and Allow this folder (a grant).
