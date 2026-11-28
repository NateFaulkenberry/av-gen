# ADR-2200: the Draft view is a third axis, and every heavy feature declares what it does in it

- Status: Accepted (2026-11-26), eng/115-draft-renderer (115 programme, Stage B item 1; the editor preview addendum
  `114-studio-ui-overhaul/01-editor-preview-addendum.md` §5.1)
- Code:
  - `src/rendering/draft.hpp`: `ViewMode {Full, Draft}`, `DraftTreatment {Full, Reduced, StandIn, Hidden}`,
    `DraftDeclaration`, `DraftRequest`, `resolveDraftTreatment`, `DraftFeatureState`.
  - `src/rendering/environment_renderer.hpp`: `draftDeclaration()` (pure virtual) and `setDraftTreatment()`.
  - The declarations, next to each feature: `CloudRenderer`, `EcosystemRenderer`, `AstralRenderer` (overrides);
    `VolumeRenderer::draftDeclaration`, `ShadowRenderer::draftDeclaration`,
    `PostProcessor::motionBlurDofDraftDeclaration`, `SkinningRenderer::draftDeclaration` (static).
  - `src/rendering/scene_renderer.{hpp,cpp}`: `setDraft`, `draft`, `viewMode`, `draftDeclarations`, `draftTreatment`,
    `draftState`; `qualitySettings()` is now what was asked for and `effectiveQualitySettings()` what the frame
    draws with (equal in Full).
  - `src/rendering/quality_policy.hpp`: `QualityPolicy::view`; `assertOfflineIsUncompromised` requires Full.
  - `src/app/application.cpp`: `--view full|draft`, `--draft-feature <id>=<treatment>` (the live renderer only).
- Tests: `tests/unit/test_draft_view.cpp`, `tests/rendering/test_draft_view_gpu.cpp` (`[adr2200]`).

## Context

A quality tier may only scale sampling (render_quality.hpp's rule, and the offline assertion rests on it). An editor
view of a heavy scene has to change the picture -- clouds as a flat layer, the crowd casting no shadow -- and say so.
Putting that in the tier table would make the rule untrue, so it is its own axis.

## Decision

1. `ViewMode` is Full everywhere by default. A `RenderJob` builds its own renderer and never sets it; the live
   renderer is switched by `SceneRenderer::setDraft` (today from `--view`; later from `view.set_mode`, after API
   level 3).
2. Every heavy feature declares `{feature, label, defaultTreatment, standIn, supported}` beside its own code. For the
   Environments it is a pure virtual, so a new one cannot compile without it; the other four are listed by
   `SceneRenderer::draftDeclarations`, and a GPU test fails on a missing, malformed or duplicated declaration (A7b).
3. In Draft the renderer resolves each declaration (a supported override, else the default) and applies it:
   - **shadows** Reduced: one cascade, a 1024 atlas, plain filtering, as ceilings on the request; Hidden: no views.
   - **volume** Reduced: the Preview tier's quarter resolution and half the steps; StandIn: the march skipped, the
     analytic height fog left (`height_fog.wgsl` shares the march's profile and is already compiled).
   - **motionBlurDof** Hidden: the two live gates closed. Bloom, grade and FXAA stay Full.
   - **crowd**: Full here; ADR-2201 adds its Reduced treatment.
   - **clouds**: Full here; ADR-2202 adds its stand-in.
   - **ecosystem**, **astral**: Full only, because their cost levers change what they simulate, which Draft may not.
4. Ceilings only lower: a request already below one is kept. In Full no ceiling and no treatment applies, so a Full
   frame is the frame of a renderer that never heard of Draft (A6a; tested by a round trip).
5. `draftState(scene)` is the badge's report: the features the scene uses whose treatment is not Full.
6. `QualityPolicy::view` joins the offline promise.

## Consequences

- The UI shows `draftState` verbatim (after API level 3, through `view.get_state`).
- Agent 2's volumetric lighting and Agent 3's crowd implement this interface; their declarations go in their own
  classes.
- A switch restarts the screen-space history (a few noisy frames, accepted by the addendum).

## Amendment (2026-11-28): volumetric lighting, and the volume's StandIn beside the froxel apply

- **`volumetricLight`** (ADR-2210) declares Full and Reduced. Reduced is the default, and it is a ceiling on the
  frame's settings at the Preview tier's grid (ADR-2213): 24 px froxels, 32 slices, one sample a froxel and 4 local
  lights, which is 80x45x32 at 1080p. Its state row, shown when the scene's grid is on, reads "preview grid".
  Agent 2's B4 may refine it (a StandIn, for example).
- **The volume's StandIn** still skips the march. When the froxel grid is on, the volume composite still runs, for
  the grid's air alone (`VolumeRenderer::setMarchSkipped`), because that composite is where the grid is applied
  (ADR-2217). Without this, a Draft StandIn would also have removed volumetric lighting, which has its own treatment.
