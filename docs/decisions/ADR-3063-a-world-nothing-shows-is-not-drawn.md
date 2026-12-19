# ADR-3063: the editor does not draw a world that nothing shows

Status: accepted (2026-12-18), eng/project-loading

Builds on ADR-364 (the viewport policy), ADR-2424 (Perform's preview), ADR-1026 (projection).

## Context

Opening Neon Dreams from Home lands in Overview, which has no canvas. The editor drew the world anyway, at the window's
full size because no canvas gave it a smaller one (5120x2754 on the owner's display), into a texture nothing displayed.
Those were the frames that hung the GPU (ADR-3060).

## Decision

1. `viewportPolicyFor` takes `watched`; an unwatched world is not drawn. The interface is always drawn (ADR-364's rule).
2. The world is watched when, in this frame's UI, a canvas was laid out (`ControlPanel::canvasDrawnThisFrame`, stamped
   with ImGui's frame count by both canvas windows), Perform drew its preview, an output or the projector is open, or a
   share is publishing. The UI is laid out before the frame records, so this is the frame's own answer, not last frame's.
3. The edges are logged once each. On the way back the renderer's temporal history is reset (it is of the frame before
   the gap). `AVGEN_UNWATCHED_DRAW=1` is the A/B arm.

## Consequences

Overview and Home cost the GPU only the interface. The engine still runs (time, audio, simulation); the renderer's own
GPU-side state (particles, cloud history) waits, as it does while ADR-364 suspends the viewport for a render.
