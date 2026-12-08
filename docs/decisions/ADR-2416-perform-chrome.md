# ADR-2416: Perform's chrome: a full-window screen over a show, left only on purpose

- Status: Accepted (2026-12-07), ui/114-f3-perform-chrome (Studio UI overhaul plan Phase F, piece F-3; owner decision of
  2026-12-07: rides during a show do not mark the project unsaved, and when the show stops Studio asks once whether to
  keep the values the show ended on).
- Builds on ADR-2407 (the controller, the gate, the monitor and the performer controls), ADR-2293 (the shell, the one
  modal policy, toasts), ADR-2269 (the workspace registry and landing), ADR-2294 (the command registry and `liveSafe`).
- Code: `ui/workspace/perform_workspace.*` (the view and the gate's driver), `ui/studio/perform_rides.*` (show rides and
  the held chord), `ui/shell/shell.cpp`, `ui/shell/workspaces.*`, `ui/studio/store.cpp`, `ui/studio/performer_controls.*`,
  `app/application.cpp` (`initPerformWorkspace`, `performMonitorInputs`, the event path).
- Tests: `tests/unit/test_ui_perform_chrome.cpp`, `tests/unit/test_ui_shell.cpp`.

## Decision

1. **Perform is enabled** in the registry: `workspaceAvailability` needs only an open project (the `performAvailable` field
   is gone). The Perform command (Cmd+Shift+L, the bar's button, the palette) runs the Go-live gate's sheet; with nothing to
   decide the sheet is one row of green ticks and a Go live button. A tap of the command inside Perform does nothing.
2. **Full window.** In Perform the shell draws no menu bar, project bar, banner strip or status bar: only the workspace host.
   The body is one window (the monitor on the left, the performer controls on the right, a header with the show chips and
   Leave Perform).
3. **No modals, no toasts.** The kit's modal policy refuses every modal in Perform and the shell draws no toasts (both
   already true; now reachable). A question that arises (the end-of-show question) waits until Perform is left.
4. **Shortcuts.** The command gate already refuses every command that is not `liveSafe` while a show is active, and the
   gate context now counts performance mode itself as a show (`store.show.performanceMode`), not only the poller's last
   reading. In Perform the application also swallows every key the registry did not take, so the editor's tool keys, the
   transport's keys and the viewport's picks never run. The palette lists live-safe commands only (ADR-2293). **Esc is bound
   to nothing.**
5. **The only way out** is Leave Perform (a button) or Cmd+Shift+L held for 1.2 seconds (`HeldChord`; a bar fills across the
   top while it is held; a tap does nothing). `StudioStore::setWorkspace` refuses every other change of workspace while
   Perform is current and performance mode is on, so no shortcut, palette entry or landing rule can drop the performer out
   of a show. Leaving turns performance mode off (the controller), then lands where the person left from (the landing rules'
   `ReturnedFromPerform`); an output or a share that keeps the show alive stays alive (RF5).
6. **Rides do not mark the project unsaved.** `EnginePerformerPort::quiet` (on while a show runs) writes a performer
   control's value and nothing else: no revision moves. Smoothing is the machine's, not the project's, so it is never part
   of this. The legacy Live panel's sliders are outside a show and keep their behaviour.
7. **The show's end asks once.** `ShowRides` remembers the project's controls (gain, sensitivity, attack, release) when the
   show begins. When it ends, the ones that moved are listed: Keep these values (the project becomes unsaved, as a deliberate
   edit would make it) or Put them back (the remembered values are written again, quietly). Nothing moved: no question. The
   question is an ordinary sheet over whichever workspace the person landed in.
8. **The driver.** `PerformWorkspace` performs the gate's steps: `project.save` and `view.set_mode full` on the operator
   session, `ControlPlane::stopCurrentTask` for the agent, then performance mode on and the move to Perform. It follows the
   host's mode every frame (`PerformController::sync`), so a show turned on or off elsewhere is the same bookkeeping.
9. **Landing in Perform by itself.** `--workspace perform` puts Studio in Perform with no show behind it. The workspace runs
   the gate once: with nothing to decide it goes live (this is how the look capture is taken); with a blocker the person is
   put back where they were and the sheet opens there, because no modal may open over Perform.
10. **Not in this piece.** The output preview tile (F-4), the set list (F-6), the show setup page (F-8) and the live sweep
   (F-11). The held chord and button replace nothing that exists; the Live panel's own controls are unchanged outside a show.

## Consequences

ADR-2407 said the performer controls "still move the project's revision, as for the legacy sliders (ADR-2154)". That holds
for the engine-backed port by default and for the legacy panel, and no longer in a show: the port is quiet there, and the
revision moves only if the person keeps the values at the end. Quitting Studio during a show with rides still pending does not
ask: the question belongs to Leave Perform (deferred).
