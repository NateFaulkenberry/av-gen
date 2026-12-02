# ADR-2235: An offline range render pre-rolls the clouds' temporal history

- **Status:** Accepted (2026-12-01).
  - Programme 115 raster item R4, option A. Agent 2, on `eng/115-r4-cloud-preroll`.
  - The coordinator approved A and E. E is ADR-2238. B and D are not pursued. F (the constant residual) goes to Agent 4.
- **Amends:** ADR-1932 (the render job's temporal pre-roll), which covered only the scene's feedback ring.
- **Code:**
  - `scene::Clouds::historyPreRollFrames()` (`src/scene/clouds.{hpp,cpp}`).
  - `app::RenderJob::temporalPreRoll()` (`src/app/render_job.cpp`).
- **Tests:** `tests/rendering/test_cloud_preroll_gpu.cpp` (`[adr2235]`).
- **Evidence:** `11-stage-b/02-volumetrics/08-r4-cloud-particle-history/VERDICT.md`.

## Problem

**The defect.** The clouds' resolve (`shaders/clouds_resolve.wgsl`) blends each frame's jittered march into an
accumulated history. The blend weight is `clouds.temporal`, 0.85 by default, with ADR-2111's variance clip. A range
render that started mid-film began with no history. Its first frames were therefore one jittered march each: noisier
clouds than the same frames in a render from 0.

**The measurement.** On Neon Dreams' reveal, a one-frame range compared with the full render:
- differed in 78% of pixels, with an MAE of 9.7;
- with the clouds' history off, the MAE fell to 5.35. The clouds were about half of the difference.

A 5-second head start removed the cloud difference completely, because 0.85^150 is effectively zero.

**Why R3's fix doesn't apply.** Making the clouds stateless offline, as R3 did for AO, would need roughly 6× the
march to match the converged noise. The clouds are about 60% of Neon Dreams' offline frame (280–320 ms). The owner's
no-slowdown rule excludes that.

## Decision

1. **The render job plays the clouds' history in before a range.**
   - `temporalPreRoll()` plays max(ring, clouds) frames before a range that starts after 0.
   - "ring" is ADR-1932's ring layers × capture stride.
   - "clouds" is `Clouds::historyPreRollFrames()`, the smallest N for which temporal^N < 1/1024:
     - the renderer's clamp of the weight to 0.97 applies here too;
     - 43 frames at 0.85;
     - 0 when the clouds are inactive or carry no history.
2. **What the frames buy.** After the pre-roll the history differs from a render-from-0's by at most a quarter of an
   8-bit level. The same frames also give motion blur its previous camera, so the range's first frame is no longer
   drawn as a cut (ADR-912).
3. **"Within 1 level" is the accepted standard for the clouds' contribution.**
   - An exponential blend is never bit-exact after a finite pre-roll.
   - The coordinator accepted 1 level as the standard. It is not a look change.
   - The test asserts that bound explicitly, and for the clouds only.
   - The same sky with the history off must still match the full render exactly. Everything else in a range-vs-full
     comparison stays exact.

## Consequences

**Cost.** About 43 frames, once per range start. The same applies once per `render.capture {history: seek}`, which
goes through the same pre-roll. On Neon Dreams that is roughly 15–20 s per range or capture. Per-frame cost is
unchanged.

**Byte-identity.** These are unchanged:
- scenes without clouds;
- clouds with `temporal` 0;
- renders that start at 0;
- `history: play` captures.

**Output changes by design.** Every mid-film range of a scene with clouds changes: Neon Dreams' regression ranges do.
The first frames now carry the history a render from 0 had.

**Not covered here.**
- The fireworks that a range starting at a burst does not have. That is ADR-2238 (E).
- The constant ~0.9% residual from the engine's seek≠play family. That is F, with Agent 4.
