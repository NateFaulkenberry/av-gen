# ADR-2468: The Render panel is retired and a render names its own frames (G-4b)

- Status: Accepted (2026-12-10), ui/114-g4b-render-parity
- Code: `src/ui/editor_layout.cpp` (the registry entry, `kPanels` 15 to 14), `src/ui/control_panel.{hpp,cpp}` (`drawRender`,
  `drawViewportSuspension` and the panel's render callbacks and state), `src/app/application.{hpp,cpp}` (`startRenderFromUi`,
  the panel's queue and job servicing, `uiRender_`, `--render-in-app`; the frame view, the suspension flag and the
  viewport-matches-render flag are the application's), `src/ui/session/job_feed.{hpp,cpp}` (the `Legacy` job source),
  `src/app/offline_render.{hpp,cpp}` (`LocalRenderJob::onLoaded`)
- Tests: `tests/unit/test_editor_layout.cpp`, `tests/unit/test_retired_panels.cpp`, `tests/unit/test_ui_session_client.cpp`,
  `tests/unit/test_ui_write_guard.cpp`, `tests/unit/test_render_logic.cpp`
- Builds on: ADR-2467 (the Render workspace has every other control), ADR-2466, ADR-2465 (the G-3 routine)

## Decision

ADR-2467 left one control without a home: the frame file pattern. The owner chose to accept the fixed name. A render started
in Studio or through `render.start` names a sequence's frames `frame_NNNNNN.png` (or `.exr`), which is what `GpuRenderBackend::create`
has always done and what the file listing, `output.list` and the result viewer read.

With that settled the Render panel has nothing the Render workspace lacks, and it is retired the way G-3 retired its panels:

- The registry entry is gone and `kPanels` is 14; `test_editor_layout` counts and `test_retired_panels` name what went.
- `startRenderFromUi` and its scratch-copy path (`writeRenderSource`), the panel's queue, job servicing and status line,
  `uiRender_` and `lastRender_` are deleted. `--render-in-app` is deleted with them: it pressed the panel's Render button, and
  the workspace's `--capture-ui-open render-start:` is the scripted way to a mid-render state.
- `submitRenderJob` stays for `--render` and `--queue`, without the scratch and held arguments only the panel used.
- The frame preview, the viewport-suspension flag and the viewport-matches-render flag are application state now; the Render
  workspace reads them through its host. The preview toolbar's output-size control edits the engine's render settings
  directly (it edited the panel's copy, which a render then wrote back).
- The jobs feed loses its `Legacy` source (the panel's and the queue's table held nothing else a person could see). Jobs the
  workspace and the assistant start are the two sources left.

## The project's `pattern` field stays

The field is still read: headless `--render` and `--queue` name their frames with it (`RenderSettings::frameFile`,
`aovFile`), and the schema and `validate` describe it. Studio and `render.start` do not use it. It is not cut from the schema
and no scene is stripped, because a reader remains; the help says which surfaces read it.
