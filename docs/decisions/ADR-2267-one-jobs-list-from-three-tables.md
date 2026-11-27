# ADR-2267: One jobs list from Studio's three job tables

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/job_feed.*`

## Context

Studio's jobs live in the operator session's table, the assistant's session's table and `Application::studioJobs_`
(the Render panel, the queue, the command line).

## Decision

A `JobSource` per table; each watches its table's listener with a flag only, and the feed re-lists a table when the
flag is set, and every table at the poll's cadence (a new record raises no event). The merged list keeps held and
paused as states. The headline job is the running one furthest along.

## Consequences

- One list for the status bar and the Render workspace; nothing waits on a job.

## Revisit triggers

- U-10/E29: one host-scoped `job.list` deletes the adapters.
