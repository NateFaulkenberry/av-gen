# ADR-2173: an import never writes over a different file of the same name; asset.get resolves directly

- Status: Accepted (2026-11-26), eng/engine-api-api3 (Engine API level 3 batch, phase A; S8 gaps 4 and 11,
  05-ui-readiness/03-asset-inspection.md D3, D5 and G3)
- Code: `ai/engine_tools.cpp` (`asset.import`'s `ifExists` and the dependency check; `asset.get`),
  `assets/asset_catalog.{hpp,cpp}` (`recordForFile`, `makeRecord` shared with `catalogAssets`)
- Tests: `tests/unit/test_api_level3.cpp` (`[adr2173]`), `tests/unit/test_api_session.cpp` (the compensation case)

## Context

S8 round 2 re-imported a revised `fins_glow.glb`: `duplicate: false`, `warnings: []`, and the project's copy was
replaced under the same id. Nothing said a different file had been there, nodes built from that id silently got
other bytes (or kept the cached old ones until a rebuild), and a rollback could not restore it. The same flat copy
let two `.gltf` files that share a sidecar name overwrite each other (D3).

`asset.get` walked the whole catalogue (read roots plus the project folder, capped at 2,000 records) and compared
each with `fs::equivalent`: a real file past the cap, such as a project under a read root full of render frames
(S8's case, D5), was `NOT_FOUND`.

## Decision

1. **`asset.import {ifExists: "refuse" | "version"}`**, default `refuse`. The same bytes anywhere in the project's
   assets are still a duplicate (unchanged). A different file at the target name is refused with `CONFLICT`,
   `details {id, path, existingSha256, sha256}`, and nothing is written. `version` imports it beside the old one
   as `<stem>-<n><ext>` (the first free n from 2, the stems' rule, ADR-2158), a new asset with its own id, and the
   result's `versionOf` names the old id. Nodes keep the old id until a patch points them at the new one.
2. **A glTF dependency never replaces a different file** of its name, whatever `ifExists` says (its URIs fix the
   names): `CONFLICT`, recovery "export as GLB". A dependency with the same bytes is shared and recorded as a use.
3. **`asset.get` resolves the id or path** (`PathPolicy::forRead`) and classifies that one file with the
   catalogue's own record builder (`assets::recordForFile`, the same `makeRecord` the walk uses). No walk.
   `NOT_FOUND` means no file; a file of a kind the catalogue does not list is `UNSUPPORTED`.

## Alternatives considered

- **Replace in place (`ifExists: "replace"`).** Rejected for now: the asset registry caches the decoded model by
  path, so every node made from the id would keep the old geometry until a rebuild, and a rollback cannot restore
  the overwritten bytes. Versioning makes the change explicit and reversible.
- **Raise the catalogue cap.** Rejected: any cap is a cliff, and `asset.get` names one file.

## Consequences

- A client that re-imported revised files under the same name now gets `CONFLICT` (a behavioural break, in the
  migration notes). Measured with the S7 package against this branch: `success, duplicate=False` before, `CONFLICT`
  after; `asset.get` with 2,001 files in the read root `NOT_FOUND` before, found after.
- `asset.import`'s `type` keeps the folder vocabulary (`models`) while `asset.get` says `model` (D7): changing a value
  set is a break with no client asking for it; documented in the audit, left.
