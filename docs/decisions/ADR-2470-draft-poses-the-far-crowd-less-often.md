# ADR-2470: Draft poses the far crowd less often and does not draw it beyond 300 m

- Status: Accepted (2026-12-11), eng/115-draft-crowd-lod
- Code: `src/scene/detail_limits.hpp` (`DraftCrowd`), `src/scene/animation.{hpp,cpp}` (`updateRigs`, `SkinnedRig::draftHeldAt`),
  `src/rendering/scene_renderer.cpp` (the camera-pass skip, the state-report text), `src/app/application.cpp` (the per-frame
  limits), `docs/help/reference-command-line.md` (`AVGEN_DRAFT_CROWD_OFF`)
- Tests: `tests/unit/test_skeleton.cpp` (`[adr2470]`), `tests/rendering/test_draft_view_gpu.cpp`
- Builds on: ADR-2200 (Draft treatments), ADR-2201 (the crowd casts no shadow in Draft), ADR-186/191/1094 (detail limits)

## Decision

When the view is Draft and the crowd's treatment is Reduced, and the limits are not lifted (offline), the crowd is cheaper in two ways:

- A rig farther than 25 m from the camera is posed at no more than 15 Hz (on the same time grid, `floor(t*hz)/hz`).
- A rig farther than 300 m is held and its entities are not drawn in the camera pass.

Hero rigs are exempt. Full view and every offline render are unchanged (their hashes match main). A held rig re-poses once on landing after a seek or scrub, so scrubbing never shows a pose from another time.
`AVGEN_DRAFT_CROWD_OFF` turns it off for A/B timing.

The treatment is set by the live editor only (`runLive`): `avgen --headless --render --view draft` builds its limits from the offline tier and does not take it, so a Draft render is byte-identical with and without this change by design. Check it live (`--view draft`, with and without `AVGEN_DRAFT_CROWD_OFF`), not with a render. Separately, an offline Full render of Neon Dreams is not run-to-run deterministic on main itself (measured 2026-12-11: single frames differ between runs of the same binary, on main and on this branch alike), so a one-run md5 comparison of that scene can differ without a code change.

## Measured against the target

The plan's target was -3 ms GPU and -6 ms CPU on Neon Dreams' band view. It is missed on CPU and the frame time does not move:

| arm | engine.update | render.record | gpu.submit | frame |
|---|---|---|---|---|
| A1 parked | 9.4 to 9.6 | 11.5 to 9.0 | 8.4 to 6.3 | 33.3 to 33.4 (vsync) |
| A2 playing | 20.6 to 19.0 | unchanged | unchanged | 56.7 to 56.2 |
| A3 playing | 20.5 to 17.7 | unchanged | unchanged | 35.9 to 34.5 |

That is -1.6 to -2.8 ms on update, about -2.4 ms record and -2.1 ms submit parked. The arms are vsync-capped or GPU-bound, so more CPU cut would not show; impostors were not built. Stills at five views and the close crowd look the same on and off.
