# ADR-2570: the Draft view in Studio: switch, badge, popover, Render this view, held frame

Status: accepted

## Context

The engine half of the Draft view (ADR-2200..2206, 2421, 2470, 2510) was on main with no Studio surface. Phase D2 of the Studio overhaul adds it, binding only to `view.get_state`, `view.set_mode` and `render.capture {camera: "viewport", view: "full", history: "seek"}`.

## Decision

- `src/ui/draft/` holds an ImGui-free logic and model half (tested) and a drawing half. The model reads `view.get_state` once a frame, the only Session read per frame besides `session.info`. The switch, badge and popover are drawn in the viewport overlay Inspect and Edit share; the switch is absent in Perform and disabled, with the engine's reasons, while an output, share or performance mode is open.
- The badge is the engine's `features[]` rows in engine order, `DRAFT`, each row as `label: stand-in text` (or `label: treatment`), then `Clock: <clock>`. The UI adds no words. The engine has no per-row badge string yet, so the rule is the plan's fallback.
- When the engine forces Full for an audience, the chip reads `FULL · <reason>` and stays five seconds after the reason ends.
- Render this view writes `<project>/renders/view/view-NNNN.png` at the canvas aspect, at most 1920 on the long edge. The still is drawn letterboxed over the viewport with `FULL · offline path · N s ago`. It is dropped, not dimmed, on the first frame its key differs (eye/aim 1e-4 m, direction and field of view 0.01 degrees, project or scene revision, time, canvas size, view mode). The file stays an output in Results. A view that changed while the job ran gets no overlay, only a toast.
- After a scrub on a scene with particles the viewport shows `Particles may differ from the render` (`Particles settling` while playing) until playback has covered the longest particle lifetime (ADR-2235).
- Create labels an output whose `provenance.render.view` is `draft`, or whose `final` is false, as DRAFT.
- Held frame (U-11): while the Draft view is parked on a frozen clock, with no job, live input, pointer activity, camera, revision, selection, time, canvas or quality change for eight frames, the scene pass is not recorded and the last image in the final texture is re-presented. Full is never held, so its temporal history keeps converging. `AVGEN_HELD_FRAME_OFF=1` is the A/B arm.

## Consequences

Held-frame state is Studio's own; the engine exposes no "nothing changed" predicate (U-11's engine half), so Studio infers it from the facts above and releases on any of them. Render this view needs a saved project (it writes beside it); the session scratch folder is not reachable through the Session.
