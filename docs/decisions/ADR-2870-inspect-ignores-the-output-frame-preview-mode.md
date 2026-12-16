# ADR-2870: Inspect and Edit ignore the canvas's Output Frame preview mode

Status: accepted

## Context

The canvas's preview mode (Workspace, Output Frame, Output Preview) is a saved preference. Any mode but Workspace made
`effectiveViewportView` show the film, in every workspace. Inspect and Edit draw no output frame, so with Output Frame
saved their canvas was pinned to the film's camera with nothing on screen saying why: the viewpoint menu's Editor
viewpoint changed nothing, the fly keys were refused (Inspect never moves the film's camera), and framing did nothing.
The E2E cases ran with default preferences (Workspace) and passed.

## Decision

In Inspect and Edit the preview mode does not force the film. The person's choice in the viewpoint menu (Editor
viewpoint, Film camera, Through a camera) is what the canvas shows; an open output or share still forces the film.
The Studio E2E driver's `viewportMode()` reports the view shown, not the view chosen, so a choice the app overrules
reads as a failure. `inspect.owner-prefs-fly-keys` and `inspect.owner-prefs-leave-film` run with Output Frame and the
clean view set, as the owner keeps them.
