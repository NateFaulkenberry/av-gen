# ADR-3001: Agents find tracks with `timeline.find_tracks`, and organise by search

Status: accepted

## Context

Each phase ships its agent-facing tools with it (the owner, 2026-12-18). The organising pass is to use filters once
they land.

## Decision

**`timeline.find_tracks`** is a read tool, safe during a live show, and given to the orchestrator, the engine agent
and the art agent. It runs the panel's own search (`seq::TrackIndex`, ADR-3000) on the engine's state. It takes:
- `text`;
- `activeAt` (a second);
- `clipsFrom` and `clipsTo`;
- `limit`.

It returns the count and, for each track, its id, node, the groups above it and its clip names.

In a **`timeline.organise`** plan, a group may name `match`, words a search finds. The tracks found join the group
after any it names. So "put everything with *alien* in it in Aliens" is one call.

The role prompt and the scene-authoring skill mention both.
