# ADR-3163: The clip transport has its full height, and the busy glyph turns

Status: accepted. Amends ADR-2730.

## Decision

- The viewer reserves the transport's real height (the buttons, the spacer and the item spacing above and below them) under the
  picture, so previous, play and next are never clipped at the child's bottom.
- `kit::busyGlyph` / `busyGlyphAt` draw the busy icon turned one revolution a second from the frame clock; the running iteration's
  line, a running step and an agent's running step use them. The interface is drawn every frame (nothing throttles it), so the
  glyph keeps turning for as long as it is on screen.

## Tests

Studio E2E `regress.clip-transport-room` (the buttons whole at the default, small and large windows) and
`regress.spinner-turns` (the glyph's angle changes across frames while an iteration runs).
