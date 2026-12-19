# ADR-2771: a request's reply ends with what stays in the project, measured from the project

Status: accepted (2026-12-14), ai/114-render-camera-moves

Builds on ADR-2174 (a transaction's `affected` block, from the documents before and after), ADR-2153 (one transaction per
iteration), ADR-2770 (the render-only camera move that removes the cause of the incident below).

## Context

In the owner's project the assistant changed `camera/orbitSpeed` to make one video, told the owner to save, and did not say the
camera would now orbit in every view. The change set already knew (`affected.parameters.changed`) and the Create panel listed
the paths, but the model's closing words are written before the commit and said nothing, and the list had no values.

## Decision

1. `SnapshotStore::affected` adds `values`: for each parameter whose base value changed, `{target, before, after}` (the first
   200; `parameters` still names every path).
2. `ai::persistentChanges(affected)` (`ai/persistent_changes.{hpp,cpp}`) turns the block into lines a person reads
   ("camera/orbitSpeed 0 -> 0.3142"): parameters with their values, routes and nodes added, removed or changed, and the
   timeline, presets and sequence when they differ. Files written beside the project and job ids are not state and are left
   out: a render's own output is not a "change that stays".
3. The model can ask: `project.changes` (read-only, on the session) returns that list for the open transaction, measured
   against the document at the transaction's begin. The orchestrator and engine-agent instructions say to prefer render-only
   settings for a one-off output, to say plainly when persistent state changed (what, old and new value, that it stays after
   a render, how to undo it), to offer to put it back, and to call `project.changes` before the closing reply.
4. The reply cannot omit it: when the transaction commits, `ControlPlane` sets `TaskOutcome::persistentChanges` and appends
   "What stays in the project after this request (undo the request to put it back, or ask me to):" and the lines to the
   outcome's `summary` (the text the Create panel and the journal show), up to 12 and "and N more". A request that changed
   nothing that stays (a render, a question) gets no footer.

## Consequences

The footer is added even when the model already described the change in its own words; the repeat is the price of a list
the model cannot forget. The Create panel's change-set tree, which already listed paths with edit buttons, is unchanged.

## Amendment (2026-12-19): no footer on every reply

The owner does not want "What stays in the project after this request" closing every reply that changed something: the
Create panel's change list already shows every change, measured, with its undo. Decision 4 is withdrawn: `ControlPlane` still
sets `TaskOutcome::persistentChanges` (the change list and `project.changes` read it) but appends nothing to the summary,
and `persistentChangesFooter` is removed. The orchestrator's "Say what stays" instruction becomes "Flag surprising side
effects": it mentions a lasting change only when the person did not ask for it (the orbit-speed incident above), with its
old and new value and that undoing the request puts it back, and calls `project.changes` only when it needs to check. The
engine agent's own instructions are unchanged (its report goes to the orchestrator, not to the person).
