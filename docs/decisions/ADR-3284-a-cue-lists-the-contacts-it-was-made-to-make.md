# ADR-3284: A cue lists the contacts it was made to make

Status: accepted

## Context

The contact log (ADR-3233) records feet by watching them. When two hands clap, nothing in the scene knows that they were meant
to, so nothing can answer on that second, and nobody can ask why they did not. A performance made for two knows the second, the hands and the
places on them.

## Decision

A clip cue of a sequence actor may carry `contacts`: from and to (seconds of the clip), a joint and a point in that joint's space, and `with`:
the other actor, its joint and point.

- `seq::plannedContacts` turns cues into plans, in show seconds: speed, loops, and the next cue of either actor, which ends a contact early.
  Pure; no state.
- The contact recorder writes one record for a plan, of kind hand and origin `authored`. It begins at the exact planned second, not at a frame. The gap is
  measured then, on both clips at that second and both bodies' places.
- The record is `touched` when the gap is at most 5 mm or 0.5 % of the smaller body's height, whichever is more. Otherwise it is a failed attempt with a reason:
  `not_there`, `out_of_reach`, or `not_measured` when either body is not drawing its clip exactly as made (`adjust` other than final, still blending).
- Whoever is missing, a planned touch leaves a record: `not_there` also covers a hidden or absent planner. When one of them leaves during the contact, the record ends
  there and still says touched, because they did.
- A contact is written on ONE of the two actors. A plan is part of the recorder's snapshot and the contact key, so play, scrub, a render from part-way and a scan
  leave the same log.
- A file with a contact that makes no sense opens, with a warning and without it; a document edit with one is refused.
- `contact.explain` answers for planned hands.

## Consequences

Light, sound and particles can answer a high five through the one contact log, on its true second. `with` is an object, so a node of the scene can join the actor
as a second kind of partner. Crowds are not planned this way: nothing is stored for each of their members.

A contact that spans a point where a cue is split for a change of speed ends at the split.

## Tests

`tests/unit/test_planned_contacts.cpp`: a made-up pair whose hands meet at one instant only; play = seek = part-way start = scan at 60, 30 and 24 frames a second; each reason; a cut cue; one in the first frame of a cue.
