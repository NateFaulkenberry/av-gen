# ADR-2482: Edit's Camera section shows a camera rig, the outline and the Camera menu carry the camera actions, and a cut is re-cut on request

- Status: Accepted (2026-12-11), ui/114-g9
- Builds on ADR-2480 (the camera tools), ADR-2462 (the Direction rows), ADR-2422 (the Edit inspector sections), ADR-582 (a parked cut).
- Code: `src/ui/workspace/edit_inspector.cpp` (`drawRigView`, `isRigName`), `src/ui/workspace/edit_direction.cpp` (`drawLastCut`, Re-cut),
  `src/ui/inspect/inspect_workspace.cpp` (the Cameras menu, `addCameraAtViewpoint`), `src/ui/session/call_once.hpp`,
  `src/ui/shell/command_table.cpp`, `src/app/application.cpp` (`drawCameraModals`, the Camera commands, File > Auto-director settings).

## Context

G-9 retires the Cameras and Auto-director panels. What survives has to live in Edit, the outline and the Camera menu, under the
camera rule: the camera looks where it travels, so there is no "aim at selection" and no subject picker.

## Decision

- Selecting a camera other than the film's in the outline shows a **camera rig** view in Edit: whether it is live, the scenario it
  watches, lens (one drag, one undo entry), whether the Auto-director may use it, where it stands, and Look through, Place at the
  viewpoint and Delete. Every write is a `camera.set_rig` or `camera.remove` call (ADR-2480).
- The outline's Cameras header has Add camera at the viewpoint; a camera row has Look through, Place at the viewpoint and Delete.
- The Camera menu (and so the palette) gains Add camera at the viewpoint and Discard Director's Cut..., which asks first because
  Resume cannot bring a cut back. File > Auto-director settings... opens Edit on the camera's Direction rows.
- Direction gains a **Last cut (this session)** block (the cut's summary and, in Song mode, what each section made) and, when the
  saved settings differ from the ones the cut was made with, **Settings changed since this cut** with a **Re-cut** button, which is
  Enable Auto-director with the same gate. A setting changed while the director steers never re-cuts by itself (D1, option B).

## Alternatives considered

An automatic re-cut on every settings change (ADR-2480). A subject picker or "aim at selection" in the rig view: refused by the
camera rule.

## Consequences

Re-cut after a setting change costs one click. The rig view reads `camera.get`, so it follows the project revision like the rest of
Edit.

## Revisit triggers

If re-cut time is measured cheap in every mode, an automatic re-cut for edits made in Edit could be reconsidered.
