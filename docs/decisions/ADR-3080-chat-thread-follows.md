# ADR-3080: Create's thread stays pinned to the bottom while the person is there

Status: accepted

## Context

The owner: when the orchestrator or another agent replied, the chat did not scroll to the end of the message. The
thread scrolled to the bottom only when the number of rows changed, and a new row is laid out at an estimated height
that is measured a frame later; a reply that grew in place, or a row measured taller than its estimate, left the view
short of the end.

## Decision

Each frame, the thread stays pinned to its bottom if it was at the bottom the frame before (within 4 points of the
maximum scroll), or if the person just sent a message. If the person scrolled up to read, it is left alone until they
scroll back down. There is no "jump to latest" button. The rule is `threadFollows` (create_thread_logic).

## Consequences

Streaming text, re-measured heights and the activity and tool-call rows all keep the end in view. Studio E2E
`regress.chat-follows-reply` and `regress.chat-scrolled-up-stays` cover both directions.
