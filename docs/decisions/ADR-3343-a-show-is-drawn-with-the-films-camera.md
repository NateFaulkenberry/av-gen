# ADR-3343: A show is drawn with the film's camera, at the output's shape, and Perform can start the projection

- Status: Accepted. Supersedes ADR-2424 (the Output preview). Perform no longer shows a picture of its own.
- Code: `app/application.cpp` (`showInProgress`, the live target's size), `ui/studio/perform_target.*`,
  `ui/workspace/perform_workspace.*`, `ui/projection_button.hpp`.
- Tests: `tests/unit/test_ui_perform_target.cpp`, `src/app/e2e/tests_perform.cpp`.

## Context

With no output or share open, Perform drew through the editor's own movable viewpoint, at the editor canvas's aspect, and showed a
copy of at most 640x360 stretched over the panel. What it showed was not what the audience would see.

## Decision

1. In the Perform workspace and in performance mode the view is the film's, and no gesture, fly key or glide moves a camera.
   The person's viewpoint choice and pose are not touched; they are there when the show is left. `camera/*` is never written.
2. In Perform the live target has the project's output frame shape, never above the frame, at the size of the room under the
   monitor, and the whole frame while an output or a share is shown it. A running projection sizes it to its window, as
   before. The size is kept while the window changes a little, so the renderer's targets are not rebuilt for a line of text.
3. Perform shows no picture of its own: the monitor has that column. The show is still drawn there with no projection or
   output open, so the scene, its simulations and the quality control run as they will in front of an audience.
4. Perform's top bar has the projection's button, which calls what Show setup's calls and shows the same state. Start is a
   click, and so is Stop: it sits well apart from "Leave Perform" instead of being held. Inside a show, Stop leaves the
   transport running.
5. During a show Page Up, Page Down and the held leave chord also work when the projection window has the keyboard.
6. Show setup can be opened while an output or the projection is running outside Perform, so there is always a way to close
   them. Its projection button is in the fixed top row beside "Go live...", above everything that scrolls. What a show may not
   change there (devices, quality, the set list) stays closed; performance mode still refuses the page.
