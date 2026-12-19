# ADR-3066: a rig's copies share its clips until one changes its own

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-086 (rigs are copied per node instance), ADR-821 (clip semantics are shared by every copy of a rig, since
the clips are not edited after load).

## Context

`Composition::rebuild` copies an asset's rig for every node that places it, and the copy took every clip's keyframes
with it. Neon Dreams places its cast many times over (73 clips a body): copying `SkinnedRig` was 1.27 s of the open, almost
all of it allocating and copying `AnimationChannel` vectors (Phase 1 `sample`).

## Decision

`SkinnedRig::clips` is a `scene::ClipList`: a shared, copy-on-write list. Reading is the vector's const interface (or the
vector itself, by conversion, for every function that takes one). A change goes through `mutate()` or one of the named
mutators (`push_back`, `emplace_back`, `reserve`, `clear`), which copy the clips first when another rig still shares
them, so a change is never seen by the rig it was copied from. `sharesWith` answers whether two lists hold the very same
clips.

## Consequences

A copied rig costs a pointer for its clips. Nothing that only reads clips changed; the loader's `push_back` builds the
list before anything shares it.
