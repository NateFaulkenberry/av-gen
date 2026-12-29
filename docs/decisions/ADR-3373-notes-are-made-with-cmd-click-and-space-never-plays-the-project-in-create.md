# ADR-3373: Notes are made with Cmd + click and Cmd + drag, and Space never plays the project in Create

Status: accepted. Replaces the note gesture of ADR-3169 (and its "Space." paragraph) and of the result viewer (ADR-2650).

## Context

The owner: pressing Space to add a note in Create started the project's playhead every time, and Space began typing spaces
into the note that opened. Two causes:

1. The application gave Space to the project's transport unless a clip was open in the result viewer. Over a still, the
   viewer used Space (for the gesture and the flip) and the transport got the same press.
2. A held Space is also a typing key: it repeats into the field that the click opens.

## Decision

- A note is made with **Cmd + click** (a pin) or **Cmd + drag** (a box), in the result viewer and on Inspect's picture.
  Cmd alone: with Shift or Option the press keeps its other meaning. There is no alias for Space + click.
- In Inspect this replaces ADR-2898's Cmd + left-drag, which had been a second way to do what a plain left-drag does since
  ADR-3169. Cmd + click there picked the object as a plain click does. Shift + Cmd + drag still turns the camera.
- In **Create**, Space never starts or stops the project, whatever has the keyboard or the pointer (the owner). Typed in a
  field it is a space. Over the result viewer it keeps its tap (flip, or play and pause the clip being viewed). Every
  other workspace is as before. Create has no transport button of its own.
- Inspect has no use of its own for Space any more: it plays and pauses, as everywhere.

## Consequences

The held-Space state in the application (`inspectSpaceKey`) is gone.

## Tests

`tests/rendering/test_ui_review_panel_input.cpp`: Cmd + click and Cmd + drag through real input events; Space + click
makes no note. `tests/unit/test_ui_logic.cpp`: which workspace gives Space to the transport. Studio E2E (opens windows):
`regress.create-space-never-plays`, `regress.viewer-pan`.
