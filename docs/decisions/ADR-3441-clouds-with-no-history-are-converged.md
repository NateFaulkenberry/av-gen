# ADR-3441: clouds with no history are converged on that one instant

Status: Accepted

## Context

The cloud march is jittered per pixel and per frame, and the temporal resolve (ADR-2100) averages it over frames. A
frame with no history was therefore one raw march: coarse speckle and weave. It showed in a capture or render with
`preRoll: false` (used for a quick look, the pre-roll being slow in a heavy scene), in the first frames of any render
from 0, on the first frame after a camera cut and after a seek, and read as a fault in the mist. A frozen clock in a
window was as bad in the end: every draw blended the same jitter until only that one march was left.

## Decision

- A frame with no cloud history runs the march and the resolve `kCloudConvergeRounds` (12) times on that one instant,
  with the jitter of the frames that would have come before it, averaged evenly. The last round is the frame's own. No
  engine update and no other pass is repeated. Each round is submitted and finished before the next, with the march's
  own banding, so no submission holds more than one frame's march does.
- A render converges every such frame: frame 0, a cut, a quick picture. One exception keeps a pre-rolled range bit for
  bit: the first frame a mid-film pre-roll draws has no history only because the pre-roll starts there, so it marches
  once as before. Warm-up frames do not converge.
- A window converges only a scene it has not drawn, and never during a show. A cut, a seek or a resize in a window is
  left to the frames that follow (the parked clock of an editor runs on, so it settles in under a second): no frame of
  a running picture is made longer.
- A window's frames held at one instant advance the jitter, so a frozen picture stays averaged. A render never draws
  one instant twice, so it is unaffected.
- No switch for the old look. `AVGEN_CLOUD_CONVERGE_ROUNDS=1` is the measurement arm.

## Measured

A lit synthetic cloud sea at 960x540 on the development Mac (shared, one run per count), the first frame after a cut.
"Levels" is the mean difference per colour byte from a picture that had been playing for 90 frames.

| rounds | levels | frame, ms |
|---|---|---|
| 1 | 1.046 | 15 |
| 2 | 0.515 | 30 |
| 4 | 0.271 | 39 |
| 8 | 0.153 | 103 |
| 12 | 0.116 | 166 |
| 16 | 0.104 | 205 |
| 24 | 0.103 | 300 |
| 32 | 0.114 | 395 |
| 64 | 0.162 | 817 |

12 was taken: 16 and more buy nothing that can be seen. In the GPU test's 256x144 sea one march is 2.6 levels from the
played picture, and a window holding a frozen clock stays at 0.12.

## Consequences

The first frames of existing scenes with clouds change (the owner accepts this). `preRoll: false` now lacks only the
particles born before the start and the motion blur into the first frame. A converged frame costs up to 12 marches,
once. Not covered: clouds with `temporal: 0` (they have no history by choice), and the cut inside a window.
