# ADR-3288: Reading a filmed take is a separate, optional install

Status: accepted

## Context

A person can film an action and have a character do it. The best reader of such a film that may be used in paid work and gives a body that is not SMPL is NVIDIA's GEM-X. Its
code is Apache 2.0, but a part comes from Meta's SAM 3D Body, whose licence bans military and weapons use and is accepted by using it; its weights have a licence of their own.
The weights are 7 GB.

## Decision

- Nothing of it, code or weights, is in this repository or in the app. `tools/film_motion/install.sh <folder>` shows what each part's licence asks, and installs it from its
  makers into a folder outside any repository only after a person has typed that they agree. Every file is checked against its known hash, and the licence texts are saved
  beside it. If Meta's licence no longer reads as it did when the summary was written, the new text is shown and an agreement given ahead of time does not count.
- Two parts that GEM-X's own instructions suggest are left out: the YOLOX person detector (learned from pictures for non-commercial use), replaced by the Mac's own person
  finder; and the EgoHand hand weights (a sign-in and terms of their own), so fingers are not read.
- `film_to_motion.sh` turns a take into a `.bvh`: processor only, with the network off, and the pictures it works on are deleted when it ends.
- The `.bvh` enters like any other motion, through `motion.add`. A character is made the same way with or without it.

## Consequences

One person, whole body in frame, camera still. No fingers and no face: those are put on by hand, as beats of the performance. Feet and turns still need the checks every
performance gets. The Mac is needed for the person finder. Studio reads takes with this
installation, and a person can set it up there (ADR-3296).
