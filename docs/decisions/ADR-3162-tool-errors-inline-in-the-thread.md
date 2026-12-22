# ADR-3162: A tool's failure sits in the thread where it happened

Status: accepted. Amends ADR-2360 (the thread).

## Context

Tool failures during a request were drawn as error cards after everything else of the iteration, below the orchestrator's closing
message, so the person met the errors and missed the summary.

## Decision

`liveRows` makes a failed tool call (of the orchestrator, or of an agent, placed after that agent's row) its own `Error` row at the
step where it happened, in order with the agents' words; `systemCards` no longer emits them. A refused dry run is still only a
step. The row is folded to one line, the tool's name and the first line of what it said, and a click on the line opens the whole
message. "Recovered." follows the last failure it speaks of, so the orchestrator's closing message is the last row.

## Tests

Studio E2E `regress.thread-errors-inline` (two failing calls then the closing message: the closing message is last, the errors
before it in order and folded, a click opens one); the thread and live unit tests.
