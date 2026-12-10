# ADR-2461: the mouse-down is measured in the app (E-15)

- Status: Accepted (2026-12-10), ui/114-e15-acceptance
- Code: `src/app/application.cpp` (`stepEditGestures`, `serviceEditCapture`), `src/app/application.hpp`
- Uses: ADR-2409 (a values transaction holds only the named bases), ADR-2422 (a row gesture opens a values transaction)

## Context

The 68 ms mouse-down on Neon Dreams was measured once, as a session call in a hidden test (`e40-timing`, best of five). That
is the cost of `transaction.begin`; the person feels the whole press through the row gesture, the client and the session. E-15
asks for the press measured as the UI makes it, over at least 20 gestures, as a median and a 95th percentile.

## Decision

- The scripted Edit drags (`--capture-ui-open edit-demo:<tab>`, and the `gesture` UI-script arm) time each press, that is
  `RowGesture::press` including the session's `transaction.begin`, on the UI thread.
- `edit-demo:<tab>:<n>` runs n drags instead of two, reusing the inspector's rows in turn when n exceeds their number. When
  the last drag is released the run logs one line: p50, p95 and max over the gestures.
- `edit-demo:<tab>:<n>:<word>` selects the Environment and drags the first of its rows whose path holds the word (fog), so a
  look change through the real UI is a script, not a node's first row.
- No behaviour of a gesture changes. The measurement is a clock read either side of the call.

## Consequences

- The hitch is a number a gate can read from a log, not a remark in a header.
- A capture without a count is unchanged (two drags).
