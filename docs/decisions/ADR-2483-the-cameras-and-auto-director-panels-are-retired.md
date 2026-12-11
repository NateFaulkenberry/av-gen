# ADR-2483: the Cameras and Auto-director panels are retired

- Status: Accepted (2026-12-11), ui/114-g9
- Builds on ADR-2480, ADR-2481, ADR-2482, ADR-2398 (a retired panel leaves nothing behind).
- Code: `src/ui/control_panel.{hpp,cpp}` (`drawCameras`, `drawFollowControls`, `drawSongDirector`, `drawAutoDirector`, the lens-drag capture,
  the panel's selected camera, its director summary and settings pointer, `onMoveViewport`), `src/ui/editor_layout.cpp` (their two entries),
  `src/app/application.cpp` (their callbacks).
- Tests: `tests/unit/test_retired_panels.cpp` (G-7 symbols and `panel("Cameras"` / `panel("Auto-director"`), `tests/unit/test_editor_layout.cpp`.

## Context

Owner decisions D2-D5 (2026-12-11): cut Go to camera, the follow-rig tuning rows, hand-authored camera cuts (Cut to this camera at the
playhead, the camera track list and its x) and per-section Song freedom. What stays has a home (ADR-2480, ADR-2482).

## Decision

Both panels, their layout entries and every callback only they used are deleted. Hand-authored cuts and follow rigs stay in the engine and
in the scene file (GV2 plays 13 saved cuts, GV3 73 and 21 follow rigs); nothing in the editor writes them any more. `scene::followControls()` stays
beside the rig's fields, with its test, as the list of what a follow rig can tune; no panel draws it. The status text that named the
panels now names Camera > Disable Auto-director, Edit's Direction rows and the outline.

## Alternatives considered

Keeping the follow rows in the rig view (+1.0 ed) and the cuts as a list under Shot spans (+1.5 ed): refused by the owner (D3, D4).

## Consequences

The Advanced workspace has 12 panels. Camera cuts and follow settings are edited in the scene file or by `document.patch`.

## Revisit triggers

D6: `camera.direct` tools (Enable, Disable, Resume, Discard) for Claude, later and outside G-9.
