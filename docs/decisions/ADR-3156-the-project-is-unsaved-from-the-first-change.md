# ADR-3156: A project is unsaved from the first change inside a request, not from its commit

Status: accepted. Amends ADR-2154 (the revision counters), which said a call inside an explicit transaction is not bumped
and the transaction bumps once at commit.

## Context

In the owner's warm-up, agents made many scene and project edits in one Create request. The orchestrator checked with
`project.diff_saved` and it reported 492 unsaved changes, while Studio's flag (`session.dirty()`, which draws the
unsaved marker and decides whether closing asks) said there were none. Nothing in the project was lost, but the person
had no sign that a long request had changed their project, and a close or a quit at that moment would have had nothing to ask.

The cause is in `Session::runOnHost`. Every call a request makes joins the request's one explicit transaction, and a call
inside it does not bump the project revision (ADR-2154: "once, at commit", so the commit is one revision and one
undo entry). `revisions.dirty` is `project != savedAt`, so while the transaction is open the counters have not moved, and
the flag is false however much the project has changed. A request runs for minutes, and longer while it waits on a
decision or a show.

Checked, so as not to guess: after the commit the flag was already right (the commit's history entry bumps), and undoing
the request back to the saved state was already clean. Only the time between the first change and the commit was wrong.

## Decision

The first successful call in an open transaction that changes a clean project bumps the revision at once (the edit
history's own bump, `Engine::bumpProjectRevisionFromHistory`, so what the history remembers about its states is not
invalidated and an undo back to the saved state is still clean). From then on `dirty` is true. Calls after it do not bump
again, a project that was already unsaved needs nothing, and the commit still bumps once for the whole request.

- A rollback puts the counters back to what they were at begin, as before: a request that is stopped leaves a clean
  project clean.
- A save inside the transaction clears the flag (`savedAt = project`); a change after it sets it again.
- A read, or a call that fails, changes nothing.

`session.info`, the Studio store, the title's marker, the status bar and the close question all read the same
counters, so all of them follow.

## Tests

`tests/unit/test_api_revisions.cpp` (the first change marks the project, once; through Studio's history sink, one undo, and
the undo is clean; a save inside and a change after it); `tests/integration/test_agent_edits_dirty.cpp` (a Create request
whose engine agent patches the scene and sets a parameter, played by the fake `claude`: dirty while it still runs, and
`diff_saved` agrees); Studio E2E `project.agent-edits-unsaved` (the same request, with real input: unsaved while it runs and
after it, and closing asks).
