# ADR-2206: a render names its camera and its view

- Status: Accepted. Engine half 2026-11-27 (eng/115-draft-renderer). Session half 2026-11-30 (eng/115-draft-session):
  `render.capture` and `render.start` take `camera` and `view`, and their results report them.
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

## The Session half (2026-11-30)

- **Inputs.**
  - `camera` is one of `"shot"` (the default), `"viewport"`, `{name}` or `{eye, aim, fovDegrees?}`.
  - `"viewport"` is the pose `ViewHost::viewportCamera()` reports when the call is made (ADR-2204). It is held for
    the whole render. On a host with no viewport it is refused with `UNAVAILABLE {field: "camera"}`.
  - A `{name}` in a project with no authored cameras is refused at once with `NOT_FOUND`. Any other unknown name is
    refused by `Engine::pinCamera` when the job starts, with the list of names.
  - `view` is `"full"` (the default) or `"draft"`.
- **Plumbing.** `RenderRequest` gains `camera`, `cameraSource` and `view`. `GpuRenderBackend::create` copies them
  into `RenderSettings`, and `RenderJob` applies them as the engine half already does. The snapshot is unchanged.
- **Metadata.**
  - The submitted record and `provenance.render` carry `view`, `camera {source, name?, pose?}` and `final`.
  - The job's result carries `view {mode, features[]}` (the treatments the render's own renderer drew with, from
    `RenderJob::draftState`), `camera` and `final`.
  - `final` is false for every Draft render.
- **Tests:** `tests/unit/test_api_jobs.cpp` (`[adr2206]`). It covers the defaults, Draft through a pose (carried to
  the backend, `final: false`), a sequence, and the `viewport` and unknown-name refusals.
