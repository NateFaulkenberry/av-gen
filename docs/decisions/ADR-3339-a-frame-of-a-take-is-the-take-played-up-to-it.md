# ADR-3339: A frame of a take is the take played up to it

Status: accepted (built in app::TakePlayer; a seek backwards loads the project again and steps from the start)

## Context

ADR-901 does not replay control, macro or note sources on a seek, because live input was not a function of time. With a take, it is.

## Decision

- Frame N is the result of playing the take from frame 0 to frame N. A seek rebuilds held keys, gates, toggles, the sustain pedal, knob positions, analysis state and route states by stepping the take without drawing.
- The first version replays from the start on every seek. Checkpoints come only if measured seeks are too slow, and one must include analyzer state.
- A range render follows the same rule, so it equals the same frames of a full render.
- Parameter writes from playback are recorded like cue writes and held keys (`RunWrites`): save, autosave and undo see the author's values, and Stop puts them back.

The project is loaded again from a copy taken when the player opened, so an edit made during playback is lost at a seek
backwards. That has to be settled before Studio playback uses the player.
