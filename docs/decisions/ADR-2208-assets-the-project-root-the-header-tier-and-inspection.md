# ADR-2208: assets -- the project root, the header tier and inspection

- Status: In progress (2026-12-01). The write hardening below is on main through eng/115-write-hardening. The asset
  root itself (contract 4.1: the root report, classification, import modes, localize, grants) lands in slices on
  eng/115-asset-root, which extend this record.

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
