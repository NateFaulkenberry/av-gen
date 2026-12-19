# ADR-3067: a rig's clip semantics are measured in parallel

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-821 (clip semantics: loop or one-shot, flight and peak, plants; measured on first request).

## Context

The first frame after Neon Dreams opened asked for its rigs' clip semantics (`seq::applyAnimation`), and measuring them
took 1.4 s of that frame on the main thread (Phase 1 `sample`). One clip's semantics depend on that clip, the skeleton and
the settings alone: the scratch pose is reset at the top of each clip.

## Decision

`clipSemantics` measures the clips on up to eight worker threads, each with its own scratch pose, and gathers the results
in clip order. The table is the serial loop's table (a test compares every clip measured together with the same clip
measured alone).

## Consequences

The first frame waits for the slowest worker's share of the clips instead of all of them. The work is the same; it is
measured where it always was, on first request.
