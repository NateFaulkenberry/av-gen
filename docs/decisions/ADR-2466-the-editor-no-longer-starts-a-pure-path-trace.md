# ADR-2466: The editor no longer starts a pure path trace (G-4, partial)

- Status: Accepted (2026-12-10), ui/114-g3-retire-panels
- Code: `src/ui/control_panel.{hpp,cpp}` (the Renderer choice and `drawPathTrace` are gone), `src/app/application.{hpp,cpp}`
  (`startPathTraceFromUi`, the trace job and sequence thread, the panel's trace settings and callbacks), `src/app/render_state.hpp`
  (`RenderActivity::OfflinePathTrace`), `src/ui/workspace/render_workspace.{hpp,cpp}` (the "Path trace: Advanced > Render" row)
- Tests: `tests/unit/test_retired_panels.cpp`, `tests/unit/test_render_settings.cpp`
- Builds on: ADR-351 (the path tracer and its Render panel half), ADR-383 (a traced range), Q2 (the owner accepted Hybrid)

## Decision

The owner accepted Hybrid as the replacement for the pure path trace (Q2). The Render panel's **Renderer: Realtime | Path
trace** choice and the whole path-trace half of it are removed, together with everything that only they used: the trace
job and the traced-sequence thread the application held, the panel's copy of the `pathtrace` settings and its progress
and output callbacks, the viewport's "path trace" activity, and the Render workspace's "Path trace: Advanced > Render" row.

What stays, because something else uses it: `pathtrace::TraceJob`, `app::TraceSequence`, `traceSequenceRequestFrom` and
`traceSettingsFrom` (`avgen --pathtrace`, and Hybrid's reference), the project's `pathtrace` block and its patch
(`document.patch`, the API's render settings), `pathtrace::denoiseAvailable` (the offline render's own check).

## Not done: the Render panel stays

The Render panel is not retired. The Render workspace replaces most of it, but these controls have no equivalent there, and
none is a row to add:

- **Show output frames**: the frames a render is writing, shown in the viewport as they land (with the frame hash and the
  count of frames that went by unshown). The workspace lists finished outputs only.
- **Viewport matches the render** (lifts the distance limits live) and **draw distance** for a render.
- **Video backend** (auto, native, ffmpeg), **mux audio**, **encoders**, and the **frame file pattern**: all four are in the
  project's `render` block, but the workspace has no rows for them.
- **Choose...** for the output path (the workspace takes a typed path).
- Progress, the estimate and Cancel for a render started from the panel, and the render scale's "viewport suspended" count.

`startRenderFromUi` and the panel's scratch-copy render path therefore stay: the panel still uses them.
