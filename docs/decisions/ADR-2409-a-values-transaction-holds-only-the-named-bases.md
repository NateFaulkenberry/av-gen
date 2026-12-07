# ADR-2409: a values transaction holds only the named parameter bases (E40)

- Status: Accepted (2026-12-07), eng/single-key-e40 (based on ADR-2397's branch)
- Code: `src/ai/transaction.*` (`TransactionSink::beginValues`), `src/app/edit_capture.*` (`beginValues`),
  `src/app/ai_edit_sink.*`, `src/api/session.*`, `src/api/session_tools.cpp`
- Tests: `tests/unit/test_api_values_transaction.cpp` (including the hidden Neon Dreams timing, tag `e40-timing`)

## Context

Every gesture is one explicit transaction (ADR-2265). `transaction.begin` took a whole-document snapshot three times
(the session's `before`, the snapshot sink's rollback point, and the edit capture), about 68 ms at mouse-down on Neon
Dreams, and the commit serialised the document again. That is about four dropped frames, and it would stall a show.

## Decision

- `transaction.begin {scope: "values", parameters: [...]}` opens a transaction whose rollback point is the bases of
  the named parameters. `scope: "document"` stays the default and is unchanged.
- The session, the snapshot sink and the edit capture each hold just those bases (O(named parameters)); no document is
  captured at begin, and none at commit or rollback.
- A call inside it is limited to `parameter.set` and `parameter.reset` on the named paths. Anything it could write that
  the rollback point does not hold is refused up front (`FAILED_PRECONDITION`, `field = scope`), with nothing changed.
- A sink that does not implement `beginValues` opens an ordinary whole-document group: a superset, never less.
- The UI's live tier table is not changed here; moving tier P to Allowed during a show is a UI follow-up.

## Consequences

- `transaction.begin`'s input gains `scope` and `parameters`, and its output `scope`: additive.
- Esc on a value gesture can still just set the before-values; the values rollback is for the cases that need it.
