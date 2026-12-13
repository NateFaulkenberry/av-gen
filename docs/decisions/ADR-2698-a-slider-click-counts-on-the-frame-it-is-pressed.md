# ADR-2698: a property row's slider click counts on the frame it is pressed

Status: accepted

## Context

A kit property row opens its undo gesture when its widget activates. Then, while the gesture is its own, it sends
each changed value. The row decided whether the gesture was its own (`mine`) before the press, so on the press
frame the change was not sent.

An ImGui slider jumps to the clicked point on the frame it is pressed. It changes nothing on the release frame. So
if a click is released on the next frame, the gesture commits the value from before the click. The slider snaps
back, and history gets a "Set ..." entry that did nothing. That happens with a quick click, or with any click when
the frame rate is low. The Studio E2E suite found this: its click is one frame down, one frame up.

## Decision

The row also sends the change made on the frame its own press succeeds. The regression test is
`inputs.inspector-slider-reaches-engine`: a click on the Field of view slider must move the engine's value, mark
the project edited, and be undone by Cmd+Z.
