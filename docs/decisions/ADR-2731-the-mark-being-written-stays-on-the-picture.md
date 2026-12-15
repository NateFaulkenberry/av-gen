# ADR-2731: the box or pin being written stays on the picture until it is saved

Status: accepted (2026-12-14), ui/114-review-clip-player

Builds on ADR-2650 (notes go straight onto the picture).

## Context

Dragging a box to highlight a section showed a rubber band while the button was down; on release the band went and the note's
field opened, and the box came back only after the note was saved. For the whole time the person typed, nothing on the picture
said what the words were about.

## Decision

While a new note's field is open, `drawDraftMark` draws its mark on the picture in the saved note's own look (accent outline,
0.12 fill; a pin as its point and a ring), on the pane of its result (on a clip, only on the frame it was made on), or on the
editor viewport. Enter hands it to the saved note on the same frame (the field is drawn after the picture and closes after it),
Escape or a click away that drops the draft removes it. Editing an existing note draws nothing extra.

## Tested

tests/rendering/test_ui_review_panel_input.cpp: a real drag on a still and on a clip frame, then the box's vertices are in the
frame's draw data on every frame while the field is open, and gone after Escape.
