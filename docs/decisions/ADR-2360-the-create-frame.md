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
   filter down to the slot, uploads in `pump` (at most four a frame), the least recently drawn slot reused when full
   but never one drawn in the last frame (more images asked for each frame than there are slots would otherwise swap
   the same ones in and out; the extras wait). A result card asks only when its thumbnail is on screen.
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

## Amendment (2026-12-06, later): the thread shows an iteration as it happens

- **Cause.** Claude Code's stream was never buffered: the control plane already read each `assistant` message as it came and
  appended the model's text (`Plan`, `ModelText`) and every tool call (`ToolStarted`, `ToolCompleted`) to the task's
  steps, live. The Create thread (decision 2) was built from the journal's messages and the failure cards only, with
  "tool calls are not in it": the person's message and the orchestrator's closing words were the only rows, and the
  closing words are journaled when the task ends. A 26-second, 15-call iteration therefore drew nothing until its last
  frame.
- **Live rows.** For an iteration with a live task, `liveRows` adds, in the order they happened: each assistant text
  block as its own Orchestrator message, one compact **Activity** row per tool call (the tool's title and a short target:
  the call's `path`/`name`/`id` and its scalar `value`, set on the step as `Activity::target`), running until its result,
  and a **Working** row at the end ("Working: <current step> (N steps, S s)"). More than six calls in a row show the newest
  six and a "N earlier steps: Details > Steps" line. The closing message is the journal's; a last text block equal to it is
  not shown twice. The rows use the existing row kinds' path (Orchestrator) or two new kinds (Activity, Working), so the
  per-message text widget is unchanged. Stop was already enabled in every non-terminal state and stays so.
- **Stop.** Unchanged: it cancels the running call, rolls the iteration's transaction back as one, and ends Claude Code's
  turn. The thread now says what it had applied: "Stopped after N steps. It had changed <step: target>; ... All of it was
  rolled back." (from the steps whose tool mutates the project, `Activity::mutates`), and those steps' rows read "rolled
  back". One transaction and one undo entry per iteration are unchanged (the entry is recorded at commit).
- **Stop waits for the exit.** Measured on the real Claude Code (2.1.330): a SIGINT ends the turn (`result` at +0.05 s) and
  the process exits about 0.4 s later. The plane used to call the child ended at the `result`; a message sent in that gap
  was written to a child that was leaving and failed with "stopped before it answered (exit 0)". It now waits for the exit
  (1.5 s after the `result`, 5 s at most, then the process group is stopped), so the next message always resumes the same
  conversation. Stop to end: 0.4 to 0.6 s in four real runs.
- **Caps.** An iteration ended by the turn, tool or time cap keeps what it did and may have no closing message; the thread
  says so ("Turn budget reached: stopped after 13 model turn(s)").
- **Harness.** `tests/integration/test_create_live_harness.cpp` (hidden `[.create-live]`, `AVGEN_CREATE_LIVE=<scenario>`)
  drives Create on the real Claude Code through Studio's own launch setup with no person, and records a timestamped timeline
  (thread rows, steps, Stop, end, Undo, the parameters read back). `nameIterationEdits` and `composerSendText` moved from the
  view into `create_logic` so the harness and the view run the same code.

## Amendment (2026-12-06): C1, the result viewer and the review set

- **The viewer** (`result_viewer.*`, decisions in `result_viewer_logic.*`) sits over the results rail. Modes: single,
  A|B wipe (a draggable divider), side by side, and flip (Space, or the Flip button again, toggles A and B in place).
  One zoom and pan is shared by both images (wheel zooms at the cursor, drag pans, double-click or Fit resets, 1:1 shows
  source pixels up to the 1920 x 1080 the viewer's cache keeps). A and B are picked from the two combos, by clicking a
  card (A) or Shift-clicking it (B), or from the card's menu. Default: the newest iteration's first review moment
  against the previous iteration's same moment (amended 2026-12-29, the owner's request: the mode is the person's alone.
  It starts Single; a default, a late counterpart and `showMoment` choose A and B and leave the mode, which is kept
  between sessions (`general.reviewViewMode`); only choosing B takes Single to Wipe. A mode by itself is not a
  comparison that holds new results back: a chosen result, a moved divider or Flip left on B is); a person's picks stay until another iteration arrives (ADR-2650: not
  while they are compared, noted, zoomed or played). Stills only: a
  clip stays a card and opens in the system player. Not built: the pixel readout and the difference heat map.
- **Older version.** A result whose manifest says `current: false` reads "older version" on its card and in the viewer
  (it was made from an earlier state of the scene). The rail is still built from `output.list`; a result belongs to the
  iteration that asked for it (the `review` record) or else to the run that made it.
