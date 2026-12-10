# ADR-2465: Parameters, Environment, Lights and Control are retired (G-3)

- Status: Accepted (2026-12-10), ui/114-g3-retire-panels
- Code: `src/ui/editor_layout.cpp` (four registry entries gone, the table is 16), `src/ui/control_panel.{hpp,cpp}`
  (`drawParameters`, `drawTransport`, `drawResponse` and the performance summary are gone; the summary's counts moved to
  `drawPerformanceDetail`, drawn by the Performance panel; Master gain moved to Modulation's Routes tab),
  `src/ui/environment_panel.*`, `src/ui/lights_panel.*` and `src/ui/lights_panel_logic.*` (deleted), `src/ui/world_panel.cpp`
  (Give this group a wind body), `src/ui/edit/{inspector_sections,audio_logic}.*`, `src/ui/workspace/{edit_inspector,edit_audio_tab}.cpp`,
  `src/ai/engine_tools.cpp` (`audio.get_analysis` says which meter values were detected), `src/ui/ui_logic.hpp`
- Tests: `tests/unit/test_retired_panels.cpp`, `tests/unit/test_editor_layout.cpp`, `tests/unit/test_light_pick.cpp` (the picking
  cases of the deleted Lights panel test), `tests/unit/test_ui_audio_timeline_logic.cpp`, `tests/integration/test_musical_time.cpp`
- Builds on: ADR-2422 (Edit's inspector sections and the parity checklists), ADR-2462 (Camera direction, effects, render rows),
  ADR-2398 (the retired-symbols test)

## Decision

Edit's inspector and search, its Environment, Light and Camera sections, the transport strip, Modulation and the status
bar do the work of four Advanced panels, so they go outright: no alias, no hidden panel. Each control was checked against
a list before its panel was deleted (the review folder's `PARITY.md`, and `docs/development/studio-parity-environment-lights-parameters.md`).

| Retired | Now |
|---|---|
| Parameters | Edit's search box, **Browse every value by group**, and the sections' own rows (value, modulated value, key dot, reset, Add key, MIDI Learn, route badge). The camera's ignored-value marker and its fix now also show on a camera value reached by search |
| Environment | Edit's Environment section, with a **Fog colour** row (the one control the old panel never had and the Parameters list did). **Give this group a wind body** moved to the World panel's Inspector, for the selected group |
| Lights | Edit's Light section and its Add, Duplicate, Remove and Rename; a light's effect stack (ADR-2462) |
| Control: Transport | The Edit transport strip; the file name is in Edit's Audio tab; the live input device is in Show setup |
| Control: Response | Edit's Modulation tab for the routes; **Master gain** is on the Modulation panel's Routes tab |
| Control: Performance summary | The status bar's frame-rate popover (frame, CPU, GPU, canvas, geometry, adapter) and the Performance panel, which now also lists the counts the summary alone had (GPU procedural memory, audio fields, simulation, analysis and modulation microseconds, culling, SDF and particle detail, the selected renderer diagnostic); the Render scale slider is in Settings |

Also in Edit, because the old Parameters list showed it: the meter line on the Audio tab ("meter 4 beats a bar, 8-bar phrases
(detected), downbeat on beat 1 (not detected)"), from `audio.get_analysis`'s `musical` block, which now says which of the
two came from the analysis. A directional light's "position does not shade" note is on its Placement rows.

## What was not retired, and why

Cameras and Auto-director stay. Edit's Camera section covers the film's own camera, its Direction settings and its shot
spans, but not the camera library (add and delete a camera, look through, place at the viewport, lens and follow rigs, which
cameras the Auto-director may use, cut to one at the playhead), nor the Auto-director's Discard Director's Cut, its per-section
Song freedom with what the last cut made of each section, its summary of what the cut does, and its re-cut when a setting
changes while the director steers. Each is a control with no other home; their `whyItStays` says so.

## Accepted changes

- The authoring layer (Beginner, Intermediate, Advanced) filtered the Parameters list; it now filters the World panel's
  Inspector only, and Edit lists every exposed value.
- A sub-group's `(off)` header mark and the terrain hints under Follow ground and Pool in valleys are not drawn; the greyed
  rows and a fixed note say the same.
- The Parameters panel's link to its Help page is gone with the panel; Help is in the Help menu.
