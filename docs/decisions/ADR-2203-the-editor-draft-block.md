# ADR-2203: a project's `editor.draft` block, and Draft parks the clock frozen

- Status: Accepted (2026-11-30), eng/115-draft-session (Parallel Engine Programme, Agent 1; Stage A report §3.3-3.4)
- Builds on ADR-2200 (the Draft view), ADR-2204 (the view domain), ADR-2206 (a render names its view).
- Code: `src/rendering/draft.hpp` (`EditorDraft`, `kDraftFeatureIds`), `src/app/engine.hpp` and
  `engine_project.cpp` (parse, keep, save; `"editor"` in `kProjectKeys`), `src/api/schema_types_project.cpp`
  (`/editor`), `src/app/application.cpp` (the block under the session's overrides; the clock),
  `src/app/render_job.cpp` (a Draft render uses the block)
- Tests: `tests/unit/test_draft_view.cpp` (`[adr2203]`, A7c), `tests/rendering/test_draft_view_gpu.cpp` (the id list
  equals the declarations)

## Decision

1. **The block.** `editor.draft {features: {<feature id>: full|reduced|standin|hidden}, clock: frozen|ambient}` is
   project data. It says how the editor's Draft view treats this project, for example Neon Dreams putting its clouds
   on the stand-in once the stand-in is fixed. It is never part of a final render.
2. **Load.** An unknown feature id, an unknown treatment or an unknown clock is one load warning and is left out. A
   load never fails over it, because it changes the editor's view, never the picture. A project with no block gets
   the declarations' defaults and the frozen clock.
   - Ids are checked against `kDraftFeatureIds`, since the engine's load has no renderer. A GPU test keeps that
     list equal to `SceneRenderer::draftDeclarations()`.
   - A treatment a feature does not implement is ignored, with a warning, by `SceneRenderer::setDraft`.
3. **Save.** The block is written only when it says something, so a default project's document is unchanged.
4. **Precedence.**
   - The session's overrides (`view.set_mode features`, `--draft-feature`) come first, then the project's block,
     then the declarations' defaults.
   - A Draft render (`render.* view: "draft"`, `--render --view draft`) uses the project's block, so it is the
     editor's Draft view of the project.
5. **The clock.** Entering Draft with the transport parked sets the block's clock, frozen by default (ADR-2204 6).
   `view.set_mode clock` overrides it for the session.

## Consequences

- Neon Dreams' block is coordinated with Agent 5 through the orchestrator. Until the stand-in fix is reviewed by the
  owner, no shipped project sets `clouds: standin`.
- The block is editable once the project document can be patched (ADR-2207). Until then, through the file.
