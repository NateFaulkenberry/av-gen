# ADR-3364: The display says when a picture was shown

- Status: Accepted (fix/show-pacing). Changes nothing that is drawn, and no timing.
- Code: `src/platform/present_times.{hpp,mm}` (the times), `src/app/picture_evenness.hpp` (the count), shown in Perform's
  monitor (`src/ui/studio/perform_monitor.*`), the live profile (`/pictures`) and `performance.get_stats` (`pictures`).
- Tests: `tests/unit/test_picture_evenness.cpp` and cases beside each reader (`[adr3364]`).

## Problem

Every number Studio had about a show was taken in its own loop. A real 30 fps show on a 60 Hz display delivered 30
pictures a second with almost nothing "dropped", and measured from outside a third of the pictures were on the display for
one refresh or three instead of two. Neither the performer nor an agent could be told.

## Decision

- Metal reports when a drawable was shown (`presentedTime`), a composited window's too. Dawn owns the swapchain, so each
  window's layer is given a subclass whose `nextDrawable` adds a handler to the drawable. The subclass has no storage of
  its own, and a layer of any other class than the plain one is left alone and reads "not measured".
- A picture's turn is the frame cap's period; uncapped, the usual time between the last pictures. Held too long or too
  short is more than half a refresh off. A turn that passes without a new picture is counted as missed.
- The window measured is the projection while it is open, else Studio's own. A covered window's pictures are never shown
  and count as nothing.
- "Not measured" says why: the window is covered, hidden or on a display that is off (from the system's own word, or 15
  pictures in a row reported as never shown); pictures were handed over and nothing was ever reported; the window cannot
  be asked; or nothing has arrived yet. The profile gives the three counts: handed over, reported, never shown.
- A live profile puts its projection window in front of everything and measures nothing if it still cannot be seen when
  the warm-up ends (exit code 4). Frames in which it was covered later are counted in a note.
- "Dropped" stays as it is: it answers another question.

## Consequences

- A share (Syphon, NDI) is not measured: only its receiver knows when a picture was shown.
- The times arrive one to three pictures late, and carry the display's word: a projector's own delay is not in them.
