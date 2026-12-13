# ADR-2671: one row above the picture

Status: accepted

## Context

The owner, 13 Dec, about Create's Results panel: "this UI is still cluttered". Before the picture there were five rows of chrome, two of them instruction text:

1. Results, the Review frames checkbox, Render Now, and the filter.
2. Notes with its count, Time note, Resolved, and Request revision.
3. The help line "Click or drag on a result in the viewer to note it, type, Enter. Then Request revision."
4. The viewer's toolbar: the four modes, Fit, 1:1, and the zoom.
5. The A picker, Swap, the B picker, and a second help line.

On a short panel, the picture came after all of that, and the notes list sat between the chrome and the picture.

AV Agent's review panel, the owner's reference, has one tool row above a large picture. It has no help paragraph: the words go in a field that is already on screen.

## Decision

The panel is one row, then the picture, then the notes, then the results list.

- **The row:** "Results", then the mode as a compact segmented control (Single | Wipe | Side | Flip), then the A and B pickers, then the zoom, then More.
  - The A and B pickers show only while comparing, each with its role letter in the preview ("A  #2 rock"), and a swap button between them.
  - The zoom is one button that shows the percentage; its menu holds Fit (F) and 1:1 (1).
  - More holds what is set once in a while: Review frames, Render review frames now (with the reason none were rendered), Time note, Show resolved notes, and the results filter.
  - The comparing modes are always clickable. Without a B the picture stays single and the B picker asks for one.
- **No instruction text.**
  - How to note is taught on the picture: "Click to pin a note · drag to box one" shows at the picture's foot until the project has a note, and after that while the pointer is on a result with none.
  - Every control carries a tooltip.
- **The notes sit under the picture.** They are drawn only when there are notes, or when a time note is being written.
  - The header holds the count, Resolved (only when a note is resolved), Time note, and Request revision.
  - Request revision is the primary (accent) button, and shows only while notes are open.
- **The results filter** is under More. A narrowed list says so beside its first group ("· Stills only").
- Nothing is removed. Every function is still reachable: Review frames, Render Now, the filter, Time note, Resolved, Request revision, Fit, 1:1, the modes, A, B and Swap.
- The row degrades when the region is dragged narrow:
  - under 460 pt the viewer's controls go under the title;
  - the pickers go to their own line when they would be unreadable;
  - the zoom and More drop to the next line rather than overlap (kit `sameLineRight`, ADR-2672).

## Consequences

The picture gets most of the panel. The first note teaches itself on the picture where it is made. `ResultViewer::draw` no longer draws a toolbar; the caller puts `drawControls` on its own row. `NotesController::drawSection` draws nothing until there is a note.
