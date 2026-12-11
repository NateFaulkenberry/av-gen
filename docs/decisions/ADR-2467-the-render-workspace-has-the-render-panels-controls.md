# ADR-2467: The Render workspace has the Render panel's controls (G-4b)

- Status: Accepted (2026-12-10), ui/114-g4b-render-parity
- Code: `src/ui/workspace/render_workspace.{hpp,cpp}` (the draw distance, video backend, mux audio and encoder rows; the Preview
  rows; Choose...), `src/ui/edit/render_edit_logic.{hpp,cpp}` (their choices, clamp and history labels),
  `src/ui/workspace/render_logic.{hpp,cpp}` (`pathForForm`), `src/ui/render_frame_preview.{hpp,cpp}` (the frame view both
  surfaces draw), `src/app/offline_render.{hpp,cpp}` (`GpuBackendOptions::onRenderStarted`), `src/app/application.{hpp,cpp}`
- Tests: `tests/unit/test_ui_e14_gaps.cpp`, `tests/unit/test_render_logic.cpp`
- Builds on: ADR-2466 (the path-trace half retired, the panel kept for these controls), ADR-2462 (project rows are document
  patches), ADR-320 (the frames a render writes), ADR-186 (distance limits)

## Decision

ADR-2466 kept the Render panel because the Render workspace lacked its controls. Each one is now in the workspace's Settings
area, in the style of the rows beside it:

| Control | Where | Kind |
|---|---|---|
| Draw distance (tier's own, live, unlimited) | Project rows, "Draw dist." | the project's `render.limits`: `document.patch`, one undo step |
| Video backend (auto, native, ffmpeg) | Project rows, for a Video output | `render.backend`, the same |
| Mux audio | Project rows, for a Video output | `render.muxAudio`, the same |
| Encoders (threads) | Project rows, for a Video output | `render.encoderThreads`, clamped 0..16, the same |
| Choose... for the output path | beside Path | the app's folder dialog (PNG, EXR) or save dialog (video); a path inside the project folder is kept relative to it |
| Viewport matches render | "Preview" row | the editor's own (it lifts ADR-186's limits in the viewport); not the project's, so no patch and no history entry |
| Show output frames | "Preview" row | the editor's own, remembered between sessions; the frame and its hash draw under it |
| "viewport suspended -- N frames not drawn" | "Preview" row, while it applies | evidence for ADR-364's suspension |

Show output frames needed the host's hand: a render the workspace starts is an API job (`render.start`), whose `RenderJob` the
panel path never saw. `GpuBackendOptions::onRenderStarted` hands the started job and its id to the application, which holds it
for its frame view only and drops it once the host has let the job go (when only that copy is left, after the last frame is
collected). The assistant's renders are watched the same way. The frame view itself (`RenderFramePreview`,
`drawRenderFramePreview`) moved out of the panel so both surfaces draw one thing.

## Not done at the time: the Render panel and `startRenderFromUi` stay (settled by ADR-2468: the owner accepted the fixed name and the panel is retired)

One control has no equivalent and needs engine work, so the panel is not retired:

- **Frame file pattern.** `render.start` names a sequence's frames `frame_NNNNNN.png|exr` itself (`GpuRenderBackend::create`
  overrides the project's pattern), and everything downstream reads those names (`EngineHost`'s `framePath` lists a job's
  files, `output.list` and the result viewer follow). Honouring a pattern means a `pattern` argument on `render.start`, the
  request, the file listing and the schema, with tests: an API change, not a row.

The owner can decide whether a fixed frame name is acceptable for the workspace (the pattern then retires with the panel and
the scratch-copy path, `startRenderFromUi`, which `--render-in-app` and the panel's Render/queue buttons still call) or whether
`render.start` should take a pattern first.
