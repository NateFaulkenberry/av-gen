# ADR-2365: the Inspect workspace, scene half: outline, inspector frame, viewport, and no writes

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), Phase D1 (plan section 5.3; A3 sections 4.2-4.5; decision O5)

## Context

Inspect is the place to answer "what is in my project, and what is that?" without changing anything. The legacy World
panel answers it badly at Neon Dreams scale: a flat list of 1,281 nodes drawn every frame, and an Inspector that
walks 75,025 parameters twice a frame and mixes inspecting with editing.

## Decision

`src/ui/inspect/` (A3's module), drawn into the shell's `ws/inspect` dock tree:

- **Outline** (left): built client-side from `scene.get_summary`'s `parent` fields (`OutlineTree`, ImGui-free).
  Collapsed by default; a parent with more than 50 children opens a page of 50 at a time ("Show 50 more of N").
  Rows are virtualised (`ImGuiListClipper`). Search filters names client-side, flat, with each match's breadcrumb;
  kind chips filter by the kinds present. A node that names a missing parent, or closes a cycle, is a root. Below the
  objects: lights (`lighting.list`; derived ecology and rig lights shown read-only), cameras (Studio's rigs), the
  environment and the stems. Plain click replaces, Shift adds, Cmd toggles; a selection made elsewhere is revealed and
  scrolled to.
- **Inspector frame** (right), read-only (O5: A5's editable sections mount below it in Phase E): the header from the
  summary at once (name, kind, parent breadcrumb, hidden); Facts from `scene.get_node` (transform as text, emissive,
  roughness, material parts, parameter count, the asset, resolved by `asset.get` and opened as a subject with one
  click); Materials (`material.list {node}`); Driven by (`modulation.list`, filtered client-side to the node's
  `nodes/<name>/` prefix, because the tool's `target` matches one exact path). "Where in frame?" makes one
  `render.probe {node, width, height}` and outlines its rectangle on the viewport. Handoffs: Edit (a disabled stub
  until Phase E, saying why), Ask the art agent (Create's composer gets the reference: node, asset id, authoring
  source), Reveal file (the parent folder; logged only under a capture or a ui-script), Copy id.
- **Viewport**: the same canvas, picking and camera as Advanced, in its own window. The toolbar is Studio-owned: the
  viewpoint menu (Editor viewpoint, Film camera, Through ▸ rigs) and Frame (F) / Frame all (Shift-F). Nothing calls
  `camera.set` or `camera.frame_node`.
- **No writes.** While Inspect is the workspace the world editor is `readOnly`: no gizmo, no placement, and its writing
  edit actions (Cut, Paste, Duplicate, Delete) are refused; Copy and the selection actions stay; its tool keys are off
  except F and Shift-F. A navigation gesture or F while the canvas shows the film switches to the editor viewpoint
  first (from the frame on screen); while an output forces the film, `setViewportPose` refuses rather than write
  `camera/*`. Undo and Redo stay the edit system's.

## Consequences

- Shift-F (frame everything) is new for every workspace.
- Cameras in the outline come from Studio's composition read until `camera.list` exists (U-A3-2).
- Known limit: a box selection still works in Inspect (it is a selection, not a write).
