# ADR-3371: A reviewer looks at the pictures, and what the person approved is kept

- Status: Accepted (feat/reviewer-role).
- Extends ADR-2413 and ADR-2451 (Studio's delegated agents) and ADR-3087 (the art agent's read guard).
- Code: `src/ai/agent_roles.*`, `src/ai/context.cpp`, `src/ai/approval_tools.*`, `src/params/approved_list.*`,
  `src/api/picture_tools.*`. Tests: `tests/unit/test_reviewer_role.cpp`, `tests/unit/test_api_jobs.cpp`,
  `tests/integration/test_claude_delegation.cpp`, `src/app/e2e/tests_approved.cpp`.

## Problem

The assistant reported visual work as finished that a person saw at once was not. Whoever made a change looks for that
change; nobody looked at the whole picture. And things the person had said were right were reopened later, because
nothing kept what they said.

## Decision

**The reviewer** is a third agent beside the engine and art agents (Opus, high, on by default; Settings > Claude > Agents
switches it off).

- It changes nothing. `roleMayCall` holds a list of 19 tools, not a rule about read-only ones, so a tool added later is
  closed to it until it is named there. Of Claude Code's own tools it has Read and Glob, held to the project folder by
  the art agent's guard; no web, no search in files, no skills.
- `render.capture` on its connection writes only a new `.png` under `renders/visual-review/`. The engine enforces it from
  the connection's role. `output.list` leaves that folder out unless it is asked for by name, so the reviewer's pictures
  are not results. (`renders/review/` was taken by the automatic review set.)
- `picture.crop` cuts out a part of a project picture and enlarges it (CPU job, new file under
  `renders/visual-review/crops/`).
- The orchestrator gives it the brief, the references, the approved list and the pictures, never what was changed. A new
  reviewer each time. Nothing visual is reported as fixed until a review of current pictures no longer lists it.

**The approved list** (`approved` in the project; `project.approve`, `project.withdraw_approval`) keeps what the person said
is right, in their words. Only the orchestrator writes it among the agents; the person can remove an entry in Overview.

- It is not an edit. It is outside transactions, undo, snapshots and `document.patch`: undoing a request does not unsay
  what the person said. A rollback leaves the project unsaved when an approval was made meanwhile.
- **It locks nothing.** No tool reads it to refuse an edit, and a test names every source file that may read it. It stops
  agents from reopening a thing on their own; the person's newest request wins. The orchestrator says at the start of its
  reply that the thing was approved, when, and that the request replaces the approval, then does the work and removes the
  entry. For a broad request it names what it left alone. The other agents report what they left alone, or whose look
  their work changed, and the orchestrator passes it on.
- The key is written only when there is an entry, so older projects keep their file.

## Known limits

- The two-round rule (after the second review that still lists an item, stop and show the person the choices), the
  "approved earlier" part and everything the orchestrator is told to say are instructions to a model. Nothing in the
  engine counts rounds or checks a reply.
- An approval names a thing in words, not a node. Whether a request touches it is the agent's judgement.
- Remove in Overview is not undone with Cmd+Z.
- The reviewer sees stills and a clip's frames, not motion. What flows or loops is judged from evenly spaced frames over at
  least 5 to 6 seconds; a fault with a longer period is missed.
