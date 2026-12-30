# ADR-3420: An agent can read every answer

Status: accepted

## Context

An answer over 24,000 characters lost its `result` (ADR-3101): the agent was told how big it was and which arguments could make it smaller. In a big live project that hit ordinary work. A finished render lists every picture twice, with a hash of 64 characters each, and every frame's hash again; a rehearsal adds the value of everything the keys had set at its strongest moment. `timeline.organise` answered with every group and every route in it, whatever it had changed. `shader.list` and `timeline.list_groups` took no arguments, so "ask for less" had no answer. The work was done and the agent could not see it.

With 600 routes, 35 groups, 230 signal sources and 30 shader layers of 20 inputs, at default arguments: `modulation.list` 364,178 characters, `shader.list` 108,066, `signal.list` 60,745, `timeline.list_groups` 45,250, `director.inspect_capabilities` 29,049, `timeline.find_tracks` 26,282.

## Decision

**A job answers with a verdict.** On an agent's connection `job.wait`, `job.status` and `job.cancel` put `verdict` in the record: whether it worked, how many problems there are and the worst eight in words, the few numbers that matter, and how many files with the first five. The summary line carries the worst problem too. A record over 10,000 characters also loses its long lists (the files after five, the frame hashes, a rehearsal's details and the strongest moment's values); `leftOut` names each as `{part, shown, of}`. Warnings and errors are never cut before anything else is.

This is done where the answer leaves for an agent, not in the job table. The panels, `avgen call`, `avgen serve` and the scripts read the whole record, as before.

**A list is as long as it needs to be.** `modulation.list`, `signal.list` and `shader.list` give every field while the list is under 12,000 characters, and short rows a page at a time above it, with `nextOffset`; a filter or `detail` gives every field. `timeline.list_groups` gives counts instead of members when the groups hold a lot, and one group's members with `group`. An edit of the groups answers with the groups it changed and the totals.

**What is still too large comes in part.** The connection sends the first part of the result, valid JSON with its warnings and error whole, and keeps the whole. One tool, `session.read_answer`, reads any part of it, or of a job's record, a page at a time. An answer is kept by the connection it was sent on, so no other agent can read it; the last 8 are kept, 8 million characters in all, and an id that is gone is said to be gone. Every role has the tool; a connection that is not offered it is not told of it.

## Consequences

- A client of `modulation.list` that wants every route of a big project follows `nextOffset`. So does `avgen call`.
- An organising edit no longer gives the members of groups it did not touch.
- A reconnected agent cannot read answers sent before. It makes the call again.
- `tests/unit/test_readable_answers.cpp` builds the project above and fails when a list or a job's answer at default arguments does not fit, or has no verdict.
