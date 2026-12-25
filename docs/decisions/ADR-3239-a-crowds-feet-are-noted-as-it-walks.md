# ADR-3239: A crowd's feet are noted as it walks

Status: accepted

## Context

A crowd's contacts were counted when somebody asked and noted nowhere (ADR-3231), so nothing could answer them.

## Decision

- **The crowd's own step notes each footfall**, with the time within the step, the place, how hard it was and what it was
  on, when the scene has a rule that could answer one. Otherwise it notes nothing and costs nothing.
- **The notes are part of the crowd's state.** They go in its checkpoints, which share what has not changed, so a scrub has
  the footfalls a play had. A rule that needs them, or ground that changes under them, starts the crowd again.
- **They are not in the contact log.** The log is for those a person would ask about by name. The tools count a crowd's
  footfalls and what they set off.
- **They feed the same rules**, and take from the crowd's share of the answers.

## Consequences

- The first time a rule could answer a crowd, the crowd is walked again from its start.
- A million footfalls are kept, which is two hundred people walking for three quarters of an hour; then the oldest go.
