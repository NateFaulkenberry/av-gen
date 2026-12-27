# ADR-3343: A show is drawn with the film's camera, at the output's shape, and Perform can start the projection

- Status: Accepted. Supersedes ADR-2424 (the Output preview's small copy and its 0.2 ms budget).
- Code: `app/application.cpp` (`showInProgress`, `performPreviewView`, the live target's size), `ui/studio/perform_preview.*`,
  `ui/workspace/perform_workspace.*`, `ui/projection_button.hpp`.
- Tests: `tests/unit/test_ui_perform_preview.cpp`, `src/app/e2e/tests_perform.cpp`.

## Context

With no output or share open, Perform drew through the editor's own movable viewpoint, at the editor canvas's aspect, and showed a
copy of at most 640x360 stretched over the panel. What it showed was not what the audience would see.

## Decision

1. In the Perform workspace and in performance mode the view is the film's, and no gesture, fly key or glide moves a camera.
   The person's viewpoint choice and pose are not touched; they are there when the show is left. `camera/*` is never written.
2. In Perform the live target has the project's output frame shape: the Output picture's pixels, never above the frame, and the
   whole frame while an output or a share is shown it. A running projection sizes it to its window, as before. The size is kept
   while the panel changes a little, so the renderer's targets are not rebuilt for a line of text.
3. The Output picture is the live target itself: no copy, no pass, no budget. A film frame of the right shape must have been
   drawn first; until then it says it is waiting. It stays while outputs or the projection are open, so the person keeps sight
   of the show: the same texture the output windows are given, drawn once more as a panel image. While projecting it has the
   projection window's shape.
4. Perform's top bar has the projection's button, which calls what Show setup's calls and shows the same state. Start is a
   click, and so is Stop: it sits well apart from "Leave Perform" instead of being held. Inside a show, Stop leaves the
   transport running.
5. During a show Page Up, Page Down and the held leave chord also work when the projection window has the keyboard.
6. Show setup can be opened while an output or the projection is running outside Perform, so there is always a way to close
   them. Its projection button is in the fixed top row beside "Go live...", above everything that scrolls. What a show may not
   change there (devices, quality, the set list) stays closed; performance mode still refuses the page.
