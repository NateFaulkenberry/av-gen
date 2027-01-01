# ADR-2426: The Show setup page: the development side of a show

- Status: Accepted (2026-12-08), ui/114-f6-setlist (Studio UI overhaul plan Phase F, piece F-8). The layout (point 3) and the
  line that said an output starts a show (point 5) are replaced by the 2026-12-31 note at the end.
- Builds on ADR-2425 (the set list), ADR-2416 (Perform), ADR-2391 (a show holds the assistant's task), ADR-1025/1026/1087
  (the Live panel's devices, projection and live quality).
- Code: `ui/workspace/show_setup_logic.*` (the decisions), `ui/workspace/show_setup_workspace.*` (the page),
  `ui/shell/workspaces.*` (`WorkspaceId::Setup`, `WorkspaceKind::Page`), `ui/shell/shell.cpp` (the Perform button's menu),
  `ui/live_panel.cpp` and `ui/control_panel.*` (the Live panel's sections, now separate methods), `app/application.cpp`.
- Tests: `tests/unit/test_show_setup.cpp`, `tests/unit/test_ui_shell.cpp`.

## Decision

1. **A page, not a workspace and not a mode.** `WorkspaceId::Setup` is a `WorkspaceKind::Page`: it has a dock tree like the
   others, is not a switcher segment and has no Cmd+digit. It is reached from a menu on the Perform button (Go live... and
   Show setup...) and from the palette (`view.show_setup`, live-safe since ADR-3343, so it opens while an output or the
   projection runs).
2. **Gated like Edit.** It needs a project and is refused inside performance mode ("Leave Perform first"). Leaving Perform
   lands back on it when that is where the person went from.
3. **Sections**, top to bottom: Go live (with the set list's summary), Set list (order, remove, add the open project or a
   file; each entry missing or not, ADR-2425), Devices (audio input and the inputs table, MIDI, OSC), Outputs and shares,
   Projection, Live quality (the rung, smoothing, anti-aliasing). The set list and Go live lead because they are what the
   person comes to check; the page scrolls. Each of the five Live sections is the Live panel's own code, hosted in place: the
   panel's `drawLive` was cut into `drawLiveProjection`, `drawLiveQuality`, `drawLiveAudio`, `drawLiveMidi` and
   `drawLiveFeel` (it calls them in the same order), plus `drawLiveOsc` and `drawOutputs`, so there is one implementation
   of each control, not a second that could drift.
   The page is a left-aligned column at most 900 px wide, scrolling inside itself. The hosted sections run with
   `ControlPanel::liveCompact` set (the repeated "LIVE QUALITY" heading is dropped; the projection button is in the page's
   fixed top row, ADR-3343); Advanced's Live panel never sets it and is unchanged. The over-budget swatch in Perform's monitor legend now
   uses the warning colour of its markers.
4. **Tier X for the setup, with one exception.** Devices, quality and the set list are not editable while a show runs
   (`session.info.show.active`, read verbatim). Outputs and the projection stay editable, because closing an output, a
   share or the projection is how a show those started ends; a page that locked them would lock the person in.
5. **Opening an output starts a show, and the page says so first.** The Outputs section carries one line before any button
   is pressed ("Opening an output, a share or the projection starts a show: the banner reads SHOW, the assistant's task is
   held, and renders wait."), and while one is up it names the reasons and says what ends it. The banner itself is the
   engine's (`session.info.show`), unchanged.
6. **Go live** is the existing gate (ADR-2407): the button calls `PerformWorkspace::requestGoLive`. The row above it
   summarises the set list (entries, missing). A missing entry warns; it does not block.

## Consequences

- There is no way into Show setup from inside Perform, on purpose: Perform is left first (Leave Perform), and the page is
  development-side.
- The Live panel's Scene dropdown and this page's set list read the same list (ADR-2425).

## 2026-12-31: cards in columns (ADR-3453)

- The page is a bar and cards in one to four columns, in `ui/show_setup_sections.cpp` (sound, MIDI, tempo, OSC) and
  `ui/show_setup_picture.cpp` (projection, more outputs, the shared picture, live quality). The set list and the takes are
  the page's own. Advanced's Outputs tab draws the same two output cards.
- What needs attention is said in the card's heading, so a folded card still tells, and in a sentence on its rows. Counts
  that are only read now and then (dropouts by kind, frames presented, quality changes) are in tooltips.
- That something starts a show is the tooltip of the buttons that do it (Start projection, Add, Apply), not a line on the page.
  While a show runs, one line under the bar says what is locked, and each locked card has a lock in its heading.
- The list of more outputs leaves out the projection, whose picture shape is set by its own card every frame.
