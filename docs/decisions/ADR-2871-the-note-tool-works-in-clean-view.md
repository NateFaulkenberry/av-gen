# ADR-2871: The Note tool works in the clean view

Status: accepted

## Context

ADR-2751's clean view hid note pins, and the same flag also switched the Note tool off: a click or a drag on the
picture with the tool on opened no field. With the clean view saved on, notes could not be taken in Inspect.

## Decision

The clean view hides labels, icons, outlines and the marks of notes already made, and stops selecting in the picture.
It never stops the Note tool: N, a click or a box, typing and Enter add a note, and the mark being made is drawn.
`inspect.note-in-clean-view` takes a note with the clean view on.
