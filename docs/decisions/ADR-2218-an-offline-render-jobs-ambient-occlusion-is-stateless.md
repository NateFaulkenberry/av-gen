# ADR-2218: An offline render job's ambient occlusion is stateless

- **Status:** Accepted (2026-11-29). Programme 115 raster item R3, Agent 2, on `eng/115-ao-stateless`. The owner chose
  option A.
- **ADR number:** 2218. It was planned for "session exposure" (STAGE-A-PLAN §6). Session exposure moves to ADR-2238,
  from the orchestrator's reserve.
- **Amends:**
  - ADR-034 (GTAO);
  - ADR-035 (a tier scales history lengths; no tier changes here, the render job overrides the length to 0);
  - ADR-1932 (the render job's temporal pre-roll, which never covered the renderer's own history).
- **Code:**
  - `SceneRenderer::offlineDeliverable` (set by `app::RenderJob`, ADR-2255), which hands AO a history length of 0
    (`scene_renderer.cpp`);
  - `QualitySettings::aoHistoryFrames` (0 means stateless) and the diagnostic `aoHistoryInRenders` (the `aohistory64`
    reference arm);
  - `AoRenderer::update` (`ao_renderer.cpp`);
  - `spatialResolve` and `fs_temporal` (`shaders/gtao.wgsl`).
- **Tests:**
  - `tests/rendering/test_ao_prepass_normals_gpu.cpp` (`[adr2218]`): a deliverable's played and fresh renderers give
    identical occlusion at Offline and at High; the control is that a live renderer's played and fresh renderers
    differ, at Realtime and at Offline;
  - `tests/rendering/test_headless_paths_gpu.cpp` (`[adr2218]`): play equals seek for crowd e01, integration e01 and the
    lighting and shadow labs; a mid-film range equals the full render's frame through the `--render` path at each
    project's own tier, on the lighting, shadow and crowd fixtures, and once at High.
- **Evidence:** `11-stage-b/02-volumetrics/04-r3-seekplay/VERDICT.md`.

## Problem

An offline range render that starts mid-film did not deliver the full render's frame. The owner relies on that for
offline output. The bisect is in VERDICT.md: one binary, one hold, last-frame md5s plus pixel diffs.

**Mid-film range against the full render:**

| Fixture | Pixels that differ | Max difference |
|---|---|---|
| Lighting lab | 0.92% | 6 |
| Shadow lab | 2.61% | 12 |
| Crowd e01 | 0.095% | 7 |

**A one-frame seek against the full render:**

| Fixture | Pixels that differ | Max difference |
|---|---|---|
| Lighting lab | 2.71% | 43 |
| Shadow lab | 6.07% | 45 |

**What isolated the cause:**
- With `--disable ao`, every path was byte-identical.
- Disabling shadows or post changed nothing.
- `--particle-warmup` changed nothing.

The cause was GTAO's temporal accumulation: an exponential blend with a neighbourhood clamp (`fs_temporal`). The
render job's pre-roll (ADR-1932) refills only the scene's feedback ring, and the pipeline warm-up (ADR-398) uses a
throwaway renderer, so neither rebuilt it. No finite pre-roll could. An exponential blend is never independent of its
history, and a 15-frame head start only shrank the difference.

The crowd's seek≠play is the same defect. Agent 3 showed the crowd's state and rig palettes are identical after a play
and after a seek.

## Decision

1. **An offline render job's AO is stateless, whatever its tier.**
   - The switch is the render job, not the tier. An owner's project may set `render.tier`, and `--render --tier` and
     `render.start {tier}` override it. A renderer that draws an offline deliverable (`app::RenderJob` sets
     `offlineDeliverable`, ADR-2255; that covers `avgen --render`, `render.start`, `render.capture` and the queue)
     hands AO a history length of 0.
   - **Tiers in use today:** `RenderSettings::tier` defaults to `"offline"` (`src/app/render_settings.hpp:113`). The
     project's `render.tier` is read at `render_settings.cpp:419`. `--tier` overrides it at `application.cpp:6784-6786`,
     and `render.start`'s `tier` overrides it at `offline_render.cpp:195-197` (`render_tools.cpp:203`). Neon Dreams,
     Rainbow World (both projects), Feline Footwear (HD and 4K) and Glowmere Valley 2 and 3 set no tier or set
     `offline`, so they render at Offline. The switch does not depend on that.
   - `fs_temporal` reads no history.
   - It resolves the raw occlusion over a depth-aware 5×5 neighbourhood instead. A tap counts only when it passes the
     history path's own same-surface test (depth within 6% or the thickness).
   - Visibility is averaged. Bent normals are decoded, summed, renormalised and re-encoded.
2. **The sample pattern is fixed when stateless.**
   - The interleaved-gradient-noise offset is 0, not the timeline frame's.
   - With nothing to accumulate, a pattern that moved every frame would only shimmer. This is the same choice as
     ADR-2212's fixed stratified volumetric samples.
3. **The budget goes into the spatial pass, and the slice count is unchanged.**
   - Offline is still 6 slices × 12 steps at full resolution.
   - The resolve reads 25 raw taps in place of the temporal pass's 9 neighbourhood taps plus one history tap.
   - The owner's rule is no noticeable slowdown: ≤5% of Neon Dreams' offline frame and ≤10% on any scene. Raising the
     slice count is not affordable inside that (see the spike in the merge note), and the 5×5 resolve gives each pixel
     6 × 25 = 150 effective directions against the converged history's 6 × 16 = 96.
4. **The live view and the editor keep their history at every tier.**
   - Preview, Realtime, High and Offline still accumulate 6, 8, 12 and 16 frames outside a render job.
   - A live renderer's played and fresh frames still differ. That is by design, and it is the tests' control.
   - The coordinator's offline rule is asserted through the render job at each project's tier, and at High.

## Consequences

**What changes in output:**
- Offline output changes wherever AO is on. The occlusion is the spatial resolve of one frame, not 16 frames of
  history, so md5s move by design.
- The owner signs off the look on before/after stills: Neon Dreams' five views plus Liminal and Cel Dream.
- Anything with AO off, and the live view and the editor at every tier, are byte-identical.

**What the change makes possible:**
- A seek, a play, a range render and a full render deliver the same offline frame, at any tier.
- `render.capture {history: seek}` equals `{history: play}`. The lab runner's play-from-0 workaround for
  the lighting, shadow, crowd and integration labs can go.
- The crowd and integration play-equals-seek cases are no longer hidden.

**Rejected:**
- **B, a finite-window history plus a matching pre-roll.** It is exact, but it adds a ring and a pre-roll to every
  range, and it changes live.
- **C, rendering every range from 0.** It is exact, but costs O(t). It remains the fallback if A cannot meet the cost
  rule.
- **Accepting the difference.** The coordinator's offline rule rules it out.
