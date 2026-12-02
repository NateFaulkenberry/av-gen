# ADR-2380: the cloud march is amortised in Draft and at the live ladder's Low and Emergency rungs

- Status: Accepted (2026-12-02), eng/115-draft-clouds (115 Draft plan, step 1; `10-draft-diagnosis/PLAN.md`)
- Builds on ADR-2100 (Cloud Environment v2), ADR-2134 (the cloud levers), ADR-2200 (the Draft view), ADR-2202
  (the clouds' Draft treatments; Reduced the default).
- Code: `src/rendering/render_quality.hpp` (`QualitySettings::cloudAmortize`); `src/rendering/cloud_renderer.{hpp,cpp}`
  (`encode`: the half-resolution march, the reuse key, `lastMarchSkipped`); `src/rendering/scene_renderer.cpp`
  (`applyDraftCeilings`: clouds Reduced); `src/app/interactive_resolution.cpp` (`applyStageTwoCeilings`: Low,
  Emergency); `src/rendering/quality_policy.hpp` (the offline promise).
- Tests: `tests/unit/test_cloud_live_quality.cpp` and `tests/rendering/test_draft_view_gpu.cpp` (`[adr2380]`).

## Context

The Draft diagnosis measured Neon Dreams in Full at Emergency with the editor parked at 3600 px: GPU 72.6 ms, of
which the clouds are 31.5 ms. Draft's clouds Reduced (ADR-2202 amendment) still marched every frame at 0.6 of the
authored resolution. A parked editor frame re-marched a cloud that had not changed.

## Decision

1. `QualitySettings::cloudAmortize` (default false). It is set by Draft's clouds Reduced treatment and by the live
   ladder's Low and Emergency rungs, whatever the strategy (a priority ladder included). A base that asked for it keeps
   it at every rung. No tier sets it. A project ceiling or a quality profile is not a rung and never sets it.
   `QualityPolicy::assertOfflineIsUncompromised` refuses it.
2. When it is set, the march runs at half the resolution the levers leave on each axis, which is a quarter of its
   pixels. The floor is 1/16 of the frame. The depth-aware upsample (the composite) is unchanged.
3. The reuse rule. The renderer keys a march on everything it depends on except the scene depth:
   - the cloud uniforms, minus the per-frame jitter, the history weight and the previous camera. The drift's clock is
     in them, so a playing frame always marches;
   - this frame's view-projection;
   - the march's size.

   The first frame with a new key marches, and so do the 8 frames after it while the key holds and history is valid,
   so the temporal resolve settles. After that a frame skips the march and the resolve and composites the cached
   result: the last resolved history slot, or the march target when there is no temporal resolve.
4. The scene depth the march was cut against is not in the key: an edit that moves a building does not change the
   clouds' inputs. So a parked frame still re-marches one frame in 8, and an edit's stale cut lasts at most 8 frames.
5. Nothing is compiled. The skip is a branch, the targets only change size, and Full and offline frames take
   exactly the old path. Leaving amortisation drops the cache.

## Consequences

- Parked Draft and parked Low or Emergency frames cost the composite on 7 of 8 frames. Playing frames cost a quarter
  of the march's pixels. The re-measured bounds, the 8 Full md5 sets, the Draft stills and the live A/B are in the
  gate record: `11-stage-b/01-ui-readiness/13-draft-clouds/`.
- Half resolution softens cloud edges where geometry cuts them. The depth-aware upsample keeps them on the
  geometry's own edge. That is accepted for Draft and for the ladder's two lowest rungs.
