# ADR-3209: A render says how much of its picture changes, and where most moves

Status: accepted, 2026-12-25

## Context

`lightSteps` (ADR-3206) says whether the light jumps. In a test, a planned film with calm light still had frames that
changed a sixth of the picture at once (an effect that bends the whole image moved too fast), and its planned biggest
moment had less going on than another passage. Neither shows in the mean brightness, and the planner had no way to see
either.

## Decision

`render.start`'s job result has `pictureChange` beside `lightSteps`, in the same places: the job's summary, the render's
manifest and `output.list`. There is no new tool. It is null for one frame or EXR.

- **`oneFrame`**: the share of the picture that one frame changes at once. The picture is cut into 32 blocks across; a
  block counts when its mean colour moves by more than 16 of 255. Things smaller than a block do not count.
- **`passages`**: the render in pieces of 10 s (longer over 400 s, so at most 40), in order of how much moves in them.
  Five times a second, a place counts as moved when it changes by more than 6 of 255 beyond what changes around it, so a
  light that pulses over an area is not movement.
- **It ranks within one render only.** The size, the frame rate and the pieces differ between renders. The result's
  description and the skill both say to render one range that holds every moment to be compared.
- **Every pixel counts.** The frame is averaged down to 320 across and all of the work after that is on the copy.
  Reading only some of the pixels was tried and saved nothing: whole rows added up as vectors cost less than picking
  pixels out of them.
- **The size of the picture does not matter much.** One film's frames at 3840x2160, 1920x1080 and 960x540 gave the same
  largest changes to within 0.2 of a percent of the picture, and the same movement to within 0.1.

## Consequences

- One thread, a busy machine, after the frame's hash: 0.6 ms a frame at 1920x1080 and 1.5 ms at 3840x2160. The hidden
  `[picture-change-cost]` case measures it.
- A moving camera counts as movement, and a cut as a large change in one frame.
- A high share is not a good picture, and a big moment can also be a stillness. The skill says to look at the frames.
