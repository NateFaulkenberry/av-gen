# ADR-2255: traced-opaque mode is refused outside an offline deliverable

- Status: Accepted (2026-11-27), eng/hybrid-rt (Hybrid RT H3.2; binding condition 2)
- Code: `rendering/scene_renderer.hpp` (`setOfflineDeliverable`, `tracedOpaqueRefusal`),
  `rendering/scene_renderer_traced.cpp`, `app/render_job.cpp`
- Tests: `tests/rendering/test_traced_opaque_gpu.cpp` (`[adr2255]`)

## Decision

- A renderer takes a traced frame only when its host has said it draws an offline deliverable
  (`setOfflineDeliverable(true)`). `app::RenderJob` says so; the live view, a show, the editor and Studio's interactive
  renderer never do. Anything else that hands a renderer a traced frame gets an error with the reason -- the frame
  cannot wait seconds for a CPU trace, and a trace made for one frame would be shown against the next -- and the frame
  is never silently dropped or drawn.
- The flag changes no pixel on its own (tested by hash).
- **The Draft view.** Agent 1's `ViewMode` (ADR-2200) is on `eng/115-draft-renderer`, unmerged. When this branch
  rebases onto it, `tracedOpaqueRefusal` adds the second reason: a view mode that is not Full.
