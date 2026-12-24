# ADR-3287: A hand can rest on a thing of the stage

Status: accepted

## Context

ADR-3285 makes two characters' hands meet: a point, the way the palms look, from when to when; the hands are moved until their skins touch, and the touch is measured on the
skins as the engine draws them. Leaning on a wall is the same question with one hand. A rule of its own for walls would be a second system.

## Decision

- The second side of a meeting may be a **thing**: `"hands": ["one.L", "wall"]`. `things` names boxes on the stage: where, how big, how far over the floor, how turned. A box is
  the surface a hand needs, not the look of the thing: the scene has its own wall, rock or table there.
- The settling is the one the high five has. A thing does not give way, so the hand takes the whole correction, not half.
- Measured on every frame of the rest: how far the hand's skin is from the box, how deep in it, and how far the hand has moved from where it first lay. More than the
  distance that still counts as a touch (5 mm, or 0.5 % of the body's height) is a `meet` finding. `push` says a slide is meant.
- The whole skin is measured against each box, 15 times a second: `through` when it is more than 10 mm in. A body that leans on a wall otherwise passes through it unseen.
- With `things` a cast may be one character. `performance.actor` answers where the boxes are in the scene for the start, position, heading and scale asked for.

## Consequences

Doors, tables, rocks and railings need nothing new as long as a box can stand for the surface. A round or moving thing cannot be one yet. Planned contacts (ADR-3284) are still between two actors: a hand
on a thing is not in the scene's contact log.
