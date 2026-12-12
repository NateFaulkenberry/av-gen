# ADR-2530: the write-hardening follow-ups are done

Status: accepted

## Context

ADR-2208 recorded four follow-ups to its write hardening (no write goes through a symbolic link): the writers that only
tests reach, EXR, `Engine::bundleInto`, and the compensation log's rollback restore. Each still opened its target with
an `ofstream`, a `copy_file` or a fixed temporary name.

## Decision

All four now publish through `api::writeFileAtomic` / `copyFileAtomic` (an exclusive temporary file, then a rename that
replaces a link at the target and never follows it).

- **`params::saveProjectFile`, `Graph::saveFile`, the motion pack's files and `writeMotionDatabase`.** The database's
  fixed `.partial` temporary name is gone: the bytes are assembled in memory and written once.
- **EXR.** `writeExr` and `writeExrLayers` encode in memory (`SaveEXRToMemory`, `SaveEXRImageToMemory`) and write the
  bytes once. The bytes are the ones tinyexr's own file writer produces. `api::publishViaTemp` and its fixed `.stage`
  name had no other user and are deleted.
- **`Engine::bundleInto`.** Its asset copies, glTF sidecars and the inline scene's `composition.json` go through the
  atomic writers. A sidecar that cannot be copied is logged and the bundle goes on, as before; the inline scene's write
  failing fails the bundle.
- **Compensation's rollback restore** writes the previous bytes back atomically, so a link planted at the path since
  the file was recorded is replaced, not written through.

## Consequences

- Tests: `tests/unit/test_api_write_links.cpp` (the three writers, the EXR staging name, the rollback) and
  `tests/integration/test_project_system.cpp` (a bundle over planted links). Each plants a link to a file outside the
  root and checks that file is untouched.
- Output bytes are unchanged.
- The follow-up list in ADR-2208 is closed.
