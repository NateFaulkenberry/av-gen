# ADR-3040: WASD flies the camera; 1 2 3 4 are the tools

Status: accepted

## Context

With Edit folded into Inspect, one workspace both flies the camera and edits. The fly keys were the arrows plus Q/E, and the tool keys were Q/W/E/R, so Q meant both "fly down" and "Select", and the arrows meant both "fly" and "nudge the selection".

## Decision

W/A/S/D fly forward, left, back and right; Q/E fly down and up. They never choose a tool. The tools are 1 Select, 2 Move, 3 Rotate, 4 Scale; B (Place) and X (local space) are unchanged. The arrows nudge the selected object while the pointer is over the viewport and are no longer fly keys; with nothing selected they fall through to the transport (frame step, marker jump) as they do everywhere else. The fly keys act only in Inspect over the viewport; the tool keys and nudge are the editor's, so they also apply in Advanced. None of them acts while a text field, widget or popup has the keyboard, and Cmd+digit still switches workspaces (the registry takes Cmd chords first). Create's result viewer takes 1 (actual size) and the editor's keys are not offered while it is hovered, so the two never fire together. `inspect.wasd-flies-and-keeps-the-tool`, `inspect.digit-selects-tool`, `inspect.arrow-nudges-selection` and `inspect.keys-in-a-text-field` drive real key events.
