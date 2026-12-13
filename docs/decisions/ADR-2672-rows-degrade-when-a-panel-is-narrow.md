# ADR-2672: rows degrade when a panel is narrow

Status: accepted

## Context

The owner, 13 Dec: "render tab still looks cluttered, form elements and text are being cut off when I re-drag the sections".

Render's Settings laid its rows out with a fixed 96 pt label column and fixed control widths (160, 90, 70 pt). Lines of helper text and buttons sat side by side with no check that they fit. Dragging the dock splitter narrower clipped labels, fields and buttons at the panel's edge. The kit's `formLabel` (ADR-2663) had the same fixed geometry, and so did the Edit inspector's property rows, whose value kept an 80 pt minimum plus 150 pt of trailing controls.

## Decision

The kit owns one responsive row, so the fix is made once.

- **`kit_logic` (ImGui-free, tested in the CPU suite):**
  - `formRowLayout(available, column, labelText, want, minControl, spacing)`: side by side while the region holds the label column, the spacing and `formMinControl` (a new token, 120 pt) of control. Otherwise the row is stacked: the label on its own line, the control under it at full width. A control is never wider than its room. `labelClipped` says when the label does not fit.
  - `ellipsize(text, width, measure)`: cuts with "..." at a UTF-8 boundary.
  - `fitsOnLine`: whether the next item fits on the line.
- **`kit/layout`:**
  - `formRow(label, width)`: a muted label, ellipsized with a tooltip when cut.
  - `formNext(width)`: a further line of the same row.
  - `flow(width)`: same line if it fits, else the next line, at the row's control column.
  - `sameLineRight(width)`: right-aligned if it fits, else the next line.
  - `fit(want)`, `buttonWidth`, and `fitText`: one line, cut, with the full text in a tooltip.
  - `formLabel` now goes through the same layout, so every dialog form stacks too.
- **The property row** (Edit's inspector) stacks its label above the value when the row cannot hold the label, a minimum value and its trailing controls.
- **Render, decluttered** on the same helpers:
  - The action row is first: Render (primary), Add to Queue, and Run Queue only once something is queued.
  - **Output:** range, size, format, path.
  - **Look:** renderer, camera, tier and pre-roll.
  - The project's encoding is a folded section, "Project encoding": codec, quality, supersample, AOVs, draw distance, and for a video the encoder, audio and threads. "While rendering" is the other folded section: viewport matches render, the suspension count, and output frames.
  - The headings "Jobs" and "Outputs" repeated their tabs, so they are gone.
  - "Leave at 0 for the project's...", "0 keeps the project's...", "Used by every render of this project" and the encoder list are tooltips now.
  - Job and output rows cut their titles to the room and wrap their buttons.
- **Create's Results row** degrades the same way (ADR-2671), and so does the notes header.

A test lays out the Render workspace (every folded section open, video output, the hybrid renderer) and the review panel's control row at a wide, a medium and a narrow width in a headless ImGui context with docking. It asserts that no window's widest item (`DC.CursorMaxPos.x`) runs past its work rectangle: `tests/rendering/test_ui_narrow_layout.cpp`, tag `[narrow]`.

## Consequences

A form row is `formRow` plus its control; fixed `SetNextItemWidth` widths in a panel are `kit::fit(...)`, and a second item on a line is placed with `flow`. A segmented control does not shrink; below its width the region itself is too narrow to edit in, and the row stacks before that.
