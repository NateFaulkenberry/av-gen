# ADR-2972: A timeline group records whether the owner or an agent arranged it

Status: accepted

## Context

The owner's rule (2026-12-18): agents organise the timeline by default, but never move, rename, regroup or delete
groups or tracks the owner arranged by hand unless asked. They may add a new track to the owner's group when the fit
is clear. The block (ADR-2900) did not say who made a group.

## Decision

A group may carry `"arrangedBy": "agent"`. Absent means the owner's. The field is optional and additive, so the block
stays at version 1: a build that does not know it drops it on save, which makes the group the owner's, the safe side.
`fromJson` refuses any value other than `agent` or `owner`.

Every write of the block is stamped by who makes it (`seq::stampArrangement`): the `timeline.*` tools, `document.patch`
of `timelineGroups`, and the panel's own edits. Who is decided by the call's actor (`api::timelineArranger`):
`person`, or no actor at all (a test, a headless tool run), is the owner. Every other role is an agent: `assistant`,
`engine`, `art`, and any outside client (`mcp:...`, `cli:...`).
- A group an edit creates is its maker's.
- An owner's change to a group's name, colour, members or place makes it the owner's.
- An agent's edit never makes an owner's group the agent's.

Before an agent's edit is installed, `seq::agentEditRefusal` compares the block before and after. It refuses, as
`FailedPrecondition` with nothing changed, when an owner's group would be:
- deleted, renamed, recoloured, or moved to another parent;
- missing a member, or have its members reordered;
- given anything except a track that no group held before, added at the end.

`timeline.fold` and `timeline.organise` leave an owner's group's fold state alone when an agent calls them. Root-level
tracks are nobody's: an agent may group them.

## Consequences

- A group an agent made becomes the owner's the moment the owner edits it, and from then on the agent leaves it alone.
- A track the owner left at the top level can be grouped by an agent; that is the default organising.
