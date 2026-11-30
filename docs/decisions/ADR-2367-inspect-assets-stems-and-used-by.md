# ADR-2367: Inspect's assets, asset detail, stems and used-by

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), Phase D1 (A3 sections 4.3, 4.5, 4.6; the 115 asset-root contract)

## Decision

- **Asset browser** (bottom, "Assets"): `asset.list {limit: 200, query}` on another project, on a search change
  (debounced) and on Refresh; never on a click. Scopes "This project" (`source == project`) and "All visible". The
  count says what it is: "200 of 1,842 (refine the search)", and "Paging past the first 200: not in this build".
  Programme 115's asset-root fields (`scope`, `present`, `bytes`, `sha256` per record, paging) are bound by field
  presence: shown when a record carries them, "not in this build" until then. Never invented.
- **A click opens the detail; it never loads anything.** The legacy Assets panel is unchanged (it retires in G).
- **Asset detail** (in the inspector), from `asset.get`: id, path, kind, ownership; for a project asset its manifest
  (size, sha256, the authoring tool and file); for a model its import summary (triangles, meshes, materials by name,
  "rig joints, ancestors included", clips with durations, bounds, warnings). Not-yet facts are "not in this build"
  lines: the hierarchy, skins and material slots (E18), the image or audio header (E19), the preview (E23). A file with
  no manifest entry says "external: no import record", not empty facts.
- **Used-by**, the gated fallback: one `document.get {document: scene}` per scene revision, only while an asset detail
  is open, never during a show; `nodes[].asset` resolved against the project folder and compared, weakly canonical
  (a symlinked asset folder still matches), with the asset's path. "Select all users" makes them THE selection and
  keeps the asset open; a row selects and frames its node. Deleted when `scene.find_nodes {asset}` exists (U-A3-1).
- **Stems** (bottom, "Stems"): `audio.list_stems` facts, read-only, with each stem's live level from `signal.list`
  (`stem.<key>.level`, else its first continuous signal) at 10 Hz while shown. A stem row is an inspector subject.
