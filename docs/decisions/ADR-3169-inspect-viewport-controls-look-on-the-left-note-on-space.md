# ADR-3169: Inspect's viewport looks with the left button, makes notes with Space, and opens a menu on the right button

Status: accepted. Supersedes the Note tool of ADR-2753 (the toolbar's Note button and the N key) and the Note button of ADR-2897 (its test is removed) and extends ADR-2898 (Cmd + left-drag looks). Follows the Results viewer's controls (ADR-2650). The note gesture and the Space paragraph are replaced by ADR-3373.

## Context

Inspect's viewport had the right button for looking around and a toggle (the toolbar's Note button, or N) to make the left button
a note-maker. A trackpad has no comfortable right-drag, a toggle left in the wrong state made a click pin a note instead of selecting,
and the Results viewer already works the other way: the left button moves the picture, Space + click or Space + drag marks, and the
right button opens a menu.

## Decision

Over Inspect's viewport (Advanced and Edit keep their own controls):

| Input | Does |
|---|---|
| Left-drag off the gizmo | Looks around (turns the free camera about its own position). It starts once the pointer has moved more than 4 points (`kViewportDragThreshold`); a press that moves less is a click. |
| Left click, no drag | Selects, as before. |
| Drag that starts on a gizmo arm | Transforms, as before; it never looks. |
| Shift + left-drag | Draws a selection box (a plain drag now looks), as Shift + click adds to the selection. |
| Space + click, Space + drag | Makes a note (a pin; a box marks its centre) and opens the note's field. |
| Right-click (no travel) | Opens a menu: Frame selection, Add note here, Reset view (frames everything). |
| Right-drag, middle button | Nothing. A right-drag past the 4-point slop opens no menu. |
| Scroll | Zooms, as before. |
| Cmd + left-drag, Option + left-drag | Look (Cmd) and orbit or pan (Option), as before. |

The toolbar's Note button, the N key, `NotesController::toolActive` / `setToolActive`, `NotesController::drawToolbar`,
`KeyAction::ToggleTool`, `NoteKey::N` and `viewportKey` are removed: nothing else read the mode.

Space. While Space is held over the viewport (pointer on the picture, nobody typing, no Cmd, Ctrl or Alt), the left button
belongs to the notes: the camera does not look and the click does not pick. A note gesture that began with Space stays the notes'
to its end even if Space is let go first. Space does not play the transport while it is held; a tap (pressed and released with no
click between, on the picture) still plays and pauses, as in the Results viewer (the release does it). Space held while a text field
has the keyboard makes no note and does nothing to the transport.

## Tests

`tests/rendering/test_ui_review_panel_input.cpp` (`Viewport notes: ...`: a plain click or drag makes no note; Space + click pins;
Space + drag boxes; the menu's pin; Space while typing makes none). Studio E2E: `inspect.left-drag-looks`, `-clean`,
`inspect.left-click-does-not-look`, `inspect.left-click-selects`, `inspect.cmd-drag-looks`, `-clean`, `inspect.cmd-click-does-nothing`,
`inspect.right-drag-does-nothing`, `inspect.middle-drag-does-nothing`, `inspect.shift-drag-box-selects`,
`inspect.gizmo-drag-transforms-not-looks`, `inspect.space-click-notes-without-playing`, `inspect.space-drag-notes-a-region`,
`inspect.space-tap-plays-over-viewport`, `inspect.right-click-menu`, `inspect.scroll-zooms-viewport`, `inspect.scene-note-*`.
