# ADR-3012: Timeline navigation: Expand all, Collapse all, Flat, a fold key and Reveal

Status: accepted

## Context

Spec 7.4 asks for expand and collapse all, reveal and scroll to the selected track, and a key for folding the selected
group in AV Gen's shortcut conventions (a key is bound in Studio's command table first, `src/ui/shortcuts.hpp`). The
plan adds a Flat view toggle.

## Decision

On the Find row, when the project has groups: **Flat**, **Expand all** and **Collapse all**.
- Flat draws the tracks in sequence order with no group rows (`editor.timeline.flat`, view state). It changes no group,
  and rows are not dragged or grouped while it is on.
- Expand all and Collapse all set the folded set.

**Cmd+Shift+F**, command `timeline.toggle_group` (palette: Fold or Unfold Timeline Group), folds or unfolds the picked
group, or the group that holds the selected track. The group menu shows it beside Collapse and Expand. It is enabled
while the Sequence panel is open and there is such a group.

**Reveal.** Clear on the Find row, and the palette command Reveal Selected Track (`timeline.reveal_selected`), open
every group above the selected track and scroll it into view. A track's menu has Reveal containing group, which picks
its group and scrolls to its header.

## Consequences

- The key is global (a Cmd chord), so it works wherever focus is; it does nothing unless the Sequence panel is open.
