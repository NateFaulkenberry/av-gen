# ADR-2650: notes go straight onto the picture

Status: accepted

## Context

The owner (2026-12-13): adding a note took too many steps: a Note button on the content, a dialog window, then a click
to draw and a second window to type in. AV Agent's review viewer is more fluid: the tools are keys, a drag draws a mark,
and the mark's words go in a field that is already on screen and focused. The review and the spec are in the owner's
review folder (114-studio-ui-overhaul/60-notes-fluid/REVIEW.md, SPEC.md).

## Decision

- **The result viewer's left button marks.** A click pins, a drag boxes; no Note button, no mode. A small field opens
  next to the mark, focused: Enter adds, Esc drops; a new mark keeps the open one first. A click elsewhere leaves a
  result's note open (in the viewport and the list it keeps the words and drops an empty mark). A result's open note
  stays with its picture: showing another picture puts it away as it was, and showing that one again brings it back.
  Sending a message takes every note still being written that has words, the ones put away included, each on its own
  picture and mark; empty marks are dropped. Leaving the project or closing Studio saves them as notes the same way.
- **New results wait.** While a note is being written, a box or a stroke drawn, the view zoomed or panned, a clip played
  or scrubbed, or two results compared, results that arrive change nothing shown; the viewer follows again with the
  first result after that. The field is placed from the mark's image coordinates every frame, so it follows zoom and pan.
- **Pan moved** to the right or middle button; the wipe's divider keeps the left button within 8 px; F fits and 1 is
  1:1 (double-click no longer fits: its first click is a pin).
- **An existing note**: click selects, double-click edits its words in the same field, Delete / Backspace removes the
  selected one (the world editor does not see those keys while the pointer is on the viewer).
- **The card's Note chip and the "Notes on" window are removed**, with the `create-note-result` capture. A card click
  already shows the result in the viewer.
- **The viewport keeps its Note toggle** (its left button is the scene's), with N as its key; the same field replaces the
  "New note" window. The time note and the list's edit are inline (Enter adds or saves, Esc cancels).
- **Snap never blocks typing.** Enter adds the note at once; a node answer that arrives after the add is recorded as a
  snap on the note (`lateSnap`), unless the note is gone or has a node by then. `snapPending()` tells a driver to wait.
- The `note` journal record is unchanged; stored notes load and draw as before.
- Logic: `ui/workspace/notes_compose_logic` (`InlineComposer`, `lateSnap`, `editOutcome`, `markCorner`, `composerAnchor`,
  `viewerPress`, `viewerKey`, `viewportKey`); tests in `tests/unit/test_notes_compose_logic.cpp`.

## Consequences

Noting a result is one click (or drag), typing and Enter, where it was a toggle, a click, typing and an Add button (four
clicks from a card). Pins and boxes only: AV Agent's ellipse, arrow and freehand would need new journal kinds and were
not added. The demo driver's note steps go through the field and wait for the snap before the revision.

## Amendment (2026-12-29): Enter hands the keyboard to the message box

The owner asked to send the notes with a second Enter. In Create, when Enter adds or saves a note (a picture's, a clip
frame's, a region's, a time note's, a row's edit), the message box takes the keyboard, its cursor at the end of what is in
it, and Enter there sends as the Send button does. The box takes it only once that Enter is released, so a held or
repeating key never also sends. Escape and a click elsewhere leave the keyboard as before. So the next note can be begun
from the message box, Cmd on the viewer's picture marks while a text field has the keyboard (Inspect's picture is
unchanged).
