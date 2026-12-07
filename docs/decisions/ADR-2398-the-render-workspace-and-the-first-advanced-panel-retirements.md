# ADR-2398: the Render workspace, and the first Advanced panel retirements

- Status: Accepted (2026-12-07), ui/114-e-render
- Code: `src/ui/workspace/render_logic.*` (the form, queue, job rows, output rows), `render_workspace.*` (the window),
  `src/ui/shell/status_logic.cpp` (`jobTarget`), `src/ui/editor_layout.*` (`whyItStays`), `src/app/application.cpp`
  (the wiring, and the retirements).
- Tests: `tests/unit/test_render_logic.cpp`, `test_editor_layout.cpp`, `test_retired_panels.cpp`,
  `test_ui_write_guard.cpp`.

## Context

Plan E-11, G-1 and G-2 of the Phase E, F and G plan (owner decisions of 2026-12-07: Q2 keeps the pure path trace in
Advanced > Render; the owner's rule retires only the Advanced panels the overhaul made redundant).

## Decision

**The Render workspace** is three docked windows in `ws/render`: Settings, Jobs and Outputs.

- Settings builds `render.start`'s arguments from a form (`buildStartRequest`): range (the song or custom), size and
  rate, output (PNG, EXR, video) and path, renderer, camera, tier and pre-roll. Raster and Hybrid only. Hybrid's
  samples, bounces and denoise come from `render.renderers`. Anything the person leaves unset is not sent, so the
  project's size, rate, tier and trace block apply. A pure path trace is not a job, so the workspace shows "Path trace:
  Advanced > Render" with a button that opens that panel (Q2).
- Codec, quality, supersample and AOVs are shown read-only with "Edit in Advanced", because the project cannot be
  written for them until E1 lands.
- Jobs lists the one `JobFeed` list (unfinished first, then the ended, newest first). Held and waiting are states.
  Cancel (`job.cancel`) is offered only for the operator session's own jobs: that session's table is the only one the
  call reaches. The assistant's jobs say "Stop it in Create"; the Render panel's say "Cancel it in Advanced > Render".
- The queue is the UI's until U-15 (no held submit in the engine): entries are submitted one at a time, when nothing
  this session rendered is unfinished, no submit is on its way, and `render.start`'s gate is open. A submit's job id is
  waited for in the jobs list before the next entry (the feed re-lists a table four times a second).
- Outputs come from `output.list` under the project folder: current or older version (from the output's recorded
  provenance; none recorded is neither), Reveal, Copy path, and Review, which opens Create's compare viewer with the
  output as A and the newest still of the other standing as B.
- `jobTarget` sends every non-assistant job to Render. The workspace does not draw the Framed viewport yet: the one
  canvas window is docked by name in Inspect's tree, and a second tree cannot claim it without a per-workspace canvas.

**G-1 retires AI Assistant, Assets and the docked Settings.** Create is the assistant; Inspect > Assets lists the
project's assets (its "Open" replaced the open scene: a hazard, dropped); the shell's Settings window draws the same
body from every workspace. Deleted with them: `ui/ai_panel.*`, `app/asset_browser.*`, its test, the `ControlPanel`
members they used and the host wiring. `ai_panel_logic.hpp` stays (Create's thread uses it) and so does
`SettingsPanel` (the shell draws it). No alias, no hidden flag: a saved layout naming a retired panel is ignored by
`EditorLayout::slot` as before. The File menu's "Settings..." and Create's "Open Settings" now open the shell's window.

**G-2 puts the reason in the registry.** `EditorPanel::whyItStays` is one sentence per surviving panel, shown in the
View menu's tooltip ("Stays in Advanced: ...") and the palette's row tooltip. A test requires every panel to have one,
and that no two are the same.

## Consequences

The Render panel in Advanced stays (the path trace, and the codec settings until E1). Retiring it is G-4. Review needs
Create's `output.list` to know the cards, which it refreshes every 15 s and when a job ends. A capture of a started
render needs a GPU: `--capture-ui-open render-start:<start>:<end>`.
