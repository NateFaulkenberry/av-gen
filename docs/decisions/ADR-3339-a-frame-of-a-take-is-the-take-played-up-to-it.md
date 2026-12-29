# ADR-3339: A frame of a take is the take played up to it

Status: accepted (built in app::TakePlayer; a seek backwards loads the project again and steps from the start)

## Context

ADR-901 does not replay control, macro or note sources on a seek, because live input was not a function of time. With a take, it is.

## Decision

- Frame N is the result of playing the take from frame 0 to frame N. A seek rebuilds held keys, gates, toggles, the sustain pedal, knob positions, analysis state and route states by stepping the take without drawing.
- The first version replays from the start on every seek. Checkpoints come only if measured seeks are too slow, and one must include analyzer state.
- A range render follows the same rule, so it equals the same frames of a full render.
- Parameter writes from playback are recorded like cue writes and held keys (`RunWrites`): save, autosave and undo see the author's values, and Stop puts them back.

An edit made during playback is never lost. A seek backwards loads the project **as it is now**, with the author's values, and steps from the start:

- It stays the same document: its path, its scene file, what was unsaved. The take's values and mappings are not in it.
- With the take's own mappings in use, they play beside the project's map, so a mapping edited meanwhile is the project's and is saved. It is heard after playback.
- Input sources or main channels set during playback stay after Stop.
- A value set to exactly what the take had just written looks like no edit, and Stop puts back what was there before.

Loading again rebuilds the scene, so Studio's undo history and selection would be reset by a seek backwards. Studio playback has to handle that before it uses the player.
