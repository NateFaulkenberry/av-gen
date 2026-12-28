# ADR-3250: A planned hand can meet a thing of the scene

Status: accepted. Extends ADR-3284 and ADR-3287.

## Context

A performance can put a hand on a wall and hold it there (ADR-3287), but the scene did not know of it: a planned contact named two
actors. So a mushroom could not light up when it was touched, and nobody could ask why a hand had missed it.

## Decision

- **`with` of a planned contact may name a node**, `{"node": "mushroom"}`, or a layer of a terrain's plants, instead of an actor. It becomes one ordinary record in the one
  log, at the planned second, so rules, signals, sounds and marks answer it with nothing added to them.
- **The distance is measured to the thing's drawn surface**, its nearest triangle, with the hand where its clip has it at that second. What hangs from the node counts as part of it, and
  of many copies the nearest counts, or `instance`. A `point`, with a `normal` out of the surface, names one place instead. A hand up to 5 % of the body's height beside the place is still on it.
- **Touched** is 1 cm or 1 % of the body's height, whichever is more. That is twice what two hands are allowed, because the point in the palm stands for a whole hand. Into the surface counts as touched and is given
  as a distance under zero, up to 5 % of the height; a sheet has no inside, so further behind it is away from it.
- **A miss is a record too**, with its reason: `not_there`, `out_of_reach`, or `not_measured`. `contact.explain` answers with the distance in centimetres and the place of the nearest surface.
- The joint need not be a hand's. The hips on a seat or the back on a wall are recorded the same way, as a `body` contact.
- `performance.actor` takes `things`, the scene's node for each box the performance was made at, and writes the contacts itself.

## Consequences

- An edit forgets a planned hand on a thing that it changed, until the next scrub, and keeps the others (ADR-3251).
- The surfaces are collected once, when the scene's contacts are set up, for the things a plan names and for no others. A piece without such a plan does nothing new.
- Every triangle of the thing is looked at, once for each planned contact, at the step where it begins.

## Limits

- It says whether a hand touched. It does not move the hand: characters that work out a reach by themselves are left out by decision (03-plan.md, section 9).
- The gap is measured as the contact begins. Whether the hand slides later is what `performance.check` measures.
- The surface is the one at rest: wind that sways a plant, or shader displacement, is not in it.
- A thing that moves is measured where it is at the step that follows the planned second, at most a frame later.
- A rigged node has no surface here; a character is named by its actor.

## Tests

`tests/unit/test_planned_contacts.cpp`, `[adr3250]`: gap at 60 and 24 frames a second for a hand on, short of and in a wall; play = seek = scrub with a still and a moving wall; one place on it; each
reason; a rule that answers; what `contact.explain` says; the file.