- **The review set** (`review_set_logic.*`, `review_driver.*`). When an iteration of this run finishes Done and changed
  something, the driver renders four moments through `render.capture` (`history: seek`, the project's tier) to
  `renders/review/it<N>-<moment>.png`. The moments come from `sequence.get_state` (cues and sections, spread across
  them, topped up with fractions of the duration; fixed seconds when there is nothing) and are kept in the journal, so
  every iteration renders the same ones. Journal records: `reviewset` (`enabled`, `moments`; last wins) and `review`
  (per iteration: moment, time, job id, path, error; a later record supersedes). The switch is the Results header's
  "Review frames" checkbox (per project); a show skips the auto-render and "Render now" does it on request.
- **The notes' hook** is `ResultViewer::overlay` (called once per pane with the card, the pane's visible rectangle and
  the whole image's rectangle), `claimsInput`, `panes()` and the `toImagePoint`/`fromImagePoint` mapping; see the head
  of `result_viewer.hpp`.
- **Capture:** `--capture-ui-open create-viewer:<single|wipe|side|flip>`.

## Amendment (2026-12-07): Stop is the composer's button; no writer banner

The owner, after the live demo, made two changes:
- **No writer banner.** The one-writer guard's banner with Stop came and went with every task, and moved the whole
  window. It is gone. The status bar's agent item says Claude is working and opens Create, and a refused edit still
  raises its notice.
- **Send becomes Stop.** While an iteration can be stopped and the message box is empty, the composer's Send button
  reads **Stop** and runs the same command (`create.stop`), as a chat app's send button does. Typing turns it back
  into Send, which queues the message for the next turn as before; Enter always sends. The header no longer has its
  own Stop, so nothing in the header changes width while a task runs.

## Amendment (2026-12-07, later): notes in the result viewer

The notes (ADR-2277 amendment) use the viewer's hook, so a note pinned on a result's picture shows in the viewer's panes,
and the Note tool works there.

- **Image coordinates throughout.** A note stays normalised to its picture (0..1). Each pane draws it through
  `fromImagePoint` against the whole image's rectangle and clips to the pane, so a note tracks zoom, pan, wipe (each side
  draws its own result's notes) and side by side (both panes, one transform). A gesture is stored through `toImagePoint`
  and clamped to the picture, so a drag released off the picture still makes a box.
- **Wiring.** `ResultViewer::overlay` draws the notes of the pane's result (`NotesController::drawViewerPane`);
  `claimsInput` is true while the Note tool is on (the viewer then does not pan or move the divider; the wheel and Space
  still work); a new `toolbarExtra` hook puts the **Note** button on the viewer's toolbar line.
- **Pointer rules.** The pointer is "on the picture" only inside both the pane's visible rectangle and the image
  (`pointerOnPicture`), so a zoomed image's off-pane part, the letterbox bars, and the other result's side of a wipe take no
  click. A gesture belongs to the pane it started on; the other pane's overlay call leaves it alone. Hit tests for pins and
  boxes are the same functions that place the marks (`notes_viewer_logic`).
- **Snap.** A note made in the viewer snaps through `render.probe` at that result's own moment, with the aspect of the
  picture the pane shows. Its compose window is drawn after the viewer (`drawViewerCompose`).
- **Capture:** `--capture-ui-open create-note-viewer` pins scripted notes on A (and B).
- **Snap radius, decided.** The viewport pick reads the one pixel under the point, as a click does, so a pin between two
  objects finds none and says so ("Nothing is under that point"); the note is kept unsnapped and can be snapped to the
  selected node from the list. A search radius was considered and left out: it would attach a note to a neighbouring node
  without the person asking, which is worse than none.
- Tests: `tests/unit/test_notes_viewer_logic.cpp` (the mapping through zoom/pan/wipe/side by side, the gesture, the pointer
  rules, the hit tests).
## Amendment (2026-12-07): decision cards and the show-hold card (C1)

Built on the engine's decision gates (ADR-2391). A task the engine holds is Held, for a question or for a show; the Create
frame draws what the person needs to settle it, in the thread, and the engine's own contract is unchanged.

- **Status wording.** Held is the project's, not the account's, so it has its own words and no longer reads "Needs your
  decision" (that stays the Director's plan): **Waiting for you** (a decision), **Held while the show runs**, **Show ended:
  Resume?**. `IterationStatus` gains `HeldDecision`, `HeldShow` and `ShowEnded`, refined from `task->hold()`; the header chip,
  the section marker and the status bar's agent item use them, and the writer guard still counts a Held task as holding the
  writer. Approve and Reject stay for a Director plan only.
- **The card.** One inline thread row (kind Held), built by `create_decision_logic` from `hold()` and the open decision: the
  engine's prompt and option labels, verbatim; an option that throws the person's own unsaved work away (Discard) drawn red, and every other answer in the primary colour; the default (cancel or no) is the
  first button and never a destructive one; no countdown, because there is no timeout. A decision's card wins when a show
  also holds, with the line that an answer given during a show is recorded but not applied. The buttons are the plane's:
  `answerDecision(id, option)`; `resumeCurrentTask()` on the show card once the show has ended (it is refused while the show
  runs, and there is no override); and Stop as **Keep what it did** or **Undo now** on a quieter second line ("Or stop:", small buttons), which during a show reads **Undo now
  (the audience may see a stall)**. The composer's Stop (which replaced the header's) on a Held task keeps under a running
  show and undoes otherwise; the legacy AI panel draws no card, and its Cancel already stops a Held task.
- **The journal.** The engine does not write it. `CreateModel` installs `ControlPlane::setDecisionSink`, queues each closed
  `DecisionRecord` (the sink runs on any thread) and appends `{"v":1,"type":"decision","id","iteration","kind","prompt",
  "tool","options","default","answer","answeredBy","applied","note","at"}` on the next frame; an older reader skips it as an
  unknown type. `foldJournal` reads it (superseded by id, unknown fields kept), `IterationLog` keeps it on its iteration, and
  the thread shows each closed decision as a compact row ("<prompt> You chose Cancel." / "Stopped before you answered." / "...
  but it was not applied: <why>"), live or after the project is reopened.
- **Lifecycle tools.** `setAgentMayChangeProject` stays false by default (the owner's call); the Save / Discard / Cancel card
  is tested with a test-only flip.
- **Capture.** A batch `--ai-script` run now stops at a Held task and leaves it to the session, as it does for a Director
  proposal, so `--capture-ui` can photograph the card.
- Tests: `tests/unit/test_create_decisions.cpp`, `[ui][decisions]`.

## Amendment (2026-12-31): Copy Chat is gone

The header's **Copy Chat** button and `conversationText` are removed at the owner's request. Single messages and errors are
still selected and copied in place.
