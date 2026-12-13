# ADR-2651: a question is answered as chat; only work is an iteration

Status: accepted

## Context

The owner typed "howd it go" in Create after a run; Studio opened Iteration 2 and the orchestrator rendered and checked a
frame instead of answering. Every Send was a control-plane task, and every task was numbered and sectioned as an
iteration; the role text said every request is "an instruction to *do* something". In AV Agent every message reaches the
orchestrator too, but an iteration exists only when the orchestrator starts work (its `new_iteration` tool), and its
prompt tells it to answer a status question at once from what it knows.

## Decision

- The role text (`ai/context.cpp`) gains a "Conversation and work" section: a question, a status check, thanks or a
  remark is answered at once, at most with a read-only tool, never with a change, a render or an agent; a change request
  is work; when unsure, answer and ask.
- `isConversation(Iteration)` (create_logic): a turn is conversation while it runs with no mutating tool, no agent and no
  delegation, and stays one when it ends Done having changed nothing (no changed target, no affected nodes, routes or
  files, no render job, no agent tool call, no rollback). Failed, stopped, paused, held, pending-plan and unfinished
  turns stay iterations.
- A conversation turn shows as chat: no section, no number, no results group, no review renders; the header says
  "Replying" / "Ready". Numbering skips it (`IterationLog::sync`). `newestWork()` is what notes are made on and what a
  revision follows.
- The journal is unchanged: a chat turn keeps its iteration, message and outcome records, so usage, tokens and
  attribution are exact and old journals load; chat-ness is derived on read for old and new journals alike.

## Consequences

Classifying by behaviour cannot mistake a change for chat: the turn that changes something is an iteration. A message
sent while a turn runs is still queued until it ends; delivering it into the running session (AV Agent's live session)
is left for a follow-up. The C2 demo's step 1 says a turn started (step 2b still requires iteration 1's results) and step
10's journal counts count iterations only.
