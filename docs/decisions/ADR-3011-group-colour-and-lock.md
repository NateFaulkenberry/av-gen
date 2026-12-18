# ADR-3011: Group colours are inherited; a locked group protects its tracks

Status: accepted

## Context

The spec (6.3, 7.3) asks for group colours that child tracks inherit, and for Lock in a group's menu. Owner decision 6:
"hide/show" sets `visible` on the children as one sequence edit that says so; lock is view-and-edit protection in the
strip, saved in the organisation block; no solo.

## Decision

**Colour.** A group's `color` was already in the block (ADR-2900). Its menu now has Colour > No colour and eight palette
colours (`seq::kGroupPalette`: muted, mid-value, told apart by hue). `seq::styleRows` gives every row the colour of the
nearest coloured group at or above it and how many levels below that group it sits. The panel draws:
- a group header's bar and lane tint in that colour;
- a thin bar beside each track's name, and the name tinted toward it;
- each level down a shade lighter.

A group's own colour outranks the one it would inherit.

**Lock.** `"locked": true` on a group (optional and additive, like `arrangedBy`). Rows in a locked group, at any depth,
are marked locked. In the strip a locked track:
- cannot be dragged, and nothing is dropped into a locked group;
- has its visibility dot drawn as an outline that takes no click;
- has Add clip cue, Remove actor, Split and Delete refused;
- is shown in the inspector disabled.

A locked group's Rename, Delete, New group inside and Hide tracks are disabled until it is unlocked. Lock and unlock are
undo entries ("Lock group"). Locking is the person's change, so it makes an agent's group the owner's (ADR-2972); an
agent never locks, unlocks or adds to a locked group.

**Hide tracks / Show tracks.** Sets `visible` on every track in the group as one sequence edit labelled "Hide the
tracks in <group>", since it changes the film.

The group menu also gains New group beside, Select tracks and Move to group; a track's menu gains Move to group, Track
height and Reveal containing group.

## Consequences

- Lock is protection in this panel, not in the engine: `document.patch` and the sequencer tools still edit a locked
  track's animation. Whether agents should respect the lock for animation edits is an open question.
