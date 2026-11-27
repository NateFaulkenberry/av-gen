# ADR-2295: Go to Anything (Cmd+K) over commands, workspaces, recent projects and Help

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; plan section 5.7)
- Code: `ui/shell/palette_logic.*` (ImGui-free, tested), `ui/shell/shell.cpp` (`drawPalette`)

## Decision

A 560 pt popup at the top centre. With no prefix it lists commands (workspaces among them), then recent projects,
then Help topics; `>` lists commands only and `?` Help only. `@`, `#` and `/` (scene nodes, assets, parameters) show
one disabled row saying they arrive with the Inspect workspace. A gated command is listed greyed with its reason. In
Perform only live-safe commands are listed. It is not a runner for the Session's tools.

## Consequences

- Ranking: prefix, then word start, then substring, then subsequence; usable commands above gated ones.

## Revisit triggers

- Phase D adds the `@ # /` sources through debounced Session reads.
