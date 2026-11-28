# ADR-2206: a render names its camera and its view

- Status: Accepted, engine half (2026-11-27), eng/115-draft-renderer. The Session half (`render.capture` and
  `render.start` inputs, result metadata) lands after API level 3.
- Builds on ADR-2231 (Agent 4: `RenderCamera`, named cameras) and ADR-2200 (the Draft view).
- Code (this commit): `src/app/render_settings.hpp` (`RenderSettings::view`), `src/app/render_job.cpp` (applied after
  the tier and the arms; a Full render on a renderer found in Draft fails), `src/app/application.cpp` (`--render ...
  --view draft`).
- Test: `tests/unit/test_draft_view.cpp` (`[adr2206]`); the offline md5 gate (a Full render is unchanged).

## Decision
1. **Camera: one mechanism, Agent 4's.** A render's camera is `RenderSettings::camera` (ADR-2231):
   - `"shot"`: the film camera. It is the default and changes nothing.
   - `{name}` is `RenderCamera::named`, resolved through `Engine::pinCamera`, by display name or slug. An unknown name
     is refused with the list of names.
   - `{pose}` is `RenderCamera::pose(eye, aim, fov)`. A fov of 0 keeps the film's field of view.
   - `RenderJob::start` applies the camera before warm-up and history. The render tool only fills the field.
   - `"viewport"`, the pose Studio's viewport is drawing, is added with the Session half, from the host's view
     state.
2. **View:** `RenderSettings::view`, default `Full`.
   - **Draft** applies the project's Draft resolution after the tier and the quality arms, and is logged as "not a
     final".
   - A Full render on a renderer that is somehow in Draft fails at start. This is ADR-2200 invariant 1, enforced where
     a render begins, not only in the `QualityPolicy` predicate.
   - Like `camera`, it is a property of one request, never written to a project's `render` block.
3. **After API level 3 (the Session half):**
   - `render.capture` and `render.start` take `camera: "shot" | "viewport" | {name} | {pose}` and
     `view: "full" | "draft"`. They fill these two fields.
   - Results carry `view {mode, features[]}`, `camera {source, pose}` and `final: bool`, with `final` false for Draft.
