# ADR-2464: The Live panel is retired (G-5, G-7)

- Status: Accepted (2026-12-10), ui/114-g5-retire-live
- Code: `src/ui/show_setup_sections.cpp` (was `live_panel.cpp`: the `drawLive` wrapper, the scene stepper, the response
  block and the cost lines are gone), `src/ui/editor_layout.cpp` (the registry entry), `src/ui/control_panel.{hpp,cpp}`,
  `src/ui/studio/performer_controls.{hpp,cpp}` (Transients, Sustain), `src/ui/studio/perform_monitor.{hpp,cpp}` (the
  analysis-cost line), `src/ui/workspace/perform_workspace.cpp` (Reset all, the analysis line), `src/app/application.cpp`
- Tests: `tests/unit/test_retired_panels.cpp` (G-7), `tests/unit/test_ui_perform.cpp`, `tests/unit/test_editor_layout.cpp`
- Builds on: ADR-2398 (G-1 retirements and the retired-symbols test), ADR-2407 (performer controls), ADR-2426 (Show setup)

## Decision

Perform and Show setup replace the Live panel, so it goes outright: no alias, no hidden panel.

Where each part of it went:

| Live panel | Now |
|---|---|
| Projection, live quality, audio and MIDI devices, OSC, feel and anti-aliasing | Show setup (the same section functions) |
| Scene stepper | Perform's set list, with Previous and Next |
| Gain, Sensitivity, Attack, Release, Smoothing | Perform's performer controls |
| Transients, Sustain, Reset response | Perform's performer controls (now seven) and **Reset all** |
| MIDI to frame and audio to frame latency, timbre cost, frames, dropped | Perform's monitor (the analysis line is new) |

The command-line help for `--live`, `--start-projection`, `--live-quality` and `--live-target` points at Perform and Show
setup. The flags are unchanged. Turning live input on no longer opens a panel: Perform's monitor shows what arrives.

The retired-symbols test now also looks for the panel's function, file and slot names.
