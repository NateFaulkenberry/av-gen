# ADR-2663: the kit's layout layer: one type scale, named gaps, aligned rows, one dialog

Status: accepted

## Context

The owner, 2026-12-13, asked for a polish pass "like a UI designer would": clean and professional, plenty of space, buttons horizontally aligned, proper padding, nothing clipped. The 7 Dec polish audit (review folder 24-polish-audit/PLAN.md) found the causes were structural, not style values: text that starts a row sits 3 pt above the controls after it (R1); mono 12 beside Inter 13 is 1.14 pt off the baseline (R2); no spacing tokens past ImGui's own, so each surface used literals (R3); `SmallButton` (13 pt) beside full controls (19 pt) on one row (R4). Dialogs each placed their own buttons, in different orders (Yes / No / Cancel with Yes on the left; Create then Cancel; Save a Copy then Back).

## Decision

- Tokens (`kit::Metrics`): mono 13 (was 12); caption 11 and title 16 added: four sizes and no others. Gaps `gapGroup` 8, `gapSection` 20, `inset` 12, dialog padding 20 x 16, dialog buttons at least 88 pt with 16 pt text insets, a 96 pt form label column. All on the 4 pt grid (tested).
- `ui/kit/layout.hpp`: `gap`, `row`, `label`, `muted`, `caption`, `strong`, `title`, `formLabel` (right-aligned label column, control on the baseline), `formIndent`, `dialogButton`, `dialogFooter`, `beginDialog`/`endDialog`.
- `dialogFooter`: the buttons in macOS order from their roles (`kit::ButtonRole`: auxiliary on the left edge; destructive, secondary, Cancel, then the primary rightmost), one height, a common minimum width, the primary filled with the accent; Return presses the primary unless a multi-line field or a popup above has the keys, Escape presses Cancel. The order and placement are ImGui-free (`footerOrder`, `footerLayout`) and unit-tested.
- Bars: the project and status bars align their text to the frame padding (R1); the bell and frame-rate buttons keep the frame's vertical padding; banner actions and the notification centre's buttons are full-height buttons; toasts have the inset and a full-height close button.
- Wording: dialog buttons and Home's actions are Title Case (macOS); "Yes / No / Cancel" for unsaved changes is "Don't Save / Cancel / Save".

## Consequences

The project sheets, Home, the unsaved-changes prompt, Go Live, the rides question, the MIDI reset and the director's cut use the layer. Surfaces still on literals are listed in the polish AUDIT.md with what remains; the Create thread waits for ui/114-notes-fluid.
