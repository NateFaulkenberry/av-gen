# ADR-2262: Typed views of Session results, checked against the output schemas

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/session/views.*`

## Context

Panels reading JSON trees fail at run time when a field is renamed. Main has output schemas for 27 of 98 tools;
level 3 has 66 of 100.

## Decision

1. Hand-written views, parsed tolerantly (a wrong type is a named problem; the rest still parses), only for the tools
   with output schemas **on main**: `session.info`, `transaction.*` and `job.*` (`JobView` also reads an in-process
   `JobRecord`).
2. A test checks every top-level field a view reads against its tool's `outputSchema`, that the schema's required
   fields are read (or knowingly not), and that a real envelope from a real session parses with no problems.
3. Views for level 3's schemas land with its merge, in the modules that bind them.

## Consequences

- A schema change fails a named view in the CPU suite.

## Revisit triggers

- Level 3 merging.
