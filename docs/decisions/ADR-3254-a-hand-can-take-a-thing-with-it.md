# ADR-3254: A hand can take a thing with it

Status: accepted. Extends ADR-3250.

## Context

A performance can touch a thing of the scene, but the thing stayed where it was. Keying it by hand along a captured arm never fits,
and keys, saves and undo steps would then hold a place that is only a consequence of the performance.

## Decision

- **`"carry": true` on a planned contact with a node.** From `from` to `to` the thing goes with the joint, turned as it was at the touch. Then it stays where the hand left it.
- **The place is worked out, never stored.** The hand's place at a second follows from the body's place and its clip at that second. What the hand holds follows from both places at `from`,
  and where it is left from the hand at `to`. So play, seek, scrub, a loop and a render from part-way have the thing in one place, and a jump past the end needs nothing played.
- **A seek has a keyed thing at the key's own value**, as a play does. It used to add the key's distance from the authored value to that value, a rounding away, and the two records of
  contacts then differed in their last bits.
- **Nothing is written to a parameter.** The one function that says where a node is answers with the carried place; saves, undo steps and presets hold the authored one. What edits a
  place (the gizmo, a move, grouping) starts from the authored place as well.
- **It needs the touch.** The gap is measured as ADR-3250 does, at the planned second. A hand that stopped short takes nothing.
- **Hand to hand** is a second carry of the same thing. The later one takes it where it is, so nothing jumps, and the earlier one ends there.
- **A thing put down** is a body to the contact system, so its landing is a contact. The gap to the ground at `to` is measured and reported.

## What is said

`contact.explain` answers with `carry`, and the log warns once.

- Not carried, with the reason: no such node, joint or clip; not shown; no surface; the hand's distance in centimetres; the character hangs from the thing or is carried itself; the thing floats or
  an entity drives it; a signal drives its place, its parents' or the character's; the clip is not drawn as made (`adjust` is not final, or it is still blending in).
- Carried, with a note: the thing's own keys move it until the touch and not after; what it hangs from moves; another hand takes it early; the next clip begins, or the clip starts over or
  hands back to another, and it is let go then; the clip ends first and the hand holds its last pose.
- How it was left: `rests`, `in the air` or `in the ground`, with the gap.
- An actor or one copy of many cannot be carried: the file is refused.

## Limits

- Fingers do not close by themselves, and the hand is not moved. The clip does both.
- The thing is rigid in the hand and does not fall: one let go in the air stays there. Dropping and throwing come later.
- A light that rides the thing goes with it. A light inside an imported model stays where the scene was built, carried or moved in any other way (ADR-278).
- `performance.actor` writes contacts with things, but none that carry: the pick-up and the put-down are joined by hand into one.
- The next clip, or a loop, ends a carry. A thing carried while walking is therefore one performance, with the walk in it.
- A person's drag moves the thing's own authored place by what was dragged. Out of the hand's reach it is no longer carried.
- A carried thing presses plants aside as any moving body does (ADR-3235), and a wide blade under its middle can be pulled into a sheet.
- An edit during a show is looked for when the show is over (ADR-3251), so a carry edited then is worked out again only afterwards.

## Tests

`tests/unit/test_carrying.cpp`, `[adr3254]`.
