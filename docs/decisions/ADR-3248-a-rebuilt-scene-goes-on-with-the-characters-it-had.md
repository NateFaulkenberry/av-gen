# ADR-3248: A rebuilt scene goes on with the characters it had

Status: accepted. Extends ADR-3242.

## Context

Adding, deleting or undoing one object builds the scene's drawn parts again. The bodies kept their places, but every
character's clip player was made new: its walk started over, a blend under way was dropped, and a clip that a behaviour had sped
up went back to its first rate. In a piece that is playing, every edit made every character jump. A scrub put it right.

## Decision

- **A character that is the same goes on**: same node, same skeleton, same clips. It takes the clip and the blend with their
  clocks, the layers with the feet they hold, and the pose it was last drawn in, this frame's and the one before.
- **What was asked of it is not asked again**, since a behaviour may have changed its rate after asking.
- **One that is not the same starts as before**: another file, a changed skeleton, a new name.
- **A scene read again from its document** (a patch, a rollback, some undos) has new bodies too. That is still settled by
  replaying the characters to the playhead (ADR-3242), which gives what a scrub gives.

## Consequences

- What goes on is what the play had, so a scrub, a play and a render agree as they did before. A render makes no edits.
- It costs nothing: the poses are moved and not worked out again.
- A character that is deleted and brought back by an undo starts its clip again until the next scrub.
- What the renderer is given after an edit is what it would have been given without it, order and geometry included. The picture
  still differs a little where distant plants overlap, live and in a render's quality, and a scrub does not clear it. That is
  older than this and is inside the renderer; its cause is not known. It is not the particles, which are equal to the byte.
