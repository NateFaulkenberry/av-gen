# ADR-3237: A scrub shows what the director wrote when a play shows it

Status: accepted

## Context

A frame rebuilds its finals from the bases and then runs the director, which writes bases. So a play shows a hide, a show
or a step of a ramp one frame after the director decided it. The frame a seek lands on skips the director, because the
replay already ran it at that instant (ADR-800), but its finals were built from the new bases. A scrub to that one frame
showed the change a frame early: in Glowmere Valley 3 the bull was gone at 71.883 s after a scrub and still there in a
play.

A rig that is hidden is not posed. In a play, the frame it was shown again took its "frame before" from the pose it had
when it was hidden, so a motion blur streaked it across that difference. A scrub to that frame did not.

## Decision

- The play is right, and no film changes on that account. The director keeps what each base it changed in its last update held before, in its checkpoints
  too, and the landing frame puts those finals back.
- A hidden rig forgets its frame before. Shown again, it starts without motion. This changes one frame of a play, the
  first after a skinned character is shown again, where motion blur is on.
- A hidden character touches nothing and presses nothing, which was already so, and is now tested.

## Consequences

- A hidden character's last pose still differs between a play and a scrub. Nothing draws it or reads it for contacts.
