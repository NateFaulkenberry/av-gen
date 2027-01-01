# ADR-3453: Every page, pop-up and bar of Studio is made of one set of parts

- Status: Accepted (2026-12-31)
- Code: `ui/kit/page.*` and `ui/kit/page_parts.*` (the page parts), `ui/kit/layout.*` (pop-ups), `ui/kit/tokens.*` and `ui/theme.*` (the roles and
  sizes they use), `ui/shell/shell.cpp` (the top bar and the footer)
- Tests: `tests/rendering/test_ui_page_kit.cpp`, `test_ui_shell_bars.cpp`, `tests/unit/test_ui_kit.cpp`,
  `test_ui_kit_logic.cpp`

## Context

Each page drew its own headings, rows, buttons and boxes, so no two pages had the same spacing, and a pop-up looked like
none of them. The owner approved one look for all of them from drawings.

## Decision

- **A page is a bar and columns of cards.** The bar has the title, a muted summary and the page's buttons at the right.
  Below it, as many columns as fit (one to four); each card has a heading that folds it, its state in words at the
  heading's right end, and rows with the label at the left and the control beside it. A folded card still says its state.
- **Buttons have four kinds.** The main one (one on a page), a normal one, a quiet one with no box until the pointer is on
  it, and a red one. Red is only for what can't be undone.
- **Pop-ups have one shape.** The title and a close mark, the content in a card, the buttons at the bottom right: Cancel,
  then the main button. A third way out ("Don't Save") is at the left. Escape is Cancel. Return is the main button, and is
  never a red one.
- **Icons and words share one middle line.** An icon is centred by the square it was drawn in, and words by their capitals.
  The icon font's glyph boxes can't be used for this: they all start at the baseline, whatever the icon.
- **The top bar's pages lose their words, not their place,** when the window is small. The footer's bell and performance mark
  have no box until the pointer is on them, and no number in the footer changes its width.

## What follows from it

A new page or pop-up uses these parts and draws no box, heading or button of its own. A colour or a size that is missing is
added to the tokens, where the contrast is checked for the dark and the light theme.

## Render, Overview and Home

- **Render is one page, not three panels.** The owner asked for its parts to be resized, so a divider between two columns can
  be dragged (`ui/kit/sized_columns.*`); a part can't be pulled out or moved. The sizes are shares of the width, kept in the
  layout file, so they hold when the window changes. No part gets narrower than what is in it needs, a double click puts
  the sizes back, and where the parts stack there is no divider. What renders now, and what stops it, is in the
  page bar, so it is in reach wherever the page is scrolled. What is rendered (the project or a recorded take) is the first
  choice on the page.
- **Overview shows real results.** They are the ones Render already lists. What is wrong is at the top of its column, and of
  the page when there is one column. The direction's boxes keep their rules from ADR-3203.
- **Home never reads a project and never waits for a disk.** Its picture of a project is made while that project is open,
  from its newest result, on a thread of its own, and kept in Studio's settings folder (`project-pictures/`). Whether a
  project's file is there is asked on another thread every two seconds, and a project counts as there until the answer comes.
  Only the cards in sight load their pictures.
- **Cards that fill up open by themselves.** Approved and Outside are folded while they are empty. The empty card and the
  filled one have their own memory of being folded, or a card first seen empty would stay shut when something arrives.
- **Left out:** a picture taken from the window when a project has no result. It would show whatever the camera happened to
  see, and would be made again at every close.
