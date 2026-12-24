# ADR-3271: a pencil on the review picture: D and a drag draw, Shift+D an arrow, and the drawing rides with Send

Status: accepted (2026-12-23). Builds on ADR-2650 (Space marks a note), ADR-2730 (a note on a clip belongs to a frame),
ADR-3164 (open notes go with the message) and ADR-3169 (Space in Inspect). Touches the app's undo history (ADR-101).

## Context

The owner wanted to draw on a result while reviewing it, arrows and the like, with the same kind of key-and-click gesture as
Space for notes, and the drawing to be in the app's undo so a slip can be taken back. The assistant has to see the drawing:
words alone cannot say what an arrow points at.

## Decision

1. **Gesture.** Over the picture in the result viewer, with D held, the left button draws a freehand line; with Shift+D it
   draws a straight arrow from the press to the release, the head at the release. The rules are Space's: nothing while a text
   field has the keyboard, nothing with Cmd, Ctrl or Alt held, a stroke begun with D stays a stroke to its end if D is let go
   first, it never pans, notes or picks, and a tap of D does nothing. Space, when both are held, keeps its notes. D has no
   other meaning over the viewer (it flies in Inspect only, which has no result viewer). The pointer is a pencil while D is
   held over the picture.
2. **One colour.** Bright red, with a thin dark outline so it reads on light, dark, red and orange pictures; a constant 3 pt
   wide on screen at any zoom. The owner asked for no swatches or menu.
3. **A drawing is a note.** A note of kind `drawing` (journal `stroke: {shape, points}`, `marked`) with the points in the
   picture's 0..1 coordinates, so it stays on its detail through zoom, pan, resize and A/B. A clip's drawing carries its frame
   and moment exactly as a time note does and shows only on that frame; a still's belongs to that still. It is not a numbered
   pin. The pointer's points are thinned (spacing, then Ramer-Douglas-Peucker) and drawn smoothed (Chaikin); an arrow keeps
   its two ends.
4. **Listed and sent.** An open drawing is listed with the open notes above the message box ("Drawing", its time and file,
   Go to frame on a clip, Delete) and counts for Send, so a drawing with no words still sends. Send writes, for each picture
   drawn on, the picture with every drawing on it (`references/drawing-<id>-marked.png`, painted at the picture's own size with
   the same outline) and, for a clip frame, the clean frame beside it (`-clean.png`; a still's clean original is its own
   file). The briefing says the marks are the person's pencil marks, and names both files per drawing. The thread's message
   shows the marked picture and "N drawings sent with it". A sent drawing leaves the list and the picture, like a note.
5. **Erase drawings** (the viewer's right-click menu and More) takes off the drawings on the picture as shown (on a clip, at
   its frame); disabled while there are none.
6. **Undo is the app's own.** `EditCommand` has an `external` change: a function that does or takes back something outside the
   scene (`apply(forward)`) and the ids it concerns. A drawing is one history entry named "Draw" or "Draw Arrow" (Edit shows
   "Undo Draw"); Erase Drawings, and Delete in the list, are one entry each. Cmd+Z, Cmd+Shift+Z and Cmd+Y go through the same
   history in the one order with every other edit, whichever panel has the focus. A command holding only an external change
   reaches no engine and no composition, bumps no project revision (the saved flag is unchanged) and is not held back by the
   one-writer guard while an agent works. A new stroke after an undo drops the redo stack as any edit does.
7. **No dead undo steps.** When a drawing is sent, or its result is gone (the file moved or deleted, or the result removed),
   its entries are taken out of both stacks (`EditHistory::dropExternal`); other entries keep their place.
8. Saved with the project like notes (the Studio journal), so unsent drawings survive closing and reopening.

## Tested

tests/unit/test_drawing_logic.cpp (tidying, smoothing, arrow geometry, the marked copy on white, black, red and orange, the
journal round trip, numbering, the briefing, the still's marked picture, undo in one order with a scene edit, the guard, the
dropped entries); tests/rendering/test_ui_review_panel_input.cpp `[pencil]` (real mouse and keys: line, arrow, D late, a tap,
Cmd, typing, undo and redo with a scene edit, erase and undo, zoom and pan, a clip's frame and its list row, reopen, layout at
1280x800); Studio E2E `regress.pencil-draw-undo-send` (draw, Cmd+Z, Cmd+Shift+Z, Cmd+Y, Send with the fake claude, the thread
card).
