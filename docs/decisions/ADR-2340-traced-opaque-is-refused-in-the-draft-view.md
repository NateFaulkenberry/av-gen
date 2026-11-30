# ADR-2340: traced-opaque mode is refused in the Draft view

- Status: Accepted (2026-11-30), eng/hybrid-rt-draft-refusal (binding condition 2, the Draft half; ADR-2255 did live)
- Code: `rendering/scene_renderer_traced.cpp` (`tracedOpaqueRefusal`), `rendering/scene_renderer.cpp` (the check at
  render)
- Tests: `tests/rendering/test_traced_opaque_gpu.cpp` (`[adr2340]`)

## Decision

- A renderer whose view is not Full (ADR-2200's `ViewMode`) refuses a traced frame. The reason names the view and
  says to switch to Full.
  - Draft draws stand-ins for the heavy features. A traced frame composited under them would be neither the Draft
    view nor the deliverable.
- The check runs both when the frame is handed over and when it is rendered. A view switched to Draft after the
  hand-over still refuses, and the frame is consumed by the refusal, never drawn later.
- Together with ADR-2255 (offline deliverables only), this is binding condition 2 in full: refused in live and in
  Draft, never silently ignored.
