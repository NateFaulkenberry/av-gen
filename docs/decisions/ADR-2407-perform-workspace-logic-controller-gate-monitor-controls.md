# ADR-2407: Perform's logic: the controller, the Go-live gate, the monitor and the performer controls

- Status: Accepted (2026-12-07), ui/114-f-perform (Studio UI overhaul plan Phase F, pieces F-1, F-2, F-5, F-7; owner
  decisions of 2026-12-07: performer controls are direct and not undone, the set list is the one load allowed in Perform).
- Builds on ADR-2176 (the show and performance mode), ADR-2320 (client kinds), ADR-2391 (a task Held for a show),
  ADR-1087/1100/1362 (live quality, the Performance graph, paced misses).
- Code: `app/live_mode.*`, `ui/studio/go_live_gate.*`, `ui/studio/perform_monitor.*`, `ui/studio/performer_controls.*`,
  `ui/frame_graph.*`; `ui/live_panel.cpp` and `ui/live_performance_panel.cpp` now use the shared pieces.
- Tests: `tests/unit/test_ui_perform.cpp`. Views and the shell wiring are F-3.

## Decision

1. **F-1.** `app::PerformController` is the only caller of `LocalHost::setPerformanceMode`; it mirrors the host into
   `store.show.performanceMode` (which now bumps the store version on change) and re-reads the host in `sync`. `request(kind, on)`
   refuses every kind `maySetPerformanceMode` refuses. Leaving Perform leaves the host's other show reasons ("SHOW · output").
2. **F-2.** `GoLiveGate` is a pure state machine in the manner of the project flows: rows (Saved, Agent, Gesture, Renders, View,
   Show), actions (Save and go live, Go live unsaved, Wait, Stop and keep, Stop and undo, Confirm, Cancel) and steps the
   driver performs (project.save, stop task, `view.set_mode full`, enter performance). Blockers: unsaved, a writer-holding task,
   an open gesture. Renders and the view only inform; a show already active warns (Stop and undo may stall the audience, RF4).
   Performance mode is the last step; if Full cannot be set, entry is refused. Wait proceeds by itself when nothing blocks.
3. **F-5.** `PerformMonitor` over `ui::FrameRing` (extracted from the legacy Performance panel, which now uses it, so the
   over-budget and spike rules exist once). Dropped frames: the controller's deadline misses since the show's start when paced,
   frames over the frame budget otherwise. The rung choice (Auto + five levels) is shared with the legacy Quality combo.
4. **F-7.** `PerformerControls` over a `PerformerPort`: gain (dB over `audio/inputGain`), sensitivity, attack, release and
   smoothing, with the legacy panel's ranges. Writes go through `setAuthoredBaseWithoutUndo`: never the edit history, labelled
   "live input: not undone". The project's revision still moves, as for the legacy sliders (ADR-2154).

## Left for F-3

Views; the Perform workspace in the registry; calling the gate's steps (Session calls, `stopCurrentTask`, `PerformController`)
from the shell; filling `MonitorInputs` from `LiveQualityView`, `PerformanceInsight`, the hub and `LiveSonic::Status`;
`PerformMonitor::beginShow` at entry; `PerformController::sync` once a frame.
