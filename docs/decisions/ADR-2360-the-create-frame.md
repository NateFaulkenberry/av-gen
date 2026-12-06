# ADR-2360: Create is a conversation about results: a header, a thread with the composer, results by iteration

- Status: Accepted (2026-11-30), ui/114-c0-3-create (Studio UI overhaul, slice C0.3; the create-layout design note,
  decision D8, accepted by the owner; the Claude accounts plan, sections 2.5, 6, 13 and 14)
- Supersedes: the frame of ADR-2278 (the iteration rail, the centre result placeholder and the task card). ADR-2278's
  journal, its project-switch reset and its not-configured state stand. ADR-2279's `create.toggle_steps` is cut and
  replaced by `create.toggle_details`.
- Code: `ui/workspace/create_workspace.*` (the frame), `ui/workspace/create_logic.*` (the log, the gates, the waiting
  messages), `ui/workspace/create_thread_logic.*` (the thread, the header, the limit banner, the virtualised list),
  `ui/workspace/create_results_logic.*` (results by iteration, the filter), `ui/workspace/create_claude.*` (the one
  seam onto Claude Code's control plane), `app/workspace_journal.*` (the `message` record), `ui/kit/image_cache*`
  (the kit's one image and texture cache), `ui/shell/usage_meter_logic.*` and `ui/shell/shell.*` (the usage meter),
  `app/application.*` (wiring, `--capture-ui-open create-*`)
- Tests: `tests/unit/test_create_logic.cpp`, `test_create_thread_logic.cpp`, `test_create_results_logic.cpp`,
  `test_image_cache.cpp`, `test_workspace_journal.cpp`

## Context

The owner chose av-agent's project iteration page as the reference for Create (design note D8): the conversation on
the left, the results grouped by iteration on the right, a header with the state and the decisions, the transcript
behind Details. Phase B's frame (a rail of iterations, a centre placeholder for the viewer, a task card, a full-width
composer) was approved at gate 3; the owner approved restyling it.

## Decision

1. **The frame.** A header row (an iteration status chip, the orchestrator's current activity, Stop, Approve and
   Reject only while a decision waits, Details); the thread with the composer under it on the left; Results on the
   right. The rail, the centre placeholder and the task card are cut. The header node keeps to its content, so the
   limit banner can open under it.
2. **The thread is a conversation about results.** For each iteration, oldest first: a section marker (click: its
   Details), the person's messages, the system cards, and the orchestrator's message. Tool calls are not in it; they
   are Details > Steps. A failure is a kit error block; a notice or a recovery is a muted centred line. Under a
   person's message is the "Feedback on N results" slot, empty until notes (C1). The list is virtualised: rows are
   laid out from measured heights (estimated from the text until a row is first drawn), and only the rows in view are
   drawn.
3. **The journal gains `message`.** `{"type":"message","id":"<iteration>/p<k>"|"<iteration>/o","iteration",
   "role":"person"|"orchestrator","text","at"}`: what the person typed, one record per message, and the
   orchestrator's closing words, each verbatim. A failure's reason stays in the outcome (a system card), not a
   message. A journal with no messages shows each iteration's request as the person's.
4. **Messages typed while a turn runs wait.** Send then keeps the message ("N messages waiting for the
   orchestrator"); when that iteration ends Done or Failed, the waiting messages go as the next turn, joined by blank
   lines and journaled one by one. After a Stop, a decline or a pause they stay until the person sends. Nothing is
   sent on its own during a show. This is chat input for the session, not a refused engine call (readiness rule 9).
5. **Results by iteration.** From `output.list` (deferred, refetched when an iteration starts or ends, a job finishes,
   another project opens, or 15 s pass). An output belongs to the iteration whose run made it: from its start to its
   outcome, or to the next iteration's start. Groups are newest first, then Other results. A card is the output's own
   PNG (a sequence's first frame), its title, its author (Orchestrator for an iteration's; the job feed's source
   otherwise) and its relative time. Filter: Everything, Stills, Clips, This iteration.
6. **The kit's one image cache** (O4: A4 owns it). One RGBA8 atlas texture, created once and written in place (the
   ADR-320 rule), slots of 320 x 180; decoding with `assets::loadImage` on the cache's own worker thread, a box
   filter down to the slot, uploads in `pump` (at most four a frame), the least recently drawn slot reused when full.
   Nothing is written to disk (readiness section 9). The GPU half is a `TextureSink`, so the CPU suite tests the
   cache with a recording sink.
7. **One seam onto Claude Code's control plane** (`create_claude.hpp`): a task's pause (limit or sign-in), whether
   its context was carried as a summary, resume, stop-and-keep, stop-and-undo, the active account, and the usage
   (`rateLimits()`, else `<prefs>/claude/usage/<account>.json`). The views and the logic use its plain values only.
   On a control plane without U-20 every answer is "nothing", so no pause, banner or meter is drawn.
8. **The limit banner** (plan section 6): "<label> reached its weekly limit (resets Sun 03:00)", Claude Code's own
   words, the cut-off calls, then "Switch to <label> and resume" for each other signed-in account, "Stop and keep
   changes" and "Stop and undo the iteration". A sign-in pause offers "Sign in again" (Settings > Claude) and
   "Resume". During a show only "Stop", which keeps what is on screen. Header Stop on a paused iteration undoes it.
9. **The usage meter** sits beside the account menu: Claude Code's `utilization` as a bar and "Weekly 62%", amber
   from `allowed_warning` or 80 %, red at `rejected`; the tooltip has the window, the reset and when it was seen. With
   no report yet it says so; with no seam, no active account or manual-only it is not drawn.
10. **Captures** (`--capture-ui-open`): `create-details`, `create-filter:<everything|stills|clips|iteration>`, and
    `create-send:<text>` (sent as the person's message whenever no iteration runs, in order).

## Consequences

- Approve and Reject keep today's plan-approval logic; C1 binds them to the decision gate.
- The author on a card is "Orchestrator" for every iteration's result until per-call attribution (E7'; U-8 has landed and keeps the job ids, but not who made each call).
- Badges beyond Clip, comparisons, the viewer window, notes and the Attach button are C1.
- Waiting messages live in memory: closing Studio drops them (they were never sent).

## Amendment (2026-12-06): the first live demo on a real account

- **Enter sends, Shift+Enter inserts a line** (the composer's field validates on Enter and is refocused; Cmd/Ctrl+Enter
  still sends through the registry). The button reads "Send"; trailing blanks are trimmed from the sent text.
- **Thread text is copyable.** The header has **Copy chat** (the whole conversation as plain text,
  `conversationText`). All through ImGui's clipboard.
- **Stop.** No UI cause was found: the header's Stop gate is `taskRunning = !task->finished()`, true in every
  non-terminal state (tested for all of them). The tool calls apply to the live project as they run and the undo entry
  is recorded once, at commit, so "the first change appeared" and "the iteration is nearly done" were 24 s apart in the
  demo (transaction opened 06:33:33, committed 06:33:57); the demo script now asks for six separate changes.
- **Undo of an iteration.** `EditSystem` logs one info line per undo or redo ("undo: <label>"); the entry is renamed
  "Iteration N: <request>" once the Create view knows N (`EditHistory::relabel`), and the menu cuts a long label at 48
  bytes on a character boundary. `EditHistory::isUndone(state)` lets Details show **Undone** (and "Edit > Redo brings it
  back") on an iteration whose edit was taken back. The transaction model is unchanged.

## Amendment (2026-12-06, later): the thread's text is selectable in place

The per-message **Copy** and **Select** buttons and the select mode are gone. Every message, error card and status line
draws its text as a frameless, transparent, read-only multiline `InputText` (`ImGuiInputTextFlags_WordWrap`, no scrollbar,
height from the wrapped text), so it looks like plain text and behaves like a chat window: drag, double-click a word,
Cmd+A, Cmd+C, and a right-click menu (Copy: the selection, or the whole message when none; Select all). The orchestrator's headings, bullets and code blocks
are one field per block (`blockPlainText`: inline bold and code marks are dropped from the text). A selection stays
within one field; ImGui cannot select across several. **Copy chat** remains for the whole conversation.
