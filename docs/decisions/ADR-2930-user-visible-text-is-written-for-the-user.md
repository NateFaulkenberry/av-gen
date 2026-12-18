# ADR-2930: User-visible text is written for the user

Status: Accepted

## Context

Tooltips, hints, panel descriptions, status lines, notices and the `--help` text had collected development vocabulary:
ADR numbers, plan and phase ids (`E1`, `G-6`, `Phase F`), tool and script names, and process wording ("for now",
"unchanged", "the owner's decision", "engineering panel"). A person using Studio cannot look any of these up, and several
tooltips ran to a paragraph of explanation that the control's label and range already gave.

## Decision

- A string a person can see in `src/ui` or `src/app` says what the control does or what the person needs to know, in a
  few plain sentences. Real units, ranges and costs ("costs GPU time", "no effect without terrain") stay; narrative about
  how the feature came to be does not.
- No ADR number, plan or phase id, script name or internal tool name appears in such a string. `--help` text may name
  flags and environment variables, never an ADR.
- A tooltip that only repeats its label is deleted.
- The Advanced workspace reads "Every panel: world building, sequencing, graph, MIDI and diagnostics".
- Where a feature is not offered by the connected engine, the sentence says "not available", not "not in this build".
- `tests/unit/test_ui_copy_guard.cpp` fails if a string literal in `src/ui` or `src/app` (comments and `log::` calls
  excluded) contains `ADR-`.
- The descriptions in `examples/index.json`, which the Examples menu shows as tooltips, follow the same rule.

## Out of scope

Code comments, log output, test names, and the agent-facing JSON and tool text in `src/api`.

## Consequences

Strings are shorter and carry no cross-references; the reasoning behind a behaviour lives in its ADR and in the code
comment beside it, not in the interface.
